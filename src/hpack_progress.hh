#pragma once

#include <cstdint>
#include <iosfwd>
#include <string>

void hpack_progress_set_console(std::streambuf* console_buf);

void print_progress_bar(const std::string& title, size_t done, size_t total,
                        uint64_t bytes_done = 0, uint64_t bytes_total = 0,
                        bool silent = false);

void print_package_progress(size_t entries, size_t files, size_t dirs,
                            const std::string& current_path, uint64_t zip_bytes_done,
                            bool silent = false);

std::string format_compact_bytes(uint64_t bytes);

void hpack_progress_newline(bool silent = false);
