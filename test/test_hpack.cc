#include <gtest/gtest.h>
#include "xrdcl_prepare.hh"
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

    std::ofstream(dir / "file1.txt") << "test content 1";
    std::ofstream(dir / "file2.txt") << "test content 2";

    fs::create_directories(dir / "subdir");
    std::ofstream(dir / "subdir" / "file3.txt") << "test content 3";

    fs::create_symlink("file1.txt", dir / "symlink.txt");
    mknod((dir / "devfile").c_str(), S_IFBLK | 0666, makedev(1, 1));
}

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

bool verify_archive(const fs::path& dir) {
    if (!fs::exists(dir / "archive.sqsh")) return false;
    return fs::exists(dir / "archive.zip") || fs::exists(dir / "archive.0.zip");
}

bool verify_capsule_archive(const fs::path& dir) {
    if (!fs::exists(dir / "namespace.sqsh")) return false;
    if (!fs::exists(dir / "manifest.json")) return false;
    return fs::exists(dir / "payloads" / "payload-0001.zip");
}

bool verify_capsule_manifest(const fs::path& dir) {
    std::ifstream manifest(dir / "manifest.json");
    if (!manifest) return false;
    const std::string content((std::istreambuf_iterator<char>(manifest)),
                              std::istreambuf_iterator<char>());
    return content.find("capsule-hpack-v1") != std::string::npos;
}

bool verify_file_contents(const fs::path& file, const std::string& expected) {
    std::ifstream f(file);
    std::string content((std::istreambuf_iterator<char>(f)),
                        std::istreambuf_iterator<char>());
    return content == expected;
}

void create_package_fixture(const fs::path& dir) {
    fs::create_directories(dir / "subdir");
    std::ofstream(dir / "hello.txt") << "hello package";
    std::ofstream(dir / "subdir" / "nested.txt") << "nested content";
    fs::create_symlink("hello.txt", dir / "link.txt");
}

bool verify_package_restore(const fs::path& dir) {
    if (!fs::exists(dir / "hello.txt")) return false;
    if (!fs::exists(dir / "subdir" / "nested.txt")) return false;
    if (!fs::is_symlink(dir / "link.txt")) return false;
    return verify_file_contents(dir / "hello.txt", "hello package") &&
           verify_file_contents(dir / "subdir" / "nested.txt", "nested content");
}

bool verify_package_archive_json(const fs::path& archive_dir) {
    std::ifstream json(archive_dir / "archive.json");
    if (!json) return false;
    const std::string content((std::istreambuf_iterator<char>(json)),
                              std::istreambuf_iterator<char>());
    return content.find("\"source_type\": \"package\"") != std::string::npos;
}

class HpackTest : public ::testing::Test {
protected:
    void SetUp() override {
        test_dir = fs::current_path() / "test-hpack" / "hpack_test";
        archive_prefix = fs::current_path() / "test-hpack" / "backups";
        archive_name = "hpack_test_archive";
        archive_dir = archive_prefix / archive_name;

        fs::remove_all(test_dir);
        fs::remove_all(archive_dir);
        fs::create_directories(archive_prefix);
        create_test_directory(test_dir);
    }

    void TearDown() override {
        fs::remove_all(test_dir);
        fs::remove_all(archive_prefix);
    }

    fs::path test_dir;
    fs::path archive_prefix;
    std::string archive_name;
    fs::path archive_dir;

    std::string get_hpack_path() const {
        return fs::path(CMAKE_BINARY_DIR) / "hpack";
    }

    std::string get_hunpack_path() const {
        return fs::path(CMAKE_BINARY_DIR) / "hunpack";
    }

    std::string hpack_cmd(const std::string& extra_args = "") const {
        return get_hpack_path() + " '" + test_dir.string() + "' '" +
               archive_prefix.string() + "/' '" + archive_name + "'" + extra_args;
    }
};

TEST_F(HpackTest, BasicPack) {
    std::string cmd = hpack_cmd();
    std::cout << "\nRunning command: " << cmd << std::endl;
    EXPECT_EQ(system(cmd.c_str()), 0);
    EXPECT_TRUE(verify_archive(archive_dir));
}

TEST_F(HpackTest, IncrementalBackup) {
    std::string cmd1 = hpack_cmd();
    std::cout << "\nRunning command 1: " << cmd1 << std::endl;
    EXPECT_EQ(system(cmd1.c_str()), 0);

    std::ofstream(test_dir / "file1.txt") << "modified content";

    const std::string incr_name = "hpack_incr_archive";
    fs::path incr_archive_dir = archive_prefix / incr_name;
    fs::remove_all(incr_archive_dir);

    std::string cmd2 = get_hpack_path() + " '" + test_dir.string() + "' '" +
                       archive_prefix.string() + "/' '" + incr_name + "' --ref '" +
                       archive_prefix.string() + "/' '" + archive_name + "'";
    std::cout << "\nRunning command 2: " << cmd2 << std::endl;
    EXPECT_EQ(system(cmd2.c_str()), 0);

    fs::path unpack_dir = fs::current_path() / "test-hpack" / "hpack_unpack_test";
    fs::remove_all(unpack_dir);

    std::string cmd3 = get_hunpack_path() + " '" + archive_prefix.string() + "/' '" +
                       incr_name + "' '" + unpack_dir.string() + "/'";
    std::cout << "\nRunning command 3: " << cmd3 << std::endl;
    EXPECT_EQ(system(cmd3.c_str()), 0);

    EXPECT_TRUE(verify_file_contents(unpack_dir / "file1.txt", "modified content"));
    EXPECT_TRUE(verify_file_contents(unpack_dir / "file2.txt", "test content 2"));
    EXPECT_TRUE(verify_directory_structure(unpack_dir));

    fs::remove_all(unpack_dir);
}

TEST_F(HpackTest, Unpack) {
    std::string cmd1 = hpack_cmd();
    std::cout << "\nRunning command 1: " << cmd1 << std::endl;
    EXPECT_EQ(system(cmd1.c_str()), 0);

    fs::path unpack_dir = fs::current_path() / "test-hpack" / "hpack_unpack";
    fs::remove_all(unpack_dir);

    std::string cmd2 = get_hunpack_path() + " '" + archive_prefix.string() + "/' '" +
                       archive_name + "' '" + unpack_dir.string() + "/' ";
    std::cout << "\nRunning command 2: " << cmd2 << std::endl;
    EXPECT_EQ(system(cmd2.c_str()), 0);
    EXPECT_TRUE(verify_directory_structure(unpack_dir));
    fs::remove_all(unpack_dir);
}

TEST_F(HpackTest, ErrorHandling) {
    std::string cmd1 = get_hpack_path() + " /nonexistent/dir/ '" +
                       archive_prefix.string() + "/' '" + archive_name + "'";
    std::cout << "\nRunning command 1: " << cmd1 << std::endl;
    EXPECT_NE(system(cmd1.c_str()), 0);

    std::string cmd2 = get_hpack_path() + " '" + test_dir.string() + "' '" +
                       archive_prefix.string() + "/' 'bad/name'";
    std::cout << "\nRunning command 2: " << cmd2 << std::endl;
    EXPECT_NE(system(cmd2.c_str()), 0);
}

TEST_F(HpackTest, CompressionLevels) {
    std::string cmd = hpack_cmd(" --zstd-level=19");
    std::cout << "\nRunning command: " << cmd << std::endl;
    EXPECT_EQ(system(cmd.c_str()), 0);
    EXPECT_TRUE(verify_archive(archive_dir));
}

TEST_F(HpackTest, SilentMode) {
    std::string cmd = hpack_cmd(" -s");
    std::cout << "\nRunning command: " << cmd << std::endl;
    EXPECT_EQ(system(cmd.c_str()), 0);
    EXPECT_TRUE(verify_archive(archive_dir));
}

TEST_F(HpackTest, JsonOutput) {
    std::string cmd = hpack_cmd(" -j");
    std::cout << "\nRunning command: " << cmd << std::endl;
    EXPECT_EQ(system(cmd.c_str()), 0);
    EXPECT_TRUE(verify_archive(archive_dir));
}

TEST_F(HpackTest, CapsulePack) {
    std::string cmd = hpack_cmd(" --capsule --min-size=1");
    std::cout << "\nRunning command: " << cmd << std::endl;
    EXPECT_EQ(system(cmd.c_str()), 0);
    EXPECT_TRUE(verify_capsule_archive(archive_dir));
    EXPECT_TRUE(verify_capsule_manifest(archive_dir));
    EXPECT_FALSE(fs::exists(archive_dir / "archive.sqsh"));
}

TEST_F(HpackTest, CapsuleUnpack) {
    std::string cmd1 = hpack_cmd(" --capsule --min-size=1");
    std::cout << "\nRunning command 1: " << cmd1 << std::endl;
    EXPECT_EQ(system(cmd1.c_str()), 0);
    EXPECT_TRUE(verify_capsule_archive(archive_dir));

    fs::path unpack_dir = fs::current_path() / "test-hpack" / "capsule_unpack";
    fs::remove_all(unpack_dir);

    std::string cmd2 = get_hunpack_path() + " '" + archive_prefix.string() + "/' '" +
                       archive_name + "' '" + unpack_dir.string() + "/' --min-size=1";
    std::cout << "\nRunning command 2: " << cmd2 << std::endl;
    EXPECT_EQ(system(cmd2.c_str()), 0);
    EXPECT_TRUE(verify_directory_structure(unpack_dir));
    fs::remove_all(unpack_dir);
}

#ifdef HAVE_PACKAGE_SOURCE
TEST_F(HpackTest, PackageTarGz) {
    fs::path fixture_root = fs::current_path() / "test-hpack" / "package_fixture";
    fs::path tarball = fs::current_path() / "test-hpack" / "fixture.tar.gz";
    fs::remove_all(fixture_root);
    fs::remove_all(tarball);
    create_package_fixture(fixture_root);

    const std::string tar_cmd =
        "tar -czf '" + tarball.string() + "' -C '" + fixture_root.string() + "' .";
    std::cout << "\nCreating tarball: " << tar_cmd << std::endl;
    ASSERT_EQ(system(tar_cmd.c_str()), 0);

    const std::string pkg_archive_name = "hpack_pkg_archive";
    fs::path pkg_archive_dir = archive_prefix / pkg_archive_name;
    fs::remove_all(pkg_archive_dir);

    const std::string cmd = get_hpack_path() + " '" + tarball.string() + "' '" +
                            archive_prefix.string() + "/' '" + pkg_archive_name +
                            "' --min-size=1";
    std::cout << "\nRunning command: " << cmd << std::endl;
    EXPECT_EQ(system(cmd.c_str()), 0);
    EXPECT_TRUE(verify_archive(pkg_archive_dir));
    EXPECT_TRUE(verify_package_archive_json(pkg_archive_dir));

    fs::path unpack_dir = fs::current_path() / "test-hpack" / "hpack_pkg_unpack";
    fs::remove_all(unpack_dir);
    const std::string unpack_cmd = get_hunpack_path() + " '" + archive_prefix.string() +
                                   "/' '" + pkg_archive_name + "' '" + unpack_dir.string() +
                                   "/' --min-size=1";
    std::cout << "\nRunning command: " << unpack_cmd << std::endl;
    EXPECT_EQ(system(unpack_cmd.c_str()), 0);
    EXPECT_TRUE(verify_package_restore(unpack_dir));

    fs::remove_all(fixture_root);
    fs::remove_all(tarball);
    fs::remove_all(unpack_dir);
    fs::remove_all(pkg_archive_dir);
}
#endif

TEST(XrdclAuthz, AppendsTokenToRootUrls) {
    const std::string previous = xrdcl_authz_token();
    xrdcl_set_authz_token("s3cr3t");

    EXPECT_EQ(xrdcl_url_with_authz("root://eos.example.org//eos/project/archive.zip"),
              "root://eos.example.org//eos/project/archive.zip?authz=s3cr3t");
    EXPECT_EQ(xrdcl_url_with_authz("xrd://eos.example.org//eos/project/archive.0.zip"),
              "xrd://eos.example.org//eos/project/archive.0.zip?authz=s3cr3t");
    EXPECT_EQ(xrdcl_url_with_authz("root://eos.example.org//eos/project/archive.zip?ofs.osslib=eos"),
              "root://eos.example.org//eos/project/archive.zip?ofs.osslib=eos&authz=s3cr3t");
    EXPECT_EQ(xrdcl_url_with_authz(
                  "root://eos.example.org//eos/project/archive.zip?authz=already"),
              "root://eos.example.org//eos/project/archive.zip?authz=already");
    EXPECT_EQ(xrdcl_url_with_authz("/backup/archive.zip"), "/backup/archive.zip");
    EXPECT_EQ(xrdcl_path_with_authz("/eos/project/archive.zip"),
              "/eos/project/archive.zip?authz=s3cr3t");
    EXPECT_EQ(xrdcl_redact_authz("root://host//path?authz=s3cr3t"),
              "root://host//path?authz=<redacted>");
    EXPECT_EQ(xrdcl_redact_authz("root://host//path?foo=1&authz=s3cr3t&bar=2"),
              "root://host//path?foo=1&authz=<redacted>&bar=2");

    bool error = false;
    EXPECT_TRUE(parse_authz_cli_arg("--authz=s3cr3t", &error));
    EXPECT_FALSE(error);
    error = false;
    EXPECT_TRUE(parse_authz_cli_arg("--authz=other", &error));
    EXPECT_TRUE(error);
    error = false;
    EXPECT_TRUE(parse_authz_cli_arg("--authz=", &error));
    EXPECT_TRUE(error);
    EXPECT_FALSE(parse_authz_cli_arg("--zip-prefix=root://host//", &error));

    xrdcl_set_authz_token("");
    EXPECT_EQ(xrdcl_url_with_authz("root://eos.example.org//eos/project/archive.zip"),
              "root://eos.example.org//eos/project/archive.zip");
    xrdcl_set_authz_token(previous);
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
