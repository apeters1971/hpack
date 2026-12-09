#include "zip_writer.hh"
#include "capsule_format.hh"
#include "storage_io.hh"
#include "temp_dir.hh"
#include "hpack_interrupt.hh"

#include "mz.h"
#include "mz_strm.h"
#include "mz_zip.h"
#include "mz_zip_rw.h"
#include "mz_os.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zstd.h>
#include <zlib.h>

#include <cstring>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <vector>

#ifdef HAVE_S3_STORAGE
#include "s3_client.hh"
#endif

namespace fs = std::filesystem;

std::atomic<uint64_t> total_uncompressed_bytes{0};
std::atomic<uint64_t> total_compressed_bytes{0};
std::atomic<uint64_t> zip_progress_bytes_done{0};
std::atomic<uint64_t> zip_progress_bytes_total{0};
std::recursive_mutex cout_mutex;
std::atomic<uint64_t> temp_file_counter{0};

namespace {

class ScopedCompressTemp {
public:
    explicit ScopedCompressTemp(fs::path path) : path_(std::move(path)) {}
    ~ScopedCompressTemp() {
        if (!released_) {
            remove_temp_file(path_, "abandoned compression temp");
        }
    }

    ScopedCompressTemp(const ScopedCompressTemp&) = delete;
    ScopedCompressTemp& operator=(const ScopedCompressTemp&) = delete;

    void release() { released_ = true; }

private:
    fs::path path_;
    bool released_ = false;
};

time_t dos_to_unix_time(uint16_t dos_date, uint16_t dos_time) {
    struct tm tm = {};
    tm.tm_sec = (dos_time & 0x1f) * 2;
    tm.tm_min = (dos_time >> 5) & 0x3f;
    tm.tm_hour = (dos_time >> 11) & 0x1f;
    tm.tm_mday = dos_date & 0x1f;
    tm.tm_mon = ((dos_date >> 5) & 0x0f) - 1;
    tm.tm_year = ((dos_date >> 9) & 0x7f) + 80;
    return mktime(&tm);
}

}  // namespace

ZipWriter::ZipWriter(const ArchiveLocation& location, uint64_t volume_size_bytes,
                     size_t max_pending_files, ZipVolumeLayout layout)
    : ZipWriter(location.dir_path(), location.backend, volume_size_bytes, max_pending_files,
                layout) {}

size_t ZipWriter::default_max_pending_files() {
    unsigned threads = std::thread::hardware_concurrency();
    if (threads == 0) {
        threads = 4;
    }
    return std::max(size_t(32), size_t(threads) * 4);
}

ZipWriter::ZipWriter(const std::string& archive_dir,
                     StorageBackend backend,
                     uint64_t volume_size_bytes,
                     size_t max_pending_files,
                     ZipVolumeLayout layout)
    : archive_dir_(archive_dir),
      volume_size_limit_(volume_size_bytes),
      volume_index_(0),
      backend_(backend),
      layout_(layout),
      finalized_compressed_size_(0),
      writer_done_(false),
      max_queue_size_(max_pending_files > 0 ? max_pending_files
                                            : default_max_pending_files()) {
    if (layout_ == ZipVolumeLayout::Capsule && backend_ == StorageBackend::Posix) {
        std::error_code ec;
        fs::create_directories(fs::path(archive_dir_) / capsule::kPayloadsDir, ec);
    }
    if (!open_current_volume()) {
        throw std::runtime_error("Failed to open ZIP volume for writing");
    }
    writer_thread_ = std::thread(&ZipWriter::writer_loop, this);
}

std::string ZipWriter::current_volume_path() const {
    if (layout_ == ZipVolumeLayout::Capsule) {
        return archive_dir_ + capsule::primary_payload_relpath(volume_index_);
    }
    if (volume_size_limit_ > 0) {
        return archive_dir_ + "archive." + std::to_string(volume_index_) + ".zip";
    }
    return archive_dir_ + "archive.zip";
}

std::vector<std::string> ZipWriter::completed_volume_relpaths() const {
    std::vector<std::string> out;
    out.reserve(completed_volumes_.size());
    for (const auto& full : completed_volumes_) {
        if (full.rfind(archive_dir_, 0) == 0) {
            out.push_back(full.substr(archive_dir_.size()));
        } else {
            out.push_back(full);
        }
    }
    return out;
}

bool ZipWriter::open_current_volume() {
    stream_.close();
    if (writer_) {
        mz_zip_writer_delete(&writer_);
        writer_ = nullptr;
    }

    const std::string volume_path = current_volume_path();
    if (storage_exists(volume_path, backend_)) {
        storage_remove(volume_path, backend_);
    }

    if (!stream_.open(volume_path,
                      MZ_OPEN_MODE_WRITE | MZ_OPEN_MODE_CREATE,
                      backend_)) {
        return false;
    }

    writer_ = mz_zip_writer_create();
    if (!writer_) {
        return false;
    }

    mz_zip_writer_set_compress_method(writer_, MZ_COMPRESS_METHOD_STORE);
    if (mz_zip_writer_open(writer_, stream_.handle(), 0) != MZ_OK) {
        mz_zip_writer_delete(&writer_);
        writer_ = nullptr;
        return false;
    }

    current_volume_bytes_ = 0;
    return true;
}

uint64_t ZipWriter::estimate_entry_bytes(const std::string& name,
                                         uint64_t compressed_size) const {
    return 30 + name.size() + 20 + compressed_size;
}

bool ZipWriter::finalize_current_volume() {
    if (!writer_) {
        return true;
    }

    if (mz_zip_writer_close(writer_) != MZ_OK) {
        return false;
    }

    completed_volumes_.push_back(current_volume_path());
    mz_zip_writer_delete(&writer_);
    writer_ = nullptr;
    stream_.close();
    current_volume_bytes_ = 0;
    return true;
}

bool ZipWriter::rotate_volume() {
    if (!finalize_current_volume()) {
        return false;
    }
    ++volume_index_;
    return open_current_volume();
}

void ZipWriter::write_manifest() const {
    if (volume_size_limit_ == 0 || completed_volumes_.empty()) {
        return;
    }

    std::ostringstream body;
    body << "volume_size_limit=" << volume_size_limit_ << "\n";
    for (const auto& volume : completed_volumes_) {
        const auto slash = volume.find_last_of('/');
        const std::string name =
            (slash == std::string::npos) ? volume : volume.substr(slash + 1);
        body << name << "\n";
    }

    const std::string manifest =
        (layout_ == ZipVolumeLayout::Capsule)
            ? (archive_dir_ + capsule::kPayloadManifest)
            : (archive_dir_ + "archive.zip.manifest");
    if (!storage_write_text(manifest, backend_, body.str())) {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        std::cerr << "Failed to write ZIP manifest: " << manifest << "\n";
    }
}

ZipWriter::~ZipWriter() {
    if (!writer_joined_) {
        finalize();
    }
    stream_.close();
    if (writer_) {
        mz_zip_writer_delete(&writer_);
    }
}

void ZipWriter::enqueue_compressed_file(const CompressedFileInfo& info) {
    if (!try_enqueue_compressed_file(info)) {
        throw std::runtime_error("failed to enqueue compressed file for ZIP writer");
    }
}

bool ZipWriter::try_enqueue_compressed_file(const CompressedFileInfo& info) {
    std::unique_lock<std::mutex> lock(queue_mutex_);
    queue_not_full_.wait(lock, [this]() {
        return file_queue_.size() < max_queue_size_ || hpack_interrupt::is_requested();
    });
    if (hpack_interrupt::is_requested()) {
        return false;
    }
    file_queue_.push(info);
    queue_not_empty_.notify_one();
    return true;
}

void ZipWriter::request_interrupt() {
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        writer_done_ = true;
    }
    queue_not_empty_.notify_all();
    queue_not_full_.notify_all();
}

void ZipWriter::record_failure() {
    failed_.store(true, std::memory_order_relaxed);
    failure_count_.fetch_add(1, std::memory_order_relaxed);
}

bool ZipWriter::has_failed() const {
    return failed_.load(std::memory_order_relaxed);
}

size_t ZipWriter::failure_count() const {
    return failure_count_.load(std::memory_order_relaxed);
}

void ZipWriter::discard_queued_temps() {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    while (!file_queue_.empty()) {
        remove_temp_file(file_queue_.front().temp_path, "unprocessed queue entry");
        file_queue_.pop();
    }
    queue_not_full_.notify_all();
}

bool ZipWriter::finalize() {
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        writer_done_ = true;
    }
    queue_not_empty_.notify_all();
    queue_not_full_.notify_all();
    if (writer_thread_.joinable()) {
        writer_thread_.join();
        writer_joined_ = true;
    }
    discard_queued_temps();

    if (!finalize_current_volume()) {
        record_failure();
    }
    write_manifest();
    return !has_failed();
}

void ZipWriter::writer_loop() {
    while (true) {
        CompressedFileInfo info;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_not_empty_.wait(lock, [this]() {
                return writer_done_.load(std::memory_order_acquire) || !file_queue_.empty();
            });
            if (writer_done_.load(std::memory_order_acquire) && file_queue_.empty()) {
                break;
            }
            if (file_queue_.empty()) {
                continue;
            }
            info = file_queue_.front();
            file_queue_.pop();
            queue_not_full_.notify_one();
        }

        try {
            if (!add_compressed_file(info)) {
                std::lock_guard<std::recursive_mutex> lock(cout_mutex);
                std::cerr << "Failed to add file to ZIP archive: " << info.relative_path << "\n";
                remove_temp_file(info.temp_path, "failed ZIP entry");
                record_failure();
                continue;
            }

            remove_temp_file(info.temp_path, "after ZIP entry");
        } catch (const std::exception& e) {
            remove_temp_file(info.temp_path, "exception in ZIP writer");
            record_failure();
            std::lock_guard<std::recursive_mutex> lock(cout_mutex);
            std::cerr << "Exception adding file to ZIP archive: " << info.relative_path
                      << ": " << e.what() << "\n";
        }
    }
}

bool ZipWriter::add_compressed_file(const CompressedFileInfo& info) {
    std::lock_guard<std::mutex> lock(zip_mutex_);

    const std::string name = info.relative_path.string();
    if (volume_size_limit_ > 0 && current_volume_bytes_ > 0) {
        const uint64_t needed = estimate_entry_bytes(name, info.compressed_size);
        if (current_volume_bytes_ + needed > volume_size_limit_ && !rotate_volume()) {
            std::cerr << "Failed to rotate ZIP volume for: " << info.relative_path << "\n";
            return false;
        }
    }

    mz_zip_file file_info = {};
    file_info.version_madeby = MZ_VERSION_MADEBY;
    file_info.compression_method = MZ_COMPRESS_METHOD_STORE;
    file_info.filename = name.c_str();
    file_info.crc = info.crc32;
    file_info.compressed_size = static_cast<int64_t>(info.compressed_size);
    file_info.uncompressed_size = static_cast<int64_t>(info.uncompressed_size);
    file_info.modified_date = dos_to_unix_time(info.mod_date, info.mod_time);
    if (info.file_mode != 0) {
        const uint32_t src_attrib = static_cast<uint32_t>(info.file_mode);
        uint32_t dos_attrib = 0;
        if (mz_zip_attrib_convert(MZ_HOST_SYSTEM(file_info.version_madeby), src_attrib,
                                  MZ_HOST_SYSTEM_MSDOS, &dos_attrib) == MZ_OK) {
            file_info.external_fa = dos_attrib | (src_attrib << 16);
        } else {
            file_info.external_fa = src_attrib << 16;
        }
    }

    if (mz_zip_writer_entry_open(writer_, &file_info) != MZ_OK) {
        std::cerr << "Failed to open ZIP entry for: " << info.relative_path << "\n";
        return false;
    }

    std::ifstream in(info.temp_path, std::ios::binary);
    if (!in) {
        mz_zip_writer_entry_close(writer_);
        std::cerr << "Failed to open compressed file: " << info.temp_path << "\n";
        return false;
    }

    char buffer[8192];
    while (in) {
        in.read(buffer, sizeof(buffer));
        std::streamsize bytes_read = in.gcount();
        if (bytes_read <= 0) {
            break;
        }

        if (mz_zip_writer_entry_write(writer_, buffer, static_cast<int32_t>(bytes_read)) < 0) {
            mz_zip_writer_entry_close(writer_);
            std::cerr << "Failed to write ZIP entry data for: " << info.relative_path << "\n";
            return false;
        }
    }

    if (!in.eof()) {
        mz_zip_writer_entry_close(writer_);
        std::cerr << "Error reading compressed file: " << info.temp_path << "\n";
        return false;
    }

    if (mz_zip_writer_entry_close(writer_) != MZ_OK) {
        std::cerr << "Failed to close ZIP entry for: " << info.relative_path << "\n";
        return false;
    }

    finalized_compressed_size_ += info.compressed_size;
    current_volume_bytes_ = static_cast<uint64_t>(std::max<int64_t>(0, stream_.tell()));
    return true;
}

uint64_t ZipWriter::total_compressed_size() const {
    return finalized_compressed_size_;
}

void compress_from_stream(const fs::path& relative_path,
                          uint64_t expected_size,
                          uint16_t mod_time,
                          uint16_t mod_date,
                          int zstd_level,
                          mode_t file_mode,
                          CompressStreamReadFn read_fn,
                          ZipWriter& zip_writer) {
    if (expected_size == 0) {
        CompressedFileInfo info;
        info.relative_path = relative_path;
        info.mod_time = mod_time;
        info.mod_date = mod_date;
        info.crc32 = crc32(0L, Z_NULL, 0);
        info.compressed_size = 0;
        info.uncompressed_size = 0;
        info.file_mode = file_mode;
        {
            std::lock_guard<std::recursive_mutex> lock(cout_mutex);
            int fd = make_temp_file_fd("hpack_tmp_", info.temp_path);
            if (fd >= 0) {
                close(fd);
                ScopedCompressTemp temp_guard(info.temp_path);
                if (zip_writer.try_enqueue_compressed_file(info)) {
                    temp_guard.release();
                }
            } else {
                zip_writer.record_failure();
            }
        }
        return;
    }

    constexpr size_t CHUNK_SIZE = 1 << 20;
    std::vector<char> in_buf(CHUNK_SIZE);
    std::vector<char> out_buf(ZSTD_compressBound(CHUNK_SIZE));

    CompressedFileInfo info;
    info.file_mode = file_mode;

    int fd = -1;
    {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        temp_file_counter.fetch_add(1, std::memory_order_relaxed);
        fd = make_temp_file_fd("hpack_tmp_", info.temp_path);
        if (fd < 0) {
            std::cerr << "Failed to create temporary compression file: " << strerror(errno) << "\n";
            zip_writer.record_failure();
            return;
        }
    }
    ScopedCompressTemp temp_guard(info.temp_path);

    ZSTD_CStream* cstream = ZSTD_createCStream();
    if (cstream == nullptr || ZSTD_isError(ZSTD_initCStream(cstream, zstd_level))) {
        if (cstream) {
            ZSTD_freeCStream(cstream);
        }
        close(fd);
        zip_writer.record_failure();
        return;
    }

    uLong crc = crc32(0L, Z_NULL, 0);
    uint64_t compressed_size = 0;
    uint64_t uncompressed_size = 0;
    bool compression_error = false;

    while (uncompressed_size < expected_size && !compression_error) {
        const size_t want =
            static_cast<size_t>(std::min<uint64_t>(CHUNK_SIZE, expected_size - uncompressed_size));
        size_t got = 0;
        if (!read_fn(in_buf.data(), want, got)) {
            compression_error = true;
            break;
        }
        if (got == 0) {
            compression_error = true;
            break;
        }

        crc = crc32(crc, reinterpret_cast<const Bytef*>(in_buf.data()), got);
        uncompressed_size += got;
        zip_progress_bytes_done.fetch_add(static_cast<uint64_t>(got), std::memory_order_relaxed);

        size_t in_pos = 0;
        while (in_pos < got && !compression_error) {
            ZSTD_inBuffer input = {in_buf.data() + in_pos, got - in_pos, 0};
            while (input.pos < input.size && !compression_error) {
                ZSTD_outBuffer output = {out_buf.data(), out_buf.size(), 0};
                const size_t ret = ZSTD_compressStream(cstream, &output, &input);
                if (ZSTD_isError(ret)) {
                    compression_error = true;
                    break;
                }
                if (output.pos > 0) {
                    const ssize_t written = ::write(fd, out_buf.data(), output.pos);
                    if (written < 0 || static_cast<size_t>(written) != output.pos) {
                        compression_error = true;
                        break;
                    }
                    compressed_size += output.pos;
                }
            }
            in_pos = input.pos;
        }
    }

    if (!compression_error && uncompressed_size != expected_size) {
        compression_error = true;
    }

    if (!compression_error) {
        ZSTD_outBuffer output = {out_buf.data(), out_buf.size(), 0};
        size_t remaining = 0;
        do {
            output.pos = 0;
            remaining = ZSTD_endStream(cstream, &output);
            if (ZSTD_isError(remaining)) {
                compression_error = true;
                break;
            }
            if (output.pos > 0) {
                const ssize_t written = ::write(fd, out_buf.data(), output.pos);
                if (written < 0 || static_cast<size_t>(written) != output.pos) {
                    compression_error = true;
                    break;
                }
                compressed_size += output.pos;
            }
        } while (remaining != 0);
    }

    ZSTD_freeCStream(cstream);
    close(fd);

    if (compression_error) {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        std::cerr << "Stream compression failed for: " << relative_path << "\n";
        zip_writer.record_failure();
        return;
    }

    info.relative_path = relative_path;
    info.mod_time = mod_time;
    info.mod_date = mod_date;
    info.crc32 = crc;
    info.compressed_size = compressed_size;
    info.uncompressed_size = uncompressed_size;
    if (!zip_writer.try_enqueue_compressed_file(info)) {
        return;
    }
    temp_guard.release();

    total_uncompressed_bytes.fetch_add(uncompressed_size, std::memory_order_relaxed);
    total_compressed_bytes.fetch_add(compressed_size, std::memory_order_relaxed);
}

void compress_to_temp_file(const fs::path& src_path,
                           const fs::path& relative_path,
                           uint16_t mod_time,
                           uint16_t mod_date,
                           int zstd_level,
                           uint64_t min_size_threshold,
                           ZipWriter& zip_writer) {
    struct stat src_st{};
    const bool have_stat = (::stat(src_path.c_str(), &src_st) == 0);
    if (min_size_threshold > 0) {
        if (!have_stat) {
            std::lock_guard<std::recursive_mutex> lock(cout_mutex);
            std::cerr << "Skipping ZIP entry (cannot stat): " << src_path << "\n";
            zip_writer.record_failure();
            return;
        }
        if (static_cast<uint64_t>(src_st.st_size) < min_size_threshold) {
            return;
        }
    }

    constexpr size_t CHUNK_SIZE = 1 << 20;
    std::vector<char> in_buf(CHUNK_SIZE);
    std::vector<char> out_buf(ZSTD_compressBound(CHUNK_SIZE));

    CompressedFileInfo info;
    if (have_stat) {
        info.file_mode = src_st.st_mode;
    }

    int fd = -1;
    {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        temp_file_counter.fetch_add(1, std::memory_order_relaxed);
        fd = make_temp_file_fd("hpack_tmp_", info.temp_path);
        if (fd < 0) {
            std::cerr << "Failed to create temporary compression file: " << strerror(errno) << "\n";
            zip_writer.record_failure();
            return;
        }
    }
    ScopedCompressTemp temp_guard(info.temp_path);

    std::ifstream infile(src_path, std::ios::binary);
    if (!infile) {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        std::cerr << "Failed to open input file: " << src_path << " - " << strerror(errno) << "\n";
        close(fd);
        zip_writer.record_failure();
        return;
    }

    ZSTD_CStream* cstream = ZSTD_createCStream();
    if (cstream == nullptr) {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        std::cerr << "Failed to create ZSTD compression stream for file: " << src_path << "\n";
        close(fd);
        zip_writer.record_failure();
        return;
    }

    size_t init_result = ZSTD_initCStream(cstream, zstd_level);
    if (ZSTD_isError(init_result)) {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        std::cerr << "Failed to initialize ZSTD stream for file: " << src_path << "\n";
        std::cerr << "ZSTD error: " << ZSTD_getErrorName(init_result) << "\n";
        ZSTD_freeCStream(cstream);
        close(fd);
        zip_writer.record_failure();
        return;
    }

    uint64_t uncompressed_size = 0;
    uint64_t compressed_size = 0;
    uint32_t crc = crc32(0L, Z_NULL, 0);

    bool compression_error = false;
    std::string error_message;

    while (infile && !compression_error) {
        infile.read(in_buf.data(), CHUNK_SIZE);
        std::streamsize read_bytes = infile.gcount();
        if (read_bytes <= 0) {
            break;
        }
        uncompressed_size += read_bytes;
        zip_progress_bytes_done.fetch_add(static_cast<uint64_t>(read_bytes),
                                        std::memory_order_relaxed);

        ZSTD_inBuffer input = {in_buf.data(), static_cast<size_t>(read_bytes), 0};
        while (input.pos < input.size && !compression_error) {
            ZSTD_outBuffer output = {out_buf.data(), CHUNK_SIZE, 0};
            size_t ret = ZSTD_compressStream(cstream, &output, &input);
            if (ZSTD_isError(ret)) {
                compression_error = true;
                error_message = ZSTD_getErrorName(ret);
                break;
            }

            ssize_t written = ::write(fd, out_buf.data(), output.pos);
            if (written == -1 || static_cast<size_t>(written) != output.pos) {
                compression_error = true;
                error_message = std::string("Write error: ") + strerror(errno);
                break;
            }

            crc = crc32(crc, reinterpret_cast<const Bytef*>(out_buf.data()), output.pos);
            compressed_size += output.pos;
        }
    }

    if (!compression_error) {
        ZSTD_outBuffer output = {out_buf.data(), CHUNK_SIZE, 0};
        size_t remaining;
        do {
            output.pos = 0;
            remaining = ZSTD_endStream(cstream, &output);
            if (ZSTD_isError(remaining)) {
                compression_error = true;
                error_message = ZSTD_getErrorName(remaining);
                break;
            }

            ssize_t written = ::write(fd, out_buf.data(), output.pos);
            if (written == -1 || static_cast<size_t>(written) != output.pos) {
                compression_error = true;
                error_message = std::string("Write error: ") + strerror(errno);
                break;
            }

            crc = crc32(crc, reinterpret_cast<const Bytef*>(out_buf.data()), output.pos);
            compressed_size += output.pos;
        } while (remaining != 0);
    }

    ZSTD_freeCStream(cstream);
    close(fd);

    if (compression_error) {
        std::lock_guard<std::recursive_mutex> lock(cout_mutex);
        std::cerr << "Compression failed for file: " << src_path << "\n";
        std::cerr << "Error: " << error_message << "\n";
        zip_writer.record_failure();
        return;
    }

    info.relative_path = relative_path;
    info.mod_time = mod_time;
    info.mod_date = mod_date;
    info.crc32 = crc;
    info.compressed_size = compressed_size;
    info.uncompressed_size = uncompressed_size;

    if (!zip_writer.try_enqueue_compressed_file(info)) {
        return;
    }
    temp_guard.release();

    total_uncompressed_bytes.fetch_add(uncompressed_size, std::memory_order_relaxed);
    total_compressed_bytes.fetch_add(compressed_size, std::memory_order_relaxed);
}

#ifdef HAVE_S3_STORAGE
void compress_s3_object(const S3Location& source_root,
                        const std::string& relative_key,
                        uint64_t object_size,
                        uint16_t mod_time,
                        uint16_t mod_date,
                        int zstd_level,
                        ZipWriter& zip_writer) {
    const S3Location object_loc = s3_child_location(source_root, relative_key);
    uint64_t offset = 0;
    compress_from_stream(
        relative_key, object_size, mod_time, mod_date, zstd_level, 0644,
        [&](char* buf, size_t max_size, size_t& out_size) {
            if (offset >= object_size) {
                out_size = 0;
                return true;
            }
            const uint64_t remaining = object_size - offset;
            const int64_t chunk =
                static_cast<int64_t>(std::min<uint64_t>(max_size, remaining));
            std::string chunk_data;
            if (!s3_read_object_range(object_loc, static_cast<int64_t>(offset), chunk,
                                      chunk_data)) {
                return false;
            }
            if (static_cast<int64_t>(chunk_data.size()) != chunk) {
                return false;
            }
            std::memcpy(buf, chunk_data.data(), chunk_data.size());
            out_size = chunk_data.size();
            offset += chunk_data.size();
            return true;
        },
        zip_writer);
}
#endif

#ifdef HAVE_XRDCL_STORAGE
#include "xrdcl_list.hh"

void compress_xroot_file(const std::string& source_uri,
                         const std::string& relative_path,
                         uint64_t file_size,
                         uint16_t mod_time,
                         uint16_t mod_date,
                         int zstd_level,
                         ZipWriter& zip_writer) {
    const std::string file_url = xrdcl_child_url(source_uri, relative_path);
    uint64_t offset = 0;
    compress_from_stream(
        relative_path, file_size, mod_time, mod_date, zstd_level, 0644,
        [&](char* buf, size_t max_size, size_t& out_size) {
            if (offset >= file_size) {
                out_size = 0;
                return true;
            }
            const uint64_t remaining = file_size - offset;
            const uint32_t chunk =
                static_cast<uint32_t>(std::min<uint64_t>(max_size, remaining));
            std::string chunk_data;
            if (!xrdcl_read_range(file_url, offset, chunk, chunk_data)) {
                return false;
            }
            if (chunk_data.size() != chunk) {
                return false;
            }
            std::memcpy(buf, chunk_data.data(), chunk_data.size());
            out_size = chunk_data.size();
            offset += chunk_data.size();
            return true;
        },
        zip_writer);
}
#endif
