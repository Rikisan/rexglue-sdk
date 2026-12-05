// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
#include <catch2/catch_test_macros.hpp>
#include <rex/graphics/native/gpu_operations.h>
#include <rex/graphics/native/gpu_passes.h>

using namespace rex::graphics::native;

TEST_CASE("GPU operation identity survives reporting and distinguishes geometry",
          "[native_gpu_operations]") {
  GpuOperationTable table;
  GpuOperationKey key;
  key.rect = {0, 0, 1200, 768};
  auto a = table.Intern(key);
  table.CountCall(a);
  table.Count(a, 2, 128, 3);
  table.AddNs(a, 1, 2000000);
  key.rect[3] = 1472;
  auto b = table.Intern(key);
  REQUIRE(a != b);
  auto rows = table.Take();
  REQUIRE(rows.size() == 1);
  CHECK(rows[0].calls == 1);
  CHECK(rows[0].host_pixels == 128);
  CHECK(rows[0].issued_draws == 3);
  CHECK(table.Take().empty());
  key.rect[3] = 768;
  CHECK(table.Intern(key) == a);
  // Completed GPU work may arrive after the recorded-work reporting window.
  table.AddNs(a, 1, 1000000);
  rows = table.Take();
  REQUIRE(rows.size() == 1);
  CHECK(rows[0].calls == 0);
  CHECK(rows[0].ns == 1000000);
}

TEST_CASE("GPU operation overflow remains counted and visible", "[native_gpu_operations]") {
  GpuOperationTable table;
  GpuOperationKey key;
  for (uint32_t i = 0; i < GpuOperationTable::kMaxKeys + 3; ++i) {
    key.variant = i;
    auto id = table.Intern(key);
    table.CountCall(id);
    table.AddNs(id, 1, 1000000);
  }
  auto rows = table.Take();
  REQUIRE(rows.size() == GpuOperationTable::kMaxKeys + 1);
  CHECK(rows[0].id == GpuOperationTable::kMaxKeys);
  CHECK(rows[0].calls == 3);
  auto text = table.Format(rows, 1, 1, [](uint32_t) { return "EDRAM"; });
  REQUIRE(text.size() == 2);
  CHECK(text[0].find("\"overflow_calls\":3.000000") != std::string::npos);
  CHECK(text[0].find("\"unlisted_gpu_ms\":1024.000000") != std::string::npos);
  CHECK(text[1].find("\"type\":\"overflow\"") != std::string::npos);
  CHECK(table.Format(rows, 0, 1, nullptr).empty());
}

TEST_CASE("Nested and reordered operation intervals conserve GPU duration",
          "[native_gpu_operations]") {
  struct Mark {
    uint32_t operation;
  };
  GpuOperationTable table;
  GpuOperationKey key;
  key.kind = GpuOperationKind::kResolve;
  auto resolve = table.Intern(key);
  key.kind = GpuOperationKind::kTransfer;
  auto transfer = table.Intern(key);
  // A nested transfer, then restore the resolve. Hoisted marks can arrive
  // out of recording order; unmatched work stays outside the operation table.
  std::vector<std::pair<uint64_t, Mark>> marks = {
      {30, {resolve}}, {10, {transfer}}, {40, {GpuOperationTable::kNone}}};
  AttributeGpuTicks(Mark{resolve}, marks, 50, [&](const Mark& mark, uint64_t ticks) {
    table.AddNs(mark.operation, 1, double(ticks));
  });
  auto rows = table.Take();
  REQUIRE(rows.size() == 2);
  CHECK(rows[0].ns + rows[1].ns == 40);
  CHECK(rows[0].kinds_ns[1] + rows[1].kinds_ns[1] == 40);
}
