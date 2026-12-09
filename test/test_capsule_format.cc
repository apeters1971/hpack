#include "capsule_format.hh"
#include "storage_sync.hh"

#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <filesystem>

namespace fs = std::filesystem;

namespace {

fs::path make_fixture(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("capsule_test_" + name);
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

void write_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path);
    ASSERT_TRUE(out);
    out << content;
}

class CapsuleFormatTest : public ::testing::Test {
protected:
    std::vector<fs::path> fixtures_;

    fs::path add_fixture(const std::string& name) {
        fixtures_.push_back(make_fixture(name));
        return fixtures_.back();
    }

    void TearDown() override {
        for (const auto& dir : fixtures_) {
            fs::remove_all(dir);
        }
    }
};

}  // namespace

TEST_F(CapsuleFormatTest, IsCapsuleManifestContent) {
    EXPECT_TRUE(capsule::is_capsule_manifest_content(R"({"format": "capsule-hpack-v1"})"));
    EXPECT_TRUE(capsule::is_capsule_manifest_content(R"({"format":"capsule-hpack-v1"})"));
    EXPECT_FALSE(capsule::is_capsule_manifest_content(R"({"source_type": "package"})"));
}

TEST_F(CapsuleFormatTest, DetectLegacyLayout) {
    const fs::path dir = add_fixture("legacy");
    write_file(dir / "archive.json", R"({"min_size_bytes": 4096})");
    write_file(dir / "archive.sqsh", "sqsh");

    const capsule::ResolvedLayout layout = capsule::detect_layout(dir);
    EXPECT_EQ(layout.kind, capsule::Layout::Legacy);
    EXPECT_EQ(layout.namespace_relpath, capsule::kLegacySqsh);
    EXPECT_EQ(layout.metadata_relpath, capsule::kLegacyJson);
}

TEST_F(CapsuleFormatTest, DetectCapsuleLayout) {
    const fs::path dir = add_fixture("capsule");
    write_file(dir / capsule::kManifestJson,
               R"({
  "format": "capsule-hpack-v1",
  "namespace": "namespace.sqsh",
  "payloads": [{"id": "payload-0001", "path": "payloads/payload-0001.zip"}],
  "min_size_bytes": 262144
})");
    write_file(dir / capsule::kNamespaceSqsh, "sqsh");

    const capsule::ResolvedLayout layout = capsule::detect_layout(dir);
    EXPECT_EQ(layout.kind, capsule::Layout::Capsule);
    EXPECT_EQ(layout.namespace_relpath, "namespace.sqsh");
}

TEST_F(CapsuleFormatTest, NamespaceAndMetadataPaths) {
    const fs::path legacy = add_fixture("legacy_paths");
    write_file(legacy / capsule::kLegacyJson, "{}");
    write_file(legacy / capsule::kLegacySqsh, "x");
    EXPECT_EQ(capsule::namespace_sqsh_path(legacy).filename(), capsule::kLegacySqsh);
    EXPECT_EQ(capsule::metadata_json_path(legacy).filename(), capsule::kLegacyJson);

    const fs::path cap = add_fixture("capsule_paths");
    write_file(cap / capsule::kManifestJson, R"({"format": "capsule-hpack-v1"})");
    write_file(cap / capsule::kNamespaceSqsh, "x");
    EXPECT_EQ(capsule::namespace_sqsh_path(cap).filename(), capsule::kNamespaceSqsh);
    EXPECT_EQ(capsule::metadata_json_path(cap).filename(), capsule::kManifestJson);
}

TEST_F(CapsuleFormatTest, ComposeManifestWrapsStats) {
    const std::string stats = R"(
  "min_size_bytes": 262144,
  "files": {"total_regular": 3}
)";
    const std::string manifest =
        capsule::compose_manifest(stats, {capsule::kPrimaryPayload, "payloads/payload-0002.zip"});

    EXPECT_NE(manifest.find("\"format\": \"capsule-hpack-v1\""), std::string::npos);
    EXPECT_NE(manifest.find("\"namespace\": \"namespace.sqsh\""), std::string::npos);
    EXPECT_NE(manifest.find("\"path\": \"payloads/payload-0001.zip\""), std::string::npos);
    EXPECT_NE(manifest.find("\"path\": \"payloads/payload-0002.zip\""), std::string::npos);
    EXPECT_NE(manifest.find("\"min_size_bytes\": 262144"), std::string::npos);
    EXPECT_TRUE(capsule::is_capsule_manifest_content(manifest));
}

TEST_F(CapsuleFormatTest, DiscoverPayloadRelpathsCapsule) {
    const fs::path dir = add_fixture("payloads_capsule");
    write_file(dir / capsule::kManifestJson,
               R"({
  "format": "capsule-hpack-v1",
  "payloads": [
    {"id": "payload-0001", "path": "payloads/payload-0001.zip"},
    {"id": "payload-0002", "path": "payloads/payload-0002.zip"}
  ]
})");

    const auto rels = capsule::discover_payload_relpaths(dir);
    ASSERT_EQ(rels.size(), 2u);
    EXPECT_EQ(rels[0], "payloads/payload-0001.zip");
    EXPECT_EQ(rels[1], "payloads/payload-0002.zip");
}

TEST_F(CapsuleFormatTest, DiscoverPayloadRelpathsLegacySingle) {
    const fs::path dir = add_fixture("payloads_legacy");
    write_file(dir / capsule::kLegacyJson, "{}");
    write_file(dir / capsule::kLegacyZip, "zip");

    const auto rels = capsule::discover_payload_relpaths(dir);
    ASSERT_EQ(rels.size(), 1u);
    EXPECT_EQ(rels[0], capsule::kLegacyZip);
}

TEST_F(CapsuleFormatTest, DiscoverPayloadRelpathsLegacyMulti) {
    const fs::path dir = add_fixture("payloads_legacy_multi");
    write_file(dir / capsule::kLegacyJson, "{}");
    write_file(dir / "archive.zip.manifest",
               "# volumes\nvolume_size_limit=1073741824\narchive.0.zip\narchive.1.zip\n");

    const auto rels = capsule::discover_payload_relpaths(dir);
    ASSERT_EQ(rels.size(), 2u);
    EXPECT_EQ(rels[0], "archive.0.zip");
    EXPECT_EQ(rels[1], "archive.1.zip");
}

TEST_F(CapsuleFormatTest, StagedMetadataNames) {
    const auto legacy = capsule::staged_metadata_names(false);
    EXPECT_NE(std::find(legacy.begin(), legacy.end(), capsule::kLegacySqsh), legacy.end());
    EXPECT_NE(std::find(legacy.begin(), legacy.end(), capsule::kLegacyJson), legacy.end());

    const auto cap = capsule::staged_metadata_names(true);
    EXPECT_NE(std::find(cap.begin(), cap.end(), capsule::kNamespaceSqsh), cap.end());
    EXPECT_NE(std::find(cap.begin(), cap.end(), capsule::kManifestJson), cap.end());

    const auto synced = archive_staged_artifact_names(true);
    EXPECT_EQ(synced, cap);
}

TEST_F(CapsuleFormatTest, ReadMetadataFields) {
    const fs::path dir = add_fixture("metadata_fields");
    write_file(dir / capsule::kManifestJson,
               R"({"format": "capsule-hpack-v1", "zip_prefix": "s3://b/p/", "min_size_bytes": 8192})");

    EXPECT_EQ(capsule::read_metadata_string_field(dir, "zip_prefix"), "s3://b/p/");
    ASSERT_TRUE(capsule::read_metadata_uint64_field(dir, "min_size_bytes").has_value());
    EXPECT_EQ(*capsule::read_metadata_uint64_field(dir, "min_size_bytes"), 8192u);
}

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
