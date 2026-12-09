#define FUSE_USE_VERSION 35
#include "fuse_client.hh"
#include "capsule_format.hh"

#include <fuse3/fuse.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <errno.h>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <filesystem>
#include <chrono>
#include <dirent.h>
#include "zip_reader.hh"
#include "zip_io.hh"
#include "zip_volumes.hh"
#include "raw_serve.hh"

#include <cpp-httplib/httplib.h>

namespace fs = std::filesystem;

namespace {

struct VersionInfo {
    std::string mount_dir;
    uint64_t min_size_bytes = 0;
    fs::path cache_dir;
    std::unique_ptr<ZipVolumeSet> zip_volumes;
    std::mutex zip_mu;
    std::unordered_map<std::string, bool> dir_exists_cache;
    std::unordered_map<std::string, std::vector<std::pair<std::string, bool>>> dir_entries_cache;
    std::unordered_map<std::string, std::vector<std::pair<std::string, bool>>> mount_dir_entries_cache; // rel dir -> entries
    std::unordered_map<std::string, uint64_t> zip_file_sizes; // file path -> size
    bool zip_index_built = false;
    std::unordered_map<std::string, struct stat> attr_cache; // relative path -> stat
};

std::string g_server;
std::string g_cache_dir_name = "rpack";
std::mutex g_mount_mu;
std::map<std::string, std::shared_ptr<VersionInfo>> g_mounted;  // key -> info
std::mutex g_attr_mu;
std::unordered_map<std::string, struct stat> g_attr_cache;
std::unordered_map<std::string, std::vector<std::pair<std::string, bool>>> g_mount_dir_entries_cache; // key: version+relpath

fs::path cache_base() {
    if (geteuid() == 0) {
        return fs::path("/var/cache") / g_cache_dir_name;
    }
    const char* home = getenv("HOME");
    if (home && *home) {
        return fs::path(home) / ".cache" / g_cache_dir_name;
    }
    return fs::temp_directory_path() / (g_cache_dir_name + "-cache");
}

std::vector<std::string> split_components(const std::string &p) {
    std::vector<std::string> comps;
    std::string cur;
    for (char c : p) {
        if (c == '/') {
            if (!cur.empty()) {
                comps.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) comps.push_back(cur);
    return comps;
}

bool is_mounted_path(const std::string &mnt) {
    std::ifstream mounts("/proc/self/mounts");
    if (!mounts) return false;
    std::string line;
    while (std::getline(mounts, line)) {
        std::istringstream iss(line);
        std::string src, target;
        if (!(iss >> src >> target)) continue;
        if (target == mnt) return true;
    }
    return false;
}

// Return cached entries for a mount directory, populate from filesystem if missing.
std::vector<std::pair<std::string, bool>> &get_mount_entries(const std::string &version_key,
                                                            const std::string &rel_dir,
                                                            const VersionInfo &info) {
    static std::vector<std::pair<std::string, bool>> kEmpty;
    std::string cache_key = version_key + ":" + rel_dir;
    auto itc = g_mount_dir_entries_cache.find(cache_key);
    if (itc == g_mount_dir_entries_cache.end()) {
        fs::path base = info.mount_dir;
        if (rel_dir != "." && !rel_dir.empty()) base /= rel_dir;
        std::vector<std::pair<std::string, bool>> ents;
        DIR *dp = opendir(base.c_str());
        if (!dp) return kEmpty; // mount not ready; allow retry later without caching
        struct dirent *de;
        while ((de = readdir(dp)) != nullptr) {
            std::string name = de->d_name;
            if (name == "." || name == "..") continue;
            bool is_dir = (de->d_type == DT_DIR);
            if (de->d_type == DT_UNKNOWN) {
                is_dir = false;  // avoid stat
            }
            ents.push_back({name, is_dir});
        }
        closedir(dp);
        g_mount_dir_entries_cache[cache_key] = std::move(ents);
        itc = g_mount_dir_entries_cache.find(cache_key);
    }
    return itc->second;
}

ZipVolumeSet* ensure_zip_volumes(VersionInfo& info) {
    std::lock_guard<std::mutex> lk(info.zip_mu);
    return info.zip_volumes.get();
}

void build_zip_index(VersionInfo &info) {
    if (info.zip_index_built) {
        return;
    }
    auto* zv = ensure_zip_volumes(info);
    if (!zv) {
        return;
    }
    for (const std::string& name : zv->entry_names()) {
        std::string norm = name;
        std::replace(norm.begin(), norm.end(), '\\', '/');
        while (!norm.empty() && norm.front() == '/') {
            norm.erase(norm.begin());
        }
        if (norm.empty() || norm.back() == '/') {
            continue;
        }
        info.zip_file_sizes[norm] = zv->get_uncompressed_size(norm);
    }
    info.zip_index_built = true;
}

// List direct children of a relative dir inside zip (dir_rel no leading slash, may be empty for root)
std::vector<std::pair<std::string, bool>> list_zip_dir(const std::string &dir_rel, VersionInfo &info) {
    auto t0 = std::chrono::steady_clock::now();
    auto it_cache = info.dir_entries_cache.find(dir_rel);
    if (it_cache != info.dir_entries_cache.end()) return it_cache->second;

    auto* zv = ensure_zip_volumes(info);
    std::vector<std::pair<std::string, bool>> entries;
    if (!zv) {
        info.dir_entries_cache[dir_rel] = entries;
        return entries;
    }

    build_zip_index(info);

    std::string prefix = dir_rel;
    if (!prefix.empty() && prefix.back() != '/') prefix += '/';
    std::unordered_set<std::string> seen;

    for (const std::string& raw_name : zv->entry_names()) {
        std::string name = raw_name;
        std::replace(name.begin(), name.end(), '\\', '/');
        if (!name.empty() && name.front() == '/') name.erase(name.begin());

        if (!prefix.empty()) {
            if (name.size() <= prefix.size()) continue;
            if (name.compare(0, prefix.size(), prefix) != 0) continue;
            name = name.substr(prefix.size());
        }
        const auto slash = name.find('/');
        const std::string child = (slash == std::string::npos) ? name : name.substr(0, slash);
        if (child.empty()) continue;
        if (seen.insert(child).second) {
            const bool is_dir = (slash != std::string::npos);
            entries.emplace_back(child, is_dir);
        }
    }

    info.dir_entries_cache[dir_rel] = entries;
    auto t1 = std::chrono::steady_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    std::cerr << "[ZIP] list dir '" << dir_rel << "' entries=" << entries.size() << " ms=" << ms << "\n";
    return info.dir_entries_cache[dir_rel];
}

bool zip_stat_path(const std::string &rel_path, VersionInfo &info, uint64_t &size_out, bool &is_file, bool &is_dir) {
    build_zip_index(info);

    std::string norm = rel_path;
    std::replace(norm.begin(), norm.end(), '\\', '/');
    if (!norm.empty() && norm.front() == '/') norm.erase(norm.begin());

    if (info.zip_index_built) {
        auto it = info.zip_file_sizes.find(norm);
        if (it != info.zip_file_sizes.end()) {
            size_out = it->second;
            is_file = true;
            is_dir = false;
            return true;
        }
        std::string prefix = norm;
        if (!prefix.empty() && prefix.back() != '/') prefix += '/';
        for (const auto &kv : info.zip_file_sizes) {
            if (kv.first.compare(0, prefix.size(), prefix) == 0) {
                size_out = 0;
                is_file = false;
                is_dir = true;
                return true;
            }
        }
        return false;
    }

    auto* zv = ensure_zip_volumes(info);
    if (!zv) {
        return false;
    }

    if (zv->file_exists(norm)) {
        size_out = zv->get_uncompressed_size(norm);
        is_file = true;
        is_dir = false;
        return true;
    }

    std::string prefix = norm;
    if (!prefix.empty() && prefix.back() != '/') prefix += '/';
    for (const std::string& raw_name : zv->entry_names()) {
        std::string name = raw_name;
        std::replace(name.begin(), name.end(), '\\', '/');
        if (!name.empty() && name.front() == '/') name.erase(name.begin());
        if (name.compare(0, prefix.size(), prefix) == 0) {
            size_out = 0;
            is_file = false;
            is_dir = true;
            return true;
        }
    }
    return false;
}

std::string join_url(const std::string &base, const std::string &path) {
    if (base.empty()) return path;
    if (path.empty() || path == "/") return base;
    if (base.back() == '/' && path.front() == '/') {
        return base + path.substr(1);
    } else if (base.back() != '/' && path.front() != '/') {
        return base + "/" + path;
    }
    return base + path;
}

std::optional<int> http_read_raw_range(const char *path, char *buf, size_t size, off_t offset) {
    if (size == 0) {
        return 0;
    }

    httplib::Client cli(g_server.c_str());
    cli.set_connection_timeout(10);
    cli.set_read_timeout(300);
    cli.set_write_timeout(300);
    cli.set_follow_location(true);

    const off_t end = offset + static_cast<off_t>(size) - 1;
    const std::string range = "bytes=" + std::to_string(offset) + "-" + std::to_string(end);
    httplib::Headers headers = {
        {kRpackRawContentHeader, kRpackRawContentValue},
        {"Range", range},
    };

    auto res = cli.Get(path, headers);
    if (!res) {
        return std::nullopt;
    }
    if (res->status == 416) {
        return 0;
    }
    if (res->status != 206 && res->status != 200) {
        return std::nullopt;
    }
    if (res->body.empty()) {
        return 0;
    }
    const size_t to_copy = std::min(size, res->body.size());
    std::memcpy(buf, res->body.data(), to_copy);
    return static_cast<int>(to_copy);
}

struct NodeInfo {
    bool is_dir = false;
    uint64_t size = 0;
};

// Very small, tolerant XML extractor for our own PROPFIND responses.
struct PropfindResult {
    NodeInfo self;
    std::vector<std::pair<std::string, NodeInfo>> children;  // name, info
};

std::optional<PropfindResult> propfind(const std::string &path, int depth) {
    PropfindResult result;
    httplib::Client cli(g_server.c_str());
    cli.set_connection_timeout(5);
    cli.set_read_timeout(5);
    cli.set_write_timeout(5);
    cli.set_follow_location(true);
    httplib::Headers headers = {{"Depth", std::to_string(depth)}, {"X-HTTP-Method-Override", "PROPFIND"}};
    auto res = cli.Get(path.c_str(), headers);
    if (!res || (res->status != 207 && res->status != 200)) {
        return std::nullopt;
    }

    const std::string &body = res->body;
    size_t pos = 0;
    auto next_tag = [&](const std::string &tag, size_t start) -> size_t {
        return body.find(tag, start);
    };

    auto extract_text = [&](const std::string &start_tag, const std::string &end_tag, size_t start) -> std::optional<std::pair<std::string, size_t>> {
        auto s = body.find(start_tag, start);
        if (s == std::string::npos) return std::nullopt;
        s += start_tag.size();
        auto e = body.find(end_tag, s);
        if (e == std::string::npos) return std::nullopt;
        return std::make_pair(body.substr(s, e - s), e + end_tag.size());
    };

    int response_index = 0;
    while (true) {
        auto resp_start = next_tag("<d:response", pos);
        if (resp_start == std::string::npos) break;
        auto href_opt = extract_text("<d:href>", "</d:href>", resp_start);
        if (!href_opt) break;
        std::string href = href_opt->first;
        pos = href_opt->second;

        bool is_dir = body.find("<d:collection/>", resp_start) != std::string::npos;
        uint64_t size = 0;
        if (!is_dir) {
            auto sz_opt = extract_text("<d:getcontentlength>", "</d:getcontentlength>", resp_start);
            if (sz_opt) {
                try {
                    size = std::stoull(sz_opt->first);
                } catch (...) {
                    size = 0;
                }
            }
        }

        NodeInfo info{is_dir, size};
        if (response_index == 0) {
            result.self = info;
        } else {
            std::string name = href;
            // Strip trailing slash for dirs.
            if (!name.empty() && name.back() == '/') name.pop_back();
            auto slash = name.find_last_of('/');
            if (slash != std::string::npos) {
                name = name.substr(slash + 1);
            }
            if (!name.empty())
                result.children.push_back({name, info});
        }
        ++response_index;
    }
    return result;
}

uint64_t parse_min_size(const std::string &json) {
    const std::string key = "min_size_bytes";
    auto pos = json.find(key);
    if (pos == std::string::npos) return 0;
    pos = json.find(':', pos);
    if (pos == std::string::npos) return 0;
    pos++;
    while (pos < json.size() && isspace(static_cast<unsigned char>(json[pos]))) pos++;
    size_t end = pos;
    while (end < json.size() && isdigit(static_cast<unsigned char>(json[end]))) end++;
    if (end == pos) return 0;
    try {
        return std::stoull(json.substr(pos, end - pos));
    } catch (...) {
        return 0;
    }
}

std::optional<std::string> ensure_file_from_zip(const std::vector<std::string> &comps, const std::string &rel_path, VersionInfo &info) {
    fs::path out_path = info.cache_dir / "files" / rel_path;
    std::error_code ec;
    fs::create_directories(out_path.parent_path(), ec);
    if (fs::exists(out_path)) {
        // If the cached file is non-empty, reuse it; otherwise redo extraction.
        std::error_code sz_ec;
        auto sz = fs::file_size(out_path, sz_ec);
        if (!sz_ec && sz > 0) return out_path.string();
        fs::remove(out_path, ec);
    }

    auto* zv = ensure_zip_volumes(info);
    if (!zv) {
        return std::nullopt;
    }

    // Normalize candidate name
    std::string norm = rel_path;
    std::replace(norm.begin(), norm.end(), '\\', '/');
    auto strip_leading_slash = [](std::string s) {
        while (!s.empty() && s.front() == '/') s.erase(s.begin());
        return s;
    };
    norm = strip_leading_slash(norm);

    auto t0 = std::chrono::steady_clock::now();
    std::cerr << "[ZIP] resolving entry for " << rel_path << " (norm=" << norm << ")\n";
    if (!zv->extract_file(norm, out_path)) {
        auto t1 = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        std::cerr << "[ZIP] extract FAIL " << norm << " in " << ms << "ms\n";
        return std::nullopt;
    }
    auto t1 = std::chrono::steady_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    std::error_code ec4;
    auto sz = fs::file_size(out_path, ec4);
    std::cerr << "[ZIP] extract OK " << norm << " size=" << (ec4 ? -1 : static_cast<long long>(sz)) << " in " << ms << "ms\n";
    return out_path.string();
}

std::shared_ptr<VersionInfo> ensure_version(const std::vector<std::string> &comps) {
    auto t_start = std::chrono::steady_clock::now();
    if (comps.size() < 3) return nullptr;
    std::string key = comps[0] + "/" + comps[1] + "/" + comps[2];

    {
        std::lock_guard<std::mutex> lk(g_mount_mu);
        auto it = g_mounted.find(key);
        if (it != g_mounted.end()) return it->second;
    }

    fs::path base_dir = cache_base() / comps[0] / comps[1] / comps[2];
    fs::path cache_dir = base_dir;
    std::error_code ec;
    fs::create_directories(cache_dir, ec);

    uint64_t min_size = 0;
    const auto fetch_remote_file = [&](const std::string& remote_rel, const fs::path& local) -> bool {
        if (fs::exists(local)) {
            return true;
        }
        httplib::Client cli(g_server.c_str());
        cli.set_connection_timeout(5);
        cli.set_read_timeout(5);
        cli.set_write_timeout(5);
        cli.set_follow_location(true);
        auto res = cli.Get(remote_rel.c_str());
        if (!res || res->status != 200) {
            return false;
        }
        std::error_code mk_ec;
        fs::create_directories(local.parent_path(), mk_ec);
        const fs::path tmp = local.string() + ".tmp";
        std::ofstream ofs(tmp, std::ios::binary);
        ofs.write(res->body.data(), res->body.size());
        ofs.close();
        if (!ofs) {
            return false;
        }
        fs::rename(tmp, local, ec);
        return !ec;
    };

    const std::string version_prefix = "/" + comps[0] + "/" + comps[1] + "/" + comps[2] + "/";
    if (!fetch_remote_file(version_prefix + capsule::kManifestJson,
                           cache_dir / capsule::kManifestJson)) {
        fetch_remote_file(version_prefix + capsule::kLegacyJson, cache_dir / capsule::kLegacyJson);
    }

    const capsule::Layout layout = capsule::detect_layout_kind(cache_dir);
    const fs::path metadata_path = capsule::metadata_json_path(cache_dir);
    if (fs::exists(metadata_path)) {
        std::ifstream ifs(metadata_path);
        const std::string body((std::istreambuf_iterator<char>(ifs)),
                               std::istreambuf_iterator<char>());
        min_size = parse_min_size(body);
    }

    const fs::path sqsh_rel =
        layout == capsule::Layout::Capsule ? fs::path(capsule::kNamespaceSqsh)
                                             : fs::path(capsule::kLegacySqsh);

    if (layout != capsule::Layout::Capsule) {
        fetch_remote_file(version_prefix + std::string(capsule::kLegacyZipManifest),
                          cache_dir / capsule::kLegacyZipManifest);
    } else {
        fetch_remote_file(version_prefix + std::string(capsule::kPayloadManifest),
                          cache_dir / capsule::kPayloadManifest);
    }

    std::string mount_dir;
    fs::path cache = cache_dir / sqsh_rel;
    if (!fetch_remote_file(version_prefix + sqsh_rel.generic_string(), cache)) {
        return nullptr;
    }

    fs::path mnt = cache_dir / "mnt";
    fs::create_directories(mnt, ec);
    if (!is_mounted_path(mnt.string())) {
        std::string cmd = "mount -t squashfs -o loop,ro '" + cache.string() + "' '" + mnt.string() + "'";
        int rc = std::system(cmd.c_str());
        if (rc == 0 || is_mounted_path(mnt.string())) {
            mount_dir = mnt.string();
        } else {
            // Continue without mount_dir if mount fails
            mount_dir.clear();
        }
    } else {
        mount_dir = mnt.string();
    }

    auto info = std::make_shared<VersionInfo>();
    info->mount_dir = mount_dir;
    info->min_size_bytes = min_size;
    info->cache_dir = cache_dir;

    std::vector<std::string> payload_urls;
    for (const std::string& rel : capsule::discover_payload_relpaths(cache_dir)) {
        payload_urls.push_back(join_url(g_server, version_prefix + rel));
    }
#ifndef HAVE_HTTP_ZIP_IO
    if (!payload_urls.empty()) {
        std::cerr << "[ZIP] remote ZIP access requires libcurl at build time\n";
    }
#else
    if (!payload_urls.empty()) {
        try {
            info->zip_volumes =
                ZipVolumeSet::from_paths(payload_urls, StorageBackend::Http);
        } catch (const std::exception& e) {
            std::cerr << "[ZIP] failed to open remote archive volumes: " << e.what() << "\n";
        }
    }
#endif

    {
        std::lock_guard<std::mutex> lk(g_mount_mu);
        g_mounted[key] = info;
    }
    auto t_end = std::chrono::steady_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_end - t_start).count();
    std::cerr << "[VER] ensure_version " << key << " ms=" << ms
              << " min_size=" << min_size
              << " mount=" << (mount_dir.empty() ? "none" : mount_dir) << "\n";
    return info;
}

int http_getattr(const char *path, struct stat *st, struct fuse_file_info *fi) {
    (void)fi;
    memset(st, 0, sizeof(struct stat));

    auto t0 = std::chrono::steady_clock::now();
    std::vector<std::string> comps = split_components(path);

    if (strcmp(path, "/") == 0) {
        st->st_mode = S_IFDIR | 0555;
        st->st_nlink = 2;
        return 0;
    }

    if (comps.size() >= 3) {
        // For versioned paths, prefer fresh lstat from the mounted image (if available),
        // to avoid stale cached modes such as missing exec bits.
        auto info = ensure_version(comps);
        if (!info) return -EIO;

        // Fast path: if cached extracted file exists, use it
        fs::path cached = info->cache_dir / "files";
        for (size_t i = 3; i < comps.size(); ++i) cached /= comps[i];
        struct stat lst;
        if (lstat(cached.c_str(), &lst) == 0) {
            *st = lst;
            std::lock_guard<std::mutex> lk(g_attr_mu);
            g_attr_cache[path] = lst;
            return 0;
        }

        // Prefer mounted image if available (and avoid ZIP/profind entirely)
        if (!info->mount_dir.empty()) {
            // For the version root itself, return a simple dir stat without lstat
            if (comps.size() == 3) {
                memset(st, 0, sizeof(struct stat));
                st->st_mode = S_IFDIR | 0555;
                st->st_nlink = 2;
                {
                    std::lock_guard<std::mutex> lk(g_attr_mu);
                    g_attr_cache[path] = *st;
                }
                auto t1 = std::chrono::steady_clock::now();
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
                std::cerr << "[GETATTR] mount-root " << path << " ms=" << ms << "\n";
                return 0;
            }

            // For children, derive attrs from cached mount entries (no zip), fallback to lstat if cache empty
            std::string rel_dir;
            for (size_t i = 3; i + 1 < comps.size(); ++i) {
                if (i > 3) rel_dir += "/";
                rel_dir += comps[i];
            }
            // Always lstat real path under the mount to preserve true mode bits (exec, etc.)
            fs::path local = info->mount_dir;
            for (size_t i = 3; i < comps.size(); ++i) local /= comps[i];
            struct stat lst2;
            if (lstat(local.c_str(), &lst2) == 0) {
                *st = lst2;
                {
                    std::lock_guard<std::mutex> lk(g_attr_mu);
                    g_attr_cache[path] = lst2;
                }
                auto t1 = std::chrono::steady_clock::now();
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
                std::cerr << "[GETATTR] mount-fresh " << path << " ms=" << ms << "\n";
                return 0;
            }

            // Fallback: consult cached mount entries if lstat fails
            std::string child = comps.back();
            std::string version_key = comps[0] + "/" + comps[1] + "/" + comps[2];
            auto &ents = get_mount_entries(version_key, rel_dir.empty() ? "." : rel_dir, *info);
            for (const auto &e : ents) {
                if (e.first == child) {
                    memset(st, 0, sizeof(struct stat));
                    st->st_mode = e.second ? (S_IFDIR | 0555) : (S_IFREG | 0444);
                    st->st_nlink = 1;
                    {
                        std::lock_guard<std::mutex> lk(g_attr_mu);
                        g_attr_cache[path] = *st;
                    }
                    auto t1 = std::chrono::steady_clock::now();
                    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
                    std::cerr << "[GETATTR] mount-cache-fallback " << path << " ms=" << ms << "\n";
                    return 0;
                }
            }
        }

        // No ZIP/profind: miss
        auto t1 = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        std::cerr << "[GETATTR] miss " << path << " ms=" << ms << "\n";
        return -ENOENT;
    }

    auto pf = propfind(path, 0);
    if (!pf) return -ENOENT;
    if (pf->self.is_dir) {
        st->st_mode = S_IFDIR | 0555;
        st->st_nlink = 2;
    } else {
        st->st_mode = S_IFREG | 0444;
        st->st_nlink = 1;
        st->st_size = pf->self.size;
    }
    {
        std::lock_guard<std::mutex> lk(g_attr_mu);
        g_attr_cache[path] = *st;
    }
    auto t1 = std::chrono::steady_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    std::cerr << "[GETATTR] root " << path << " ms=" << ms << "\n";
    return 0;
}

int http_readdir(const char *path, void *buf, fuse_fill_dir_t filler, off_t, struct fuse_file_info *, enum fuse_readdir_flags) {
    auto t0 = std::chrono::steady_clock::now();
    filler(buf, ".", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
    filler(buf, "..", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));

    auto comps = split_components(path);
    if (comps.size() >= 3) {
        auto info = ensure_version(comps);
        if (!info) return -EIO;

        // Prefer listing from mounted image if present (even for min_size==0)
        if (!info->mount_dir.empty()) {
            std::string rel_dir;
            if (comps.size() > 3) {
                for (size_t i = 3; i < comps.size(); ++i) {
                    if (i > 3) rel_dir += "/";
                    rel_dir += comps[i];
                }
            } else {
                rel_dir = ".";
            }
            std::string version_key = comps[0] + "/" + comps[1] + "/" + comps[2];
            auto &ents = get_mount_entries(version_key, rel_dir.empty() ? "." : rel_dir, *info);

            for (const auto &child : ents) {
                struct stat st;
                memset(&st, 0, sizeof(st));
                fs::path local = info->mount_dir;
                if (!rel_dir.empty() && rel_dir != ".") local /= rel_dir;
                local /= child.first;
                if (lstat(local.c_str(), &st) != 0) {
                    if (child.second) {
                        st.st_mode = S_IFDIR | 0555;
                    } else {
                        st.st_mode = S_IFREG | 0444;
                    }
                }
                std::string child_path = path;
                if (child_path != "/" && child_path.back() == '/') child_path.pop_back();
                if (child_path == "/") {
                    child_path += child.first;
                } else {
                    child_path += "/" + child.first;
                }
                {
                    std::lock_guard<std::mutex> lk(g_attr_mu);
                    g_attr_cache[child_path] = st;
                }
                filler(buf, child.first.c_str(), &st, 0, static_cast<fuse_fill_dir_flags>(0));
            }

            auto t1 = std::chrono::steady_clock::now();
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
            std::cerr << "[READDIR] mount " << path << " entries=" << ents.size() << " ms=" << ms << "\n";
            return 0;
        }

        // Fallback to zip if no mount available
        std::string rel_dir;
        if (comps.size() > 3) {
            for (size_t i = 3; i < comps.size(); ++i) {
                if (i > 3) rel_dir += "/";
                rel_dir += comps[i];
            }
        }
        auto entries = list_zip_dir(rel_dir, *info);
        for (const auto &child : entries) {
            struct stat st;
            memset(&st, 0, sizeof(st));
            if (child.second) {
                st.st_mode = S_IFDIR | 0555;
            } else {
                st.st_mode = S_IFREG | 0444;
                st.st_size = 0;
            }
            filler(buf, child.first.c_str(), &st, 0, static_cast<fuse_fill_dir_flags>(0));
        }
        auto t1 = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        std::cerr << "[READDIR] zip " << path << " entries=" << entries.size() << " ms=" << ms << " (fallback)\n";
        return 0;
    }

    auto pf = propfind(path, 1);
    if (!pf) return -EIO;
    for (const auto &child : pf->children) {
        struct stat st;
        memset(&st, 0, sizeof(st));
        if (child.second.is_dir) {
            st.st_mode = S_IFDIR | 0555;
        } else {
            st.st_mode = S_IFREG | 0444;
            st.st_size = child.second.size;
        }
        filler(buf, child.first.c_str(), &st, 0, static_cast<fuse_fill_dir_flags>(0));
    }
    auto t1 = std::chrono::steady_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    std::cerr << "[READDIR] root " << path << " entries=" << pf->children.size() << " ms=" << ms << "\n";
    return 0;
}

int http_open(const char *path, struct fuse_file_info *fi) {
    auto t0 = std::chrono::steady_clock::now();
    auto comps = split_components(path);
    if (comps.size() >= 3) {
        auto info = ensure_version(comps);
        if (!info) return -EIO;

        // Prefer mounted file if present
        if (!info->mount_dir.empty()) {
            fs::path local = info->mount_dir;
            for (size_t i = 3; i < comps.size(); ++i) local /= comps[i];
            struct stat st;
            if (lstat(local.c_str(), &st) == 0) {
                if (S_ISDIR(st.st_mode)) return -EISDIR;
                fi->fh = 0;
                auto t1 = std::chrono::steady_clock::now();
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
                std::cerr << "[OPEN] mount path=" << path << " ms=" << ms << "\n";
                return 0;
            }
        }

        // Fallback to zip extraction
        std::string rel;
        for (size_t i = 3; i < comps.size(); ++i) {
            if (i > 3) rel += "/";
            rel += comps[i];
        }
        auto cached = ensure_file_from_zip(comps, rel, *info);
        if (!cached) return -EIO;
        struct stat st;
        if (lstat(cached->c_str(), &st) != 0) return -errno;
        if (S_ISDIR(st.st_mode)) return -EISDIR;
        fi->fh = 0;
        auto t1 = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        std::cerr << "[OPEN] zip path=" << path << " ms=" << ms << "\n";
        return 0;
    }
    auto pf = propfind(path, 0);
    if (!pf || pf->self.is_dir) return -EISDIR;
    fi->fh = 0;
    auto t1 = std::chrono::steady_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    std::cerr << "[OPEN] root path=" << path << " ms=" << ms << "\n";
    return 0;
}

int http_read(const char *path, char *buf, size_t size, off_t offset, struct fuse_file_info *) {
    auto t0 = std::chrono::steady_clock::now();
    auto comps = split_components(path);
    if (comps.size() >= 3) {
        auto info_start = std::chrono::steady_clock::now();
        auto info = ensure_version(comps);
        if (!info) return -EIO;
        auto info_end = std::chrono::steady_clock::now();

        fs::path local = info->mount_dir;
        for (size_t i = 3; i < comps.size(); ++i) local /= comps[i];

        struct stat st;
        bool have_local = (!info->mount_dir.empty() && lstat(local.c_str(), &st) == 0);

        bool use_zip = (info->min_size_bytes == 0);
        if (!use_zip && have_local) {
            use_zip = static_cast<uint64_t>(st.st_size) >= info->min_size_bytes;
        }

        if (!have_local && !use_zip) {
            // Try zip if mount missing
            use_zip = true;
        }

        auto select_end = std::chrono::steady_clock::now();

        auto zip_start = select_end;
        if (use_zip) {
            if (auto raw_bytes = http_read_raw_range(path, buf, size, offset)) {
                auto t1 = std::chrono::steady_clock::now();
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
                std::cerr << "[READ] raw-range path=" << path << " off=" << offset << " size=" << size
                          << " got=" << *raw_bytes << " ms=" << ms << "\n";
                return *raw_bytes;
            }

            std::string rel;
            for (size_t i = 3; i < comps.size(); ++i) {
                if (i > 3) rel += "/";
                rel += comps[i];
            }
            auto cached = ensure_file_from_zip(comps, rel, *info);
            if (!cached) return -EIO;
            local = *cached;
            if (lstat(local.c_str(), &st) != 0) return -errno;
        }
        auto zip_end = std::chrono::steady_clock::now();

        std::ifstream ifs(local, std::ios::binary);
        if (!ifs) return -EIO;
        ifs.seekg(0, std::ios::end);
        std::streampos len = ifs.tellg();
        if (offset >= len) return 0;
        size_t to_copy = std::min<size_t>(size, static_cast<size_t>(len - offset));
        ifs.seekg(offset, std::ios::beg);
        ifs.read(buf, to_copy);
        auto t1 = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        auto ms_info = std::chrono::duration_cast<std::chrono::milliseconds>(info_end - info_start).count();
        auto ms_sel = std::chrono::duration_cast<std::chrono::milliseconds>(select_end - info_end).count();
        auto ms_zip = std::chrono::duration_cast<std::chrono::milliseconds>(zip_end - zip_start).count();
        auto ms_io = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - zip_end).count();
        std::cerr << "[READ] " << (use_zip ? "zip-local" : "mount")
                  << " path=" << path
                  << " off=" << offset << " size=" << size
                  << " len=" << static_cast<size_t>(len)
                  << " ms_total=" << ms
                  << " (ensure_version=" << ms_info
                  << " select=" << ms_sel
                  << " zip_phase=" << ms_zip
                  << " io=" << ms_io << ")\n";
        return static_cast<int>(to_copy);
    }

    httplib::Client cli(g_server.c_str());
    cli.set_follow_location(true);
    auto res = cli.Get(path);
    if (!res || res->status != 200) return -EIO;
    const auto &body = res->body;
    if (static_cast<size_t>(offset) >= body.size()) return 0;
    size_t to_copy = std::min<size_t>(size, body.size() - offset);
    memcpy(buf, body.data() + offset, to_copy);
    auto t1 = std::chrono::steady_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    std::cerr << "[READ] root path=" << path << " off=" << offset << " size=" << size << " ms=" << ms << "\n";
    return static_cast<int>(to_copy);
}

int http_release(const char *path, struct fuse_file_info *fi) {
    (void)fi;
    auto t0 = std::chrono::steady_clock::now();
    auto comps = split_components(path);
    if (comps.size() >= 3) {
        auto info = ensure_version(comps);
        if (info) {
            auto t1 = std::chrono::steady_clock::now();
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
            std::cerr << "[RELEASE] version path=" << path << " ms=" << ms << "\n";
            return 0;
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    std::cerr << "[RELEASE] path=" << path << " ms=" << ms << "\n";
    return 0;
}

// Read-only operations: deny writes/metadata changes
int ro_mkdir(const char *, mode_t) { return -EROFS; }
int ro_mknod(const char *, mode_t, dev_t) { return -EROFS; }
int ro_unlink(const char *) { return -EROFS; }
int ro_rmdir(const char *) { return -EROFS; }
int ro_symlink(const char *, const char *) { return -EROFS; }
int ro_rename(const char *, const char *, unsigned int) { return -EROFS; }
int ro_link(const char *, const char *) { return -EROFS; }
int ro_chmod(const char *, mode_t, struct fuse_file_info *) { return -EROFS; }
int ro_chown(const char *, uid_t, gid_t, struct fuse_file_info *) { return -EROFS; }
int ro_truncate(const char *, off_t, struct fuse_file_info *) { return -EROFS; }
int ro_utimens(const char *, const struct timespec[2], struct fuse_file_info *) { return -EROFS; }
int ro_write(const char *, const char *, size_t, off_t, struct fuse_file_info *) { return -EROFS; }
int ro_create(const char *, mode_t, struct fuse_file_info *) { return -EROFS; }

static struct fuse_operations http_ops;

}  // namespace

int run_httpfs(const std::string& server_url,
               const std::string& mountpoint,
               const HttpFsConfig& config) {
#ifndef HAVE_HTTP_ZIP_IO
    (void)config;
    std::cerr << "rpack mount requires libcurl for remote ZIP range reads; rebuild with libcurl-devel.\n";
    return 1;
#else
    g_server = server_url;
    g_cache_dir_name = config.cache_dir_name.empty() ? "rpack" : config.cache_dir_name;

    http_ops.getattr = http_getattr;
    http_ops.readdir = http_readdir;
    http_ops.open = http_open;
    http_ops.read = http_read;
    http_ops.release = http_release;
    http_ops.mkdir = ro_mkdir;
    http_ops.mknod = ro_mknod;
    http_ops.unlink = ro_unlink;
    http_ops.rmdir = ro_rmdir;
    http_ops.symlink = ro_symlink;
    http_ops.rename = ro_rename;
    http_ops.link = ro_link;
    http_ops.chmod = ro_chmod;
    http_ops.chown = ro_chown;
    http_ops.truncate = ro_truncate;
    http_ops.utimens = ro_utimens;
    http_ops.write = ro_write;
    http_ops.create = ro_create;

    std::vector<const char *> argv;
    argv.push_back("rpack-httpfs");
    argv.push_back(mountpoint.c_str());
    argv.push_back("-f");  // run in foreground
    int argc = static_cast<int>(argv.size());

    fuse_args args = FUSE_ARGS_INIT(argc, const_cast<char **>(argv.data()));
    int ret = fuse_main(args.argc, args.argv, &http_ops, nullptr);
    fuse_opt_free_args(&args);
    return ret;
#endif
}

