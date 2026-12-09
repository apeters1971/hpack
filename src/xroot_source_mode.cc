#include "xroot_source_mode.hh"

#include "capsule_format.hh"
#include "hpack_interrupt.hh"
#include "hpack_progress.hh"
#include "sqfs_ng_writer.h"
#include "sqlite_store.hh"
#include "storage_sync.hh"
#include "temp_dir.hh"
#include "xrdcl_list.hh"
#include "zip_selection.hh"
#include "zip_writer.hh"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

extern std::atomic<uint64_t> zip_progress_bytes_done;
extern std::atomic<uint64_t> zip_progress_bytes_total;
extern std::atomic<uint64_t> total_uncompressed_bytes;
extern std::atomic<uint64_t> total_compressed_bytes;

namespace {

uint16_t dos_time_now(uint16_t* mod_date_out) {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    const uint16_t dos_time =
        static_cast<uint16_t>(((tm.tm_hour & 0x1f) << 11) | ((tm.tm_min & 0x3f) << 5) |
                              ((tm.tm_sec / 2) & 0x1f));
    const uint16_t dos_date = static_cast<uint16_t>(
        (((tm.tm_year - 80) & 0x7f) << 9) | (((tm.tm_mon + 1) & 0x0f) << 5) |
        (tm.tm_mday & 0x1f));
    if (mod_date_out) {
        *mod_date_out = dos_date;
    }
    return dos_time;
}

std::string json_escape(const std::string& value) {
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

void fill_plain_stat(struct stat& st, uint64_t size, mode_t mode) {
    std::memset(&st, 0, sizeof(st));
    st.st_mode = mode;
    st.st_size = static_cast<off_t>(size);
    const time_t now = std::time(nullptr);
    st.st_mtime = now;
    st.st_atime = now;
    st.st_ctime = now;
    st.st_uid = 0;
    st.st_gid = 0;
    st.st_nlink = 1;
}

bool create_sparse_placeholder(const fs::path& path, uint64_t size, mode_t mode) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode & 07777);
    if (fd < 0) {
        return false;
    }
    bool ok = true;
    if (size > 0 && ftruncate(fd, static_cast<off_t>(size)) != 0) {
        ok = false;
    }
    close(fd);
    return ok;
}

bool download_xroot_file(const std::string& source_uri, const std::string& relative,
                         uint64_t size, const fs::path& out) {
    const std::string file_url = xrdcl_child_url(source_uri, relative);
    std::error_code ec;
    fs::create_directories(out.parent_path(), ec);
    const int fd = open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return false;
    }

    uint64_t offset = 0;
    while (offset < size) {
        const uint32_t chunk =
            static_cast<uint32_t>(std::min<uint64_t>(1u << 20, size - offset));
        std::string data;
        if (!xrdcl_read_range(file_url, offset, chunk, data) || data.size() != chunk) {
            close(fd);
            return false;
        }
        size_t written = 0;
        while (written < data.size()) {
            const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
            if (n < 0) {
                close(fd);
                return false;
            }
            written += static_cast<size_t>(n);
        }
        offset += data.size();
    }
    close(fd);
    return true;
}

void write_xroot_archive_json(const fs::path& work_dir, const HpackXrootOptions& opts,
                              size_t files, size_t dirs, double total_seconds,
                              double compress_seconds, double squash_seconds) {
    const fs::path meta_path = opts.capsule_format ? work_dir / capsule::kManifestJson
                                                   : work_dir / capsule::kLegacyJson;
    std::ofstream json(meta_path);
    if (!json) {
        return;
    }
    const uint64_t uncompressed = total_uncompressed_bytes.load();
    const uint64_t compressed = total_compressed_bytes.load();
    json << "{\n";
    if (opts.capsule_format) {
        json << "  \"format\": \"" << capsule::kFormatId << "\",\n"
             << "  \"namespace\": \"" << capsule::kNamespaceSqsh << "\",\n"
             << "  \"payloads\": [{\"id\": \"payload-0001\", \"path\": \""
             << capsule::kPrimaryPayload << "\"}],\n";
    }
    json << "  \"source_type\": \"xrootd\",\n"
         << "  \"paths\": {\n"
         << "    \"source\": \"" << json_escape(opts.source_uri) << "\",\n"
         << "    \"archive\": \"" << opts.archive_loc.dir_path() << "\",\n"
         << "    \"archive_name\": \"" << opts.archive_loc.name << "\"\n"
         << "  },\n"
         << "  \"files\": {\n"
         << "    \"total_regular\": " << files << ",\n"
         << "    \"total_directories\": " << dirs << "\n"
         << "  },\n"
         << "  \"sizes\": {\n"
         << "    \"uncompressed_bytes\": " << uncompressed << ",\n"
         << "    \"compressed_bytes\": " << compressed << "\n"
         << "  },\n"
         << "  \"timing\": {\n"
         << "    \"compression_seconds\": " << compress_seconds << ",\n"
         << "    \"squashfs_seconds\": " << squash_seconds << ",\n"
         << "    \"total_seconds\": " << total_seconds << "\n"
         << "  },\n"
         << "  \"config\": {\n"
         << "    \"min_size_bytes\": " << (opts.zip_pattern ? 0 : opts.min_size_bytes) << ",\n";
    if (opts.zip_pattern) {
        json << "    \"zip_pattern\": \"" << json_escape(opts.zip_pattern_str) << "\",\n";
    }
    json << "    \"volume_size_bytes\": " << opts.volume_size_bytes << "\n"
         << "  }\n"
         << "}\n";
}

}  // namespace

struct XrootProgressState {
    std::atomic<size_t> files{0};
    std::atomic<size_t> dirs{0};
    std::atomic<bool> done{false};
    std::mutex path_mu;
    std::string current_path;
    bool silent = false;
};

void sqfs_xroot_progress_shim(size_t done, size_t total, uint64_t bytes_done, uint64_t bytes_total,
                              void* user) {
    const auto* state = static_cast<const XrootProgressState*>(user);
    print_progress_bar("Squashfs", done, total, bytes_done, bytes_total, state->silent);
}

int hpack_xroot_source_mode(const HpackXrootOptions& opts) {
#ifndef HAVE_XRDCL_STORAGE
    (void)opts;
    std::cerr << "XRootD source mode requires XRootD client support at build time.\n";
    return 1;
#else
    if (!xrdcl_storage_available()) {
        std::cerr << "XRootD client backend is not available.\n";
        return 1;
    }

    const std::string source_uri = normalize_storage_uri(opts.source_uri);

    if (!opts.silent_mode) {
        std::cout << "Listing XRootD tree under " << source_uri << "...\n";
    }

    std::vector<XrdTreeEntry> entries;
    std::string list_error;
    if (!xrdcl_list_tree(source_uri, entries, &list_error)) {
        std::cerr << (list_error.empty() ? "Failed to list XRootD source tree." : list_error)
                  << "\n";
        return 1;
    }

    const fs::path staging = make_temp_directory("hpack_xroot_stage_");
    if (staging.empty()) {
        std::cerr << "Failed to create XRootD staging directory.\n";
        return 1;
    }

    total_uncompressed_bytes = 0;
    total_compressed_bytes = 0;
    zip_progress_bytes_done = 0;
    zip_progress_bytes_total = 0;

    unsigned threads = std::thread::hardware_concurrency();
    if (threads == 0) {
        threads = 4;
    }
    const size_t max_zip_queue = std::max(size_t(32), size_t(threads) * 4);
    ZipWriter zip_writer(opts.zip_loc, opts.volume_size_bytes, max_zip_queue,
                         opts.capsule_format ? ZipVolumeLayout::Capsule : ZipVolumeLayout::Legacy);

    sqfs_ng_session* sqfs_session = nullptr;
    const uint64_t sqfs_min_size = opts.min_size_bytes == 0 ? 1 : opts.min_size_bytes;
#ifdef HAVE_SQUASHFS_NG
    const fs::path sqsh_path =
        opts.work_dir / (opts.capsule_format ? fs::path(capsule::kNamespaceSqsh)
                                             : fs::path(capsule::kLegacySqsh));
    if (sqfs_ng_session_begin(&sqfs_session, sqsh_path.c_str(), sqfs_min_size, threads,
                              opts.zstd_level) != 0) {
        std::cerr << "Failed to initialize squashfs writer.\n";
        fs::remove_all(staging);
        return 1;
    }
    if (opts.zip_pattern) {
        sqfs_ng_session_set_sparse_policy(
            sqfs_session, zip_pattern_sqfs_policy,
            const_cast<std::regex*>(&*opts.zip_pattern));
    }
#endif

    struct FileJob {
        std::string relative;
        uint64_t size = 0;
        bool to_zip = false;
    };

    std::vector<FileJob> file_jobs;
    file_jobs.reserve(entries.size());
    size_t dir_count = 0;

    for (const auto& entry : entries) {
        if (should_exclude_from_scan(entry.relative, opts.exclusions)) {
            continue;
        }
        if (entry.is_directory) {
            ++dir_count;
            fs::create_directories(staging / entry.relative);
#ifdef HAVE_SQUASHFS_NG
            struct stat st{};
            fill_plain_stat(st, 0, S_IFDIR | 0755);
            if (sqfs_ng_session_add(sqfs_session, SQFS_NG_KIND_DIR, entry.relative.c_str(), &st,
                                    nullptr, nullptr) != 0) {
                fs::remove_all(staging);
                sqfs_ng_session_abort(sqfs_session);
                return 1;
            }
#endif
            continue;
        }

        FileJob job;
        job.relative = entry.relative;
        job.size = entry.size;
        job.to_zip = zip_payload_selected(opts.zip_pattern, opts.min_size_bytes, entry.relative,
                                          entry.size);
        file_jobs.push_back(std::move(job));
    }

    if (!opts.silent_mode) {
        std::cout << "Found " << file_jobs.size() << " files and " << dir_count
                  << " directories.\n";
    }

    const auto start = std::chrono::steady_clock::now();

    XrootProgressState progress_state;
    progress_state.silent = opts.silent_mode;
    progress_state.dirs.store(dir_count, std::memory_order_relaxed);

    uint16_t mod_date = 0;
    const uint16_t mod_time = dos_time_now(&mod_date);

    for (const auto& job : file_jobs) {
        if (job.to_zip) {
            zip_progress_bytes_total.fetch_add(job.size, std::memory_order_relaxed);
        }
    }

    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    std::mutex sqfs_mu;

    auto worker = [&]() {
        while (!failed.load(std::memory_order_acquire)) {
            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= file_jobs.size()) {
                break;
            }
            if (hpack_interrupt::is_requested()) {
                failed.store(true, std::memory_order_release);
                break;
            }

            const FileJob& job = file_jobs[i];
            {
                std::lock_guard<std::mutex> lock(progress_state.path_mu);
                progress_state.current_path = job.relative;
            }

            struct stat st{};
            fill_plain_stat(st, job.size, S_IFREG | 0644);
            bool entry_ok = true;

            if (job.to_zip) {
                compress_xroot_file(source_uri, job.relative, job.size, mod_time, mod_date,
                                    opts.zstd_level, zip_writer);
                if (zip_writer.has_failed()) {
                    entry_ok = false;
                } else {
                    const bool sparse_in_sqfs =
                        opts.zip_pattern ? true : (job.size >= sqfs_min_size);
                    if (sparse_in_sqfs &&
                        !create_sparse_placeholder(staging / job.relative, job.size,
                                                   st.st_mode)) {
                        entry_ok = false;
                    }
                }
            } else if (!download_xroot_file(source_uri, job.relative, job.size,
                                             staging / job.relative)) {
                entry_ok = false;
            }

            if (entry_ok) {
#ifdef HAVE_SQUASHFS_NG
                std::lock_guard<std::mutex> lock(sqfs_mu);
                if (sqfs_ng_session_add(sqfs_session, SQFS_NG_KIND_FILE, job.relative.c_str(), &st,
                                        nullptr, nullptr) != 0) {
                    entry_ok = false;
                }
#endif
            }

            if (!entry_ok) {
                std::cerr << "Failed to process XRootD file: " << job.relative << "\n";
                failed.store(true, std::memory_order_release);
                break;
            }

            progress_state.files.fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::vector<std::thread> pool;
    pool.reserve(threads);
    for (unsigned t = 0; t < threads; ++t) {
        pool.emplace_back(worker);
    }
    for (auto& t : pool) {
        t.join();
    }

    if (failed.load() || hpack_interrupt::is_requested()) {
        zip_writer.finalize();
#ifdef HAVE_SQUASHFS_NG
        sqfs_ng_session_abort(sqfs_session);
#endif
        fs::remove_all(staging);
        return hpack_interrupt::is_requested() ? hpack_interrupt::exit_code() : 1;
    }

    if (!zip_writer.finalize()) {
        std::cerr << "ZIP archive creation failed (" << zip_writer.failure_count()
                  << " error(s)); aborting XRootD backup.\n";
#ifdef HAVE_SQUASHFS_NG
        sqfs_ng_session_abort(sqfs_session);
#endif
        fs::remove_all(staging);
        return 1;
    }

    const auto compress_end = std::chrono::steady_clock::now();

#ifdef HAVE_SQUASHFS_NG
    if (sqfs_ng_session_pack_files(sqfs_session, staging.c_str(), sqfs_xroot_progress_shim,
                                   &progress_state) != 0) {
        std::cerr << "Failed to pack squashfs file data from XRootD staging.\n";
        sqfs_ng_session_abort(sqfs_session);
        fs::remove_all(staging);
        return 1;
    }
    if (sqfs_ng_session_post_process(sqfs_session) != 0 ||
        sqfs_ng_session_finish(sqfs_session) != 0) {
        std::cerr << "Failed to finalize squashfs archive.\n";
        fs::remove_all(staging);
        return 1;
    }
#else
    std::cerr << "XRootD source mode requires squashfs-tools-ng.\n";
    fs::remove_all(staging);
    return 1;
#endif

    fs::remove_all(staging);

    try {
        SQLiteStore empty_db(opts.work_dir / "archive.sqlt");
    } catch (const std::exception& e) {
        std::cerr << "Warning: failed to create archive.sqlt: " << e.what() << "\n";
    }

    const auto end = std::chrono::steady_clock::now();
    const double total_seconds = std::chrono::duration<double>(end - start).count();
    const double compress_seconds = std::chrono::duration<double>(compress_end - start).count();
    const double squash_seconds = std::chrono::duration<double>(end - compress_end).count();

    write_xroot_archive_json(opts.work_dir, opts, file_jobs.size(), dir_count, total_seconds,
                           compress_seconds, squash_seconds);

    if (opts.use_remote) {
        if (!storage_publish_files(opts.metadata_publish_loc, opts.work_dir,
                                   archive_staged_artifact_names(opts.capsule_format))) {
            return 1;
        }
    }

    if (!opts.silent_mode) {
        std::cout << "XRootD backup complete: " << file_jobs.size() << " files, " << dir_count
                  << " directories\n";
    }
    if (opts.json_mode) {
        const fs::path meta_out = opts.capsule_format ? opts.work_dir / capsule::kManifestJson
                                                      : opts.work_dir / capsule::kLegacyJson;
        std::ifstream in(meta_out);
        if (in) {
            std::cout << in.rdbuf();
        }
    }

    return 0;
#endif
}
