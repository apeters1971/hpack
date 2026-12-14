/************************************************************************
 * HPACK - CERN  Filesystem Backup Tool                                   *
 * Copyright (C) 2025 CERN/Switzerland                                  *
 *                                                                      *
 * This program is free software: you can redistribute it and/or modify *
 * it under the terms of the GNU General Public License as published by *
 * the Free Software Foundation, either version 3 of the License, or    *
 * (at your option) any later version.                                  *
 *                                                                      *
 * This program is distributed in the hope that it will be useful,      *
 * but WITHOUT ANY WARRANTY; without even the implied warranty of       *
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the        *
 * GNU General Public License for more details.                         *
 *                                                                      *
 * You should have received a copy of the GNU General Public License    *
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.*
 ************************************************************************/

/**
 * hunpack.cc
 *
 * A command-line tool to restore a sparse backup created by hpack.
 * It extracts files from a SquashFS image and decompresses Zstandard-compressed
 * files from a ZIP archive, restoring the original filesystem tree.
 *
 * The tool processes files in parallel using a fixed buffer size for memory efficiency,
 * restores original access/modification times, and shows a progress bar.
 *
 * Usage:
 *   hunpack <archive_prefix> <archive_name> <target_dir> [options]  # Extract files
 *   hunpack <archive_prefix> <archive_name> -l                       # List contents
 *   hunpack <archive_prefix> <archive_name> -li                      # List contents with details
 *
 * Arguments:
 *   archive_prefix      Directory where archives are stored (e.g. /backup/)
 *   archive_name        Archive name; must not contain '/' (e.g. myarchive)
 *   target_dir          Directory where files will be restored (for extraction mode)
 *
 * Options:
 *   --min-size=N_BYTES  Minimum file size in bytes to override from ZIP archive
 *                      (smaller files are kept from SquashFS image; default: read
 *                      from archive.json min_size_bytes when not specified)
 *   -e EXTRACT_FILE     Only extract files/directories listed in EXTRACT_FILE
 *                      (supports regular expressions)
 *   -f, --force         Force extraction even if target directory exists
 *   -l                  List contents of the SquashFS image
 *   -li                 List contents with detailed inode information
 *   -h, --help          Show this help message
 *
 * Examples:
 *   # Extract all files
 *   ./hunpack /backup/ myarchive /restored/data/ --min-size=4096
 *
 *   # List contents
 *   ./hunpack /backup/ myarchive -l
 *
 *   # List contents with details
 *   ./hunpack /backup/ myarchive -li
 *
 * The process:
 * 1. Extracts the sparse file structure from the SquashFS image
 * 2. For each file in parallel:
 *    - Skips files smaller than --min-size
 *    - Reads compressed data from ZIP archive in fixed-size chunks
 *    - Decompresses using Zstandard streaming decompression
 *    - Writes decompressed data to target file
 *    - Restores original modification time from the ZIP entry metadata
 * 3. Displays real-time progress during extraction
 */

#include <iostream>
#include <filesystem>
#include <cstdlib>
#include <vector>
#include <thread>
#include <mutex>
#include <fstream>
#include <atomic>
#include <iomanip>
#include <sys/stat.h>
#include <fcntl.h>
#include <optional>
#include <regex>
#include <sstream>
#include <chrono>
#include <optional>
#include <set>
#include <vector>
#include <memory>
#include <unordered_set>
#include "zip_volumes.hh"
#include "archive_paths.hh"
#include "storage_io.hh"
#include "storage_sync.hh"
#include "xrdcl_prepare.hh"
#include "s3_object_mode.hh"
#include "temp_dir.hh"
#include "sqfs_classic_compat.h"

namespace fs = std::filesystem;

extern std::recursive_mutex cout_mutex;
size_t min_file_size = 0;

struct ZipPathSets {
    std::unordered_set<std::string> primary;
    std::unordered_set<std::string> base;

    size_t total() const { return primary.size() + base.size(); }
};

void print_usage(const char* program_name) {
    std::cerr << "Usage:\n"
              << "  " << program_name << " <archive_prefix> <archive_name> <target_dir> [options]\n"
              << "  " << program_name << " <archive_prefix> <archive_name> -l\n"
              << "  " << program_name << " <archive_prefix> <archive_name> -li\n"
              << "\n"
              << "A tool to restore backups created by hpack. It extracts files from a SquashFS image\n"
              << "and decompresses Zstandard-compressed files from a ZIP archive, restoring the original\n"
              << "filesystem tree.\n"
              << "\n"
              << "Arguments:\n"
              << "  archive_prefix      Directory where archives are stored (e.g. /backup/)\n"
              << "  archive_name        Archive name; must not contain '/' (e.g. myarchive)\n"
              << "  target_dir          Directory where files will be restored, or s3://bucket/prefix/ for S3 object restore\n"
              << "  --min-size=N_BYTES  Minimum file size in bytes to override from ZIP archive\n"
              << "                      (default: min_size_bytes from archive.json)\n"
              << "  --base <prefix> <name>  Full backup archive for incremental restore\n"
              << "                      (auto-detected from archive.json if omitted)\n"
              << "  -e EXTRACT_FILE     Only extract files/directories listed in EXTRACT_FILE\n"
              << "                      (supports regular expressions)\n"
              << "  -f, --force         Force extraction even if target directory exists\n"
              << "  -l                  List contents of the SquashFS image\n"
              << "  -li                 List contents with detailed inode information\n"
              << "  --remote           Fetch SquashFS/metadata from remote archive_prefix\n"
              << "  --remote=URI       Fetch SquashFS/metadata from remote URI (same as hpack --remote=URI)\n"
              << "  --zip-prefix=URI   ZIP volume prefix (default: archive_prefix or archive.json)\n"
              << "  --authz=TOKEN      Append ?authz=TOKEN to each root:// or xrd:// ZIP open\n"
              << "  --zip-base-prefix=URI  ZIP prefix for --base archive (default: base prefix or archive.json)\n"
              << "  --storage-backend=NAME  Storage backend: posix, xrdcl, s3, or auto\n"
              << "  -h, --help          Show this help message\n"
              << "\n"
              << "Examples:\n"
              << "  ./hunpack /backup/ myarchive /restore/data/\n"
              << "  ./hunpack /backup/ myarchive s3://mybucket/restored/\n"
              << "  ./hunpack /backup/ incr /restore/data/ --base /backup/ full\n";
}

void print_progress_bar(const std::string& title, size_t done, size_t total) {
    double progress = (total == 0) ? 1.0 : static_cast<double>(done) / total;
    int bar_width = 40;
    int pos = static_cast<int>(bar_width * progress);

    std::lock_guard<std::recursive_mutex> lock(cout_mutex);

    std::cout << "\r" << title << ": [";
    for (int i = 0; i < bar_width; ++i) {
        if (i < pos)
            std::cout << "\033[42m \033[0m";  // green block
        else
            std::cout << "\033[100m \033[0m";  // gray block
    }
    std::cout << "] ";

    std::cout << std::fixed << std::setprecision(1) << (progress * 100.0) << "% ";
    std::cout << done << "/" << total << " files   " << std::flush;
}

ZipPathSets build_zip_path_sets(const fs::path& target_dir,
                                const std::vector<std::string>& files,
                                const ZipVolumeSet& primary,
                                const ZipVolumeSet* base) {
    ZipPathSets sets;

    for (const auto& file : files) {
        const fs::path output_path = target_dir / file;
        std::error_code ec;
        const auto size = fs::file_size(output_path, ec);
        if (ec || size < min_file_size) {
            continue;
        }

        if (primary.volume_index(file)) {
            sets.primary.insert(file);
            continue;
        }
        if (base != nullptr && base->volume_index(file)) {
            sets.base.insert(file);
        }
    }

    return sets;
}

void run_zip_extraction(ZipVolumeSet* primary,
                        ZipVolumeSet* base,
                        const ZipPathSets& paths,
                        const fs::path& target_dir) {
    const size_t total_files = paths.total();
    if (total_files == 0) {
        return;
    }

    std::atomic<size_t> done_files{0};
    std::atomic<bool> extraction_done{false};
    std::thread progress_thread([&]() {
        while (!extraction_done.load(std::memory_order_acquire)) {
            print_progress_bar("Decompressing", done_files.load(std::memory_order_relaxed),
                               total_files);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });

    std::vector<std::thread> workers;
    std::atomic<bool> ok{true};

    if (!paths.primary.empty()) {
        workers.emplace_back([&]() {
            if (!primary->extract_matching(paths.primary, target_dir, &done_files)) {
                ok = false;
            }
        });
    }
    if (base != nullptr && !paths.base.empty()) {
        workers.emplace_back([&]() {
            if (!base->extract_matching(paths.base, target_dir, &done_files)) {
                ok = false;
            }
        });
    }

    for (auto& worker : workers) {
        worker.join();
    }

    extraction_done.store(true, std::memory_order_release);
    progress_thread.join();
    print_progress_bar("Decompressing", total_files, total_files);

    if (!ok) {
        throw std::runtime_error("Failed to extract one or more files from ZIP archive");
    }
}

// Read patterns from extract list file
std::vector<std::regex> read_patterns(const fs::path& extract_list_path) {
    std::vector<std::regex> patterns;
    std::ifstream list_file(extract_list_path);
    std::string line;

    while (std::getline(list_file, line)) {
        // Skip empty lines and comments
        if (line.empty() || line[0] == '#') {
            continue;
        }

        try {
            patterns.emplace_back(line, std::regex::extended);
        } catch (const std::regex_error& e) {
            std::cerr << "Warning: Invalid regex pattern '" << line << "': " << e.what() << "\n";
        }
    }

    return patterns;
}

static void patch_sqsh_for_classic_unsquashfs(const fs::path& sqsh_file) {
    sqfs_patch_superblock_for_classic_unsquashfs(sqsh_file.c_str());
}

// Get list of files from squashfs image
std::vector<std::string> get_squashfs_files(const fs::path& sqsh_file) {
    std::vector<std::string> files;

    patch_sqsh_for_classic_unsquashfs(sqsh_file);
    // Run unsquashfs -l to get file list
    FILE* pipe = popen(("unsquashfs -l " + sqsh_file.string()).c_str(), "r");
    if (!pipe) {
        throw std::runtime_error("Failed to run unsquashfs -l");
    }

    char buffer[4096];
    std::string output;

    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        output += buffer;
    }

    pclose(pipe);

    // Parse output and extract file paths
    std::istringstream iss(output);
    std::string line;
    bool skip_header = true;

    while (std::getline(iss, line)) {
        if (skip_header) {
            if (line.find("squashfs-root") != std::string::npos) {
                skip_header = false;
            }
            continue;
        }

        // Remove "squashfs-root" prefix and leading/trailing whitespace
        if (line.substr(0, 13) == "squashfs-root") {
            std::string path = line.substr(13);
            // Trim leading/trailing whitespace and slashes
            path.erase(0, path.find_first_not_of(" /"));
            if (!path.empty()) {
                files.push_back(path);
            }
        }
    }

    return files;
}

// Create temporary extract list file with matched files
fs::path create_matched_extract_list(const std::vector<std::regex>& patterns,
                                   const std::vector<std::string>& files) {
    fs::path temp_list = fs::temp_directory_path() / ("extract_list_" + 
        std::to_string(std::chrono::system_clock::now().time_since_epoch().count()));

    std::ofstream out_file(temp_list);
    std::set<std::string> matched_files;  // Use set to avoid duplicates

    for (const auto& file : files) {
        for (const auto& pattern : patterns) {
            if (std::regex_match(file, pattern)) {
                matched_files.insert(file);
                break;
            }
        }
    }

    for (const auto& file : matched_files) {
        out_file << file << '\n';
    }

    return temp_list;
}

// Print the contents of squashfs image, removing squashfs-root prefix
void list_squashfs_contents(const fs::path& sqsh_file, bool show_inodes) {
    patch_sqsh_for_classic_unsquashfs(sqsh_file);
    std::string cmd = "unsquashfs -n -l";  // Add -n to prevent extraction
    if (show_inodes) {
        cmd = "unsquashfs -n -li";  // Add -n to prevent extraction
    }
    cmd += " " + sqsh_file.string();

    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) {
        throw std::runtime_error("Failed to run " + cmd);
    }

    char buffer[4096];
    bool skip_header = true;

    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        std::string line(buffer);
        
        // Skip header until we find squashfs-root
        if (skip_header) {
            if (line.find("squashfs-root") != std::string::npos) {
                skip_header = false;
            }
            continue;
        }

        // Remove squashfs-root prefix and clean up the path
        size_t pos = line.find("squashfs-root");
        if (pos != std::string::npos) {
            if (show_inodes) {
                // For -li format, preserve the inode info before the path
                std::string prefix = line.substr(0, pos);
                std::string path = line.substr(pos + 13);
                // Trim leading whitespace and slashes from path
                path.erase(0, path.find_first_not_of(" /"));
                if (!path.empty()) {
                    std::cout << prefix << path;  // path already includes newline
                }
            } else {
                // For -l format, just show the path
                std::string path = line.substr(pos + 13);
                // Trim leading whitespace and slashes
                path.erase(0, path.find_first_not_of(" /"));
                if (!path.empty()) {
                    std::cout << path;  // path already includes newline
                }
            }
        }
    }

    pclose(pipe);
}

// Process deletions from archive.deleted file
void process_deletions(const fs::path& deleted_file, const fs::path& target_dir) {
    if (!fs::exists(deleted_file)) {
        return;
    }

    std::cout << "Processing deletions from archive.deleted...\n";
    std::ifstream deleted_list(deleted_file);
    std::string line;
    size_t deleted_count = 0;

    while (std::getline(deleted_list, line)) {
        if (line.empty()) continue;

        fs::path delete_path = target_dir / line;
        bool is_dir = line.back() == '/';  // Directories end with /

        try {
            if (is_dir) {
                if (fs::exists(delete_path)) {
                    if (fs::remove(delete_path)) {  // remove() returns true if the file was deleted
                        deleted_count++;
                    } else {
                        std::cerr << "Warning: Failed to delete directory " << delete_path << "\n";
                    }
                }
            } else {
                if (fs::exists(delete_path)) {
                    if (fs::remove(delete_path)) {  // remove() returns true if the file was deleted
                        deleted_count++;
                    } else {
                        std::cerr << "Warning: Failed to delete file " << delete_path << "\n";
                    }
                }
            }
        } catch (const std::exception& e) {
            std::cerr << "Warning: Failed to delete " << delete_path << ": " << e.what() << "\n";
        }
    }

    if (deleted_count > 0) {
        std::cout << "✅ Deleted " << deleted_count << " items.\n";
    }
}

// Add helper function for timing
std::string format_duration(std::chrono::steady_clock::duration duration) {
    auto seconds = std::chrono::duration_cast<std::chrono::seconds>(duration).count();
    auto minutes = seconds / 60;
    seconds %= 60;
    if (minutes > 0) {
        return std::to_string(minutes) + "m " + std::to_string(seconds) + "s";
    }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count() % 1000;
    if (seconds > 0) {
        return std::to_string(seconds) + "." + std::to_string(ms/100) + "s";
    }
    return std::to_string(ms) + "ms";
}

bool extract_squashfs(const fs::path& sqsh_file, const fs::path& target_dir,
                      bool force = false) {
    patch_sqsh_for_classic_unsquashfs(sqsh_file);
    std::string cmd = "unsquashfs";
    if (force) {
        cmd += " -f";
    }
    cmd += " -d '" + target_dir.string() + "' '" + sqsh_file.string() + "'";
    return std::system(cmd.c_str()) == 0;
}

void overlay_directory(const fs::path& src_dir, const fs::path& target_dir) {
    std::string cmd = "cp -a '" + src_dir.string() + "/.' '" + target_dir.string() + "/'";
    if (std::system(cmd.c_str()) != 0) {
        throw std::runtime_error("Failed to overlay incremental files onto restore target");
    }
}

std::optional<fs::path> read_reference_archive(const fs::path& archive_dir) {
    fs::path json_path = capsule::metadata_json_path(archive_dir);
    if (!fs::exists(json_path)) {
        return std::nullopt;
    }

    std::ifstream json_file(json_path);
    if (!json_file) {
        return std::nullopt;
    }

    std::string content((std::istreambuf_iterator<char>(json_file)),
                        std::istreambuf_iterator<char>());

    const std::string key = "\"reference_archive\": \"";
    auto pos = content.find(key);
    if (pos == std::string::npos) {
        return std::nullopt;
    }

    pos += key.size();
    auto end = content.find('"', pos);
    if (end == std::string::npos) {
        return std::nullopt;
    }

    fs::path ref = content.substr(pos, end - pos);
    if (!fs::exists(ref) || !fs::is_directory(ref)) {
        return std::nullopt;
    }
    return ref;
}

void collect_regular_files(const fs::path& root_dir, std::vector<std::string>& files) {
    for (const auto& entry : fs::recursive_directory_iterator(root_dir)) {
        if (fs::is_regular_file(entry.path())) {
            files.emplace_back(fs::relative(entry.path(), root_dir).string());
        }
    }
}

struct DirTimes {
    fs::path path;
    struct timespec atim;
    struct timespec mtim;
};

void capture_directory_times(const fs::path& root_dir, std::vector<DirTimes>& saved) {
    saved.clear();

    struct stat root_st{};
    if (stat(root_dir.c_str(), &root_st) == 0) {
        saved.push_back({root_dir, root_st.st_atim, root_st.st_mtim});
    }

    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(root_dir, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_directory()) {
            continue;
        }

        struct stat st{};
        if (stat(entry.path().c_str(), &st) != 0) {
            continue;
        }
        saved.push_back({entry.path(), st.st_atim, st.st_mtim});
    }
}

void restore_directory_times(const std::vector<DirTimes>& saved) {
    for (const auto& dir : saved) {
        if (!fs::exists(dir.path)) {
            continue;
        }

        struct timespec times[2] = {dir.atim, dir.mtim};
        if (utimensat(AT_FDCWD, dir.path.c_str(), times, 0) != 0) {
            std::cerr << "Warning: failed to restore timestamps for directory "
                      << dir.path << "\n";
        }
    }
}

bool validate_archive_dir(const ArchiveLocation& location,
                          const char* label,
                          const ArchiveLocation* zip_loc = nullptr) {
    if (!archive_storage_exists(location, zip_loc)) {
        std::cerr << "Error: Required archive files are missing in " << label
                  << " archive: " << location.dir_path() << "\n";
        return false;
    }
    return true;
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    ArchiveLocation archive_loc;
    ArchiveLocation zip_loc;
    ArchiveLocation base_loc;
    ArchiveLocation base_zip_loc;
    bool has_base = false;
    std::optional<StorageBackend> storage_backend_override;
    bool remote_mode = false;
    std::optional<std::string> zip_prefix_override;
    std::optional<std::string> zip_base_prefix_override;
    fs::path sqsh_file;
    ScopedTempDirectory remote_cache;

    fs::path target_dir;
    fs::path extract_list_path;
    fs::path temp_extract_list;
    fs::path temp_overlay_dir;
    bool list_only = false;
    bool show_inodes = false;
    bool force_mode = false;
    bool min_size_cli = false;

    std::vector<std::string> positional;
    for (int i = 1; i < argc; i++) {
        std::string opt(argv[i]);
        if (opt == "-l") {
            list_only = true;
        } else if (opt == "-li") {
            list_only = true;
            show_inodes = true;
        } else if (opt == "-f" || opt == "--force") {
            force_mode = true;
        } else if (opt == "-h" || opt == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (opt.rfind("--min-size=", 0) == 0) {
            min_file_size = std::stoul(opt.substr(11));
            min_size_cli = true;
        } else if (opt == "-e") {
            if (i + 1 >= argc) {
                std::cerr << "Error: -e option requires a file path argument\n";
                return EXIT_FAILURE;
            }
            extract_list_path = argv[++i];
            if (!fs::exists(extract_list_path)) {
                std::cerr << "Error: Extract list file not found: " << extract_list_path << "\n";
                return EXIT_FAILURE;
            }
        } else if (opt == "--base") {
            if (i + 2 >= argc) {
                std::cerr << "Error: --base requires <archive_prefix> <archive_name>\n";
                return EXIT_FAILURE;
            }
            const std::string base_prefix = argv[++i];
            const std::string base_name = argv[++i];
            if (!validate_archive_name(base_name, "Base archive name")) {
                return EXIT_FAILURE;
            }
            base_loc = resolve_archive(base_prefix, base_name, storage_backend_override);
            has_base = true;
        } else {
            bool authz_parse_error = false;
            bool remote_parse_error = false;
            if (parse_authz_cli_arg(opt, &authz_parse_error)) {
                if (authz_parse_error) {
                    return EXIT_FAILURE;
                }
            } else if (parse_remote_cli_arg(opt, &remote_mode, &zip_prefix_override, &remote_parse_error)) {
                if (remote_parse_error) {
                    return EXIT_FAILURE;
                }
            } else if (opt.rfind("--zip-prefix=", 0) == 0) {
            const std::string value = normalize_storage_uri(opt.substr(13));
            if (value.empty()) {
                std::cerr << "Error: Invalid value for --zip-prefix\n";
                return EXIT_FAILURE;
            }
            if (zip_prefix_override) {
                std::cerr << "Error: remote ZIP prefix specified more than once "
                             "(use only one of --remote=URI and --zip-prefix=URI).\n";
                return EXIT_FAILURE;
            }
            zip_prefix_override = value;
        } else if (opt.rfind("--zip-base-prefix=", 0) == 0) {
            const std::string value = opt.substr(18);
            if (value.empty()) {
                std::cerr << "Error: Invalid value for --zip-base-prefix\n";
                return EXIT_FAILURE;
            }
            zip_base_prefix_override = value;
        } else if (opt.rfind("--storage-backend=", 0) == 0) {
            const std::string value = opt.substr(18);
            if (value != "auto") {
                auto parsed = parse_storage_backend_option(value);
                if (!parsed) {
                    std::cerr << "Error: Invalid value for --storage-backend\n";
                    return EXIT_FAILURE;
                }
                storage_backend_override = parsed;
            }
        } else if (opt[0] == '-') {
            std::cerr << "Error: Unknown option: " << opt << "\n";
            print_usage(argv[0]);
            return EXIT_FAILURE;
        } else {
            positional.push_back(opt);
        }
        }
    }

    if (positional.size() < 2) {
        std::cerr << "Error: archive_prefix and archive_name are required\n";
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    if (!validate_archive_name(positional[1])) {
        return EXIT_FAILURE;
    }

    archive_loc = resolve_archive(positional[0], positional[1], storage_backend_override);
    if (!validate_storage_backend(archive_loc.backend)) {
        return EXIT_FAILURE;
    }

    zip_loc = resolve_zip_location(archive_loc, zip_prefix_override, std::nullopt,
                                   storage_backend_override);
    if (!validate_storage_backend(zip_loc.backend)) {
        return EXIT_FAILURE;
    }
    if (!validate_remote_cli_option(archive_loc, remote_mode, &zip_loc)) {
        return EXIT_FAILURE;
    }

    const bool fetch_metadata =
        archive_metadata_staging(archive_loc, remote_mode, zip_loc);
    const ArchiveLocation metadata_remote_loc =
        archive_metadata_remote_loc(archive_loc, remote_mode, zip_loc);

    if (!list_only) {
        if (positional.size() < 3) {
            std::cerr << "Error: Target directory is required for extraction\n";
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
        target_dir = positional[2];
    }

    if (!validate_archive_dir(archive_loc, "archive", &zip_loc)) {
        return EXIT_FAILURE;
    }

    if (!fetch_metadata) {
        sqsh_file = capsule::namespace_sqsh_path(fs::path(archive_loc.dir_path()));
    } else {
        remote_cache = ScopedTempDirectory("hunpack_cache_");
        if (!remote_cache.valid()) {
            std::cerr << "Error: Failed to create temporary cache directory\n";
            return EXIT_FAILURE;
        }
        if (!storage_fetch_staged_artifacts(metadata_remote_loc, remote_cache.path())) {
            std::cerr << "Error: Failed to fetch archive artifacts from remote storage\n";
            return EXIT_FAILURE;
        }
        sqsh_file = capsule::namespace_sqsh_path(remote_cache.path());
        if (!fs::exists(sqsh_file)) {
            std::cerr << "Error: namespace SquashFS image not found in remote archive\n";
            return EXIT_FAILURE;
        }
        if (!zip_prefix_override) {
            zip_loc = resolve_zip_location(archive_loc, std::nullopt, remote_cache.path(),
                                           storage_backend_override);
            if (!validate_storage_backend(zip_loc.backend)) {
                return EXIT_FAILURE;
            }
        }
    }

    const fs::path remote_cache_dir = remote_cache.valid() ? remote_cache.path() : fs::path{};

    if (!min_size_cli && !list_only) {
        const fs::path json_dir =
            fetch_metadata ? remote_cache_dir : fs::path(archive_loc.dir_path());
        if (auto configured = read_archive_json_uint64(json_dir, "min_size_bytes")) {
            min_file_size = *configured;
            std::cout << "Using min_size_bytes from archive.json: " << min_file_size << "\n";
        }
    }

    if (!has_base) {
        const fs::path json_dir =
            fetch_metadata ? remote_cache_dir : fs::path(archive_loc.dir_path());
        if (auto ref = read_reference_archive(json_dir)) {
            const fs::path ref_path = *ref;
            base_loc.name = ref_path.filename().string();
            base_loc.prefix = ref_path.parent_path().string();
            if (!base_loc.prefix.empty() && base_loc.prefix.back() != '/') {
                base_loc.prefix += '/';
            }
            base_loc.backend = storage_backend_override.value_or(
                detect_storage_backend(base_loc.prefix));
            has_base = true;
            std::cout << "Using base archive from archive.json: " << base_loc.dir_path() << "\n";
        }
    }

    const bool chain_restore = has_base;
    if (chain_restore) {
        base_zip_loc = resolve_zip_location(base_loc, zip_base_prefix_override, std::nullopt,
                                            storage_backend_override);
        if (!validate_storage_backend(base_zip_loc.backend)) {
            return EXIT_FAILURE;
        }
        if (!validate_archive_dir(base_loc, "base", &base_zip_loc)) {
            return EXIT_FAILURE;
        }
    }
    if (chain_restore && !extract_list_path.empty()) {
        std::cerr << "Error: Selective extraction (-e) is not supported with --base incremental restore\n";
        return EXIT_FAILURE;
    }

    // If -l flag is present, just list contents and exit
    if (list_only) {
        try {
            list_squashfs_contents(sqsh_file, show_inodes);
            return EXIT_SUCCESS;
        } catch (const std::exception& e) {
            std::cerr << "Error: " << e.what() << "\n";
            return EXIT_FAILURE;
        }
    }

#ifdef HAVE_S3_STORAGE
    {
        const std::string target_arg = positional[2];
        const bool s3_target = is_s3_uri(target_arg);
        const fs::path json_dir =
            fetch_metadata ? remote_cache_dir : fs::path(archive_loc.dir_path());
        bool object_mode_archive = false;
        const fs::path json_path = capsule::metadata_json_path(json_dir);
        if (fs::exists(json_path)) {
            std::ifstream in(json_path);
            const std::string content((std::istreambuf_iterator<char>(in)),
                                      std::istreambuf_iterator<char>());
            object_mode_archive = content.find("\"object_mode\": true") != std::string::npos;
        }

        if (s3_target || object_mode_archive) {
            if (!s3_target) {
                std::cerr << "Error: S3 object-mode archive requires an s3:// destination URI\n";
                return EXIT_FAILURE;
            }
            if (!object_mode_archive) {
                std::cerr << "Error: Restoring to s3:// requires an S3 object-mode archive\n";
                return EXIT_FAILURE;
            }
            if (chain_restore) {
                std::cerr << "Error: S3 object restore does not support --base incremental restore\n";
                return EXIT_FAILURE;
            }
            if (!extract_list_path.empty()) {
                std::cerr << "Error: S3 object restore does not support selective extraction (-e)\n";
                return EXIT_FAILURE;
            }
            const int rc = hunpack_s3_object_mode(archive_loc, zip_loc, sqsh_file, target_arg,
                                                  fetch_metadata, false);
            return rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
        }
    }
#endif

    if (fs::exists(target_dir) && !force_mode) {
        std::cerr << "Error: Target directory already exists. Use -f or --force to overwrite.\n";
        return EXIT_FAILURE;
    }

    try {
        // If extract list is provided, process regex patterns
        if (!extract_list_path.empty()) {
            std::cout << "Reading patterns from extract list...\n";
            auto patterns = read_patterns(extract_list_path);
            if (patterns.empty()) {
                std::cerr << "Error: No valid patterns found in extract list\n";
                return EXIT_FAILURE;
            }

            std::cout << "Getting file list from squashfs image...\n";
            auto squashfs_files = get_squashfs_files(sqsh_file);
            
            std::cout << "Matching patterns against file list...\n";
            temp_extract_list = create_matched_extract_list(patterns, squashfs_files);
            
            // Use the temporary list for both unsquashfs and ZIP extraction
            extract_list_path = temp_extract_list;
        }

        try {
            std::unique_ptr<ZipVolumeSet> zip_reader;
            std::unique_ptr<ZipVolumeSet> base_zip_reader;
            zip_reader = std::make_unique<ZipVolumeSet>(zip_loc);
            if (chain_restore) {
                base_zip_reader = std::make_unique<ZipVolumeSet>(base_zip_loc);
            }
            
            // Prepare for parallel processing
            std::chrono::steady_clock::time_point zip_start_time;
            std::vector<std::string> files;
            std::vector<DirTimes> saved_dir_times;
            
            // If extract list is provided, use it for both squashfs and ZIP extraction
            if (!extract_list_path.empty()) {
                std::cout << "Extracting matched files from squashfs image...\n";
                auto start_time = std::chrono::steady_clock::now();
                patch_sqsh_for_classic_unsquashfs(sqsh_file);
                // Use the extract list for squashfs
                std::string unsquashfs_cmd = "unsquashfs";
                if (force_mode) {
                    unsquashfs_cmd += " -f";
                }
                unsquashfs_cmd += " -e " + extract_list_path.string() +
                    " -d " + target_dir.string() + " " + sqsh_file.string();
                if (system(unsquashfs_cmd.c_str()) != 0) {
                    std::cerr << "Error: unsquashfs failed.\n";
                    return EXIT_FAILURE;
                }
                auto duration = std::chrono::steady_clock::now() - start_time;
                std::cout << "✅ Extracted matched files (" << format_duration(duration) << ")\n";

                // Get the list of files that were actually extracted
                std::ifstream extract_list(extract_list_path);
                std::string line;
                while (std::getline(extract_list, line)) {
                    if (!line.empty()) {
                        fs::path file_path = target_dir / line;
                        // Only process regular files, skip directories
                        if (fs::is_regular_file(file_path)) {
                            files.push_back(line);
                        }
                    }
                }
            } else if (chain_restore) {
                const fs::path base_sqsh = fs::path(base_loc.file_path("archive.sqsh"));
                std::cout << "Restoring incremental backup using base archive: "
                          << base_loc.dir_path() << "\n";

                std::cout << "Extracting base squashfs image...\n";
                auto base_start = std::chrono::steady_clock::now();
                if (!extract_squashfs(base_sqsh, target_dir, force_mode)) {
                    std::cerr << "Error: unsquashfs failed for base archive.\n";
                    return EXIT_FAILURE;
                }
                auto base_duration = std::chrono::steady_clock::now() - base_start;
                std::cout << "✅ Extracted base squashfs image (" << format_duration(base_duration) << ")\n";

                temp_overlay_dir = fs::temp_directory_path() /
                    ("hunpack_overlay_" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
                // Do not create temp_overlay_dir. unsquashfs -d exits 1 when
                // the destination already exists.

                std::cout << "Extracting incremental squashfs overlay...\n";
                auto incr_start = std::chrono::steady_clock::now();
                if (!extract_squashfs(sqsh_file, temp_overlay_dir)) {
                    std::cerr << "Error: unsquashfs failed for incremental archive.\n";
                    fs::remove_all(temp_overlay_dir);
                    return EXIT_FAILURE;
                }
                auto incr_duration = std::chrono::steady_clock::now() - incr_start;
                std::cout << "✅ Extracted incremental squashfs overlay (" << format_duration(incr_duration) << ")\n";

                std::cout << "Applying incremental file overlay...\n";
                auto overlay_start = std::chrono::steady_clock::now();
                overlay_directory(temp_overlay_dir, target_dir);
                auto overlay_duration = std::chrono::steady_clock::now() - overlay_start;
                std::cout << "✅ Applied incremental overlay (" << format_duration(overlay_duration) << ")\n";

                collect_regular_files(target_dir, files);
            } else {
                // Extract the full squashfs image first
                std::cout << "Extracting full squashfs image...\n";
                auto start_time = std::chrono::steady_clock::now();
                if (!extract_squashfs(sqsh_file, target_dir, force_mode)) {
                    std::cerr << "Error: unsquashfs failed.\n";
                    return EXIT_FAILURE;
                }
                auto duration = std::chrono::steady_clock::now() - start_time;
                std::cout << "✅ Extracted full squashfs image (" << format_duration(duration) << ")\n";

                collect_regular_files(target_dir, files);
            }

            // SquashFS restores directory mtimes, but writing large files from ZIP
            // updates parent directory mtimes to the current time. Save them now.
            capture_directory_times(target_dir, saved_dir_times);

            const ZipPathSets zip_paths =
                build_zip_path_sets(target_dir, files, *zip_reader,
                                    base_zip_reader ? base_zip_reader.get() : nullptr);

            zip_start_time = std::chrono::steady_clock::now();
            std::cout << "Decompressing " << zip_paths.total()
                      << " files from ZIP (sequential scan)...\n";
            run_zip_extraction(zip_reader.get(),
                               base_zip_reader ? base_zip_reader.get() : nullptr,
                               zip_paths, target_dir);

            auto zip_duration = std::chrono::steady_clock::now() - zip_start_time;
            std::cout << "\n✅ All files processed (" << format_duration(zip_duration) << ")\n";

            // Process deletions after extraction
            if (storage_exists(archive_loc.file_path("archive.deleted"), archive_loc.backend) ||
                fs::exists(remote_cache_dir / "archive.deleted")) {
                auto del_start_time = std::chrono::steady_clock::now();
                const fs::path deleted_file = fetch_metadata
                    ? remote_cache_dir / "archive.deleted"
                    : fs::path(archive_loc.file_path("archive.deleted"));
                process_deletions(deleted_file, target_dir);
                auto del_duration = std::chrono::steady_clock::now() - del_start_time;
                std::cout << "✅ Processed deletions (" << format_duration(del_duration) << ")\n";
            }

            if (!saved_dir_times.empty()) {
                restore_directory_times(saved_dir_times);
            }

            // Clean up temporary extract list if it was created
            if (!temp_extract_list.empty() && fs::exists(temp_extract_list)) {
                fs::remove(temp_extract_list);
            }
            if (!temp_overlay_dir.empty() && fs::exists(temp_overlay_dir)) {
                fs::remove_all(temp_overlay_dir);
            }

            return EXIT_SUCCESS;
        } catch (const std::exception& e) {
            std::cerr << "Error: " << e.what() << "\n";
            return EXIT_FAILURE;
        }
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        if (!temp_extract_list.empty() && fs::exists(temp_extract_list)) {
            fs::remove(temp_extract_list);
        }
        if (!temp_overlay_dir.empty() && fs::exists(temp_overlay_dir)) {
            fs::remove_all(temp_overlay_dir);
        }
        return EXIT_FAILURE;
    }
}
