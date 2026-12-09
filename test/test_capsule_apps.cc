#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;

#ifndef CMAKE_BINARY_DIR
#error "CMAKE_BINARY_DIR must be defined for capsule app tests"
#endif

namespace {

int run_cmd(const std::string& cmd) {
    return std::system(cmd.c_str());
}

fs::path binary_path(const char* name) {
    return fs::path(CMAKE_BINARY_DIR) / name;
}

TEST(CapsuleApps, BinariesExist) {
    EXPECT_TRUE(fs::exists(binary_path("capsule")));
    EXPECT_TRUE(fs::exists(binary_path("capsulefs")));
    EXPECT_TRUE(fs::exists(binary_path("rpack")));
}

TEST(CapsuleApps, HelpExitsZero) {
    EXPECT_EQ(run_cmd(binary_path("capsule").string() + " --help"), 0);
    EXPECT_EQ(run_cmd(binary_path("capsulefs").string() + " --help"), 0);
}

}  // namespace

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
