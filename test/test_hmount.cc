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

class HmountTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Create temporary directories for testing
        test_dir = fs::current_path() / "test-hmount" / "hpack_test";
        archive_prefix = fs::current_path() / "test-hmount" / "backups";
        archive_name = "hpack_test_archive";
        archive_dir = archive_prefix / archive_name;
        mount_point = fs::current_path() / "test-hmount" / "hpack_mount";

        fs::remove_all(test_dir);
        fs::remove_all(archive_prefix);
        fs::remove_all(mount_point);

        create_test_directory(test_dir);
        fs::create_directories(archive_prefix);
        fs::create_directories(mount_point);
    }

    void TearDown() override {
        fs::remove_all(test_dir);
        fs::remove_all(archive_prefix);
        fs::remove_all(mount_point);
    }

    fs::path test_dir;
    fs::path archive_prefix;
    std::string archive_name;
    fs::path archive_dir;
    fs::path mount_point;
    
    // Get the path to the hpack executable
    std::string get_hpack_path() {
        return fs::path(CMAKE_BINARY_DIR) / "hpack";
    }
    
    // Get the path to the hmount executable
    std::string get_hmount_path() {
        return fs::path(CMAKE_BINARY_DIR) / "hmount";
    }
};

TEST_F(HmountTest, BasicMount) {
    // First create a backup
    std::string cmd1 = get_hpack_path() + " '" + test_dir.string() + "' '" +
                      archive_prefix.string() + "/' '" + archive_name + "'";
    std::cout << "\nRunning command 1: " << cmd1 << std::endl;
    EXPECT_EQ(system(cmd1.c_str()), 0);

    // Mount the archive
    std::string cmd2 = get_hmount_path() + " '" + archive_prefix.string() + "/' '" +
                      archive_name + "' '" + mount_point.string() + "/'";
    std::cout << "\nRunning command 2: " << cmd2 << std::endl;
    EXPECT_EQ(system(cmd2.c_str()), 0);

    // Verify the mounted filesystem
    EXPECT_TRUE(verify_directory_structure(mount_point));

    // Unmount the filesystem
    std::string cmd3 = get_hmount_path() + " -u '" + mount_point.string() + "/'";
    std::cout << "\nRunning command 3: " << cmd3 << std::endl;
    EXPECT_EQ(system(cmd3.c_str()), 0);
}

TEST_F(HmountTest, MountNonexistentArchive) {
    // Try to mount a non-existent archive
    std::string cmd = get_hmount_path() + " '" + archive_prefix.string() + "/' nonexistent '" +
                     mount_point.string() + "/'";
    std::cout << "\nRunning command: " << cmd << std::endl;
    EXPECT_NE(system(cmd.c_str()), 0);
}

TEST_F(HmountTest, UnmountUnmounted) {
    // Try to unmount a directory that isn't mounted
    std::string cmd = get_hmount_path() + " -u '" + mount_point.string() + "/'";
    std::cout << "\nRunning command: " << cmd << std::endl;
    EXPECT_NE(system(cmd.c_str()), 0);
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
} 