#pragma once

#include "archive_paths.hh"

#include <filesystem>
#include <string>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

bool hpurge_apply(const ArchiveLocation& archive_loc,
                  const ArchiveLocation& zip_loc,
                  const std::unordered_set<std::string>& purge_paths,
                  uint64_t min_size_bytes,
                  bool remote_mode);
