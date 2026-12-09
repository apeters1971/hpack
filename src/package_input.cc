#include "package_input.hh"
#include "package_source.hh"
#include "temp_dir.hh"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <csignal>
#include <cctype>
#include <filesystem>
#include <iostream>
#include <mutex>

#ifdef HAVE_LIBCURL
#include <curl/curl.h>
#endif

namespace fs = std::filesystem;

namespace {

bool ends_with_ci(const std::string& value, const std::string& suffix) {
    if (value.size() < suffix.size()) {
        return false;
    }
    const size_t start = value.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(value[start + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

enum class TarStreamFilter { None, Gzip, Bzip2, Xz };

TarStreamFilter tar_stream_filter_from_uri(const std::string& uri) {
    std::string path = uri;
    const auto query = path.find('?');
    if (query != std::string::npos) {
        path.erase(query);
    }
    if (ends_with_ci(path, ".tar.gz") || ends_with_ci(path, ".tgz")) {
        return TarStreamFilter::Gzip;
    }
    if (ends_with_ci(path, ".tar.bz2") || ends_with_ci(path, ".tbz")) {
        return TarStreamFilter::Bzip2;
    }
    if (ends_with_ci(path, ".tar.xz") || ends_with_ci(path, ".txz")) {
        return TarStreamFilter::Xz;
    }
    if (ends_with_ci(path, ".tar")) {
        return TarStreamFilter::None;
    }
    // Most remote package archives are gzip-compressed tarballs.
    return TarStreamFilter::Gzip;
}

[[noreturn]] void exec_tar_from_stdin(const fs::path& dest_dir, TarStreamFilter filter) {
    const char* dest = dest_dir.c_str();
    switch (filter) {
        case TarStreamFilter::Gzip:
            execlp("tar", "tar", "-xz", "-f", "-", "-C", dest, nullptr);
            break;
        case TarStreamFilter::Bzip2:
            execlp("tar", "tar", "-xj", "-f", "-", "-C", dest, nullptr);
            break;
        case TarStreamFilter::Xz:
            execlp("tar", "tar", "-xJ", "-f", "-", "-C", dest, nullptr);
            break;
        case TarStreamFilter::None:
            execlp("tar", "tar", "-x", "-f", "-", "-C", dest, nullptr);
            break;
    }
    _exit(127);
}

class PackageArchiveSourceImpl final : public PackageArchiveSource {
public:
    PackageArchiveSourceImpl(fs::path path, bool owns_temp)
        : path_(std::move(path)), owns_temp_(owns_temp) {}

    ~PackageArchiveSourceImpl() override {
        if (owns_temp_) {
            remove_temp_file(path_, "package download");
        }
    }

    const fs::path& path() const override { return path_; }

private:
    fs::path path_;
    bool owns_temp_;
};

#ifdef HAVE_LIBCURL

void ensure_curl_initialized() {
    static std::once_flag once;
    std::call_once(once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

size_t curl_write_fd(char* ptr, size_t size, size_t nmemb, void* userdata) {
    const size_t total = size * nmemb;
    const int fd = *static_cast<int*>(userdata);
    size_t written = 0;
    while (written < total) {
        const ssize_t n = ::write(fd, ptr + written, total - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return 0;
        }
        written += static_cast<size_t>(n);
    }
    return total;
}

std::unique_ptr<PackageArchiveSource> open_http(const std::string& uri, std::string* error) {
    ensure_curl_initialized();

    fs::path temp_path;
    const int fd = make_temp_file_fd("hpack_pkg_dl_", temp_path);
    if (fd < 0) {
        if (error) {
            *error = "Failed to create temporary download file";
        }
        return nullptr;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        close(fd);
        remove_temp_file(temp_path, "package download");
        if (error) {
            *error = "curl_easy_init failed";
        }
        return nullptr;
    }

    std::cerr << "Downloading package archive to temporary file...\n";

    curl_easy_setopt(curl, CURLOPT_URL, uri.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_fd);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &fd);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "cern-hpack/1.0");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    const CURLcode rc = curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    close(fd);

    if (rc != CURLE_OK) {
        remove_temp_file(temp_path, "package download");
        if (error) {
            *error = std::string("HTTP download failed: ") + curl_easy_strerror(rc);
        }
        return nullptr;
    }

    return std::make_unique<PackageArchiveSourceImpl>(std::move(temp_path), true);
}

#endif  // HAVE_LIBCURL

}  // namespace

std::unique_ptr<PackageArchiveSource> PackageArchiveSource::open(const std::string& uri,
                                                                 std::string* error) {
    if (error) {
        error->clear();
    }

    if (is_http_url(uri)) {
#ifndef HAVE_LIBCURL
        if (error) {
            *error = "HTTP package sources require libcurl at build time";
        }
        return nullptr;
#else
        return open_http(uri, error);
#endif
    }

    std::error_code ec;
    const fs::path path = fs::absolute(uri, ec);
    if (ec || !fs::exists(path, ec) || fs::is_directory(path, ec)) {
        if (error) {
            *error = "Package file does not exist: " + uri;
        }
        return nullptr;
    }
    return std::make_unique<PackageArchiveSourceImpl>(path, false);
}

bool extract_tar_archive(const fs::path& archive_path, const fs::path& dest_dir,
                         std::string* error) {
    if (error) {
        error->clear();
    }
    if (archive_path.empty() || dest_dir.empty()) {
        if (error) {
            *error = "Invalid tar extraction paths";
        }
        return false;
    }

    std::error_code ec;
    fs::create_directories(dest_dir, ec);
    if (ec) {
        if (error) {
            *error = "Failed to create extraction directory: " + ec.message();
        }
        return false;
    }

    const std::string cmd =
        "tar -xf '" + archive_path.string() + "' -C '" + dest_dir.string() + "' 2>&1";
    if (std::system(cmd.c_str()) != 0) {
        if (error) {
            *error = "Failed to extract package archive with tar";
        }
        return false;
    }
    return true;
}

bool extract_tar_from_http(const std::string& uri, const fs::path& dest_dir, std::string* error) {
    if (error) {
        error->clear();
    }
#ifndef HAVE_LIBCURL
    if (error) {
        *error = "HTTP package sources require libcurl at build time";
    }
    return false;
#else
    if (uri.empty() || dest_dir.empty()) {
        if (error) {
            *error = "Invalid tar extraction paths";
        }
        return false;
    }

    std::error_code ec;
    fs::create_directories(dest_dir, ec);
    if (ec) {
        if (error) {
            *error = "Failed to create extraction directory: " + ec.message();
        }
        return false;
    }

    int pipefd[2] = {-1, -1};
    if (pipe(pipefd) != 0) {
        if (error) {
            *error = "Failed to create pipe for tar extraction";
        }
        return false;
    }

    const pid_t tar_pid = fork();
    if (tar_pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        if (error) {
            *error = "Failed to fork tar process";
        }
        return false;
    }

    if (tar_pid == 0) {
        close(pipefd[1]);
        if (dup2(pipefd[0], STDIN_FILENO) < 0) {
            _exit(127);
        }
        close(pipefd[0]);
        exec_tar_from_stdin(dest_dir, tar_stream_filter_from_uri(uri));
    }

    close(pipefd[0]);

    ensure_curl_initialized();
    CURL* curl = curl_easy_init();
    if (!curl) {
        close(pipefd[1]);
        kill(tar_pid, SIGTERM);
        int status = 0;
        waitpid(tar_pid, &status, 0);
        if (error) {
            *error = "curl_easy_init failed";
        }
        return false;
    }

    curl_easy_setopt(curl, CURLOPT_URL, uri.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_fd);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &pipefd[1]);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "cern-hpack/1.0");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    const CURLcode rc = curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    close(pipefd[1]);

    int status = 0;
    if (waitpid(tar_pid, &status, 0) < 0) {
        if (error) {
            *error = "Failed waiting for tar process";
        }
        return false;
    }

    if (rc != CURLE_OK) {
        if (error) {
            *error = std::string("HTTP download failed: ") + curl_easy_strerror(rc);
        }
        return false;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (error) {
            *error = "Failed to extract streamed package archive with tar";
        }
        return false;
    }
    return true;
#endif
}
