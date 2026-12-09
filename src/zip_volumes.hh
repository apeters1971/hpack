#pragma once

#include "storage_backend.hh"
#include "content_hash.hh"

#ifdef HAVE_S3_STORAGE
#include "s3_client.hh"
#endif

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <zstd.h>

// Parse a size string with optional K/M/G/T suffix (e.g. "10G", "512M").
bool parse_byte_size(const std::string& arg, uint64_t& out);

// True if archive_dir contains archive.zip, archive.zip.manifest, or archive.0.zip.
bool zip_archive_exists(const std::string& archive_dir, StorageBackend backend);

// List ZIP volume paths in order under archive_dir.
std::vector<std::string> discover_zip_volumes(const std::string& archive_dir,
                                              StorageBackend backend);

class ZipReader;

// Read-only view over one or more ZIP volume files in an archive directory.
class ZipVolumeSet {
public:
    ZipVolumeSet(const std::string& archive_dir, StorageBackend backend);
    explicit ZipVolumeSet(const ArchiveLocation& location);

    ~ZipVolumeSet();

    ZipVolumeSet(const ZipVolumeSet&) = delete;
    ZipVolumeSet& operator=(const ZipVolumeSet&) = delete;

    bool file_exists(const std::string& file_path) const;
    std::optional<size_t> volume_index(const std::string& file_path) const;
    bool extract_file(const std::string& file_path, const std::filesystem::path& target_path);
    bool extract_on_volume(size_t volume_idx, const std::string& file_path,
                           const std::filesystem::path& target_path,
                           ZSTD_DStream* dstream = nullptr);
    bool extract_from_list(const std::filesystem::path& extract_list_path,
                           const std::filesystem::path& target_dir);
    bool extract_matching(const std::unordered_set<std::string>& paths,
                          const std::filesystem::path& target_dir,
                          std::atomic<size_t>* done_counter = nullptr);
    uint64_t get_uncompressed_size(const std::string& file_path) const;
    size_t entry_count() const;
    std::vector<std::string> entry_names() const;
    bool hash_entry_content(const std::string& file_path, ContentKey* out) const;
    size_t hash_all_entries_parallel(const ZipEntryHashCallback& callback, unsigned jobs) const;
#ifdef HAVE_S3_STORAGE
    bool extract_file_to_s3(const std::string& file_path, const S3Location& dest_prefix);
#endif

    std::unique_ptr<ZipVolumeSet> clone() const;

    static std::unique_ptr<ZipVolumeSet> from_paths(std::vector<std::string> volume_paths,
                                                    StorageBackend backend = StorageBackend::Posix);

private:
    ZipVolumeSet(std::vector<std::string> volume_paths, StorageBackend backend, bool build_index);

    void build_file_index();

    const ZipReader* reader_for(const std::string& file_path) const;

    std::vector<std::string> volume_paths_;
    StorageBackend backend_;
    std::unordered_map<std::string, size_t> file_index_;
    std::vector<std::unique_ptr<ZipReader>> readers_;
};
