#include "mz_strm_s3.h"
#include "s3_client.hh"
#include "temp_dir.hh"

#include "mz.h"
#include "mz_strm.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

#ifdef HAVE_S3_STORAGE

struct s3_stream {
    mz_stream stream;
    std::string uri;
    S3Location location;
    int32_t mode = 0;
    int64_t position = 0;
    int64_t size = -1;
    int32_t is_open = 0;
    int32_t last_error = MZ_OK;
    std::string temp_path;
    FILE* temp_file = nullptr;
};

static int32_t s3_set_error(s3_stream* ss, int32_t code) {
    ss->last_error = code;
    return code;
}

static int32_t s3_open(void* stream, const char* path, int32_t mode);
static int32_t s3_is_open(void* stream);
static int32_t s3_read(void* stream, void* buf, int32_t size);
static int32_t s3_write(void* stream, const void* buf, int32_t size);
static int64_t s3_tell(void* stream);
static int32_t s3_seek(void* stream, int64_t offset, int32_t origin);
static int32_t s3_close(void* stream);
static int32_t s3_error(void* stream);
static void* s3_create();
static void s3_destroy(void** stream);

static mz_stream_vtbl s3_vtbl = {
    s3_open,
    s3_is_open,
    s3_read,
    s3_write,
    s3_tell,
    s3_seek,
    s3_close,
    s3_error,
    s3_create,
    s3_destroy,
    nullptr,
    nullptr,
};

static int32_t s3_open(void* stream, const char* path, int32_t mode) {
    auto* ss = static_cast<s3_stream*>(stream);
    ss->mode = mode;
    ss->position = 0;
    ss->size = -1;
    ss->last_error = MZ_OK;
    ss->uri = path;

    if (!s3_parse_uri(ss->uri, ss->location)) {
        return s3_set_error(ss, MZ_OPEN_ERROR);
    }

    if (mode & MZ_OPEN_MODE_WRITE) {
        fs::path temp_path;
        const int fd = make_temp_file_fd("hpack_s3_", temp_path);
        if (fd < 0) {
            return s3_set_error(ss, MZ_OPEN_ERROR);
        }
        ss->temp_path = temp_path.string();
        ss->temp_file = fdopen(fd, "w+b");
        if (!ss->temp_file) {
            close(fd);
            remove_temp_file(temp_path, "S3 ZIP stream open");
            return s3_set_error(ss, MZ_OPEN_ERROR);
        }
        ss->size = 0;
    } else {
        if (!s3_object_exists(ss->location)) {
            return s3_set_error(ss, MZ_OPEN_ERROR);
        }
        std::string probe;
        if (!s3_read_object(ss->location, probe)) {
            return s3_set_error(ss, MZ_OPEN_ERROR);
        }
        ss->size = static_cast<int64_t>(probe.size());
    }

    ss->is_open = 1;
    return MZ_OK;
}

static int32_t s3_is_open(void* stream) {
    auto* ss = static_cast<s3_stream*>(stream);
    return ss->is_open ? MZ_OK : MZ_OPEN_ERROR;
}

static int32_t s3_read(void* stream, void* buf, int32_t size) {
    auto* ss = static_cast<s3_stream*>(stream);
    if (!ss->is_open || size < 0) {
        return s3_set_error(ss, MZ_READ_ERROR);
    }
    // minizip asks for a zero-length read after a raw entry is exhausted.
    if (size == 0) {
        return 0;
    }

    if (ss->temp_file) {
        size_t n = fread(buf, 1, static_cast<size_t>(size), ss->temp_file);
        ss->position += static_cast<int64_t>(n);
        return static_cast<int32_t>(n);
    }

    std::string chunk;
    if (!s3_read_object_range(ss->location, ss->position, size, chunk)) {
        return s3_set_error(ss, MZ_READ_ERROR);
    }
    std::memcpy(buf, chunk.data(), chunk.size());
    ss->position += static_cast<int64_t>(chunk.size());
    return static_cast<int32_t>(chunk.size());
}

static int32_t s3_write(void* stream, const void* buf, int32_t size) {
    auto* ss = static_cast<s3_stream*>(stream);
    if (!ss->is_open || !ss->temp_file || size <= 0) {
        return s3_set_error(ss, MZ_WRITE_ERROR);
    }

    size_t n = fwrite(buf, 1, static_cast<size_t>(size), ss->temp_file);
    if (n != static_cast<size_t>(size)) {
        return s3_set_error(ss, MZ_WRITE_ERROR);
    }
    ss->position += size;
    if (ss->position > ss->size) {
        ss->size = ss->position;
    }
    return size;
}

static int64_t s3_tell(void* stream) {
    auto* ss = static_cast<s3_stream*>(stream);
    return ss->position;
}

static int32_t s3_seek(void* stream, int64_t offset, int32_t origin) {
    auto* ss = static_cast<s3_stream*>(stream);
    int64_t new_pos = ss->position;

    switch (origin) {
    case MZ_SEEK_SET:
        new_pos = offset;
        break;
    case MZ_SEEK_CUR:
        new_pos = ss->position + offset;
        break;
    case MZ_SEEK_END:
        new_pos = ss->size + offset;
        break;
    default:
        return s3_set_error(ss, MZ_SEEK_ERROR);
    }

    if (new_pos < 0 || (ss->size >= 0 && new_pos > ss->size)) {
        return s3_set_error(ss, MZ_SEEK_ERROR);
    }

    if (ss->temp_file) {
        if (fseek(ss->temp_file, new_pos, SEEK_SET) != 0) {
            return s3_set_error(ss, MZ_SEEK_ERROR);
        }
    }
    ss->position = new_pos;
    return MZ_OK;
}

static int32_t s3_close(void* stream) {
    auto* ss = static_cast<s3_stream*>(stream);
    if (!ss->is_open) {
        return MZ_OK;
    }

    if (ss->temp_file) {
        rewind(ss->temp_file);
        std::string data;
        data.resize(static_cast<size_t>(ss->size));
        if (fread(data.data(), 1, data.size(), ss->temp_file) != data.size()) {
            s3_set_error(ss, MZ_WRITE_ERROR);
        } else if (!s3_write_object(ss->location, data)) {
            s3_set_error(ss, MZ_WRITE_ERROR);
        }
        fclose(ss->temp_file);
        ss->temp_file = nullptr;
        if (!ss->temp_path.empty()) {
            remove_temp_file(ss->temp_path, "S3 ZIP stream close");
            ss->temp_path.clear();
        }
    }

    ss->is_open = 0;
    return ss->last_error == MZ_OK ? MZ_OK : ss->last_error;
}

static int32_t s3_error(void* stream) {
    auto* ss = static_cast<s3_stream*>(stream);
    return ss->last_error;
}

static void* s3_create() {
    auto* ss = new s3_stream();
    ss->stream.vtbl = &s3_vtbl;
    return ss;
}

static void s3_destroy(void** stream) {
    if (!stream || !*stream) {
        return;
    }
    auto* ss = static_cast<s3_stream*>(*stream);
    s3_close(ss);
    delete ss;
    *stream = nullptr;
}

#else

struct s3_stream {
    mz_stream stream;
};

static int32_t s3_unsupported(void* /*stream*/) {
    return MZ_SUPPORT_ERROR;
}

static int32_t s3_unsupported_open(void* /*stream*/, const char* /*path*/, int32_t /*mode*/) {
    return MZ_SUPPORT_ERROR;
}

static int32_t s3_unsupported_rw(void* /*stream*/, void* /*buf*/, int32_t /*size*/) {
    return MZ_SUPPORT_ERROR;
}

static int32_t s3_unsupported_w(void* /*stream*/, const void* /*buf*/, int32_t /*size*/) {
    return MZ_SUPPORT_ERROR;
}

static int32_t s3_unsupported_seek(void* /*stream*/, int64_t /*offset*/, int32_t /*origin*/) {
    return MZ_SUPPORT_ERROR;
}

static int64_t s3_tell_stub(void* /*stream*/) {
    return -1;
}

static void* s3_create_stub();
static void s3_destroy_stub(void** stream);

static mz_stream_vtbl s3_vtbl = {
    s3_unsupported_open,
    s3_unsupported,
    s3_unsupported_rw,
    s3_unsupported_w,
    s3_tell_stub,
    s3_unsupported_seek,
    s3_unsupported,
    s3_unsupported,
    s3_create_stub,
    s3_destroy_stub,
    nullptr,
    nullptr,
};

static void* s3_create_stub() {
    auto* ss = new s3_stream();
    std::memset(ss, 0, sizeof(*ss));
    ss->stream.vtbl = &s3_vtbl;
    return ss;
}

static void s3_destroy_stub(void** stream) {
    if (!stream || !*stream) {
        return;
    }
    delete static_cast<s3_stream*>(*stream);
    *stream = nullptr;
}

#endif

}  // namespace

void* mz_stream_s3_create() {
    return mz_stream_create(&s3_vtbl);
}

void mz_stream_s3_delete(void** stream) {
    mz_stream_delete(stream);
}

void* mz_stream_s3_get_interface() {
    return &s3_vtbl;
}

int32_t mz_stream_s3_open(void* stream, const char* path, int32_t mode) {
    return mz_stream_open(stream, path, mode);
}

int32_t mz_stream_s3_is_open(void* stream) {
    return mz_stream_is_open(stream);
}

int32_t mz_stream_s3_read(void* stream, void* buf, int32_t size) {
    return mz_stream_read(stream, buf, size);
}

int32_t mz_stream_s3_write(void* stream, const void* buf, int32_t size) {
    return mz_stream_write(stream, buf, size);
}

int64_t mz_stream_s3_tell(void* stream) {
    return mz_stream_tell(stream);
}

int32_t mz_stream_s3_seek(void* stream, int64_t offset, int32_t origin) {
    return mz_stream_seek(stream, offset, origin);
}

int32_t mz_stream_s3_close(void* stream) {
    return mz_stream_close(stream);
}

int32_t mz_stream_s3_error(void* stream) {
    return mz_stream_error(stream);
}
