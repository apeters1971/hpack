#include "zip_volumes.hh"
#include "capsule_format.hh"
#include "storage_io.hh"
#include "zip_reader.hh"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_set>

namespace fs = std::filesystem;

namespace {

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string join_dir_file(const std::string& dir, const std::string& file) {
    if (dir.empty()) {
        return file;
    }
    if (dir.back() == '/') {
        return dir + file;
    }
    return dir + "/" + file;
}

}  // namespace

bool parse_byte_size(const std::string& arg, uint64_t& out) {
    if (arg.empty()) {
        return false;
    }

    size_t pos = 0;
    while (pos < arg.size() &&
           std::isdigit(static_cast<unsigned char>(arg[pos]))) {
        ++pos;
    }

    if (pos == 0) {
        return false;
    }

    uint64_t value = 0;
    try {
        value = std::stoull(arg.substr(0, pos));
    } catch (...) {
        return false;
    }

    uint64_t multiplier = 1;
    if (pos < arg.size()) {
        char suffix = static_cast<char>(
            std::toupper(static_cast<unsigned char>(arg[pos])));
        switch (suffix) {
        case 'K': multiplier = 1024ULL; break;
        case 'M': multiplier = 1024ULL * 1024; break;
        case 'G': multiplier = 1024ULL * 1024 * 1024; break;
        case 'T': multiplier = 1024ULL * 1024 * 1024 * 1024; break;
        default: return false;
        }
        if (pos + 1 != arg.size()) {
            return false;
        }
    } else if (pos != arg.size()) {
        return false;
    }

    if (multiplier != 1 && value > UINT64_MAX / multiplier) {
        return false;
    }

    out = value * multiplier;
    return true;
}

bool zip_archive_exists(const std::string& archive_dir, StorageBackend backend) {
    if (!capsule::discover_payload_paths(archive_dir, backend).empty()) {
        return true;
    }
    if (storage_exists(join_dir_file(archive_dir, "archive.zip.manifest"), backend)) {
        return true;
    }
    if (storage_exists(join_dir_file(archive_dir, "archive.zip"), backend)) {
        return true;
    }
    return storage_exists(join_dir_file(archive_dir, "archive.0.zip"), backend);
}

std::vector<std::string> discover_zip_volumes(const std::string& archive_dir,
                                              StorageBackend backend) {
    if (auto capsule_volumes = capsule::discover_payload_paths(archive_dir, backend);
        !capsule_volumes.empty()) {
        return capsule_volumes;
    }

    const std::string manifest = join_dir_file(archive_dir, "archive.zip.manifest");
    if (storage_exists(manifest, backend)) {
        std::string content;
        if (!storage_read_text(manifest, backend, content)) {
            throw std::runtime_error("Failed to open ZIP manifest: " + manifest);
        }

        std::vector<std::string> volumes;
        std::istringstream in(content);
        std::string line;
        while (std::getline(in, line)) {
            line = trim(line);
            if (line.empty() || line[0] == '#') {
                continue;
            }
            if (line.rfind("volume_size_limit=", 0) == 0) {
                continue;
            }
            volumes.push_back(join_dir_file(archive_dir, line));
        }

        if (volumes.empty()) {
            throw std::runtime_error("ZIP manifest contains no volumes: " + manifest);
        }
        return volumes;
    }

    const std::string single = join_dir_file(archive_dir, "archive.zip");
    if (storage_exists(single, backend)) {
        return {single};
    }

    const std::string vol0 = join_dir_file(archive_dir, "archive.0.zip");
    if (storage_exists(vol0, backend)) {
        std::vector<std::string> volumes;
        for (uint32_t i = 0;; ++i) {
            const std::string vol =
                join_dir_file(archive_dir, "archive." + std::to_string(i) + ".zip");
            if (!storage_exists(vol, backend)) {
                break;
            }
            volumes.push_back(vol);
        }
        if (!volumes.empty()) {
            return volumes;
        }
    }

    throw std::runtime_error("No ZIP archive found in " + archive_dir);
}

ZipVolumeSet::ZipVolumeSet(const std::string& archive_dir, StorageBackend backend)
    : ZipVolumeSet(discover_zip_volumes(archive_dir, backend), backend, true) {}

ZipVolumeSet::ZipVolumeSet(std::vector<std::string> volume_paths, StorageBackend backend,
                           bool build_index)
    : volume_paths_(std::move(volume_paths)),
      backend_(backend) {
    readers_.reserve(volume_paths_.size());
    for (const auto& volume : volume_paths_) {
        readers_.push_back(std::make_unique<ZipReader>(volume, backend_));
    }
    if (build_index) {
        build_file_index();
    }
}

ZipVolumeSet::ZipVolumeSet(const ArchiveLocation& location)
    : ZipVolumeSet(location.dir_path(), location.backend) {}

std::unique_ptr<ZipVolumeSet> ZipVolumeSet::from_paths(std::vector<std::string> volume_paths,
                                                       StorageBackend backend) {
    return std::unique_ptr<ZipVolumeSet>(
        new ZipVolumeSet(std::move(volume_paths), backend, true));
}

ZipVolumeSet::~ZipVolumeSet() = default;

void ZipVolumeSet::build_file_index() {
    file_index_.clear();
    for (size_t i = 0; i < readers_.size(); ++i) {
        for (const auto& name : readers_[i]->entry_names()) {
            file_index_.emplace(name, i);
        }
    }
}

std::unique_ptr<ZipVolumeSet> ZipVolumeSet::clone() const {
    auto copy = std::unique_ptr<ZipVolumeSet>(
        new ZipVolumeSet(volume_paths_, backend_, false));
    copy->file_index_ = file_index_;
    return copy;
}

std::optional<size_t> ZipVolumeSet::volume_index(const std::string& file_path) const {
    const auto it = file_index_.find(file_path);
    if (it == file_index_.end()) {
        return std::nullopt;
    }
    return it->second;
}

const ZipReader* ZipVolumeSet::reader_for(const std::string& file_path) const {
    const auto idx = volume_index(file_path);
    if (!idx) {
        return nullptr;
    }
    return readers_[*idx].get();
}

bool ZipVolumeSet::file_exists(const std::string& file_path) const {
    return volume_index(file_path).has_value();
}

bool ZipVolumeSet::extract_on_volume(size_t volume_idx, const std::string& file_path,
                                    const fs::path& target_path, ZSTD_DStream* dstream) {
    if (volume_idx >= readers_.size()) {
        return false;
    }
    return readers_[volume_idx]->extract_file(file_path, target_path, dstream);
}

bool ZipVolumeSet::extract_file(const std::string& file_path,
                                const fs::path& target_path) {
    const auto idx = volume_index(file_path);
    if (!idx) {
        return false;
    }
    return extract_on_volume(*idx, file_path, target_path);
}

#ifdef HAVE_S3_STORAGE
bool ZipVolumeSet::extract_file_to_s3(const std::string& file_path,
                                      const S3Location& dest_prefix) {
    const auto idx = volume_index(file_path);
    if (!idx) {
        return false;
    }
    return readers_[*idx]->extract_file_to_s3(file_path, dest_prefix);
}
#endif

bool ZipVolumeSet::extract_from_list(const fs::path& extract_list_path,
                                     const fs::path& target_dir) {
    bool ok = true;
    for (auto& reader : readers_) {
        if (!reader->extract_from_list(extract_list_path, target_dir)) {
            ok = false;
        }
    }
    return ok;
}

uint64_t ZipVolumeSet::get_uncompressed_size(const std::string& file_path) const {
    const ZipReader* reader = reader_for(file_path);
    if (!reader) {
        return 0;
    }
    return reader->get_uncompressed_size(file_path);
}

std::vector<std::string> ZipVolumeSet::entry_names() const {
    std::vector<std::string> names;
    names.reserve(file_index_.size());
    for (const auto& [name, _] : file_index_) {
        names.push_back(name);
    }
    return names;
}

size_t ZipVolumeSet::entry_count() const {
    return file_index_.size();
}

bool ZipVolumeSet::hash_entry_content(const std::string& file_path, ContentKey* out) const {
    const ZipReader* reader = reader_for(file_path);
    if (!reader) {
        return false;
    }
    return reader->hash_entry_content(file_path, out);
}

size_t ZipVolumeSet::hash_all_entries_parallel(const ZipEntryHashCallback& callback,
                                               unsigned jobs) const {
    if (file_index_.empty()) {
        return 0;
    }

    std::vector<std::unordered_set<std::string>> by_volume(readers_.size());
    for (const auto& [name, volume_idx] : file_index_) {
        by_volume[volume_idx].insert(name);
    }

    std::vector<size_t> active_volumes;
    active_volumes.reserve(readers_.size());
    for (size_t i = 0; i < by_volume.size(); ++i) {
        if (!by_volume[i].empty()) {
            active_volumes.push_back(i);
        }
    }
    if (active_volumes.empty()) {
        return 0;
    }

    if (jobs == 0) {
        jobs = 1;
    }
    const unsigned worker_count =
        std::min<unsigned>(jobs, static_cast<unsigned>(active_volumes.size()));

    std::atomic<size_t> next_volume{0};
    std::atomic<size_t> total_hashed{0};
    std::vector<std::thread> workers;
    workers.reserve(worker_count);

    for (unsigned i = 0; i < worker_count; ++i) {
        workers.emplace_back([&]() {
            while (true) {
                const size_t task = next_volume.fetch_add(1, std::memory_order_relaxed);
                if (task >= active_volumes.size()) {
                    break;
                }

                const size_t volume_idx = active_volumes[task];
                const size_t hashed = readers_[volume_idx]->hash_matching_entries(
                    by_volume[volume_idx], callback);
                total_hashed.fetch_add(hashed, std::memory_order_relaxed);
            }
        });
    }

    for (auto& worker : workers) {
        worker.join();
    }

    return total_hashed.load();
}

bool ZipVolumeSet::extract_matching(const std::unordered_set<std::string>& paths,
                                    const fs::path& target_dir,
                                    std::atomic<size_t>* done_counter) {
    if (paths.empty()) {
        return true;
    }

    std::vector<std::unordered_set<std::string>> by_volume(readers_.size());
    for (const auto& path : paths) {
        const auto idx = volume_index(path);
        if (!idx) {
            return false;
        }
        by_volume[*idx].insert(path);
    }

    std::vector<std::thread> workers;
    std::atomic<bool> ok{true};
    for (size_t volume_idx = 0; volume_idx < readers_.size(); ++volume_idx) {
        if (by_volume[volume_idx].empty()) {
            continue;
        }
        workers.emplace_back([this, volume_idx, &by_volume, &target_dir, done_counter, &ok]() {
            const size_t extracted = readers_[volume_idx]->extract_matching(
                by_volume[volume_idx], target_dir, done_counter);
            if (extracted != by_volume[volume_idx].size()) {
                ok = false;
            }
        });
    }

    for (auto& worker : workers) {
        worker.join();
    }
    return ok;
}
