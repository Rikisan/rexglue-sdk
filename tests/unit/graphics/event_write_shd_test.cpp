/**
 * @file        graphics/event_write_shd_test.cpp
 * @brief       The address an EVENT_WRITE_SHD fence writes to: physical, or
 *              an offset in the guest's writeback range
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdint>

#include <rex/graphics/registers.h>
#include <rex/graphics/xenos_event_write.h>

using rex::graphics::EventWriteShdPhysicalAddress;

TEST_CASE("EVENT_WRITE_SHD writeback registers are canary's", "[graphics][pm4]") {
  CHECK(rex::graphics::XE_GPU_REG_WRITEBACK_START == 0x0A04);
  CHECK(rex::graphics::XE_GPU_REG_WRITEBACK_SIZE == 0x0A05);
}

TEST_CASE("A physical EVENT_WRITE_SHD address is written as it is", "[graphics][pm4]") {
  // The usual case: every title's fences until now.
  CHECK(EventWriteShdPhysicalAddress(0x00012340, 0xC0000000, 0x00100000) == 0x00012340);
  CHECK(EventWriteShdPhysicalAddress(0x1FFFFFFC, 0xC0100000, 0x00100000) == 0x1FFFFFFC);
  // No writeback range programmed yet.
  CHECK(EventWriteShdPhysicalAddress(0x00012340, 0, 0) == 0x00012340);
}

TEST_CASE("An EVENT_WRITE_SHD address in the writeback range is its offset", "[graphics][pm4]") {
  // At 0xC0000000 the offset equals the low 29 bits: no change from before.
  CHECK(EventWriteShdPhysicalAddress(0xC0000120, 0xC0000000, 0x00100000) == 0x00000120);
  // Elsewhere the offset is the address written, not the low 29 bits
  // (0x00100120).
  CHECK(EventWriteShdPhysicalAddress(0xC0100120, 0xC0100000, 0x00100000) == 0x00000120);
  // The last dword of the range.
  CHECK(EventWriteShdPhysicalAddress(0xC01FFFFC, 0xC0100000, 0x00100000) == 0x000FFFFC);
}

TEST_CASE("Outside the writeback range EVENT_WRITE_SHD keeps the low 29 bits", "[graphics][pm4]") {
  // Past the size.
  CHECK(EventWriteShdPhysicalAddress(0xC0200000, 0xC0100000, 0x00100000) == 0x00200000);
  // Below the start (the subtraction wraps to a large offset).
  CHECK(EventWriteShdPhysicalAddress(0xC00FFFFC, 0xC0100000, 0x00100000) == 0x000FFFFC);
  // Before the guest programs the range.
  CHECK(EventWriteShdPhysicalAddress(0xC0100120, 0, 0) == 0x00100120);
  // A size past the 16 MiB window can't write past it (edge 25d302118).
  CHECK(EventWriteShdPhysicalAddress(0xC1100000, 0xC0000000, 0x02000000) == 0x01100000);
  CHECK(EventWriteShdPhysicalAddress(0xC0FFFFFC, 0xC0000000, 0x02000000) == 0x00FFFFFC);
}
