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
 * hmount.cc
 *
 * A command-line tool to mount/unmount a sparse backup created by hpack.
 * When run as root, uses kernel squashfs mount. Otherwise uses squashfuse.
 *
 * Usage:
 *   hmount <archive_prefix> <archive_name> <mount_point>              Mount the archive
 *   hmount -u <mount_point>                                           Unmount the filesystem
 *   hmount <archive_prefix> <archive_name> --diff DIR                   Compare with directory
 *   hmount <archive_prefix> <archive_name> --diff-archive <prefix> <name>  Compare archives
 *
 * Arguments:
 *   archive_prefix      Directory where archives are stored (e.g. /backup/)
 *   archive_name        Archive name; must not contain '/' (e.g. myarchive)
 *   mount_point         Directory where the filesystem will be mounted (must exist)
 *   -u                  Unmount the filesystem at mount_point
 *   --diff DIR          Compare mounted contents with DIR
 *   --diff-archive      Compare with another archive (prefix and name follow)
 *   --remote            Fetch archive.sqsh from remote archive_prefix before mount
 *   --remote=URI        Fetch archive.sqsh from remote URI (same as hpack --remote=URI)
 *
 * Examples:
 *   ./hmount /backup/ myarchive /mnt/data/       # Mount using squashfuse (non-root)
 *   ./hmount /local/path/ myarchive /mnt/data/ --remote=root://eos.example.org//eos/project/
 *   sudo ./hmount /backup/ myarchive /mnt/data/  # Mount using kernel squashfs (root)
 *   ./hmount -u /mnt/data/                          # Unmount
 *   ./hmount /backup/ v1 --diff /old/data/          # Compare with directory
 *   ./hmount /backup/ v1 /mnt/a/ --diff-archive /backup/ v2  # Compare two archives
 */

#include <iostream>
#include <filesystem>
#include <cstdlib>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/mount.h>
#include <errno.h>
#include <cstring>
#include <vector>
#include <algorithm>
#include <map>
#include <chrono>
#include <iomanip>
#include <sstream>
#include "archive_paths.hh"
#include "storage_sync.hh"
#include "xrdcl_prepare.hh"
#include "temp_dir.hh"

namespace fs = std::filesystem;

// Forward declare helper function
std::string get_type_string(fs::file_type type);

struct FileInfo {
    fs::path path;
    fs::file_time_type mtime;
    fs::file_type type;
    fs::path symlink_target;  // Store target path for symlinks
    uintmax_t size;          // File size in bytes

    // Default constructor required for map
    FileInfo() : type(fs::file_type::none), size(0) {}

    FileInfo(const fs::path& p) : path(p), size(0) {
        // Always use symlink_status to never follow symlinks
        auto sym_status = fs::symlink_status(p);
        type = sym_status.type();
        if (type == fs::file_type::symlink) {
            symlink_target = fs::read_symlink(p);
        } else if (type == fs::file_type::regular) {
            // Only get mtime and size for regular files, not following symlinks
            mtime = fs::last_write_time(p);
            size = fs::file_size(p);
        }
    }

    // Get mtime truncated to seconds (for squashfs compatibility)
    time_t get_mtime_seconds() const {
        using namespace std::chrono;
        // Convert filesystem time_point to system_clock time_point
        auto sys_time = system_clock::time_point(mtime.time_since_epoch());
        auto sys_seconds = time_point_cast<seconds>(sys_time);
        return system_clock::to_time_t(sys_seconds);
    }

    bool operator==(const FileInfo& other) const {
        if (type != other.type) return false;
        if (type == fs::file_type::symlink) {
            return symlink_target == other.symlink_target;
        }
        if (type == fs::file_type::regular) {
            return true; // We'll compare mtimes separately
        }
        return true; // For directories and other types, just compare types
    }
};

struct DiffStats {
    size_t new_files = 0;
    size_t new_dirs = 0;
    size_t new_symlinks = 0;
    size_t deleted_files = 0;
    size_t deleted_dirs = 0;
    size_t deleted_symlinks = 0;
    size_t type_changes = 0;
    size_t symlink_changes = 0;
    size_t time_changes = 0;
    uintmax_t bytes_added = 0;
    uintmax_t bytes_removed = 0;

    void print_summary() const {
        std::cout << "\nSummary of differences:\n";
        std::cout << std::string(50, '-') << "\n";
        std::cout << std::setw(25) << std::left << "Category" << std::setw(10) << "Count" << "\n";
        std::cout << std::string(50, '-') << "\n";
        
        if (new_files || new_dirs || new_symlinks) {
            std::cout << "New in reference:\n";
            if (new_files) std::cout << std::setw(25) << "  Regular files" << std::setw(10) << new_files << "\n";
            if (new_dirs) std::cout << std::setw(25) << "  Directories" << std::setw(10) << new_dirs << "\n";
            if (new_symlinks) std::cout << std::setw(25) << "  Symlinks" << std::setw(10) << new_symlinks << "\n";
        }
        
        if (deleted_files || deleted_dirs || deleted_symlinks) {
            std::cout << "Deleted in reference:\n";
            if (deleted_files) std::cout << std::setw(25) << "  Regular files" << std::setw(10) << deleted_files << "\n";
            if (deleted_dirs) std::cout << std::setw(25) << "  Directories" << std::setw(10) << deleted_dirs << "\n";
            if (deleted_symlinks) std::cout << std::setw(25) << "  Symlinks" << std::setw(10) << deleted_symlinks << "\n";
        }
        
        if (type_changes || symlink_changes || time_changes) {
            std::cout << "Modified:\n";
            if (type_changes) std::cout << std::setw(25) << "  Type changes" << std::setw(10) << type_changes << "\n";
            if (symlink_changes) std::cout << std::setw(25) << "  Symlink retargets" << std::setw(10) << symlink_changes << "\n";
            if (time_changes) std::cout << std::setw(25) << "  Time changes" << std::setw(10) << time_changes << "\n";
        }
        
        size_t total = new_files + new_dirs + new_symlinks + 
                      deleted_files + deleted_dirs + deleted_symlinks +
                      type_changes + symlink_changes + time_changes;
        
        std::cout << std::string(50, '-') << "\n";
        std::cout << std::setw(25) << "Total differences" << std::setw(10) << total << "\n";

        // Format sizes in human-readable form
        auto format_size = [](uintmax_t bytes) -> std::string {
            const char* units[] = {"B", "KB", "MB", "GB", "TB"};
            int unit = 0;
            double size = bytes;
            while (size >= 1024 && unit < 4) {
                size /= 1024;
                unit++;
            }
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(2) << size << " " << units[unit];
            return oss.str();
        };

        std::cout << std::setw(25) << "Bytes added" << format_size(bytes_added) << "\n";
        std::cout << std::setw(25) << "Bytes removed" << format_size(bytes_removed) << "\n";
        std::cout << std::string(50, '-') << "\n";
    }
};

void print_usage(const char* program_name) {
    std::cerr << "Usage:\n"
              << "  " << program_name << " <archive_prefix> <archive_name> <mount_point>            # Mount archive\n"
              << "  " << program_name << " -u <mount_point>                                       # Unmount filesystem\n"
              << "  " << program_name << " <archive_prefix> <archive_name> --diff DIR             # Compare with directory\n"
              << "  " << program_name << " <archive_prefix> <archive_name> <mount_point> --diff-archive <prefix> <name>\n"
              << "\n"
              << "Arguments:\n"
              << "  archive_prefix      Directory where archives are stored (e.g. /backup/)\n"
              << "  archive_name        Archive name; must not contain '/' (e.g. myarchive)\n"
              << "  mount_point         Directory where the filesystem will be mounted (must exist)\n"
              << "  -u                  Unmount the filesystem at mount_point\n"
              << "  --diff DIR          Compare mounted contents with DIR\n"
              << "  --diff-archive      Compare with another archive (prefix and name follow)\n"
              << "  --remote            Fetch archive.sqsh from remote archive_prefix before mount\n"
              << "  --remote=URI        Fetch archive.sqsh from remote URI (same as hpack --remote=URI)\n"
              << "  --zip-prefix=URI    ZIP volume prefix (for archive existence checks)\n"
              << "  --authz=TOKEN       Append ?authz=TOKEN to each root:// or xrd:// ZIP open\n"
              << "\n"
              << "Examples:\n"
              << "  " << program_name << " /backup/ myarchive /mnt/data/                      # Mount using squashfuse (non-root)\n"
              << "  sudo " << program_name << " /backup/ myarchive /mnt/data/                 # Mount using kernel squashfs (root)\n"
              << "  " << program_name << " -u /mnt/data/                                         # Unmount\n"
              << "  " << program_name << " /backup/ v1 --diff /old/data/                       # Compare with directory\n"
              << "  " << program_name << " /backup/ v1 /mnt/a/ --diff-archive /backup/ v2       # Compare two archives\n";
}

bool check_squashfuse_available() {
    return system("which squashfuse > /dev/null 2>&1") == 0;
}

bool check_fusermount_available() {
    return system("which fusermount > /dev/null 2>&1") == 0;
}

bool is_root() {
    return geteuid() == 0;
}

bool mount_kernel_squashfs(const fs::path& sqsh_file, const fs::path& mount_point) {
    // Mount using kernel squashfs
    const char* fstype = "squashfs";
    unsigned long flags = MS_RDONLY;
    const char* data = nullptr;

    // Try direct mount first
    if (mount(sqsh_file.c_str(), mount_point.c_str(), fstype, flags, data) == 0) {
        return true;
    }

    // If direct mount fails, try using loop device
    if (errno == ENOTBLK) {
        // Create a temporary string to store the loop mount command
        std::string cmd = "mount -t squashfs " + sqsh_file.string() + " " + mount_point.string() + " -o loop";
        
        // Use system() for loop device mounting
        if (system(cmd.c_str()) == 0) {
            return true;
        }
    }

    std::cerr << "Error: Failed to mount squashfs: " << strerror(errno) << "\n";
    return false;
}

bool mount_squashfuse(const fs::path& sqsh_file, const fs::path& mount_point) {
    // Check if squashfuse is available
    if (!check_squashfuse_available()) {
        std::cerr << "Error: squashfuse is not installed. Please install it first.\n";
        return false;
    }

    // Mount using squashfuse
    pid_t pid = fork();
    if (pid == -1) {
        std::cerr << "Error: Failed to fork process\n";
        return false;
    }

    if (pid == 0) {
        // Child process: execute squashfuse
        execlp("squashfuse", "squashfuse", sqsh_file.c_str(), mount_point.c_str(), nullptr);
        
        // If we get here, execlp failed
        std::cerr << "Error: Failed to execute squashfuse\n";
        exit(EXIT_FAILURE);
    } else {
        // Parent process: wait for squashfuse to finish mounting
        int status;
        waitpid(pid, &status, 0);

        if (WIFEXITED(status)) {
            int exit_status = WEXITSTATUS(status);
            if (exit_status == 0) {
                return true;
            }
        }
        return false;
    }
    return false;
}

bool unmount_filesystem(const fs::path& mount_point) {
    if (is_root()) {
        // Use kernel umount when root
        if (umount(mount_point.c_str()) != 0) {
            std::cerr << "Error: Failed to unmount: " << strerror(errno) << "\n";
            return false;
        }
        return true;
    } else {
        // Use fusermount for non-root
        if (!check_fusermount_available()) {
            std::cerr << "Error: fusermount is not installed. Please install FUSE tools first.\n";
            return false;
        }

        // Validate mount point exists
        if (!fs::exists(mount_point)) {
            std::cerr << "Error: Mount point doesn't exist: " << mount_point << "\n";
            return false;
        }

        // Execute fusermount -u
        pid_t pid = fork();
        if (pid == -1) {
            std::cerr << "Error: Failed to fork process\n";
            return false;
        }

        if (pid == 0) {
            // Child process: execute fusermount
            execlp("fusermount", "fusermount", "-u", mount_point.c_str(), nullptr);
            
            // If we get here, execlp failed
            std::cerr << "Error: Failed to execute fusermount\n";
            exit(EXIT_FAILURE);
        } else {
            // Parent process: wait for fusermount to finish
            int status;
            waitpid(pid, &status, 0);

            if (WIFEXITED(status)) {
                int exit_status = WEXITSTATUS(status);
                if (exit_status == 0) {
                    return true;
                }
            }
            return false;
        }
    }
    return false;
}

// Get relative path without touching filesystem
fs::path get_lexical_relative(const fs::path& p, const fs::path& base) {
    // Convert to strings and normalize slashes
    std::string p_str = p.string();
    std::string base_str = base.string();
    
    // If base is exactly the prefix of p, just return the remainder
    if (p_str.substr(0, base_str.length()) == base_str) {
        if (p_str.length() == base_str.length()) {
            return ".";
        }
        // Skip the separator if present
        size_t start = base_str.length();
        if (p_str[start] == '/') {
            start++;
        }
        return fs::path(p_str.substr(start));
    }
    
    // If they don't share a prefix, return the full path
    return p;
}

std::vector<FileInfo> get_file_list(const fs::path& dir) {
    std::vector<FileInfo> files;
    fs::recursive_directory_iterator it(dir, 
        fs::directory_options::skip_permission_denied);
    for (const auto& entry : it) {
        files.emplace_back(entry.path());
    }
    return files;
}

void compare_directories(const fs::path& mounted_dir, const fs::path& ref_dir) {
    std::cout << "Comparing directories...\n";
    
    // Get file lists
    auto mounted_files = get_file_list(mounted_dir);
    auto ref_files = get_file_list(ref_dir);

    // Convert paths to relative for comparison
    std::map<fs::path, FileInfo> mounted_map, ref_map;
    for (const auto& f : mounted_files) {
        mounted_map[get_lexical_relative(f.path, mounted_dir)] = f;
    }
    for (const auto& f : ref_files) {
        ref_map[get_lexical_relative(f.path, ref_dir)] = f;
    }

    DiffStats stats;

    // Find new and changed files (files in reference that differ from mounted)
    std::cout << "\nNew or modified files/directories in reference:\n";
    for (const auto& [rel_path, ref_info] : ref_map) {
        auto mounted_it = mounted_map.find(rel_path);
        
        if (mounted_it == mounted_map.end()) {
            // File exists in reference but not in mounted - it's new
            if (ref_info.type == fs::file_type::symlink) {
                std::cout << "  + " << rel_path << " -> " << ref_info.symlink_target.string() << " (symlink)\n";
                stats.new_symlinks++;
            } else if (ref_info.type == fs::file_type::directory) {
                std::cout << "  + " << rel_path << " (directory)\n";
                stats.new_dirs++;
            } else {
                std::cout << "  + " << rel_path << "\n";
                stats.new_files++;
                stats.bytes_added += ref_info.size;
            }
        } else {
            // File exists in both - check for changes
            const auto& mounted_info = mounted_it->second;
            
            if (ref_info.type != mounted_info.type) {
                // Type changed
                std::cout << "  M " << rel_path << " (type changed from " << 
                    get_type_string(mounted_info.type) << " to " << get_type_string(ref_info.type) << ")\n";
                if (mounted_info.type == fs::file_type::symlink) {
                    std::cout << "    Previous: -> " << mounted_info.symlink_target.string() << "\n";
                } else if (mounted_info.type == fs::file_type::regular) {
                    stats.bytes_removed += mounted_info.size;
                }
                if (ref_info.type == fs::file_type::symlink) {
                    std::cout << "    Current:  -> " << ref_info.symlink_target.string() << "\n";
                } else if (ref_info.type == fs::file_type::regular) {
                    stats.bytes_added += ref_info.size;
                }
                stats.type_changes++;
            } else if (ref_info.type == fs::file_type::symlink) {
                // Compare symlink targets
                if (ref_info.symlink_target != mounted_info.symlink_target) {
                    std::cout << "  M " << rel_path << " (symlink target changed)\n";
                    std::cout << "    Previous: -> " << mounted_info.symlink_target.string() << "\n";
                    std::cout << "    Current:  -> " << ref_info.symlink_target.string() << "\n";
                    stats.symlink_changes++;
                }
            } else if (ref_info.type == fs::file_type::regular) {
                // Compare regular file modification times truncated to seconds
                auto ref_seconds = ref_info.get_mtime_seconds();
                auto mounted_seconds = mounted_info.get_mtime_seconds();
                if (ref_seconds != mounted_seconds) {
                    std::cout << "  M " << rel_path << " (time changed from " 
                        << std::put_time(std::localtime(&mounted_seconds), "%Y-%m-%d %H:%M:%S")
                        << " to "
                        << std::put_time(std::localtime(&ref_seconds), "%Y-%m-%d %H:%M:%S")
                        << ")\n";
                    stats.time_changes++;
                }
            }
        }
    }

    // Find deleted files (files in mounted that don't exist in reference)
    std::cout << "\nDeleted files/directories in reference:\n";
    for (const auto& [rel_path, mounted_info] : mounted_map) {
        if (ref_map.find(rel_path) == ref_map.end()) {
            if (mounted_info.type == fs::file_type::symlink) {
                std::cout << "  - " << rel_path << " -> " << mounted_info.symlink_target.string() << " (symlink)\n";
                stats.deleted_symlinks++;
            } else if (mounted_info.type == fs::file_type::directory) {
                std::cout << "  - " << rel_path << " (directory)\n";
                stats.deleted_dirs++;
            } else {
                std::cout << "  - " << rel_path << "\n";
                stats.deleted_files++;
                stats.bytes_removed += mounted_info.size;
            }
        }
    }

    // Print summary table
    stats.print_summary();
}

// Helper function to convert file_type to string
std::string get_type_string(fs::file_type type) {
    switch (type) {
        case fs::file_type::regular: return "file";
        case fs::file_type::directory: return "directory";
        case fs::file_type::symlink: return "symlink";
        default: return "other";
    }
}

// Create a temporary mount point
fs::path create_temp_mountpoint() {
    ScopedTempDirectory dir("hmount_");
    if (!dir.valid()) {
        throw std::runtime_error("Failed to create temporary mount point");
    }
    return dir.release();
}

class MountGuard {
    fs::path mount_point;
    bool should_cleanup;

public:
    MountGuard(const fs::path& sqsh_file, const fs::path& mp, bool cleanup = true)
        : mount_point(mp), should_cleanup(cleanup) {
        if (!fs::exists(sqsh_file)) {
            throw std::runtime_error("SquashFS image not found: " + sqsh_file.string());
        }

        bool success;
        if (is_root()) {
            success = mount_kernel_squashfs(sqsh_file, mount_point);
        } else {
            success = mount_squashfuse(sqsh_file, mount_point);
        }

        if (!success) {
            if (should_cleanup) {
                fs::remove(mount_point);
            }
            throw std::runtime_error("Failed to mount the squashfs image");
        }
    }

    ~MountGuard() {
        if (should_cleanup) {
            unmount_filesystem(mount_point);
            fs::remove(mount_point);
        }
    }

    const fs::path& path() const { return mount_point; }
};

static bool fetch_sqsh_file(const ArchiveLocation& remote_loc,
                            const fs::path& cache_dir,
                            fs::path& sqsh_file_out) {
    const fs::path local = cache_dir / "namespace.sqsh";
    if (!capsule::fetch_namespace_sqsh_file(remote_loc, local)) {
        std::cerr << "Error: Failed to fetch SquashFS image from remote storage\n";
        return false;
    }
    sqsh_file_out = local;
    return true;
}

static bool resolve_sqsh_for_archive(const ArchiveLocation& archive_loc,
                                     const ArchiveLocation& zip_loc,
                                     bool remote_mode,
                                     ScopedTempDirectory& cache_out,
                                     fs::path& sqsh_file_out) {
    const bool fetch_metadata =
        archive_metadata_staging(archive_loc, remote_mode, zip_loc);
    if (!fetch_metadata) {
        sqsh_file_out = capsule::namespace_sqsh_path(fs::path(archive_loc.dir_path()));
        if (!fs::exists(sqsh_file_out)) {
            std::cerr << "Error: SquashFS image not found: " << sqsh_file_out << "\n";
            return false;
        }
        return true;
    }

    cache_out = ScopedTempDirectory("hmount_cache_");
    if (!cache_out.valid()) {
        std::cerr << "Error: Failed to create temporary cache directory\n";
        return false;
    }

    const ArchiveLocation metadata_remote_loc =
        archive_metadata_remote_loc(archive_loc, remote_mode, zip_loc);
    return fetch_sqsh_file(metadata_remote_loc, cache_out.path(), sqsh_file_out);
}

int main(int argc, char* argv[]) {
    for (int i = 1; i < argc; i++) {
        std::string arg(argv[i]);
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        }
    }

    if (argc == 3 && std::string(argv[1]) == "-u") {
        fs::path mount_point(argv[2]);
        bool success = unmount_filesystem(mount_point);
        if (success) {
            std::cout << "Successfully unmounted " << mount_point << "\n";
        }
        return success ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    ArchiveLocation archive_loc;
    ArchiveLocation zip_loc;
    fs::path sqsh_file;
    ScopedTempDirectory remote_cache;
    ScopedTempDirectory diff_cache;
    fs::path mount_point;
    fs::path diff_path;
    ArchiveLocation diff_archive_loc;
    ArchiveLocation diff_zip_loc;
    bool do_diff = false;
    bool is_archive_diff = false;
    bool is_mount_operation = false;
    bool remote_mode = false;
    std::optional<std::string> zip_prefix_override;

    std::vector<std::string> positional;
    for (int i = 1; i < argc; i++) {
        std::string arg(argv[i]);
        if (arg == "--diff" && i + 1 < argc) {
            do_diff = true;
            is_archive_diff = false;
            diff_path = argv[++i];
        } else if (arg == "--diff-archive" && i + 2 < argc) {
            do_diff = true;
            is_archive_diff = true;
            const std::string diff_prefix = argv[++i];
            const std::string diff_name = argv[++i];
            if (!validate_archive_name(diff_name, "Diff archive name")) {
                return EXIT_FAILURE;
            }
            diff_archive_loc = resolve_archive(diff_prefix, diff_name);
            diff_path = diff_archive_loc.dir_path();
        } else {
            bool authz_parse_error = false;
            bool remote_parse_error = false;
            if (parse_authz_cli_arg(arg, &authz_parse_error)) {
                if (authz_parse_error) {
                    return EXIT_FAILURE;
                }
            } else if (parse_remote_cli_arg(arg, &remote_mode, &zip_prefix_override, &remote_parse_error)) {
                if (remote_parse_error) {
                    return EXIT_FAILURE;
                }
            } else if (arg.rfind("--zip-prefix=", 0) == 0) {
                const std::string value = normalize_storage_uri(arg.substr(13));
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
            } else if (arg[0] == '-') {
                std::cerr << "Error: Unknown option: " << arg << "\n";
                print_usage(argv[0]);
                return EXIT_FAILURE;
            } else {
                positional.push_back(arg);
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

    archive_loc = resolve_archive(positional[0], positional[1]);
    zip_loc = resolve_zip_location(archive_loc, zip_prefix_override);
    if (!validate_remote_cli_option(archive_loc, remote_mode, &zip_loc)) {
        return EXIT_FAILURE;
    }

    if (positional.size() >= 3) {
        is_mount_operation = true;
        mount_point = positional[2];
    }

    if (!is_mount_operation && !do_diff) {
        std::cerr << "Error: Specify a mount point or --diff / --diff-archive\n";
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    if (!archive_storage_exists(archive_loc, &zip_loc)) {
        std::cerr << "Error: Archive not found: " << archive_loc.dir_path() << "\n";
        return EXIT_FAILURE;
    }

    if (!resolve_sqsh_for_archive(archive_loc, zip_loc, remote_mode, remote_cache, sqsh_file)) {
        return EXIT_FAILURE;
    }

    fs::path diff_sqsh;

    if (do_diff && is_archive_diff) {
        diff_zip_loc = resolve_zip_location(diff_archive_loc, zip_prefix_override);
        if (!validate_remote_cli_option(diff_archive_loc, remote_mode, &diff_zip_loc)) {
            return EXIT_FAILURE;
        }
        if (!archive_storage_exists(diff_archive_loc, &diff_zip_loc)) {
            std::cerr << "Error: Diff archive not found: " << diff_archive_loc.dir_path() << "\n";
            return EXIT_FAILURE;
        }
        if (!resolve_sqsh_for_archive(diff_archive_loc, diff_zip_loc, remote_mode, diff_cache,
                                      diff_sqsh)) {
            return EXIT_FAILURE;
        }
    }

    if (is_mount_operation) {
        // Validate mount point for permanent mount
        if (!fs::exists(mount_point)) {
            std::cerr << "Error: Mount point doesn't exist: " << mount_point << "\n";
            return EXIT_FAILURE;
        }

        if (!fs::is_directory(mount_point)) {
            std::cerr << "Error: Mount point is not a directory: " << mount_point << "\n";
            return EXIT_FAILURE;
        }

        if (!fs::is_empty(mount_point)) {
            std::cerr << "Error: Mount point is not empty: " << mount_point << "\n";
            return EXIT_FAILURE;
        }
    }

    if (do_diff && !is_archive_diff) {
        if (!fs::exists(diff_path)) {
            std::cerr << "Error: Diff directory doesn't exist: " << diff_path << "\n";
            return EXIT_FAILURE;
        }
    }

    int return_code = EXIT_SUCCESS;

    try {
        if (do_diff) {
            // For diff operations, use temporary mount points
            auto first_mount_point = create_temp_mountpoint();
            try {
                // Mount the first archive
                MountGuard first_mount(sqsh_file, first_mount_point);

                if (is_archive_diff) {
                    // Mount the second archive in another temp directory
                    auto second_mount_point = create_temp_mountpoint();
                    try {
                        MountGuard second_mount(diff_sqsh, second_mount_point);
                        compare_directories(first_mount_point, second_mount_point);
                    } catch (const std::exception& e) {
                        std::cerr << "Error with second archive: " << e.what() << "\n";
                        fs::remove(second_mount_point);
                        return_code = EXIT_FAILURE;
                    }
                } else {
                    // Compare with directory
                    compare_directories(first_mount_point, diff_path);
                }
            } catch (const std::exception& e) {
                std::cerr << "Error with first archive: " << e.what() << "\n";
                fs::remove(first_mount_point);
                return_code = EXIT_FAILURE;
            }
        } else {
            // Regular mount operation
            MountGuard mount(sqsh_file, mount_point, false);  // Don't cleanup, user manages this mount
            std::cout << "Successfully mounted " << sqsh_file
                     << " at " << mount_point << "\n";
            std::cout << "To unmount, use: " << argv[0] << " -u " << mount_point << "\n";
        }
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return_code = EXIT_FAILURE;
    }

    // Keep fetched SquashFS on disk while a user-managed mount is active; the
    // kernel/FUSE stack reads archive.sqsh from this cache directory.
    if (is_mount_operation && return_code == EXIT_SUCCESS) {
        remote_cache.release();
    }

    return return_code;
} 