#include <cstring>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>

#include "rpack_lib.hh"
#include "fuse_client.hh"
#include "server_cache.hh"

namespace fs = std::filesystem;

static void print_usage(const char* prog) {
    std::cerr << "Usage:\n"
              << "  " << prog << " config <software-root>\n"
              << "  " << prog << " ls [<project>] [<package>]\n"
              << "  " << prog << " create <src> <project-name> <package-name> <package-version> [--min-size=N[K|M|G]] [--capsule] [--debug]\n"
              << "       src: directory, tar/tar.gz/rpm file, or http(s) URL (default --min-size=256K)\n"
              << "  " << prog << " server [port] [--cache-quota=N[K|M|G]]\n"
              << "  " << prog << " cache status\n"
              << "  " << prog << " cache clean [--all]\n"
              << "  " << prog << " cache clean <project> [<package> [<version>]]\n"
              << "       Cache: RPACK_SERVER_CACHE, HPACK_TMPDIR/rpack-server, quota: RPACK_SERVER_CACHE_MAX (default 10G)\n"
              << "  " << prog << " mount <server-url> <local-mount-path>\n"
              << "  " << prog << " umount <local-mount-path>\n";
}

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    const std::string command = argv[1];
    if (command == "-h" || command == "--help") {
        print_usage(argv[0]);
        return 0;
    }

    if (command == "config") {
        if (argc == 3) {
            return rpack_write_config(argv[2]);
        }
        if (argc == 2) {
            auto cfg_path = rpack_get_config_path();
            if (!cfg_path) {
                return 1;
            }
            if (!fs::exists(*cfg_path)) {
                std::cout << "Config file not found at " << *cfg_path << ".\n"
                          << "Create it with:\n"
                          << "  " << argv[0] << " config <software-root>\n";
                return 1;
            }
            auto root_opt = rpack_load_software_root();
            if (!root_opt) {
                return 1;
            }
            std::cout << "software-root: " << root_opt->string() << "\n";
            return 0;
        }
        print_usage(argv[0]);
        return 1;
    }

    if (command == "cache") {
        if (argc < 3) {
            print_usage(argv[0]);
            return 1;
        }
        const std::string sub = argv[2];
        if (sub == "status") {
            cache_print_status(std::cout);
            return 0;
        }
        if (sub == "clean") {
            bool clean_all = false;
            fs::path prefix;
            for (int i = 3; i < argc; ++i) {
                if (std::strcmp(argv[i], "--all") == 0) {
                    clean_all = true;
                    continue;
                }
                if (prefix.empty()) {
                    prefix = argv[i];
                } else {
                    prefix /= argv[i];
                }
            }
            if (clean_all) {
                return cache_clean_all();
            }
            if (prefix.empty()) {
                std::cerr << "Use --all to remove the entire server cache, or specify "
                             "<project> [<package> [<version>]].\n";
                return 1;
            }
            return cache_clean_prefix(prefix);
        }
        print_usage(argv[0]);
        return 1;
    }

    auto root_opt = rpack_load_software_root();
    if (!root_opt) {
        return 1;
    }
    const fs::path software_root = *root_opt;

    if (command == "ls") {
        if (argc > 4) {
            print_usage(argv[0]);
            return 1;
        }
        std::optional<std::string> project_filter;
        std::optional<std::string> package_filter;
        if (argc >= 3) {
            project_filter = argv[2];
        }
        if (argc == 4) {
            package_filter = argv[3];
        }
        return rpack_list_packages(software_root, project_filter, package_filter);
    }

    if (command == "create") {
        if (argc < 6) {
            print_usage(argv[0]);
            return 1;
        }
        uint64_t min_size_bytes = kRpackDefaultMinSizeBytes;
        bool debug_mode = false;
        bool capsule_mode = false;
        for (int i = 6; i < argc; ++i) {
            if (rpack_parse_min_size_arg(argv[i], min_size_bytes)) {
                continue;
            }
            if (std::strcmp(argv[i], "--capsule") == 0) {
                capsule_mode = true;
                continue;
            }
            if (std::strcmp(argv[i], "--debug") == 0 || std::strcmp(argv[i], "-d") == 0) {
                debug_mode = true;
                continue;
            }
            std::cerr << "Unknown option for create: " << argv[i] << "\n";
            print_usage(argv[0]);
            return 1;
        }
        return rpack_create_package(software_root, argv[0], argv[2], argv[3], argv[4], argv[5],
                                    min_size_bytes, capsule_mode, debug_mode);
    }

    if (command == "server") {
        int port = 8080;
        bool port_set = false;
        for (int i = 2; i < argc; ++i) {
            const std::string arg = argv[i];
            uint64_t quota_bytes = 0;
            if (arg.rfind("--cache-quota=", 0) == 0) {
                if (!server_cache_parse_byte_size(arg.substr(14), quota_bytes)) {
                    std::cerr << "Invalid --cache-quota value\n";
                    return 1;
                }
                server_cache_set_max_bytes(quota_bytes);
                continue;
            }
            if (!port_set) {
                try {
                    port = std::stoi(arg);
                    port_set = true;
                    continue;
                } catch (...) {
                    std::cerr << "Unknown server option: " << arg << "\n";
                    return 1;
                }
            }
            std::cerr << "Unknown server option: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
        rpack_serve_root(software_root, port);
        return 0;
    }

    if (command == "mount") {
        if (argc != 4) {
            print_usage(argv[0]);
            return 1;
        }
        return run_httpfs(argv[2], argv[3]);
    }

    if (command == "umount") {
        if (argc != 3) {
            print_usage(argv[0]);
            return 1;
        }
        return rpack_umount(argv[2]);
    }

    print_usage(argv[0]);
    return 1;
}
