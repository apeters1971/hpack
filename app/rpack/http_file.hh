#pragma once

#include <cpp-httplib/httplib.h>

#include <cstdint>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;

bool parse_byte_range(const std::string& range_header, uint64_t file_size, uint64_t& start_out,
                      uint64_t& end_out);

void serve_file_response(const fs::path& resolved, const httplib::Request& req,
                         httplib::Response& res, bool head_only);
