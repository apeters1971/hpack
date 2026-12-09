#pragma once

#include "zip_io.hh"

#ifdef HAVE_S3_STORAGE
#include "s3_client.hh"
#endif

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

extern std::atomic<uint64_t> total_uncompressed_bytes;
extern std::atomic<uint64_t> total_compressed_bytes;
extern std::atomic<uint64_t> zip_progress_bytes_done;
extern std::atomic<uint64_t> zip_progress_bytes_total;
extern std::recursive_mutex cout_mutex;

struct CompressedFileInfo {
    fs::path temp_path;
    fs::path relative_path;
    uint16_t mod_time;
    uint16_t mod_date;
    uint32_t crc32;
    uint64_t compressed_size;
    uint64_t uncompressed_size;
    mode_t file_mode = 0;
};

enum class ZipVolumeLayout {
    Legacy,
    Capsule,
};

class ZipWriter {
public:
    ZipWriter(const ArchiveLocation& location,
              uint64_t volume_size_bytes = 0,
              size_t max_pending_files = 0,
              ZipVolumeLayout layout = ZipVolumeLayout::Legacy);
    ZipWriter(const std::string& archive_dir,
              StorageBackend backend,
              uint64_t volume_size_bytes = 0,
              size_t max_pending_files = 0,
              ZipVolumeLayout layout = ZipVolumeLayout::Legacy);
    ~ZipWriter();

    void enqueue_compressed_file(const CompressedFileInfo& info);
    bool try_enqueue_compressed_file(const CompressedFileInfo& info);
    void request_interrupt();
    void record_failure();
    bool has_failed() const;
    size_t failure_count() const;
    bool finalize();
    uint64_t total_compressed_size() const;
    const std::string& archive_directory() const { return archive_dir_; }
    StorageBackend backend() const { return backend_; }
    std::vector<std::string> completed_volume_relpaths() const;

private:
    bool add_compressed_file(const CompressedFileInfo& info);

    void writer_loop();

    uint64_t estimate_entry_bytes(const std::string& name, uint64_t compressed_size) const;
    std::string current_volume_path() const;
    bool open_current_volume();
    bool finalize_current_volume();
    bool rotate_volume();
    void write_manifest() const;
    void discard_queued_temps();
    static size_t default_max_pending_files();

    std::string archive_dir_;
    uint64_t volume_size_limit_;
    uint32_t volume_index_;
    std::vector<std::string> completed_volumes_;
    StorageBackend backend_;
    ZipVolumeLayout layout_ = ZipVolumeLayout::Legacy;

    ZipIoStream stream_;
    void* writer_ = nullptr;
    uint64_t finalized_compressed_size_;
    uint64_t current_volume_bytes_ = 0;
    std::mutex zip_mutex_;

    size_t max_queue_size_;
    std::queue<CompressedFileInfo> file_queue_;
    mutable std::mutex queue_mutex_;
    std::condition_variable queue_not_empty_;
    std::condition_variable queue_not_full_;
    std::thread writer_thread_;
    std::atomic<bool> writer_done_;
    std::atomic<bool> failed_{false};
    std::atomic<size_t> failure_count_{0};
    bool writer_joined_ = false;
};

void compress_to_temp_file(const fs::path& src_path,
                           const fs::path& relative_path,
                           uint16_t mod_time,
                           uint16_t mod_date,
                           int zstd_level,
                           uint64_t min_size_threshold,
                           ZipWriter& zip_writer);

using CompressStreamReadFn = std::function<bool(char* buf, size_t max_size, size_t& out_size)>;

void compress_from_stream(const fs::path& relative_path,
                          uint64_t expected_size,
                          uint16_t mod_time,
                          uint16_t mod_date,
                          int zstd_level,
                          mode_t file_mode,
                          CompressStreamReadFn read_fn,
                          ZipWriter& zip_writer);

#ifdef HAVE_S3_STORAGE
void compress_s3_object(const S3Location& source_root,
                        const std::string& relative_key,
                        uint64_t object_size,
                        uint16_t mod_time,
                        uint16_t mod_date,
                        int zstd_level,
                        ZipWriter& zip_writer);
#endif

#ifdef HAVE_XRDCL_STORAGE
void compress_xroot_file(const std::string& source_uri,
                         const std::string& relative_path,
                         uint64_t file_size,
                         uint16_t mod_time,
                         uint16_t mod_date,
                         int zstd_level,
                         ZipWriter& zip_writer);
#endif
