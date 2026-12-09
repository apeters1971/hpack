#include "s3_object_mode.hh"

#include "archive_paths.hh"
#include "capsule_format.hh"
#include "s3_client.hh"
#include "storage_sync.hh"
#include "temp_dir.hh"
#include "zip_selection.hh"
#include "zip_volumes.hh"
#include "zip_writer.hh"
#include "sqfs_classic_compat.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <fstream>
#include <iostream>
#include <set>
#include <thread>
#include <vector>

extern std::atomic<uint64_t> total_uncompressed_bytes;
extern std::atomic<uint64_t> total_compressed_bytes;
extern std::recursive_mutex cout_mutex;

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

// True when an object's payload should be stored in the ZIP archive. Without a
// pattern every object goes to ZIP (historic object-mode behavior); with a
// pattern only matching keys go to ZIP and the rest are inlined into SquashFS.
bool object_goes_to_zip(const std::optional<std::regex>& zip_pattern, const std::string& key) {
    return !zip_pattern || std::regex_search(key, *zip_pattern);
}

#ifdef HAVE_S3_STORAGE
bool download_s3_object_to_file(const S3Location& object_loc, uint64_t size, const fs::path& out) {
    const int fd = open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return false;
    }
    bool ok = true;
    uint64_t offset = 0;
    while (offset < size) {
        const int64_t chunk = static_cast<int64_t>(std::min<uint64_t>(1u << 20, size - offset));
        std::string data;
        if (!s3_read_object_range(object_loc, static_cast<int64_t>(offset), chunk, data) ||
            static_cast<int64_t>(data.size()) != chunk) {
            ok = false;
            break;
        }
        size_t written = 0;
        while (written < data.size()) {
            const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
            if (n < 0) {
                ok = false;
                break;
            }
            written += static_cast<size_t>(n);
        }
        if (!ok) {
            break;
        }
        offset += data.size();
    }
    close(fd);
    return ok;
}

bool upload_file_to_s3(const fs::path& file, const S3Location& dest) {
    std::error_code ec;
    const uint64_t size = static_cast<uint64_t>(fs::file_size(file, ec));
    if (ec) {
        return false;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return false;
    }
    auto read_fn = [&in](char* buffer, size_t capacity) -> size_t {
        in.read(buffer, static_cast<std::streamsize>(capacity));
        return static_cast<size_t>(in.gcount());
    };
    return s3_upload_stream(dest, size, read_fn);
}
#endif

bool create_sparse_tree(const fs::path& root, const S3Location& source_root,
                        const std::vector<S3ObjectInfo>& objects,
                        const std::optional<std::regex>& zip_pattern, size_t& dir_count) {
#ifndef HAVE_S3_STORAGE
    (void)source_root;
#endif
    std::set<std::string> dirs;
    for (const auto& obj : objects) {
        const fs::path rel = obj.key;
        fs::path parent = rel.parent_path();
        while (!parent.empty() && parent != ".") {
            dirs.insert(parent.generic_string());
            parent = parent.parent_path();
        }
    }

    for (const auto& dir : dirs) {
        std::error_code ec;
        fs::create_directories(root / dir, ec);
        if (ec) {
            std::cerr << "Failed to create directory in sparse tree: " << dir << "\n";
            return false;
        }
    }
    dir_count = dirs.size();

    for (const auto& obj : objects) {
        const fs::path path = root / obj.key;
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (ec) {
            std::cerr << "Failed to create parent for: " << obj.key << "\n";
            return false;
        }

        if (!object_goes_to_zip(zip_pattern, obj.key)) {
            // Inline the full object payload into SquashFS instead of the ZIP store.
#ifdef HAVE_S3_STORAGE
            if (!download_s3_object_to_file(s3_child_location(source_root, obj.key), obj.size,
                                            path)) {
                std::cerr << "Failed to download object for inline storage: " << obj.key << "\n";
                return false;
            }
#else
            std::cerr << "Inline object storage requires S3 storage support.\n";
            return false;
#endif
            continue;
        }

        const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            std::cerr << "Failed to create sparse file: " << obj.key << "\n";
            return false;
        }
        if (obj.size > 0) {
            if (ftruncate(fd, static_cast<off_t>(obj.size)) != 0) {
                close(fd);
                std::cerr << "Failed to truncate sparse file: " << obj.key << "\n";
                return false;
            }
        }
        close(fd);
    }
    return true;
}

void write_s3_archive_json(const fs::path& work_dir,
                           const HpackS3Options& opts,
                           const std::string& source_uri,
                           size_t object_count,
                           size_t dir_count,
                           double total_seconds,
                           double compress_seconds,
                           double squash_seconds) {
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
    json << "  \"source_type\": \"s3\",\n"
         << "  \"object_mode\": true,\n"
         << "  \"paths\": {\n"
         << "    \"source\": \"" << source_uri << "\",\n"
         << "    \"archive\": \"" << opts.archive_loc.dir_path() << "\",\n"
         << "    \"archive_name\": \"" << opts.archive_loc.name << "\"";
    if (opts.zip_loc.prefix != opts.archive_loc.prefix) {
        json << ",\n"
             << "    \"zip_prefix\": \"" << opts.zip_loc.prefix << "\"";
    }
    json << "\n  },\n"
         << "  \"files\": {\n"
         << "    \"total_regular\": " << object_count << ",\n"
         << "    \"total_directories\": " << dir_count << ",\n"
         << "    \"processed\": " << object_count << "\n"
         << "  },\n"
         << "  \"sizes\": {\n"
         << "    \"uncompressed_bytes\": " << uncompressed << ",\n"
         << "    \"compressed_bytes\": " << compressed << ",\n"
         << "    \"compression_ratio\": "
         << (uncompressed > 0 ? static_cast<double>(compressed) / uncompressed : 0.0) << "\n"
         << "  },\n"
         << "  \"timing\": {\n"
         << "    \"compression_seconds\": " << compress_seconds << ",\n"
         << "    \"squashfs_seconds\": " << squash_seconds << ",\n"
         << "    \"total_seconds\": " << total_seconds << "\n"
         << "  },\n"
         << "  \"config\": {\n"
         << "    \"volume_size_bytes\": " << opts.volume_size_bytes << ",\n";
    if (opts.zip_pattern) {
        json << "    \"zip_pattern\": \"" << json_escape(opts.zip_pattern_str) << "\",\n";
    }
    json << "    \"min_size_bytes\": 0\n"
         << "  }\n"
         << "}\n";
}

}  // namespace

int hpack_s3_object_mode(const HpackS3Options& opts) {
#ifndef HAVE_S3_STORAGE
    (void)opts;
    std::cerr << "S3 object mode requires S3 storage support at build time.\n";
    return 1;
#else
    if (!s3_storage_available()) {
        std::cerr << "S3 storage backend is not available.\n";
        return 1;
    }

    S3Location source_root;
    if (!s3_parse_uri(opts.source_uri, source_root)) {
        std::cerr << "Invalid S3 source URI: " << opts.source_uri << "\n";
        return 1;
    }

    if (!opts.silent_mode) {
        std::cout << "Listing S3 objects under " << opts.source_uri << "...\n";
    }

    total_uncompressed_bytes = 0;
    total_compressed_bytes = 0;

    std::vector<S3ObjectInfo> objects;
    if (!s3_list_objects_recursive(source_root, objects)) {
        std::cerr << "Failed to list S3 objects under " << opts.source_uri << "\n";
        return 1;
    }

    if (!opts.silent_mode) {
        std::cout << "Found " << objects.size() << " objects.\n";
    }

    const fs::path sparse_root = make_temp_directory("hpack_s3_sparse_");
    if (sparse_root.empty()) {
        std::cerr << "Failed to create temporary sparse tree.\n";
        return 1;
    }

    size_t dir_count = 0;
    if (!create_sparse_tree(sparse_root, source_root, objects, opts.zip_pattern, dir_count)) {
        fs::remove_all(sparse_root);
        return 1;
    }

    const auto start = std::chrono::steady_clock::now();

    unsigned threads = std::thread::hardware_concurrency();
    if (threads == 0) {
        threads = 4;
    }
    const size_t max_zip_queue = std::max(size_t(32), size_t(threads) * 4);
    ZipWriter zip_writer(opts.zip_loc, opts.volume_size_bytes, max_zip_queue,
                         opts.capsule_format ? ZipVolumeLayout::Capsule : ZipVolumeLayout::Legacy);

    uint16_t mod_date = 0;
    const uint16_t mod_time = dos_time_now(&mod_date);

    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    auto worker = [&]() {
        while (!failed.load(std::memory_order_acquire)) {
            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= objects.size()) {
                break;
            }
            // Objects inlined into SquashFS (non-matching keys) are skipped here.
            if (!object_goes_to_zip(opts.zip_pattern, objects[i].key)) {
                continue;
            }
            compress_s3_object(source_root, objects[i].key, objects[i].size, mod_time, mod_date,
                               opts.zstd_level, zip_writer);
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

    if (!zip_writer.finalize()) {
        std::cerr << "ZIP archive creation failed (" << zip_writer.failure_count()
                  << " error(s)); aborting S3 object backup.\n";
        fs::remove_all(sparse_root);
        return 1;
    }
    const auto compress_end = std::chrono::steady_clock::now();

    const fs::path sqsh_path =
        opts.work_dir / (opts.capsule_format ? fs::path(capsule::kNamespaceSqsh)
                                             : fs::path(capsule::kLegacySqsh));
    const fs::path squash_log = opts.work_dir / "mksquashfs.log";
    std::string cmd = "mksquashfs '" + sparse_root.string() + "' '" + sqsh_path.string() +
                      "' -no-progress -noappend -min-sparse-copy 1";
    cmd += " > /dev/null 2>'" + squash_log.string() + "'";
    const int squash_ret = std::system(cmd.c_str());
    fs::remove_all(sparse_root);

    if (squash_ret != 0) {
        std::cerr << "Failed to create SquashFS image for S3 object mode.\n";
        return 1;
    }
    if (fs::exists(squash_log)) {
        fs::remove(squash_log);
    }

    const auto end = std::chrono::steady_clock::now();
    const double total_seconds =
        std::chrono::duration<double>(end - start).count();
    const double compress_seconds =
        std::chrono::duration<double>(compress_end - start).count();
    const double squash_seconds =
        std::chrono::duration<double>(end - compress_end).count();

    write_s3_archive_json(opts.work_dir, opts, opts.source_uri, objects.size(), dir_count,
                          total_seconds, compress_seconds, squash_seconds);

    if (opts.use_remote) {
        if (!storage_publish_files(opts.metadata_publish_loc, opts.work_dir,
                                   archive_staged_artifact_names(opts.capsule_format))) {
            return 1;
        }
    }

    if (!opts.silent_mode) {
        std::cout << "S3 object backup complete: " << objects.size() << " objects, "
                  << (total_uncompressed_bytes.load() / (1024.0 * 1024.0)) << " MB\n";
    }
    if (opts.json_mode) {
        const fs::path meta_out = opts.capsule_format ? opts.work_dir / capsule::kManifestJson
                                                      : opts.work_dir / capsule::kLegacyJson;
        std::ifstream in(meta_out);
        std::cout << in.rdbuf();
    }

    return 0;
#endif
}

int hunpack_s3_object_mode(const ArchiveLocation& archive_loc,
                           const ArchiveLocation& zip_loc,
                           const fs::path& sqsh_file,
                           const std::string& dest_uri,
                           bool use_remote,
                           bool silent_mode) {
#ifndef HAVE_S3_STORAGE
    (void)archive_loc;
    (void)zip_loc;
    (void)sqsh_file;
    (void)dest_uri;
    (void)use_remote;
    (void)silent_mode;
    std::cerr << "S3 object mode requires S3 storage support at build time.\n";
    return 1;
#else
    if (!s3_storage_available()) {
        std::cerr << "S3 storage backend is not available.\n";
        return 1;
    }

    S3Location dest_root;
    if (!s3_parse_uri(dest_uri, dest_root)) {
        std::cerr << "Invalid S3 destination URI: " << dest_uri << "\n";
        return 1;
    }

    // Detect a --zip-pattern archive: matching objects live in the ZIP store, the
    // rest were inlined into SquashFS and must be uploaded from there.
    bool wants_inline = false;
    if (!sqsh_file.empty() && fs::exists(sqsh_file)) {
        const fs::path json_path = capsule::metadata_json_path(sqsh_file.parent_path());
        if (fs::exists(json_path)) {
            std::ifstream in(json_path);
            const std::string content((std::istreambuf_iterator<char>(in)),
                                      std::istreambuf_iterator<char>());
            wants_inline = content.find("\"zip_pattern\"") != std::string::npos;
        }
    }

    ZipVolumeSet zip_reader(zip_loc);
    const std::vector<std::string> entries = zip_reader.entry_names();

    if (entries.empty() && !wants_inline) {
        if (!silent_mode) {
            std::cout << "No ZIP entries to restore.\n";
        }
        return 0;
    }

    size_t failed = 0;

    if (!entries.empty()) {
        if (!silent_mode) {
            std::cout << "Restoring " << entries.size() << " ZIP objects to " << dest_uri
                      << "...\n";
        }
        size_t done = 0;
        for (const auto& name : entries) {
            if (!zip_reader.extract_file_to_s3(name, dest_root)) {
                std::cerr << "Failed to restore S3 object: " << name << "\n";
                ++failed;
                continue;
            }
            ++done;
            if (!silent_mode && (done % 100 == 0 || done == entries.size())) {
                std::cout << "\rRestored " << done << " / " << entries.size() << " objects"
                          << std::flush;
            }
        }
        if (!silent_mode) {
            std::cout << "\n";
        }
    }

    if (wants_inline) {
        const std::set<std::string> zip_set(entries.begin(), entries.end());
        const fs::path tmp = make_temp_directory("hpack_s3_inline_");
        if (tmp.empty()) {
            std::cerr << "Failed to create temporary directory for inlined objects.\n";
            return 1;
        }
        const std::string cmd = [&]() {
            sqfs_patch_superblock_for_classic_unsquashfs(sqsh_file.c_str());
            return "unsquashfs -f -d '" + tmp.string() + "' '" + sqsh_file.string() +
                   "' > /dev/null 2>&1";
        }();
        if (std::system(cmd.c_str()) != 0) {
            std::cerr << "Failed to extract SquashFS for inlined S3 objects.\n";
            fs::remove_all(tmp);
            return 1;
        }

        size_t inline_done = 0;
        std::error_code walk_ec;
        for (fs::recursive_directory_iterator it(tmp, walk_ec), end; it != end;
             it.increment(walk_ec)) {
            if (walk_ec) {
                break;
            }
            if (!it->is_regular_file()) {
                continue;
            }
            const std::string rel = fs::relative(it->path(), tmp).generic_string();
            // Objects also present in the ZIP store were restored above; SquashFS
            // only holds a sparse placeholder for them.
            if (zip_set.count(rel) != 0) {
                continue;
            }
            if (!upload_file_to_s3(it->path(), s3_child_location(dest_root, rel))) {
                std::cerr << "Failed to restore inlined S3 object: " << rel << "\n";
                ++failed;
                continue;
            }
            ++inline_done;
            if (!silent_mode && (inline_done % 100 == 0)) {
                std::cout << "\rRestored " << inline_done << " inlined objects" << std::flush;
            }
        }
        fs::remove_all(tmp);
        if (!silent_mode && inline_done > 0) {
            std::cout << "\rRestored " << inline_done << " inlined objects\n";
        }
    }

    if (failed > 0) {
        std::cerr << failed << " object(s) failed to restore.\n";
        return 1;
    }

    if (!silent_mode) {
        std::cout << "S3 restore complete.\n";
    }
    (void)archive_loc;
    (void)use_remote;
    return 0;
#endif
}
