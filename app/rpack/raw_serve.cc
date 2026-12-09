#include "raw_serve.hh"

#include "cache_atomic.hh"
#include "capsule_format.hh"
#include "server_cache.hh"
#include "zip_reader.hh"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <optional>
#include <vector>

namespace {

struct MemberPath {
    std::string project;
    std::string package;
    std::string version;
    std::string rel_path;
};

std::vector<std::string> split_path(const std::string& path) {
    std::vector<std::string> parts;
    std::string cur;
    for (char ch : path) {
        if (ch == '/') {
            if (!cur.empty()) {
                parts.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) {
        parts.push_back(cur);
    }
    return parts;
}

std::optional<MemberPath> parse_member_path(const std::string& http_path) {
    std::string path = http_path;
    if (path.empty()) {
        return std::nullopt;
    }
    if (path[0] == '/') {
        path.erase(0, 1);
    }
    if (path.empty()) {
        return std::nullopt;
    }

    const auto parts = split_path(path);
    if (parts.size() < 4) {
        return std::nullopt;
    }

    MemberPath out;
    out.project = parts[0];
    out.package = parts[1];
    out.version = parts[2];
    for (size_t i = 3; i < parts.size(); ++i) {
        if (i > 3) {
            out.rel_path += '/';
        }
        out.rel_path += parts[i];
    }
    if (out.rel_path.empty()) {
        return std::nullopt;
    }
    return out;
}

std::string normalize_zip_path(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    while (!path.empty() && path.front() == '/') {
        path.erase(path.begin());
    }
    return path;
}

bool cache_file_ready(const fs::path& cache_path) {
    std::error_code ec;
    return fs::exists(cache_path, ec) && !ec && fs::file_size(cache_path, ec) > 0 && !ec;
}

bool manifest_matches(const fs::path& cache_version_dir, const VersionCacheFingerprint& expected) {
    VersionCacheFingerprint current;
    if (!read_version_cache_fingerprint(cache_version_dir, current)) {
        return false;
    }
    return current.zip_size == expected.zip_size && current.zip_mtime_ns == expected.zip_mtime_ns;
}

bool ensure_member_extracted(const fs::path& version_dir, const std::string& cache_version_key,
                             const std::string& rel_path, const fs::path& cache_path,
                             const fs::path& cache_rel_path) {
    const fs::path version_cache_dir = cache_path.parent_path().parent_path();
    constexpr int kMaxAttempts = 3;

    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        VersionCacheFingerprint expected_fp;
        if (!ensure_version_cache_valid(version_dir, version_cache_dir, cache_version_key,
                                        &expected_fp)) {
            return false;
        }

        if (cache_file_ready(cache_path)) {
            return true;
        }

        const fs::path zip_path = capsule::primary_payload_path(version_dir);
        std::error_code ec;
        if (!fs::exists(zip_path, ec)) {
            return false;
        }

        CacheFileLock entry_lock(cache_entry_lock_path(cache_path));
        if (!entry_lock) {
            return false;
        }

        if (cache_file_ready(cache_path)) {
            return true;
        }

        if (!manifest_matches(version_cache_dir, expected_fp)) {
            continue;
        }

        const std::string norm = normalize_zip_path(rel_path);
        fs::create_directories(cache_path.parent_path(), ec);
        ZipReader zip_reader(zip_path);
        if (!zip_reader.file_exists(norm)) {
            return false;
        }

        const fs::path tmp_path = unique_temp_path(cache_path);
        fs::remove(tmp_path, ec);
        if (!zip_reader.extract_file(norm, tmp_path)) {
            fs::remove(tmp_path, ec);
            return false;
        }

        fsync_parent_path(tmp_path);

        if (!manifest_matches(version_cache_dir, expected_fp)) {
            fs::remove(tmp_path, ec);
            continue;
        }

        if (!atomic_publish_file(tmp_path, cache_path)) {
            fs::remove(tmp_path, ec);
            if (cache_file_ready(cache_path)) {
                return true;
            }
            return false;
        }

        if (!manifest_matches(version_cache_dir, expected_fp)) {
            fs::remove(cache_path, ec);
            continue;
        }

        const uint64_t extracted_size = fs::file_size(cache_path, ec);
        if (!ec && extracted_size > 0) {
            cache_on_file_created(cache_rel_path, extracted_size);
        }

        std::cerr << "[RAW] extracted " << rel_path << " -> " << cache_path << "\n";
        return true;
    }

    return cache_file_ready(cache_path);
}

}  // namespace

bool request_wants_raw_content(const httplib::Request& req) {
    if (!req.has_header(kRpackRawContentHeader)) {
        return false;
    }
    std::string value = req.get_header_value(kRpackRawContentHeader);
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value == kRpackRawContentValue;
}

bool try_serve_raw_member(const fs::path& software_root, const httplib::Request& req,
                          httplib::Response& res, bool head_only) {
    if (!request_wants_raw_content(req)) {
        return false;
    }

    const auto member = parse_member_path(req.path);
    if (!member) {
        res.status = 404;
        res.set_content("Not found", "text/plain");
        return true;
    }

    const fs::path version_dir =
        software_root / member->project / member->package / member->version;
    std::error_code ec;
    if (!fs::exists(version_dir, ec) || !fs::is_directory(version_dir, ec)) {
        res.status = 404;
        res.set_content("Not found", "text/plain");
        return true;
    }

    const fs::path cache_root = server_cache_root();
    const std::string cache_version_key =
        member->project + "/" + member->package + "/" + member->version;
    const fs::path cache_path = cache_root / cache_version_key / "files" / member->rel_path;
    const fs::path cache_rel_path = fs::path(cache_version_key) / "files" / member->rel_path;

    if (!ensure_member_extracted(version_dir, cache_version_key, member->rel_path, cache_path,
                                 cache_rel_path)) {
        res.status = 404;
        res.set_content("Not found", "text/plain");
        return true;
    }

    cache_on_file_accessed(cache_rel_path);
    serve_file_response(cache_path, req, res, head_only);
    return true;
}
