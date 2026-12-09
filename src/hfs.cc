/************************************************************************
 * HPACK - CERN  Filesystem Backup Tool                                   *
 * Read-only FUSE view combining SquashFS and staged ZIP contents         *
 ************************************************************************/

#define FUSE_USE_VERSION 31

#include <fuse3/fuse.h>
#include <unistd.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/mount.h>
#include <signal.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>
#include <iostream>
#include <filesystem>
#include <vector>
#include <mutex>
#include <unordered_set>

#include "zip_volumes.hh"
#include "archive_paths.hh"
#include "storage_sync.hh"
#include "temp_dir.hh"
#include "xrdcl_prepare.hh"

namespace fs = std::filesystem;

static ArchiveLocation g_archive_loc;
static ArchiveLocation g_zip_loc;
static ScopedTempDirectory g_remote_cache;
static ScopedTempDirectory g_sqsh_mount_dir;
static ScopedTempDirectory g_stage_dir_holder;
static fs::path g_sqsh_local;
static std::unique_ptr<ZipVolumeSet> g_zip_reader;
static uint64_t g_min_size_bytes = 0;
static bool g_is_root = false;
static pid_t g_overlay_child_pid = 0;
static fs::path g_overlay_mountpoint;
static fs::path g_overlay_lower_mountpoint;
static volatile sig_atomic_t g_overlay_stop = 0;

static void cleanup_all();

// staging bookkeeping
static std::mutex g_stage_mutex;
static std::unordered_set<std::string> g_staged_files; // relative paths already staged

static void cleanup_all() {
    // Unmount squashfs mount
    const fs::path sqsh_mount = g_sqsh_mount_dir.path();
    if (!sqsh_mount.empty() && fs::exists(sqsh_mount)) {
        std::string umount_cmd;
        if (g_is_root) umount_cmd = "umount '" + sqsh_mount.string() + "'";
        else umount_cmd = "fusermount -u '" + sqsh_mount.string() + "'";
        (void)std::system(umount_cmd.c_str());
        std::error_code ec;
        fs::remove(sqsh_mount, ec);
    }
    g_sqsh_mount_dir = ScopedTempDirectory();
    g_stage_dir_holder = ScopedTempDirectory();
    g_remote_cache = ScopedTempDirectory();
}

// Utility: resolve a FUSE path ("/sub/dir/file") to the corresponding path under the squashfs mount
static fs::path sqsh_path_for(const char* path) {
    std::string p = path;
    if (!p.empty() && p.front() == '/') p.erase(0, 1);
    return g_sqsh_mount_dir.path() / p;
}

// Utility: resolve staging path for a given relative path
static fs::path stage_path_for(const char* path) {
    std::string p = path;
    if (!p.empty() && p.front() == '/') p.erase(0, 1);
    return g_stage_dir_holder.path() / p;
}

// Decide whether to serve from squashfs or stage from ZIP based on size
static bool should_stage_large(const fs::path& sq_path) {
    struct stat st{};
    if (lstat(sq_path.c_str(), &st) != 0) return false;
    if (!S_ISREG(st.st_mode)) return false;
    if (g_min_size_bytes == 0) return true;
    return static_cast<uint64_t>(st.st_size) >= g_min_size_bytes;
}

// Ensure a file is staged from ZIP into staging dir (idempotent)
static int ensure_staged(const char* path) {
    fs::path sq_path = sqsh_path_for(path);
    fs::path st_path = stage_path_for(path);

    // quick path: already staged
    {
        std::lock_guard<std::mutex> lk(g_stage_mutex);
        if (g_staged_files.count(st_path.string()) > 0) return 0;
    }

    // Make parent dirs
    std::error_code ec;
    fs::create_directories(st_path.parent_path(), ec);

    // extract from zip
    std::string rel; // relative path inside zip uses forward slashes
    {
        std::string p = path;
        if (!p.empty() && p.front() == '/') p.erase(0, 1);
        rel = p;
    }

    if (!g_zip_reader->file_exists(rel)) {
        // Not present in zip; fallback to copying from squashfs
        std::ifstream in(sq_path, std::ios::binary);
        std::ofstream out(st_path, std::ios::binary | std::ios::trunc);
        if (!in || !out) return -ENOENT;
        std::vector<char> buf(1 << 20);
        while (in) {
            in.read(buf.data(), buf.size());
            std::streamsize n = in.gcount();
            if (n > 0) out.write(buf.data(), n);
        }
    } else {
        if (!g_zip_reader->extract_file(rel, st_path)) {
            return -EIO;
        }
    }

    {
        std::lock_guard<std::mutex> lk(g_stage_mutex);
        g_staged_files.insert(st_path.string());
    }
    return 0;
}

// FUSE ops
static int hfs_getattr(const char* path, struct stat* stbuf, struct fuse_file_info* fi) {
    (void)fi;
    fs::path sq_path = sqsh_path_for(path);
    if (lstat(sq_path.c_str(), stbuf) != 0) return -errno;
    return 0;
}

static int hfs_readdir(const char* path, void* buf, fuse_fill_dir_t filler, off_t offset,
                       struct fuse_file_info* fi, enum fuse_readdir_flags flags) {
    (void)offset; (void)fi; (void)flags;
    fs::path dirp = sqsh_path_for(path);
    DIR* dp = opendir(dirp.c_str());
    if (!dp) return -errno;
    struct dirent* de;
    while ((de = readdir(dp)) != nullptr) {
        struct stat st{};
        memset(&st, 0, sizeof(st));
        st.st_ino = de->d_ino;
        st.st_mode = de->d_type << 12;
        if (filler(buf, de->d_name, &st, 0, FUSE_FILL_DIR_PLUS) != 0) break;
    }
    closedir(dp);
    return 0;
}

static int hfs_open(const char* path, struct fuse_file_info* fi) {
    fs::path sq_path = sqsh_path_for(path);
    if (should_stage_large(sq_path)) {
        int rc = ensure_staged(path);
        if (rc != 0) return rc;
        fs::path st_path = stage_path_for(path);
        int fd = ::open(st_path.c_str(), O_RDONLY);
        if (fd < 0) return -errno;
        fi->fh = static_cast<uint64_t>(fd);
        return 0;
    }
    int fd = ::open(sq_path.c_str(), O_RDONLY);
    if (fd < 0) return -errno;
    fi->fh = static_cast<uint64_t>(fd);
    return 0;
}

static int hfs_read(const char* path, char* buf, size_t size, off_t offset, struct fuse_file_info* fi) {
    (void)path;
    int fd = static_cast<int>(fi->fh);
    ssize_t n = ::pread(fd, buf, size, offset);
    if (n < 0) return -errno;
    return static_cast<int>(n);
}

static int hfs_release(const char* path, struct fuse_file_info* fi) {
    (void)path;
    int fd = static_cast<int>(fi->fh);
    if (fd >= 0 && ::close(fd) != 0) return -errno;
    return 0;
}

static struct fuse_operations hfs_ops; // will be assigned in main()

static bool is_mountpoint_active(const fs::path& mountpoint) {
    const std::string cmd = "mountpoint -q '" + mountpoint.string() + "'";
    return std::system(cmd.c_str()) == 0;
}

static bool wait_for_mountpoint(const fs::path& mountpoint, int timeout_seconds) {
    for (int i = 0; i < timeout_seconds * 20; ++i) {
        if (is_mountpoint_active(mountpoint)) {
            return true;
        }
        usleep(100000);
    }
    return false;
}

static bool umount_path(const fs::path& mountpoint) {
    if (mountpoint.empty() || !is_mountpoint_active(mountpoint)) {
        return true;
    }
    if (g_is_root) {
        if (umount(mountpoint.c_str()) == 0) {
            return true;
        }
    }
    std::string cmd = "fusermount3 -u '" + mountpoint.string() +
                      "' 2>/dev/null || fusermount -u '" + mountpoint.string() +
                      "' 2>/dev/null || umount '" + mountpoint.string() + "'";
    return std::system(cmd.c_str()) == 0;
}

static bool mount_overlay_filesystem(const fs::path& lowerdir, const fs::path& upperdir,
                                     const fs::path& workdir, const fs::path& mountpoint) {
    if (!g_is_root) {
        std::cerr << "Error: --overlay requires root (use sudo) for kernel overlay mounts\n";
        return false;
    }

    std::error_code ec;
    fs::create_directories(upperdir, ec);
    fs::create_directories(workdir, ec);
    if (!fs::exists(workdir, ec) || ec) {
        std::cerr << "Error: overlay workdir not available: " << workdir << "\n";
        return false;
    }
    if (!fs::is_empty(workdir, ec)) {
        std::cerr << "Error: overlay workdir must be empty: " << workdir << "\n";
        return false;
    }

    const std::string options = "lowerdir=" + lowerdir.string() + ",upperdir=" + upperdir.string() +
                                ",workdir=" + workdir.string();
    if (mount("overlay", mountpoint.c_str(), "overlay", 0, options.c_str()) != 0) {
        std::cerr << "Error: overlay mount failed: " << std::strerror(errno) << "\n";
        return false;
    }
    return true;
}

static void overlay_signal_handler(int sig) {
    (void)sig;
    g_overlay_stop = 1;
}

static int run_hfs_fuse(const fs::path& mountpoint, const char* progname,
                        bool foreground = false) {
    std::vector<char*> fuse_argv;
    std::string prog = progname;
    fuse_argv.push_back(const_cast<char*>(prog.c_str()));
    std::string ro = "-oro";
    fuse_argv.push_back(const_cast<char*>(ro.c_str()));
    // The overlay lower mount must stay in the foreground; otherwise fuse_main
    // daemonizes (forks and _exit(0)s the tracked child), which the overlay
    // monitor misreads as the lower mount exiting unexpectedly.
    std::string fg = "-f";
    if (foreground) {
        fuse_argv.push_back(const_cast<char*>(fg.c_str()));
    }
    std::string mp = mountpoint.string();
    fuse_argv.push_back(const_cast<char*>(mp.c_str()));
    const int fuse_argc = static_cast<int>(fuse_argv.size());

    memset(&hfs_ops, 0, sizeof(hfs_ops));
    hfs_ops.getattr = hfs_getattr;
    hfs_ops.readdir = hfs_readdir;
    hfs_ops.open = hfs_open;
    hfs_ops.read = hfs_read;
    hfs_ops.release = hfs_release;

    return fuse_main(fuse_argc, fuse_argv.data(), &hfs_ops, nullptr);
}

static int run_overlay_session(const fs::path& mountpoint, const fs::path& upperdir,
                               const fs::path& workdir, const char* progname) {
    g_overlay_mountpoint = mountpoint;
    g_overlay_lower_mountpoint = make_temp_directory("hfs_lower_");
    if (g_overlay_lower_mountpoint.empty()) {
        std::cerr << "Error: Failed to create lower mount directory\n";
        return 1;
    }

    const pid_t child = fork();
    if (child < 0) {
        std::cerr << "Error: Failed to fork hfs lower mount: " << std::strerror(errno) << "\n";
        remove_temp_directory(g_overlay_lower_mountpoint);
        return 1;
    }

    if (child == 0) {
        // Parent owns archive setup/teardown; only run the lower read-only FUSE mount here.
        // Run in the foreground so this process stays alive serving the lower mount.
        const int rc = run_hfs_fuse(g_overlay_lower_mountpoint, progname, /*foreground=*/true);
        umount_path(g_overlay_lower_mountpoint);
        _exit(rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
    }

    g_overlay_child_pid = child;
    if (!wait_for_mountpoint(g_overlay_lower_mountpoint, 30)) {
        std::cerr << "Error: Timed out waiting for hfs lower mount\n";
        kill(child, SIGTERM);
        waitpid(child, nullptr, 0);
        remove_temp_directory(g_overlay_lower_mountpoint);
        return 1;
    }

    if (!mount_overlay_filesystem(g_overlay_lower_mountpoint, upperdir, workdir, mountpoint)) {
        kill(child, SIGTERM);
        waitpid(child, nullptr, 0);
        umount_path(g_overlay_lower_mountpoint);
        remove_temp_directory(g_overlay_lower_mountpoint);
        return 1;
    }

    std::cerr << "Overlay mounted at " << mountpoint << "\n";
    std::cerr << "  lower (read-only hfs): " << g_overlay_lower_mountpoint << "\n";
    std::cerr << "  upper (writable):      " << upperdir << "\n";
    std::cerr << "  work:                  " << workdir << "\n";

    struct sigaction sa {};
    sa.sa_handler = overlay_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    while (!g_overlay_stop && is_mountpoint_active(mountpoint)) {
        int status = 0;
        const pid_t exited = waitpid(child, &status, WNOHANG);
        if (exited == child) {
            std::cerr << "Error: hfs lower mount exited unexpectedly\n";
            break;
        }
        sleep(1);
    }

    umount_path(mountpoint);
    if (g_overlay_child_pid > 0) {
        kill(g_overlay_child_pid, SIGTERM);
        waitpid(g_overlay_child_pid, nullptr, 0);
        g_overlay_child_pid = 0;
    }
    umount_path(g_overlay_lower_mountpoint);
    remove_temp_directory(g_overlay_lower_mountpoint);
    cleanup_all();
    return 0;
}

static void print_usage(const char* prog) {
    std::cerr << "Usage:\n"
              << "  " << prog << " <archive_prefix> <archive_name> <mountpoint> [options]\n"
              << "\n"
              << "A read-only FUSE mount that combines SquashFS (small files) with on-demand\n"
              << "ZIP extraction (large files).\n"
              << "\n"
              << "Arguments:\n"
              << "  archive_prefix      Directory where archives are stored (e.g. /backup/)\n"
              << "  archive_name        Archive name; must not contain '/' (e.g. myarchive)\n"
              << "  mountpoint          Directory where the filesystem will be mounted (must exist)\n"
              << "\n"
              << "Options:\n"
              << "  --overlay           Mount a writable overlay on top of the read-only hfs view\n"
              << "  --upperdir=PATH     Writable overlay upper directory (default: <mountpoint>/../upper)\n"
              << "  --workdir=PATH      Overlay work directory, must be empty (default: <mountpoint>/../work)\n"
              << "  --remote            Fetch SquashFS/metadata from remote archive_prefix\n"
              << "  --remote=URI        Fetch from remote URI (same as hpack --remote=URI)\n"
              << "  --zip-prefix=URI    ZIP volume prefix (default: archive_prefix or archive.json)\n"
              << "  --authz=TOKEN       Append ?authz=TOKEN to each root:// or xrd:// ZIP open\n"
              << "  --min-size=N_BYTES  Minimum file size to read from ZIP (default: archive.json)\n"
              << "  -h, --help          Show this help message\n"
              << "\n"
              << "Examples:\n"
              << "  " << prog << " /backup/ myarchive /mnt/data/\n"
              << "  " << prog << " /local/path/ myarchive /mnt/data/ "
              << "--remote=root://eos.example.org//eos/project/\n"
              << "  sudo " << prog << " /backup/ myarchive /staging/merged --overlay\n";
}

static bool parse_path_option(const std::string& arg, const char* prefix, fs::path& out) {
    if (arg.rfind(prefix, 0) != 0) {
        return false;
    }
    const std::string value = arg.substr(std::strlen(prefix));
    if (value.empty()) {
        std::cerr << "Error: " << prefix << " requires a path\n";
        return false;
    }
    out = fs::path(value);
    return true;
}

static bool resolve_sqsh_for_archive(const ArchiveLocation& archive_loc,
                                     const ArchiveLocation& zip_loc,
                                     bool remote_mode) {
    const bool fetch_metadata =
        archive_metadata_staging(archive_loc, remote_mode, zip_loc);
    if (!fetch_metadata) {
        g_sqsh_local = capsule::namespace_sqsh_path(fs::path(archive_loc.dir_path()));
        if (!fs::exists(g_sqsh_local)) {
            std::cerr << "Error: namespace SquashFS image not found: " << g_sqsh_local << "\n";
            return false;
        }
        return true;
    }

    g_remote_cache = ScopedTempDirectory("hfs_cache_");
    if (!g_remote_cache.valid()) {
        std::cerr << "Error: Failed to create temporary cache directory\n";
        return false;
    }

    const ArchiveLocation metadata_remote_loc =
        archive_metadata_remote_loc(archive_loc, remote_mode, zip_loc);
    if (!storage_fetch_staged_artifacts(metadata_remote_loc, g_remote_cache.path())) {
        std::cerr << "Error: Failed to fetch archive artifacts from remote storage\n";
        return false;
    }

    g_sqsh_local = capsule::namespace_sqsh_path(g_remote_cache.path());
    if (!fs::exists(g_sqsh_local)) {
        std::cerr << "Error: namespace SquashFS image not found in remote archive\n";
        return false;
    }
    return true;
}

static int main_impl(int argc, char* argv[]) {
    g_is_root = (geteuid() == 0);

    bool remote_mode = false;
    bool min_size_cli = false;
    bool overlay_mode = false;
    std::optional<std::string> zip_prefix_override;
    std::optional<fs::path> upperdir_override;
    std::optional<fs::path> workdir_override;

    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        }
    }

    std::vector<std::string> positional;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg.rfind("--min-size=", 0) == 0) {
            std::string v = arg.substr(11);
            try {
                g_min_size_bytes = std::stoull(v);
                min_size_cli = true;
            } catch (...) {
                std::cerr << "Error: Invalid value for --min-size\n";
                return 1;
            }
        } else if (arg == "--overlay") {
            overlay_mode = true;
        } else {
            fs::path upper_tmp;
            fs::path work_tmp;
            if (parse_path_option(arg, "--upperdir=", upper_tmp)) {
                upperdir_override = upper_tmp;
            } else if (parse_path_option(arg, "--workdir=", work_tmp)) {
                workdir_override = work_tmp;
            } else {
                bool authz_parse_error = false;
                bool remote_parse_error = false;
                if (parse_authz_cli_arg(arg, &authz_parse_error)) {
                    if (authz_parse_error) {
                        return 1;
                    }
                } else if (parse_remote_cli_arg(arg, &remote_mode, &zip_prefix_override, &remote_parse_error)) {
                    if (remote_parse_error) {
                        return 1;
                    }
                } else if (arg.rfind("--zip-prefix=", 0) == 0) {
                    const std::string value = normalize_storage_uri(arg.substr(13));
                    if (value.empty()) {
                        std::cerr << "Error: Invalid value for --zip-prefix\n";
                        return 1;
                    }
                    if (zip_prefix_override) {
                        std::cerr << "Error: remote ZIP prefix specified more than once "
                                     "(use only one of --remote=URI and --zip-prefix=URI).\n";
                        return 1;
                    }
                    zip_prefix_override = value;
                } else if (arg[0] == '-') {
                    std::cerr << "Error: Unknown option: " << arg << "\n";
                    print_usage(argv[0]);
                    return 1;
                } else {
                    positional.push_back(arg);
                }
            }
        }
    }

    if (positional.size() != 3) {
        std::cerr << "Error: archive_prefix, archive_name, and mountpoint are required\n";
        print_usage(argv[0]);
        return 1;
    }

    if (overlay_mode && !g_is_root) {
        std::cerr << "Error: --overlay requires root (use sudo) for kernel overlay mounts\n";
        return 1;
    }

    if (!validate_archive_name(positional[1])) {
        return 1;
    }

    g_archive_loc = resolve_archive(positional[0], positional[1]);
    g_zip_loc = resolve_zip_location(g_archive_loc, zip_prefix_override);
    if (!validate_remote_cli_option(g_archive_loc, remote_mode, &g_zip_loc)) {
        return 1;
    }
    if (!validate_storage_backend(g_archive_loc.backend)) {
        return 1;
    }
    if (!validate_storage_backend(g_zip_loc.backend)) {
        return 1;
    }

    const fs::path mountpoint = fs::path(positional[2]);
    if (!fs::exists(mountpoint)) {
        std::cerr << "Error: Mount point doesn't exist: " << mountpoint << "\n";
        return 1;
    }
    if (!fs::is_directory(mountpoint)) {
        std::cerr << "Error: Mount point is not a directory: " << mountpoint << "\n";
        return 1;
    }
    if (!fs::is_empty(mountpoint)) {
        std::cerr << "Error: Mount point is not empty: " << mountpoint << "\n";
        return 1;
    }

    if (!archive_storage_exists(g_archive_loc, &g_zip_loc)) {
        std::cerr << "Error: Archive not found: " << g_archive_loc.dir_path() << "\n";
        return 1;
    }

    const bool fetch_metadata =
        archive_metadata_staging(g_archive_loc, remote_mode, g_zip_loc);
    if (!resolve_sqsh_for_archive(g_archive_loc, g_zip_loc, remote_mode)) {
        cleanup_all();
        return 1;
    }

    if (fetch_metadata && !zip_prefix_override) {
        g_zip_loc = resolve_zip_location(g_archive_loc, std::nullopt, g_remote_cache.path());
        if (!validate_storage_backend(g_zip_loc.backend)) {
            cleanup_all();
            return 1;
        }
    }

    if (!min_size_cli) {
        const fs::path json_dir =
            fetch_metadata ? g_remote_cache.path() : fs::path(g_archive_loc.dir_path());
        if (auto configured = read_archive_json_uint64(json_dir, "min_size_bytes")) {
            g_min_size_bytes = *configured;
            std::cerr << "Using min_size_bytes from archive.json: " << g_min_size_bytes << "\n";
        }
    }

    g_sqsh_mount_dir = ScopedTempDirectory("hfs_sqsh_");
    if (!g_sqsh_mount_dir.valid()) {
        std::cerr << "Error: Failed to create temp mount point\n";
        cleanup_all();
        return 1;
    }
    const fs::path sqsh_mount = g_sqsh_mount_dir.path();

    // Mount squashfs
    std::string mount_cmd;
    if (g_is_root) {
        mount_cmd = "mount -t squashfs '" + g_sqsh_local.string() + "' '" + sqsh_mount.string() +
                    "'";
    } else {
        mount_cmd = "squashfuse '" + g_sqsh_local.string() + "' '" + sqsh_mount.string() + "'";
    }
    if (std::system(mount_cmd.c_str()) != 0) {
        std::cerr << "Error: Failed to mount squashfs\n";
        cleanup_all();
        return 1;
    }

    g_stage_dir_holder = ScopedTempDirectory("hfs_stage_");
    if (!g_stage_dir_holder.valid()) {
        std::cerr << "Error: Failed to create staging dir\n";
        cleanup_all();
        return 1;
    }

    // Init ZIP reader
    try {
        g_zip_reader = std::make_unique<ZipVolumeSet>(g_zip_loc);
    } catch (const std::exception& e) {
        std::cerr << "Error: Failed to open ZIP: " << e.what() << "\n";
        cleanup_all();
        return 1;
    }

    if (overlay_mode) {
        const fs::path upperdir =
            upperdir_override.value_or(mountpoint.parent_path() / "upper");
        const fs::path workdir = workdir_override.value_or(mountpoint.parent_path() / "work");
        return run_overlay_session(mountpoint, upperdir, workdir, argv[0]);
    }

    std::atexit(cleanup_all);
    const int ret = run_hfs_fuse(mountpoint, argv[0]);
    cleanup_all();
    return ret;
}

int main(int argc, char* argv[]) {
    const int rc = main_impl(argc, argv);
#ifdef HAVE_XRDCL_STORAGE
    if (xrdcl_client_was_used()) {
        xrdcl_client_exit(rc);
    }
#endif
    return rc;
}
