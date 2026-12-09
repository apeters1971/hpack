#include "zip_reader.hh"

#include "mz.h"
#include "mz_strm.h"
#include "mz_zip.h"
#include "mz_zip_rw.h"
#include "mz_os.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <system_error>
#include <unordered_set>
#include <vector>

extern std::recursive_mutex cout_mutex;

namespace {

constexpr size_t kZipBufferSize = 256 * 1024;

void apply_zip_entry_times(const fs::path& target_path, const mz_zip_file* info) {
    if (!info || info->modified_date <= 0) {
        return;
    }

    struct timespec times[2];
    times[0].tv_sec = static_cast<time_t>(info->modified_date);
    times[0].tv_nsec = 0;
    times[1] = times[0];
    if (utimensat(AT_FDCWD, target_path.c_str(), times, 0) != 0) {
        std::cerr << "Warning: failed to restore timestamps for " << target_path << "\n";
    }
}

mode_t resolve_zip_entry_mode(const mz_zip_file* info, mode_t fallback_mode) {
    if (info && info->external_fa != 0) {
        uint32_t posix_attrib = 0;
        if (mz_zip_attrib_convert(MZ_HOST_SYSTEM(info->version_madeby), info->external_fa,
                                  MZ_VERSION_MADEBY_HOST_SYSTEM, &posix_attrib) == MZ_OK &&
            posix_attrib != 0) {
            return static_cast<mode_t>(posix_attrib);
        }
        if ((info->external_fa >> 16) != 0) {
            return static_cast<mode_t>((info->external_fa >> 16) & 0xFFFF);
        }
    }

    if (fallback_mode != 0) {
        return fallback_mode;
    }
    return 0;
}

void apply_zip_entry_mode(const fs::path& target_path, const mz_zip_file* info, mode_t fallback_mode) {
    const mode_t mode = resolve_zip_entry_mode(info, fallback_mode);
    if (mode == 0) {
        return;
    }

    if (mz_os_set_file_attribs(target_path.c_str(), static_cast<uint32_t>(mode)) != MZ_OK) {
        std::cerr << "Warning: failed to restore mode for " << target_path << "\n";
    }
}

bool prepare_zip_output_file(const fs::path& target_path, const mz_zip_file* info,
                             mode_t* fallback_mode_out) {
    mode_t fallback_mode = 0;
    struct stat pre_stat{};
    if (stat(target_path.c_str(), &pre_stat) == 0) {
        fallback_mode = pre_stat.st_mode;
    }

    // Truncating an existing placeholder preserves its mode (often 000 from old
    // SquashFS images). Remove it so we can set mode from ZIP metadata afterward.
    std::error_code ec;
    fs::remove(target_path, ec);

    if (fallback_mode_out) {
        *fallback_mode_out = fallback_mode;
    }

    const mode_t create_mode = resolve_zip_entry_mode(info, fallback_mode);
    const mode_t open_mode = create_mode != 0 ? (create_mode & 07777) : 0666;
    const int fd = open(target_path.c_str(), O_WRONLY | O_CREAT | O_EXCL, open_mode);
    if (fd < 0) {
        return false;
    }
    close(fd);
    return true;
}

void apply_zip_entry_metadata(const fs::path& target_path, const mz_zip_file* info,
                              mode_t fallback_mode) {
    apply_zip_entry_times(target_path, info);
    apply_zip_entry_mode(target_path, info, fallback_mode);
}

bool write_open_zip_entry(void* reader, const mz_zip_file* info, const fs::path& target_path,
                          ZSTD_DStream* reuse_dstream) {
    mode_t fallback_mode = 0;
    struct stat pre_stat{};
    if (stat(target_path.c_str(), &pre_stat) == 0) {
        fallback_mode = pre_stat.st_mode;
    }

    std::error_code ec;
    fs::remove(target_path, ec);

    const mode_t create_mode = resolve_zip_entry_mode(info, fallback_mode);
    const mode_t open_mode = create_mode != 0 ? (create_mode & 07777) : 0666;
    const int out_fd = open(target_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, open_mode);
    if (out_fd < 0) {
        mz_zip_reader_entry_close(reader);
        return false;
    }

    const bool owns_dstream = (reuse_dstream == nullptr);
    ZSTD_DStream* dstream = reuse_dstream;
    if (owns_dstream) {
        dstream = ZSTD_createDStream();
        if (dstream == nullptr) {
            close(out_fd);
            mz_zip_reader_entry_close(reader);
            return false;
        }
        if (ZSTD_isError(ZSTD_initDStream(dstream))) {
            ZSTD_freeDStream(dstream);
            close(out_fd);
            mz_zip_reader_entry_close(reader);
            return false;
        }
    } else if (ZSTD_isError(ZSTD_initDStream(dstream))) {
        close(out_fd);
        mz_zip_reader_entry_close(reader);
        return false;
    }

    std::vector<char> in_buffer(kZipBufferSize);
    std::vector<char> out_buffer(ZSTD_DStreamOutSize());

    bool success = true;
    uint64_t total_read = 0;
    const uint64_t compressed_size = static_cast<uint64_t>(info->compressed_size);

    while (total_read < compressed_size) {
        int32_t to_read = static_cast<int32_t>(
            std::min<uint64_t>(kZipBufferSize, compressed_size - total_read));
        int32_t bytes_read = mz_zip_reader_entry_read(reader, in_buffer.data(), to_read);
        if (bytes_read <= 0) {
            success = false;
            break;
        }

        ZSTD_inBuffer input = {in_buffer.data(), static_cast<size_t>(bytes_read), 0};
        while (input.pos < input.size) {
            ZSTD_outBuffer output = {out_buffer.data(), out_buffer.size(), 0};
            size_t const ret = ZSTD_decompressStream(dstream, &output, &input);
            if (ZSTD_isError(ret)) {
                success = false;
                break;
            }
            if (output.pos > 0) {
                const char* write_ptr = out_buffer.data();
                size_t remaining = output.pos;
                while (remaining > 0) {
                    ssize_t written = write(out_fd, write_ptr, remaining);
                    if (written <= 0) {
                        success = false;
                        break;
                    }
                    write_ptr += written;
                    remaining -= static_cast<size_t>(written);
                }
                if (!success) {
                    break;
                }
            }
        }

        if (!success) {
            break;
        }
        total_read += static_cast<uint64_t>(bytes_read);
    }

    if (owns_dstream) {
        ZSTD_freeDStream(dstream);
    }
    close(out_fd);
    mz_zip_reader_entry_close(reader);
    if (success) {
        apply_zip_entry_metadata(target_path, info, fallback_mode);
    }
    return success;
}

bool hash_open_zip_entry(void* reader, const mz_zip_file* info, ZSTD_DStream* reuse_dstream,
                         ContentKey* out) {
    if (reader == nullptr || info == nullptr || out == nullptr) {
        return false;
    }

    const bool owns_dstream = (reuse_dstream == nullptr);
    ZSTD_DStream* dstream = reuse_dstream;
    if (owns_dstream) {
        dstream = ZSTD_createDStream();
        if (dstream == nullptr || ZSTD_isError(ZSTD_initDStream(dstream))) {
            if (dstream != nullptr) {
                ZSTD_freeDStream(dstream);
            }
            return false;
        }
    } else if (ZSTD_isError(ZSTD_initDStream(dstream))) {
        return false;
    }

    std::vector<char> in_buffer(kZipBufferSize);
    std::vector<char> out_buffer(ZSTD_DStreamOutSize());
    ContentHasher hasher;

    bool success = true;
    uint64_t total_read = 0;
    const uint64_t compressed_size = static_cast<uint64_t>(info->compressed_size);

    while (total_read < compressed_size) {
        const int32_t to_read = static_cast<int32_t>(
            std::min<uint64_t>(kZipBufferSize, compressed_size - total_read));
        const int32_t bytes_read = mz_zip_reader_entry_read(reader, in_buffer.data(), to_read);
        if (bytes_read <= 0) {
            success = false;
            break;
        }

        ZSTD_inBuffer input = {in_buffer.data(), static_cast<size_t>(bytes_read), 0};
        while (input.pos < input.size) {
            ZSTD_outBuffer output = {out_buffer.data(), out_buffer.size(), 0};
            const size_t ret = ZSTD_decompressStream(dstream, &output, &input);
            if (ZSTD_isError(ret)) {
                success = false;
                break;
            }
            if (output.pos > 0) {
                hasher.update(out_buffer.data(), output.pos);
            }
        }

        if (!success) {
            break;
        }
        total_read += static_cast<uint64_t>(bytes_read);
    }

    if (owns_dstream) {
        ZSTD_freeDStream(dstream);
    }

    if (!success) {
        return false;
    }

    *out = hasher.digest();
    return true;
}

}  // namespace

ZipReader::ZipReader(const fs::path& zip_path, StorageBackend backend)
    : zip_path_(zip_path),
      backend_(backend) {
    reader_ = mz_zip_reader_create();
    if (!reader_) {
        throw std::runtime_error("Failed to create ZIP reader");
    }

    if (!stream_.open(zip_path.string(), MZ_OPEN_MODE_READ, backend_)) {
        mz_zip_reader_delete(&reader_);
        throw std::runtime_error("Failed to open ZIP file: " + zip_path.string());
    }

    if (mz_zip_reader_open(reader_, stream_.handle()) != MZ_OK) {
        mz_zip_reader_delete(&reader_);
        throw std::runtime_error("Failed to open ZIP archive: " + zip_path.string());
    }

    if (mz_zip_reader_unzip_cd(reader_) != MZ_OK) {
        mz_zip_reader_delete(&reader_);
        throw std::runtime_error("Failed to read ZIP central directory: " + zip_path.string());
    }

    check_zip64_support();
}

ZipReader::~ZipReader() {
    if (reader_) {
        mz_zip_reader_close(reader_);
        mz_zip_reader_delete(&reader_);
    }
    stream_.close();
}

void ZipReader::check_zip64_support() const {
    std::lock_guard<std::mutex> lock(zip_mutex_);
    if (mz_zip_reader_goto_first_entry(reader_) != MZ_OK) {
        return;
    }

    do {
        mz_zip_file* info = nullptr;
        if (mz_zip_reader_entry_get_info(reader_, &info) != MZ_OK || !info) {
            continue;
        }
        if (info->zip64 || info->compressed_size > 0xFFFFFFFF ||
            info->uncompressed_size > 0xFFFFFFFF) {
            has_zip64_ = true;
            return;
        }
    } while (mz_zip_reader_goto_next_entry(reader_) == MZ_OK);
}

bool ZipReader::is_zip64() const {
    return has_zip64_;
}

bool ZipReader::extract_file(const std::string& file_path, const fs::path& target_path,
                             ZSTD_DStream* reuse_dstream) {
    std::lock_guard<std::mutex> lock(zip_mutex_);

    if (mz_zip_reader_locate_entry(reader_, file_path.c_str(), 0) != MZ_OK) {
        return false;
    }

    mz_zip_file* info = nullptr;
    if (mz_zip_reader_entry_get_info(reader_, &info) != MZ_OK || !info) {
        std::cerr << "Failed to get file stats for: " << file_path << std::endl;
        return false;
    }

    if (mz_zip_reader_entry_open(reader_) != MZ_OK) {
        std::cerr << "Failed to open file in ZIP: " << file_path << std::endl;
        return false;
    }

    fs::create_directories(target_path.parent_path());
    if (!write_open_zip_entry(reader_, info, target_path, reuse_dstream)) {
        std::cerr << "Failed to extract file: " << file_path << std::endl;
        return false;
    }
    return true;
}

size_t ZipReader::extract_matching(const std::unordered_set<std::string>& paths,
                                   const fs::path& target_dir,
                                   std::atomic<size_t>* done_counter) {
    if (paths.empty()) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(zip_mutex_);

    size_t extracted = 0;
    ZSTD_DStream* dstream = ZSTD_createDStream();
    if (dstream == nullptr || ZSTD_isError(ZSTD_initDStream(dstream))) {
        if (dstream != nullptr) {
            ZSTD_freeDStream(dstream);
        }
        std::cerr << "Failed to create ZSTD decompression stream\n";
        return 0;
    }

    if (mz_zip_reader_goto_first_entry(reader_) != MZ_OK) {
        ZSTD_freeDStream(dstream);
        return 0;
    }

    do {
        mz_zip_file* info = nullptr;
        if (mz_zip_reader_entry_get_info(reader_, &info) != MZ_OK || !info || !info->filename) {
            continue;
        }

        const std::string file_path = info->filename;
        if (paths.count(file_path) == 0) {
            continue;
        }

        const fs::path full_target_path = target_dir / file_path;
        if (mz_zip_reader_entry_open(reader_) != MZ_OK) {
            std::cerr << "Failed to open file in ZIP: " << file_path << std::endl;
            continue;
        }

        fs::create_directories(full_target_path.parent_path());
        if (!write_open_zip_entry(reader_, info, full_target_path, dstream)) {
            std::cerr << "Failed to extract file: " << file_path << std::endl;
            continue;
        }

        ++extracted;
        if (done_counter != nullptr) {
            done_counter->fetch_add(1, std::memory_order_relaxed);
        }
    } while (mz_zip_reader_goto_next_entry(reader_) == MZ_OK);

    ZSTD_freeDStream(dstream);
    return extracted;
}

std::vector<std::string> ZipReader::entry_names() const {
    std::lock_guard<std::mutex> lock(zip_mutex_);
    std::vector<std::string> names;
    if (mz_zip_reader_goto_first_entry(reader_) != MZ_OK) {
        return names;
    }

    do {
        mz_zip_file* info = nullptr;
        if (mz_zip_reader_entry_get_info(reader_, &info) != MZ_OK || !info || !info->filename) {
            continue;
        }
        names.emplace_back(info->filename);
    } while (mz_zip_reader_goto_next_entry(reader_) == MZ_OK);

    return names;
}

size_t ZipReader::file_count() const {
    std::lock_guard<std::mutex> lock(zip_mutex_);
    size_t count = 0;
    if (mz_zip_reader_goto_first_entry(reader_) != MZ_OK) {
        return 0;
    }
    do {
        ++count;
    } while (mz_zip_reader_goto_next_entry(reader_) == MZ_OK);
    return count;
}

bool ZipReader::file_exists(const std::string& file_path) const {
    std::lock_guard<std::mutex> lock(zip_mutex_);
    return mz_zip_reader_locate_entry(reader_, file_path.c_str(), 0) == MZ_OK;
}

uint64_t ZipReader::get_uncompressed_size(const std::string& file_path) const {
    std::lock_guard<std::mutex> lock(zip_mutex_);
    if (mz_zip_reader_locate_entry(reader_, file_path.c_str(), 0) != MZ_OK) {
        return 0;
    }
    mz_zip_file* info = nullptr;
    if (mz_zip_reader_entry_get_info(reader_, &info) != MZ_OK || !info) {
        return 0;
    }
    return static_cast<uint64_t>(info->uncompressed_size);
}

#ifdef HAVE_S3_STORAGE
bool ZipReader::extract_file_to_s3(const std::string& file_path, const S3Location& dest_prefix) {
    std::lock_guard<std::mutex> lock(zip_mutex_);
    if (mz_zip_reader_locate_entry(reader_, file_path.c_str(), 0) != MZ_OK) {
        return false;
    }

    mz_zip_file* info = nullptr;
    if (mz_zip_reader_entry_get_info(reader_, &info) != MZ_OK || !info) {
        return false;
    }

    if (mz_zip_reader_entry_open(reader_) != MZ_OK) {
        return false;
    }

    const S3Location dest = s3_child_location(dest_prefix, file_path);
    const uint64_t uncompressed_size = static_cast<uint64_t>(info->uncompressed_size);

    if (uncompressed_size == 0) {
        mz_zip_reader_entry_close(reader_);
        return s3_write_object(dest, std::string());
    }

    ZSTD_DStream* dstream = ZSTD_createDStream();
    if (!dstream || ZSTD_isError(ZSTD_initDStream(dstream))) {
        if (dstream) {
            ZSTD_freeDStream(dstream);
        }
        mz_zip_reader_entry_close(reader_);
        return false;
    }

    std::vector<char> in_buffer(BUFFER_SIZE);
    std::vector<char> out_buffer(ZSTD_DStreamOutSize());

    struct UploadState {
        ZSTD_DStream* dstream = nullptr;
        void* reader = nullptr;
        std::vector<char>* in_buffer = nullptr;
        std::vector<char>* out_buffer = nullptr;
        uint64_t compressed_remaining = 0;
        size_t out_pos = 0;
        size_t out_len = 0;
        bool input_done = false;
        bool error = false;
    } state;
    state.dstream = dstream;
    state.reader = reader_;
    state.in_buffer = &in_buffer;
    state.out_buffer = &out_buffer;
    state.compressed_remaining = static_cast<uint64_t>(info->compressed_size);

    UploadState* ctx = &state;
    S3StreamReadFn stream_read = [ctx](char* buffer, size_t capacity) -> size_t {
        size_t written = 0;
        while (written < capacity && !ctx->error) {
            if (ctx->out_pos < ctx->out_len) {
                const size_t n = std::min(capacity - written, ctx->out_len - ctx->out_pos);
                std::memcpy(buffer + written, ctx->out_buffer->data() + ctx->out_pos, n);
                ctx->out_pos += n;
                written += n;
                continue;
            }

            if (ctx->input_done) {
                break;
            }

            if (ctx->compressed_remaining == 0) {
                ctx->input_done = true;
                break;
            }

            const int32_t to_read = static_cast<int32_t>(
                std::min<uint64_t>(BUFFER_SIZE, ctx->compressed_remaining));
            const int32_t bytes_read =
                mz_zip_reader_entry_read(ctx->reader, ctx->in_buffer->data(), to_read);
            if (bytes_read <= 0) {
                ctx->error = true;
                break;
            }
            ctx->compressed_remaining -= static_cast<uint64_t>(bytes_read);

            ZSTD_inBuffer input = {ctx->in_buffer->data(), static_cast<size_t>(bytes_read), 0};
            while (input.pos < input.size && !ctx->error) {
                ZSTD_outBuffer output = {ctx->out_buffer->data(), ctx->out_buffer->size(), 0};
                const size_t ret = ZSTD_decompressStream(ctx->dstream, &output, &input);
                if (ZSTD_isError(ret)) {
                    ctx->error = true;
                    break;
                }
                ctx->out_pos = 0;
                ctx->out_len = output.pos;
                if (ctx->out_len > 0) {
                    break;
                }
                if (ret == 0) {
                    ctx->input_done = true;
                    break;
                }
            }
        }
        return written;
    };

    const bool ok = s3_upload_stream(dest, uncompressed_size, stream_read);
    ZSTD_freeDStream(dstream);
    mz_zip_reader_entry_close(reader_);
    return ok && !state.error;
}
#endif

bool ZipReader::hash_entry_content(const std::string& file_path, ContentKey* out) const {
    if (out == nullptr) {
        return false;
    }

    std::lock_guard<std::mutex> lock(zip_mutex_);
    if (mz_zip_reader_locate_entry(reader_, file_path.c_str(), 0) != MZ_OK) {
        return false;
    }

    mz_zip_file* info = nullptr;
    if (mz_zip_reader_entry_get_info(reader_, &info) != MZ_OK || !info) {
        return false;
    }

    if (mz_zip_reader_entry_open(reader_) != MZ_OK) {
        return false;
    }

    ContentKey key;
    const bool success = hash_open_zip_entry(reader_, info, nullptr, &key);
    mz_zip_reader_entry_close(reader_);
    if (!success) {
        return false;
    }

    *out = key;
    return true;
}

size_t ZipReader::hash_matching_entries(const std::unordered_set<std::string>& paths,
                                        const ZipEntryHashCallback& callback) const {
    if (paths.empty()) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(zip_mutex_);

    ZSTD_DStream* dstream = ZSTD_createDStream();
    if (dstream == nullptr || ZSTD_isError(ZSTD_initDStream(dstream))) {
        if (dstream != nullptr) {
            ZSTD_freeDStream(dstream);
        }
        return 0;
    }

    if (mz_zip_reader_goto_first_entry(reader_) != MZ_OK) {
        ZSTD_freeDStream(dstream);
        return 0;
    }

    size_t hashed = 0;
    do {
        mz_zip_file* info = nullptr;
        if (mz_zip_reader_entry_get_info(reader_, &info) != MZ_OK || !info || !info->filename) {
            continue;
        }

        const std::string file_path = info->filename;
        if (paths.count(file_path) == 0) {
            continue;
        }

        if (mz_zip_reader_entry_open(reader_) != MZ_OK) {
            std::cerr << "Failed to open file in ZIP: " << file_path << std::endl;
            continue;
        }

        ContentKey key;
        if (!hash_open_zip_entry(reader_, info, dstream, &key)) {
            mz_zip_reader_entry_close(reader_);
            std::cerr << "Failed to hash ZIP entry: " << file_path << std::endl;
            continue;
        }
        mz_zip_reader_entry_close(reader_);

        if (!callback(file_path, key)) {
            ZSTD_freeDStream(dstream);
            return hashed;
        }
        ++hashed;
    } while (mz_zip_reader_goto_next_entry(reader_) == MZ_OK);

    ZSTD_freeDStream(dstream);
    return hashed;
}

std::set<std::string> ZipReader::load_extract_list(const fs::path& list_path) const {
    std::set<std::string> extract_list;
    std::ifstream list_file(list_path);
    if (!list_file) {
        throw std::runtime_error("Failed to open extract list file: " + list_path.string());
    }

    std::string line;
    while (std::getline(list_file, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::replace(line.begin(), line.end(), '\\', '/');
        while (!line.empty() && line.back() == '/') {
            line.pop_back();
        }
        if (!line.empty()) {
            extract_list.insert(line);
        }
    }
    return extract_list;
}

bool ZipReader::should_extract(const std::string& file_path,
                               const std::set<std::string>& extract_list) const {
    std::string normalized_path = file_path;
    std::replace(normalized_path.begin(), normalized_path.end(), '\\', '/');
    while (!normalized_path.empty() && normalized_path.back() == '/') {
        normalized_path.pop_back();
    }

    if (extract_list.count(normalized_path) > 0) {
        return true;
    }

    for (const auto& entry : extract_list) {
        if (entry.back() != '/') {
            continue;
        }
        if (normalized_path.length() >= entry.length() &&
            normalized_path.substr(0, entry.length()) == entry) {
            return true;
        }
    }
    return false;
}

bool ZipReader::extract_from_list(const fs::path& extract_list_path,
                                  const fs::path& target_dir) {
    std::lock_guard<std::mutex> lock(zip_mutex_);

    auto extract_list = load_extract_list(extract_list_path);
    if (extract_list.empty()) {
        std::cerr << "Warning: Extract list is empty" << std::endl;
        return true;
    }

    bool all_success = true;
    if (mz_zip_reader_goto_first_entry(reader_) != MZ_OK) {
        return true;
    }

    do {
        mz_zip_file* info = nullptr;
        if (mz_zip_reader_entry_get_info(reader_, &info) != MZ_OK || !info || !info->filename) {
            continue;
        }

        std::string file_path = info->filename;
        if (!should_extract(file_path, extract_list)) {
            continue;
        }

        fs::path full_target_path = target_dir / file_path;
        if (mz_zip_reader_entry_open(reader_) != MZ_OK) {
            std::cerr << "Failed to open file in ZIP: " << file_path << std::endl;
            all_success = false;
            continue;
        }

        fs::create_directories(full_target_path.parent_path());

        mode_t fallback_mode = 0;
        if (!prepare_zip_output_file(full_target_path, info, &fallback_mode)) {
            mz_zip_reader_entry_close(reader_);
            all_success = false;
            continue;
        }

        std::vector<char> in_buffer(BUFFER_SIZE);
        std::vector<char> out_buffer(ZSTD_DStreamOutSize());
        std::ofstream outfile(full_target_path, std::ios::binary | std::ios::trunc);
        if (!outfile) {
            mz_zip_reader_entry_close(reader_);
            all_success = false;
            continue;
        }

        ZSTD_DStream* dstream = ZSTD_createDStream();
        if (!dstream || ZSTD_isError(ZSTD_initDStream(dstream))) {
            mz_zip_reader_entry_close(reader_);
            if (dstream) {
                ZSTD_freeDStream(dstream);
            }
            all_success = false;
            continue;
        }

        bool success = true;
        uint64_t total_read = 0;
        const uint64_t compressed_size = static_cast<uint64_t>(info->compressed_size);
        while (total_read < compressed_size) {
            int32_t to_read = static_cast<int32_t>(
                std::min<uint64_t>(BUFFER_SIZE, compressed_size - total_read));
            int32_t bytes_read = mz_zip_reader_entry_read(reader_, in_buffer.data(), to_read);
            if (bytes_read <= 0) {
                success = false;
                break;
            }

            ZSTD_inBuffer input = {in_buffer.data(), static_cast<size_t>(bytes_read), 0};
            while (input.pos < input.size) {
                ZSTD_outBuffer output = {out_buffer.data(), out_buffer.size(), 0};
                size_t const ret = ZSTD_decompressStream(dstream, &output, &input);
                if (ZSTD_isError(ret)) {
                    success = false;
                    break;
                }
                if (output.pos > 0) {
                    outfile.write(out_buffer.data(), static_cast<std::streamsize>(output.pos));
                    if (!outfile) {
                        success = false;
                        break;
                    }
                }
            }
            if (!success) {
                break;
            }
            total_read += static_cast<uint64_t>(bytes_read);
        }

        ZSTD_freeDStream(dstream);
        outfile.close();
        mz_zip_reader_entry_close(reader_);

        if (!success) {
            std::cerr << "Failed to extract file: " << file_path << std::endl;
            all_success = false;
        } else {
            apply_zip_entry_metadata(full_target_path, info, fallback_mode);
        }
    } while (mz_zip_reader_goto_next_entry(reader_) == MZ_OK);

    return all_success;
}
