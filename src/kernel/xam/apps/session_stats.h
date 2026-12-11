/**
 * @file        session_stats.h
 * @brief       Bounded decoding of XGI session statistics messages
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */

#pragma once

#include <cstdint>
#include <optional>
#include <span>

#include <rex/memory/utils.h>

namespace rex::kernel::xam::apps::detail {

struct SessionStatsWrite {
  uint32_t session;
  uint64_t xuid;
  uint32_t view_count;
  uint32_t views;
};

inline std::optional<SessionStatsWrite> DecodeSessionStatsWrite(std::span<const uint8_t> bytes) {
  if (bytes.size() < 24) {
    return std::nullopt;
  }
  // XUID is doubleword-aligned, with four padding bytes after the session.
  return SessionStatsWrite{memory::load_and_swap<uint32_t>(bytes.data()),
                           memory::load_and_swap<uint64_t>(bytes.data() + 8),
                           memory::load_and_swap<uint32_t>(bytes.data() + 16),
                           memory::load_and_swap<uint32_t>(bytes.data() + 20)};
}

inline std::optional<uint32_t> DecodeSessionStatsFlush(std::span<const uint8_t> bytes) {
  if (bytes.size() < 4) {
    return std::nullopt;
  }
  // Flush carries only a session, never a views array.
  return memory::load_and_swap<uint32_t>(bytes.data());
}

}  // namespace rex::kernel::xam::apps::detail
