#pragma once

#include "http_file.hh"

#include <filesystem>

namespace fs = std::filesystem;

constexpr const char* kRpackRawContentHeader = "X-Rpack-Content";
constexpr const char* kRpackRawContentValue = "raw";

bool request_wants_raw_content(const httplib::Request& req);

// Extract a ZIP member on demand (cached on the server) and serve unpacked bytes.
// Returns true when the response was handled (including 404/500 for this mode).
bool try_serve_raw_member(const fs::path& software_root, const httplib::Request& req,
                          httplib::Response& res, bool head_only);
