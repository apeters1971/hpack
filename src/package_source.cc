#include "package_source.hh"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace {

bool ends_with_ci(const std::string& value, const std::string& suffix) {
    if (value.size() < suffix.size()) {
        return false;
    }
    const size_t start = value.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(value[start + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

PackageSourceKind kind_from_extension(const std::string& path) {
    if (ends_with_ci(path, ".rpm")) {
        return PackageSourceKind::Rpm;
    }
    if (ends_with_ci(path, ".tar") || ends_with_ci(path, ".tar.gz") ||
        ends_with_ci(path, ".tgz") || ends_with_ci(path, ".tar.bz2") ||
        ends_with_ci(path, ".tbz") || ends_with_ci(path, ".tar.xz") ||
        ends_with_ci(path, ".txz")) {
        return PackageSourceKind::Tar;
    }
    return PackageSourceKind::None;
}

PackageSourceKind sniff_local_magic(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return PackageSourceKind::None;
    }
    unsigned char magic[6] = {};
    in.read(reinterpret_cast<char*>(magic), sizeof(magic));
    if (magic[0] == 0xed && magic[1] == 0xab && magic[2] == 0xee &&
        magic[3] == 0xdb) {
        return PackageSourceKind::Rpm;
    }
    if (magic[0] == 0x1f && magic[1] == 0x8b) {
        return PackageSourceKind::Tar;
    }
    if (magic[0] == 'B' && magic[1] == 'Z' && magic[2] == 'h') {
        return PackageSourceKind::Tar;
    }
    if (magic[0] == 0xfd && magic[1] == '7' && magic[2] == 'z' &&
        magic[3] == 'X' && magic[4] == 'Z') {
        return PackageSourceKind::Tar;
    }
    if (std::memcmp(magic, "ustar", 5) == 0) {
        return PackageSourceKind::Tar;
    }
    // tar "./././LongLink" or plain tar block
    if (magic[0] >= '0' && magic[0] <= '7') {
        return PackageSourceKind::Tar;
    }
    return PackageSourceKind::None;
}

}  // namespace

bool is_package_source_uri(const std::string& uri, PackageSourceKind* kind_out) {
    PackageSourceKind kind = PackageSourceKind::None;

    if (is_http_url(uri)) {
        kind = kind_from_extension(uri);
        // Strip query string for extension check.
        if (kind == PackageSourceKind::None) {
            const auto q = uri.find('?');
            if (q != std::string::npos) {
                kind = kind_from_extension(uri.substr(0, q));
            }
        }
    } else {
        const fs::path path(uri);
        std::error_code ec;
        if (!fs::exists(path, ec) || fs::is_directory(path, ec)) {
            kind = PackageSourceKind::None;
        } else {
            kind = kind_from_extension(path.filename().string());
            if (kind == PackageSourceKind::None) {
                kind = sniff_local_magic(path);
            }
        }
    }

    if (kind_out) {
        *kind_out = kind;
    }
    return kind != PackageSourceKind::None;
}
