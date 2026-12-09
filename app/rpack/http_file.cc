#include "http_file.hh"

#include <fstream>

bool parse_byte_range(const std::string& range_header, uint64_t file_size, uint64_t& start_out,
                      uint64_t& end_out) {
    if (range_header.rfind("bytes=", 0) != 0) {
        return false;
    }
    const std::string spec = range_header.substr(6);
    const auto dash = spec.find('-');
    if (dash == std::string::npos) {
        return false;
    }

    const std::string start_str = spec.substr(0, dash);
    const std::string end_str = spec.substr(dash + 1);

    try {
        if (start_str.empty()) {
            if (end_str.empty()) {
                return false;
            }
            uint64_t suffix = std::stoull(end_str);
            if (suffix == 0 || file_size == 0) {
                return false;
            }
            if (suffix > file_size) {
                suffix = file_size;
            }
            start_out = file_size - suffix;
            end_out = file_size - 1;
            return true;
        }

        start_out = std::stoull(start_str);
        if (file_size == 0 || start_out >= file_size) {
            return false;
        }
        if (end_str.empty()) {
            end_out = file_size - 1;
        } else {
            end_out = std::stoull(end_str);
        }
        if (end_out >= file_size) {
            end_out = file_size - 1;
        }
        return start_out <= end_out;
    } catch (...) {
        return false;
    }
}

void serve_file_response(const fs::path& resolved, const httplib::Request& req,
                         httplib::Response& res, bool head_only) {
    std::error_code ec;
    const uint64_t file_size = fs::file_size(resolved, ec);
    if (ec) {
        res.status = 500;
        res.set_content("Failed to stat file", "text/plain");
        return;
    }

    res.set_header("Accept-Ranges", "bytes");
    res.set_header("Content-Type", "application/octet-stream");

    uint64_t start = 0;
    uint64_t end = file_size > 0 ? file_size - 1 : 0;
    bool partial = false;

    if (req.has_header("Range")) {
        if (!parse_byte_range(req.get_header_value("Range"), file_size, start, end)) {
            res.status = 416;
            res.set_header("Content-Range", "bytes */" + std::to_string(file_size));
            res.set_content("Range not satisfiable", "text/plain");
            return;
        }
        partial = true;
    }

    const uint64_t length = (file_size == 0 || end < start) ? 0 : (end - start + 1);
    res.set_header("Content-Length", std::to_string(length));
    if (partial) {
        res.status = 206;
        res.set_header("Content-Range", "bytes " + std::to_string(start) + "-" +
                                            std::to_string(end) + "/" + std::to_string(file_size));
    } else {
        res.status = 200;
    }

    if (head_only) {
        return;
    }

    if (length == 0) {
        res.body.clear();
        return;
    }

    std::ifstream ifs(resolved, std::ios::binary);
    if (!ifs) {
        res.status = 500;
        res.set_content("Failed to read file", "text/plain");
        return;
    }
    ifs.seekg(static_cast<std::streamoff>(start));
    std::string content(static_cast<size_t>(length), '\0');
    ifs.read(content.data(), static_cast<std::streamsize>(length));
    if (!ifs) {
        res.status = 500;
        res.set_content("Failed to read file", "text/plain");
        return;
    }
    res.set_content(std::move(content), "application/octet-stream");
}
