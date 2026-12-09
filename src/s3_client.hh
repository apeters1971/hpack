#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

struct S3Location {
    std::string bucket;
    std::string key;
    std::string region;
    std::string endpoint;  // host only, e.g. s3.amazonaws.com or minio.example.com
    bool path_style = false;
};

struct S3ObjectInfo {
    std::string key;  // relative to list prefix, no leading slash
    uint64_t size = 0;
};

bool s3_storage_available();
bool s3_parse_uri(const std::string& uri, S3Location& out);

// Build object location under a bucket/prefix base.
S3Location s3_child_location(const S3Location& base, const std::string& relative_key);

bool s3_object_exists(const S3Location& loc);
bool s3_delete_object(const S3Location& loc);
bool s3_read_object(const S3Location& loc, std::string& out);
bool s3_read_object_range(const S3Location& loc, int64_t offset, int64_t length, std::string& out);
bool s3_write_object(const S3Location& loc, const std::string& data);

// Streaming PUT with known Content-Length (uses UNSIGNED-PAYLOAD signing).
using S3StreamReadFn = std::function<size_t(char* buffer, size_t capacity)>;
bool s3_upload_stream(const S3Location& loc, uint64_t content_length, const S3StreamReadFn& read_fn);

bool s3_list_prefix(const S3Location& loc, std::vector<std::string>& basenames);

// List all objects under prefix recursively (relative keys and sizes).
bool s3_list_objects_recursive(const S3Location& loc, std::vector<S3ObjectInfo>& objects);
