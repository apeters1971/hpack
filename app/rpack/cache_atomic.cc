#include "cache_atomic.hh"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <random>
#include <sstream>
#include <system_error>

namespace {

bool is_exists_error(const std::error_code& ec) {
    return ec == std::errc::file_exists || ec.value() == EEXIST;
}

}  // namespace

CacheFileLock::CacheFileLock(const fs::path& lock_path, bool block) {
    std::error_code ec;
    fs::create_directories(lock_path.parent_path(), ec);

    fd_ = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (fd_ < 0) {
        return;
    }

    const int op = block ? LOCK_EX : LOCK_EX | LOCK_NB;
    locked_ = (::flock(fd_, op) == 0);
}

CacheFileLock::~CacheFileLock() {
    if (locked_) {
        ::flock(fd_, LOCK_UN);
    }
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

fs::path unique_temp_path(const fs::path& final_path) {
    static thread_local std::mt19937 rng{std::random_device{}()};
    std::uniform_int_distribution<uint32_t> dist;

    std::ostringstream oss;
    oss << final_path.string() << ".tmp." << ::getpid() << '.' << dist(rng);
    return fs::path(oss.str());
}

void fsync_parent_path(const fs::path& file_path) {
    const fs::path dir = file_path.has_parent_path() ? file_path.parent_path() : file_path;
    const int dir_fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dir_fd >= 0) {
        ::fsync(dir_fd);
        ::close(dir_fd);
    }

    const int fd = ::open(file_path.c_str(), O_RDONLY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
}

bool atomic_publish_file(const fs::path& temp_path, const fs::path& final_path) {
    std::error_code ec;
    fs::rename(temp_path, final_path, ec);
    if (!ec) {
        return true;
    }
    if (is_exists_error(ec)) {
        std::error_code rm_ec;
        fs::remove(temp_path, rm_ec);
        return fs::exists(final_path, rm_ec) && !rm_ec;
    }
    fs::remove(temp_path, ec);
    return false;
}

bool atomic_write_text(const fs::path& final_path, const std::string& content) {
    std::error_code ec;
    fs::create_directories(final_path.parent_path(), ec);

    const fs::path temp_path = unique_temp_path(final_path);
    {
        const int fd = ::open(temp_path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_TRUNC, 0644);
        if (fd < 0) {
            return false;
        }
        const ssize_t written = ::write(fd, content.data(), content.size());
        if (written < 0 || static_cast<size_t>(written) != content.size()) {
            ::close(fd);
            fs::remove(temp_path, ec);
            return false;
        }
        ::fsync(fd);
        ::close(fd);
    }
    fsync_parent_path(temp_path);
    return atomic_publish_file(temp_path, final_path);
}
