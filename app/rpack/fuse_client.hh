#pragma once

#include <string>

struct HttpFsConfig {
    // Cache segment under $HOME/.cache/ (default: rpack).
    std::string cache_dir_name = "rpack";
};

// Run a read-only FUSE filesystem that proxies an HTTP catalog server.
// server_url: e.g. http://localhost:8080
// mountpoint: local directory to mount.
int run_httpfs(const std::string& server_url,
               const std::string& mountpoint,
               const HttpFsConfig& config = {});

