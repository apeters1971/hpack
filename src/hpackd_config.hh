#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace fs = std::filesystem;

struct HpackdPathOptions {
    std::string source_pattern;
    std::optional<bool> enabled;
    std::optional<std::string> archive_target;
    std::optional<std::string> archive_prefix;
    std::optional<std::string> zip_prefix;
    std::optional<std::string> storage_backend;
    std::optional<bool> remote;
    std::optional<uint64_t> full_backup_interval_sec;
    std::optional<uint64_t> incremental_interval_sec;
    std::optional<std::string> volume_size;
    std::optional<uint64_t> min_size;
    std::optional<int> zstd_level;
};

struct HpackdConfig {
    bool enabled = true;
    std::string log_file = "/var/log/hpackd.log";
    unsigned parallelism = 2;
    std::string hpack_path = "/usr/bin/hpack";
    std::string archive_target = "/backup";
    uint64_t default_full_interval_sec = 7 * 24 * 3600;
    uint64_t default_incremental_interval_sec = 24 * 3600;
    bool default_remote = false;
    std::optional<std::string> default_zip_prefix;
    std::optional<std::string> default_archive_prefix;
    std::optional<std::string> default_storage_backend;
    std::vector<HpackdPathOptions> paths;
};

struct HpackdResolvedPath {
    fs::path source_dir;
    HpackdPathOptions options;
};

struct HpackdState {
    std::string last_full_time;
    std::string last_run_time;
    std::string last_archive_prefix;
    std::string last_archive_name;
    std::string last_full_archive_name;
};

enum class HpackdBackupKind { Full, Incremental };

struct HpackdBackupPlan {
    fs::path source_dir;
    HpackdPathOptions options;
    HpackdBackupKind kind = HpackdBackupKind::Full;
    std::string archive_prefix;
    std::string archive_name;
    std::string ref_prefix;
    std::string ref_name;
};

bool parse_duration_seconds(const std::string& text, uint64_t& out_seconds);
bool load_hpackd_config(const fs::path& path, HpackdConfig& config, std::string& error);
std::vector<HpackdResolvedPath> expand_hpackd_paths(const HpackdConfig& config,
                                                    std::string& error);
bool load_hpackd_state(const fs::path& source_dir, HpackdState& state);
bool save_hpackd_state(const fs::path& source_dir, const HpackdState& state);
std::string mirror_archive_prefix(const std::string& archive_target, const fs::path& source);
std::string format_archive_timestamp();
std::optional<HpackdBackupPlan> plan_backup(const HpackdResolvedPath& resolved,
                                            const HpackdConfig& config,
                                            const HpackdState& state,
                                            bool force = false);
