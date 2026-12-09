#include "storage_sync.hh"
#include "capsule_format.hh"
#include "storage_io.hh"
#include "zip_volumes.hh"

#include <fstream>
#include <iostream>

bool storage_publish_files(const ArchiveLocation& remote,
                             const fs::path& local_dir,
                             const std::vector<std::string>& filenames) {
    if (remote.backend == StorageBackend::Posix) {
        return true;
    }

    for (const auto& name : filenames) {
        const fs::path local_path = local_dir / name;
        if (!fs::exists(local_path)) {
            continue;
        }
        std::ifstream in(local_path, std::ios::binary);
        if (!in) {
            std::cerr << "Failed to read local artifact for upload: " << local_path << "\n";
            return false;
        }
        std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (!storage_write_text(remote.file_path(name), remote.backend, data)) {
            std::cerr << "Failed to upload artifact: " << name << "\n";
            return false;
        }
    }
    return true;
}

bool storage_fetch_file(const ArchiveLocation& remote,
                        const std::string& filename,
                        const fs::path& local_path) {
    if (remote.backend == StorageBackend::Posix) {
        return fs::exists(local_path);
    }

    std::string data;
    if (!storage_read_text(remote.file_path(filename), remote.backend, data)) {
        return false;
    }

    std::error_code ec;
    fs::create_directories(local_path.parent_path(), ec);
    std::ofstream out(local_path, std::ios::binary);
    if (!out) {
        return false;
    }
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

bool storage_fetch_staged_artifacts(const ArchiveLocation& remote, const fs::path& local_dir) {
    if (remote.backend == StorageBackend::Posix) {
        return fs::exists(local_dir);
    }

    std::error_code ec;
    fs::create_directories(local_dir, ec);

    const bool capsule =
        storage_exists(remote.file_path(capsule::kManifestJson), remote.backend);
    for (const auto& name : capsule::staged_metadata_names(
             capsule ? capsule::Layout::Capsule : capsule::Layout::Legacy)) {
        if (!storage_exists(remote.file_path(name), remote.backend)) {
            continue;
        }
        if (!storage_fetch_file(remote, name, local_dir / name)) {
            std::cerr << "Failed to fetch remote artifact: " << name << "\n";
            return false;
        }
    }
    return true;
}

bool archive_storage_exists(const ArchiveLocation& metadata_loc,
                            const ArchiveLocation* zip_loc) {
    const ArchiveLocation& zip = zip_loc ? *zip_loc : metadata_loc;

    auto metadata_has_sqsh = [&]() {
        if (metadata_loc.backend == StorageBackend::Posix) {
            const fs::path dir = metadata_loc.dir_path();
            return fs::exists(dir / capsule::kLegacySqsh) ||
                   fs::exists(dir / capsule::kNamespaceSqsh);
        }
        return storage_exists(metadata_loc.file_path(capsule::kLegacySqsh),
                              metadata_loc.backend) ||
               storage_exists(metadata_loc.file_path(capsule::kNamespaceSqsh),
                              metadata_loc.backend);
    };

    if (metadata_has_sqsh()) {
        return true;
    }
    return zip_archive_exists(zip.dir_path(), zip.backend);
}
