#include "xrdcl_prepare.hh"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>

#ifdef HAVE_XRDCL_STORAGE
#include <XrdCl/XrdClDefaultEnv.hh>
#include <XrdCl/XrdClFileSystem.hh>
#endif

namespace {

#ifdef HAVE_XRDCL_STORAGE
std::atomic<bool> g_xrdcl_client_used{false};
#endif

std::string format_elapsed(std::chrono::steady_clock::duration duration) {
    using namespace std::chrono;
    const auto total_seconds = duration_cast<seconds>(duration).count();
    const long minutes = total_seconds / 60;
    const long seconds = total_seconds % 60;
    if (minutes > 0) {
        return std::to_string(minutes) + "m " + std::to_string(seconds) + "s";
    }
    return std::to_string(seconds) + "s";
}

#ifdef HAVE_XRDCL_STORAGE
bool xrdcl_stat_offline(XrdCl::FileSystem& fs, const std::string& path, bool* offline_out) {
    XrdCl::StatInfo* info = nullptr;
    const XrdCl::XRootDStatus st = fs.Stat(path, info);
    if (!st.IsOK() || info == nullptr) {
        std::cerr << "XRootD stat failed for " << xrdcl_redact_authz(path) << ": "
                  << st.GetErrorMessage() << "\n";
        return false;
    }
    *offline_out = info->TestFlags(XrdCl::StatInfo::Offline);
    delete info;
    return true;
}

std::chrono::seconds prepare_poll_interval() {
    const char* env = std::getenv("HPACK_XRDCL_PREPARE_POLL_SEC");
    if (env == nullptr || env[0] == '\0') {
        return std::chrono::seconds(5);
    }
    try {
        const long sec = std::stol(env);
        if (sec > 0) {
            return std::chrono::seconds(sec);
        }
    } catch (...) {
    }
    return std::chrono::seconds(5);
}

std::chrono::seconds prepare_report_interval() {
    const char* env = std::getenv("HPACK_XRDCL_PREPARE_REPORT_SEC");
    if (env == nullptr || env[0] == '\0') {
        return std::chrono::seconds(10);
    }
    try {
        const long sec = std::stol(env);
        if (sec > 0) {
            return std::chrono::seconds(sec);
        }
    } catch (...) {
    }
    return std::chrono::seconds(10);
}
#endif

}  // namespace

namespace {

std::string g_xrdcl_authz_token;

bool query_has_authz(const std::string& url) {
    const auto qpos = url.find('?');
    if (qpos == std::string::npos) {
        return false;
    }
    const std::string query = url.substr(qpos + 1);
    size_t start = 0;
    while (start <= query.size()) {
        const auto amp = query.find('&', start);
        const std::string part =
            query.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
        if (part == "authz" || part.rfind("authz=", 0) == 0) {
            return true;
        }
        if (amp == std::string::npos) {
            break;
        }
        start = amp + 1;
    }
    return false;
}

std::string append_authz_query(const std::string& url, const std::string& token) {
    if (token.empty() || query_has_authz(url)) {
        return url;
    }
    if (url.find('?') == std::string::npos) {
        return url + "?authz=" + token;
    }
    if (!url.empty() && (url.back() == '?' || url.back() == '&')) {
        return url + "authz=" + token;
    }
    return url + "&authz=" + token;
}

}  // namespace

void xrdcl_set_authz_token(std::string token) {
    g_xrdcl_authz_token = std::move(token);
}

const std::string& xrdcl_authz_token() {
    return g_xrdcl_authz_token;
}

std::string xrdcl_url_with_authz(const std::string& url) {
    if (g_xrdcl_authz_token.empty()) {
        return url;
    }
    if (url.rfind("root://", 0) != 0 && url.rfind("xrd://", 0) != 0) {
        return url;
    }
    return append_authz_query(url, g_xrdcl_authz_token);
}

std::string xrdcl_path_with_authz(const std::string& path) {
    if (g_xrdcl_authz_token.empty()) {
        return path;
    }
    return append_authz_query(path, g_xrdcl_authz_token);
}

std::string xrdcl_redact_authz(const std::string& url) {
    const auto qpos = url.find('?');
    if (qpos == std::string::npos) {
        return url;
    }
    const auto pos = url.find("authz=", qpos);
    if (pos == std::string::npos) {
        return url;
    }
    std::string out = url.substr(0, pos + 6);
    out += "<redacted>";
    const auto end = url.find('&', pos + 6);
    if (end != std::string::npos) {
        out += url.substr(end);
    }
    return out;
}

bool parse_authz_cli_arg(const std::string& arg, bool* error) {
    constexpr const char* kPrefix = "--authz=";
    constexpr size_t kPrefixLen = 8;
    if (arg.rfind(kPrefix, 0) != 0) {
        return false;
    }
    const std::string value = arg.substr(kPrefixLen);
    if (value.empty()) {
        std::cerr << "Error: --authz requires a token.\n";
        if (error != nullptr) {
            *error = true;
        }
        return true;
    }
    if (!g_xrdcl_authz_token.empty() && g_xrdcl_authz_token != value) {
        std::cerr << "Error: --authz specified more than once with different tokens.\n";
        if (error != nullptr) {
            *error = true;
        }
        return true;
    }
    g_xrdcl_authz_token = value;
    return true;
}

void xrdcl_note_client_use() {
#ifdef HAVE_XRDCL_STORAGE
    g_xrdcl_client_used.store(true, std::memory_order_relaxed);
#endif
}

bool xrdcl_client_was_used() {
#ifdef HAVE_XRDCL_STORAGE
    return g_xrdcl_client_used.load(std::memory_order_relaxed);
#else
    return false;
#endif
}

void xrdcl_client_shutdown() {
    std::fflush(stdout);
    std::fflush(stderr);
}

[[noreturn]] void xrdcl_client_exit(int exit_code) {
    xrdcl_client_shutdown();
    std::_Exit(exit_code);
}

bool xrdcl_prepare_file_online(const std::string& url_path) {
#ifndef HAVE_XRDCL_STORAGE
    (void)url_path;
    return true;
#else
    if (url_path.rfind("root://", 0) != 0 && url_path.rfind("xrd://", 0) != 0) {
        return true;
    }

    xrdcl_note_client_use();

    XrdCl::URL url(url_path);
    if (!url.IsValid()) {
        std::cerr << "Invalid XRootD URL: " << xrdcl_redact_authz(url_path) << "\n";
        return false;
    }

    const std::string raw_path = url.GetPath();
    if (raw_path.empty()) {
        std::cerr << "XRootD URL has no path: " << xrdcl_redact_authz(url_path) << "\n";
        return false;
    }
    const std::string stat_path = xrdcl_path_with_authz(raw_path);

    XrdCl::FileSystem fs(url);

    bool offline = false;
    if (!xrdcl_stat_offline(fs, stat_path, &offline)) {
        return false;
    }
    if (!offline) {
        return true;
    }

    std::cout << "File is offline (tape): " << xrdcl_redact_authz(url_path) << "\n";
    std::cout << "Requesting prepare (stage)...\n";

    std::vector<std::string> files{stat_path};
    XrdCl::Buffer* response = nullptr;
    const XrdCl::XRootDStatus prep =
        fs.Prepare(files, XrdCl::PrepareFlags::Stage, 2, response);
    if (response != nullptr) {
        delete response;
    }
    if (!prep.IsOK()) {
        std::cerr << "XRootD prepare failed for " << xrdcl_redact_authz(url_path) << ": "
                  << prep.GetErrorMessage() << "\n";
        return false;
    }

    const auto poll_interval = prepare_poll_interval();
    const auto report_interval = prepare_report_interval();
    const auto wait_start = std::chrono::steady_clock::now();
    auto last_report = wait_start;

    while (true) {
        std::this_thread::sleep_for(poll_interval);

        if (!xrdcl_stat_offline(fs, stat_path, &offline)) {
            return false;
        }
        if (!offline) {
            const auto elapsed = std::chrono::steady_clock::now() - wait_start;
            std::cout << "File is online after waiting " << format_elapsed(elapsed) << ".\n";
            return true;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now - last_report >= report_interval) {
            std::cout << "Waiting for tape staging... elapsed "
                      << format_elapsed(now - wait_start) << "\n" << std::flush;
            last_report = now;
        }
    }
#endif
}
