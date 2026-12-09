#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct XrdTreeEntry {
    std::string relative;  // path relative to the source root, no leading slash
    bool is_directory = false;
    uint64_t size = 0;
};

bool xrdcl_storage_available();

// Recursively list files and directories under an XRootD source URI
// (root:// or xrd://). Regular files and directories only; symlinks and
// special files are omitted.
bool xrdcl_list_tree(const std::string& source_uri, std::vector<XrdTreeEntry>& entries,
                     std::string* error_out = nullptr);

// Build a full root:// URL for `relative` under `source_uri`.
std::string xrdcl_child_url(const std::string& source_uri, const std::string& relative);

// Read a byte range from an XRootD file URL. Calls prepare/stage when needed.
bool xrdcl_read_range(const std::string& file_url, uint64_t offset, uint32_t length,
                      std::string& out);
