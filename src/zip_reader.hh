#pragma once

#include <filesystem>
#include <vector>
#include <string>
#include <cstdint>
#include <functional>
#include <mutex>
#include <atomic>
#include <unordered_set>
#include <zstd.h>
#include <set>

#include "zip_io.hh"
#include "content_hash.hh"

#ifdef HAVE_S3_STORAGE
#include "s3_client.hh"
#endif

namespace fs = std::filesystem;

class ZipReader {
public:
    explicit ZipReader(const fs::path& zip_path,
                       StorageBackend backend = StorageBackend::Posix);
    ~ZipReader();

    bool extract_file(const std::string& file_path, const fs::path& target_path,
                      ZSTD_DStream* dstream = nullptr);
    size_t extract_matching(const std::unordered_set<std::string>& paths,
                            const fs::path& target_dir,
                            std::atomic<size_t>* done_counter = nullptr);
    bool extract_from_list(const fs::path& extract_list_path, const fs::path& target_dir);
    size_t file_count() const;
    bool file_exists(const std::string& file_path) const;
    uint64_t get_uncompressed_size(const std::string& file_path) const;
    std::vector<std::string> entry_names() const;
    bool hash_entry_content(const std::string& file_path, ContentKey* out) const;
    size_t hash_matching_entries(const std::unordered_set<std::string>& paths,
                                 const ZipEntryHashCallback& callback) const;
#ifdef HAVE_S3_STORAGE
    bool extract_file_to_s3(const std::string& file_path, const S3Location& dest);
#endif

private:
    static constexpr size_t BUFFER_SIZE = 256 * 1024;

    bool is_zip64() const;
    void check_zip64_support() const;

    std::set<std::string> load_extract_list(const fs::path& list_path) const;
    bool should_extract(const std::string& file_path,
                        const std::set<std::string>& extract_list) const;

    void* reader_ = nullptr;
    ZipIoStream stream_;
    fs::path zip_path_;
    StorageBackend backend_;
    mutable std::mutex zip_mutex_;
    mutable bool has_zip64_ = false;
};
