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
 * hpack.cc
 *
 * A command-line tool to create a sparse backup of a filesystem tree,
 * compress the original files using Zstandard compression, store them as
 * uncompressed members in a ZIP archive, and create a SquashFS image.
 *
 * It preserves all metadata, special files, symlinks, devices, and timestamps.
 * Outputs progress bars on terminal only, logs all other output (except progress bars)
 * to an archive.log file.
 *
 * Usage:
 *   hpack <source_dir> <archive_prefix> <archive_name> [options]
 *
 * Arguments:
 *   source_dir     - Path to source directory to backup (must exist)
 *   archive_prefix - Directory where the archive is stored (e.g. /backup/)
 *   archive_name   - Archive name; must not contain '/' (e.g. myarchive)
 *
 * The archive is written to archive_prefix/archive_name/ (archive.sqsh, archive.zip, …).
 * A temporary sparse tree is used internally when needed and removed after squashfs.
 */

#include <iostream>
#include <fstream>
#include <streambuf>
#include <iomanip>
#include <string>
#include <filesystem>
#include <thread>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <sstream>
#include <cstring>
#include <cstdlib>
#include <sys/stat.h>
#include <fcntl.h>
#include <utime.h>
#include <unistd.h>
#include <functional>
#include <memory>
#include <optional>
#include <algorithm>
#include <array>
#include <regex>
#include <zstd.h>
#include <zlib.h> // for crc32
#include <ctime>
#include "zip_writer.hh"
#include "zip_volumes.hh"
#include "archive_paths.hh"
#include "storage_sync.hh"
#include "s3_object_mode.hh"
#include "xroot_source_mode.hh"
#include "xrdcl_prepare.hh"
#include "package_source.hh"
#ifdef HAVE_PACKAGE_SOURCE
#include "hpack_package_mode.hh"
#include "package_input.hh"
#endif
#include <signal.h>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include "sqlite_store.hh"
#ifdef HAVE_SQUASHFS_NG
#include "sqfs_ng_writer.h"
#endif
#include <sys/xattr.h>
#include <random>
#include <sys/mount.h>
#include "scan_exclusions.hh"
#include "zip_selection.hh"
#include "capsule_format.hh"
#include "hpack_interrupt.hh"
#include "hpack_progress.hh"
#include "storage_io.hh"
#include "temp_dir.hh"

namespace fs = std::filesystem;

// Helper function to format duration in a human-readable way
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

// --- DualStreamBuf and DualOStream classes ---
// These enable simultaneous output to terminal and log file.
class DualStreamBuf : public std::streambuf {
    std::streambuf* sb1;
    std::streambuf* sb2;
public:
    DualStreamBuf(std::streambuf* a, std::streambuf* b) : sb1(a), sb2(b) {}
protected:
    int overflow(int c) override {
        if (c == EOF) return !EOF;
        int r1 = sb1->sputc(c);
        int r2 = sb2->sputc(c);
        return (r1 == EOF || r2 == EOF) ? EOF : c;
    }
    int sync() override {
        int r1 = sb1->pubsync();
        int r2 = sb2->pubsync();
        return (r1 == 0 && r2 == 0) ? 0 : -1;
    }
};
class DualOStream : public std::ostream {
    DualStreamBuf dsb;
public:
    DualOStream(std::ostream& a, std::ostream& b) 
      : std::ostream(&dsb), dsb(a.rdbuf(), b.rdbuf()) {}
};

// --- ZIP constants ---
constexpr uint32_t ZIP_LOCAL_FILE_HEADER_SIGNATURE = 0x04034b50;
constexpr uint32_t ZIP_CENTRAL_DIR_HEADER_SIGNATURE = 0x02014b50;
constexpr uint32_t ZIP_END_OF_CENTRAL_DIR_SIGNATURE = 0x06054b50;

// Globals and thread-safety primitives for progress & stats tracking
std::atomic<size_t> files_processed{0};
size_t total_files = 1;

std::atomic<size_t> files_truncated{0};
size_t total_files_truncate = 0;
std::atomic<size_t> files_inlined{0};
std::atomic<size_t> files_hardlinked{0};

// Use the variables from libziptool
extern std::atomic<uint64_t> total_uncompressed_bytes;
extern std::atomic<uint64_t> total_compressed_bytes;
extern std::atomic<uint64_t> zip_progress_bytes_done;
extern std::atomic<uint64_t> zip_progress_bytes_total;
extern std::recursive_mutex cout_mutex;

// Counters for deleted items in incremental backup
size_t deleted_files = 0;
size_t deleted_symlinks = 0;
size_t deleted_dirs = 0;

// Global state for reference archive
bool has_reference = false;

std::chrono::steady_clock::time_point start_time;

std::mutex zip_entries_mutex;

const char* GREEN_CHECK = "\033[32m✓\033[0m";
const char* ARROW_INDENT = "  → ";

// Add at the top with other globals
bool debug_mode = false;
bool force_mode = false;
bool silent_mode = false;
bool json_mode = false;
uint64_t min_size_bytes = 0;
uint64_t volume_size_bytes = 0;
bool preserve_xattrs = false;
static bool can_change_owner = false;  // initialized in main()
bool keep_sparse_mode = false;
static ScanExclusions g_scan_exclusions;

// When set (--zip-pattern), a regular file's payload is stored in the ZIP archive
// iff its relative path matches this regex; everything else is inlined into
// SquashFS. This disables the --min-size threshold for store selection.
static std::optional<std::regex> g_zip_pattern;
static std::string g_zip_pattern_str;

// When set (--capsule), write CapsuleFS layout: namespace.sqsh, manifest.json,
// payloads/payload-NNNN.zip (ZIP members still use original path names).
static bool capsule_format_mode = false;

// True when a regular file's payload belongs in the ZIP store (and is therefore a
// sparse placeholder in SquashFS). In regex mode the relative path drives the
// decision; otherwise the size threshold does.
static bool payload_goes_to_zip(const std::string& relative, uint64_t size) {
    return zip_payload_selected(g_zip_pattern, min_size_bytes, relative, size);
}

// Minimal JSON string escaping for values that may contain backslashes or quotes
// (e.g. a user-supplied regex written to archive.json).
static std::string json_escape(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 8);
    for (char ch : value) {
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out += ch; break;
        }
    }
    return out;
}

// Add with other globals
std::atomic<size_t> scan_files{0};
std::atomic<size_t> scan_dirs{0};
std::atomic<size_t> scan_symlinks{0};
std::atomic<size_t> scan_special{0};
std::atomic<size_t> scan_hardlinks{0};

// Add struct to hold all measurements and statistics
struct BackupStats {
    // Timing measurements
    double scan_duration;
    double directory_duration;
    double symlink_duration;
    double device_duration;
    double sparse_duration;
    double compression_duration;
    double squashfs_duration;
    double total_duration;
    
    // File counts
    size_t total_files;
    size_t total_dirs;
    size_t total_symlinks;
    size_t total_special;
    size_t files_processed;
    size_t files_truncated;
    size_t files_inlined;
    size_t files_hardlinked;
    
    // Sizes
    uint64_t total_uncompressed;
    uint64_t total_compressed;
    
    // Deleted items (for incremental)
    size_t deleted_files;
    size_t deleted_symlinks;
    size_t deleted_dirs;
    
    // Paths
    std::string source_path;
    std::string archive_path;
    std::string archive_name;
    std::string zip_prefix_path;
    std::string reference_archive_path;
    std::string source_type;
    std::string hostname;
    std::string timestamp;

    // Convert to JSON string
    std::string to_json() const {
        std::stringstream ss;
        ss.precision(3);
        ss << std::fixed;
        ss << "{\n";
        if (!source_type.empty()) {
            ss << "  \"source_type\": \"" << json_escape(source_type) << "\",\n";
        }
        ss << "  \"timing\": {\n";
        ss << "    \"scan_seconds\": " << scan_duration << ",\n";
        ss << "    \"directory_seconds\": " << directory_duration << ",\n";
        ss << "    \"symlink_seconds\": " << symlink_duration << ",\n";
        ss << "    \"device_seconds\": " << device_duration << ",\n";
        ss << "    \"sparse_seconds\": " << sparse_duration << ",\n";
        ss << "    \"compression_seconds\": " << compression_duration << ",\n";
        ss << "    \"squashfs_seconds\": " << squashfs_duration << ",\n";
        ss << "    \"total_seconds\": " << total_duration << "\n";
        ss << "  },\n";
        ss << "  \"files\": {\n";
        ss << "    \"total_regular\": " << total_files << ",\n";
        ss << "    \"total_directories\": " << total_dirs << ",\n";
        ss << "    \"total_symlinks\": " << total_symlinks << ",\n";
        ss << "    \"total_special\": " << total_special << ",\n";
        ss << "    \"processed\": " << files_processed << ",\n";
        ss << "    \"truncated\": " << files_truncated << ",\n";
        ss << "    \"inlined\": " << files_inlined << ",\n";
        ss << "    \"hardlinked\": " << files_hardlinked << "\n";
        ss << "  },\n";
        ss << "  \"sizes\": {\n";
        ss << "    \"uncompressed_bytes\": " << total_uncompressed << ",\n";
        ss << "    \"compressed_bytes\": " << total_compressed << ",\n";
        ss << "    \"compression_ratio\": " << (total_uncompressed > 0 ? (double)total_compressed / total_uncompressed : 0.0) << "\n";
        ss << "  },\n";
        if (deleted_files > 0 || deleted_symlinks > 0 || deleted_dirs > 0) {
            ss << "  \"deleted\": {\n";
            ss << "    \"files\": " << deleted_files << ",\n";
            ss << "    \"symlinks\": " << deleted_symlinks << ",\n";
            ss << "    \"directories\": " << deleted_dirs << "\n";
            ss << "  },\n";
        }
        ss << "  \"paths\": {\n";
        ss << "    \"source\": \"" << source_path << "\",\n";
        ss << "    \"archive\": \"" << archive_path << "\",\n";
        ss << "    \"archive_name\": \"" << archive_name << "\"";
        if (!reference_archive_path.empty()) {
            ss << ",\n";
            ss << "    \"reference_archive\": \"" << reference_archive_path << "\"";
        }
        if (!zip_prefix_path.empty()) {
            ss << ",\n";
            ss << "    \"zip_prefix\": \"" << zip_prefix_path << "\"";
        }
        ss << "\n  },\n";
        ss << "  \"system\": {\n";
        ss << "    \"hostname\": \"" << hostname << "\",\n";
        ss << "    \"timestamp\": \"" << timestamp << "\"\n";
        ss << "  },\n";
        ss << "  \"config\": {\n";
        ss << "    \"min_size_bytes\": " << min_size_bytes << ",\n";
        ss << "    \"volume_size_bytes\": " << volume_size_bytes << ",\n";
        if (!g_zip_pattern_str.empty()) {
            ss << "    \"zip_pattern\": \"" << json_escape(g_zip_pattern_str) << "\",\n";
        }
        ss << "    \"xattrs\": " << (preserve_xattrs ? 1 : 0) << "\n";
        ss << "  }\n";
        ss << "}\n";
        return ss.str();
    }
};

// Add global stats object
BackupStats stats;

// ThreadPool class for parallel work execution
class ThreadPool;

namespace {
thread_local ThreadPool* tls_active_thread_pool = nullptr;
}

class ThreadPool {
public:
    ThreadPool(size_t num_threads, size_t max_queue_size = 0);
    ~ThreadPool();
    void enqueue(std::function<void()> func);
    void wait_for_completion();
    void request_stop();

private:
    void worker();
    void notify_queue_space();

    std::vector<std::thread> workers;
    std::queue<std::function<void()>> tasks;

    std::mutex queue_mutex;
    std::condition_variable cv_task;
    std::condition_variable cv_queue_space;
    bool done = false;
    size_t active_workers = 0;
    size_t max_queue_size_ = 0;
    std::condition_variable cv_done;
};

ThreadPool::ThreadPool(size_t num_threads, size_t max_queue_size)
    : max_queue_size_(max_queue_size) {
    for (size_t i = 0; i < num_threads; ++i)
        workers.emplace_back(&ThreadPool::worker, this);
}

void ThreadPool::notify_queue_space() {
    if (max_queue_size_ > 0) {
        cv_queue_space.notify_one();
    }
}

ThreadPool::~ThreadPool() {
    {
        std::unique_lock<std::mutex> lock(queue_mutex);
        done = true;
    }
    cv_task.notify_all();
    for (auto& t : workers) {
        if (t.joinable())
            t.join();
    }
}

void ThreadPool::enqueue(std::function<void()> func) {
    {
        std::unique_lock<std::mutex> lock(queue_mutex);
        /* Workers must not block enqueueing back into their own pool: if every
         * worker is waiting for queue space, the pool deadlocks. */
        const bool same_pool_worker = (tls_active_thread_pool == this);
        if (max_queue_size_ > 0 && !same_pool_worker) {
            cv_queue_space.wait(lock, [this]() {
                return tasks.size() < max_queue_size_;
            });
        }
        tasks.push(std::move(func));
    }
    cv_task.notify_one();
}

void ThreadPool::wait_for_completion() {
    std::unique_lock<std::mutex> lock(queue_mutex);
    cv_done.wait(lock, [this]() -> bool {
        return (tasks.empty() && active_workers == 0) ||
               hpack_interrupt::is_requested();
    });
}

void ThreadPool::request_stop() {
    {
        std::unique_lock<std::mutex> lock(queue_mutex);
        done = true;
    }
    cv_task.notify_all();
    cv_queue_space.notify_all();
    cv_done.notify_all();
}

void ThreadPool::worker() {
    tls_active_thread_pool = this;
    while (true) {
        std::function<void()> func;
        {
            std::unique_lock<std::mutex> lock(queue_mutex);
            cv_task.wait(lock, [this]() -> bool {
                return done || !tasks.empty();
            });
            if (done && tasks.empty())
                break;
            func = std::move(tasks.front());
            tasks.pop();
            ++active_workers;
            notify_queue_space();
        }

        try {
            func();
        } catch (const std::exception& e) {
            if (!hpack_interrupt::is_requested()) {
                std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                std::cerr << "\nException in worker thread: " << e.what() << "\n";
            }
        }

        {
            std::unique_lock<std::mutex> lock(queue_mutex);
            --active_workers;
            if (tasks.empty() && active_workers == 0)
                cv_done.notify_all();
        }
    }
    tls_active_thread_pool = nullptr;
}

// Converts time_t to DOS format time for ZIP header
static uint16_t dos_time(time_t t) {
    struct tm* tm_info = localtime(&t);
    return ((tm_info->tm_hour) << 11) | ((tm_info->tm_min) << 5) | (tm_info->tm_sec / 2);
}

// Converts time_t to DOS format date for ZIP header
static uint16_t dos_date(time_t t) {
    struct tm* tm_info = localtime(&t);
    return (((tm_info->tm_year - 80) << 9) | ((tm_info->tm_mon + 1) << 5) | tm_info->tm_mday);
}

// Global pointer to original std::cout buffer for progress bar output only
std::streambuf* orig_cout_buf = nullptr;

#define PRINT_IF_NOT_SILENT(x) do { if (!silent_mode) { x; } } while(0)

static std::string terminal_bar_blocks(size_t filled, size_t width) {
    std::string bar;
    bar.reserve(width * 12);
    for (size_t i = 0; i < width; ++i) {
        if (i < filled) {
            bar += "\033[42m \033[0m";
        } else {
            bar += "\033[100m \033[0m";
        }
    }
    return bar;
}

/**
 * Truncate or create the destination file as a sparse file with
 * the same size as the source file, preserving times.
 */
// Copy full contents from src to dst and preserve atime/mtime
static void copy_small_file(const fs::path& src, const fs::path& dst) {
    struct stat st;
    if (stat(src.c_str(), &st) != 0) {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        std::cerr << "Failed to stat " << src << "\n";
        return;
    }

    fs::create_directories(dst.parent_path());

    std::ifstream in(src, std::ios::binary);
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!in || !out) {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        std::cerr << "Failed to open files for copy: " << src << " -> " << dst << "\n";
        return;
    }

    std::vector<char> buffer(1 << 20);
    while (in) {
        in.read(buffer.data(), buffer.size());
        std::streamsize bytes = in.gcount();
        if (bytes > 0) {
            out.write(buffer.data(), bytes);
            if (!out) {
                std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                std::cerr << "Write error while copying to " << dst << "\n";
                return;
            }
        }
    }
    out.flush();

    // Preserve mode explicitly (ofstream defaults to 0666)
    if (chmod(dst.c_str(), st.st_mode & 07777) != 0) {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        std::cerr << "Failed to set mode for " << dst << "\n";
    }

    // Apply ownership then times (skip if not root)
    if (can_change_owner) {
        if (chown(dst.c_str(), st.st_uid, st.st_gid) != 0) {
            std::lock_guard<std::recursive_mutex> lock(cout_mutex);
            std::cerr << "Failed to set ownership for " << dst << "\n";
        }
    }

    struct timespec times[2];
    times[0] = st.st_atim;
    times[1] = st.st_mtim;
    if (utimensat(AT_FDCWD, dst.c_str(), times, 0) != 0) {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        std::cerr << "Failed to update times for " << dst << "\n";
    }
}

static void process_symlink_backup(const fs::path& src_path, const fs::path& backup_path) {
    fs::create_directories(backup_path.parent_path());

    std::error_code ec;
    fs::remove(backup_path, ec);

    char target_buf[PATH_MAX];
    ssize_t len = readlink(src_path.c_str(), target_buf, sizeof(target_buf) - 1);
    if (len == -1) {
        throw std::runtime_error("Failed to read symlink target: " + std::string(strerror(errno)));
    }
    target_buf[len] = '\0';

    if (debug_mode) {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        std::cerr << "\nProcessing symlink:\n"
                  << "  Source: " << src_path << "\n"
                  << "  Target: " << target_buf << "\n"
                  << "  Backup: " << backup_path << "\n";
    }

    if (symlink(target_buf, backup_path.c_str()) != 0) {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        std::cerr << "Failed to create symlink: " << strerror(errno) << "\n";
    }
}

static void process_special_backup(const fs::path& src_path, const fs::path& backup_path) {
    fs::create_directories(backup_path.parent_path());
    std::string cmd = "cp -a '" + src_path.string() + "' '" + backup_path.string() + "'";
    if (std::system(cmd.c_str()) != 0) {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        std::cerr << "Failed to execute command: " << cmd << "\n";
    }
}

void truncate_file(const fs::path& src, const fs::path& dst) {
    struct stat st;
    if (stat(src.c_str(), &st) == 0) {
        int fd = open(dst.c_str(), O_WRONLY | O_CREAT, 0666);
        if (fd != -1) {
            if (ftruncate(fd, st.st_size) != 0) {
                std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                std::cerr << "Failed to truncate " << dst << "\n";
            }

            // Preserve mode explicitly on the truncated file
            if (fchmod(fd, st.st_mode & 07777) != 0) {
                std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                std::cerr << "Failed to set mode for " << dst << "\n";
            }

            close(fd);

            // Apply ownership before timestamps (skip if not root)
            if (can_change_owner) {
                if (chown(dst.c_str(), st.st_uid, st.st_gid) != 0) {
                    std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                    std::cerr << "Failed to set ownership for " << dst << "\n";
                }
            }

            struct timespec times[2];
            times[0] = st.st_atim;
            times[1] = st.st_mtim;
            if (utimensat(AT_FDCWD, dst.c_str(), times, 0) != 0) {
                std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                std::cerr << "Failed to update times for " << dst << "\n";
            }
        } else {
            std::lock_guard<std::recursive_mutex> lock(cout_mutex);
            std::cerr << "Failed to open (or create) " << dst << " for truncation\n";
        }
    }
}

static void note_squashfs_file_policy(const std::string& relative, const struct stat& st) {
    const bool sparse =
        g_zip_pattern
            ? std::regex_search(relative, *g_zip_pattern)
            : (min_size_bytes > 0 &&
               static_cast<uint64_t>(st.st_size) >= min_size_bytes);
    if (sparse) {
        files_truncated.fetch_add(1, std::memory_order_relaxed);
    } else {
        files_inlined.fetch_add(1, std::memory_order_relaxed);
    }
}

static void enqueue_sparse_file(ThreadPool& pool,
                              const fs::path& src_root,
                              const fs::path& backup_dir,
                              const std::string& relative) {
    pool.enqueue([src_root, backup_dir, relative] {
        const fs::path src = src_root / relative;
        const fs::path dst = backup_dir / relative;
        struct stat st{};
        const bool have_stat = stat(src.c_str(), &st) == 0;
        if (g_zip_pattern) {
            if (std::regex_search(relative, *g_zip_pattern)) {
                truncate_file(src, dst);
                files_truncated.fetch_add(1, std::memory_order_relaxed);
            } else {
                copy_small_file(src, dst);
                files_inlined.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (have_stat && min_size_bytes > 0 && static_cast<uint64_t>(st.st_size) < min_size_bytes) {
            copy_small_file(src, dst);
            files_inlined.fetch_add(1, std::memory_order_relaxed);
        } else {
            truncate_file(src, dst);
            if (min_size_bytes == 0) {
                files_inlined.fetch_add(1, std::memory_order_relaxed);
            } else {
                files_truncated.fetch_add(1, std::memory_order_relaxed);
            }
        }

        if (preserve_xattrs) {
            ssize_t list_len = listxattr(src.c_str(), nullptr, 0);
            if (list_len > 0) {
                std::vector<char> list_buf(list_len);
                list_len = listxattr(src.c_str(), list_buf.data(), list_buf.size());
                if (list_len > 0) {
                    size_t i = 0;
                    while (i < static_cast<size_t>(list_len)) {
                        std::string name = std::string(list_buf.data() + i);
                        i += name.size() + 1;
                        ssize_t val_len = getxattr(src.c_str(), name.c_str(), nullptr, 0);
                        if (val_len > 0) {
                            std::string value(val_len, '\0');
                            if (getxattr(src.c_str(), name.c_str(), value.data(), val_len) >= 0) {
                                (void)setxattr(dst.c_str(), name.c_str(), value.data(), value.size(), 0);
                            }
                        }
                    }
                }
            }
        }
    });
}

void write_uint16(std::ofstream& ofs, uint16_t val) {
    ofs.write(reinterpret_cast<const char*>(&val), 2);
}

void write_uint32(std::ofstream& ofs, uint32_t val) {
    ofs.write(reinterpret_cast<const char*>(&val), 4);
}

/**
 * Prints a nicely formatted table summarizing the operation.
 */
void print_summary_table() {
    double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
    uint64_t uncompressed = total_uncompressed_bytes.load();
    uint64_t compressed = total_compressed_bytes.load();
    double compression_ratio = uncompressed > 0 ? double(compressed) / uncompressed : 0.0;
    double throughput_gbps = elapsed > 0 ? (uncompressed / (1024.0 * 1024.0 * 1024.0)) / elapsed : 0.0;
    double total_uncompressed_gb = uncompressed / (1024.0 * 1024.0 * 1024.0);

    const int width_label = 30;
    const int width_value = 15;

    auto repeat = [](const char* c, int n) {
        std::string s;
        for (int i = 0; i < n; ++i) s += c;
        return s;
    };

    const char* top_left = "┌";
    const char* top_right = "┐";
    const char* bottom_left = "└";
    const char* bottom_right = "┘";
    const char* horizontal = "─";
    const char* vertical = "│";
    const char* top_sep = "┬";
    const char* mid_left = "├";
    const char* mid_right = "┤";
    const char* mid_sep = "┼";
    const char* mid_bottom_sep = "┴";

    std::lock_guard<std::recursive_mutex> lock(cout_mutex);

    std::cout << top_left << repeat(horizontal, width_label) << top_sep << repeat(horizontal, width_value) << top_right << "\n";

    std::cout << vertical << std::setw(width_label) << std::left << " Metric"
              << vertical << std::setw(width_value) << std::right << "Value" << vertical << "\n";

    std::cout << mid_left << repeat(horizontal, width_label) << mid_sep << repeat(horizontal, width_value) << mid_right << "\n";

    std::cout << vertical << std::setw(width_label) << std::left << " Sparse files truncated:"
              << vertical << std::setw(width_value) << std::right << files_truncated.load() << vertical << "\n";

    std::cout << vertical << std::setw(width_label) << std::left << " Files inlined:"
              << vertical << std::setw(width_value) << std::right << files_inlined.load() << vertical << "\n";

    std::cout << vertical << std::setw(width_label) << std::left << " Files hardlinked:"
              << vertical << std::setw(width_value) << std::right << files_hardlinked.load() << vertical << "\n";

    std::cout << vertical << std::setw(width_label) << std::left << " Files compressed:"
              << vertical << std::setw(width_value) << std::right << files_processed.load() << vertical << "\n";

    if (has_reference) {
        std::cout << vertical << std::setw(width_label) << std::left << " Files deleted:"
                  << vertical << std::setw(width_value) << std::right << deleted_files << vertical << "\n";

        std::cout << vertical << std::setw(width_label) << std::left << " Symlinks deleted:"
                  << vertical << std::setw(width_value) << std::right << deleted_symlinks << vertical << "\n";

        std::cout << vertical << std::setw(width_label) << std::left << " Directories deleted:"
                  << vertical << std::setw(width_value) << std::right << deleted_dirs << vertical << "\n";
    }

    std::cout << vertical << std::setw(width_label) << std::left << " Total uncompressed size (GB):"
              << vertical << std::setw(width_value) << std::right << std::fixed << std::setprecision(3) << total_uncompressed_gb << vertical << "\n";

    std::cout << vertical << std::setw(width_label) << std::left << " Compression ratio:"
              << vertical << std::setw(width_value) << std::right << std::fixed << std::setprecision(3) << compression_ratio << vertical << "\n";

    std::cout << vertical << std::setw(width_label) << std::left << " Processing rate (GB/s):"
              << vertical << std::setw(width_value) << std::right << std::fixed << std::setprecision(3) << throughput_gbps << vertical << "\n";

    std::cout << vertical << std::setw(width_label) << std::left << " Elapsed time (seconds):"
              << vertical << std::setw(width_value) << std::right << std::fixed << std::setprecision(3) << elapsed << vertical << "\n";

    std::cout << bottom_left << repeat(horizontal, width_label) << mid_bottom_sep << repeat(horizontal, width_value) << bottom_right << "\n\n";
}

// Add function to check if a file needs to be backed up
bool should_backup(const fs::path& src_path, const fs::path& ref_path) {
    // If the reference file doesn't exist in the mounted archive, it's new
    if (!fs::exists(fs::symlink_status(ref_path))) {
        return true;
    }

    // Use lstat to avoid dereferencing symlinks and get accurate types
    struct stat src_st{};
    struct stat ref_st{};
    if (lstat(src_path.c_str(), &src_st) != 0 || lstat(ref_path.c_str(), &ref_st) != 0) {
        return true;  // If we can't stat either, be safe and back it up
    }

    // Compare file types via mode bits
    auto src_mode_type = src_st.st_mode & S_IFMT;
    auto ref_mode_type = ref_st.st_mode & S_IFMT;
    if (src_mode_type != ref_mode_type) {
        return true;
    }

    // Symlinks: compare targets
    if (src_mode_type == S_IFLNK) {
        try {
            return fs::read_symlink(src_path) != fs::read_symlink(ref_path);
        } catch (...) {
            return true;
        }
    }

    // Regular files: compare size and mtime (second precision)
    if (src_mode_type == S_IFREG) {
        auto src_mtime = src_st.st_mtim.tv_sec;
        auto ref_mtime = ref_st.st_mtim.tv_sec;
        if (src_mtime != ref_mtime) return true;
        if (src_st.st_size != ref_st.st_size) return true;
        return false;
    }

    // Other types (dirs, devices, fifos) don't trigger backup here
    return false;
}

/**
 * Prints usage instructions to stderr.
 */
struct InodeKey {
    uint64_t dev;
    uint64_t ino;
    bool operator==(const InodeKey& other) const {
        return dev == other.dev && ino == other.ino;
    }
};

struct InodeKeyHash {
    size_t operator()(const InodeKey& key) const {
        return std::hash<uint64_t>()(key.dev) ^ (std::hash<uint64_t>()(key.ino) << 1);
    }
};

struct HpackDryRunStats {
    static constexpr size_t kBuckets = 10;
    std::array<size_t, kBuckets> file_counts{};
    std::array<uint64_t, kBuckets> byte_totals{};
    size_t unique_regular_files = 0;
    uint64_t unique_regular_bytes = 0;
    size_t hardlink_aliases = 0;
    size_t symlinks = 0;
    size_t directories = 0;
    size_t special_files = 0;
    size_t below_min_size_files = 0;
    uint64_t below_min_size_bytes = 0;
};

struct HpackDryRunProgress {
    std::atomic<size_t> files{0};
    std::atomic<size_t> dirs{0};
    std::atomic<size_t> symlinks{0};
    std::atomic<size_t> special{0};
    std::atomic<size_t> hardlinks{0};
};

static size_t file_size_bucket(uint64_t size) {
    static const uint64_t bounds[] = {
        1024ULL,
        4ULL * 1024,
        64ULL * 1024,
        256ULL * 1024,
        1024ULL * 1024,
        10ULL * 1024 * 1024,
        100ULL * 1024 * 1024,
        1024ULL * 1024 * 1024,
        10ULL * 1024 * 1024 * 1024,
    };
    for (size_t i = 0; i < 9; ++i) {
        if (size < bounds[i]) {
            return i;
        }
    }
    return 9;
}

static const char* file_size_bucket_label(size_t bucket) {
    static const char* labels[] = {
        "< 1K",
        "1K - 4K",
        "4K - 64K",
        "64K - 256K",
        "256K - 1M",
        "1M - 10M",
        "10M - 100M",
        "100M - 1G",
        "1G - 10G",
        ">= 10G",
    };
    return labels[bucket];
}

static void collect_dry_run_stats(const fs::path& src_root, uint64_t min_size_threshold,
                                  const ScanExclusions& exclusions,
                                  HpackDryRunStats& stats,
                                  HpackDryRunProgress* progress = nullptr) {
    std::unordered_set<InodeKey, InodeKeyHash> seen_inodes;
    seen_inodes.reserve(4096);

    std::function<void(const fs::path&, const std::string&)> walk;
    walk = [&](const fs::path& current, const std::string& relative) {
        for (const auto& entry : fs::directory_iterator(current)) {
            std::string entry_relative = relative;
            if (!entry_relative.empty()) {
                entry_relative += '/';
            }
            entry_relative += entry.path().filename().string();

            const auto type = entry.symlink_status().type();
            if (type == fs::file_type::directory) {
                if (is_nobackup_directory(entry.path())) {
                    continue;
                }
                stats.directories++;
                if (progress) {
                    progress->dirs.fetch_add(1, std::memory_order_relaxed);
                }
                walk(entry.path(), entry_relative);
            } else {
                if (should_exclude_from_scan(entry_relative, exclusions)) {
                    continue;
                }
                if (type == fs::file_type::symlink) {
                    stats.symlinks++;
                    if (progress) {
                        progress->symlinks.fetch_add(1, std::memory_order_relaxed);
                    }
                } else if (type == fs::file_type::regular) {
                    struct stat st{};
                    if (lstat(entry.path().c_str(), &st) != 0) {
                        continue;
                    }
                    const InodeKey key{static_cast<uint64_t>(st.st_dev),
                                       static_cast<uint64_t>(st.st_ino)};
                    if (!seen_inodes.insert(key).second) {
                        stats.hardlink_aliases++;
                        if (progress) {
                            progress->hardlinks.fetch_add(1, std::memory_order_relaxed);
                        }
                        continue;
                    }
                    if (progress) {
                        progress->files.fetch_add(1, std::memory_order_relaxed);
                    }
                    const uint64_t size = static_cast<uint64_t>(st.st_size);
                    const size_t bucket = file_size_bucket(size);
                    stats.file_counts[bucket]++;
                    stats.byte_totals[bucket] += size;
                    stats.unique_regular_files++;
                    stats.unique_regular_bytes += size;
                    if (min_size_threshold > 0 && size < min_size_threshold) {
                        stats.below_min_size_files++;
                        stats.below_min_size_bytes += size;
                    }
                } else if (type == fs::file_type::fifo || type == fs::file_type::block ||
                           type == fs::file_type::character) {
                    stats.special_files++;
                    if (progress) {
                        progress->special.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
    };

    walk(src_root, "");
}

static void print_dry_run_histogram(const HpackDryRunStats& stats, uint64_t min_size_threshold,
                                    std::ostream& os) {
    constexpr size_t bar_width = 36;
    size_t max_count = 0;
    for (size_t count : stats.file_counts) {
        max_count = std::max(max_count, count);
    }
    if (max_count == 0) {
        max_count = 1;
    }

    os << "File size distribution";
    if (stats.unique_regular_files > 0) {
        os << " (" << stats.unique_regular_files << " unique regular files, "
           << format_compact_bytes(stats.unique_regular_bytes) << ")";
    }
    os << ":\n\n";

    os << std::left << std::setw(12) << "Size range"
       << std::setw(bar_width + 3) << "Histogram"
       << std::right << std::setw(10) << "Files"
       << std::setw(14) << "Bytes"
       << std::setw(8) << "Share"
       << "\n";
    os << std::string(12 + bar_width + 3 + 10 + 14 + 8, '-') << "\n";

    for (size_t i = 0; i < HpackDryRunStats::kBuckets; ++i) {
        const size_t count = stats.file_counts[i];
        const uint64_t bytes = stats.byte_totals[i];
        const double share = stats.unique_regular_files > 0
            ? 100.0 * static_cast<double>(count) / stats.unique_regular_files
            : 0.0;
        const size_t bar_len = count > 0
            ? std::max<size_t>(1, (count * bar_width + max_count - 1) / max_count)
            : 0;

        os << std::left << std::setw(12) << file_size_bucket_label(i)
           << terminal_bar_blocks(bar_len, bar_width) << "  "
           << std::right << std::setw(10) << count
           << std::setw(14) << format_compact_bytes(bytes)
           << std::setw(7) << std::fixed << std::setprecision(1) << share << "%"
           << "\n";
    }

    os << "\nSummary:\n";
    os << "  Directories:       " << stats.directories << "\n";
    os << "  Symlinks:          " << stats.symlinks << "\n";
    os << "  Special files:     " << stats.special_files << "\n";
    if (stats.hardlink_aliases > 0) {
        os << "  Hardlink aliases:  " << stats.hardlink_aliases
           << " (same inode, not counted twice)\n";
    }
    if (min_size_threshold > 0) {
        os << "  Below --min-size (" << min_size_threshold << " B): "
           << stats.below_min_size_files << " files, "
           << format_compact_bytes(stats.below_min_size_bytes)
           << " (would be inlined in SquashFS)\n";
        const size_t zip_files = stats.unique_regular_files - stats.below_min_size_files;
        const uint64_t zip_bytes = stats.unique_regular_bytes - stats.below_min_size_bytes;
        os << "  At/above min-size: " << zip_files << " files, "
           << format_compact_bytes(zip_bytes) << " (would go to ZIP)\n";
    }
}

static int run_hpack_dry_run(const fs::path& src_root, uint64_t min_size_threshold,
                             const ScanExclusions& exclusions) {
    HpackDryRunStats stats;
    HpackDryRunProgress progress;
    const auto start = std::chrono::steady_clock::now();

    std::cout << "Dry run for " << src_root.string() << "\n";
    std::cout << ARROW_INDENT << "Scanning filesystem... " << std::flush;

    std::atomic<bool> scan_done_flag(false);
    std::thread scan_progress_thread([&] {
        while (!scan_done_flag.load(std::memory_order_acquire)) {
            {
                std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                std::cout << "\r" << ARROW_INDENT << "Scanning filesystem... "
                          << progress.files.load() << " files, "
                          << progress.dirs.load() << " dirs, "
                          << progress.symlinks.load() << " symlinks, "
                          << progress.special.load() << " special, "
                          << progress.hardlinks.load() << " hardlinks" << std::flush;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });

    try {
        collect_dry_run_stats(src_root, min_size_threshold, exclusions, stats, &progress);
    } catch (const fs::filesystem_error& e) {
        scan_done_flag.store(true, std::memory_order_release);
        scan_progress_thread.join();
        std::cerr << "\nError scanning " << src_root << ": " << e.what() << "\n";
        return 1;
    }

    scan_done_flag.store(true, std::memory_order_release);
    scan_progress_thread.join();

    const auto elapsed = std::chrono::steady_clock::now() - start;
    std::cout << "\r" << ARROW_INDENT << "Scanning filesystem... "
              << GREEN_CHECK << " (" << format_duration(elapsed) << ", "
              << progress.files.load() << " files, "
              << progress.dirs.load() << " dirs, "
              << progress.symlinks.load() << " symlinks, "
              << progress.special.load() << " special, "
              << progress.hardlinks.load() << " hardlinks)\n";

    print_dry_run_histogram(stats, min_size_threshold, std::cout);
    return 0;
}

void print_usage(const char* progname) {
    std::cerr << "Usage: " << progname
              << " <source> [<archive_prefix> <archive_name>] [options]\n"
              << "  source: directory, tar/tar.gz, rpm, http(s) URL to tar/rpm, s3:// prefix, or root:// tree\n";
    std::cerr << "Examples:\n"
              << "  " << progname << " /home/user/data/ /backup/ myarchive\n"
              << "  " << progname << " ./release.tar.gz /backup/ myarchive\n"
              << "  " << progname << " https://example.org/pkg.rpm /backup/ myarchive\n"
              << "  " << progname << " /home/user/data/ --dry-run\n"
              << "  " << progname << " /home/user/data/ --dry-run --min-size=4096\n"
              << "  " << progname << " s3://my-bucket/data/ /backup/ myarchive\n"
              << "  " << progname << " root://eos.example.org//eos/project/data/ /backup/ myarchive\n"
              << "  " << progname << " /home/user/data/ /backup/ myarchive --ref /backup/ previous\n"
              << "  " << progname << " /home/user/data/ /backup/ myarchive --zip-prefix=root://eos.example.org//eos/project/\n"
              << "  " << progname << " /srv/restic/repo/ /backup/ myarchive --zip-pattern='^data/'\n"
              << "Options:\n"
              << "  -n, --dry-run      Scan source only; print file size histogram (no archive)\n"
              << "  --ref <prefix> <name>  Use reference archive for incremental backup\n"
              << "  -d, --debug        Enable debug output\n"
              << "  -f, --force        Overwrite an existing archive directory\n"
              << "  -s, --silent       Suppress all output except errors\n"
              << "  -j, --json         Output statistics as JSON to stdout and archive.json\n"
              << "  --min-size=N       Inline files smaller than N bytes (not sparse)\n"
              << "  --zip-pattern=REGEX  Store only paths matching REGEX in ZIP; inline the rest\n"
              << "                       in SquashFS (disables --min-size selection)\n"
              << "  --capsule            Write CapsuleFS layout (namespace.sqsh, manifest.json,\n"
              << "                       payloads/payload-NNNN.zip; path-named ZIP members)\n"
              << "  --volume-size=N    Split ZIP archive into volumes of at most N bytes (K/M/G/T)\n"
              << "  --zstd-level=N     Zstandard compression level (1-22)\n"
              << "  --xattrs           Preserve extended attributes (xattr)\n"
              << "  --remote           Stage SquashFS/metadata locally and sync to remote archive_prefix\n"
              << "  --remote=URI       Remote archive at URI (ZIP + SquashFS/metadata; local staging)\n"
              << "  --zip-prefix=URI   Store ZIP volumes under a separate prefix (e.g. root://eos/.../)\n"
              << "  --authz=TOKEN      Append ?authz=TOKEN to each root:// or xrd:// ZIP open\n"
              << "  --storage-backend=NAME  Storage backend: posix, xrdcl, s3, or auto (default: auto)\n"
              << "  --keep-sparse      Keep the temporary sparse tree after backup (debug)\n"
              << "  --exclude-suffix=SUFFIX[,...]  Skip files whose names end with SUFFIX\n"
              << "  --exclude-pattern=REGEX        Skip files matching REGEX (repeatable)\n"
              << "  Directories containing a .nobackup marker are skipped entirely.\n"
              << "  -h, --help         Show this help message\n";
}

// Global variable to store reference mount point for cleanup
static fs::path g_ref_mount;
static fs::path g_sparse_temp;
static ScopedTempDirectory g_ref_mount_dir;

struct ActiveBackupSession {
    ThreadPool* compress_pool = nullptr;
    ThreadPool* trunc_pool = nullptr;
    ThreadPool* scan_pool = nullptr;
    ZipWriter* zip_writer = nullptr;
};

static ActiveBackupSession* g_active_backup = nullptr;

void cleanup_mounts();

static void remove_partial_backup_artifacts(const fs::path& work_dir,
                                            const ArchiveLocation& zip_loc,
                                            uint64_t volume_size_limit) {
    std::error_code ec;
    for (const auto& name : capsule::staged_metadata_names(capsule_format_mode)) {
        fs::remove(work_dir / name, ec);
    }

    if (capsule_format_mode) {
        if (volume_size_limit > 0) {
            for (uint32_t vol = 0; vol < 100000; ++vol) {
                const std::string path =
                    zip_loc.dir_path() + capsule::primary_payload_relpath(vol);
                if (!storage_exists(path, zip_loc.backend)) {
                    break;
                }
                storage_remove(path, zip_loc.backend);
            }
            storage_remove(zip_loc.dir_path() + capsule::kPayloadManifest, zip_loc.backend);
        } else {
            storage_remove(zip_loc.dir_path() + capsule::kPrimaryPayload, zip_loc.backend);
        }
        return;
    }

    if (volume_size_limit > 0) {
        for (uint32_t vol = 0; vol < 100000; ++vol) {
            const std::string path = zip_loc.file_path("archive." + std::to_string(vol) + ".zip");
            if (!storage_exists(path, zip_loc.backend)) {
                break;
            }
            storage_remove(path, zip_loc.backend);
        }
        storage_remove(zip_loc.file_path("archive.zip.manifest"), zip_loc.backend);
    } else {
        storage_remove(zip_loc.file_path("archive.zip"), zip_loc.backend);
    }
}

static int handle_backup_interrupt(const fs::path& work_dir,
                                   const ArchiveLocation& zip_loc,
                                   uint64_t volume_size_limit,
                                   ZipWriter& zip_writer,
                                   void* sqfs_session) {
    std::cerr << "Removing partial archive files...\n";

#ifdef HAVE_SQUASHFS_NG
    if (sqfs_session != nullptr) {
        sqfs_ng_session_abort(static_cast<sqfs_ng_session*>(sqfs_session));
    }
#else
    (void)sqfs_session;
#endif

    zip_writer.request_interrupt();
    zip_writer.finalize();
    remove_partial_backup_artifacts(work_dir, zip_loc, volume_size_limit);
    cleanup_mounts();

    if (orig_cout_buf != nullptr) {
        std::cout.rdbuf(orig_cout_buf);
    }

    g_active_backup = nullptr;
    hpack_interrupt::clear();
    return hpack_interrupt::exit_code();
}

// Cleanup function to unmount squashfs images
void cleanup_mounts() {
    if (!g_sparse_temp.empty() && fs::exists(g_sparse_temp)) {
        std::error_code ec;
        fs::remove_all(g_sparse_temp, ec);
        g_sparse_temp.clear();
    }
    if (!g_ref_mount.empty()) {
        std::string umount_cmd;
        if (geteuid() == 0) {
            umount_cmd = "umount '" + g_ref_mount.string() + "'";
        } else {
            umount_cmd = "fusermount -u '" + g_ref_mount.string() + "'";
        }
        
        if (std::system(umount_cmd.c_str()) != 0) {
            std::cerr << "Warning: Failed to unmount reference archive at " << g_ref_mount << "\n";
        }
        g_ref_mount.clear();
        g_ref_mount_dir = ScopedTempDirectory();
    }
}

// Signal handler
void signal_handler(int signum) {
    const char msg[] = "\nCaught signal; stopping backup...\n";
    (void)!::write(STDERR_FILENO, msg, sizeof(msg) - 1);

    hpack_interrupt::request(signum);
    if (g_active_backup != nullptr) {
        if (g_active_backup->scan_pool != nullptr) {
            g_active_backup->scan_pool->request_stop();
        }
        if (g_active_backup->trunc_pool != nullptr) {
            g_active_backup->trunc_pool->request_stop();
        }
        if (g_active_backup->compress_pool != nullptr) {
            g_active_backup->compress_pool->request_stop();
        }
        if (g_active_backup->zip_writer != nullptr) {
            g_active_backup->zip_writer->request_interrupt();
        }
    }
    cleanup_mounts();
}

// Function to store deleted items
void store_deleted_items(const fs::path& zip_dir, const std::map<fs::path, fs::file_type>& deleted_items) {
    std::ofstream deleted_file(zip_dir / "archive.deleted");
    if (!deleted_file) {
        throw std::runtime_error("Failed to create archive.deleted file");
    }
    
    for (const auto& [path, type] : deleted_items) {
        std::string path_str = path.string();
        // Add trailing slash for directories
        if (type == fs::file_type::directory) {
            if (!path_str.empty() && path_str.back() != '/') {
                path_str += '/';
            }
        }
        deleted_file << path_str << '\n';
    }
}

// Add after other global variables
std::unique_ptr<SQLiteStore> rctime_db;

// Add function to get xattr
std::string get_xattr(const fs::path& path, const char* name) {
    char buffer[1024];
    ssize_t len = getxattr(path.c_str(), name, buffer, sizeof(buffer));
    if (len < 0) return "";
    return std::string(buffer, len);
}

// Detect if mksquashfs supports the -min-sparse-copy option
static bool mksquashfs_supports_min_sparse_copy() {
	FILE* pipe = popen("mksquashfs -help-section build 2>/dev/null", "r");
	if (!pipe) return false;
	char line[512];
	bool found = false;
	while (fgets(line, sizeof(line), pipe)) {
		if (strstr(line, "min-sparse-copy") != nullptr) {
			found = true;
			break;
		}
	}
	pclose(pipe);
	return found;
}

// Detect if mksquashfs supports zstd compression (-comp zstd) by parsing -help-all
static bool mksquashfs_supports_zstd() {
	FILE* pipe = popen("mksquashfs -help-all 2>/dev/null", "r");
	if (!pipe) return false;
	char line[512];
	bool has_zstd = false;
	while (fgets(line, sizeof(line), pipe)) {
		if (strstr(line, "zstd") != nullptr) {
			has_zstd = true;
			break;
		}
	}
	pclose(pipe);
	return has_zstd;
}

// Detect if mksquashfs supports -Xcompression-level (tuning for compressors like zstd)
static bool mksquashfs_supports_xcompression_level() {
	FILE* pipe = popen("mksquashfs -help-all 2>/dev/null", "r");
	if (!pipe) return false;
	char line[512];
	bool has_xlevel = false;
	while (fgets(line, sizeof(line), pipe)) {
		if (strstr(line, "-Xcompression-level") != nullptr) {
			has_xlevel = true;
			break;
		}
	}
	pclose(pipe);
	return has_xlevel;
}

// Detect if mksquashfs supports -small-readers / -block-readers (squashfs-tools 4.7+)
static bool mksquashfs_supports_reader_options() {
	FILE* pipe = popen("mksquashfs -help-all 2>/dev/null", "r");
	if (!pipe) return false;
	char line[512];
	bool found = false;
	while (fgets(line, sizeof(line), pipe)) {
		if (strstr(line, "small-readers") != nullptr) {
			found = true;
			break;
		}
	}
	pclose(pipe);
	return found;
}

static void print_log_tail(std::ostream& os, const fs::path& path, size_t max_lines = 30) {
	std::ifstream f(path);
	if (!f) return;
	std::vector<std::string> lines;
	std::string line;
	while (std::getline(f, line)) {
		lines.push_back(line);
	}
	size_t start = lines.size() > max_lines ? lines.size() - max_lines : 0;
	for (size_t i = start; i < lines.size(); ++i) {
		os << lines[i] << '\n';
	}
}

static int main_impl(int argc, char** argv) {
    hpack_interrupt::clear();

    // Register signal handlers
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGABRT, signal_handler);
    
    // Register cleanup function to run at normal program exit
    std::atexit(cleanup_mounts);

    int zstd_level = 3; // default compression level
    can_change_owner = (geteuid() == 0);
    fs::path ref_archive;
    fs::path ref_mount;
    std::string password;
    std::string crypt_dir;
    std::optional<StorageBackend> storage_backend_override;
    bool remote_mode = false;
    bool dry_run_mode = false;
    bool min_size_cli = false;
    std::optional<std::string> zip_prefix_override;

    std::vector<std::string> positional;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--ref" && i + 2 < argc) {
            has_reference = true;
            const fs::path ref_prefix = argv[++i];
            const std::string ref_name = argv[++i];
            if (!validate_archive_name(ref_name, "Reference archive name")) {
                return 1;
            }
            ref_archive = fs::path(resolve_archive(ref_prefix.string(), ref_name).file_path("archive.sqsh"));
        } else {
            bool authz_parse_error = false;
            bool remote_parse_error = false;
            if (parse_authz_cli_arg(arg, &authz_parse_error)) {
                if (authz_parse_error) {
                    return 1;
                }
            } else if (parse_remote_cli_arg(arg, &remote_mode, &zip_prefix_override, &remote_parse_error)) {
                if (remote_parse_error) {
                    return 1;
                }
            } else if (arg.rfind("--zip-prefix=", 0) == 0) {
            const std::string value = normalize_storage_uri(arg.substr(13));
            if (value.empty()) {
                std::cerr << "Invalid value for --zip-prefix.\n";
                return 1;
            }
            if (zip_prefix_override) {
                std::cerr << "Error: remote ZIP prefix specified more than once "
                             "(use only one of --remote=URI and --zip-prefix=URI).\n";
                return 1;
            }
            zip_prefix_override = value;
        } else if (arg.rfind("--storage-backend=", 0) == 0) {
            const std::string value = arg.substr(18);
            if (value == "auto") {
                storage_backend_override = std::nullopt;
            } else {
                auto parsed = parse_storage_backend_option(value);
                if (!parsed) {
                    std::cerr << "Invalid value for --storage-backend (use posix, xrdcl, s3, or auto).\n";
                    return 1;
                }
                storage_backend_override = parsed;
            }
        } else if (arg == "-d" || arg == "--debug") {
            debug_mode = true;
        } else if (arg == "-n" || arg == "--dry-run") {
            dry_run_mode = true;
        } else if (arg == "-f" || arg == "--force") {
            force_mode = true;
        } else if (arg == "-s" || arg == "--silent") {
            silent_mode = true;
        } else if (arg == "-j" || arg == "--json") {
            json_mode = true;
            silent_mode = true;
        } else if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (arg.rfind("--min-size=", 0) == 0) {
            std::string val = arg.substr(11);
            try {
                min_size_bytes = std::stoull(val);
                min_size_cli = true;
            } catch (...) {
                std::cerr << "Invalid value for --min-size.\n";
                return 1;
            }
        } else if (arg.rfind("--zip-pattern=", 0) == 0) {
            g_zip_pattern_str = arg.substr(14);
            if (g_zip_pattern_str.empty()) {
                std::cerr << "Error: --zip-pattern requires a regular expression.\n";
                return 1;
            }
            try {
                g_zip_pattern.emplace(g_zip_pattern_str,
                                      std::regex::ECMAScript | std::regex::optimize);
            } catch (const std::regex_error& e) {
                std::cerr << "Error: invalid --zip-pattern regex: " << e.what() << "\n";
                return 1;
            }
        } else if (arg == "--capsule") {
            capsule_format_mode = true;
        } else if (arg.rfind("--volume-size=", 0) == 0) {
            if (!parse_byte_size(arg.substr(14), volume_size_bytes)) {
                std::cerr << "Invalid value for --volume-size (use e.g. 10G, 512M).\n";
                return 1;
            }
        } else if (arg == "--xattrs") {
            preserve_xattrs = true;
        } else if (arg == "--keep-sparse") {
            keep_sparse_mode = true;
        } else if (arg.rfind("--exclude-suffix=", 0) == 0) {
            append_comma_separated_tokens(arg.substr(17), g_scan_exclusions.suffixes);
        } else if (arg.rfind("--exclude-pattern=", 0) == 0) {
            std::string error;
            if (!append_exclude_pattern(arg.substr(18), g_scan_exclusions, &error)) {
                std::cerr << "Error: " << error << "\n";
                return 1;
            }
        } else if (arg == "--cleanup") {
            // Deprecated: sparse tree is removed by default now.
            if (debug_mode) {
                std::cerr << "Warning: --cleanup is deprecated (sparse tree is always removed).\n";
            }
        } else if (arg.rfind("--zstd-level=", 0) == 0) {
            std::string val = arg.substr(14);
            try {
                zstd_level = std::stoi(val);
                if (zstd_level < 1 || zstd_level > 22) throw std::out_of_range("invalid level");
            } catch (...) {
                std::cerr << "Invalid value for --zstd-level.\n";
                return 1;
            }
        } else if (arg[0] == '-') {
            std::cerr << "Unknown argument: " << arg << "\n";
            return 1;
        } else {
            positional.push_back(arg);
        }
        }
    }

    if (dry_run_mode) {
        if (positional.empty()) {
            std::cerr << "Dry run requires <source_dir>.\n";
            print_usage(argv[0]);
            return 1;
        }
        if (positional.size() > 1) {
            std::cerr << "Note: archive arguments are ignored in dry-run mode.\n";
        }
        if (is_s3_uri(positional[0])) {
            std::cerr << "Dry-run mode does not support S3 object sources.\n";
            return 1;
        }
        if (is_xroot_source_uri(positional[0])) {
            std::cerr << "Dry-run mode does not support XRootD source trees.\n";
            return 1;
        }
#ifdef HAVE_PACKAGE_SOURCE
        if (is_package_source_uri(positional[0])) {
            std::cerr << "Dry-run mode does not support package archive sources.\n";
            return 1;
        }
#else
        if (is_package_source_uri(positional[0])) {
            std::cerr << "Package archive sources require libarchive; rebuild hpack with libarchive-devel.\n";
            return 1;
        }
#endif
        const fs::path src_root = positional[0];
        if (!fs::is_directory(src_root)) {
            std::cerr << "Source directory does not exist or is not a directory.\n";
            return 1;
        }
        if (silent_mode) {
            return 0;
        }
        return run_hpack_dry_run(src_root, min_size_bytes, g_scan_exclusions);
    }

    if (positional.size() < 3) {
        print_usage(argv[0]);
        return 1;
    }

    if (g_zip_pattern) {
        if (min_size_cli && !silent_mode) {
            std::cerr << "Note: --zip-pattern overrides --min-size; size threshold disabled.\n";
        }
        // Restore relies on min_size_bytes=0 so every ZIP-present path is fetched
        // back regardless of size; the regex (not size) drove store selection.
        min_size_bytes = 0;
    }

    fs::path src_root = positional[0];
    const bool s3_object_source = is_s3_uri(positional[0]);
    const bool xroot_source = is_xroot_source_uri(positional[0]);
    PackageSourceKind package_kind = PackageSourceKind::None;
    bool package_source = is_package_source_uri(positional[0], &package_kind);
#ifdef HAVE_PACKAGE_SOURCE
    std::string package_source_uri;
#endif
    fs::path archive_prefix = positional[1];
    const std::string archive_name = positional[2];

    if (s3_object_source && has_reference) {
        std::cerr << "S3 object mode does not support --ref incremental backups.\n";
        return 1;
    }
    if (xroot_source && has_reference) {
        std::cerr << "XRootD source mode does not support --ref incremental backups.\n";
        return 1;
    }
#ifdef HAVE_PACKAGE_SOURCE
    if (package_source && has_reference) {
        std::cerr << "Package source mode does not support --ref incremental backups.\n";
        return 1;
    }
#else
    if (package_source) {
        std::cerr << "Package archive sources require libarchive; rebuild hpack with libarchive-devel.\n";
        return 1;
    }
#endif

    if (!validate_archive_name(archive_name)) {
        return 1;
    }

    const ArchiveLocation archive_loc =
        resolve_archive(archive_prefix.string(), archive_name, storage_backend_override);
    const ArchiveLocation zip_loc =
        resolve_zip_location(archive_loc, zip_prefix_override, std::nullopt, storage_backend_override);
    if (!validate_storage_backend(archive_loc.backend)) {
        return 1;
    }
    if (!validate_storage_backend(zip_loc.backend)) {
        return 1;
    }
    if (!validate_remote_cli_option(archive_loc, remote_mode, &zip_loc)) {
        return 1;
    }

    const bool stage_metadata =
        archive_metadata_staging(archive_loc, remote_mode, zip_loc);
    const ArchiveLocation metadata_publish_loc =
        archive_metadata_publish_target(archive_loc, remote_mode, zip_loc);

    ScopedTempDirectory metadata_stage;
    fs::path work_dir;
    if (!stage_metadata) {
        work_dir = archive_loc.dir_path();
    } else {
        metadata_stage = ScopedTempDirectory("hpack_stage_");
        if (!metadata_stage.valid()) {
            std::cerr << "Failed to create local staging directory for remote archive.\n";
            return 1;
        }
        work_dir = metadata_stage.path();
    }

    // Validate reference archive if provided
    if (has_reference) {
        if (!fs::exists(ref_archive)) {
            std::cerr << "Reference archive does not exist: " << ref_archive << "\n";
            return 1;
        }
        
        g_ref_mount_dir = ScopedTempDirectory("hpack_ref_");
        if (!g_ref_mount_dir.valid()) {
            std::cerr << "Failed to create temporary mount point.\n";
            return 1;
        }
        g_ref_mount = g_ref_mount_dir.path();
        
        // Mount reference archive
        std::string mount_cmd;
        if (geteuid() == 0) {
            mount_cmd = "mount -t squashfs '" + ref_archive.string() + "' '" + g_ref_mount.string() + "'";
        } else {
            mount_cmd = "squashfuse '" + ref_archive.string() + "' '" + g_ref_mount.string() + "'";
        }
        
        if (std::system(mount_cmd.c_str()) != 0) {
            std::cerr << "Failed to mount reference archive.\n";
            g_ref_mount.clear();
            g_ref_mount_dir = ScopedTempDirectory();
            return 1;
        }
        ref_mount = g_ref_mount;  // Use the global mount point
    }

    // Check source directory exists and is directory
    if (!s3_object_source && !xroot_source && !package_source && !fs::is_directory(src_root)) {
        if (is_http_url(positional[0])) {
            std::cerr << "HTTP(S) sources require a tar/tar.gz/rpm URL and an hpack build with libarchive.\n";
        } else {
            std::cerr << "Source must be a directory, package archive, s3:// URI, or root:// tree.\n";
        }
        return 1;
    }
#ifdef HAVE_PACKAGE_SOURCE
    if (package_source && is_http_url(positional[0])) {
#ifndef HAVE_LIBCURL
        std::cerr << "HTTP(S) package sources require libcurl; rebuild hpack with libcurl-devel.\n";
        return 1;
#endif
    }
    if (package_source && !is_http_url(positional[0])) {
        std::error_code ec;
        if (!fs::exists(src_root, ec)) {
            std::cerr << "Package file does not exist: " << src_root << "\n";
            return 1;
        }
    }
#endif

    if (archive_storage_exists(archive_loc, &zip_loc)) {
        if (!force_mode) {
            std::cerr << "Archive '" << archive_loc.dir_path() << "' already exists.\n";
            return 1;
        }
    } else if (!stage_metadata) {
        std::error_code ec;
        fs::create_directories(work_dir, ec);
        if (ec || !fs::is_directory(work_dir, ec)) {
            std::cerr << "Failed to create archive directory '" << work_dir << "'.\n";
            return 1;
        }
    }
    // stage_metadata: work_dir was already created by mkdtemp above.

    // Open log file and setup dual streams
    std::ofstream log_file((work_dir / "archive.log").string());
    if (!log_file) {
        std::cerr << "Failed to open log file for writing.\n";
        return 1;
    }

    orig_cout_buf = std::cout.rdbuf(); // save original cout buffer
    hpack_progress_set_console(orig_cout_buf);

    DualOStream dcout(std::cout, log_file);
    DualOStream dcerr(std::cerr, log_file);

    // Redirect std::cout and std::cerr to dual streams (logs + console)
    std::cout.rdbuf(dcout.rdbuf());
    std::cerr.rdbuf(dcerr.rdbuf());

    if (xroot_source) {
#ifndef HAVE_XRDCL_STORAGE
        std::cerr << "XRootD source URLs require XRootD client support at build time.\n";
        std::cout.rdbuf(orig_cout_buf);
        return 1;
#else
        HpackXrootOptions xroot_opts;
        xroot_opts.source_uri = normalize_storage_uri(positional[0]);
        xroot_opts.archive_loc = archive_loc;
        xroot_opts.zip_loc = zip_loc;
        xroot_opts.metadata_publish_loc = metadata_publish_loc;
        xroot_opts.work_dir = work_dir;
        xroot_opts.volume_size_bytes = volume_size_bytes;
        xroot_opts.min_size_bytes = min_size_bytes;
        xroot_opts.zstd_level = zstd_level;
        xroot_opts.silent_mode = silent_mode;
        xroot_opts.debug_mode = debug_mode;
        xroot_opts.json_mode = json_mode;
        xroot_opts.use_remote = stage_metadata;
        xroot_opts.exclusions = g_scan_exclusions;
        xroot_opts.zip_pattern = g_zip_pattern;
        xroot_opts.zip_pattern_str = g_zip_pattern_str;
        xroot_opts.capsule_format = capsule_format_mode;
        const int rc = hpack_xroot_source_mode(xroot_opts);
        std::cout.rdbuf(orig_cout_buf);
        return rc;
#endif
    }

    if (s3_object_source) {
        HpackS3Options s3_opts;
        s3_opts.source_uri = positional[0];
        s3_opts.archive_loc = archive_loc;
        s3_opts.zip_loc = zip_loc;
        s3_opts.work_dir = work_dir;
        s3_opts.volume_size_bytes = volume_size_bytes;
        s3_opts.zstd_level = zstd_level;
        s3_opts.silent_mode = silent_mode;
        s3_opts.json_mode = json_mode;
        s3_opts.use_remote = stage_metadata;
        s3_opts.metadata_publish_loc = metadata_publish_loc;
        s3_opts.zip_pattern = g_zip_pattern;
        s3_opts.zip_pattern_str = g_zip_pattern_str;
        s3_opts.capsule_format = capsule_format_mode;
        const int rc = hpack_s3_object_mode(s3_opts);
        std::cout.rdbuf(orig_cout_buf);
        return rc;
    }

#ifdef HAVE_PACKAGE_SOURCE
    ScopedTempDirectory package_extract_dir;
    if (package_source && package_kind == PackageSourceKind::Tar) {
        package_extract_dir = ScopedTempDirectory("hpack_pkg_extract_");
        if (!package_extract_dir.valid()) {
            std::cerr << "Failed to create temporary extraction directory.\n";
            std::cout.rdbuf(orig_cout_buf);
            return 1;
        }

        std::string extract_error;
        bool extracted = false;
        if (is_http_url(positional[0])) {
            if (!silent_mode) {
                std::cout << "Streaming package archive into tar...\n";
            }
            extracted = extract_tar_from_http(positional[0], package_extract_dir.path(),
                                              &extract_error);
        } else {
            if (!silent_mode) {
                std::cout << "Extracting package archive to temporary directory...\n";
            }
            std::error_code ec;
            const fs::path archive_path = fs::absolute(positional[0], ec);
            extracted = extract_tar_archive(archive_path, package_extract_dir.path(),
                                            &extract_error);
        }

        if (!extracted) {
            std::cerr << (extract_error.empty() ? "Failed to extract package archive."
                                                : extract_error)
                      << "\n";
            std::cout.rdbuf(orig_cout_buf);
            return 1;
        }

        package_source_uri = positional[0];
        if (!is_http_url(positional[0])) {
            std::error_code abs_ec;
            const fs::path abs = fs::absolute(positional[0], abs_ec);
            if (!abs_ec) {
                package_source_uri = abs.string();
            }
        }
        src_root = package_extract_dir.path();
        package_source = false;
    }

    if (package_source) {
        HpackPackageOptions pkg_opts;
        pkg_opts.source_uri = positional[0];
        pkg_opts.kind = package_kind;
        pkg_opts.archive_loc = archive_loc;
        pkg_opts.zip_loc = zip_loc;
        pkg_opts.metadata_publish_loc = metadata_publish_loc;
        pkg_opts.work_dir = work_dir;
        pkg_opts.volume_size_bytes = volume_size_bytes;
        pkg_opts.min_size_bytes = min_size_bytes;
        pkg_opts.zstd_level = zstd_level;
        pkg_opts.silent_mode = silent_mode;
        pkg_opts.debug_mode = debug_mode;
        pkg_opts.json_mode = json_mode;
        pkg_opts.use_remote = stage_metadata;
        pkg_opts.exclusions = g_scan_exclusions;
        pkg_opts.zip_pattern = g_zip_pattern;
        pkg_opts.zip_pattern_str = g_zip_pattern_str;
        pkg_opts.capsule_format = capsule_format_mode;
        const int rc = hpack_package_mode(pkg_opts);
        std::cout.rdbuf(orig_cout_buf);
        return rc;
    }
#endif

	// Full backups archive the entire source tree; incremental backups archive
	// only changed paths as a delta overlay on the reference archive.
#ifdef HAVE_SQUASHFS_NG
	const bool use_sqfs_ng = true;
	const bool direct_squash_mode = !has_reference;
	const bool use_sparse_tree = false;
#else
	const bool use_sqfs_ng = false;
	const bool direct_squash_mode =
		mksquashfs_supports_min_sparse_copy() && !has_reference;
	const bool use_sparse_tree = has_reference && !direct_squash_mode;
#endif
	if (use_sqfs_ng) {
		if (has_reference) {
			PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT
				<< "Using squashfs-tools-ng incremental delta mode with --min-size.\n");
		} else {
			PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT
				<< "Using squashfs-tools-ng direct mode with --min-size.\n");
		}
	} else if (direct_squash_mode) {
		PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT
			<< "Detected mksquashfs support for -min-sparse-copy; enabling direct mode.\n");
	} else if (has_reference && debug_mode) {
		PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT
			<< "Using sparse-tree delta with mksquashfs for incremental backup.\n");
	}
	bool squashfs_zstd = false;
	bool squashfs_xlevel = false;
	bool squashfs_readers = false;
	if (!use_sqfs_ng) {
		squashfs_zstd = mksquashfs_supports_zstd();
		squashfs_xlevel = squashfs_zstd && mksquashfs_supports_xcompression_level();
		squashfs_readers = mksquashfs_supports_reader_options();
		if (squashfs_zstd) {
			PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT << "Detected mksquashfs support for zstd compression; will use -comp zstd"
				<< (squashfs_xlevel ? " with -Xcompression-level" : "") << ".\n");
		}
		if (!squashfs_readers && debug_mode) {
			PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT << "mksquashfs does not support parallel reader options; using defaults.\n");
		}
	}

    fs::path backup_dir;
    if (use_sparse_tree) {
        backup_dir = make_temp_directory("hpack_sparse_");
        if (backup_dir.empty()) {
            std::cerr << "Failed to create temporary sparse tree directory.\n";
            return 1;
        }
        g_sparse_temp = backup_dir;
        if (debug_mode) {
            PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT << "Using temporary sparse tree: "
                << backup_dir << "\n");
        }
    }

    start_time = std::chrono::steady_clock::now();

    // Track deleted items when doing incremental backup
    std::map<fs::path, fs::file_type> deleted_items;

    // Directories need metadata retained until timestamps are applied at the end.
    struct DirEntry {
        fs::path backup_path;
        uid_t uid;
        gid_t gid;
        struct timespec atim;
        struct timespec mtim;
        std::map<std::string, std::string> xattrs;
    };
    std::vector<DirEntry> directories;

    unsigned int threads = std::thread::hardware_concurrency();
    if (threads == 0) threads = 4;

    // Cap queued work so a fast directory walk cannot accumulate millions of tasks in RAM.
    const size_t max_task_queue = std::max(size_t(256), size_t(threads) * 32);

    std::unordered_map<InodeKey, std::string, InodeKeyHash> first_dst_for_key;
    std::vector<std::pair<std::string, std::string>> hardlinks_to_create;

    const size_t max_zip_queue = std::max(size_t(32), size_t(threads) * 4);

    ThreadPool trunc_pool(threads, max_task_queue);
    ZipWriter zip_writer(zip_loc, volume_size_bytes, max_zip_queue,
                         capsule_format_mode ? ZipVolumeLayout::Capsule : ZipVolumeLayout::Legacy);
    ThreadPool compress_pool(threads, max_task_queue);

    ActiveBackupSession active_backup;
    active_backup.trunc_pool = &trunc_pool;
    active_backup.compress_pool = &compress_pool;
    active_backup.zip_writer = &zip_writer;
    g_active_backup = &active_backup;

    files_processed = 0;
    files_truncated = 0;
    files_inlined = 0;
    files_hardlinked = 0;
    total_uncompressed_bytes = 0;
    total_compressed_bytes = 0;
    zip_progress_bytes_done = 0;
    zip_progress_bytes_total = 0;

    // Initialize SQLite database for rctime
    rctime_db = std::make_unique<SQLiteStore>(work_dir / "archive.sqlt");

    // If we have a reference, load its rctime database
    std::unique_ptr<SQLiteStore> ref_rctime_db;
    if (has_reference) {
        fs::path ref_db_path = ref_archive.parent_path() / "archive.sqlt";
        if (fs::exists(ref_db_path)) {
            ref_rctime_db = std::make_unique<SQLiteStore>(ref_db_path);
        }
    }

    // Top-level rctime optimization: if unchanged vs reference, skip scanning entirely
    {
        std::string root_rctime = get_xattr(src_root, "ceph.dir.rctime");
        if (!root_rctime.empty()) {
            try {
                rctime_db->set("", root_rctime);
            } catch (const std::exception& e) {
                std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                std::cerr << "Failed to store rctime for root: " << e.what() << "\n";
            }
            if (has_reference && ref_rctime_db) {
                std::string ref_root_rctime = ref_rctime_db->get("");
                if (!ref_root_rctime.empty() && ref_root_rctime == root_rctime) {
                    if (debug_mode) {
                        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                        dcout << ARROW_INDENT << "Top-level directory unchanged (rctime); skipping scan and backup.\n";
                    }

                    // Finalize minimal stats and write JSON if requested
                    auto total_duration = std::chrono::steady_clock::now() - start_time;
                    stats.total_duration = std::chrono::duration<double>(total_duration).count();
#ifdef HAVE_PACKAGE_SOURCE
                    if (!package_source_uri.empty()) {
                        stats.source_path = package_source_uri;
                        stats.source_type = "package";
                    } else {
                        stats.source_path = src_root.string();
                    }
#else
                    stats.source_path = src_root.string();
#endif
                    stats.archive_path = archive_loc.dir_path();
                    stats.archive_name = archive_name;
                    if (has_reference) {
                        stats.reference_archive_path = ref_archive.parent_path().string();
                    }

                    // Hostname and timestamp
                    char hostname_buf[256] = {0};
                    gethostname(hostname_buf, sizeof(hostname_buf));
                    stats.hostname = hostname_buf;
                    auto now = std::chrono::system_clock::now();
                    std::time_t now_c = std::chrono::system_clock::to_time_t(now);
                    std::tm local_tm;
                    localtime_r(&now_c, &local_tm);
                    char datetime_str[100];
                    strftime(datetime_str, sizeof(datetime_str), "%Y-%m-%dT%H:%M:%S%z", &local_tm);
                    stats.timestamp = datetime_str;

                    const std::string stats_json = stats.to_json();
                    if (capsule_format_mode) {
                        std::ofstream manifest_file((work_dir / capsule::kManifestJson).string());
                        if (!manifest_file) {
                            std::cerr << "Failed to write manifest.json\n";
                            return 1;
                        }
                        manifest_file << capsule::compose_manifest(stats_json,
                                                                   {capsule::kPrimaryPayload});
                    } else {
                        std::ofstream json_file((work_dir / capsule::kLegacyJson).string());
                        if (!json_file) {
                            std::cerr << "Failed to write archive.json\n";
                            return 1;
                        }
                        json_file << stats_json;
                    }
                    if (json_mode) {
                        std::cout << stats_json;
                    }
                    return 0;
                }
            }
        }
    }

    const fs::path sqsh_file =
        work_dir / (capsule_format_mode ? capsule::kNamespaceSqsh : capsule::kLegacySqsh);
    const std::string sqsh_path = sqsh_file.string();

#ifdef HAVE_SQUASHFS_NG
    sqfs_ng_session* sqfs_session = nullptr;
    bool sqfs_add_failed = false;
    std::mutex sqfs_add_mutex;
    std::mutex scan_hardlink_mutex;
    std::mutex scan_rctime_mutex;
    if (use_sqfs_ng) {
        if (sqfs_ng_session_begin(&sqfs_session, sqsh_path.c_str(), min_size_bytes,
                                  threads, zstd_level) != 0) {
            std::cerr << "Failed to initialize squashfs writer\n";
            return 1;
        }
        if (g_zip_pattern) {
            sqfs_ng_session_set_sparse_policy(sqfs_session, zip_pattern_sqfs_policy,
                                              &*g_zip_pattern);
        }
    }
    auto add_sqfs_entry = [&](sqfs_ng_entry_kind kind, const std::string& rel,
                              const struct stat& st, const char* link_target,
                              const char* source_path) {
        if (sqfs_session == nullptr || sqfs_add_failed) {
            return;
        }
        std::lock_guard<std::mutex> lock(sqfs_add_mutex);
        if (sqfs_ng_session_add(sqfs_session, kind, rel.c_str(), &st, link_target,
                                source_path) != 0) {
            sqfs_add_failed = true;
            std::lock_guard<std::recursive_mutex> cout_lock(cout_mutex);
            std::cerr << "Failed to add squashfs entry: " << rel << "\n";
        }
    };
    const unsigned scan_threads =
        std::min(10u, std::max(4u, threads));
    std::unique_ptr<ThreadPool> scan_pool;
    if (use_sqfs_ng) {
        // Directory-scan tasks are small; an bounded queue deadlocks when workers
        // recurse into subdirectories via enqueue().
        scan_pool = std::make_unique<ThreadPool>(scan_threads, 0);
    }
    ThreadPool* parallel_scan = scan_pool.get();
    active_backup.scan_pool = parallel_scan;
#else
    ThreadPool* parallel_scan = nullptr;
    active_backup.scan_pool = nullptr;
#endif

    PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT << "Scanning and processing filesystem... " << std::flush);
    auto scan_start = std::chrono::steady_clock::now();

    std::atomic<bool> scan_done_flag(false);
    std::thread scan_progress_thread([&]{
        if (!silent_mode) {
            while (!scan_done_flag.load(std::memory_order_acquire)) {
                {
                    std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                    dcout << "\r" << ARROW_INDENT << "Scanning and processing filesystem... "
                          << scan_files.load() << " files, "
                          << scan_dirs.load() << " dirs, "
                          << scan_symlinks.load() << " symlinks, "
                          << scan_special.load() << " special, "
                          << scan_hardlinks.load() << " hardlinks";
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    });

    std::unordered_set<InodeKey, InodeKeyHash> seen_hardlink_keys;
    seen_hardlink_keys.reserve(1024);

    const auto enqueue_zip_compression = [&](const std::string& relative_str,
                                             const struct stat& st_meta) {
        if (!payload_goes_to_zip(relative_str,
                                 static_cast<uint64_t>(st_meta.st_size))) {
            files_processed.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        zip_progress_bytes_total.fetch_add(static_cast<uint64_t>(st_meta.st_size),
                                         std::memory_order_relaxed);
        const time_t mtime = st_meta.st_mtim.tv_sec;
        const uint16_t mod_time = dos_time(mtime);
        const uint16_t mod_date = dos_date(mtime);
        compress_pool.enqueue([src_root, relative = relative_str, mod_time, mod_date,
                               zstd_level, min_size = min_size_bytes, &zip_writer] {
            compress_to_temp_file(src_root / relative, relative, mod_time, mod_date,
                                  zstd_level, min_size, zip_writer);
            files_processed.fetch_add(1, std::memory_order_relaxed);
        });
    };

    // Custom recursive directory iterator that checks rctime
    std::function<void(const fs::path&, const fs::path&)> scan_directory;
    scan_directory = [&](const fs::path& current_path, const fs::path& relative_base) {
        if (hpack_interrupt::is_requested()) {
            return;
        }
        try {
            for (const auto& entry : fs::directory_iterator(current_path)) {
                if (hpack_interrupt::is_requested()) {
                    return;
                }
                // Get the path as string and remove the base path prefix
                std::string full_path = entry.path().string();
                std::string base_path = relative_base.string();
                if (full_path.find(base_path) == 0) {
                    full_path = full_path.substr(base_path.length());
                    // Remove leading slash if present
                    if (!full_path.empty() && full_path[0] == '/') {
                        full_path = full_path.substr(1);
                    }
                }
                fs::path entry_relative = full_path;
                fs::path backup_path = backup_dir / entry_relative;
                fs::path ref_path = ref_mount / entry_relative;
                
                auto type = entry.symlink_status().type();
                bool needs_backup = !has_reference || should_backup(entry.path(), ref_path);

                if (type == fs::file_type::directory &&
                    is_nobackup_directory(entry.path())) {
                    if (debug_mode) {
                        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                        dcout << "Skipping .nobackup directory: " << entry_relative << "\n";
                    }
                    continue;
                }
                if (type != fs::file_type::directory &&
                    should_exclude_from_scan(entry_relative.string(), g_scan_exclusions)) {
                    if (debug_mode) {
                        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                        dcout << "Skipping excluded path: " << entry_relative << "\n";
                    }
                    continue;
                }

                // For directories, check rctime before recursing
                if (type == fs::file_type::directory) {
                    // Capture metadata (uid, gid, atime, mtime)
                    struct stat st_meta{};
                    lstat(entry.path().c_str(), &st_meta);
                    struct timespec atim_val = st_meta.st_atim;
                    struct timespec mtim_val = st_meta.st_mtim;
                    uid_t uid_val = st_meta.st_uid;
                    gid_t gid_val = st_meta.st_gid;
                    std::map<std::string, std::string> xattrs_map;
                    if (preserve_xattrs) {
                        // Enumerate xattrs for directory
                        ssize_t list_len = listxattr(entry.path().c_str(), nullptr, 0);
                        if (list_len > 0) {
                            std::vector<char> list_buf(list_len);
                            list_len = listxattr(entry.path().c_str(), list_buf.data(), list_buf.size());
                            if (list_len > 0) {
                                size_t i = 0;
                                while (i < static_cast<size_t>(list_len)) {
                                    std::string name = std::string(list_buf.data() + i);
                                    i += name.size() + 1;
                                    // Skip security.* xattrs if desired? For now, include all
                                    ssize_t val_len = getxattr(entry.path().c_str(), name.c_str(), nullptr, 0);
                                    if (val_len > 0) {
                                        std::string value(val_len, '\0');
                                        if (getxattr(entry.path().c_str(), name.c_str(), value.data(), val_len) >= 0) {
                                            xattrs_map[name] = value;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    std::string rctime = get_xattr(entry.path(), "ceph.dir.rctime");
                    bool should_recurse = true;

                    if (!rctime.empty()) {
                        // Store the new rctime value
                        try {
#ifdef HAVE_SQUASHFS_NG
                            if (parallel_scan) {
                                std::lock_guard<std::mutex> lock(scan_rctime_mutex);
                                rctime_db->set(entry_relative.string(), rctime);
                            } else
#endif
                            {
                                rctime_db->set(entry_relative.string(), rctime);
                            }
                        } catch (const std::exception& e) {
                            std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                            std::cerr << "Failed to store rctime for " << entry_relative << ": " << e.what() << "\n";
                        }

                        // Check if directory has changed by comparing rctime with reference
                        if (has_reference && ref_rctime_db) {
                            std::string ref_rctime = ref_rctime_db->get(entry_relative.string());
                            if (!ref_rctime.empty() && ref_rctime == rctime) {
                                should_recurse = false;  // Skip unchanged directory
                                if (debug_mode) {
                                    std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                                    dcout << "Skipping unchanged directory: " << entry_relative << "\n";
                                }
                            }
                        }
                    }

                    scan_dirs++;
                    if (use_sparse_tree) {
                        fs::create_directories(backup_path);
                        directories.push_back(DirEntry{
                            backup_path, uid_val, gid_val, atim_val, mtim_val, xattrs_map
                        });
                    }
#ifdef HAVE_SQUASHFS_NG
                    if (sqfs_session) {
                        add_sqfs_entry(SQFS_NG_KIND_DIR, entry_relative.string(), st_meta,
                                       nullptr, nullptr);
                    }
#endif

                    if (should_recurse) {
#ifdef HAVE_SQUASHFS_NG
                        if (parallel_scan) {
                            fs::path subdir = entry.path();
                            fs::path rel_base = relative_base;
                            parallel_scan->enqueue([scan_directory, subdir, rel_base]() {
                                scan_directory(subdir, rel_base);
                            });
                        } else
#endif
                        {
                            scan_directory(entry.path(), relative_base);
                        }
                    }
                } else {
                    auto symlink_type = entry.symlink_status().type();
                    if (symlink_type == fs::file_type::symlink) {
                        scan_symlinks++;
                        if (needs_backup) {
                            if (use_sparse_tree) {
                                try {
                                    process_symlink_backup(entry.path(), backup_path);
                                } catch (const std::exception& e) {
                                    std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                                    std::cerr << "\nError processing symlink " << entry.path() << ": " << e.what() << "\n";
                                    throw;
                                }
                            }
#ifdef HAVE_SQUASHFS_NG
                            if (sqfs_session) {
                                struct stat st_link{};
                                lstat(entry.path().c_str(), &st_link);
                                const std::string target =
                                    fs::read_symlink(entry.path()).string();
                                add_sqfs_entry(SQFS_NG_KIND_SYMLINK, entry_relative.string(),
                                               st_link, target.c_str(), nullptr);
                            }
#endif
                        }
                    } else if (symlink_type == fs::file_type::regular) {
                        struct stat st_meta{};
                        lstat(entry.path().c_str(), &st_meta);
                        scan_files++;
                        const InodeKey inode_key{
                            static_cast<uint64_t>(st_meta.st_dev),
                            static_cast<uint64_t>(st_meta.st_ino)
                        };
                        if (st_meta.st_nlink > 1) {
#ifdef HAVE_SQUASHFS_NG
                            if (parallel_scan) {
                                std::lock_guard<std::mutex> lock(scan_hardlink_mutex);
                                auto [it, inserted] = seen_hardlink_keys.insert(inode_key);
                                if (!inserted) {
                                    scan_hardlinks++;
                                }
                            } else
#endif
                            {
                                auto [it, inserted] = seen_hardlink_keys.insert(inode_key);
                                if (!inserted) {
                                    scan_hardlinks++;
                                }
                            }
                        }

                        if (needs_backup) {
                            const std::string relative_str = entry_relative.string();
                            auto handle_regular_file = [&]() {
                                auto it = first_dst_for_key.find(inode_key);
                                if (it == first_dst_for_key.end()) {
                                    first_dst_for_key.emplace(inode_key, relative_str);

                                    if (use_sparse_tree) {
                                        enqueue_sparse_file(trunc_pool, src_root, backup_dir,
                                                            relative_str);
                                    } else {
                                        note_squashfs_file_policy(relative_str, st_meta);
                                    }

                                    enqueue_zip_compression(relative_str, st_meta);
#ifdef HAVE_SQUASHFS_NG
                                    if (sqfs_session) {
                                        add_sqfs_entry(SQFS_NG_KIND_FILE, relative_str, st_meta,
                                                       nullptr, nullptr);
                                    }
#endif
                                } else {
                                    hardlinks_to_create.emplace_back(relative_str, it->second);
#ifdef HAVE_SQUASHFS_NG
                                    if (sqfs_session) {
                                        add_sqfs_entry(SQFS_NG_KIND_HARDLINK, relative_str, st_meta,
                                                       it->second.c_str(), nullptr);
                                    }
#endif
                                }
                            };
#ifdef HAVE_SQUASHFS_NG
                            if (parallel_scan) {
                                std::lock_guard<std::mutex> lock(scan_hardlink_mutex);
                                handle_regular_file();
                            } else
#endif
                            {
                                handle_regular_file();
                            }
                        }
                    } else if (symlink_type == fs::file_type::fifo ||
                             symlink_type == fs::file_type::block ||
                             symlink_type == fs::file_type::character) {
                        scan_special++;
                        if (needs_backup) {
                            if (use_sparse_tree) {
                                process_special_backup(entry.path(), backup_path);
                            }
#ifdef HAVE_SQUASHFS_NG
                            if (sqfs_session) {
                                struct stat st_special{};
                                lstat(entry.path().c_str(), &st_special);
                                add_sqfs_entry(SQFS_NG_KIND_SPECIAL, entry_relative.string(),
                                               st_special, nullptr, nullptr);
                            }
#endif
                        }
                    }
                }
            }
        } catch (const fs::filesystem_error& e) {
            std::lock_guard<std::recursive_mutex> lock(cout_mutex);
            std::cerr << "Error accessing " << current_path << ": " << e.what() << "\n";
        }
    };

    // Start the recursive scan from the root
#ifdef HAVE_SQUASHFS_NG
    if (parallel_scan) {
        parallel_scan->enqueue([&]() { scan_directory(src_root, src_root); });
        parallel_scan->wait_for_completion();
    } else
#endif
    {
        scan_directory(src_root, src_root);
    }

#ifdef HAVE_SQUASHFS_NG
    if (sqfs_add_failed) {
        compress_pool.wait_for_completion();
        zip_writer.finalize();
        sqfs_ng_session_abort(sqfs_session);
        return 1;
    }
#endif

    // Stop progress thread and show final count
    scan_done_flag.store(true, std::memory_order_release);
    scan_progress_thread.join();

    if (hpack_interrupt::is_requested()) {
        compress_pool.wait_for_completion();
#ifdef HAVE_SQUASHFS_NG
        return handle_backup_interrupt(work_dir, zip_loc, volume_size_bytes, zip_writer,
                                       sqfs_session);
#else
        return handle_backup_interrupt(work_dir, zip_loc, volume_size_bytes, zip_writer,
                                       nullptr);
#endif
    }

    auto scan_duration = std::chrono::steady_clock::now() - scan_start;
    PRINT_IF_NOT_SILENT(dcout << "\r" << ARROW_INDENT << "Scanning and processing filesystem... "
          << GREEN_CHECK << " (" << format_duration(scan_duration) << ", "
          << scan_files.load() << " files, "
          << scan_dirs.load() << " dirs, "
          << scan_symlinks.load() << " symlinks, "
          << scan_special.load() << " special, "
          << scan_hardlinks.load() << " hardlinks)\n");

    stats.scan_duration = std::chrono::duration<double>(scan_duration).count();
    stats.total_files = scan_files.load();
    stats.total_dirs = scan_dirs.load();
    stats.total_symlinks = scan_symlinks.load();
    stats.total_special = scan_special.load();

    // If doing incremental backup, find deleted items by comparing with reference
    if (has_reference) {
        PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT << "Finding deleted items... " << std::flush);
        auto del_start = std::chrono::steady_clock::now();

        // Function to recursively check for deleted items in a directory
        std::function<void(const fs::path&, const fs::path&)> check_deleted_items;
        check_deleted_items = [&](const fs::path& ref_dir, const fs::path& relative_base) {
            try {
                for (const auto& entry : fs::directory_iterator(ref_dir)) {
                    fs::path relative = fs::relative(entry.path(), relative_base);
                    fs::path src_path = src_root / relative;
                    auto type = entry.symlink_status().type();

                    if (type == fs::file_type::directory) {
                        if (is_nobackup_directory(src_path)) {
                            continue;
                        }
                        // Check if directory exists in source
                        if (!fs::exists(fs::symlink_status(src_path))) {
                            deleted_items[relative] = type;
                            deleted_dirs++;
                            continue;  // Directory is deleted, no need to recurse
                        }

                        // Check rctime before recursing
                        std::string ref_rctime = ref_rctime_db ? ref_rctime_db->get(relative.string()) : "";
                        if (!ref_rctime.empty()) {
                            std::string src_rctime = get_xattr(src_path, "ceph.dir.rctime");
                            if (!src_rctime.empty() && src_rctime == ref_rctime) {
                                if (debug_mode) {
                                    std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                                    dcout << "Skipping unchanged directory for deletion check: " << relative << "\n";
                                }
                                continue;  // Skip unchanged directory
                            }
                        }

                        // Directory changed or no rctime, recurse into it
                        check_deleted_items(entry.path(), relative_base);
                    } else {
                        if (should_exclude_from_scan(relative.string(), g_scan_exclusions)) {
                            continue;
                        }
                        // For non-directory entries, just check if they exist
                        if (!fs::exists(fs::symlink_status(src_path))) {
                            deleted_items[relative] = type;
                            if (type == fs::file_type::regular) {
                                deleted_files++;
                            } else if (type == fs::file_type::symlink) {
                                deleted_symlinks++;
                            }
                        }
                    }
                }
            } catch (const fs::filesystem_error& e) {
                std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                std::cerr << "Error checking deleted items in " << ref_dir << ": " << e.what() << "\n";
            }
        };

        // Start the recursive check from the reference mount point
        check_deleted_items(ref_mount, ref_mount);

        auto del_duration = std::chrono::steady_clock::now() - del_start;
        PRINT_IF_NOT_SILENT(dcout << GREEN_CHECK << " (" << format_duration(del_duration) << ")\n");
    }

    total_files_truncate = first_dst_for_key.size();
    total_files = total_files_truncate;

    PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT << "Finishing " << total_files_truncate << " files... " << std::flush);
    auto finish_start = std::chrono::steady_clock::now();

    std::atomic<bool> finish_done_flag(false);
#ifdef HAVE_SQUASHFS_NG
    struct SqfsPackProgressState {
        std::atomic<size_t> done{0};
        std::atomic<size_t> total{0};
        std::atomic<uint64_t> bytes_done{0};
        std::atomic<uint64_t> bytes_total{0};
    } sqfs_pack_progress;
    std::atomic<bool> sqfs_pack_active(false);
#endif
    std::thread finish_progress_thread([&] {
        if (!silent_mode) {
            while (!finish_done_flag.load(std::memory_order_acquire)) {
                size_t sparse_done = files_truncated.load() + files_inlined.load();
#ifdef HAVE_SQUASHFS_NG
                if (sqfs_pack_active.load(std::memory_order_relaxed) &&
                    sqfs_pack_progress.total.load(std::memory_order_relaxed) > 0) {
                    print_progress_bar("Squashfs",
                                       sqfs_pack_progress.done.load(std::memory_order_relaxed),
                                       sqfs_pack_progress.total.load(std::memory_order_relaxed),
                                       sqfs_pack_progress.bytes_done.load(std::memory_order_relaxed),
                                       sqfs_pack_progress.bytes_total.load(std::memory_order_relaxed),
                                       silent_mode);
                } else
#endif
                if (use_sparse_tree && total_files_truncate > 0) {
                    print_progress_bar("Sparse files", sparse_done, total_files_truncate, 0, 0,
                                       silent_mode);
                } else if (total_files > 0) {
                    print_progress_bar("Compression", files_processed.load(), total_files,
                                       zip_progress_bytes_done.load(std::memory_order_relaxed),
                                       zip_progress_bytes_total.load(std::memory_order_relaxed),
                                       silent_mode);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
            }
            size_t sparse_done = files_truncated.load() + files_inlined.load();
#ifdef HAVE_SQUASHFS_NG
            if (sqfs_pack_progress.total.load(std::memory_order_relaxed) > 0) {
                print_progress_bar("Squashfs",
                                   sqfs_pack_progress.done.load(std::memory_order_relaxed),
                                   sqfs_pack_progress.total.load(std::memory_order_relaxed),
                                   sqfs_pack_progress.bytes_done.load(std::memory_order_relaxed),
                                   sqfs_pack_progress.bytes_total.load(std::memory_order_relaxed),
                                   silent_mode);
            } else
#endif
            if (use_sparse_tree && total_files_truncate > 0) {
                print_progress_bar("Sparse files", sparse_done, total_files_truncate, 0, 0,
                                   silent_mode);
            }
            if (total_files > 0) {
                print_progress_bar("Compression", files_processed.load(), total_files,
                                   zip_progress_bytes_done.load(std::memory_order_relaxed),
                                   zip_progress_bytes_total.load(std::memory_order_relaxed),
                                   silent_mode);
            }
        }
    });

    if (use_sparse_tree) {
        trunc_pool.wait_for_completion();

        for (const auto& hl : hardlinks_to_create) {
            const fs::path dst = backup_dir / hl.first;
            const fs::path first_dst = backup_dir / hl.second;
            fs::create_directories(dst.parent_path());
            std::error_code ec;
            fs::remove(dst, ec);
            if (::link(first_dst.c_str(), dst.c_str()) != 0) {
                std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                std::cerr << "Failed to create hardlink: " << dst << " -> " << first_dst << " (" << strerror(errno) << ")\n";
            } else {
                files_hardlinked.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    compress_pool.wait_for_completion();
    if (hpack_interrupt::is_requested()) {
        finish_done_flag.store(true, std::memory_order_release);
        finish_progress_thread.join();
#ifdef HAVE_SQUASHFS_NG
        return handle_backup_interrupt(work_dir, zip_loc, volume_size_bytes, zip_writer,
                                       sqfs_session);
#else
        return handle_backup_interrupt(work_dir, zip_loc, volume_size_bytes, zip_writer,
                                       nullptr);
#endif
    }
    if (!zip_writer.finalize()) {
        finish_done_flag.store(true, std::memory_order_release);
        finish_progress_thread.join();
        std::cerr << "ZIP archive creation failed (" << zip_writer.failure_count()
                  << " error(s)); aborting backup.\n";
#ifdef HAVE_SQUASHFS_NG
        if (use_sqfs_ng && sqfs_session) {
            sqfs_ng_session_abort(sqfs_session);
        }
#endif
        return 1;
    }

#ifdef HAVE_SQUASHFS_NG
    if (use_sqfs_ng && sqfs_session) {
        sqfs_pack_active.store(true, std::memory_order_release);
        const int sqfs_pack_ret = sqfs_ng_session_pack_files(
            sqfs_session, src_root.c_str(),
            [](size_t done, size_t total, uint64_t bytes_done, uint64_t bytes_total,
               void* user) {
                auto* state = static_cast<SqfsPackProgressState*>(user);
                state->total.store(total, std::memory_order_relaxed);
                state->done.store(done, std::memory_order_relaxed);
                state->bytes_done.store(bytes_done, std::memory_order_relaxed);
                state->bytes_total.store(bytes_total, std::memory_order_relaxed);
            },
            &sqfs_pack_progress);
        sqfs_pack_active.store(false, std::memory_order_release);
        if (sqfs_pack_ret != 0) {
            finish_done_flag.store(true, std::memory_order_release);
            finish_progress_thread.join();
            std::cerr << "Failed to pack squashfs file data\n";
            sqfs_ng_session_abort(sqfs_session);
            return 1;
        }
    }
#endif

    finish_done_flag.store(true, std::memory_order_release);
    finish_progress_thread.join();

    auto finish_duration = std::chrono::steady_clock::now() - finish_start;
    PRINT_IF_NOT_SILENT(dcout << "\r" << ARROW_INDENT << "Finishing files... "
          << GREEN_CHECK << " (" << format_duration(finish_duration) << ")\n");

    stats.sparse_duration = use_sparse_tree ?
        std::chrono::duration<double>(finish_duration).count() : 0.0;
    stats.compression_duration = std::chrono::duration<double>(finish_duration).count();
    stats.files_truncated = files_truncated.load();
    stats.files_inlined = files_inlined.load();
    stats.files_hardlinked = files_hardlinked.load();
    stats.files_processed = files_processed.load();
    stats.total_uncompressed = total_uncompressed_bytes.load();
    stats.total_compressed = total_compressed_bytes.load();

    // Set directory timestamps on sparse hierarchy before creating squashfs
	if (use_sparse_tree) {
		PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT << "Setting directory timestamps... " << std::flush);
		auto dir_time_start = std::chrono::steady_clock::now();
		for (const auto& dir : directories) {
			// Apply ownership first
			if (chown(dir.backup_path.c_str(), dir.uid, dir.gid) != 0) {
				std::lock_guard<std::recursive_mutex> lock(cout_mutex);
				std::cerr << "Failed to set ownership for directory " << dir.backup_path << "\n";
			}

			// Apply xattrs if requested
			if (preserve_xattrs) {
				for (const auto& kv : dir.xattrs) {
					if (setxattr(dir.backup_path.c_str(), kv.first.c_str(), kv.second.data(), kv.second.size(), 0) != 0) {
						std::lock_guard<std::recursive_mutex> lock(cout_mutex);
						std::cerr << "Failed to set xattr '" << kv.first << "' on " << dir.backup_path << "\n";
					}
				}
			}

			// Then apply timestamps
			struct timespec times[2];
			times[0] = dir.atim;
			times[1] = dir.mtim;
			if (utimensat(AT_FDCWD, dir.backup_path.c_str(), times, 0) != 0) {
				std::lock_guard<std::recursive_mutex> lock(cout_mutex);
				std::cerr << "Failed to update times for directory " << dir.backup_path << "\n";
			}
		}
		auto dir_time_duration = std::chrono::steady_clock::now() - dir_time_start;
		PRINT_IF_NOT_SILENT(dcout << GREEN_CHECK << " (" << format_duration(dir_time_duration) << ")\n");
	}

    // Step 4: Create or finalize squashfs archive
    auto squash_start = std::chrono::steady_clock::now();

#ifdef HAVE_SQUASHFS_NG
    if (use_sqfs_ng && sqfs_session) {
        PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT << "Finalizing squashfs archive... " << std::flush);
    } else
#endif
    {
        PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT << "Creating squashfs archive... " << std::flush);
    }

	std::string squash_input = direct_squash_mode ? src_root.string() : backup_dir.string();
	fs::path squash_log_path = work_dir / "mksquashfs.log";
	std::string cmd_squashfs = "mksquashfs '" + squash_input + "' '" + sqsh_path + "' -no-progress -noappend";
	if (squashfs_readers) {
		cmd_squashfs += " -small-readers " + std::to_string(threads);
		cmd_squashfs += " -block-readers " + std::to_string(threads);
	}
	if (direct_squash_mode) {
		cmd_squashfs += " -min-sparse-copy " + std::to_string(min_size_bytes);
	}
	if (squashfs_zstd) {
		cmd_squashfs += " -comp zstd";
		if (squashfs_xlevel) {
			cmd_squashfs += " -Xcompression-level " + std::to_string(zstd_level);
		}
	}
	cmd_squashfs += " > /dev/null 2>'" + squash_log_path.string() + "'";

	if (debug_mode && !use_sqfs_ng) {
		PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT << "mksquashfs command: " << cmd_squashfs << "\n");
	}

    int ret = 0;
#ifdef HAVE_SQUASHFS_NG
    if (use_sqfs_ng && sqfs_session) {
        ret = sqfs_ng_session_finish(sqfs_session);
        sqfs_session = nullptr;
    } else
#endif
    {
        ret = std::system(cmd_squashfs.c_str());
    }

    auto squash_duration = std::chrono::steady_clock::now() - squash_start;
    if (ret == 0) {
        PRINT_IF_NOT_SILENT(dcout << GREEN_CHECK << " (" << format_duration(squash_duration) << ")\n");
        fs::remove(squash_log_path);

        // Update stats after squashfs creation
        stats.squashfs_duration = std::chrono::duration<double>(squash_duration).count();

        if (use_sparse_tree && !keep_sparse_mode && !g_sparse_temp.empty()) {
            PRINT_IF_NOT_SILENT(dcout << ARROW_INDENT << "Cleaning up sparse tree... " << std::flush);
            auto cleanup_start = std::chrono::steady_clock::now();
            std::error_code ec;
            fs::remove_all(g_sparse_temp, ec);
            auto cleanup_duration = std::chrono::steady_clock::now() - cleanup_start;
            if (!ec) {
                g_sparse_temp.clear();
                PRINT_IF_NOT_SILENT(dcout << GREEN_CHECK << " (" << format_duration(cleanup_duration) << ")\n");
            } else {
                dcerr << ARROW_INDENT << "\033[31mFailed to cleanup sparse tree!\033[0m\n";
            }
        }
    } else {
        dcerr << ARROW_INDENT << "\033[31mFailed creating squashfs archive!\033[0m\n";
        if (!use_sqfs_ng && fs::exists(squash_log_path)) {
            dcerr << ARROW_INDENT << "mksquashfs output:\n";
            print_log_tail(dcerr, squash_log_path);
        }
        return 1;
    }

    total_compressed_bytes = zip_writer.total_compressed_size();

    // Store deleted items if any
    if (!deleted_items.empty()) {
        store_deleted_items(work_dir, deleted_items);
    }

    // Calculate total duration
    auto total_duration = std::chrono::steady_clock::now() - start_time;

    // Print final summary only if not in silent mode
    if (!silent_mode) {
        print_summary_table();

        std::lock_guard<std::recursive_mutex> lock(cout_mutex);

        char hostname[256] = {0};
        gethostname(hostname, sizeof(hostname));

        auto now = std::chrono::system_clock::now();
        std::time_t now_c = std::chrono::system_clock::to_time_t(now);
        std::tm local_tm;
        localtime_r(&now_c, &local_tm);

        char datetime_str[100];
        strftime(datetime_str, sizeof(datetime_str), "%Y-%m-%d %H:%M:%S %Z", &local_tm);

        dcout << ARROW_INDENT << "source-tree:   \"" << src_root.string() << "\"\n"
              << ARROW_INDENT << "archive:       \"" << archive_loc.dir_path() << "\"\n"
              << ARROW_INDENT << "backend:       \"" << storage_backend_name(archive_loc.backend) << "\"\n";
        if (zip_loc.prefix != archive_loc.prefix) {
            dcout << ARROW_INDENT << "zip-prefix:    \"" << zip_loc.dir_path() << "\"\n"
                  << ARROW_INDENT << "zip-backend:   \"" << storage_backend_name(zip_loc.backend) << "\"\n";
        }
        dcout << ARROW_INDENT << "archive-name:  \"" << archive_name << "\"\n"
              << ARROW_INDENT << "hostname:      \"" << hostname << "\"\n"
              << ARROW_INDENT << "local time:    \"" << datetime_str << "\"\n";

        dcout << "\n✅ Backup completed successfully (" << format_duration(total_duration) << ")\n";
        if (has_reference) {
            dcout << "   → " << deleted_files << " files, " 
                  << deleted_symlinks << " symlinks, and "
                  << deleted_dirs << " directories were deleted\n";
        }
        dcout << "   → " << total_files << " files processed\n"
              << "   → " << std::fixed << std::setprecision(1) 
              << (total_uncompressed_bytes.load() / 1024.0 / 1024.0) << " MB uncompressed, "
              << (total_compressed_bytes.load() / 1024.0 / 1024.0) << " MB compressed\n"
              << "   → Compression ratio: " << std::fixed << std::setprecision(2)
              << (total_uncompressed_bytes.load() / (double)total_compressed_bytes.load()) << "x\n";
    }

    // Update final stats
    stats.total_duration = std::chrono::duration<double>(total_duration).count();
    stats.deleted_files = deleted_files;
    stats.deleted_symlinks = deleted_symlinks;
    stats.deleted_dirs = deleted_dirs;

    // Update paths and system info
#ifdef HAVE_PACKAGE_SOURCE
    if (!package_source_uri.empty()) {
        stats.source_path = package_source_uri;
        stats.source_type = "package";
    } else {
        stats.source_path = src_root.string();
    }
#else
    stats.source_path = src_root.string();
#endif
    stats.archive_path = archive_loc.dir_path();
    stats.archive_name = archive_name;
    if (zip_loc.prefix != archive_loc.prefix) {
        stats.zip_prefix_path = zip_loc.prefix;
    }
    if (has_reference) {
        stats.reference_archive_path = ref_archive.parent_path().string();
    }

    // Get hostname
    char hostname[256] = {0};
    gethostname(hostname, sizeof(hostname));
    stats.hostname = hostname;

    // Get timestamp in ISO 8601 format
    auto now = std::chrono::system_clock::now();
    std::time_t now_c = std::chrono::system_clock::to_time_t(now);
    std::tm local_tm;
    localtime_r(&now_c, &local_tm);
    char datetime_str[100];
    strftime(datetime_str, sizeof(datetime_str), "%Y-%m-%dT%H:%M:%S%z", &local_tm);
    stats.timestamp = datetime_str;

    const std::string stats_json = stats.to_json();
    if (capsule_format_mode) {
        std::vector<std::string> payload_paths = zip_writer.completed_volume_relpaths();
        if (payload_paths.empty()) {
            payload_paths.push_back(capsule::kPrimaryPayload);
        }
        std::ofstream manifest_file((work_dir / capsule::kManifestJson).string());
        if (!manifest_file) {
            std::cerr << "Failed to write manifest.json\n";
            return 1;
        }
        manifest_file << capsule::compose_manifest(stats_json, payload_paths);
    } else {
        std::ofstream json_file((work_dir / capsule::kLegacyJson).string());
        if (!json_file) {
            std::cerr << "Failed to write archive.json\n";
            return 1;
        }
        json_file << stats_json;
    }

    if (json_mode) {
        std::cout << stats_json;
    }

    if (stage_metadata) {
        if (!storage_publish_files(metadata_publish_loc, work_dir,
                                   capsule::staged_metadata_names(capsule_format_mode))) {
            return 1;
        }
    }

    g_active_backup = nullptr;
    hpack_interrupt::clear();
    return 0;
}

int main(int argc, char** argv) {
    const int rc = main_impl(argc, argv);
#ifdef HAVE_XRDCL_STORAGE
    if (xrdcl_client_was_used()) {
        cleanup_mounts();
        xrdcl_client_exit(rc);
    }
#endif
    return rc;
}
