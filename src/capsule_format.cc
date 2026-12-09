#include "capsule_format.hh"

#include "storage_io.hh"
#include "storage_sync.hh"

#include <cctype>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace capsule {
namespace {

std::optional<std::string> read_json_string_field(const std::string& json, const char* field) {
    const std::string key = std::string("\"") + field + "\": \"";
    auto pos = json.find(key);
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    pos += key.size();
    auto end = json.find('"', pos);
    if (end == std::string::npos) {
        return std::nullopt;
    }
    return json.substr(pos, end - pos);
}

std::optional<uint64_t> read_json_uint64_field(const std::string& json, const char* field) {
    const std::string key = std::string("\"") + field + "\": ";
    auto pos = json.find(key);
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    pos += key.size();
    size_t end = pos;
    while (end < json.size() && std::isdigit(static_cast<unsigned char>(json[end]))) {
        ++end;
    }
    if (end == pos) {
        return std::nullopt;
    }
    try {
        return std::stoull(json.substr(pos, end - pos));
    } catch (...) {
        return std::nullopt;
    }
}

std::string join_dir_file(const std::string& dir, const std::string& file) {
    if (dir.empty()) {
        return file;
    }
    if (dir.back() == '/') {
        return dir + file;
    }
    return dir + "/" + file;
}

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

std::vector<std::string> parse_payload_paths_from_manifest(const std::string& json,
                                                           const std::string& archive_dir) {
    std::vector<std::string> out;
    const std::string marker = "\"payloads\": [";
    auto pos = json.find(marker);
    if (pos == std::string::npos) {
        return out;
    }
    pos += marker.size();
    const auto end = json.find(']', pos);
    if (end == std::string::npos) {
        return out;
    }
    const std::string block = json.substr(pos, end - pos);
    const std::string path_key = "\"path\": \"";
    size_t at = 0;
    while ((at = block.find(path_key, at)) != std::string::npos) {
        at += path_key.size();
        const auto quote = block.find('"', at);
        if (quote == std::string::npos) {
            break;
        }
        out.push_back(join_dir_file(archive_dir, block.substr(at, quote - at)));
        at = quote + 1;
    }
    return out;
}

}  // namespace

bool is_capsule_manifest_content(const std::string& json) {
    return json.find("\"format\": \"capsule-hpack-v1\"") != std::string::npos ||
           json.find("\"format\":\"capsule-hpack-v1\"") != std::string::npos;
}

ResolvedLayout detect_layout(const fs::path& archive_dir) {
    ResolvedLayout layout;
    const fs::path manifest = archive_dir / kManifestJson;
    if (fs::exists(manifest)) {
        std::ifstream in(manifest);
        const std::string content((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
        if (is_capsule_manifest_content(content)) {
            layout.kind = Layout::Capsule;
            layout.namespace_relpath = kNamespaceSqsh;
            layout.metadata_relpath = kManifestJson;
            if (auto ns = read_json_string_field(content, "namespace")) {
                layout.namespace_relpath = *ns;
            }
            return layout;
        }
    }
    return layout;
}

Layout detect_layout_kind(const fs::path& archive_dir) {
    return detect_layout(archive_dir).kind;
}

fs::path namespace_sqsh_path(const fs::path& archive_dir) {
    const ResolvedLayout layout = detect_layout(archive_dir);
    return archive_dir / layout.namespace_relpath;
}

fs::path metadata_json_path(const fs::path& archive_dir) {
    const ResolvedLayout layout = detect_layout(archive_dir);
    return archive_dir / layout.metadata_relpath;
}

fs::path primary_payload_path(const fs::path& archive_dir) {
    if (detect_layout_kind(archive_dir) == Layout::Capsule) {
        const auto paths =
            discover_payload_paths(archive_dir.string(), StorageBackend::Posix);
        if (!paths.empty()) {
            return fs::path(paths[0]);
        }
        return archive_dir / kPrimaryPayload;
    }
    return archive_dir / kLegacyZip;
}

std::string read_metadata_file_text(const fs::path& archive_dir) {
    const fs::path path = metadata_json_path(archive_dir);
    if (!fs::exists(path)) {
        const fs::path legacy = archive_dir / kLegacyJson;
        if (!fs::exists(legacy)) {
            return {};
        }
        std::ifstream in(legacy);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    std::ifstream in(path);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::optional<std::string> read_metadata_string_field(const fs::path& archive_dir,
                                                      const char* field) {
    const std::string content = read_metadata_file_text(archive_dir);
    if (content.empty()) {
        return std::nullopt;
    }
    return read_json_string_field(content, field);
}

std::optional<uint64_t> read_metadata_uint64_field(const fs::path& archive_dir,
                                                   const char* field) {
    const std::string content = read_metadata_file_text(archive_dir);
    if (content.empty()) {
        return std::nullopt;
    }
    return read_json_uint64_field(content, field);
}

std::vector<std::string> staged_metadata_names(Layout layout) {
    if (layout == Layout::Capsule) {
        return {
            kNamespaceSqsh,
            kManifestJson,
            "archive.sqlt",
            "archive.log",
            "archive.deleted",
            "mksquashfs.log",
        };
    }
    return {
        kLegacySqsh,
        kLegacyJson,
        "archive.sqlt",
        "archive.log",
        "archive.deleted",
        "mksquashfs.log",
    };
}

std::string json_escape(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 8);
    for (char ch : value) {
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out += ch; break;
        }
    }
    return out;
}

std::string primary_payload_relpath(unsigned volume_index) {
    std::ostringstream oss;
    oss << kPayloadsDir << "/payload-" << std::setfill('0') << std::setw(4) << (volume_index + 1)
        << ".zip";
    return oss.str();
}

std::string compose_manifest(const std::string& stats_json,
                             const std::vector<std::string>& payload_relpaths) {
    std::string body = trim(stats_json);
    if (!body.empty() && body.front() == '{') {
        body.erase(body.begin());
    }
    while (!body.empty() && (body.back() == '}' || std::isspace(static_cast<unsigned char>(body.back())))) {
        body.pop_back();
    }

    std::ostringstream out;
    out << "{\n";
    out << "  \"format\": \"" << kFormatId << "\",\n";
    out << "  \"namespace\": \"" << kNamespaceSqsh << "\",\n";
    out << "  \"payloads\": [\n";
    for (size_t i = 0; i < payload_relpaths.size(); ++i) {
        if (i > 0) {
            out << ",\n";
        }
        out << "    {\"id\": \"payload-" << std::setfill('0') << std::setw(4) << (i + 1)
            << "\", \"path\": \"" << json_escape(payload_relpaths[i]) << "\"}";
    }
    out << "\n  ],\n";
    out << body << "\n}\n";
    return out.str();
}

std::vector<std::string> discover_payload_paths(const std::string& archive_dir,
                                                StorageBackend backend) {
    const std::string manifest_path = join_dir_file(archive_dir, kManifestJson);
    if (storage_exists(manifest_path, backend)) {
        std::string content;
        if (storage_read_text(manifest_path, backend, content) && is_capsule_manifest_content(content)) {
            auto paths = parse_payload_paths_from_manifest(content, archive_dir);
            if (!paths.empty()) {
                return paths;
            }
        }
    }

    const std::string payload_manifest = join_dir_file(archive_dir, kPayloadManifest);
    if (storage_exists(payload_manifest, backend)) {
        std::string content;
        if (!storage_read_text(payload_manifest, backend, content)) {
            return {};
        }
        std::vector<std::string> volumes;
        std::istringstream in(content);
        std::string line;
        while (std::getline(in, line)) {
            line = trim(line);
            if (line.empty() || line[0] == '#') {
                continue;
            }
            if (line.rfind("volume_size_limit=", 0) == 0) {
                continue;
            }
            volumes.push_back(join_dir_file(archive_dir, line));
        }
        if (!volumes.empty()) {
            return volumes;
        }
    }

    const std::string primary = join_dir_file(archive_dir, kPrimaryPayload);
    if (storage_exists(primary, backend)) {
        return {primary};
    }
    return {};
}

bool fetch_namespace_sqsh_file(const ArchiveLocation& remote, const fs::path& local_path) {
    if (storage_fetch_file(remote, kNamespaceSqsh, local_path)) {
        return true;
    }
    return storage_fetch_file(remote, kLegacySqsh, local_path);
}

std::vector<std::string> discover_payload_relpaths(const fs::path& archive_dir) {
    const std::string dir = archive_dir.string();
    if (detect_layout_kind(archive_dir) == Layout::Capsule) {
        const fs::path manifest = archive_dir / kManifestJson;
        if (fs::exists(manifest)) {
            std::ifstream in(manifest);
            const std::string content((std::istreambuf_iterator<char>(in)),
                                      std::istreambuf_iterator<char>());
            auto paths = parse_payload_paths_from_manifest(content, dir);
            if (!paths.empty()) {
                std::vector<std::string> rels;
                rels.reserve(paths.size());
                for (const auto& abs : paths) {
                    if (abs.rfind(dir, 0) == 0) {
                        std::string rel = abs.substr(dir.size());
                        while (!rel.empty() && rel.front() == '/') {
                            rel.erase(rel.begin());
                        }
                        rels.push_back(rel);
                    } else {
                        rels.push_back(abs);
                    }
                }
                return rels;
            }
        }
        return {kPrimaryPayload};
    }

    const fs::path legacy_manifest = archive_dir / kLegacyZipManifest;
    if (fs::exists(legacy_manifest)) {
        std::ifstream in(legacy_manifest);
        std::vector<std::string> rels;
        std::string line;
        while (std::getline(in, line)) {
            line = trim(line);
            if (line.empty() || line[0] == '#') {
                continue;
            }
            if (line.rfind("volume_size_limit=", 0) == 0) {
                continue;
            }
            rels.push_back(line);
        }
        if (!rels.empty()) {
            return rels;
        }
    }
    if (fs::exists(archive_dir / kLegacyZip)) {
        return {kLegacyZip};
    }
    return {"archive.0.zip"};
}

}  // namespace capsule
