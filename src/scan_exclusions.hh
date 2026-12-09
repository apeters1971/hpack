#pragma once

#include <filesystem>
#include <regex>
#include <string>
#include <vector>

namespace fs = std::filesystem;

struct ScanExclusions {
    std::vector<std::string> suffixes;
    std::vector<std::regex> patterns;
};

inline void append_comma_separated_tokens(const std::string& value,
                                          std::vector<std::string>& out) {
    std::string token;
    for (char ch : value) {
        if (ch == ',') {
            if (!token.empty()) {
                out.push_back(token);
                token.clear();
            }
        } else {
            token += ch;
        }
    }
    if (!token.empty()) {
        out.push_back(token);
    }
}

inline bool append_exclude_pattern(const std::string& pattern, ScanExclusions& exclusions,
                                   std::string* error) {
    if (pattern.empty()) {
        if (error) {
            *error = "exclude pattern must not be empty";
        }
        return false;
    }
    try {
        exclusions.patterns.emplace_back(pattern, std::regex::extended);
    } catch (const std::regex_error& e) {
        if (error) {
            *error = std::string("invalid exclude pattern '") + pattern + "': " + e.what();
        }
        return false;
    }
    return true;
}

inline bool is_nobackup_directory(const fs::path& dir) {
    std::error_code ec;
    return fs::exists(dir / ".nobackup", ec);
}

inline bool path_has_excluded_suffix(const std::string& relative_path,
                                     const std::vector<std::string>& suffixes) {
    if (suffixes.empty()) {
        return false;
    }
    const auto slash = relative_path.find_last_of('/');
    const std::string filename =
        (slash == std::string::npos) ? relative_path : relative_path.substr(slash + 1);
    for (const auto& suffix : suffixes) {
        if (suffix.empty()) {
            continue;
        }
        if (filename.size() >= suffix.size() &&
            filename.compare(filename.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return true;
        }
    }
    return false;
}

inline bool should_exclude_from_scan(const std::string& relative_path,
                                     const ScanExclusions& exclusions) {
    if (path_has_excluded_suffix(relative_path, exclusions.suffixes)) {
        return true;
    }
    for (const auto& pattern : exclusions.patterns) {
        if (std::regex_match(relative_path, pattern)) {
            return true;
        }
    }
    return false;
}
