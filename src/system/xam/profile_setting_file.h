/**
 * @file        profile_setting_file.h
 * @brief       Checked replacement of a serialized profile setting
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>

#include <rex/filesystem.h>

namespace rex::system::xam::detail {

// The parent directory must already exist. Never truncate the destination until
// a complete replacement is closed. Each invocation owns a distinct sibling,
// including concurrent calls and another process using the same profile.
inline bool WriteProfileSettingFile(const std::filesystem::path& path,
                                    std::span<const uint8_t> bytes) {
  static std::atomic<uint64_t> sequence{0};
  std::filesystem::path temporary;
  bool created = false;
  for (unsigned attempt = 0; attempt < 16; ++attempt) {
    temporary = path;
    temporary += ".tmp." +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "." +
                 std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
    if (rex::filesystem::CreateNewFile(temporary)) {
      created = true;
      break;
    }
  }
  if (!created) {
    return false;
  }
  struct Cleanup {
    const std::filesystem::path& path;
    ~Cleanup() {
      std::error_code ec;
      std::filesystem::remove(path, ec);
    }
  } cleanup{temporary};

  FILE* file = rex::filesystem::OpenFile(temporary, "wb");
  if (!file) {
    return false;
  }
  const bool written =
      bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
  const bool closed = std::fclose(file) == 0;
  if (!written || !closed) {
    return false;
  }
  // Windows can reject concurrent replacements of the same destination with
  // ERROR_ACCESS_DENIED even though both source files are closed. Serialize
  // publication within this process; temporary-file writes remain parallel.
  static std::mutex publish_mutex;
  const std::lock_guard<std::mutex> publish_lock(publish_mutex);
  std::error_code ec;
  std::filesystem::rename(temporary, path, ec);
  return !ec;
}

}  // namespace rex::system::xam::detail
