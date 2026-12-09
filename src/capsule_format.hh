#pragma once

#include "storage_backend.hh"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace capsule {

constexpr const char* kFormatId = "capsule-hpack-v1";

constexpr const char* kNamespaceSqsh = "namespace.sqsh";
constexpr const char* kManifestJson = "manifest.json";
constexpr const char* kPayloadsDir = "payloads";
constexpr const char* kPrimaryPayload = "payloads/payload-0001.zip";
constexpr const char* kPayloadManifest = "payloads/payloads.manifest";

constexpr const char* kLegacySqsh = "archive.sqsh";
constexpr const char* kLegacyJson = "archive.json";
constexpr const char* kLegacyZip = "archive.zip";
constexpr const char* kLegacyZipManifest = "archive.zip.manifest";

enum class Layout {
    Legacy,
    Capsule,
};

struct ResolvedLayout {
    Layout kind = Layout::Legacy;
    std::string namespace_relpath = kLegacySqsh;
    std::string metadata_relpath = kLegacyJson;
};

// Detect layout from files present under an archive directory.
ResolvedLayout detect_layout(const fs::path& archive_dir);

Layout detect_layout_kind(const fs::path& archive_dir);

bool is_capsule_manifest_content(const std::string& json);

fs::path namespace_sqsh_path(const fs::path& archive_dir);
fs::path metadata_json_path(const fs::path& archive_dir);

fs::path primary_payload_path(const fs::path& archive_dir);

std::string read_metadata_file_text(const fs::path& archive_dir);

std::optional<std::string> read_metadata_string_field(const fs::path& archive_dir,
                                                      const char* field);
std::optional<uint64_t> read_metadata_uint64_field(const fs::path& archive_dir,
                                                   const char* field);

// Metadata artifacts staged locally and synced with --remote (ZIP volumes excluded).
std::vector<std::string> staged_metadata_names(Layout layout);

inline std::vector<std::string> staged_metadata_names(bool capsule_mode) {
    return staged_metadata_names(capsule_mode ? Layout::Capsule : Layout::Legacy);
}

// Build manifest.json from an archive.json-shaped stats document.
std::string compose_manifest(const std::string& stats_json,
                             const std::vector<std::string>& payload_relpaths);

std::string json_escape(const std::string& value);

std::string primary_payload_relpath(unsigned volume_index);

// Discover payload ZIP paths for Capsule layout (empty if not capsule / not found).
std::vector<std::string> discover_payload_paths(const std::string& archive_dir,
                                                StorageBackend backend);

// Fetch namespace.sqsh, falling back to archive.sqsh on remote storage.
bool fetch_namespace_sqsh_file(const ArchiveLocation& remote, const fs::path& local_path);

// Payload volume relpaths under archive_dir (from manifest or zip manifest).
std::vector<std::string> discover_payload_relpaths(const fs::path& archive_dir);

}  // namespace capsule
