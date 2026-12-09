#include "archive_paths.hh"
#include "hpurge_apply.hh"
#include "hdup_sqfs.h"
#include "storage_io.hh"
#include "storage_sync.hh"
#include "xrdcl_prepare.hh"
#include "zip_volumes.hh"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct PathInfo {
    std::string path;
    bool in_zip = false;
    bool in_sqsh = false;
    uint64_t zip_bytes = 0;
    uint64_t sqsh_bytes = 0;
};

static std::string to_lower(std::string value) {
    for (char& ch : value) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return value;
}

static std::string normalize_rel_path(std::string path) {
    while (!path.empty() && path.front() == '/') {
        path.erase(path.begin());
    }
    return path;
}

static bool path_contains_ci(const std::string& path, const std::string& needle) {
    return to_lower(path).find(to_lower(needle)) != std::string::npos;
}

static bool path_equals(const std::string& path, const std::string& exact) {
    return path == normalize_rel_path(exact);
}

static bool path_under_prefix(const std::string& path, const std::string& prefix) {
    const std::string norm = normalize_rel_path(prefix);
    if (path == norm) {
        return true;
    }
    if (path.size() > norm.size() && path.compare(0, norm.size(), norm) == 0 &&
        path[norm.size()] == '/') {
        return true;
    }
    return false;
}

static std::string format_bytes(uint64_t bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int unit = 0;
    double size = static_cast<double>(bytes);
    while (size >= 1024.0 && unit < 4) {
        size /= 1024.0;
        ++unit;
    }
    std::ostringstream oss;
    oss.setf(std::ios::fixed);
    oss.precision(unit == 0 ? 0 : 2);
    oss << size << " " << units[unit];
    return oss.str();
}

static void print_usage(const char* prog) {
    std::cerr
        << "Usage: " << prog << " <archive_prefix> <archive_name> [options]\n"
        << "\n"
        << "List or remove paths from an existing hpack archive (ZIP + SquashFS).\n"
        << "Default is dry-run; pass --apply to rewrite the archive in place.\n"
        << "\n"
        << "Options:\n"
        << "  --match=TEXT       Remove paths whose relative path contains TEXT (repeatable)\n"
        << "  --path=REL_PATH    Remove an exact relative path (repeatable)\n"
        << "  --apply            Rewrite archive.sqsh and archive.zip without matched paths\n"
        << "  --remote           Fetch SquashFS/metadata for remote archive prefixes\n"
        << "  --authz=TOKEN      Append ?authz=TOKEN to each root:// or xrd:// ZIP open\n"
        << "  --min-size=N       Override min_size_bytes (default: archive.json)\n"
        << "  -h, --help         Show this help message\n"
        << "\n"
        << "Example:\n"
        << "  " << prog << " /L home-backup --match=cernbox\n"
        << "  " << prog << " /L home-backup --match=cernbox --apply\n";
}

static std::unordered_set<std::string> collect_all_paths(const ArchiveLocation& archive_loc,
                                                         const ArchiveLocation& zip_loc,
                                                         bool remote_mode,
                                                         uint64_t min_size_bytes,
                                                         std::unordered_map<std::string, PathInfo>& out) {
    std::unordered_set<std::string> all_paths;

    ZipVolumeSet zip(zip_loc);
    for (const std::string& name : zip.entry_names()) {
        PathInfo info;
        info.path = name;
        info.in_zip = true;
        info.zip_bytes = zip.get_uncompressed_size(name);
        out[name] = info;
        all_paths.insert(name);
    }

    const fs::path remote_cache =
        fs::temp_directory_path() /
        ("hpurge_scan_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(remote_cache);

    fs::path sqsh_path = capsule::namespace_sqsh_path(fs::path(archive_loc.dir_path()));
    if (archive_loc.backend != StorageBackend::Posix || remote_mode) {
        const fs::path local = remote_cache / "namespace.sqsh";
        if (!capsule::fetch_namespace_sqsh_file(archive_loc, local)) {
            throw std::runtime_error("failed to fetch SquashFS image");
        }
        sqsh_path = local;
    }

    struct ListCtx {
        std::unordered_map<std::string, PathInfo>* out = nullptr;
        std::unordered_set<std::string>* all_paths = nullptr;
    } ctx{&out, &all_paths};

    const auto list_cb = +[](void* user, const char* path, uint64_t size, int is_dir) -> int {
        (void)is_dir;
        auto* c = static_cast<ListCtx*>(user);
        auto& info = (*c->out)[path];
        info.path = path;
        info.in_sqsh = true;
        info.sqsh_bytes = size;
        c->all_paths->insert(path);
        return 0;
    };

#ifdef HAVE_SQUASHFS_NG
    if (hdup_sqfs_list_paths(sqsh_path.c_str(), list_cb, &ctx) != 0) {
        throw std::runtime_error("failed to list SquashFS paths");
    }
#else
    (void)min_size_bytes;
    throw std::runtime_error("hpurge requires a build with squashfs-tools-ng");
#endif

    std::error_code ec;
    fs::remove_all(remote_cache, ec);
    return all_paths;
}

static std::unordered_set<std::string> select_purge_paths(
    const std::unordered_set<std::string>& all_paths,
    const std::vector<std::string>& match_substrings,
    const std::vector<std::string>& exact_paths) {
    std::unordered_set<std::string> purge;
    std::unordered_set<std::string> dir_prefixes;

    for (const auto& exact : exact_paths) {
        const std::string norm = normalize_rel_path(exact);
        dir_prefixes.insert(norm);
    }

    for (const auto& path : all_paths) {
        bool selected = false;
        for (const auto& exact : exact_paths) {
            if (path_equals(path, exact) || path_under_prefix(path, exact)) {
                selected = true;
                break;
            }
        }
        if (!selected) {
            for (const auto& needle : match_substrings) {
                if (path_contains_ci(path, needle)) {
                    selected = true;
                    dir_prefixes.insert(path);
                    break;
                }
            }
        }
        if (selected) {
            purge.insert(path);
        }
    }

    for (const auto& path : all_paths) {
        for (const auto& prefix : dir_prefixes) {
            if (path_under_prefix(path, prefix)) {
                purge.insert(path);
            }
        }
    }

    return purge;
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    bool apply = false;
    bool remote_mode = false;
    bool min_size_cli = false;
    uint64_t min_size_bytes = 0;
    std::vector<std::string> match_substrings;
    std::vector<std::string> exact_paths;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        }
        if (arg == "--apply") {
            apply = true;
            continue;
        }
        bool authz_parse_error = false;
        if (parse_authz_cli_arg(arg, &authz_parse_error)) {
            if (authz_parse_error) {
                return 1;
            }
            continue;
        }
        if (arg == "--remote") {
            remote_mode = true;
            continue;
        }
        if (arg.rfind("--match=", 0) == 0) {
            const std::string value = arg.substr(8);
            if (value.empty()) {
                std::cerr << "Error: --match= requires a value\n";
                return 1;
            }
            match_substrings.push_back(value);
            continue;
        }
        if (arg.rfind("--path=", 0) == 0) {
            const std::string value = normalize_rel_path(arg.substr(7));
            if (value.empty()) {
                std::cerr << "Error: --path= requires a value\n";
                return 1;
            }
            exact_paths.push_back(value);
            continue;
        }
        if (arg.rfind("--min-size=", 0) == 0) {
            try {
                min_size_bytes = std::stoull(arg.substr(11));
                min_size_cli = true;
            } catch (...) {
                std::cerr << "Error: invalid --min-size value\n";
                return 1;
            }
            continue;
        }
        if (arg[0] == '-') {
            std::cerr << "Error: unknown option: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    std::vector<std::string> positional;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--apply" || arg == "--remote" || arg.rfind("--authz=", 0) == 0 ||
            arg.rfind("--match=", 0) == 0 || arg.rfind("--path=", 0) == 0 ||
            arg.rfind("--min-size=", 0) == 0 || arg == "-h" || arg == "--help") {
            continue;
        }
        positional.push_back(arg);
    }

    if (positional.size() != 2) {
        std::cerr << "Error: archive_prefix and archive_name are required\n";
        print_usage(argv[0]);
        return 1;
    }

    if (match_substrings.empty() && exact_paths.empty()) {
        std::cerr << "Error: specify at least one --match=TEXT or --path=REL_PATH\n";
        return 1;
    }

    if (!validate_archive_name(positional[1])) {
        return 1;
    }

    ArchiveLocation archive_loc = resolve_archive(positional[0], positional[1]);
    ArchiveLocation zip_loc = resolve_zip_location(archive_loc, std::nullopt);
    if (!validate_remote_cli_option(archive_loc, remote_mode, &zip_loc)) {
        return 1;
    }
    if (!archive_storage_exists(archive_loc, &zip_loc)) {
        std::cerr << "Error: archive not found: " << archive_loc.dir_path() << "\n";
        return 1;
    }

    if (!min_size_cli) {
        const fs::path json_dir = fs::path(archive_loc.dir_path());
        if (auto configured = read_archive_json_uint64(json_dir, "min_size_bytes")) {
            min_size_bytes = *configured;
        }
    }

    try {
        std::unordered_map<std::string, PathInfo> catalog;
        const auto all_paths =
            collect_all_paths(archive_loc, zip_loc, remote_mode, min_size_bytes, catalog);
        const auto purge_paths =
            select_purge_paths(all_paths, match_substrings, exact_paths);

        if (purge_paths.empty()) {
            std::cout << "No matching paths found.\n";
            return 0;
        }

        uint64_t zip_total = 0;
        uint64_t sqsh_total = 0;
        std::vector<std::string> sorted(purge_paths.begin(), purge_paths.end());
        std::sort(sorted.begin(), sorted.end());

        std::cout << "Matched " << sorted.size() << " path(s):\n";
        for (const auto& path : sorted) {
            const auto it = catalog.find(path);
            const PathInfo info = it != catalog.end() ? it->second : PathInfo{.path = path};
            zip_total += info.zip_bytes;
            sqsh_total += info.sqsh_bytes;
            std::cout << "  " << path;
            if (info.in_zip) {
                std::cout << "  zip=" << format_bytes(info.zip_bytes);
            }
            if (info.in_sqsh) {
                std::cout << "  sqsh=" << format_bytes(info.sqsh_bytes);
            }
            std::cout << "\n";
        }
        std::cout << "Total ZIP payload: " << format_bytes(zip_total) << "\n";
        std::cout << "Total SquashFS metadata size: " << format_bytes(sqsh_total) << "\n";

        if (!apply) {
            std::cout << "Dry run only; re-run with --apply to rewrite the archive.\n";
            return 0;
        }

        if (!hpurge_apply(archive_loc, zip_loc, purge_paths, min_size_bytes, remote_mode)) {
            return 1;
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
