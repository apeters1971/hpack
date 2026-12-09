#pragma once

#include <filesystem>
#include <memory>
#include <string>

namespace fs = std::filesystem;

// Local package file or HTTP(S) download materialized to a temp path for libarchive.
class PackageArchiveSource {
public:
    virtual ~PackageArchiveSource() = default;

    virtual const fs::path& path() const = 0;

    static std::unique_ptr<PackageArchiveSource> open(const std::string& uri, std::string* error);
};

// Extract a local tar/tar.gz/… archive into dest_dir using the system tar(1) command.
bool extract_tar_archive(const fs::path& archive_path, const fs::path& dest_dir,
                         std::string* error = nullptr);

// Stream an HTTP(S) tar archive directly into tar(1) without a temporary download file.
bool extract_tar_from_http(const std::string& uri, const fs::path& dest_dir,
                           std::string* error = nullptr);
