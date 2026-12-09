#include "server_cache.hh"

#include "cache_atomic.hh"
#include "capsule_format.hh"

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <vector>

namespace {

constexpr uint64_t kDefaultMaxBytes = 10ULL * 1024 * 1024 * 1024;
constexpr const char* kLruIndexName = ".rpack-lru";
constexpr const char* kVersionManifestName = ".rpack-version";
constexpr const char* kLruLockName = ".rpack-lru.lock";
constexpr const char* kVersionLockName = ".rpack-version.lock";

uint64_t g_max_bytes_override = 0;
bool g_max_bytes_override_set = false;

uint64_t unix_now() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

bool parse_uint64(const std::string& text, uint64_t& out) {
    if (text.empty()) {
        return false;
    }
    try {
        out = std::stoull(text);
        return true;
    } catch (...) {
        return false;
    }
}

uint64_t file_mtime_ns(const fs::path& path) {
    std::error_code ec;
    const auto ft = fs::last_write_time(path, ec);
    if (ec) {
        return 0;
    }
    const auto ns = std::chrono::time_point_cast<std::chrono::nanoseconds>(ft)
                        .time_since_epoch()
                        .count();
    return static_cast<uint64_t>(ns);
}

bool archive_zip_fingerprint(const fs::path& version_dir, VersionCacheFingerprint& out) {
    const fs::path zip_path = capsule::primary_payload_path(version_dir);
    std::error_code ec;
    if (!fs::exists(zip_path, ec) || ec) {
        return false;
    }
    out.zip_size = fs::file_size(zip_path, ec);
    if (ec) {
        return false;
    }
    out.zip_mtime_ns = file_mtime_ns(zip_path);
    return out.zip_size > 0;
}

std::string version_manifest_text(const VersionCacheFingerprint& fp) {
    std::ostringstream oss;
    oss << "size=" << fp.zip_size << "\n";
    oss << "mtime_ns=" << fp.zip_mtime_ns << "\n";
    return oss.str();
}

bool parse_version_manifest_text(const std::string& text, VersionCacheFingerprint& out) {
    out = {};
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = line.substr(0, eq);
        const std::string value = line.substr(eq + 1);
        if (key == "size") {
            parse_uint64(value, out.zip_size);
        } else if (key == "mtime_ns") {
            parse_uint64(value, out.zip_mtime_ns);
        }
    }
    return out.zip_size > 0;
}

bool read_version_manifest_file(const fs::path& manifest_path, VersionCacheFingerprint& out) {
    std::ifstream in(manifest_path);
    if (!in) {
        return false;
    }
    std::ostringstream oss;
    oss << in.rdbuf();
    return parse_version_manifest_text(oss.str(), out);
}

bool write_version_manifest(const fs::path& cache_version_dir,
                            const VersionCacheFingerprint& fp) {
    std::error_code ec;
    fs::create_directories(cache_version_dir, ec);
    return atomic_write_text(cache_version_dir / kVersionManifestName,
                             version_manifest_text(fp));
}

struct LruEntry {
    std::string relpath;
    uint64_t size = 0;
    uint64_t last_access = 0;
};

fs::path lru_index_path() {
    return server_cache_root() / kLruIndexName;
}

bool load_lru_index(std::vector<LruEntry>& entries, uint64_t& total_bytes) {
    entries.clear();
    total_bytes = 0;
    std::ifstream in(lru_index_path());
    if (!in) {
        return true;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::istringstream iss(line);
        LruEntry entry;
        if (!(iss >> entry.relpath >> entry.size >> entry.last_access)) {
            continue;
        }
        entries.push_back(std::move(entry));
        total_bytes += entries.back().size;
    }
    return true;
}

bool save_lru_index_unlocked(const std::vector<LruEntry>& entries) {
    const fs::path index_path = lru_index_path();
    std::ostringstream body;
    body << "# relpath size last_access_unix\n";
    for (const auto& entry : entries) {
        body << entry.relpath << '\t' << entry.size << '\t' << entry.last_access << '\n';
    }
    return atomic_write_text(index_path, body.str());
}

void remove_empty_parents(const fs::path& start, const fs::path& stop_at) {
    fs::path cur = start;
    std::error_code ec;
    while (!cur.empty() && cur != stop_at) {
        if (!fs::is_directory(cur, ec) || ec) {
            break;
        }
        if (!fs::is_empty(cur, ec) || ec) {
            break;
        }
        fs::remove(cur, ec);
        cur = cur.parent_path();
    }
}

void remove_index_entries_with_prefix(std::vector<LruEntry>& entries, const std::string& prefix) {
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [&](const LruEntry& entry) {
                                     if (prefix.empty()) {
                                         return true;
                                     }
                                     if (entry.relpath == prefix) {
                                         return true;
                                     }
                                     if (entry.relpath.size() > prefix.size() &&
                                         entry.relpath.compare(0, prefix.size(), prefix) == 0 &&
                                         entry.relpath[prefix.size()] == '/') {
                                         return true;
                                     }
                                     return false;
                                 }),
                  entries.end());
}

void delete_cached_file(const fs::path& cache_root, const std::string& relpath) {
    const fs::path abs = cache_root / relpath;
    std::error_code ec;
    fs::remove(abs, ec);
    fs::remove(cache_entry_lock_path(abs), ec);
    remove_empty_parents(abs.parent_path(), cache_root);
}

void evict_until_fits(std::vector<LruEntry>& entries, uint64_t& total_bytes, uint64_t max_bytes,
                      uint64_t incoming_bytes) {
    if (max_bytes == 0) {
        return;
    }
    if (total_bytes + incoming_bytes <= max_bytes) {
        return;
    }

    std::sort(entries.begin(), entries.end(),
              [](const LruEntry& a, const LruEntry& b) { return a.last_access < b.last_access; });

    const fs::path cache_root = server_cache_root();
    uint64_t need = total_bytes + incoming_bytes - max_bytes;
    size_t idx = 0;
    while (need > 0 && idx < entries.size()) {
        const auto& entry = entries[idx];
        delete_cached_file(cache_root, entry.relpath);
        if (entry.size <= need) {
            need -= entry.size;
        } else {
            need = 0;
        }
        if (entry.size <= total_bytes) {
            total_bytes -= entry.size;
        } else {
            total_bytes = 0;
        }
        ++idx;
    }
    if (idx > 0) {
        entries.erase(entries.begin(), entries.begin() + static_cast<std::ptrdiff_t>(idx));
    }
}

bool fingerprints_match(const VersionCacheFingerprint& a, const VersionCacheFingerprint& b) {
    return a.zip_size == b.zip_size && a.zip_mtime_ns == b.zip_mtime_ns;
}

}  // namespace

bool server_cache_parse_byte_size(const std::string& value, uint64_t& out) {
    if (value.empty()) {
        return false;
    }
    size_t pos = 0;
    while (pos < value.size() && std::isdigit(static_cast<unsigned char>(value[pos]))) {
        ++pos;
    }
    if (pos == 0) {
        return false;
    }
    try {
        out = std::stoull(value.substr(0, pos));
    } catch (...) {
        return false;
    }
    uint64_t multiplier = 1;
    if (pos < value.size()) {
        switch (std::toupper(static_cast<unsigned char>(value[pos]))) {
            case 'K': multiplier = 1024ULL; break;
            case 'M': multiplier = 1024ULL * 1024; break;
            case 'G': multiplier = 1024ULL * 1024 * 1024; break;
            default: return false;
        }
        if (pos + 1 != value.size()) {
            return false;
        }
    }
    if (out > std::numeric_limits<uint64_t>::max() / multiplier) {
        return false;
    }
    out *= multiplier;
    return true;
}

fs::path server_cache_root() {
    if (const char* env = std::getenv("RPACK_SERVER_CACHE"); env != nullptr && env[0] != '\0') {
        return fs::path(env);
    }
    if (const char* tmp = std::getenv("HPACK_TMPDIR"); tmp != nullptr && tmp[0] != '\0') {
        return fs::path(tmp) / "rpack-server";
    }
    if (geteuid() == 0) {
        return fs::path("/var/cache/rpack-server");
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        return fs::path(home) / ".cache" / "rpack-server";
    }
    return fs::temp_directory_path() / "rpack-server-cache";
}

uint64_t server_cache_max_bytes() {
    if (g_max_bytes_override_set) {
        return g_max_bytes_override;
    }
    if (const char* env = std::getenv("RPACK_SERVER_CACHE_MAX"); env != nullptr && env[0] != '\0') {
        uint64_t parsed = 0;
        if (server_cache_parse_byte_size(env, parsed)) {
            return parsed;
        }
    }
    return kDefaultMaxBytes;
}

void server_cache_set_max_bytes(uint64_t bytes) {
    g_max_bytes_override = bytes;
    g_max_bytes_override_set = true;
}

fs::path cache_entry_lock_path(const fs::path& cache_file_path) {
    return fs::path(cache_file_path.string() + ".lock");
}

fs::path cache_lru_lock_path() {
    return server_cache_root() / kLruLockName;
}

fs::path cache_version_lock_path(const fs::path& cache_version_dir) {
    return cache_version_dir / kVersionLockName;
}

bool read_version_cache_fingerprint(const fs::path& cache_version_dir,
                                      VersionCacheFingerprint& out) {
    return read_version_manifest_file(cache_version_dir / kVersionManifestName, out);
}

bool ensure_version_cache_valid(const fs::path& version_dir, const fs::path& cache_version_dir,
                                const std::string& cache_version_key,
                                VersionCacheFingerprint* fingerprint_out) {
    VersionCacheFingerprint zip_fp;
    if (!archive_zip_fingerprint(version_dir, zip_fp)) {
        return false;
    }

    CacheFileLock version_lock(cache_version_lock_path(cache_version_dir));
    if (!version_lock) {
        return false;
    }

    VersionCacheFingerprint cached_fp;
    const bool have_manifest = read_version_cache_fingerprint(cache_version_dir, cached_fp);
    if (have_manifest && fingerprints_match(cached_fp, zip_fp)) {
        if (fingerprint_out) {
            *fingerprint_out = zip_fp;
        }
        return true;
    }

    {
        CacheFileLock lru_lock(cache_lru_lock_path());
        if (!lru_lock) {
            return false;
        }

        std::vector<LruEntry> entries;
        uint64_t total_bytes = 0;
        load_lru_index(entries, total_bytes);
        remove_index_entries_with_prefix(entries, cache_version_key);
        save_lru_index_unlocked(entries);
    }

    std::error_code ec;
    if (fs::exists(cache_version_dir, ec)) {
        fs::remove_all(cache_version_dir, ec);
    }
    if (!write_version_manifest(cache_version_dir, zip_fp)) {
        return false;
    }

    if (fingerprint_out) {
        *fingerprint_out = zip_fp;
    }
    return true;
}

void cache_on_file_created(const fs::path& cache_rel_path, uint64_t size) {
    if (size == 0) {
        return;
    }
    const std::string relpath = cache_rel_path.generic_string();
    const uint64_t now = unix_now();
    const uint64_t max_bytes = server_cache_max_bytes();

    CacheFileLock lru_lock(cache_lru_lock_path());
    if (!lru_lock) {
        return;
    }

    std::vector<LruEntry> entries;
    uint64_t total_bytes = 0;
    load_lru_index(entries, total_bytes);

    for (auto& entry : entries) {
        if (entry.relpath == relpath) {
            if (entry.size <= total_bytes) {
                total_bytes -= entry.size;
            }
            entry.size = size;
            entry.last_access = now;
            total_bytes += size;
            evict_until_fits(entries, total_bytes, max_bytes, 0);
            save_lru_index_unlocked(entries);
            return;
        }
    }

    evict_until_fits(entries, total_bytes, max_bytes, size);
    entries.push_back(LruEntry{relpath, size, now});
    total_bytes += size;
    save_lru_index_unlocked(entries);
}

void cache_on_file_accessed(const fs::path& cache_rel_path) {
    const std::string relpath = cache_rel_path.generic_string();
    const uint64_t now = unix_now();

    CacheFileLock lru_lock(cache_lru_lock_path());
    if (!lru_lock) {
        return;
    }

    std::vector<LruEntry> entries;
    uint64_t total_bytes = 0;
    load_lru_index(entries, total_bytes);
    for (auto& entry : entries) {
        if (entry.relpath == relpath) {
            entry.last_access = now;
            save_lru_index_unlocked(entries);
            return;
        }
    }

    std::error_code ec;
    const fs::path abs = server_cache_root() / cache_rel_path;
    if (fs::exists(abs, ec) && !ec) {
        const uint64_t size = fs::file_size(abs, ec);
        if (!ec && size > 0) {
            entries.push_back(LruEntry{relpath, size, now});
            save_lru_index_unlocked(entries);
        }
    }
}

int cache_clean_all() {
    CacheFileLock lru_lock(cache_lru_lock_path());
    if (!lru_lock) {
        return 1;
    }

    const fs::path root = server_cache_root();
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    return ec ? 1 : 0;
}

int cache_clean_prefix(const fs::path& prefix_rel) {
    const std::string prefix = prefix_rel.generic_string();

    CacheFileLock lru_lock(cache_lru_lock_path());
    if (!lru_lock) {
        return 1;
    }

    const fs::path root = server_cache_root();
    const fs::path target = root / prefix_rel;
    std::error_code ec;
    if (fs::exists(target, ec)) {
        CacheFileLock version_lock(cache_version_lock_path(target));
        fs::remove_all(target, ec);
    }

    std::vector<LruEntry> entries;
    uint64_t total_bytes = 0;
    load_lru_index(entries, total_bytes);
    remove_index_entries_with_prefix(entries, prefix);
    save_lru_index_unlocked(entries);
    return 0;
}

static std::string format_bytes(uint64_t bytes) {
    static const char* units[] = {"B", "K", "M", "G", "T"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < 5) {
        value /= 1024.0;
        ++unit;
    }
    std::ostringstream oss;
    oss << std::fixed;
    if (unit == 0) {
        oss << static_cast<uint64_t>(value) << units[unit];
    } else {
        oss << std::setprecision(1) << value << units[unit];
    }
    return oss.str();
}

void cache_print_status(std::ostream& out) {
    const fs::path root = server_cache_root();
    const uint64_t max_bytes = server_cache_max_bytes();

    CacheFileLock lru_lock(cache_lru_lock_path());
    if (!lru_lock) {
        out << "cache-root: " << root << "\n";
        out << "error: could not acquire cache lock\n";
        return;
    }

    std::vector<LruEntry> entries;
    uint64_t total_bytes = 0;
    load_lru_index(entries, total_bytes);

    out << "cache-root: " << root << "\n";
    out << "entries: " << entries.size() << "\n";
    out << "tracked-bytes: " << format_bytes(total_bytes) << " (" << total_bytes << ")\n";
    if (max_bytes == 0) {
        out << "quota: unlimited\n";
    } else {
        out << "quota: " << format_bytes(max_bytes) << " (" << max_bytes << ")\n";
    }

    std::error_code ec;
    if (fs::exists(root, ec)) {
        uint64_t disk_bytes = 0;
        for (const auto& entry : fs::recursive_directory_iterator(root, ec)) {
            if (ec) {
                break;
            }
            const auto name = entry.path().filename().string();
            if (name == kLruIndexName || name == kVersionManifestName ||
                name == kLruLockName || name == kVersionLockName ||
                name.find(".tmp.") != std::string::npos || name.find(".lock") != std::string::npos) {
                continue;
            }
            if (entry.is_regular_file(ec)) {
                disk_bytes += fs::file_size(entry.path(), ec);
            }
        }
        out << "on-disk-bytes: " << format_bytes(disk_bytes) << " (" << disk_bytes << ")\n";
    }
}
