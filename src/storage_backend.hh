#pragma once

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>

enum class StorageBackend {
    Posix,
    XrdCl,
    S3,
    Http,
};

inline bool storage_backend_available(StorageBackend backend) {
    switch (backend) {
    case StorageBackend::Posix:
        return true;
    case StorageBackend::XrdCl:
#ifdef HAVE_XRDCL_STORAGE
        return true;
#else
        return false;
#endif
    case StorageBackend::S3:
#ifdef HAVE_S3_STORAGE
        return true;
#else
        return false;
#endif
    case StorageBackend::Http:
#ifdef HAVE_HTTP_ZIP_IO
        return true;
#else
        return false;
#endif
    }
    return false;
}

inline StorageBackend detect_storage_backend(const std::string& prefix) {
    if (prefix.rfind("http://", 0) == 0 || prefix.rfind("https://", 0) == 0) {
        return StorageBackend::Http;
    }
    if (prefix.rfind("s3://", 0) == 0) {
        return StorageBackend::S3;
    }
    if (prefix.rfind("root://", 0) == 0 || prefix.rfind("xrd://", 0) == 0) {
        return StorageBackend::XrdCl;
    }
    return StorageBackend::Posix;
}

// Accept common typos like root:/host/... (single slash after the colon).
inline std::string normalize_storage_uri(std::string uri) {
    if (uri.rfind("root:/", 0) == 0 && uri.rfind("root://", 0) != 0) {
        uri = "root://" + uri.substr(6);
    } else if (uri.rfind("xrd:/", 0) == 0 && uri.rfind("xrd://", 0) != 0) {
        uri = "xrd://" + uri.substr(5);
    }
    return uri;
}

inline std::optional<StorageBackend> parse_storage_backend_name(const std::string& name) {
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower == "posix" || lower == "local") {
        return StorageBackend::Posix;
    }
    if (lower == "xrdcl" || lower == "xrootd" || lower == "xrd") {
        return StorageBackend::XrdCl;
    }
    if (lower == "s3") {
        return StorageBackend::S3;
    }
    if (lower == "http" || lower == "https") {
        return StorageBackend::Http;
    }
    if (lower == "auto") {
        return std::nullopt;
    }
    return std::nullopt;
}

inline const char* storage_backend_name(StorageBackend backend) {
    switch (backend) {
    case StorageBackend::Posix:
        return "posix";
    case StorageBackend::XrdCl:
        return "xrdcl";
    case StorageBackend::S3:
        return "s3";
    case StorageBackend::Http:
        return "http";
    }
    return "unknown";
}

namespace detail {

inline std::string ensure_trailing_slash(std::string path) {
    if (!path.empty() && path.back() != '/') {
        path += '/';
    }
    return path;
}

}  // namespace detail

inline std::string join_storage_path(const std::string& prefix,
                                     const std::string& name,
                                     const std::string& filename = std::string()) {
    std::string result = detail::ensure_trailing_slash(prefix);
    result += name;
    if (!filename.empty()) {
        result = detail::ensure_trailing_slash(result);
        result += filename;
    } else {
        result = detail::ensure_trailing_slash(result);
    }
    return result;
}

struct ArchiveLocation {
    StorageBackend backend = StorageBackend::Posix;
    std::string prefix;
    std::string name;

    std::string dir_path() const { return join_storage_path(prefix, name); }

    std::string file_path(const std::string& filename) const {
        return join_storage_path(prefix, name, filename);
    }
};

inline ArchiveLocation resolve_archive_location(const std::string& prefix,
                                                const std::string& name,
                                                std::optional<StorageBackend> forced_backend =
                                                    std::nullopt) {
    ArchiveLocation loc;
    loc.prefix = prefix;
    loc.name = name;
    loc.backend = forced_backend.value_or(detect_storage_backend(prefix));
    return loc;
}
