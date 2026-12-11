/**
 * @file        session_stats_test.cpp
 * @brief       XGI statistics message layout and truncated payloads
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */

#include <array>
#include <catch2/catch_test_macros.hpp>

#include "../../../src/kernel/xam/apps/session_stats.h"

using namespace rex::kernel::xam::apps::detail;

TEST_CASE("WriteStats decodes its aligned XUID independently of padding",
          "[kernel][session_stats]") {
  const std::array<uint8_t, 24> bytes{0x12, 0x34, 0x56, 0x78, 0xAA, 0xBB, 0xCC, 0xDD,
                                      0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF,
                                      0x00, 0x00, 0x00, 0x03, 0x87, 0x65, 0x43, 0x21};
  auto decoded = DecodeSessionStatsWrite(bytes);
  REQUIRE(decoded);
  CHECK(decoded->session == 0x12345678);
  CHECK(decoded->xuid == 0x0123456789ABCDEFull);
  CHECK(decoded->view_count == 3);
  CHECK(decoded->views == 0x87654321);
  for (size_t size = 0; size < bytes.size(); ++size) {
    CHECK_FALSE(DecodeSessionStatsWrite(std::span(bytes).first(size)));
  }
}

TEST_CASE("FlushStats needs only the session and no views payload", "[kernel][session_stats]") {
  const std::array<uint8_t, 4> bytes{0x12, 0x34, 0x56, 0x78};
  auto decoded = DecodeSessionStatsFlush(bytes);
  REQUIRE(decoded);
  CHECK(*decoded == 0x12345678);
  for (size_t size = 0; size < bytes.size(); ++size) {
    CHECK_FALSE(DecodeSessionStatsFlush(std::span(bytes).first(size)));
  }
}
