#pragma once

#include <string>

enum class PackageSourceKind {
    None,
    Tar,
    Rpm,
};

// True when the argument is a package archive (local file or http(s) URL), not a directory.
bool is_package_source_uri(const std::string& uri, PackageSourceKind* kind_out = nullptr);

inline bool is_http_url(const std::string& uri) {
    return uri.rfind("http://", 0) == 0 || uri.rfind("https://", 0) == 0;
}
