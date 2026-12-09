#include "hpack_package_mode.hh"

#include "capsule_format.hh"
#include "hpack_interrupt.hh"
#include "hpack_progress.hh"
#include "package_input.hh"
#include "sqfs_ng_writer.h"
#include "sqlite_store.hh"
#include "storage_sync.hh"
#include "temp_dir.hh"
#include "zip_selection.hh"
#include "zip_writer.hh"

#include <archive.h>
#include <archive_entry.h>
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
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern std::atomic<uint64_t> zip_progress_bytes_done;
extern std::atomic<uint64_t> zip_progress_bytes_total;
extern std::atomic<uint64_t> total_uncompressed_bytes;
extern std::atomic<uint64_t> total_compressed_bytes;

namespace {

void finish_archive_entry(archive* ar) {
    // Drain unread payload (including tar block padding). Do not call
    // archive_read_data_skip() after archive_read_data() has consumed the full
    // logical entry size; on several libarchive builds that double-advances the
    // gzip/tar stream and eventually triggers heap corruption (free(): invalid
    // pointer) deep into large archives.
    char discard[8192];
    while (archive_read_data(ar, discard, sizeof(discard)) > 0) {
    }
}

uint16_t dos_time_from_mtime(time_t t) {
    std::tm tm{};
    localtime_r(&t, &tm);
    return static_cast<uint16_t>(((tm.tm_hour & 0x1f) << 11) | ((tm.tm_min & 0x3f) << 5) |
                                 ((tm.tm_sec / 2) & 0x1f));
}

uint16_t dos_date_from_mtime(time_t t) {
    std::tm tm{};
    localtime_r(&t, &tm);
    return static_cast<uint16_t>((((tm.tm_year - 80) & 0x7f) << 9) |
                                 (((tm.tm_mon + 1) & 0x0f) << 5) | (tm.tm_mday & 0x1f));
}

bool normalize_entry_path(const char* raw, std::string& out) {
    if (raw == nullptr || raw[0] == '\0') {
        return false;
    }
    std::string path = raw;
    while (!path.empty() && path[0] == '/') {
        path.erase(path.begin());
    }
    if (path.empty()) {
        return false;
    }
    if (path.rfind("./", 0) == 0) {
        path.erase(0, 2);
    }
    for (char& ch : path) {
        if (ch == '\\') {
            ch = '/';
        }
    }
    size_t start = 0;
    while (start < path.size()) {
        const size_t slash = path.find('/', start);
        const std::string component =
            (slash == std::string::npos) ? path.substr(start) : path.substr(start, slash - start);
        if (component == "..") {
            return false;
        }
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    out = path;
    return true;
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

bool write_entry_to_staging(archive* ar, const fs::path& staging, const std::string& rel,
                            uint64_t size, mode_t mode) {
    const fs::path out = staging / rel;
    std::error_code ec;
    fs::create_directories(out.parent_path(), ec);
    const int fd = open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode & 07777);
    if (fd < 0) {
        return false;
    }
    if (size == 0) {
        close(fd);
        return true;
    }

    std::vector<char> buf(1 << 20);
    uint64_t remaining = size;
    while (remaining > 0) {
        const size_t chunk = static_cast<size_t>(std::min<uint64_t>(buf.size(), remaining));
        const la_ssize_t n = archive_read_data(ar, buf.data(), chunk);
        if (n < 0) {
            close(fd);
            return false;
        }
        if (n == 0) {
            close(fd);
            return false;
        }
        size_t off = 0;
        while (off < static_cast<size_t>(n)) {
            const ssize_t w = ::write(fd, buf.data() + off, static_cast<size_t>(n) - off);
            if (w < 0) {
                close(fd);
                return false;
            }
            off += static_cast<size_t>(w);
        }
        remaining -= static_cast<uint64_t>(n);
    }
    close(fd);
    return true;
}

bool compress_entry_from_archive(archive* ar, const fs::path& rel, uint64_t size, mode_t mode,
                                 uint16_t mod_time, uint16_t mod_date, int zstd_level,
                                 ZipWriter& zip_writer) {
    compress_from_stream(
        rel, size, mod_time, mod_date, zstd_level, mode,
        [ar](char* buf, size_t max_size, size_t& out_size) {
            const la_ssize_t n = archive_read_data(ar, buf, max_size);
            if (n < 0) {
                return false;
            }
            out_size = static_cast<size_t>(n);
            return true;
        },
        zip_writer);
    return !zip_writer.has_failed();
}

void fill_stat_from_entry(struct archive_entry* entry, struct stat* st) {
    std::memset(st, 0, sizeof(*st));
    st->st_mode = static_cast<mode_t>(archive_entry_mode(entry));
    st->st_uid = archive_entry_uid(entry);
    st->st_gid = archive_entry_gid(entry);
    st->st_size = static_cast<off_t>(archive_entry_size(entry));
    st->st_mtime = archive_entry_mtime(entry);
    st->st_atime = archive_entry_atime(entry);
    st->st_ctime = archive_entry_ctime(entry);
    st->st_dev = static_cast<dev_t>(archive_entry_dev(entry));
    st->st_ino = static_cast<ino_t>(archive_entry_ino64(entry));
    st->st_nlink = static_cast<nlink_t>(archive_entry_nlink(entry));
    st->st_rdev = static_cast<dev_t>(archive_entry_rdev(entry));
}

void write_package_archive_json(const fs::path& work_dir, const HpackPackageOptions& opts,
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
    json << "  \"source_type\": \"package\",\n"
         << "  \"paths\": {\n"
         << "    \"source\": \"" << opts.source_uri << "\",\n"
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

struct PackageProgressState {
    std::atomic<size_t> entries{0};
    std::atomic<size_t> files{0};
    std::atomic<size_t> dirs{0};
    std::atomic<bool> done{false};
    std::mutex path_mu;
    std::string current_path;
    bool silent = false;
};

void sqfs_pack_progress_shim(size_t done, size_t total, uint64_t bytes_done, uint64_t bytes_total,
                             void* user) {
    const auto* state = static_cast<const PackageProgressState*>(user);
    print_progress_bar("Squashfs", done, total, bytes_done, bytes_total, state->silent);
}

int hpack_package_mode(const HpackPackageOptions& opts) {
    std::string open_error;
    std::unique_ptr<PackageArchiveSource> source =
        PackageArchiveSource::open(opts.source_uri, &open_error);
    if (!source) {
        std::cerr << (open_error.empty() ? "Failed to open package source." : open_error) << "\n";
        return 1;
    }

    archive* ar = archive_read_new();
    archive_read_support_filter_all(ar);
    if (opts.kind == PackageSourceKind::Rpm) {
#ifdef ARCHIVE_FORMAT_RPM
        archive_read_support_format_rpm(ar);
#else
        std::cerr << "RPM package sources require libarchive built with RPM support.\n";
        archive_read_free(ar);
        return 1;
#endif
    } else {
        archive_read_support_format_tar(ar);
        archive_read_support_format_gnutar(ar);
    }
    if (opts.kind == PackageSourceKind::Rpm) {
        archive_read_support_format_cpio(ar);
    }

    if (archive_read_open_filename(ar, source->path().c_str(), 1024 * 1024) != ARCHIVE_OK) {
        std::cerr << "Failed to open package archive: " << archive_error_string(ar) << "\n";
        archive_read_free(ar);
        return 1;
    }

    const fs::path staging = make_temp_directory("hpack_pkg_stage_");
    if (staging.empty()) {
        std::cerr << "Failed to create package staging directory.\n";
        archive_read_close(ar);
        archive_read_free(ar);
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
        archive_read_close(ar);
        archive_read_free(ar);
        fs::remove_all(staging);
        return 1;
    }
    if (opts.zip_pattern) {
        sqfs_ng_session_set_sparse_policy(
            sqfs_session, zip_pattern_sqfs_policy,
            const_cast<std::regex*>(&*opts.zip_pattern));
    }
#endif

    std::unordered_set<std::string> created_dirs;
    size_t file_count = 0;
    size_t dir_count = 0;
    bool failed = false;

    const auto start = std::chrono::steady_clock::now();

    if (!opts.silent_mode) {
        std::cout << "Streaming package archive " << opts.source_uri << "...\n";
    }

    PackageProgressState progress_state;
    progress_state.silent = opts.silent_mode;
    std::thread progress_thread;
    if (!opts.silent_mode) {
        print_package_progress(0, 0, 0, {}, 0, opts.silent_mode);
        progress_thread = std::thread([&progress_state] {
            while (!progress_state.done.load(std::memory_order_relaxed)) {
                std::string path;
                {
                    std::lock_guard<std::mutex> lock(progress_state.path_mu);
                    path = progress_state.current_path;
                }
                print_package_progress(progress_state.entries.load(std::memory_order_relaxed),
                                       progress_state.files.load(std::memory_order_relaxed),
                                       progress_state.dirs.load(std::memory_order_relaxed), path,
                                       zip_progress_bytes_done.load(std::memory_order_relaxed),
                                       progress_state.silent);
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        });
    }

    archive_entry* entry = nullptr;
    for (;;) {
        if (hpack_interrupt::is_requested()) {
            failed = true;
            break;
        }

        const int header = archive_read_next_header(ar, &entry);
        if (header == ARCHIVE_EOF) {
            break;
        }
        if (header != ARCHIVE_OK) {
            std::cerr << "Package archive read error: " << archive_error_string(ar) << "\n";
            failed = true;
            break;
        }

        std::string rel;
        if (!normalize_entry_path(archive_entry_pathname(entry), rel)) {
            finish_archive_entry(ar);
            continue;
        }
        if (should_exclude_from_scan(rel, opts.exclusions)) {
            finish_archive_entry(ar);
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(progress_state.path_mu);
            progress_state.current_path = rel;
        }
        progress_state.entries.fetch_add(1, std::memory_order_relaxed);

        struct stat st{};
        fill_stat_from_entry(entry, &st);
        const uint16_t mod_time = dos_time_from_mtime(st.st_mtime);
        const uint16_t mod_date = dos_date_from_mtime(st.st_mtime);
        const auto filetype = archive_entry_filetype(entry);

        if (opts.debug_mode) {
            std::cerr << "[package] " << rel << " type=" << filetype
                      << " size=" << archive_entry_size(entry) << "\n";
        }

        if (filetype == AE_IFDIR) {
            ++dir_count;
            progress_state.dirs.fetch_add(1, std::memory_order_relaxed);
            fs::create_directories(staging / rel);
            created_dirs.insert(rel);
#ifdef HAVE_SQUASHFS_NG
            if (sqfs_ng_session_add(sqfs_session, SQFS_NG_KIND_DIR, rel.c_str(), &st, nullptr,
                                    nullptr) != 0) {
                failed = true;
            }
#endif
        } else if (filetype == AE_IFLNK) {
            const char* target = archive_entry_symlink(entry);
            if (target != nullptr) {
                const fs::path link_path = staging / rel;
                std::error_code ec;
                fs::create_directories(link_path.parent_path(), ec);
                fs::remove(link_path, ec);
                fs::create_symlink(target, link_path, ec);
#ifdef HAVE_SQUASHFS_NG
                if (sqfs_ng_session_add(sqfs_session, SQFS_NG_KIND_SYMLINK, rel.c_str(), &st,
                                        target, nullptr) != 0) {
                    failed = true;
                }
#endif
            }
        } else if (filetype == AE_IFREG) {
            ++file_count;
            progress_state.files.fetch_add(1, std::memory_order_relaxed);
            const uint64_t size = static_cast<uint64_t>(archive_entry_size(entry));
            const char* hardlink = archive_entry_hardlink(entry);

            if (hardlink != nullptr && hardlink[0] != '\0' &&
                (size == 0 || archive_entry_nlink(entry) > 1)) {
                std::string target;
                if (!normalize_entry_path(hardlink, target)) {
                    target = hardlink;
                }
#ifdef HAVE_SQUASHFS_NG
                if (sqfs_ng_session_add(sqfs_session, SQFS_NG_KIND_HARDLINK, rel.c_str(), &st,
                                        target.c_str(), nullptr) != 0) {
                    failed = true;
                }
#endif
            } else if (!failed) {
                bool entry_ok = true;
                if (zip_payload_selected(opts.zip_pattern, opts.min_size_bytes, rel, size)) {
                    if (!compress_entry_from_archive(ar, rel, size, st.st_mode, mod_time, mod_date,
                                                     opts.zstd_level, zip_writer)) {
                        std::cerr << "Failed to compress package file to ZIP: " << rel << "\n";
                        entry_ok = false;
                    } else {
                        // In regex mode the file is sparse in SquashFS regardless of
                        // size; otherwise only files at/above the threshold are sparse.
                        const bool sparse_in_sqfs = opts.zip_pattern ? true : (size >= sqfs_min_size);
                        if (sparse_in_sqfs &&
                            !create_sparse_placeholder(staging / rel, size, st.st_mode)) {
                            std::cerr << "Failed to create sparse placeholder for " << rel << "\n";
                            entry_ok = false;
                        }
                    }
                } else if (!write_entry_to_staging(ar, staging, rel, size, st.st_mode)) {
                    std::cerr << "Failed to write inline file to staging: " << rel << "\n";
                    entry_ok = false;
                }

#ifdef HAVE_SQUASHFS_NG
                if (entry_ok &&
                    sqfs_ng_session_add(sqfs_session, SQFS_NG_KIND_FILE, rel.c_str(), &st, nullptr,
                                        nullptr) != 0) {
                    entry_ok = false;
                }
#endif
                if (!entry_ok) {
                    failed = true;
                }
            }
        } else if (filetype == AE_IFBLK || filetype == AE_IFCHR || filetype == AE_IFIFO) {
#ifdef HAVE_SQUASHFS_NG
            if (sqfs_ng_session_add(sqfs_session, SQFS_NG_KIND_SPECIAL, rel.c_str(), &st, nullptr,
                                    nullptr) != 0) {
                failed = true;
            }
#endif
        }

        finish_archive_entry(ar);
        if (failed) {
            break;
        }
    }

    if (!opts.silent_mode) {
        progress_state.done.store(true, std::memory_order_relaxed);
        if (progress_thread.joinable()) {
            progress_thread.join();
        }
        print_package_progress(progress_state.entries.load(), progress_state.files.load(),
                               progress_state.dirs.load(), {},
                               zip_progress_bytes_done.load(), opts.silent_mode);
        hpack_progress_newline(opts.silent_mode);
    }

    if (entry != nullptr) {
        archive_entry_free(entry);
    }
    archive_read_close(ar);
    archive_read_free(ar);

    if (failed) {
        zip_writer.finalize();
#ifdef HAVE_SQUASHFS_NG
        if (sqfs_session) {
            sqfs_ng_session_abort(sqfs_session);
        }
#endif
        fs::remove_all(staging);
        return hpack_interrupt::is_requested() ? hpack_interrupt::exit_code() : 1;
    }

    if (!zip_writer.finalize()) {
        std::cerr << "ZIP archive creation failed (" << zip_writer.failure_count()
                  << " error(s)); aborting package backup.\n";
#ifdef HAVE_SQUASHFS_NG
        sqfs_ng_session_abort(sqfs_session);
#endif
        fs::remove_all(staging);
        return 1;
    }

    const auto compress_end = std::chrono::steady_clock::now();

#ifdef HAVE_SQUASHFS_NG
    if (sqfs_ng_session_pack_files(sqfs_session, staging.c_str(), sqfs_pack_progress_shim,
                                   &progress_state) != 0) {
        std::cerr << "Failed to pack squashfs file data from package staging.\n";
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
    std::cerr << "Package source mode requires squashfs-tools-ng.\n";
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

    write_package_archive_json(opts.work_dir, opts, file_count, dir_count, total_seconds,
                               compress_seconds, squash_seconds);

    if (opts.use_remote) {
        if (!storage_publish_files(opts.metadata_publish_loc, opts.work_dir,
                                   archive_staged_artifact_names(opts.capsule_format))) {
            return 1;
        }
    }

    if (!opts.silent_mode) {
        std::cout << "Package backup complete: " << file_count << " files, " << dir_count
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
}
