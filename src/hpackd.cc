#include "hpackd_config.hh"

#include "archive_paths.hh"
#include "storage_backend.hh"

#include <unistd.h>
#include <sys/wait.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <mutex>
#include <queue>
#include <sstream>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::mutex g_log_mutex;
fs::path g_log_file;
bool g_dry_run = false;
bool g_force = false;
std::string g_source_filter;

void log_line(const std::string& message) {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    localtime_r(&t, &tm);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);

    const std::string line = std::string("[") + ts + "] " + message + "\n";
    {
        std::lock_guard<std::mutex> lock(g_log_mutex);
        std::cerr << line;
        if (!g_log_file.empty()) {
            std::ofstream out(g_log_file, std::ios::app);
            if (out) {
                out << line;
            }
        }
    }
}

std::string backup_kind_name(HpackdBackupKind kind) {
    return kind == HpackdBackupKind::Full ? "full" : "incremental";
}

bool is_remote_prefix(const std::string& prefix) {
    return prefix.rfind("root://", 0) == 0 || prefix.rfind("xrd://", 0) == 0 ||
           prefix.rfind("s3://", 0) == 0;
}

std::vector<std::string> build_hpack_argv(const HpackdConfig& config, const HpackdBackupPlan& plan) {
    std::vector<std::string> argv;
    argv.push_back(config.hpack_path);
    argv.push_back(plan.source_dir.string());
    argv.push_back(plan.archive_prefix);
    argv.push_back(plan.archive_name);
    argv.push_back("-f");
    argv.push_back("-j");

    const bool remote = plan.options.remote.value_or(config.default_remote) ||
                        is_remote_prefix(plan.archive_prefix);
    if (remote) {
        argv.push_back("--remote");
    }

    const std::optional<std::string> zip_prefix =
        plan.options.zip_prefix ? plan.options.zip_prefix : config.default_zip_prefix;
    if (zip_prefix && !zip_prefix->empty()) {
        argv.push_back("--zip-prefix=" + *zip_prefix);
    }

    if (plan.options.storage_backend) {
        argv.push_back("--storage-backend=" + *plan.options.storage_backend);
    } else if (config.default_storage_backend) {
        argv.push_back("--storage-backend=" + *config.default_storage_backend);
    }

    if (plan.options.volume_size) {
        argv.push_back("--volume-size=" + *plan.options.volume_size);
    }
    if (plan.options.min_size) {
        argv.push_back("--min-size=" + std::to_string(*plan.options.min_size));
    }
    if (plan.options.zstd_level) {
        argv.push_back("--zstd-level=" + std::to_string(*plan.options.zstd_level));
    }

    if (plan.kind == HpackdBackupKind::Incremental) {
        argv.push_back("--ref");
        argv.push_back(plan.ref_prefix);
        argv.push_back(plan.ref_name);
    }

    return argv;
}

int run_hpack(const std::vector<std::string>& args) {
    if (args.empty()) {
        return 1;
    }

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& arg : args) {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) {
        return 1;
    }
    if (pid == 0) {
        execvp(argv[0], argv.data());
        _exit(127);
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        return 1;
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return 1;
}

bool run_backup_plan(const HpackdConfig& config, const HpackdBackupPlan& plan) {
    const auto args = build_hpack_argv(config, plan);
    std::ostringstream cmd;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) {
            cmd << ' ';
        }
        cmd << args[i];
    }

    if (!validate_archive_name(plan.archive_name)) {
        log_line("Invalid archive name generated for " + plan.source_dir.string());
        return false;
    }

    log_line("Starting " + backup_kind_name(plan.kind) + " backup for " +
             plan.source_dir.string() + " -> " + plan.archive_prefix + plan.archive_name);
    log_line("Command: " + cmd.str());

    if (g_dry_run) {
        return true;
    }

    const int rc = run_hpack(args);
    if (rc != 0) {
        log_line("Backup failed for " + plan.source_dir.string() + " (exit " +
                 std::to_string(rc) + ")");
        return false;
    }

    HpackdState state;
    load_hpackd_state(plan.source_dir, state);
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    const std::string now_text = buf;

    state.last_run_time = now_text;
    state.last_archive_prefix = plan.archive_prefix;
    state.last_archive_name = plan.archive_name;
    if (plan.kind == HpackdBackupKind::Full) {
        state.last_full_time = now_text;
        state.last_full_archive_name = plan.archive_name;
    } else if (state.last_full_archive_name.empty()) {
        state.last_full_archive_name = plan.ref_name;
    }

    if (!save_hpackd_state(plan.source_dir, state)) {
        log_line("Warning: backup succeeded but failed to write " +
                 (plan.source_dir / ".hpackd.json").string());
    }

    log_line("Completed " + backup_kind_name(plan.kind) + " backup for " +
             plan.source_dir.string());
    return true;
}

void print_usage(const char* prog) {
    std::cerr << "Usage: " << prog << " [-c /etc/hpackd.conf] [-n] [-f] [--source PATH]\n"
              << "\n"
              << "HPACK backup agent. Reads JSON configuration, discovers POSIX source\n"
              << "directories, schedules full/incremental backups, and runs hpack in\n"
              << "parallel.\n"
              << "\n"
              << "Options:\n"
              << "  -c PATH     Configuration file (default: /etc/hpackd.conf)\n"
              << "  -n          Dry run: log planned backups without executing hpack\n"
              << "  -f, --force Run backups even when intervals are not due\n"
              << "  --source P  Restrict to this source directory or configured pattern\n"
              << "  -h          Show this help\n";
}

bool source_matches_filter(const HpackdResolvedPath& entry, const std::string& filter) {
    if (filter.empty()) {
        return true;
    }
    return entry.source_dir == fs::path(filter) || entry.options.source_pattern == filter;
}

}  // namespace

int main(int argc, char* argv[]) {
    fs::path config_path = "/etc/hpackd.conf";
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        }
        if (arg == "-n" || arg == "--dry-run") {
            g_dry_run = true;
            continue;
        }
        if (arg == "-f" || arg == "--force") {
            g_force = true;
            continue;
        }
        if (arg == "--source") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --source requires a path argument\n";
                return 1;
            }
            g_source_filter = argv[++i];
            continue;
        }
        if (arg.rfind("--source=", 0) == 0) {
            g_source_filter = arg.substr(9);
            continue;
        }
        if (arg == "-c" || arg == "--config") {
            if (i + 1 >= argc) {
                std::cerr << "Error: -c requires a path argument\n";
                return 1;
            }
            config_path = argv[++i];
            continue;
        }
        std::cerr << "Unknown option: " << arg << "\n";
        print_usage(argv[0]);
        return 1;
    }

    HpackdConfig config;
    std::string error;
    if (!load_hpackd_config(config_path, config, error)) {
        std::cerr << "Error: " << error << "\n";
        return 1;
    }

    g_log_file = config.log_file;
    if (!config.enabled) {
        log_line("hpackd disabled in configuration (" + config_path.string() + ")");
        return 0;
    }

    log_line("hpackd starting (config=" + config_path.string() + ", parallelism=" +
             std::to_string(config.parallelism) +
             (g_force ? ", force=true" : "") + ")");

    auto resolved = expand_hpackd_paths(config, error);
    if (!error.empty()) {
        log_line("Error: " + error);
        return 1;
    }

    std::vector<HpackdBackupPlan> plans;
    for (const auto& entry : resolved) {
        if (entry.options.enabled.has_value() && !*entry.options.enabled) {
            log_line("Skipping " + entry.source_dir.string() + " (disabled)");
            continue;
        }
        if (!source_matches_filter(entry, g_source_filter)) {
            continue;
        }
        HpackdState state;
        load_hpackd_state(entry.source_dir, state);
        if (auto plan = plan_backup(entry, config, state, g_force)) {
            plans.push_back(*plan);
        } else {
            log_line("Skipping " + entry.source_dir.string() + " (not due yet)");
        }
    }

    if (!g_source_filter.empty() && plans.empty()) {
        bool any_match = false;
        for (const auto& entry : resolved) {
            if (source_matches_filter(entry, g_source_filter)) {
                any_match = true;
                break;
            }
        }
        if (!any_match) {
            log_line("Error: no configured source matches --source " + g_source_filter);
            return 1;
        }
    }

    if (plans.empty()) {
        log_line("No backups due.");
        return 0;
    }

    log_line("Scheduling " + std::to_string(plans.size()) + " backup(s)");

    std::mutex queue_mutex;
    std::queue<size_t> queue;
    for (size_t i = 0; i < plans.size(); ++i) {
        queue.push(i);
    }

    std::atomic<size_t> failed{0};
    const unsigned workers = std::max(1u, config.parallelism);
    std::vector<std::thread> pool;
    pool.reserve(workers);

    for (unsigned w = 0; w < workers; ++w) {
        pool.emplace_back([&]() {
            while (true) {
                size_t index = 0;
                {
                    std::lock_guard<std::mutex> lock(queue_mutex);
                    if (queue.empty()) {
                        break;
                    }
                    index = queue.front();
                    queue.pop();
                }
                if (!run_backup_plan(config, plans[index])) {
                    failed.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    for (auto& worker : pool) {
        worker.join();
    }

    if (failed.load() > 0) {
        log_line("Finished with " + std::to_string(failed.load()) + " failure(s)");
        return 1;
    }

    log_line("All backups completed successfully");
    return 0;
}
