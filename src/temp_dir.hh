#pragma once

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
#include <unistd.h>

namespace fs = std::filesystem;

inline fs::path hpack_temp_root_uncached() {
    if (const char* env = std::getenv("HPACK_TMPDIR")) {
        if (env[0] != '\0') {
            return fs::path(env);
        }
    }
    return fs::temp_directory_path();
}

inline const fs::path& hpack_temp_root_cached() {
    static const fs::path root = [] {
        std::error_code ec;
        fs::path path = hpack_temp_root_uncached();
        if (!path.is_absolute()) {
            path = fs::absolute(path, ec);
        }
        fs::create_directories(path, ec);
        return path;
    }();
    return root;
}

inline const fs::path& hpack_temp_root() {
    return hpack_temp_root_cached();
}

inline fs::path make_temp_directory(const std::string& name_prefix) {
    const fs::path& root = hpack_temp_root_cached();

    std::string tmpl = (root / (name_prefix + "XXXXXX")).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char* created = mkdtemp(buf.data());
    if (created == nullptr) {
        return {};
    }
    return fs::path(created);
}

inline int make_temp_file_fd(const std::string& name_prefix, fs::path& path_out) {
    const fs::path& root = hpack_temp_root_cached();

    std::string tmpl = (root / (name_prefix + "XXXXXX")).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    const int fd = mkstemp(buf.data());
    if (fd < 0) {
        path_out.clear();
        return -1;
    }
    path_out = fs::absolute(fs::path(buf.data()));
    return fd;
}

inline void remove_temp_file(const fs::path& path, const char* context = nullptr) {
    if (path.empty()) {
        return;
    }
    std::error_code ec;
    fs::path abs_path = path;
    if (!abs_path.is_absolute()) {
        abs_path = fs::absolute(abs_path, ec);
    }
    fs::remove(abs_path, ec);
    if (fs::exists(abs_path, ec)) {
        std::cerr << "Failed to remove temp file " << abs_path;
        if (context != nullptr) {
            std::cerr << " (" << context << ")";
        }
        if (ec) {
            std::cerr << ": " << ec.message();
        }
        std::cerr << "\n";
    }
}

inline void remove_temp_directory(const fs::path& dir) {
    if (dir.empty()) {
        return;
    }
    std::error_code ec;
    fs::path abs_dir = dir;
    if (!abs_dir.is_absolute()) {
        abs_dir = fs::absolute(abs_dir, ec);
    }
    fs::remove_all(abs_dir, ec);
    if (fs::exists(abs_dir, ec)) {
        std::cerr << "Failed to remove temp directory " << abs_dir;
        if (ec) {
            std::cerr << ": " << ec.message();
        }
        std::cerr << "\n";
    }
}

class ScopedTempDirectory {
public:
    ScopedTempDirectory() = default;

    explicit ScopedTempDirectory(const std::string& name_prefix) {
        path_ = make_temp_directory(name_prefix);
    }

    ScopedTempDirectory(ScopedTempDirectory&& other) noexcept
        : path_(std::exchange(other.path_, {})) {}

    ScopedTempDirectory& operator=(ScopedTempDirectory&& other) noexcept {
        if (this != &other) {
            remove_temp_directory(path_);
            path_ = std::exchange(other.path_, {});
        }
        return *this;
    }

    ScopedTempDirectory(const ScopedTempDirectory&) = delete;
    ScopedTempDirectory& operator=(const ScopedTempDirectory&) = delete;

    ~ScopedTempDirectory() { remove_temp_directory(path_); }

    [[nodiscard]] bool valid() const { return !path_.empty(); }
    [[nodiscard]] const fs::path& path() const { return path_; }

    fs::path release() { return std::exchange(path_, {}); }

private:
    fs::path path_;
};
