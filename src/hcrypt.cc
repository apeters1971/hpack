/************************************************************************
 * HPACK - CERN  Filesystem Backup Tool                                   *
 * Copyright (C) 2025 CERN/Switzerland                                  *
 *                                                                      *
 * This program is free software: you can redistribute it and/or modify *
 * it under the terms of the GNU General Public License as published by *
 * the Free Software Foundation, either version 3 of the License, or    *
 * (at your option) any later version.                                  *
 *                                                                      *
 * This program is distributed in the hope that it will be useful,      *
 * but WITHOUT ANY WARRANTY; without even the implied warranty of       *
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the        *
 * GNU General Public License for more details.                         *
 *                                                                      *
 * You should have received a copy of the GNU General Public License    *
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.*
 ************************************************************************/

/**
 * hcrypt.cc
 *
 * A command-line tool to manage encrypted filesystem images.
 *
 * Usage:
 *   hcrypt image <archive-dir> <image-path> [--zstd] [--key-file <file>] [--mount <dir>]    - Create a new encrypted image
 *   hcrypt mount <image-path> <mount-point> [--key-file <file>]    - Mount an encrypted image
 *   hcrypt umount <image-path> <mount-point>   - Unmount an encrypted image
 */

#include <iostream>
#include <string>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <iomanip>
#include <sstream>

namespace fs = std::filesystem;

// Constants
constexpr const char* MAPPER_NAME = "securevol";
constexpr int LUKS_OVERHEAD_MB = 16;         // LUKS2 header size
constexpr int SAFETY_MARGIN_PERCENT = 15;    // Filesystem + buffer
constexpr const char* DEFAULT_PASSWORD_FILE = "/etc/hcrypt.key";

void print_usage(const char* prog_name) {
    std::cerr << "Usage:\n"
              << "  " << prog_name << " image <archive-dir> <image-path> [--zstd] [--key-file <file>] [--mount <dir>]    - Create a new encrypted image\n"
              << "  " << prog_name << " mount <image-path> <mount-point> [--key-file <file>]    - Mount an encrypted image\n"
              << "  " << prog_name << " umount <image-path> <mount-point>   - Unmount an encrypted image\n";
}

// Helper function to execute a command and check its return value
bool execute_command(const std::string& cmd, bool show_output = true) {
    if (show_output) {
        std::cout << "Executing: " << cmd << std::endl;
    }
    int ret = std::system(cmd.c_str());
    return ret == 0;
}

// Helper function to get directory size in bytes
uint64_t get_directory_size(const fs::path& dir) {
    uint64_t size = 0;
    for (const auto& entry : fs::recursive_directory_iterator(dir)) {
        if (entry.is_regular_file()) {
            size += entry.file_size();
        }
    }
    return size;
}

// Helper function to check if a device is already mapped
bool is_device_mapped(const std::string& mapper_name) {
    std::string cmd = "cryptsetup status " + mapper_name + " >/dev/null 2>&1";
    return execute_command(cmd, false);
}

// Helper function to close a mapped device
bool close_mapped_device(const std::string& mapper_name) {
    std::string cmd = "cryptsetup close " + mapper_name;
    return execute_command(cmd);
}

// Helper function to generate mapper name from image path
std::string generate_mapper_name(const std::string& image_path) {
    unsigned char hash[SHA256_DIGEST_LENGTH];
    
    // Create a new EVP context
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) {
        throw std::runtime_error("Failed to create EVP context");
    }

    // Initialize the context with SHA256
    if (!EVP_DigestInit_ex(ctx, EVP_sha256(), NULL)) {
        EVP_MD_CTX_free(ctx);
        throw std::runtime_error("Failed to initialize digest");
    }

    // Update the digest with the image path
    if (!EVP_DigestUpdate(ctx, image_path.c_str(), image_path.length())) {
        EVP_MD_CTX_free(ctx);
        throw std::runtime_error("Failed to update digest");
    }

    // Finalize the digest
    unsigned int len;
    if (!EVP_DigestFinal_ex(ctx, hash, &len)) {
        EVP_MD_CTX_free(ctx);
        throw std::runtime_error("Failed to finalize digest");
    }

    // Clean up
    EVP_MD_CTX_free(ctx);

    // Convert hash to hex string
    std::stringstream ss;
    for(int i = 0; i < 6; i++) {  // Take first 12 characters (6 bytes)
        ss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
    }
    return "luks_" + ss.str();
}

// Helper function to check if a mount point is currently mounted
bool is_mount_point_mounted(const fs::path& mount_point) {
    std::string cmd = "mountpoint -q \"" + mount_point.string() + "\"";
    return execute_command(cmd, false);
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    // Parse command
    std::string command = argv[1];
    fs::path key_file = DEFAULT_PASSWORD_FILE;

    // Check for help option
    if (command == "-h" || command == "--help") {
        print_usage(argv[0]);
        return 0;
    }

    if (command == "image") {
        if (argc < 4) {
            std::cerr << "Error: image command requires at least two arguments\n";
            print_usage(argv[0]);
            return 1;
        }

        fs::path src_dir = argv[2];
        fs::path image_path = argv[3];
        bool compress_with_zstd = false;
        fs::path temp_mount_point;

        // Parse additional arguments
        for (int i = 4; i < argc; i++) {
            std::string arg = argv[i];
            if (arg == "--zstd") {
                compress_with_zstd = true;
            } else if (arg == "--key-file") {
                if (i + 1 >= argc) {
                    std::cerr << "Error: --key-file requires a file path\n";
                    return 1;
                }
                key_file = argv[++i];
            } else if (arg == "--mount") {
                if (i + 1 >= argc) {
                    std::cerr << "Error: --mount requires a directory path\n";
                    return 1;
                }
                temp_mount_point = argv[++i];
            } else {
                std::cerr << "Error: Unknown option: " << arg << std::endl;
                print_usage(argv[0]);
                return 1;
            }
        }

        // If no mount point specified, create a temporary one in the current directory
        if (temp_mount_point.empty()) {
            temp_mount_point = fs::current_path() / ".hcrypt_temp_mount";
        }

        // Validate inputs
        if (!fs::exists(src_dir)) {
            std::cerr << "Error: Source directory does not exist: " << src_dir << std::endl;
            return 1;
        }

        if (!fs::exists(key_file)) {
            std::cerr << "Error: Key file '" << key_file << "' not found." << std::endl;
            return 1;
        }

        // Calculate image size
        std::cout << "Calculating required image size..." << std::endl;
        uint64_t dir_size_bytes = get_directory_size(src_dir);
        uint64_t dir_size_mb = (dir_size_bytes + 1024*1024 - 1) / (1024*1024);
        uint64_t safety_mb = dir_size_mb * SAFETY_MARGIN_PERCENT / 100;
        uint64_t image_size_mb = dir_size_mb + safety_mb + LUKS_OVERHEAD_MB;

        std::cout << "Directory size      : " << dir_size_mb << " MB" << std::endl;
        std::cout << "Safety overhead     : " << safety_mb << " MB" << std::endl;
        std::cout << "LUKS header overhead: " << LUKS_OVERHEAD_MB << " MB" << std::endl;
        std::cout << "Total image size    : " << image_size_mb << " MB" << std::endl;

        // Create image file
        std::cout << "Creating image file: " << image_path << std::endl;
        std::string dd_cmd = "dd if=/dev/zero of=\"" + image_path.string() + "\" bs=1M count=" + 
                           std::to_string(image_size_mb) + " status=progress";
        if (!execute_command(dd_cmd)) {
            std::cerr << "Error: Failed to create image file" << std::endl;
            return 1;
        }

        // Format LUKS container
        std::cout << "Formatting LUKS container (non-interactive)..." << std::endl;
        std::string luks_format_cmd = "cryptsetup luksFormat \"" + image_path.string() + "\" --batch-mode --key-file=\"" + 
                                    key_file.string() + "\"";
        if (!execute_command(luks_format_cmd)) {
            std::cerr << "Error: Failed to format LUKS container" << std::endl;
            return 1;
        }
        
        std::string mapper_name = generate_mapper_name(image_path.string()); 

        // Check and close existing mapping
        if (is_device_mapped(mapper_name)) {
            std::cout << "⚠️  Device " << mapper_name << " already exists. Closing it first..." << std::endl;
            if (!close_mapped_device(mapper_name)) {
                std::cerr << "Error: Failed to close existing device mapping" << std::endl;
                return 1;
            }
        }

        // Open container
        std::cout << "Opening LUKS container..." << std::endl;
        std::string open_cmd = "cryptsetup open \"" + image_path.string() + "\" " + mapper_name + 
                             " --key-file=\"" + key_file.string() + "\"";
        if (!execute_command(open_cmd)) {
            std::cerr << "Error: Failed to open LUKS container" << std::endl;
            return 1;
        }

        // Format with filesystem
        std::cout << "Creating ext4 filesystem..." << std::endl;
        std::string mkfs_cmd = "mkfs.ext4 /dev/mapper/" + std::string(mapper_name);
        if (!execute_command(mkfs_cmd)) {
            std::cerr << "Error: Failed to create filesystem" << std::endl;
            close_mapped_device(mapper_name);
            return 1;
        }

        // Create mount point
        std::cout << "Mounting encrypted volume..." << std::endl;
        if (!fs::exists(temp_mount_point)) {
            fs::create_directories(temp_mount_point);
        }

        // Mount filesystem
        std::string mount_cmd = "mount /dev/mapper/" + std::string(mapper_name) + " " + temp_mount_point.string();
        if (!execute_command(mount_cmd)) {
            std::cerr << "Error: Failed to mount filesystem" << std::endl;
            close_mapped_device(mapper_name);
            return 1;
        }

        // Copy data
        std::cout << "Copying data from " << src_dir << "..." << std::endl;
        std::string cp_cmd = "cp -a \"" + src_dir.string() + "/.\" \"" + temp_mount_point.string() + "/\"";
        if (!execute_command(cp_cmd)) {
            std::cerr << "Error: Failed to copy data" << std::endl;
            execute_command("umount " + temp_mount_point.string());
            close_mapped_device(mapper_name);
            return 1;
        }

        // Cleanup
        std::cout << "Cleaning up..." << std::endl;
        execute_command("umount " + temp_mount_point.string());
        close_mapped_device(mapper_name);
        
        // Only remove the mount point if it was our temporary one
        if (temp_mount_point == fs::current_path() / ".hcrypt_temp_mount") {
            fs::remove(temp_mount_point);
        }

        // Compress with zstd if requested
        if (compress_with_zstd) {
            std::cout << "Compressing image with zstd..." << std::endl;
            std::string zstd_cmd = "zstd -f -q --rm \"" + image_path.string() + "\"";
            if (!execute_command(zstd_cmd)) {
                std::cerr << "Error: Failed to compress image with zstd" << std::endl;
                return 1;
            }
            std::cout << "✅ Image compressed: " << image_path << ".zst" << std::endl;
        }

        std::cout << "✅ Done! Encrypted image created at: " << (compress_with_zstd ? image_path.string() + ".zst" : image_path.string()) << std::endl;
    }
    else if (command == "mount") {
        if (argc < 4) {
            std::cerr << "Error: mount command requires at least two arguments\n";
            print_usage(argv[0]);
            return 1;
        }

        fs::path image_path = argv[2];
        fs::path mount_point = argv[3];

        // Parse additional arguments
        for (int i = 4; i < argc; i++) {
            std::string arg = argv[i];
            if (arg == "--key-file") {
                if (i + 1 >= argc) {
                    std::cerr << "Error: --key-file requires a file path\n";
                    return 1;
                }
                key_file = argv[++i];
            } else {
                std::cerr << "Error: Unknown option: " << arg << std::endl;
                print_usage(argv[0]);
                return 1;
            }
        }

        // Check if the input is a .zstd file
        bool is_compressed = image_path.extension() == ".zstd" || image_path.extension() == ".zst";
        fs::path uncompressed_path = is_compressed ? 
            image_path.parent_path() / image_path.stem() : 
            image_path;

        // If input is .zstd, decompress it
        if (is_compressed) {
            if (!fs::exists(image_path)) {
                std::cerr << "Error: Compressed image file not found: " << image_path << std::endl;
                return 1;
            }
            std::cout << "Found compressed image, decompressing..." << std::endl;
            std::string decompress_cmd = "zstd -d \"" + image_path.string() + "\"";
            if (!execute_command(decompress_cmd)) {
                std::cerr << "Error: Failed to decompress image" << std::endl;
                return 1;
            }
            std::cout << "✅ Image decompressed" << std::endl;
        }
        // If input is not .zstd and doesn't exist, check for .zstd version
        else if (!fs::exists(image_path)) {
            fs::path compressed_path_zstd = image_path.string() + ".zstd";
            fs::path compressed_path_zst = image_path.string() + ".zst";
            if (fs::exists(compressed_path_zstd)) {
                std::cout << "Found compressed image, decompressing..." << std::endl;
                std::string decompress_cmd = "zstd -d \"" + compressed_path_zstd.string() + "\"";
                if (!execute_command(decompress_cmd)) {
                    std::cerr << "Error: Failed to decompress image" << std::endl;
                    return 1;
                }
                std::cout << "✅ Image decompressed" << std::endl;
            } else if (fs::exists(compressed_path_zst)) {
                std::cout << "Found compressed image, decompressing..." << std::endl;
                std::string decompress_cmd = "zstd -d \"" + compressed_path_zst.string() + "\"";
                if (!execute_command(decompress_cmd)) {
                    std::cerr << "Error: Failed to decompress image" << std::endl;
                    return 1;
                }
                std::cout << "✅ Image decompressed" << std::endl;
            } else {
                std::cerr << "Error: Image file not found: " << image_path << std::endl;
                return 1;
            }
        }

        // Validate inputs
        if (!fs::exists(uncompressed_path)) {
            std::cerr << "Error: Uncompressed image file not found: " << uncompressed_path << std::endl;
            return 1;
        }
        if (!fs::exists(key_file)) {
            std::cerr << "Error: Key file not found: " << key_file << std::endl;
            return 1;
        }

        std::string mapper_name = generate_mapper_name(uncompressed_path.string());

        // Check if mapper already exists
        if (is_device_mapped(mapper_name)) {
            std::cout << "⚠️  Mapper '" << mapper_name << "' already exists. Skipping open." << std::endl;
        } else {
            std::cout << "🔓 Opening LUKS container..." << std::endl;
            std::string open_cmd = "cryptsetup open \"" + uncompressed_path.string() + "\" " + mapper_name + 
                                 " --key-file=\"" + key_file.string() + "\"";
            if (!execute_command(open_cmd)) {
                std::cerr << "Error: Failed to open LUKS container" << std::endl;
                return 1;
            }
        }

        // Mount
        std::cout << "📦 Mounting to " << mount_point << "..." << std::endl;
        if (!fs::exists(mount_point)) {
            fs::create_directories(mount_point);
        }

        std::string mount_cmd = "mount /dev/mapper/" + mapper_name + " \"" + mount_point.string() + "\"";
        if (!execute_command(mount_cmd)) {
            std::cerr << "Error: Failed to mount filesystem" << std::endl;
            return 1;
        }

        std::cout << "✅ Mounted at " << mount_point << std::endl;
    }
    else if (command == "umount") {
        if (argc != 4) {
            std::cerr << "Error: umount command requires exactly two arguments\n";
            print_usage(argv[0]);
            return 1;
        }

        fs::path image_path = argv[2];
        fs::path mount_point = argv[3];
        std::string mapper_name = generate_mapper_name(image_path.string());

        // Check if mount point is mounted
        if (is_mount_point_mounted(mount_point)) {
            std::cout << "🔒 Unmounting filesystem..." << std::endl;
            std::string umount_cmd = "umount \"" + mount_point.string() + "\"";
            if (!execute_command(umount_cmd)) {
                std::cerr << "Error: Failed to unmount filesystem" << std::endl;
                return 1;
            }
            std::cout << "✅ Filesystem unmounted" << std::endl;
        }

        // Check if mapper is open
        if (is_device_mapped(mapper_name)) {
            std::cout << "🔒 Closing LUKS container..." << std::endl;
            std::string close_cmd = "cryptsetup close " + mapper_name;
            if (!execute_command(close_cmd)) {
                std::cerr << "Error: Failed to close LUKS container" << std::endl;
                return 1;
            }
            std::cout << "✅ LUKS container closed" << std::endl;
        }

        // Check if this was a decompressed image
        fs::path compressed_path = image_path.string() + ".zst";
        if (fs::exists(image_path) && fs::exists(compressed_path)) {
            std::cout << "Cleaning up decompressed image..." << std::endl;
            try {
                fs::remove(image_path);
                std::cout << "✅ Decompressed image removed" << std::endl;
            } catch (const std::exception& e) {
                std::cerr << "Warning: Failed to remove decompressed image: " << e.what() << std::endl;
            }
        }

        std::cout << "✅ Done!" << std::endl;
    }
    else {
        std::cerr << "Error: Unknown command '" << command << "'\n";
        print_usage(argv[0]);
        return 1;
    }

    return 0;
} 