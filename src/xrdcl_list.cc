#include "xrdcl_list.hh"

#include "storage_backend.hh"
#include "xrdcl_prepare.hh"

#include <iostream>

#ifdef HAVE_XRDCL_STORAGE
#include <XrdCl/XrdClFile.hh>
#include <XrdCl/XrdClFileSystem.hh>
#endif

namespace {

std::string join_xrd_path(const std::string& base, const std::string& name) {
    if (base.empty() || base == "/") {
        return name.empty() ? std::string("/") : (name.front() == '/' ? name : "/" + name);
    }
    std::string path = base;
    if (path.back() != '/') {
        path += '/';
    }
    if (!name.empty() && name.front() == '/') {
        path += name.substr(1);
    } else {
        path += name;
    }
    return path;
}

std::string join_relative(const std::string& prefix, const std::string& name) {
    if (prefix.empty()) {
        return name;
    }
    return prefix + "/" + name;
}

}  // namespace

#ifdef HAVE_XRDCL_STORAGE
bool xrdcl_storage_available() {
    return true;
}
#else
bool xrdcl_storage_available() {
    return false;
}
#endif

std::string xrdcl_child_url(const std::string& source_uri, const std::string& relative) {
#ifdef HAVE_XRDCL_STORAGE
    XrdCl::URL url(source_uri);
    url.SetPath(join_xrd_path(url.GetPath(), relative));
    return url.GetURL();
#else
    (void)source_uri;
    (void)relative;
    return {};
#endif
}

bool xrdcl_read_range(const std::string& file_url, uint64_t offset, uint32_t length,
                      std::string& out) {
#ifndef HAVE_XRDCL_STORAGE
    (void)file_url;
    (void)offset;
    (void)length;
    (void)out;
    return false;
#else
    if (!xrdcl_prepare_file_online(file_url)) {
        return false;
    }

    XrdCl::File file;
    if (!file.Open(file_url, XrdCl::OpenFlags::Read).IsOK()) {
        return false;
    }

    out.assign(length, '\0');
    uint32_t bytes_read = 0;
    if (!file.Read(offset, length, out.data(), bytes_read).IsOK()) {
        return false;
    }
    out.resize(bytes_read);
    return bytes_read == length;
#endif
}

bool xrdcl_list_tree(const std::string& source_uri, std::vector<XrdTreeEntry>& entries,
                     std::string* error_out) {
    entries.clear();
#ifndef HAVE_XRDCL_STORAGE
    if (error_out) {
        *error_out = "XRootD source listing requires XRootD client support at build time.";
    }
    (void)source_uri;
    return false;
#else
    const std::string normalized = normalize_storage_uri(source_uri);
    XrdCl::URL url(normalized);
    if (!url.IsValid()) {
        if (error_out) {
            *error_out = "Invalid XRootD source URI: " + normalized;
        }
        return false;
    }

    const std::string root_path = url.GetPath();
    if (root_path.empty()) {
        if (error_out) {
            *error_out = "XRootD source URI has no path: " + normalized;
        }
        return false;
    }

    xrdcl_note_client_use();
    XrdCl::FileSystem fs(url);

    XrdCl::StatInfo* root_stat = nullptr;
    const XrdCl::XRootDStatus root_st = fs.Stat(root_path, root_stat);
    if (!root_st.IsOK() || root_stat == nullptr) {
        if (error_out) {
            *error_out = "XRootD stat failed for " + normalized + ": " + root_st.GetErrorMessage();
        }
        delete root_stat;
        return false;
    }
    const bool root_is_dir = root_stat->TestFlags(XrdCl::StatInfo::IsDir);
    delete root_stat;
    if (!root_is_dir) {
        if (error_out) {
            *error_out = "XRootD source path is not a directory: " + normalized;
        }
        return false;
    }

    struct Frame {
        std::string abs_path;
        std::string rel_prefix;
    };

    std::vector<Frame> stack;
    stack.push_back({root_path, {}});

    while (!stack.empty()) {
        const Frame frame = std::move(stack.back());
        stack.pop_back();

        XrdCl::DirectoryList* dirlist = nullptr;
        const XrdCl::XRootDStatus st =
            fs.DirList(frame.abs_path, XrdCl::DirListFlags::Stat, dirlist);
        if (!st.IsOK() || dirlist == nullptr) {
            if (error_out) {
                *error_out = "XRootD dirlist failed for " + frame.abs_path + ": " +
                             st.GetErrorMessage();
            }
            delete dirlist;
            return false;
        }

        std::vector<Frame> subdirs;
        subdirs.reserve(8);

        for (auto it = dirlist->Begin(); it != dirlist->End(); ++it) {
            const XrdCl::DirectoryList::ListEntry& entry = **it;
            const std::string name = entry.GetName();
            if (name.empty() || name == "." || name == "..") {
                continue;
            }

            const std::string rel = join_relative(frame.rel_prefix, name);
            const XrdCl::StatInfo* info = entry.GetStatInfo();
            if (info == nullptr) {
                continue;
            }

            if (info->TestFlags(XrdCl::StatInfo::IsDir)) {
                entries.push_back({rel, true, 0});
                subdirs.push_back({join_xrd_path(frame.abs_path, name), rel});
                continue;
            }
            // XrdCl::StatInfo has no IsFile flag; regular files are neither IsDir nor Other.
            if (!info->TestFlags(XrdCl::StatInfo::Other)) {
                entries.push_back({rel, false, info->GetSize()});
            }
        }

        delete dirlist;

        for (auto it = subdirs.rbegin(); it != subdirs.rend(); ++it) {
            stack.push_back(std::move(*it));
        }
    }

    return true;
#endif
}
