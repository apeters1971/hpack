#include "storage_io.hh"
#include "s3_client.hh"
#include "xrdcl_prepare.hh"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>

#ifdef HAVE_XRDCL_STORAGE
#include <XrdCl/XrdClFile.hh>
#endif

namespace fs = std::filesystem;

#ifdef HAVE_XRDCL_STORAGE
namespace {

bool xrdcl_read_file(const std::string& path, std::string& out) {
    const std::string url = xrdcl_url_with_authz(path);
    if (!xrdcl_prepare_file_online(url)) {
        return false;
    }

    XrdCl::File file;
    if (!file.Open(url, XrdCl::OpenFlags::Read).IsOK()) {
        return false;
    }
    XrdCl::StatInfo* stat = nullptr;
    if (!file.Stat(true, stat).IsOK() || stat == nullptr) {
        return false;
    }
    const uint64_t size = stat->GetSize();
    delete stat;
    out.assign(static_cast<size_t>(size), '\0');
    uint32_t bytes_read = 0;
    if (!file.Read(0, static_cast<uint32_t>(size), out.data(), bytes_read).IsOK()) {
        return false;
    }
    out.resize(bytes_read);
    return true;
}

bool xrdcl_write_file(const std::string& path, const std::string& data) {
    xrdcl_note_client_use();
    const std::string url = xrdcl_url_with_authz(path);
    XrdCl::File file;
    auto flags = static_cast<XrdCl::OpenFlags::Flags>(XrdCl::OpenFlags::Update |
                                                      XrdCl::OpenFlags::Delete |
                                                      XrdCl::OpenFlags::New);
    if (!file.Open(url, flags).IsOK()) {
        return false;
    }
    return file.Write(0, static_cast<uint32_t>(data.size()), data.data()).IsOK();
}

bool xrdcl_exists(const std::string& path) {
    xrdcl_note_client_use();
    const std::string url = xrdcl_url_with_authz(path);
    XrdCl::File file;
    if (!file.Open(url, XrdCl::OpenFlags::Read).IsOK()) {
        return false;
    }
    XrdCl::StatInfo* stat = nullptr;
    const bool ok = file.Stat(true, stat).IsOK() && stat != nullptr;
    delete stat;
    return ok;
}

bool xrdcl_remove(const std::string& path) {
    xrdcl_note_client_use();
    const std::string url = xrdcl_url_with_authz(path);
    XrdCl::File file;
    return file.Open(url, XrdCl::OpenFlags::Delete).IsOK();
}

}  // namespace
#endif

bool storage_ensure_online(const std::string& path, StorageBackend backend) {
    if (backend != StorageBackend::XrdCl) {
        return true;
    }
#ifdef HAVE_XRDCL_STORAGE
    return xrdcl_prepare_file_online(xrdcl_url_with_authz(path));
#else
    (void)path;
    return false;
#endif
}

bool storage_exists(const std::string& path, StorageBackend backend) {
    switch (backend) {
    case StorageBackend::Posix:
        return fs::exists(path);
    case StorageBackend::XrdCl:
#ifdef HAVE_XRDCL_STORAGE
        return xrdcl_exists(path);
#else
        (void)path;
        return false;
#endif
    case StorageBackend::S3: {
#ifdef HAVE_S3_STORAGE
        S3Location loc;
        return s3_parse_uri(path, loc) && s3_object_exists(loc);
#else
        (void)path;
        return false;
#endif
    }
    case StorageBackend::Http:
        (void)path;
        return false;
    }
    return false;
}

bool storage_remove(const std::string& path, StorageBackend backend) {
    switch (backend) {
    case StorageBackend::Posix:
        return fs::remove(path);
    case StorageBackend::XrdCl:
#ifdef HAVE_XRDCL_STORAGE
        return xrdcl_remove(path);
#else
        (void)path;
        return false;
#endif
    case StorageBackend::S3: {
#ifdef HAVE_S3_STORAGE
        S3Location loc;
        return s3_parse_uri(path, loc) && s3_delete_object(loc);
#else
        (void)path;
        return false;
#endif
    }
    case StorageBackend::Http:
        (void)path;
        return false;
    }
    return false;
}

bool storage_read_text(const std::string& path, StorageBackend backend, std::string& out) {
    switch (backend) {
    case StorageBackend::Posix: {
        std::ifstream in(path);
        if (!in) {
            return false;
        }
        out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return true;
    }
    case StorageBackend::XrdCl:
#ifdef HAVE_XRDCL_STORAGE
        return xrdcl_read_file(path, out);
#else
        (void)path;
        (void)out;
        return false;
#endif
    case StorageBackend::S3: {
#ifdef HAVE_S3_STORAGE
        S3Location loc;
        return s3_parse_uri(path, loc) && s3_read_object(loc, out);
#else
        (void)path;
        (void)out;
        return false;
#endif
    }
    case StorageBackend::Http:
        (void)path;
        (void)out;
        return false;
    }
    return false;
}

bool storage_write_text(const std::string& path, StorageBackend backend, const std::string& content) {
    switch (backend) {
    case StorageBackend::Posix: {
        const fs::path parent = fs::path(path).parent_path();
        if (!parent.empty()) {
            std::error_code ec;
            fs::create_directories(parent, ec);
        }
        std::ofstream out(path);
        if (!out) {
            return false;
        }
        out << content;
        return static_cast<bool>(out);
    }
    case StorageBackend::XrdCl:
#ifdef HAVE_XRDCL_STORAGE
        return xrdcl_write_file(path, content);
#else
        (void)path;
        (void)content;
        return false;
#endif
    case StorageBackend::S3: {
#ifdef HAVE_S3_STORAGE
        S3Location loc;
        return s3_parse_uri(path, loc) && s3_write_object(loc, content);
#else
        (void)path;
        (void)content;
        return false;
#endif
    }
    case StorageBackend::Http:
        (void)path;
        (void)content;
        return false;
    }
    return false;
}

bool storage_list_children(const std::string& dir_path, StorageBackend backend,
                           std::vector<std::string>& names) {
    names.clear();
    switch (backend) {
    case StorageBackend::Posix: {
        if (!fs::exists(dir_path) || !fs::is_directory(dir_path)) {
            return false;
        }
        for (const auto& entry : fs::directory_iterator(dir_path)) {
            names.push_back(entry.path().filename().string());
        }
        return true;
    }
    case StorageBackend::XrdCl:
        // XRootD has no portable directory listing in this layer; callers should use manifests.
        (void)dir_path;
        return false;
    case StorageBackend::S3: {
#ifdef HAVE_S3_STORAGE
        S3Location loc;
        if (!s3_parse_uri(dir_path, loc)) {
            return false;
        }
        return s3_list_prefix(loc, names);
#else
        (void)dir_path;
        return false;
#endif
    }
    case StorageBackend::Http:
        (void)dir_path;
        return false;
    }
    return false;
}
