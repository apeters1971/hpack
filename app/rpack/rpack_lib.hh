#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace fs = std::filesystem;

constexpr uint64_t kRpackDefaultMinSizeBytes = 256ULL * 1024;

bool rpack_parse_min_size_arg(const std::string& arg, uint64_t& out);

std::optional<fs::path> rpack_load_software_root();
std::optional<fs::path> rpack_get_config_path();
int rpack_write_config(const std::string& root_arg);

void rpack_serve_root(const fs::path& root, int port);

int rpack_run_process(const std::vector<std::string>& args);

int rpack_list_packages(const fs::path& root,
                        const std::optional<std::string>& project_filter,
                        const std::optional<std::string>& package_filter,
                        bool long_list = false);

int rpack_delete_package(const fs::path& root,
                         const std::string& project,
                         const std::optional<std::string>& package,
                         const std::optional<std::string>& version);

int rpack_create_package(const fs::path& root,
                         const char* argv0,
                         const std::string& src_tree,
                         const std::string& project,
                         const std::string& pkg,
                         const std::string& version,
                         uint64_t min_size_bytes,
                         bool capsule_mode,
                         bool debug_mode,
                         bool run_dedup_after_hpack = false);

int rpack_umount(const std::string& mountpoint);
