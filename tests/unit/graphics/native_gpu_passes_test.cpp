/**
 * @file        graphics/native_gpu_passes_test.cpp
 * @brief       Tests for the native renderer's passes by guest targets (native_gpu_time_by_pass,
 *              gpu_debug_markers)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/native/gpu_passes.h>
#include <rex/graphics/native/resolve_destination.h>
#include <rex/graphics/pipeline/texture/util.h>
#include <rex/graphics/xenos.h>

using rex::graphics::native::AttributeGpuTicks;
using rex::graphics::native::GpuPassKey;
using rex::graphics::native::GpuPassName;
using rex::graphics::native::GpuPassTable;
using rex::graphics::native::GpuPassTarget;
namespace xenos = rex::graphics::xenos;

namespace {

GpuPassTarget Target(uint32_t format, uint32_t base_tiles, uint32_t pitch = 1280,
                     xenos::MsaaSamples msaa = xenos::MsaaSamples::k1X, uint32_t scale4 = 4) {
  GpuPassTarget target;
  target.present = true;
  target.format = format;
  target.base_tiles = base_tiles;
  target.pitch = pitch;
  target.msaa = uint32_t(msaa);
  target.scale4 = scale4;
  return target;
}

// A colour target at `base_tiles` with a depth target, 1280x720.
GpuPassKey SceneKey(uint32_t base_tiles) {
  GpuPassKey key;
  key.color[0] = Target(uint32_t(xenos::ColorRenderTargetFormat::k_8_8_8_8), base_tiles);
  key.depth = Target(uint32_t(xenos::DepthRenderTargetFormat::kD24S8), 1200);
  key.width = 1280;
  key.height = 720;
  return key;
}

const char* EndName(uint32_t reason) {
  static const char* const kNames[] = {"other", "switch", "submit", "resolve"};
  return reason < 4 ? kNames[reason] : "?";
}

}  // namespace

TEST_CASE("A pass is named by its guest targets", "[graphics][native]") {
  GpuPassKey key;
  key.color[0] = Target(uint32_t(xenos::ColorRenderTargetFormat::k_8_8_8_8), 0, 1280,
                        xenos::MsaaSamples::k2X, 8);
  key.color[2] = Target(uint32_t(xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT), 600, 1280,
                        xenos::MsaaSamples::k2X, 8);
  key.depth = Target(uint32_t(xenos::DepthRenderTargetFormat::kD24S8), 1200, 1280,
                     xenos::MsaaSamples::k2X, 8);
  key.width = 2560;
  key.height = 1440;
  CHECK(GpuPassName(key) ==
        "C0 k_8_8_8_8 @0, C2 k_16_16_16_16_FLOAT @600, D kD24S8 @1200 | pitch 1280, 2x MSAA, "
        "scale 2, 2560x1440");

  GpuPassKey depth_only;
  depth_only.depth =
      Target(uint32_t(xenos::DepthRenderTargetFormat::kD24FS8), 0, 640, xenos::MsaaSamples::k4X, 6);
  depth_only.width = 960;
  depth_only.height = 540;
  CHECK(GpuPassName(depth_only) == "D kD24FS8 @0 | pitch 640, 4x MSAA, scale 1.5, 960x540");

  CHECK(GpuPassName(GpuPassKey()) == "no targets (memory export or VIZ)");
}

TEST_CASE("Passes keep their index for the same targets", "[graphics][native]") {
  GpuPassTable table;
  const uint32_t scene = table.Intern(SceneKey(0));
  const uint32_t bloom = table.Intern(SceneKey(300));
  CHECK(scene == 0);
  CHECK(bloom == 1);
  CHECK(table.Intern(SceneKey(0)) == scene);
  CHECK(table.Intern(SceneKey(300)) == bloom);
  // Another scale is another pass (its own images).
  GpuPassKey scaled = SceneKey(0);
  scaled.color[0].scale4 = 8;
  CHECK(table.Intern(scaled) == 2);
  CHECK(table.size() == 3);
  CHECK(table.label(scene) == "#0 " + GpuPassName(SceneKey(0)));
  CHECK(table.label(bloom).rfind("#1 C0 k_8_8_8_8 @300, D kD24S8 @1200 |", 0) == 0);
}

TEST_CASE("Passes past the table's size share its last entry", "[graphics][native]") {
  GpuPassTable table;
  for (uint32_t i = 0; i < GpuPassTable::kMaxPasses; ++i) {
    REQUIRE(table.Intern(SceneKey(i)) == i);
  }
  CHECK(table.Intern(SceneKey(GpuPassTable::kMaxPasses)) == GpuPassTable::kMaxPasses);
  CHECK(table.Intern(SceneKey(GpuPassTable::kMaxPasses + 1)) == GpuPassTable::kMaxPasses);
  CHECK(table.size() == GpuPassTable::kMaxPasses + 1);
  CHECK(table.label(GpuPassTable::kMaxPasses).rfind("#4096 other passes", 0) == 0);
  // The ones seen before still have theirs.
  CHECK(table.Intern(SceneKey(7)) == 7);
}

TEST_CASE("Take gives the passes by GPU time and starts again", "[graphics][native]") {
  GpuPassTable table;
  const uint32_t a = table.Intern(SceneKey(0));
  const uint32_t b = table.Intern(SceneKey(100));
  const uint32_t c = table.Intern(SceneKey(200));
  const uint32_t idle = table.Intern(SceneKey(300));
  table.AddNs(a, 1000.0);
  table.AddNs(b, 3000.0);
  table.CountInstance(b);
  table.CountInstance(c);
  table.CountInstance(c);
  table.CountDraw(c);
  table.CountEnd(c, 3);
  // Beyond the table or kNone: ignored.
  table.AddNs(GpuPassTable::kNone, 5000.0);
  table.CountDraw(GpuPassTable::kNone);
  table.CountEnd(a, 1000);  // the last reason slot

  const std::vector<GpuPassTable::Row> rows = table.Take();
  REQUIRE(rows.size() == 3);
  CHECK(rows[0].pass == b);
  CHECK(rows[0].ns == 3000.0);
  CHECK(rows[0].instances == 1);
  CHECK(rows[1].pass == a);
  CHECK(rows[1].ends[GpuPassTable::kEndReasons - 1] == 1);
  CHECK(rows[2].pass == c);
  CHECK(rows[2].instances == 2);
  CHECK(rows[2].draws == 1);
  CHECK(rows[2].ends[3] == 1);
  for (const GpuPassTable::Row& row : rows) {
    CHECK(row.pass != idle);
  }
  CHECK(table.Take().empty());
}

TEST_CASE("The pass table's log lines are a frame's", "[graphics][native]") {
  GpuPassTable table;
  const uint32_t a = table.Intern(SceneKey(0));
  const uint32_t b = table.Intern(SceneKey(100));
  // Two frames, 10 ms of GPU time in all.
  table.AddNs(a, 4.0e6);
  table.CountInstance(a);
  table.CountInstance(a);
  table.CountDraw(a);
  table.CountDraw(a);
  table.CountDraw(a);
  table.CountDraw(a);
  table.CountEnd(a, 1);
  table.CountEnd(a, 3);
  table.AddNs(b, 1.0e6);
  table.CountInstance(b);
  const std::vector<GpuPassTable::Row> rows = table.Take();

  const std::vector<std::string> lines = table.Format(rows, 2.0, 1, 10.0e6, EndName);
  REQUIRE(lines.size() == 3);
  CHECK(lines[0] ==
        "GPU time by pass a frame: 2.50 ms in the draws' render passes of 5.00 ms on the graphics "
        "card, 1.5 render passes of 2 kinds (of 2 seen); by time:");
  CHECK(lines[1] == "    2.000 ms  40.0 % | x1.0, draws 2.0, ended by: switch 0.5, resolve 0.5 | " +
                        table.label(a));
  CHECK(lines[2] == "    0.500 ms  10.0 % | x0.5, draws 0.0 | the other 1 kinds");

  // Without the whole time: no shares.
  const std::vector<std::string> plain = table.Format(rows, 2.0, 8, 0.0, EndName);
  REQUIRE(plain.size() == 3);
  CHECK(plain[1].rfind("    2.000 ms | x1.0", 0) == 0);
  CHECK(plain[2] == "    0.500 ms | x0.5, draws 0.0, ended by: - | " + table.label(b));
  CHECK(table.Format(rows, 0.0, 8, 0.0, EndName).empty());
}

TEST_CASE("Pass rows give pixels a draw and dynamic register draws", "[graphics][native]") {
  GpuPassTable table;
  const uint32_t a = table.Intern(SceneKey(0));
  table.AddNs(a, 2.0e6);
  table.CountInstance(a);
  table.CountDraw(a, 3000, true);
  table.CountDraw(a, 1000, false);
  const std::vector<GpuPassTable::Row> rows = table.Take();
  REQUIRE(rows.size() == 1);
  CHECK(rows[0].pixels == 4000);
  CHECK(rows[0].dynamic_register_draws == 1);
  const std::vector<std::string> lines = table.Format(rows, 1.0, 8, 0.0, EndName);
  REQUIRE(lines.size() == 2);
  CHECK(lines[1] == "    2.000 ms | x1.0, draws 2.0, 2k px a draw, dynamic registers 1.0, "
                    "ended by: - | " +
                        table.label(a));
}

TEST_CASE("GPU ticks go to the mark each interval begins with", "[graphics][native]") {
  std::vector<std::pair<char, uint64_t>> added;
  auto add = [&added](char mark, uint64_t ticks) { added.emplace_back(mark, ticks); };

  // Recording order B then C, but C (hoisted) ran first.
  std::vector<std::pair<uint64_t, char>> marks = {{30, 'B'}, {10, 'C'}};
  AttributeGpuTicks('A', marks, 50, add);
  CHECK(added == std::vector<std::pair<char, uint64_t>>{{'A', 10}, {'C', 20}, {'B', 20}});

  // A mark at the start leaves the start's mark nothing; equal offsets keep
  // their recording order.
  added.clear();
  marks = {{0, 'B'}, {20, 'C'}, {20, 'D'}};
  AttributeGpuTicks('A', marks, 20, add);
  CHECK(added == std::vector<std::pair<char, uint64_t>>{{'A', 0}, {'B', 20}, {'C', 0}, {'D', 0}});

  // No marks: all of it to the start's.
  added.clear();
  marks.clear();
  AttributeGpuTicks('A', marks, 7, add);
  CHECK(added == std::vector<std::pair<char, uint64_t>>{{'A', 7}});
}

TEST_CASE("Lazy resolves distinguish rectangles with equal tiled extents",
          "[graphics][native][resolve]") {
  namespace tu = rex::graphics::texture_util;
  using rex::graphics::native::ResolveWriteCoverage;
  // Both touch the first 32x32 tile, but the small copy does not overwrite
  // the other 960 texels of the old copy.
  REQUIRE(tu::GetTiledAddressLowerBound2D(0, 0, 32, 2) == 0);
  REQUIRE(tu::GetTiledAddressUpperBound2D(8, 8, 32, 2) ==
          tu::GetTiledAddressUpperBound2D(32, 32, 32, 2));
  const ResolveWriteCoverage full{0, 1, 4, 4, 0};
  REQUIRE(full == full);
  ResolveWriteCoverage partial = full;
  partial.width_div_8 = 1;
  partial.height_div_8 = 1;
  REQUIRE_FALSE(full == partial);
  SECTION("Same rectangle at a different destination") {
    auto other = full;
    other.base = 4096;
    REQUIRE_FALSE(full == other);
  }
  SECTION("Same byte extent with a different layout") {
    auto other = full;
    other.pitch_and_offset = 2;
    REQUIRE_FALSE(full == other);
    other = full;
    other.dest_info = 1;
    REQUIRE_FALSE(full == other);
  }
}
