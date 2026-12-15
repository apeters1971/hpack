#include "mz_strm_http.h"

#include "mz.h"
#include "mz_strm.h"

#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#ifdef HAVE_HTTP_ZIP_IO
#include <curl/curl.h>
#endif

namespace {

#ifdef HAVE_HTTP_ZIP_IO

struct http_stream {
    mz_stream stream;
    std::string url;
    int32_t mode = 0;
    int64_t position = 0;
    int64_t size = -1;
    int32_t is_open = 0;
    int32_t last_error = MZ_OK;
};

void ensure_curl_initialized() {
    static std::once_flag once;
    std::call_once(once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

size_t curl_discard(char* /*ptr*/, size_t size, size_t nmemb, void* /*userdata*/) {
    return size * nmemb;
}

size_t curl_append_header(char* buffer, size_t size, size_t nitems, void* userdata) {
    const size_t total = size * nitems;
    auto* out = static_cast<std::string*>(userdata);
    out->append(buffer, total);
    return total;
}

bool parse_content_range_total(const std::string& value, int64_t* total_out) {
    const auto slash = value.rfind('/');
    if (slash == std::string::npos || slash + 1 >= value.size()) {
        return false;
    }
    try {
        *total_out = std::stoll(value.substr(slash + 1));
        return *total_out >= 0;
    } catch (...) {
        return false;
    }
}

bool http_probe_size(const std::string& url, int64_t* size_out) {
    ensure_curl_initialized();
    CURL* curl = curl_easy_init();
    if (!curl) {
        return false;
    }

    std::string headers;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_discard);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_append_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &headers);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "cern-hpack/1.0");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 300L);

    const CURLcode rc = curl_easy_perform(curl);
    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);

    if (rc != CURLE_OK || (response_code != 206 && response_code != 200)) {
        curl_easy_cleanup(curl);
        return false;
    }

    int64_t total = -1;
    size_t pos = 0;
    while (pos < headers.size()) {
        const size_t line_end = headers.find("\r\n", pos);
        const std::string line =
            (line_end == std::string::npos) ? headers.substr(pos) : headers.substr(pos, line_end - pos);
        if (line_end == std::string::npos) {
            break;
        }
        pos = line_end + 2;
        const auto colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        std::string name = line.substr(0, colon);
        std::string value = line.substr(colon + 1);
        while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
            value.erase(value.begin());
        }
        for (char& ch : name) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (name == "content-range" && parse_content_range_total(value, &total)) {
            break;
        }
        if (name == "content-length" && total < 0) {
            try {
                total = std::stoll(value);
            } catch (...) {
            }
        }
    }

    curl_easy_cleanup(curl);
    if (total < 0) {
        return false;
    }
    *size_out = total;
    return true;
}

bool http_read_range(const std::string& url, int64_t offset, int32_t size, std::string& out) {
    if (size <= 0) {
        out.clear();
        return true;
    }

    ensure_curl_initialized();
    CURL* curl = curl_easy_init();
    if (!curl) {
        return false;
    }

    const int64_t end = offset + static_cast<int64_t>(size) - 1;
    const std::string range = std::to_string(offset) + "-" + std::to_string(end);
    out.clear();

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_RANGE, range.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,
                     +[](char* ptr, size_t sz, size_t nmemb, void* userdata) -> size_t {
                         auto* body = static_cast<std::string*>(userdata);
                         const size_t total = sz * nmemb;
                         body->append(ptr, total);
                         return total;
                     });
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "cern-hpack/1.0");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 300L);

    const CURLcode rc = curl_easy_perform(curl);
    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
    curl_easy_cleanup(curl);

    return rc == CURLE_OK && (response_code == 206 || response_code == 200);
}

static int32_t http_set_error(http_stream* hs, int32_t code) {
    hs->last_error = code;
    return code;
}

static int32_t http_open(void* stream, const char* path, int32_t mode);
static int32_t http_is_open(void* stream);
static int32_t http_read(void* stream, void* buf, int32_t size);
static int32_t http_write(void* stream, const void* buf, int32_t size);
static int64_t http_tell(void* stream);
static int32_t http_seek(void* stream, int64_t offset, int32_t origin);
static int32_t http_close(void* stream);
static int32_t http_error(void* stream);
static void* http_create();
static void http_destroy(void** stream);

static mz_stream_vtbl http_vtbl = {
    http_open,
    http_is_open,
    http_read,
    http_write,
    http_tell,
    http_seek,
    http_close,
    http_error,
    http_create,
    http_destroy,
    nullptr,
    nullptr,
};

static int32_t http_open(void* stream, const char* path, int32_t mode) {
    auto* hs = static_cast<http_stream*>(stream);
    hs->mode = mode;
    hs->position = 0;
    hs->size = -1;
    hs->last_error = MZ_OK;
    hs->url = path ? path : "";

    if (mode & MZ_OPEN_MODE_WRITE) {
        return http_set_error(hs, MZ_OPEN_ERROR);
    }
    if (hs->url.rfind("http://", 0) != 0 && hs->url.rfind("https://", 0) != 0) {
        return http_set_error(hs, MZ_OPEN_ERROR);
    }

    if (!http_probe_size(hs->url, &hs->size)) {
        return http_set_error(hs, MZ_OPEN_ERROR);
    }

    hs->is_open = 1;
    return MZ_OK;
}

static int32_t http_is_open(void* stream) {
    auto* hs = static_cast<http_stream*>(stream);
    return hs->is_open ? MZ_OK : MZ_OPEN_ERROR;
}

static int32_t http_read(void* stream, void* buf, int32_t size) {
    auto* hs = static_cast<http_stream*>(stream);
    if (!hs->is_open || size < 0) {
        return http_set_error(hs, MZ_READ_ERROR);
    }
    // minizip asks for a zero-length read after a raw entry is exhausted.
    if (size == 0) {
        return 0;
    }
    if (hs->position >= hs->size) {
        return 0;
    }

    const int32_t to_read =
        static_cast<int32_t>(std::min<int64_t>(size, hs->size - hs->position));
    std::string chunk;
    if (!http_read_range(hs->url, hs->position, to_read, chunk)) {
        return http_set_error(hs, MZ_READ_ERROR);
    }
    if (chunk.empty()) {
        return 0;
    }
    std::memcpy(buf, chunk.data(), chunk.size());
    hs->position += static_cast<int64_t>(chunk.size());
    return static_cast<int32_t>(chunk.size());
}

static int32_t http_write(void* /*stream*/, const void* /*buf*/, int32_t /*size*/) {
    return MZ_WRITE_ERROR;
}

static int64_t http_tell(void* stream) {
    auto* hs = static_cast<http_stream*>(stream);
    return hs->position;
}

static int32_t http_seek(void* stream, int64_t offset, int32_t origin) {
    auto* hs = static_cast<http_stream*>(stream);
    int64_t new_pos = hs->position;

    switch (origin) {
    case MZ_SEEK_SET:
        new_pos = offset;
        break;
    case MZ_SEEK_CUR:
        new_pos = hs->position + offset;
        break;
    case MZ_SEEK_END:
        new_pos = hs->size + offset;
        break;
    default:
        return http_set_error(hs, MZ_SEEK_ERROR);
    }

    if (new_pos < 0 || (hs->size >= 0 && new_pos > hs->size)) {
        return http_set_error(hs, MZ_SEEK_ERROR);
    }
    hs->position = new_pos;
    return MZ_OK;
}

static int32_t http_close(void* stream) {
    auto* hs = static_cast<http_stream*>(stream);
    hs->is_open = 0;
    return MZ_OK;
}

static int32_t http_error(void* stream) {
    auto* hs = static_cast<http_stream*>(stream);
    return hs->last_error;
}

static void* http_create() {
    auto* hs = new http_stream();
    hs->stream.vtbl = &http_vtbl;
    return hs;
}

static void http_destroy(void** stream) {
    if (!stream || !*stream) {
        return;
    }
    auto* hs = static_cast<http_stream*>(*stream);
    http_close(hs);
    delete hs;
    *stream = nullptr;
}

#else

struct http_stream {
    mz_stream stream;
};

static int32_t http_unsupported(void* /*stream*/) {
    return MZ_SUPPORT_ERROR;
}

static int32_t http_unsupported_open(void* /*stream*/, const char* /*path*/, int32_t /*mode*/) {
    return MZ_SUPPORT_ERROR;
}

static int32_t http_unsupported_rw(void* /*stream*/, void* /*buf*/, int32_t /*size*/) {
    return MZ_SUPPORT_ERROR;
}

static int32_t http_unsupported_w(void* /*stream*/, const void* /*buf*/, int32_t /*size*/) {
    return MZ_SUPPORT_ERROR;
}

static int32_t http_unsupported_seek(void* /*stream*/, int64_t /*offset*/, int32_t /*origin*/) {
    return MZ_SUPPORT_ERROR;
}

static int64_t http_tell_stub(void* /*stream*/) {
    return -1;
}

static void* http_create_stub();
static void http_destroy_stub(void** stream);

static mz_stream_vtbl http_vtbl = {
    http_unsupported_open,
    http_unsupported,
    http_unsupported_rw,
    http_unsupported_w,
    http_tell_stub,
    http_unsupported_seek,
    http_unsupported,
    http_unsupported,
    http_create_stub,
    http_destroy_stub,
    nullptr,
    nullptr,
};

static void* http_create_stub() {
    auto* hs = new http_stream();
    std::memset(hs, 0, sizeof(*hs));
    hs->stream.vtbl = &http_vtbl;
    return hs;
}

static void http_destroy_stub(void** stream) {
    if (!stream || !*stream) {
        return;
    }
    delete static_cast<http_stream*>(*stream);
    *stream = nullptr;
}

#endif

}  // namespace

void* mz_stream_http_create() {
    return mz_stream_create(&http_vtbl);
}

void mz_stream_http_delete(void** stream) {
    mz_stream_delete(stream);
}

void* mz_stream_http_get_interface() {
    return &http_vtbl;
}

int32_t mz_stream_http_open(void* stream, const char* path, int32_t mode) {
    return mz_stream_open(stream, path, mode);
}

int32_t mz_stream_http_is_open(void* stream) {
    return mz_stream_is_open(stream);
}

int32_t mz_stream_http_read(void* stream, void* buf, int32_t size) {
    return mz_stream_read(stream, buf, size);
}

int32_t mz_stream_http_write(void* stream, const void* buf, int32_t size) {
    return mz_stream_write(stream, buf, size);
}

int64_t mz_stream_http_tell(void* stream) {
    return mz_stream_tell(stream);
}

int32_t mz_stream_http_seek(void* stream, int64_t offset, int32_t origin) {
    return mz_stream_seek(stream, offset, origin);
}

int32_t mz_stream_http_close(void* stream) {
    return mz_stream_close(stream);
}

int32_t mz_stream_http_error(void* stream) {
    return mz_stream_error(stream);
}
