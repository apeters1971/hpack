#include "hpackd_config.hh"

#include "archive_paths.hh"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iostream>
#include <sstream>

namespace {

std::string read_file(const fs::path& path) {
    std::ifstream in(path);
    if (!in) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string trim(const std::string& value) {
    size_t start = 0;
    while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start]))) {
        ++start;
    }
    size_t end = value.size();
    while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    return value.substr(start, end - start);
}

std::optional<std::string> json_string_field(const std::string& json, const char* field) {
    return read_json_string_field(json, field);
}

std::optional<uint64_t> json_uint64_field(const std::string& json, const char* field) {
    return read_json_uint64_field(json, field);
}

std::optional<bool> json_bool_field(const std::string& json, const char* field) {
    const std::string key = std::string("\"") + field + "\": ";
    auto pos = json.find(key);
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    pos += key.size();
    if (json.compare(pos, 4, "true") == 0) {
        return true;
    }
    if (json.compare(pos, 5, "false") == 0) {
        return false;
    }
    return std::nullopt;
}

void apply_duration_field(const std::string& json, const char* field, std::optional<uint64_t>& out) {
    if (auto value = json_string_field(json, field)) {
        uint64_t seconds = 0;
        if (parse_duration_seconds(*value, seconds)) {
            out = seconds;
        }
    } else if (auto value = json_uint64_field(json, field)) {
        out = *value;
    }
}

void apply_duration_field(const std::string& json, const char* field, uint64_t& out) {
    if (auto value = json_string_field(json, field)) {
        uint64_t seconds = 0;
        if (parse_duration_seconds(*value, seconds)) {
            out = seconds;
        }
    } else if (auto value = json_uint64_field(json, field)) {
        out = *value;
    }
}

void apply_path_options(const std::string& object_json, HpackdPathOptions& opts) {
    if (auto source = json_string_field(object_json, "source")) {
        opts.source_pattern = *source;
    }
    opts.enabled = json_bool_field(object_json, "enabled");
    opts.archive_target = json_string_field(object_json, "archive_target");
    opts.archive_prefix = json_string_field(object_json, "archive_prefix");
    opts.zip_prefix = json_string_field(object_json, "zip_prefix");
    opts.storage_backend = json_string_field(object_json, "storage_backend");
    opts.remote = json_bool_field(object_json, "remote");
    apply_duration_field(object_json, "full_backup_interval", opts.full_backup_interval_sec);
    apply_duration_field(object_json, "full_backup_cycle", opts.full_backup_interval_sec);
    apply_duration_field(object_json, "incremental_interval", opts.incremental_interval_sec);
    opts.volume_size = json_string_field(object_json, "volume_size");
    if (auto min_size = json_uint64_field(object_json, "min_size")) {
        opts.min_size = *min_size;
    }
    if (auto min_size = json_uint64_field(object_json, "min_size_bytes")) {
        opts.min_size = *min_size;
    }
    if (auto zstd = json_uint64_field(object_json, "zstd_level")) {
        opts.zstd_level = static_cast<int>(*zstd);
    }
}

bool parse_path_objects(const std::string& json, std::vector<HpackdPathOptions>& paths,
                        std::string& error) {
    const std::string key = "\"paths\"";
    auto pos = json.find(key);
    if (pos == std::string::npos) {
        error = "Config must contain a \"paths\" array.";
        return false;
    }
    pos = json.find('[', pos);
    if (pos == std::string::npos) {
        error = "Invalid \"paths\" array in config.";
        return false;
    }

    size_t i = pos + 1;
    while (i < json.size()) {
        while (i < json.size() && std::isspace(static_cast<unsigned char>(json[i]))) {
            ++i;
        }
        if (i >= json.size() || json[i] == ']') {
            break;
        }
        if (json[i] != '{') {
            error = "Invalid entry in \"paths\" array.";
            return false;
        }

        size_t depth = 0;
        const size_t start = i;
        for (; i < json.size(); ++i) {
            if (json[i] == '{') {
                ++depth;
            } else if (json[i] == '}') {
                --depth;
                if (depth == 0) {
                    ++i;
                    break;
                }
            }
        }

        HpackdPathOptions opts;
        apply_path_options(json.substr(start, i - start), opts);
        if (opts.source_pattern.empty()) {
            error = "Each path entry requires a \"source\" field.";
            return false;
        }
        paths.push_back(std::move(opts));

        while (i < json.size() && json[i] != '{' && json[i] != ']') {
            ++i;
        }
    }

    if (paths.empty()) {
        error = "\"paths\" array is empty.";
        return false;
    }
    return true;
}

bool has_wildcard(const std::string& pattern) {
    return pattern.find('*') != std::string::npos || pattern.find('?') != std::string::npos ||
           pattern.find('[') != std::string::npos;
}

std::string shell_single_quote(const std::string& value) {
    std::string out = "'";
    for (char c : value) {
        if (c == '\'') {
            out += "'\\''";
        } else {
            out += c;
        }
    }
    out += "'";
    return out;
}

std::vector<fs::path> list_child_directories(const fs::path& dir, std::string& error) {
    std::vector<fs::path> out;
    std::error_code ec;
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) {
        error = "Not a directory: " + dir.string();
        return out;
    }
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) {
            error = "Failed to scan directory: " + dir.string();
            return {};
        }
        if (entry.is_directory()) {
            out.push_back(entry.path());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<fs::path> expand_with_ls(const std::string& pattern, std::string& error) {
    std::vector<fs::path> out;
    const std::string cmd = "ls -d -- " + shell_single_quote(pattern) + " 2>/dev/null";
    FILE* fp = popen(cmd.c_str(), "r");
    if (!fp) {
        error = "Failed to run ls for pattern: " + pattern;
        return out;
    }

    char buffer[4096];
    while (fgets(buffer, sizeof(buffer), fp) != nullptr) {
        std::string line = trim(buffer);
        if (line.empty()) {
            continue;
        }
        fs::path path(line);
        std::error_code ec;
        if (fs::exists(path, ec) && fs::is_directory(path, ec)) {
            out.push_back(path);
        }
    }
    pclose(fp);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::chrono::system_clock::time_point parse_iso8601(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    std::tm tm{};
    std::istringstream in(text);
    in >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
    if (in.fail()) {
        return {};
    }
#if defined(__APPLE__)
    tm.tm_isdst = 0;
    const time_t local = mktime(&tm);
    if (local == static_cast<time_t>(-1)) {
        return {};
    }
    std::time_t now = std::time(nullptr);
    std::tm local_now{};
    std::tm utc_now{};
    localtime_r(&now, &local_now);
    gmtime_r(&now, &utc_now);
    const long offset =
        mktime(&local_now) - mktime(&utc_now);
    return std::chrono::system_clock::from_time_t(local - offset);
#else
    tm.tm_isdst = 0;
    return std::chrono::system_clock::from_time_t(timegm(&tm));
#endif
}

std::string format_iso8601(std::chrono::system_clock::time_point tp) {
    const std::time_t t = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::string ensure_trailing_slash(std::string path) {
    if (!path.empty() && path.back() != '/') {
        path += '/';
    }
    return path;
}

std::string strip_trailing_slash(std::string path) {
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

}  // namespace

bool parse_duration_seconds(const std::string& text, uint64_t& out_seconds) {
    if (text.empty()) {
        return false;
    }

    size_t idx = 0;
    while (idx < text.size() && std::isdigit(static_cast<unsigned char>(text[idx]))) {
        ++idx;
    }
    if (idx == 0) {
        return false;
    }

    uint64_t value = 0;
    try {
        value = std::stoull(text.substr(0, idx));
    } catch (...) {
        return false;
    }

    const char unit = idx < text.size() ? text[idx] : '\0';
    switch (unit) {
    case '\0':
        out_seconds = value;
        return true;
    case 's':
        out_seconds = value;
        return true;
    case 'm':
        out_seconds = value * 60;
        return true;
    case 'h':
        out_seconds = value * 3600;
        return true;
    case 'd':
        out_seconds = value * 86400;
        return true;
    case 'w':
        out_seconds = value * 7 * 86400;
        return true;
    default:
        return false;
    }
}

bool load_hpackd_config(const fs::path& path, HpackdConfig& config, std::string& error) {
    const std::string json = read_file(path);
    if (json.empty()) {
        error = "Failed to read config: " + path.string();
        return false;
    }

    const std::string header = json.substr(0, json.find("\"paths\""));
    if (auto enabled = json_bool_field(header, "enabled")) {
        config.enabled = *enabled;
    }
    if (auto log_file = json_string_field(json, "log_file")) {
        config.log_file = *log_file;
    }
    if (auto hpack = json_string_field(json, "hpack")) {
        config.hpack_path = *hpack;
    }
    if (auto hpack = json_string_field(json, "hpack_path")) {
        config.hpack_path = *hpack;
    }
    if (auto target = json_string_field(json, "archive_target")) {
        config.archive_target = strip_trailing_slash(*target);
    }
    if (auto parallelism = json_uint64_field(json, "parallelism")) {
        config.parallelism = static_cast<unsigned>(*parallelism);
        if (config.parallelism == 0) {
            config.parallelism = 1;
        }
    }
    if (auto remote = json_bool_field(json, "remote")) {
        config.default_remote = *remote;
    }
    config.default_zip_prefix = json_string_field(json, "zip_prefix");
    config.default_archive_prefix = json_string_field(json, "archive_prefix");
    config.default_storage_backend = json_string_field(json, "storage_backend");

    apply_duration_field(json, "full_backup_interval", config.default_full_interval_sec);
    apply_duration_field(json, "full_backup_cycle", config.default_full_interval_sec);
    apply_duration_field(json, "incremental_interval", config.default_incremental_interval_sec);

    if (const auto defaults_pos = json.find("\"defaults\""); defaults_pos != std::string::npos) {
        const size_t start = json.find('{', defaults_pos);
        if (start != std::string::npos) {
            size_t depth = 0;
            size_t end = start;
            for (; end < json.size(); ++end) {
                if (json[end] == '{') {
                    ++depth;
                } else if (json[end] == '}') {
                    --depth;
                    if (depth == 0) {
                        ++end;
                        break;
                    }
                }
            }
            const std::string defaults = json.substr(start, end - start);
            if (auto remote = json_bool_field(defaults, "remote")) {
                config.default_remote = *remote;
            }
            if (auto target = json_string_field(defaults, "archive_target")) {
                config.archive_target = strip_trailing_slash(*target);
            }
            config.default_zip_prefix = json_string_field(defaults, "zip_prefix");
            config.default_archive_prefix = json_string_field(defaults, "archive_prefix");
            config.default_storage_backend = json_string_field(defaults, "storage_backend");
            apply_duration_field(defaults, "full_backup_interval",
                                 config.default_full_interval_sec);
            apply_duration_field(defaults, "full_backup_cycle", config.default_full_interval_sec);
            apply_duration_field(defaults, "incremental_interval",
                                   config.default_incremental_interval_sec);
        }
    }

    config.paths.clear();
    return parse_path_objects(json, config.paths, error);
}

std::vector<HpackdResolvedPath> expand_hpackd_paths(const HpackdConfig& config,
                                                    std::string& error) {
    std::vector<HpackdResolvedPath> resolved;
    for (const auto& entry : config.paths) {
        const std::string& pattern = entry.source_pattern;
        std::vector<fs::path> matches;

        if (has_wildcard(pattern)) {
            matches = expand_with_ls(pattern, error);
            if (!error.empty()) {
                return {};
            }
        } else if (!pattern.empty() && pattern.back() == '/') {
            matches = list_child_directories(fs::path(pattern), error);
            if (!error.empty()) {
                return {};
            }
        } else {
            fs::path source(pattern);
            std::error_code ec;
            if (!fs::exists(source, ec) || !fs::is_directory(source, ec)) {
                error = "Source path is not a directory: " + source.string();
                return {};
            }
            matches.push_back(source);
        }

        for (const auto& source : matches) {
            resolved.push_back({source, entry});
        }
    }
    return resolved;
}

bool load_hpackd_state(const fs::path& source_dir, HpackdState& state) {
    const fs::path state_path = source_dir / ".hpackd.json";
    const std::string json = read_file(state_path);
    if (json.empty()) {
        return false;
    }
    state.last_full_time = json_string_field(json, "last_full_time").value_or("");
    state.last_run_time = json_string_field(json, "last_run_time").value_or("");
    state.last_archive_prefix = json_string_field(json, "last_archive_prefix").value_or("");
    state.last_archive_name = json_string_field(json, "last_archive_name").value_or("");
    state.last_full_archive_name =
        json_string_field(json, "last_full_archive_name").value_or("");
    return true;
}

bool save_hpackd_state(const fs::path& source_dir, const HpackdState& state) {
    const fs::path state_path = source_dir / ".hpackd.json";
    std::ofstream out(state_path);
    if (!out) {
        return false;
    }
    out << "{\n"
        << "  \"last_full_time\": \"" << state.last_full_time << "\",\n"
        << "  \"last_run_time\": \"" << state.last_run_time << "\",\n"
        << "  \"last_archive_prefix\": \"" << state.last_archive_prefix << "\",\n"
        << "  \"last_archive_name\": \"" << state.last_archive_name << "\",\n"
        << "  \"last_full_archive_name\": \"" << state.last_full_archive_name << "\"\n"
        << "}\n";
    return static_cast<bool>(out);
}

std::string mirror_archive_prefix(const std::string& archive_target, const fs::path& source) {
    std::string rel = source.string();
    if (!rel.empty() && rel.front() == '/') {
        rel.erase(rel.begin());
    }
    fs::path prefix = fs::path(archive_target) / rel;
    return ensure_trailing_slash(prefix.string());
}

std::string format_archive_timestamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d_%H-%M-%S", &tm);
    return buf;
}

std::optional<HpackdBackupPlan> plan_backup(const HpackdResolvedPath& resolved,
                                            const HpackdConfig& config,
                                            const HpackdState& state,
                                            bool force) {
    HpackdBackupPlan plan;
    plan.source_dir = resolved.source_dir;
    plan.options = resolved.options;
    plan.archive_name = format_archive_timestamp();

    const std::string archive_target =
        strip_trailing_slash(plan.options.archive_target.value_or(config.archive_target));
    if (plan.options.archive_prefix) {
        plan.archive_prefix = ensure_trailing_slash(*plan.options.archive_prefix);
    } else if (config.default_archive_prefix &&
               config.default_archive_prefix->find("://") != std::string::npos) {
        std::string rel = resolved.source_dir.string();
        if (!rel.empty() && rel.front() == '/') {
            rel.erase(rel.begin());
        }
        plan.archive_prefix = ensure_trailing_slash(strip_trailing_slash(*config.default_archive_prefix) +
                                                    "/" + rel);
    } else {
        plan.archive_prefix = mirror_archive_prefix(archive_target, resolved.source_dir);
    }

    const uint64_t full_interval =
        plan.options.full_backup_interval_sec.value_or(config.default_full_interval_sec);
    const uint64_t incr_interval =
        plan.options.incremental_interval_sec.value_or(config.default_incremental_interval_sec);

    const auto now = std::chrono::system_clock::now();
    const auto last_full = parse_iso8601(state.last_full_time);
    const auto last_run = parse_iso8601(state.last_run_time);

    const bool need_full =
        state.last_full_time.empty() ||
        last_full.time_since_epoch().count() == 0 ||
        (last_full + std::chrono::seconds(full_interval) <= now);
    const bool need_incremental =
        !need_full && !state.last_run_time.empty() &&
        last_run.time_since_epoch().count() != 0 &&
        (last_run + std::chrono::seconds(incr_interval) <= now);

    if (!need_full && !need_incremental && !force) {
        return std::nullopt;
    }

    if (need_full) {
        plan.kind = HpackdBackupKind::Full;
        return plan;
    }

    if (state.last_archive_prefix.empty() || state.last_archive_name.empty()) {
        plan.kind = HpackdBackupKind::Full;
        return plan;
    }

    plan.kind = HpackdBackupKind::Incremental;
    plan.ref_prefix = ensure_trailing_slash(state.last_archive_prefix);
    plan.ref_name = state.last_archive_name;
    return plan;
}
