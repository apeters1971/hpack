#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <set>
#include <spawn.h>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <vector>
#include <chrono>
#include <iomanip>
#include <limits>

#include <cpp-httplib/httplib.h>
#include "archive_paths.hh"
#include "rpack_lib.hh"
#include "http_file.hh"
#include "package_source.hh"
#include "raw_serve.hh"
#include "server_cache.hh"

extern char **environ;

namespace fs = std::filesystem;

bool rpack_parse_min_size_arg(const std::string& arg, uint64_t& out) {
    if (arg.rfind("--min-size=", 0) != 0) {
        return false;
    }
    const std::string value = arg.substr(11);
    if (value.empty()) {
        return false;
    }
    size_t pos = 0;
    while (pos < value.size() && std::isdigit(static_cast<unsigned char>(value[pos]))) {
        ++pos;
    }
    if (pos == 0) {
        return false;
    }
    try {
        out = std::stoull(value.substr(0, pos));
    } catch (...) {
        return false;
    }
    uint64_t multiplier = 1;
    if (pos < value.size()) {
        switch (std::toupper(static_cast<unsigned char>(value[pos]))) {
            case 'K': multiplier = 1024ULL; break;
            case 'M': multiplier = 1024ULL * 1024; break;
            case 'G': multiplier = 1024ULL * 1024 * 1024; break;
            default: return false;
        }
        if (pos + 1 != value.size()) {
            return false;
        }
    }
    if (out > std::numeric_limits<uint64_t>::max() / multiplier) {
        return false;
    }
    out *= multiplier;
    return true;
}

std::optional<fs::path> rpack_load_software_root() {
    const char *home = std::getenv("HOME");
    if (!home) {
        std::cerr << "HOME is not set; cannot locate config file.\n";
        return std::nullopt;
    }

    fs::path config_path = fs::path(home) / ".config" / "cern-hpack";
    std::ifstream in(config_path);
    if (!in) {
        std::cerr << "Failed to open config file: " << config_path << "\n";
        return std::nullopt;
    }

    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto key_pos = content.find("\"software-root\"");
    if (key_pos == std::string::npos) {
        std::cerr << "Config file missing \"software-root\" key.\n";
        return std::nullopt;
    }

    auto colon = content.find(':', key_pos);
    if (colon == std::string::npos) {
        std::cerr << "Malformed config file (no ':' after software-root).\n";
        return std::nullopt;
    }

    auto first_quote = content.find('"', colon);
    if (first_quote == std::string::npos) {
        std::cerr << "Malformed config file (missing opening quote for path).\n";
        return std::nullopt;
    }
    auto second_quote = content.find('"', first_quote + 1);
    while (second_quote != std::string::npos && content[second_quote - 1] == '\\') {
        second_quote = content.find('"', second_quote + 1);
    }
    if (second_quote == std::string::npos) {
        std::cerr << "Malformed config file (missing closing quote for path).\n";
        return std::nullopt;
    }

    std::string path = content.substr(first_quote + 1, second_quote - first_quote - 1);
    if (path.empty()) {
        std::cerr << "software-root path is empty.\n";
        return std::nullopt;
    }

    fs::path root(path);
    if (!root.is_absolute()) {
        std::cerr << "software-root must be an absolute path: " << root << "\n";
        return std::nullopt;
    }

    return root;
}

std::optional<fs::path> rpack_get_config_path() {
    const char *home = std::getenv("HOME");
    if (!home) {
        std::cerr << "HOME is not set; cannot locate config file.\n";
        return std::nullopt;
    }
    return fs::path(home) / ".config" / "cern-hpack";
}

int rpack_write_config(const std::string &root_arg) {
    fs::path root(root_arg);
    if (!root.is_absolute()) {
        std::cerr << "software-root must be an absolute path: " << root << "\n";
        return 1;
    }
    if (!fs::exists(root) || !fs::is_directory(root)) {
        std::cerr << "software-root does not exist or is not a directory: " << root << "\n";
        return 1;
    }

    const char *home = std::getenv("HOME");
    if (!home) {
        std::cerr << "HOME is not set; cannot write config file.\n";
        return 1;
    }

    fs::path config_path = fs::path(home) / ".config" / "cern-hpack";
    std::error_code ec;
    fs::create_directories(config_path.parent_path(), ec);
    if (ec) {
        std::cerr << "Failed to create config directory " << config_path.parent_path() << ": " << ec.message() << "\n";
        return 1;
    }

    std::ofstream out(config_path);
    if (!out) {
        std::cerr << "Failed to open config file for writing: " << config_path << "\n";
        return 1;
    }

    out << "{\n  \"software-root\": \"" << root.string() << "\"\n}\n";
    out.close();
    if (!out) {
        std::cerr << "Failed writing config file: " << config_path << "\n";
        return 1;
    }

    std::cout << "Wrote config to " << config_path << " with software-root=" << root << "\n";
    return 0;
}

std::string html_escape(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out += c; break;
        }
    }
    return out;
}

std::string url_encode(const std::string &value) {
    static const char *hex = "0123456789ABCDEF";
    std::string escaped;
    for (unsigned char c : value) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
            escaped.push_back(c);
        } else {
            escaped.push_back('%');
            escaped.push_back(hex[c >> 4]);
            escaped.push_back(hex[c & 15]);
        }
    }
    return escaped;
}

bool safe_resolve(const fs::path &root, const std::string &req_path, fs::path &resolved) {
    fs::path rel = fs::path(req_path).relative_path();
    fs::path candidate = (root / rel).lexically_normal();

    // Use lexically_relative so we don't require the path to exist.
    fs::path root_norm = root.lexically_normal();
    fs::path rel_to_root = candidate.lexically_relative(root_norm);

    // If rel_to_root is empty, the path is the root itself.
    // If it starts with ".." or is absolute, it's outside root.
    if (rel_to_root.empty()) {
        resolved = candidate;
        return true;
    }
    if (rel_to_root.is_absolute()) {
        return false;
    }
    auto rel_str = rel_to_root.generic_string();
    if (rel_str.size() >= 2 && rel_str[0] == '.' && rel_str[1] == '.') {
        return false;
    }

    resolved = candidate;
    return true;
}

void render_directory_listing(const fs::path &root, const fs::path &dir, const std::string &req_path, httplib::Response &res) {
    std::stringstream ss;
    ss << "<html><body><h1>Index of " << html_escape(req_path) << "</h1><ul>";
    if (req_path != "/") {
        auto parent = req_path;
        if (!parent.empty() && parent.back() == '/') parent.pop_back();
        auto pos = parent.find_last_of('/');
        std::string up = "/";
        if (pos != std::string::npos && pos > 0) {
            up = parent.substr(0, pos);
        }
        ss << "<li><a href=\"" << html_escape(url_encode(up)) << "\">..</a></li>";
    }
    for (const auto &entry : fs::directory_iterator(dir)) {
        std::string name = entry.path().filename().string();
        std::string link = req_path;
        if (link.empty() || link.back() != '/') link += "/";
        link += name;
        if (entry.is_directory()) link += "/";
        ss << "<li><a href=\"" << html_escape(url_encode(link)) << "\">" << html_escape(name) << (entry.is_directory() ? "/" : "") << "</a></li>";
    }
    ss << "</ul></body></html>";
    res.set_content(ss.str(), "text/html");
}

void rpack_serve_root(const fs::path &root, int port) {
    httplib::Server svr;

    auto parse_depth = [](const httplib::Request &) -> int {
        // Force depth=1 always (immediate children only)
        return 1;
    };

    auto append_entry = [](std::stringstream &ss, const fs::path &p, const std::string &req_p, bool dir_flag) {
        uint64_t size = 0;
        if (!dir_flag) {
            std::error_code sec;
            size = fs::file_size(p, sec);
        }
        ss << "  <d:response>\n";
        ss << "    <d:href>" << html_escape(url_encode(req_p)) << "</d:href>\n";
        ss << "    <d:propstat>\n";
        ss << "      <d:prop>\n";
        ss << "        <d:resourcetype>";
        if (dir_flag) ss << "<d:collection/>";
        ss << "</d:resourcetype>\n";
        ss << "        <d:getcontentlength>" << size << "</d:getcontentlength>\n";
        ss << "      </d:prop>\n";
        ss << "      <d:status>HTTP/1.1 200 OK</d:status>\n";
        ss << "    </d:propstat>\n";
        ss << "  </d:response>\n";
    };

    auto handle_propfind = [root, parse_depth, append_entry](const httplib::Request &req, httplib::Response &res) -> httplib::Server::HandlerResponse {
        auto extract_path = [](const httplib::Request &r) {
            if (!r.path.empty()) return r.path;
            // Fallback: derive from target if path is empty
            std::string t = r.target;
            if (t.empty()) return std::string("/");
            auto qpos = t.find('?');
            if (qpos != std::string::npos) t = t.substr(0, qpos);
            if (t.empty()) t = "/";
            return t;
        };

        std::string path = extract_path(req);
        if (path.empty()) path = "/";
        std::cout << "[PROPFIND] target=" << req.target << "\n";
        std::cout << "[PROPFIND] path=" << path << "\n";
        std::cout << "[PROPFIND] headers:\n";
        std::cout << "  (total " << req.headers.size() << " headers)\n";
        for (const auto &kv : req.headers) {
            std::cout << "  " << kv.first << ": " << kv.second << "\n";
        }
        fs::path resolved;
        if (!safe_resolve(root, path.substr(1), resolved)) {
            res.status = 403;
            res.set_content("Forbidden", "text/plain");
            return httplib::Server::HandlerResponse::Handled;
        }

        std::error_code ec;
        bool is_dir = fs::is_directory(resolved, ec);
        bool exists = fs::exists(resolved, ec);
        if (!exists) {
            res.status = 404;
            res.set_content("Not found", "text/plain");
            return httplib::Server::HandlerResponse::Handled;
        }

        int depth = parse_depth(req);
        std::cout << "[PROPFIND] depth=" << depth << "\n";

        auto href_for = [](const std::string &p, bool dir) {
            std::string href = p;
            if (href.empty()) href = "/";
            if (dir && href.back() != '/') href += "/";
            return href;
        };

        std::stringstream ss;
        ss << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n";
        ss << "<d:multistatus xmlns:d=\"DAV:\">\n";

        append_entry(ss, resolved, href_for(path, is_dir), is_dir);

        if (is_dir && (depth > 0 || depth == -1)) {
            struct Item {
                fs::path dir;
                std::string href_prefix;  // always ends with '/'
                int depth_left;           // -1 for infinity, >=0 otherwise
            };
            std::vector<Item> stack;
            int next_depth = depth == -1 ? -1 : depth - 1;
            stack.push_back({resolved, href_for(path, true), next_depth});

            while (!stack.empty()) {
                Item cur = stack.back();
                stack.pop_back();

                for (const auto &entry : fs::directory_iterator(cur.dir)) {
                    bool child_dir = entry.is_directory();
                    std::string child_href = cur.href_prefix;
                    child_href += entry.path().filename().string();
                    if (child_dir) child_href += "/";

                    append_entry(ss, entry.path(), child_href, child_dir);

                    if (child_dir && (cur.depth_left > 0 || cur.depth_left == -1)) {
                        int nd = cur.depth_left == -1 ? -1 : cur.depth_left - 1;
                        stack.push_back({entry.path(), child_href, nd});
                    }
                }
            }
        }

        ss << "</d:multistatus>\n";
        res.status = 207;
        const auto body = ss.str();
        res.set_header("Content-Type", "application/xml");
        res.set_header("Content-Length", std::to_string(body.size()));
        res.set_content(body, "application/xml");
        std::cout << "[PROPFIND] responded with " << body.size() << " bytes\n";
        return httplib::Server::HandlerResponse::Handled;
    };

    svr.set_logger([](const httplib::Request &req, const httplib::Response &res) {
        std::cout << "[HTTP] " << req.method << " " << req.path << " -> " << res.status << " (" << res.body.size() << " bytes)\n";
    });

    svr.set_pre_routing_handler([handle_propfind](const httplib::Request &req, httplib::Response &res) -> httplib::Server::HandlerResponse {
        if (req.method == "PROPFIND" ||
            (req.has_header("X-HTTP-Method-Override") &&
             req.get_header_value("X-HTTP-Method-Override") == "PROPFIND")) {
            return handle_propfind(req, res);
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });

    svr.set_error_handler([handle_propfind](const httplib::Request &req, httplib::Response &res) {
        if (req.method == "PROPFIND" && res.status == 400) {
            // Try to serve as PROPFIND even if main routing rejected it.
            handle_propfind(req, res);
            return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });

    // cpp-httplib routes HEAD requests to GET handlers (and strips the body),
    // so a single handler covers both methods.
    svr.Get(".*", [root](const httplib::Request &req, httplib::Response &res) {
        const bool head_only = req.method == "HEAD";
        std::string path = req.path;
        if (path.empty()) path = "/";
        fs::path resolved;
        if (!safe_resolve(root, path.substr(1), resolved)) {
            res.status = 403;
            if (!head_only) res.set_content("Forbidden", "text/plain");
            return;
        }
        std::error_code ec;
        if (fs::is_directory(resolved, ec)) {
            if (head_only) {
                res.status = 200;
                res.set_header("Content-Type", "text/html");
            } else {
                render_directory_listing(root, resolved, path, res);
            }
            return;
        }
        if (!fs::exists(resolved, ec) || !fs::is_regular_file(resolved, ec)) {
            if (try_serve_raw_member(root, req, res, head_only)) {
                return;
            }
            res.status = 404;
            if (!head_only) res.set_content("Not found", "text/plain");
            return;
        }
        serve_file_response(resolved, req, res, head_only);
    });

    std::cout << "Serving " << root << " on port " << port << " ... (Ctrl+C to stop)\n";
    svr.listen("0.0.0.0", port);
}

int rpack_run_process(const std::vector<std::string> &args) {
    if (args.empty()) return 1;

    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (const auto &arg : args) {
        argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);

    pid_t pid;
    int spawn_rc = posix_spawnp(&pid, args[0].c_str(), nullptr, nullptr, argv.data(), environ);
    if (spawn_rc != 0) {
        std::cerr << "Failed to start process " << args[0] << ": " << strerror(spawn_rc) << "\n";
        return 1;
    }

    int status = 0;
    if (waitpid(pid, &status, 0) == -1) {
        std::cerr << "Failed waiting for process " << args[0] << ".\n";
        return 1;
    }

    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        std::cerr << args[0] << " terminated by signal " << WTERMSIG(status) << "\n";
    } else {
        std::cerr << args[0] << " ended abnormally.\n";
    }
    return 1;
}

bool is_valid_segment(const std::string &s) {
    return !s.empty() && s.find('/') == std::string::npos && s.find('\\') == std::string::npos &&
           s.find("..") == std::string::npos;
}

struct VersionInfo {
    std::string name;
    std::optional<uint64_t> compressed_bytes;
    std::optional<uint64_t> uncompressed_bytes;
};

struct PackageInfo {
    std::string name;
    std::vector<VersionInfo> versions;
};

struct ProjectInfo {
    std::string name;
    std::vector<PackageInfo> packages;
};

static std::string format_byte_size_short(uint64_t bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int unit = 0;
    double size = static_cast<double>(bytes);
    while (size >= 1024.0 && unit < 4) {
        size /= 1024.0;
        ++unit;
    }
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2) << size << " " << units[unit];
    return oss.str();
}

static std::string format_compression_ratio(uint64_t uncompressed, uint64_t compressed) {
    if (compressed == 0) {
        return "-";
    }
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2)
        << (static_cast<double>(uncompressed) / compressed) << "x";
    return oss.str();
}

struct ListColumnWidths {
    size_t version_name = 0;
    size_t compressed = 10;
    size_t ratio = 6;
};

static ListColumnWidths compute_list_column_widths(const std::vector<ProjectInfo>& projects) {
    ListColumnWidths widths;
    for (const auto& proj : projects) {
        for (const auto& pkg : proj.packages) {
            for (const auto& version : pkg.versions) {
                widths.version_name = std::max(widths.version_name, version.name.size());
                if (version.compressed_bytes && version.uncompressed_bytes) {
                    const std::string size_str = format_byte_size_short(*version.compressed_bytes);
                    const std::string ratio_str =
                        format_compression_ratio(*version.uncompressed_bytes, *version.compressed_bytes);
                    widths.compressed = std::max(widths.compressed, size_str.size());
                    widths.ratio = std::max(widths.ratio, ratio_str.size());
                }
            }
        }
    }
    widths.version_name = std::max(widths.version_name, std::string("VERSION").size());
    widths.compressed = std::max(widths.compressed, std::string("COMPRESSED").size());
    widths.ratio = std::max(widths.ratio, std::string("RATIO").size());
    return widths;
}

static void print_long_list_header(const ListColumnWidths& widths) {
    constexpr size_t k_version_line_prefix = 12;
    std::cout << std::string(k_version_line_prefix, ' ') << std::left << std::setw(widths.version_name)
              << "VERSION" << "  " << std::right << std::setw(widths.compressed) << "COMPRESSED"
              << "  " << std::setw(widths.ratio) << "RATIO" << "\n";
}

static VersionInfo read_version_info(const fs::path& version_dir, bool long_list) {
    VersionInfo version;
    version.name = version_dir.filename().string();
    if (!long_list) {
        return version;
    }

    const std::string metadata = capsule::read_metadata_file_text(version_dir);
    if (metadata.empty()) {
        return version;
    }

    if (auto compressed = read_json_uint64_field(metadata, "compressed_bytes")) {
        version.compressed_bytes = *compressed;
    }
    if (auto uncompressed = read_json_uint64_field(metadata, "uncompressed_bytes")) {
        version.uncompressed_bytes = *uncompressed;
    }
    return version;
}

static void print_version_line(const std::string& prefix, const char* branch,
                               const VersionInfo& version, bool long_list,
                               const ListColumnWidths& widths) {
    std::cout << prefix << branch;
    if (!long_list) {
        std::cout << version.name << "\n";
        return;
    }

    std::cout << std::left << std::setw(widths.version_name) << version.name;
    if (version.compressed_bytes && version.uncompressed_bytes) {
        const std::string size_str = format_byte_size_short(*version.compressed_bytes);
        const std::string ratio_str =
            format_compression_ratio(*version.uncompressed_bytes, *version.compressed_bytes);
        std::cout << "  " << std::right << std::setw(widths.compressed) << size_str << "  "
                  << std::setw(widths.ratio) << ratio_str << "\n";
    } else {
        std::cout << "  (no size stats)\n";
    }
}

int rpack_list_packages(const fs::path &root,
                  const std::optional<std::string> &project_filter,
                  const std::optional<std::string> &package_filter,
                  bool long_list) {
    if (!fs::exists(root) || !fs::is_directory(root)) {
        std::cerr << "software-root does not exist or is not a directory: " << root << "\n";
        return 1;
    }

    std::vector<ProjectInfo> projects;

    auto collect_versions = [long_list](const fs::path &pkg_path) {
        std::vector<VersionInfo> versions;
        for (const auto &entry : fs::directory_iterator(pkg_path)) {
            if (entry.is_directory()) {
                versions.push_back(read_version_info(entry.path(), long_list));
            }
        }
        std::sort(versions.begin(), versions.end(),
                  [](const VersionInfo& a, const VersionInfo& b) { return a.name < b.name; });
        return versions;
    };

    if (project_filter) {
        fs::path project_path = root / *project_filter;
        if (!fs::exists(project_path) || !fs::is_directory(project_path)) {
            std::cerr << "Project not found: " << *project_filter << "\n";
            return 1;
        }

        ProjectInfo proj;
        proj.name = *project_filter;

        if (package_filter) {
            fs::path pkg_path = project_path / *package_filter;
            if (!fs::exists(pkg_path) || !fs::is_directory(pkg_path)) {
                std::cerr << "Package not found under project '" << *project_filter << "': " << *package_filter << "\n";
                return 1;
            }
            proj.packages.push_back({*package_filter, collect_versions(pkg_path)});
        } else {
            for (const auto &pkg_entry : fs::directory_iterator(project_path)) {
                if (!pkg_entry.is_directory()) continue;
                PackageInfo p;
                p.name = pkg_entry.path().filename().string();
                p.versions = collect_versions(pkg_entry.path());
                proj.packages.push_back(std::move(p));
            }
            std::sort(proj.packages.begin(), proj.packages.end(),
                      [](const auto &a, const auto &b) { return a.name < b.name; });
        }
        projects.push_back(std::move(proj));
    } else {
        for (const auto &project_entry : fs::directory_iterator(root)) {
            if (!project_entry.is_directory()) continue;
            ProjectInfo proj;
            proj.name = project_entry.path().filename().string();
            for (const auto &pkg_entry : fs::directory_iterator(project_entry.path())) {
                if (!pkg_entry.is_directory()) continue;
                PackageInfo p;
                p.name = pkg_entry.path().filename().string();
                p.versions = collect_versions(pkg_entry.path());
                proj.packages.push_back(std::move(p));
            }
            std::sort(proj.packages.begin(), proj.packages.end(),
                      [](const auto &a, const auto &b) { return a.name < b.name; });
            projects.push_back(std::move(proj));
        }
        std::sort(projects.begin(), projects.end(),
                  [](const auto &a, const auto &b) { return a.name < b.name; });
    }

    if (projects.empty()) {
        std::cout << "No projects found under " << root << "\n";
        return 0;
    }

    std::cout << "software-root: " << root << "\n";
    const ListColumnWidths column_widths =
        long_list ? compute_list_column_widths(projects) : ListColumnWidths{};
    if (long_list) {
        print_long_list_header(column_widths);
    }
    for (size_t pi = 0; pi < projects.size(); ++pi) {
        bool last_project = (pi + 1 == projects.size());
        const auto &proj = projects[pi];
        std::cout << (last_project ? "`-- " : "|-- ") << proj.name << "\n";
        std::string proj_prefix = last_project ? "    " : "|   ";
        if (proj.packages.empty()) {
            std::cout << proj_prefix << "`-- (no packages)\n";
            continue;
        }
        for (size_t pk = 0; pk < proj.packages.size(); ++pk) {
            bool last_pkg = (pk + 1 == proj.packages.size());
            const auto &pkg = proj.packages[pk];
            std::cout << proj_prefix << (last_pkg ? "`-- " : "|-- ") << pkg.name << "\n";
            std::string pkg_prefix = proj_prefix + (last_pkg ? "    " : "|   ");
            if (pkg.versions.empty()) {
                std::cout << pkg_prefix << "`-- (no versions)\n";
                continue;
            }
            for (size_t vi = 0; vi < pkg.versions.size(); ++vi) {
                bool last_ver = (vi + 1 == pkg.versions.size());
                print_version_line(pkg_prefix, last_ver ? "`-- " : "|-- ", pkg.versions[vi],
                                   long_list, column_widths);
            }
        }
    }
    return 0;
}

static void remove_empty_parents(const fs::path& start, const fs::path& stop_at) {
    fs::path cur = start;
    std::error_code ec;
    while (!cur.empty() && cur != stop_at) {
        if (!fs::is_directory(cur, ec) || ec) {
            break;
        }
        if (!fs::is_empty(cur, ec) || ec) {
            break;
        }
        fs::remove(cur, ec);
        cur = cur.parent_path();
    }
}

int rpack_delete_package(const fs::path& root,
                         const std::string& project,
                         const std::optional<std::string>& package,
                         const std::optional<std::string>& version) {
    if (!is_valid_segment(project)) {
        std::cerr << "Invalid project name: " << project << "\n";
        return 1;
    }
    if (package && !is_valid_segment(*package)) {
        std::cerr << "Invalid package name: " << *package << "\n";
        return 1;
    }
    if (version) {
        if (!package) {
            std::cerr << "Package name is required when deleting a version.\n";
            return 1;
        }
        if (!is_valid_segment(*version)) {
            std::cerr << "Invalid version name: " << *version << "\n";
            return 1;
        }
    }

    if (!fs::exists(root) || !fs::is_directory(root)) {
        std::cerr << "software-root does not exist or is not a directory: " << root << "\n";
        return 1;
    }

    fs::path rel = project;
    if (package) {
        rel /= *package;
    }
    if (version) {
        rel /= *version;
    }

    fs::path target;
    if (!safe_resolve(root, rel.generic_string(), target)) {
        std::cerr << "Refusing to delete path outside software-root.\n";
        return 1;
    }

    std::error_code ec;
    if (!fs::exists(target, ec) || ec) {
        if (version) {
            std::cerr << "Version not found: " << project << "/" << *package << "/" << *version << "\n";
        } else if (package) {
            std::cerr << "Package not found under project '" << project << "': " << *package << "\n";
        } else {
            std::cerr << "Project not found: " << project << "\n";
        }
        return 1;
    }

    if (!fs::remove_all(target, ec) || ec) {
        std::cerr << "Failed to delete " << target << ": " << ec.message() << "\n";
        return 1;
    }

    remove_empty_parents(target.parent_path(), root);
    std::cout << "Removed " << target << "\n";
    return 0;
}

bool is_valid_source(const std::string& src, std::string* error) {
    if (is_http_url(src)) {
        if (!is_package_source_uri(src)) {
            if (error) {
                *error = "HTTP(S) source must point to a tar/tar.gz or rpm file (by URL suffix).";
            }
            return false;
        }
        return true;
    }
    if (is_package_source_uri(src)) {
        const fs::path path(src);
        std::error_code ec;
        if (!fs::exists(path, ec) || fs::is_directory(path, ec)) {
            if (error) {
                *error = "Package file does not exist: " + src;
            }
            return false;
        }
        return true;
    }
    const fs::path path(src);
    std::error_code ec;
    if (!fs::exists(path, ec) || !fs::is_directory(path, ec)) {
        if (error) {
            *error = "Source must be a directory, package archive, or http(s) URL: " + src;
        }
        return false;
    }
    return true;
}

std::string resolve_sibling_executable(const char* argv0, const char* env_var,
                                       const char* default_name, const char* sibling_name) {
    if (const char* env = std::getenv(env_var)) {
        if (env[0] != '\0') {
            return env;
        }
    }
    std::error_code ec;
    fs::path self(argv0);
    if (self.is_relative()) {
        self = fs::absolute(self, ec);
    }
    if (!ec) {
        const fs::path sibling = self.parent_path() / sibling_name;
        if (fs::exists(sibling, ec) && fs::is_regular_file(sibling, ec)) {
            return sibling.string();
        }
    }
    return default_name;
}

std::string resolve_hpack_executable(const char* argv0) {
    return resolve_sibling_executable(argv0, "HPACK", "hpack", "hpack");
}

std::string resolve_hdup_executable(const char* argv0) {
    return resolve_sibling_executable(argv0, "HDUP", "hdup", "hdup");
}

int rpack_create_package(const fs::path &root, const char* argv0, const std::string &src_tree, const std::string &project,
                   const std::string &pkg, const std::string &version, uint64_t min_size_bytes,
                   bool capsule_mode, bool debug_mode, bool run_dedup_after_hpack) {
    if (!is_valid_segment(project) || !is_valid_segment(pkg) || !is_valid_segment(version)) {
        std::cerr << "Project, package, and version must not be empty and cannot contain '/', '\\', or '..'.\n";
        return 1;
    }

    std::string source_error;
    if (!is_valid_source(src_tree, &source_error)) {
        std::cerr << source_error << "\n";
        return 1;
    }

    if (!fs::exists(root) || !fs::is_directory(root)) {
        std::cerr << "software-root does not exist or is not a directory: " << root << "\n";
        return 1;
    }

    fs::path project_dir = root / project;
    fs::path pkg_dir = project_dir / pkg;
    fs::path version_dir = pkg_dir / version;

    if (fs::exists(version_dir)) {
        std::cerr << "Target version directory already exists: " << version_dir << "\n";
        return 1;
    }

    std::error_code ec;
    fs::create_directories(pkg_dir, ec);
    if (ec) {
        std::cerr << "Failed to create package directory " << pkg_dir << ": " << ec.message() << "\n";
        return 1;
    }

    const std::string hpack_bin = resolve_hpack_executable(argv0);
    std::vector<std::string> args = {
        hpack_bin,
        src_tree,
        (pkg_dir.string() + "/"),
        version,
        "--min-size=" + std::to_string(min_size_bytes),
    };

    if (debug_mode) {
        args.push_back("--debug");
    }
    if (capsule_mode) {
        args.push_back("--capsule");
    }

    std::cout << "Running hpack into " << version_dir << " (min-size="
              << min_size_bytes << " bytes)...\n";
    int rc = rpack_run_process(args);
    if (rc != 0) {
        std::cerr << "hpack failed with exit code " << rc << "\n";
        return rc;
    }

    if (run_dedup_after_hpack) {
        const std::string hdup_bin = resolve_hdup_executable(argv0);
        std::vector<std::string> dedup_args = {
            hdup_bin,
            (pkg_dir.string() + "/"),
            version,
            "--apply",
        };
        if (debug_mode) {
            dedup_args.push_back("--verbose");
        }
        std::cout << "Running hdup --apply on " << version_dir << "...\n";
        rc = rpack_run_process(dedup_args);
        if (rc != 0) {
            std::cerr << "hdup failed with exit code " << rc << "\n";
            return rc;
        }
    }

    std::cout << "Package created at " << version_dir << "\n";
    return 0;
}

int rpack_umount(const std::string& mountpoint) {
    std::string cmd = "fusermount3 -u '" + mountpoint + "' 2>/dev/null || umount '" + mountpoint + "'";
    int rc = std::system(cmd.c_str());
    if (rc != 0) {
        std::cerr << "Failed to unmount " << mountpoint << " (rc=" << rc << ")\n";
        return 1;
    }
    return 0;
}
