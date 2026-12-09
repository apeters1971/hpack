#pragma once

#include "storage_backend.hh"

#include <cstdint>
#include <string>

class ZipIoStream {
public:
    ZipIoStream();
    ~ZipIoStream();

    ZipIoStream(const ZipIoStream&) = delete;
    ZipIoStream& operator=(const ZipIoStream&) = delete;
    ZipIoStream(ZipIoStream&& other) noexcept;
    ZipIoStream& operator=(ZipIoStream&& other) noexcept;

    // Open a path using the selected backend. mode uses MZ_OPEN_* flags.
    bool open(const std::string& path, int mode, StorageBackend backend = StorageBackend::Posix);
    void close();

    void* handle() const { return stream_; }
    bool is_open() const;
    int64_t tell() const;

private:
    void reset();

    void* stream_ = nullptr;
    void* base_stream_ = nullptr;
    StorageBackend backend_ = StorageBackend::Posix;
};

// Backward-compatible alias.
using ZipIoBackend = StorageBackend;

inline constexpr StorageBackend ZipIoBackend_Local = StorageBackend::Posix;
inline constexpr StorageBackend ZipIoBackend_XrdCl = StorageBackend::XrdCl;
inline constexpr StorageBackend ZipIoBackend_S3 = StorageBackend::S3;

bool zip_io_xrdcl_available();
bool zip_io_s3_available();
bool zip_io_http_available();
