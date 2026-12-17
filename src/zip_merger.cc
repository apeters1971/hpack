#include "zip_merger.hh"
#include "storage_io.hh"
#include "zip_volumes.hh"
#include "zip_io.hh"

#include "mz.h"
#include "mz_strm.h"
#include "mz_zip.h"
#include "mz_zip_rw.h"

#include <iostream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

struct MergeSource {
    ZipIoStream stream;
    void* reader = nullptr;
};

struct ZipEntryRef {
    void* reader = nullptr;
    std::string name;
};

const char* mz_copy_error(int32_t err) {
    switch (err) {
    case MZ_SEEK_ERROR:
        return "seek error";
    case MZ_WRITE_ERROR:
        return "write error";
    case MZ_READ_ERROR:
        return "read error";
    case MZ_CRC_ERROR:
        return "crc error";
    case MZ_FORMAT_ERROR:
        return "format error";
    case MZ_SUPPORT_ERROR:
        return "unsupported compression";
    case MZ_PARAM_ERROR:
        return "invalid parameter";
    default:
        return "minizip error";
    }
}

// A 22-byte archive.zip is a valid ZIP with no entries. hpack writes that when
// every file was stored in the SquashFS image. minizip reports end-of-list
// because there is no first entry; that is an empty source, not a bad archive.
bool zip_has_readable_catalog(int32_t err) {
    return err == MZ_OK || err == MZ_END_OF_LIST;
}

bool is_deleted(const std::string& path, const std::vector<std::string>& deleted_paths) {
    for (const auto& deleted : deleted_paths) {
        if (deleted.empty()) {
            continue;
        }
        if (deleted.back() == '/') {
            if (path.compare(0, deleted.size(), deleted) == 0) {
                return true;
            }
        } else if (path == deleted) {
            return true;
        }
    }
    return false;
}

void index_reader(void* reader, std::unordered_map<std::string, ZipEntryRef>& entries) {
    if (mz_zip_reader_goto_first_entry(reader) != MZ_OK) {
        return;
    }

    do {
        mz_zip_file* info = nullptr;
        if (mz_zip_reader_entry_get_info(reader, &info) != MZ_OK || !info || !info->filename) {
            continue;
        }
        entries[info->filename] = ZipEntryRef{reader, info->filename};
    } while (mz_zip_reader_goto_next_entry(reader) == MZ_OK);
}

bool copy_indexed_entries(std::vector<MergeSource>& sources,
                          void* writer,
                          const std::unordered_map<std::string, ZipEntryRef>& entries,
                          size_t* copied_out,
                          const ZipRewriteProgressFn& progress = {}) {
    std::unordered_map<void*, std::unordered_set<std::string>> paths_by_reader;
    paths_by_reader.reserve(sources.size());
    for (const auto& [name, ref] : entries) {
        paths_by_reader[ref.reader].insert(name);
    }

    size_t copied = 0;
    uint64_t bytes_copied = 0;
    const size_t total_entries = entries.size();
    if (progress) {
        progress(0, total_entries, {}, 0);
    }
    for (auto& source : sources) {
        auto pending_it = paths_by_reader.find(source.reader);
        if (pending_it == paths_by_reader.end() || pending_it->second.empty()) {
            continue;
        }
        auto& pending = pending_it->second;

        if (mz_zip_reader_goto_first_entry(source.reader) != MZ_OK) {
            continue;
        }

        do {
            mz_zip_file* info = nullptr;
            if (mz_zip_reader_entry_get_info(source.reader, &info) != MZ_OK || !info ||
                !info->filename) {
                continue;
            }

            const std::string name = info->filename;
            if (pending.count(name) == 0) {
                continue;
            }

            // copy_from_reader opens the source entry itself, in raw mode.
            const int32_t copy_err = mz_zip_writer_copy_from_reader(writer, source.reader);
            if (copy_err != MZ_OK) {
                std::cerr << "Failed to copy ZIP entry: " << name << " (" << mz_copy_error(copy_err)
                          << ", " << copy_err << ")\n";
                mz_zip_writer_close(writer);
                return false;
            }

            pending.erase(name);
            ++copied;
            bytes_copied += static_cast<uint64_t>(info->uncompressed_size);
            if (progress) {
                progress(copied, total_entries, name, bytes_copied);
            }
        } while (mz_zip_reader_goto_next_entry(source.reader) == MZ_OK);
    }

    if (copied_out != nullptr) {
        *copied_out = copied;
    }
    return true;
}

bool merge_zip_paths(const std::vector<std::string>& source_zips,
                     const std::string& output_zip,
                     const std::vector<std::string>& deleted_paths,
                     StorageBackend backend = StorageBackend::Posix) {
    if (source_zips.empty()) {
        std::cerr << "No ZIP sources to merge.\n";
        return false;
    }

    std::vector<MergeSource> sources;
    sources.reserve(source_zips.size());
    for (const auto& path : source_zips) {
        MergeSource source;
        if (!source.stream.open(path, MZ_OPEN_MODE_READ, backend)) {
            std::cerr << "Failed to open ZIP: " << path << "\n";
            return false;
        }

        source.reader = mz_zip_reader_create();
        if (!source.reader) {
            std::cerr << "Failed to create ZIP reader for: " << path << "\n";
            return false;
        }

        if (mz_zip_reader_open(source.reader, source.stream.handle()) != MZ_OK ||
            !zip_has_readable_catalog(mz_zip_reader_unzip_cd(source.reader))) {
            std::cerr << "Failed to read ZIP archive: " << path << "\n";
            mz_zip_reader_delete(&source.reader);
            return false;
        }

        sources.push_back(std::move(source));
    }

    if (storage_exists(output_zip, backend)) {
        storage_remove(output_zip, backend);
    }

    ZipIoStream out_stream;
    if (!out_stream.open(output_zip,
                         MZ_OPEN_MODE_WRITE | MZ_OPEN_MODE_CREATE,
                         backend)) {
        std::cerr << "Failed to create output ZIP: " << output_zip << "\n";
        return false;
    }

    void* writer = mz_zip_writer_create();
    if (!writer) {
        std::cerr << "Failed to create ZIP writer\n";
        return false;
    }

    if (mz_zip_writer_open(writer, out_stream.handle(), 0) != MZ_OK) {
        std::cerr << "Failed to open output ZIP writer: " << output_zip << "\n";
        mz_zip_writer_delete(&writer);
        return false;
    }

    std::unordered_map<std::string, ZipEntryRef> entries;
    for (auto& source : sources) {
        index_reader(source.reader, entries);
    }

    for (auto it = entries.begin(); it != entries.end();) {
        if (is_deleted(it->first, deleted_paths)) {
            it = entries.erase(it);
        } else {
            ++it;
        }
    }

    size_t copied = 0;
    if (!copy_indexed_entries(sources, writer, entries, &copied)) {
        mz_zip_writer_delete(&writer);
        return false;
    }

    if (mz_zip_writer_close(writer) != MZ_OK) {
        std::cerr << "Failed to finalize output ZIP: " << output_zip << "\n";
        mz_zip_writer_delete(&writer);
        return false;
    }

    mz_zip_writer_delete(&writer);

    for (auto& source : sources) {
        mz_zip_reader_close(source.reader);
        mz_zip_reader_delete(&source.reader);
    }

    std::cout << "Merged " << copied << " ZIP entries without recompression.\n";
    return true;
}

bool deduplicate_zip_paths(const std::vector<std::string>& source_zips,
                           const std::string& output_zip,
                           const std::unordered_set<std::string>& skip_paths,
                           StorageBackend read_backend,
                           StorageBackend write_backend,
                           const ZipRewriteProgressFn& progress = {}) {
    if (source_zips.empty()) {
        std::cerr << "No ZIP sources to deduplicate.\n";
        return false;
    }

    std::vector<MergeSource> sources;
    sources.reserve(source_zips.size());
    for (const auto& path : source_zips) {
        MergeSource source;
        if (!source.stream.open(path, MZ_OPEN_MODE_READ, read_backend)) {
            std::cerr << "Failed to open ZIP: " << path << "\n";
            return false;
        }

        source.reader = mz_zip_reader_create();
        if (!source.reader) {
            std::cerr << "Failed to create ZIP reader for: " << path << "\n";
            return false;
        }

        if (mz_zip_reader_open(source.reader, source.stream.handle()) != MZ_OK ||
            !zip_has_readable_catalog(mz_zip_reader_unzip_cd(source.reader))) {
            std::cerr << "Failed to read ZIP archive: " << path << "\n";
            mz_zip_reader_delete(&source.reader);
            return false;
        }

        sources.push_back(std::move(source));
    }

    if (storage_exists(output_zip, write_backend)) {
        storage_remove(output_zip, write_backend);
    }

    ZipIoStream out_stream;
    if (!out_stream.open(output_zip,
                         MZ_OPEN_MODE_WRITE | MZ_OPEN_MODE_CREATE,
                         write_backend)) {
        std::cerr << "Failed to create output ZIP: " << output_zip << "\n";
        return false;
    }

    void* writer = mz_zip_writer_create();
    if (!writer) {
        std::cerr << "Failed to create ZIP writer\n";
        return false;
    }

    if (mz_zip_writer_open(writer, out_stream.handle(), 0) != MZ_OK) {
        std::cerr << "Failed to open output ZIP writer: " << output_zip << "\n";
        mz_zip_writer_delete(&writer);
        return false;
    }

    std::unordered_map<std::string, ZipEntryRef> entries;
    for (auto& source : sources) {
        index_reader(source.reader, entries);
    }

    const size_t total_entries = entries.size();
    for (auto it = entries.begin(); it != entries.end();) {
        if (skip_paths.count(it->first) > 0) {
            it = entries.erase(it);
        } else {
            ++it;
        }
    }

    size_t copied = 0;
    if (!copy_indexed_entries(sources, writer, entries, &copied, progress)) {
        mz_zip_writer_delete(&writer);
        return false;
    }

    if (mz_zip_writer_close(writer) != MZ_OK) {
        std::cerr << "Failed to finalize output ZIP: " << output_zip << "\n";
        mz_zip_writer_delete(&writer);
        return false;
    }

    mz_zip_writer_delete(&writer);

    for (auto& source : sources) {
        mz_zip_reader_close(source.reader);
        mz_zip_reader_delete(&source.reader);
    }

    const size_t dropped = total_entries - copied;
    std::cout << "Deduplicated ZIP: kept " << copied << " entries";
    if (dropped > 0) {
        std::cout << ", dropped " << dropped << " duplicate entr"
                  << (dropped == 1 ? "y" : "ies");
    }
    std::cout << ".\n";
    return true;
}

}  // namespace

bool ZipMerger::merge_archives(const std::string& base_zip,
                               const std::string& incr_zip,
                               const std::string& output_zip,
                               const std::vector<std::string>& deleted_paths,
                               StorageBackend backend) {
    return merge_zip_paths({base_zip, incr_zip}, output_zip, deleted_paths, backend);
}

bool ZipMerger::merge_archive_dirs(const ArchiveLocation& base,
                                   const ArchiveLocation& incr,
                                   const ArchiveLocation& output,
                                   const std::vector<std::string>& deleted_paths) {
    std::vector<std::string> sources;
    for (const auto& volume : discover_zip_volumes(base.dir_path(), base.backend)) {
        sources.push_back(volume);
    }
    for (const auto& volume : discover_zip_volumes(incr.dir_path(), incr.backend)) {
        sources.push_back(volume);
    }
    return merge_zip_paths(sources, output.file_path("archive.zip"), deleted_paths, output.backend);
}

bool ZipMerger::deduplicate_volumes(const ArchiveLocation& zip_loc,
                                    const std::unordered_set<std::string>& skip_paths,
                                    const std::string& output_zip,
                                    StorageBackend output_backend,
                                    const ZipRewriteProgressFn& progress) {
    std::vector<std::string> sources;
    try {
        sources = discover_zip_volumes(zip_loc.dir_path(), zip_loc.backend);
    } catch (const std::exception& e) {
        std::cerr << "Failed to discover ZIP volumes: " << e.what() << "\n";
        return false;
    }
    return deduplicate_zip_paths(sources, output_zip, skip_paths, zip_loc.backend,
                                 output_backend, progress);
}

bool ZipMerger::deduplicate_archive(const ArchiveLocation& zip_loc,
                                    const std::unordered_set<std::string>& skip_paths,
                                    const fs::path& local_output_zip,
                                    const ZipRewriteProgressFn& progress) {
    if (!deduplicate_volumes(zip_loc, skip_paths, local_output_zip.string(),
                             StorageBackend::Posix, progress)) {
        return false;
    }

    std::vector<std::string> old_volumes;
    try {
        old_volumes = discover_zip_volumes(zip_loc.dir_path(), zip_loc.backend);
    } catch (const std::exception& e) {
        std::cerr << "Failed to discover ZIP volumes for cleanup: " << e.what() << "\n";
        return false;
    }

    for (const auto& volume : old_volumes) {
        if (!storage_remove(volume, zip_loc.backend)) {
            std::cerr << "Failed to remove old ZIP volume: " << volume << "\n";
            return false;
        }
    }

    const std::string manifest = zip_loc.file_path("archive.zip.manifest");
    if (storage_exists(manifest, zip_loc.backend) &&
        !storage_remove(manifest, zip_loc.backend)) {
        std::cerr << "Failed to remove old ZIP manifest: " << manifest << "\n";
        return false;
    }

    const std::string dest = zip_loc.file_path("archive.zip");
    if (zip_loc.backend == StorageBackend::Posix) {
        std::error_code ec;
        fs::rename(local_output_zip, dest, ec);
        if (ec) {
            fs::copy_file(local_output_zip, dest, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                std::cerr << "Failed to install deduplicated ZIP: " << ec.message() << "\n";
                return false;
            }
            fs::remove(local_output_zip, ec);
        }
        return true;
    }

    std::ifstream in(local_output_zip, std::ios::binary);
    if (!in) {
        std::cerr << "Failed to read deduplicated ZIP from temp file\n";
        return false;
    }
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!storage_write_text(dest, zip_loc.backend, data)) {
        std::cerr << "Failed to upload deduplicated ZIP\n";
        return false;
    }
    return true;
}
