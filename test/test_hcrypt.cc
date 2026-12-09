#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <cstdlib>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>  // For makedev
#include <fcntl.h>
#include <thread>
#include <chrono>
#include <vector>
#include <iostream>
#include <openssl/sha.h>
#include <openssl/evp.h>
#include <iomanip>
#include <sstream>

namespace fs = std::filesystem;

// Helper function to create a test directory structure
void create_test_directory(const fs::path& dir) {
    fs::create_directories(dir);
    
    // Create some test files
    std::ofstream(dir / "file1.txt") << "test content 1";
    std::ofstream(dir / "file2.txt") << "test content 2";
    
    // Create a subdirectory with files
    fs::create_directories(dir / "subdir");
    std::ofstream(dir / "subdir" / "file3.txt") << "test content 3";
    
    // Create a symlink
    fs::create_symlink("file1.txt", dir / "symlink.txt");
    
    // Create a device file
    mknod((dir / "devfile").c_str(), S_IFBLK | 0666, makedev(1, 1));
}

// Helper function to verify directory structure
bool verify_directory_structure(const fs::path& dir) {
    if (!fs::exists(dir)) return false;
    if (!fs::exists(dir / "file1.txt")) return false;
    if (!fs::exists(dir / "file2.txt")) return false;
    if (!fs::exists(dir / "subdir")) return false;
    if (!fs::exists(dir / "subdir" / "file3.txt")) return false;
    if (!fs::exists(dir / "symlink.txt")) return false;
    if (!fs::exists(dir / "devfile")) return false;
    return true;
}

// Helper function to verify file contents
bool verify_file_contents(const fs::path& file, const std::string& expected) {
    std::ifstream f(file);
    std::string content((std::istreambuf_iterator<char>(f)),
                        std::istreambuf_iterator<char>());
    return content == expected;
}

// Helper functions from hcrypt.cc
bool execute_command(const std::string& cmd, bool show_output = true) {
    if (show_output) {
        std::cout << "Executing: " << cmd << std::endl;
    }
    int ret = std::system(cmd.c_str());
    return ret == 0;
}

bool is_device_mapped(const std::string& mapper_name) {
    std::string cmd = "cryptsetup status " + mapper_name + " >/dev/null 2>&1";
    return execute_command(cmd, false);
}

std::string generate_mapper_name(const std::string& image_path) {
    unsigned char hash[SHA256_DIGEST_LENGTH];
    
    // Use the new EVP interface for OpenSSL 3.0
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) {
        throw std::runtime_error("Failed to create EVP_MD_CTX");
    }
    
    if (!EVP_DigestInit_ex(ctx, EVP_sha256(), NULL)) {
        EVP_MD_CTX_free(ctx);
        throw std::runtime_error("Failed to initialize digest");
    }
    
    if (!EVP_DigestUpdate(ctx, image_path.c_str(), image_path.length())) {
        EVP_MD_CTX_free(ctx);
        throw std::runtime_error("Failed to update digest");
    }
    
    unsigned int len;
    if (!EVP_DigestFinal_ex(ctx, hash, &len)) {
        EVP_MD_CTX_free(ctx);
        throw std::runtime_error("Failed to finalize digest");
    }
    
    EVP_MD_CTX_free(ctx);

    std::stringstream ss;
    for(int i = 0; i < 6; i++) {  // Take first 12 characters (6 bytes)
        ss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
    }
    return "luks_" + ss.str();
}

bool is_mount_point_mounted(const fs::path& mount_point) {
    std::string cmd = "mountpoint -q \"" + mount_point.string() + "\"";
    return execute_command(cmd, false);
}

class HcryptTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Create temporary directories for testing
        test_dir = fs::current_path() / "test-hcrypt" / "hpack_test";
        image_path = fs::current_path() / "test-hcrypt" / "test_image.img";
        mount_point = fs::current_path() / "test-hcrypt" / "hpack_mount";
        
        // Clean up any existing test directories
        fs::remove_all(test_dir);
        fs::remove(image_path);
        fs::remove_all(mount_point);
        
        // Create fresh test directories
        create_test_directory(test_dir);
        fs::create_directories(mount_point);

        // Create a temporary password file
        password_file = fs::current_path() / "test-hcrypt" / "hcrypt.key";
        std::ofstream(password_file) << "test_password";
        fs::permissions(password_file, fs::perms::owner_read | fs::perms::owner_write);
    }
    
    void TearDown() override {
        // Unmount if still mounted
        if (is_mount_point_mounted(mount_point)) {
            std::string umount_cmd = "umount \"" + mount_point.string() + "\"";
            execute_command(umount_cmd, false);
        }

        // Close LUKS container if still open
        std::string mapper_name = generate_mapper_name(image_path.string());
        if (is_device_mapped(mapper_name)) {
            std::string close_cmd = "cryptsetup close " + mapper_name;
            execute_command(close_cmd, false);
        }

        // Clean up test files
        try {
            fs::remove_all(test_dir);
            fs::remove_all(mount_point);
            fs::remove(image_path);
            fs::remove(image_path.string() + ".zstd");
            fs::remove(password_file);
        } catch (const std::exception& e) {
            std::cerr << "Warning: Failed to clean up test files: " << e.what() << std::endl;
        }
    }
    
    fs::path test_dir;
    fs::path image_path;
    fs::path mount_point;
    fs::path password_file;
    
    // Get the path to the hcrypt executable
    std::string get_hcrypt_path() {
        return fs::path(CMAKE_BINARY_DIR) / "hcrypt";
    }
};

TEST_F(HcryptTest, CreateAndMountImage) {
    // Create encrypted image
    std::string cmd1 = get_hcrypt_path() + " image '" + test_dir.string() + "' '" + 
                      image_path.string() + "' --key-file '" + password_file.string() + "'";
    std::cout << "\nRunning command 1: " << cmd1 << std::endl;
    EXPECT_EQ(system(cmd1.c_str()), 0);

    // Mount the image
    std::string cmd2 = get_hcrypt_path() + " mount '" + image_path.string() + "' '" + 
                      mount_point.string() + "' --key-file '" + password_file.string() + "'";
    std::cout << "\nRunning command 2: " << cmd2 << std::endl;
    EXPECT_EQ(system(cmd2.c_str()), 0);

    // Verify the mounted filesystem
    EXPECT_TRUE(verify_directory_structure(mount_point));

    // Unmount the image
    std::string cmd3 = get_hcrypt_path() + " umount '" + image_path.string() + "' '" + 
                      mount_point.string() + "'";
    std::cout << "\nRunning command 3: " << cmd3 << std::endl;
    EXPECT_EQ(system(cmd3.c_str()), 0);
}

TEST_F(HcryptTest, CreateCompressedImage) {
    
    // Create compressed encrypted image
    std::string cmd1 = get_hcrypt_path() + " image '" + test_dir.string() + "' '" + 
                      image_path.string() + "' --zstd --key-file '" + password_file.string() + "'";
    std::cout << "\nRunning command 1: " << cmd1 << std::endl;
    EXPECT_EQ(system(cmd1.c_str()), 0);

    // Verify compressed image exists
    EXPECT_TRUE(fs::exists(image_path.string() + ".zst"));

    // Mount the compressed image
    std::string cmd2 = get_hcrypt_path() + " mount '" + image_path.string() + ".zst' '" + 
                      mount_point.string() + "' --key-file '" + password_file.string() + "'";
    std::cout << "\nRunning command 2: " << cmd2 << std::endl;
    EXPECT_EQ(system(cmd2.c_str()), 0);

    // Verify the mounted filesystem
    EXPECT_TRUE(verify_directory_structure(mount_point));

    // Unmount the image
    std::string cmd3 = get_hcrypt_path() + " umount '" + image_path.string() + ".zst' '" + 
                      mount_point.string() + "'";
    std::cout << "\nRunning command 3: " << cmd3 << std::endl;
    EXPECT_EQ(system(cmd3.c_str()), 0);
}

TEST_F(HcryptTest, MountNonexistentImage) {
    return ;
    // Try to mount a non-existent image
    std::string cmd = get_hcrypt_path() + " mount /nonexistent/image.img '" + 
                     mount_point.string() + "' --key-file " + password_file.string() + "'";
    std::cout << "\nRunning command: " << cmd << std::endl;
    EXPECT_NE(system(cmd.c_str()), 0);
}

TEST_F(HcryptTest, MountNonexistentMountPoint) {
    return ;
    // Create encrypted image
    std::string cmd1 = get_hcrypt_path() + " image '" + test_dir.string() + "' '" + 
                      image_path.string() + "' --key-file '" + password_file.string() + "'";
    std::cout << "\nRunning command 1: " << cmd1 << std::endl;
    EXPECT_EQ(system(cmd1.c_str()), 0);

    // Try to mount to a non-existent mount point
    fs::path nonexistent_mount = fs::current_path() / "test-hcrypt" / "nonexistent_mount";
    std::string cmd2 = get_hcrypt_path() + " mount '" + image_path.string() + "' '" + 
                      nonexistent_mount.string() + "' --key-file '" + password_file.string() + "'";
    std::cout << "\nRunning command 2: " << cmd2 << std::endl;
    EXPECT_NE(system(cmd2.c_str()), 0);
}

TEST_F(HcryptTest, UnmountUnmounted) {
    return ;
    // Try to unmount a directory that isn't mounted
    std::string cmd = get_hcrypt_path() + " umount '" + image_path.string() + "' '" + 
                     mount_point.string() + "'";
    std::cout << "\nRunning command: " << cmd << std::endl;
    EXPECT_NE(system(cmd.c_str()), 0);
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
} 