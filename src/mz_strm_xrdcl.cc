#include "mz_strm_xrdcl.h"

#include "xrdcl_prepare.hh"

#include "mz.h"
#include "mz_strm.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#ifdef HAVE_XRDCL_ZIP_IO
#include <XrdCl/XrdClFile.hh>
#endif

namespace {

#ifdef HAVE_XRDCL_ZIP_IO
constexpr size_t kXrdclIoChunk = 256 * 1024;

struct xrdcl_stream {
    mz_stream stream;
    XrdCl::File file;
    std::string path;
    int32_t mode = 0;
    int64_t position = 0;
    int64_t size = 0;
    int32_t is_open = 0;
    int32_t last_error = MZ_OK;
    std::vector<char> write_buf;
    int64_t write_buf_start = 0;
    int64_t remote_end = 0;
    std::vector<char> read_buf;
    int64_t read_buf_start = 0;
};

static int32_t xrdcl_set_error(xrdcl_stream* xs, int32_t code) {
    xs->last_error = code;
    return code;
}

static int32_t xrdcl_open(void* stream, const char* path, int32_t mode);
static int32_t xrdcl_is_open(void* stream);
static int32_t xrdcl_read(void* stream, void* buf, int32_t size);
static int32_t xrdcl_write(void* stream, const void* buf, int32_t size);
static int64_t xrdcl_tell(void* stream);
static int32_t xrdcl_seek(void* stream, int64_t offset, int32_t origin);
static int32_t xrdcl_close(void* stream);
static int32_t xrdcl_error(void* stream);
static void* xrdcl_create();
static void xrdcl_destroy(void** stream);

static mz_stream_vtbl xrdcl_vtbl = {
    xrdcl_open,
    xrdcl_is_open,
    xrdcl_read,
    xrdcl_write,
    xrdcl_tell,
    xrdcl_seek,
    xrdcl_close,
    xrdcl_error,
    xrdcl_create,
    xrdcl_destroy,
    nullptr,
    nullptr,
};

static int32_t xrdcl_remote_write(xrdcl_stream* xs, uint64_t offset, const void* data, size_t size) {
    const auto* bytes = static_cast<const char*>(data);
    size_t done = 0;
    while (done < size) {
        const uint32_t chunk =
            static_cast<uint32_t>(std::min(size - done, static_cast<size_t>(kXrdclIoChunk)));
        const XrdCl::XRootDStatus st = xs->file.Write(offset + done, chunk, bytes + done);
        if (!st.IsOK()) {
            return xrdcl_set_error(xs, MZ_WRITE_ERROR);
        }
        done += chunk;
    }
    return MZ_OK;
}

static int32_t xrdcl_flush_write_buffer(xrdcl_stream* xs) {
    if (xs->write_buf.empty()) {
        return MZ_OK;
    }

    const int32_t err = xrdcl_remote_write(xs, static_cast<uint64_t>(xs->write_buf_start),
                                           xs->write_buf.data(), xs->write_buf.size());
    if (err == MZ_OK) {
        const int64_t flushed_end =
            xs->write_buf_start + static_cast<int64_t>(xs->write_buf.size());
        if (flushed_end > xs->remote_end) {
            xs->remote_end = flushed_end;
        }
    }
    xs->write_buf.clear();
    return err;
}

static bool xrdcl_position_in_write_buffer(const xrdcl_stream* xs, int64_t pos) {
    return !xs->write_buf.empty() && pos >= xs->write_buf_start &&
           pos < xs->write_buf_start + static_cast<int64_t>(xs->write_buf.size());
}

static bool xrdcl_position_in_read_buffer(const xrdcl_stream* xs, int64_t pos) {
    return !xs->read_buf.empty() && pos >= xs->read_buf_start &&
           pos < xs->read_buf_start + static_cast<int64_t>(xs->read_buf.size());
}

static void xrdcl_invalidate_read_buffer(xrdcl_stream* xs) {
    xs->read_buf.clear();
    xs->read_buf_start = 0;
}

static int32_t xrdcl_remote_read(xrdcl_stream* xs, uint64_t offset, void* data, uint32_t size,
                                 uint32_t* bytes_read_out) {
    const XrdCl::XRootDStatus st =
        xs->file.Read(offset, size, static_cast<char*>(data), *bytes_read_out);
    if (!st.IsOK()) {
        return xrdcl_set_error(xs, MZ_READ_ERROR);
    }
    return MZ_OK;
}

static int32_t xrdcl_fill_read_buffer(xrdcl_stream* xs, int64_t pos) {
    xs->read_buf_start = pos;
    xs->read_buf.clear();

    if (xs->size > 0 && pos >= xs->size) {
        return MZ_OK;
    }

    const int64_t max_bytes =
        xs->size > 0 ? xs->size - pos : static_cast<int64_t>(kXrdclIoChunk);
    const uint32_t request =
        static_cast<uint32_t>(std::min(max_bytes, static_cast<int64_t>(kXrdclIoChunk)));
    if (request == 0) {
        return MZ_OK;
    }

    xs->read_buf.resize(request);
    uint32_t bytes_read = 0;
    if (xrdcl_remote_read(xs, static_cast<uint64_t>(pos), xs->read_buf.data(), request,
                          &bytes_read) != MZ_OK) {
        xs->read_buf.clear();
        return MZ_READ_ERROR;
    }
    xs->read_buf.resize(bytes_read);
    return MZ_OK;
}

static void xrdcl_update_size(xrdcl_stream* xs, int64_t end_pos) {
    if (end_pos > xs->size) {
        xs->size = end_pos;
    }
}

static bool xrdcl_stat_size(XrdCl::File& file, int64_t* size_out) {
    XrdCl::StatInfo* stat = nullptr;
    const XrdCl::XRootDStatus st = file.Stat(true, stat);
    if (!st.IsOK() || stat == nullptr) {
        return false;
    }
    *size_out = static_cast<int64_t>(stat->GetSize());
    delete stat;
    return true;
}

static int32_t xrdcl_open(void* stream, const char* path, int32_t mode) {
    auto* xs = static_cast<xrdcl_stream*>(stream);
    xs->mode = mode;
    xs->position = 0;
    xs->size = 0;
    xs->last_error = MZ_OK;
    xs->path = path;
    xs->write_buf.clear();
    xs->write_buf_start = 0;
    xs->remote_end = 0;
    xrdcl_invalidate_read_buffer(xs);

    const std::string open_url = xrdcl_url_with_authz(path);

    XrdCl::OpenFlags::Flags flags = XrdCl::OpenFlags::None;
    if (mode & MZ_OPEN_MODE_WRITE) {
        flags = static_cast<XrdCl::OpenFlags::Flags>(flags | XrdCl::OpenFlags::Update);
        if (mode & MZ_OPEN_MODE_CREATE) {
            flags = static_cast<XrdCl::OpenFlags::Flags>(flags | XrdCl::OpenFlags::Delete |
                                                         XrdCl::OpenFlags::New);
        }
    } else {
        flags = XrdCl::OpenFlags::Read;
        if (!xrdcl_prepare_file_online(open_url)) {
            return xrdcl_set_error(xs, MZ_OPEN_ERROR);
        }
    }

    const XrdCl::XRootDStatus st = xs->file.Open(open_url, flags);
    if (!st.IsOK()) {
        return xrdcl_set_error(xs, MZ_OPEN_ERROR);
    }

    xrdcl_note_client_use();

    if (!(mode & MZ_OPEN_MODE_WRITE)) {
        if (!xrdcl_stat_size(xs->file, &xs->size)) {
            const XrdCl::XRootDStatus close_st = xs->file.Close();
            if (!close_st.IsOK()) {
                return xrdcl_set_error(xs, MZ_STREAM_ERROR);
            }
            return xrdcl_set_error(xs, MZ_OPEN_ERROR);
        }
    }

    xs->is_open = 1;
    return MZ_OK;
}

static int32_t xrdcl_is_open(void* stream) {
    auto* xs = static_cast<xrdcl_stream*>(stream);
    return xs->is_open ? MZ_OK : MZ_OPEN_ERROR;
}

static int32_t xrdcl_read(void* stream, void* buf, int32_t size) {
    auto* xs = static_cast<xrdcl_stream*>(stream);
    if (!xs->is_open || size < 0) {
        return xrdcl_set_error(xs, MZ_READ_ERROR);
    }
    // minizip asks for a zero-length read after a raw entry is exhausted.
    // That is end-of-entry, not a failure.
    if (size == 0) {
        return 0;
    }

    auto* out = static_cast<char*>(buf);
    int32_t remaining = size;
    int32_t total = 0;

    while (remaining > 0) {
        if (!xrdcl_position_in_read_buffer(xs, xs->position)) {
            if (remaining >= static_cast<int32_t>(kXrdclIoChunk)) {
                const uint32_t request = static_cast<uint32_t>(
                    std::min(static_cast<int64_t>(remaining),
                             static_cast<int64_t>(kXrdclIoChunk)));
                uint32_t bytes_read = 0;
                if (xrdcl_remote_read(xs, static_cast<uint64_t>(xs->position), out, request,
                                      &bytes_read) != MZ_OK) {
                    return total > 0 ? total : MZ_READ_ERROR;
                }
                if (bytes_read == 0) {
                    break;
                }
                xs->position += static_cast<int64_t>(bytes_read);
                out += bytes_read;
                remaining -= static_cast<int32_t>(bytes_read);
                total += static_cast<int32_t>(bytes_read);
                continue;
            }

            if (xrdcl_fill_read_buffer(xs, xs->position) != MZ_OK) {
                return total > 0 ? total : MZ_READ_ERROR;
            }
            if (xs->read_buf.empty()) {
                break;
            }
        }

        const int64_t rel = xs->position - xs->read_buf_start;
        const int32_t avail =
            static_cast<int32_t>(xs->read_buf.size()) - static_cast<int32_t>(rel);
        const int32_t chunk = std::min(remaining, avail);
        std::memcpy(out, xs->read_buf.data() + static_cast<size_t>(rel),
                    static_cast<size_t>(chunk));
        xs->position += chunk;
        out += chunk;
        remaining -= chunk;
        total += chunk;
    }

    return total;
}

static int32_t xrdcl_write(void* stream, const void* buf, int32_t size) {
    auto* xs = static_cast<xrdcl_stream*>(stream);
    if (!xs->is_open || size <= 0) {
        return xrdcl_set_error(xs, MZ_WRITE_ERROR);
    }

    const auto* data = static_cast<const char*>(buf);
    int32_t remaining = size;
    int64_t pos = xs->position;

    while (remaining > 0) {
        const int64_t buf_end =
            xs->write_buf.empty()
                ? xs->write_buf_start
                : xs->write_buf_start + static_cast<int64_t>(xs->write_buf.size());

        if (!xs->write_buf.empty() && (pos < xs->write_buf_start || pos > buf_end)) {
            if (xrdcl_flush_write_buffer(xs) != MZ_OK) {
                return MZ_WRITE_ERROR;
            }
        }

        if (xs->write_buf.empty() && remaining >= static_cast<int32_t>(kXrdclIoChunk) &&
            pos >= xs->remote_end) {
            if (xrdcl_remote_write(xs, static_cast<uint64_t>(pos), data,
                                   static_cast<size_t>(remaining)) != MZ_OK) {
                return MZ_WRITE_ERROR;
            }
            pos += remaining;
            if (pos > xs->remote_end) {
                xs->remote_end = pos;
            }
            xrdcl_update_size(xs, pos);
            break;
        }

        if (xs->write_buf.empty() && pos < xs->remote_end) {
            const int32_t chunk = std::min(remaining, static_cast<int32_t>(kXrdclIoChunk));
            if (xrdcl_remote_write(xs, static_cast<uint64_t>(pos), data,
                                   static_cast<size_t>(chunk)) != MZ_OK) {
                return MZ_WRITE_ERROR;
            }
            pos += chunk;
            data += chunk;
            remaining -= chunk;
            xrdcl_update_size(xs, pos);
            continue;
        }

        if (xs->write_buf.empty()) {
            xs->write_buf_start = pos;
        }

        const int64_t rel = pos - xs->write_buf_start;
        if (rel < 0) {
            return xrdcl_set_error(xs, MZ_WRITE_ERROR);
        }

        const size_t need = static_cast<size_t>(rel) + static_cast<size_t>(remaining);
        if (xs->write_buf.size() < need) {
            xs->write_buf.resize(need);
        }

        const int32_t chunk =
            std::min(remaining, static_cast<int32_t>(xs->write_buf.size() - static_cast<size_t>(rel)));
        std::memcpy(xs->write_buf.data() + rel, data, static_cast<size_t>(chunk));
        pos += chunk;
        data += chunk;
        remaining -= chunk;
        xrdcl_update_size(xs, pos);

        if (xs->write_buf.size() >= kXrdclIoChunk) {
            if (xrdcl_flush_write_buffer(xs) != MZ_OK) {
                return MZ_WRITE_ERROR;
            }
        }
    }

    xs->position = pos;
    return size;
}

static int64_t xrdcl_tell(void* stream) {
    auto* xs = static_cast<xrdcl_stream*>(stream);
    return xs->position;
}

static int32_t xrdcl_seek(void* stream, int64_t offset, int32_t origin) {
    auto* xs = static_cast<xrdcl_stream*>(stream);
    int64_t new_pos = xs->position;

    switch (origin) {
    case MZ_SEEK_SET:
        new_pos = offset;
        break;
    case MZ_SEEK_CUR:
        new_pos = xs->position + offset;
        break;
    case MZ_SEEK_END:
        if (xs->mode & MZ_OPEN_MODE_WRITE) {
            // Avoid Stat() on an open write handle; minizip only needs our
            // tracked extent for backward seeks during ZIP finalization.
            new_pos = xs->size + offset;
            break;
        }
        // Size was obtained at open; avoid Stat() on an open read handle.
        new_pos = xs->size + offset;
        break;
    default:
        return xrdcl_set_error(xs, MZ_SEEK_ERROR);
    }

    if (new_pos < 0) {
        return xrdcl_set_error(xs, MZ_SEEK_ERROR);
    }

    if ((xs->mode & MZ_OPEN_MODE_WRITE) && !xrdcl_position_in_write_buffer(xs, new_pos) &&
        !xs->write_buf.empty()) {
        if (xrdcl_flush_write_buffer(xs) != MZ_OK) {
            return xrdcl_set_error(xs, MZ_SEEK_ERROR);
        }
    }

    if (!(xs->mode & MZ_OPEN_MODE_WRITE) && !xrdcl_position_in_read_buffer(xs, new_pos)) {
        xrdcl_invalidate_read_buffer(xs);
    }

    xs->position = new_pos;
    return MZ_OK;
}

static int32_t xrdcl_close(void* stream) {
    auto* xs = static_cast<xrdcl_stream*>(stream);
    if (!xs->is_open) {
        return MZ_OK;
    }

    if (xs->mode & MZ_OPEN_MODE_WRITE) {
        if (xrdcl_flush_write_buffer(xs) != MZ_OK) {
            xrdcl_set_error(xs, MZ_STREAM_ERROR);
        }
        const XrdCl::XRootDStatus sync_st = xs->file.Sync();
        if (!sync_st.IsOK()) {
            xrdcl_set_error(xs, MZ_STREAM_ERROR);
        }
    }

    const XrdCl::XRootDStatus st = xs->file.Close();
    xs->is_open = 0;
    if (!st.IsOK()) {
        return xrdcl_set_error(xs, MZ_STREAM_ERROR);
    }
    return xs->last_error == MZ_OK ? MZ_OK : xs->last_error;
}

static int32_t xrdcl_error(void* stream) {
    auto* xs = static_cast<xrdcl_stream*>(stream);
    return xs->last_error;
}

static void* xrdcl_create() {
    auto* xs = new xrdcl_stream();
    xs->stream.vtbl = &xrdcl_vtbl;
    return xs;
}

static void xrdcl_destroy(void** stream) {
    if (!stream || !*stream) {
        return;
    }
    auto* xs = static_cast<xrdcl_stream*>(*stream);
    xrdcl_close(xs);
    delete xs;
    *stream = nullptr;
}

#else

struct xrdcl_stream {
    mz_stream stream;
};

static int32_t xrdcl_unsupported(void* /*stream*/) {
    return MZ_SUPPORT_ERROR;
}

static int32_t xrdcl_unsupported_open(void* /*stream*/, const char* /*path*/, int32_t /*mode*/) {
    return MZ_SUPPORT_ERROR;
}

static int32_t xrdcl_unsupported_rw(void* /*stream*/, void* /*buf*/, int32_t /*size*/) {
    return MZ_SUPPORT_ERROR;
}

static int32_t xrdcl_unsupported_w(void* /*stream*/, const void* /*buf*/, int32_t /*size*/) {
    return MZ_SUPPORT_ERROR;
}

static int32_t xrdcl_unsupported_seek(void* /*stream*/, int64_t /*offset*/, int32_t /*origin*/) {
    return MZ_SEEK_ERROR;
}

static int64_t xrdcl_tell_stub(void* /*stream*/) {
    return -1;
}

static void* xrdcl_create_stub();
static void xrdcl_destroy_stub(void** stream);

static mz_stream_vtbl xrdcl_vtbl = {
    xrdcl_unsupported_open,
    xrdcl_unsupported,
    xrdcl_unsupported_rw,
    xrdcl_unsupported_w,
    xrdcl_tell_stub,
    xrdcl_unsupported_seek,
    xrdcl_unsupported,
    xrdcl_unsupported,
    xrdcl_create_stub,
    xrdcl_destroy_stub,
    nullptr,
    nullptr,
};

static void* xrdcl_create_stub() {
    auto* xs = new xrdcl_stream();
    std::memset(xs, 0, sizeof(*xs));
    xs->stream.vtbl = &xrdcl_vtbl;
    return xs;
}

static void xrdcl_destroy_stub(void** stream) {
    if (!stream || !*stream) {
        return;
    }
    delete static_cast<xrdcl_stream*>(*stream);
    *stream = nullptr;
}

#endif

}  // namespace

void* mz_stream_xrdcl_create() {
    return mz_stream_create(&xrdcl_vtbl);
}

void mz_stream_xrdcl_delete(void** stream) {
    mz_stream_delete(stream);
}

void* mz_stream_xrdcl_get_interface() {
    return &xrdcl_vtbl;
}

int32_t mz_stream_xrdcl_open(void* stream, const char* path, int32_t mode) {
    return mz_stream_open(stream, path, mode);
}

int32_t mz_stream_xrdcl_is_open(void* stream) {
    return mz_stream_is_open(stream);
}

int32_t mz_stream_xrdcl_read(void* stream, void* buf, int32_t size) {
    return mz_stream_read(stream, buf, size);
}

int32_t mz_stream_xrdcl_write(void* stream, const void* buf, int32_t size) {
    return mz_stream_write(stream, buf, size);
}

int64_t mz_stream_xrdcl_tell(void* stream) {
    return mz_stream_tell(stream);
}

int32_t mz_stream_xrdcl_seek(void* stream, int64_t offset, int32_t origin) {
    return mz_stream_seek(stream, offset, origin);
}

int32_t mz_stream_xrdcl_close(void* stream) {
    return mz_stream_close(stream);
}

int32_t mz_stream_xrdcl_error(void* stream) {
    return mz_stream_error(stream);
}
