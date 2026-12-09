#include "zip_io.hh"
#include "mz_strm_s3.h"
#include "mz_strm_xrdcl.h"
#include "mz_strm_http.h"

#include "mz.h"
#include "mz_strm.h"
#include "mz_strm_os.h"

#include <utility>

bool zip_io_xrdcl_available() {
    return storage_backend_available(StorageBackend::XrdCl);
}

bool zip_io_s3_available() {
    return storage_backend_available(StorageBackend::S3);
}

bool zip_io_http_available() {
    return storage_backend_available(StorageBackend::Http);
}

ZipIoStream::ZipIoStream() = default;

ZipIoStream::~ZipIoStream() {
    close();
}

ZipIoStream::ZipIoStream(ZipIoStream&& other) noexcept
    : stream_(other.stream_),
      base_stream_(other.base_stream_),
      backend_(other.backend_) {
    other.stream_ = nullptr;
    other.base_stream_ = nullptr;
}

ZipIoStream& ZipIoStream::operator=(ZipIoStream&& other) noexcept {
    if (this != &other) {
        close();
        stream_ = other.stream_;
        base_stream_ = other.base_stream_;
        backend_ = other.backend_;
        other.stream_ = nullptr;
        other.base_stream_ = nullptr;
    }
    return *this;
}

void ZipIoStream::reset() {
    stream_ = nullptr;
    if (base_stream_) {
        switch (backend_) {
        case StorageBackend::XrdCl:
            mz_stream_xrdcl_delete(&base_stream_);
            break;
        case StorageBackend::S3:
            mz_stream_s3_delete(&base_stream_);
            break;
        case StorageBackend::Http:
            mz_stream_http_delete(&base_stream_);
            break;
        case StorageBackend::Posix:
            mz_stream_os_delete(&base_stream_);
            break;
        }
        base_stream_ = nullptr;
    }
}

bool ZipIoStream::open(const std::string& path, int mode, StorageBackend backend) {
    close();
    backend_ = backend;

    if (!storage_backend_available(backend)) {
        return false;
    }

    switch (backend) {
    case StorageBackend::XrdCl:
        base_stream_ = mz_stream_xrdcl_create();
        break;
    case StorageBackend::S3:
        base_stream_ = mz_stream_s3_create();
        break;
    case StorageBackend::Http:
        base_stream_ = mz_stream_http_create();
        break;
    case StorageBackend::Posix:
        base_stream_ = mz_stream_os_create();
        break;
    }

    if (!base_stream_) {
        return false;
    }

    stream_ = base_stream_;
    if (mz_stream_open(stream_, path.c_str(), mode) != MZ_OK) {
        reset();
        return false;
    }
    return true;
}

void ZipIoStream::close() {
    if (stream_) {
        mz_stream_close(stream_);
    }
    reset();
}

bool ZipIoStream::is_open() const {
    return stream_ && mz_stream_is_open(stream_) == MZ_OK;
}

int64_t ZipIoStream::tell() const {
    if (!stream_) {
        return -1;
    }
    return mz_stream_tell(stream_);
}
