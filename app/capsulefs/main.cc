#include <iostream>
#include <string>

#include "rpack_lib.hh"
#include "fuse_client.hh"

static void print_usage(const char* prog) {
    std::cerr << "Usage:\n"
              << "  " << prog << " mount <server-url> <local-mount-path>\n"
              << "  " << prog << " umount <local-mount-path>\n"
              << "\n"
              << "Mount a Capsule archive served over HTTP (e.g. from `capsule server`).\n";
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

    if (command == "mount") {
        if (argc != 4) {
            print_usage(argv[0]);
            return 1;
        }
        return run_httpfs(argv[2], argv[3], HttpFsConfig{"capsulefs"});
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
