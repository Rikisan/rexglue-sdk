// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
#include <rex/graphics/native/gpu_operations.h>

#include <algorithm>
#include <utility>
#include <fmt/format.h>

namespace rex::graphics::native {
namespace {
std::string KindJson(const std::array<double, GpuOperationTable::kMaxKinds>& ns, double frames,
                     const char* (*kind_name)(uint32_t)) {
  std::string text;
  for (uint32_t kind = 0; kind < ns.size(); ++kind) {
    if (!ns[kind])
      continue;
    if (!text.empty())
      text += ',';
    text += fmt::format("\"{}\":{:.6f}", kind_name(kind), ns[kind] / frames / 1e6);
  }
  return "{" + text + "}";
}
std::string SurfaceJson(const GpuOperationSurface& s) {
  return fmt::format(
      "{{\"depth\":{},\"format\":{},\"host_format\":{},\"base\":{},"
      "\"pitch\":{},\"samples\":{},\"scale4\":{},\"width\":{},\"height\":{}}}",
      s.depth, s.format, s.host_format, s.base, s.pitch, s.samples, s.scale4, s.width, s.height);
}
std::string KeyJson(const GpuOperationKey& key) {
  const char* name = key.kind == GpuOperationKind::kTransfer  ? "transfer"
                     : key.kind == GpuOperationKind::kResolve ? "resolve"
                                                              : "overflow";
  return fmt::format(
      "{{\"type\":\"{}\",\"source\":{},\"destination\":{},"
      "\"rect\":[{},{},{},{}],\"variant\":{}}}",
      name, SurfaceJson(key.source), SurfaceJson(key.destination), key.rect[0], key.rect[1],
      key.rect[2], key.rect[3], key.variant);
}
}  // namespace

uint32_t GpuOperationTable::Intern(const GpuOperationKey& key) {
  if (auto found = indices_.find(key); found != indices_.end()) {
    return found->second;
  }
  if (keys_.size() >= kMaxKeys) {
    if (keys_.size() == kMaxKeys) {
      GpuOperationKey overflow;
      overflow.kind = GpuOperationKind::kOverflow;
      keys_.push_back(overflow);
      Row row;
      row.id = kMaxKeys;
      counts_.push_back(row);
    }
    return kMaxKeys;
  }
  uint32_t id = uint32_t(keys_.size());
  indices_.emplace(key, id);
  keys_.push_back(key);
  Row row;
  row.id = id;
  counts_.push_back(row);
  return id;
}
void GpuOperationTable::CountCall(uint32_t id) {
  if (id < counts_.size())
    ++counts_[id].calls;
}
void GpuOperationTable::Count(uint32_t id, uint64_t rectangles, uint64_t pixels, uint64_t draws) {
  if (id >= counts_.size())
    return;
  auto& row = counts_[id];
  row.rectangles += rectangles;
  row.host_pixels += pixels;
  row.issued_draws += draws;
}
void GpuOperationTable::AddNs(uint32_t id, uint32_t kind, double ns) {
  if (id >= counts_.size() || kind >= kMaxKinds)
    return;
  counts_[id].ns += ns;
  counts_[id].kinds_ns[kind] += ns;
}
std::vector<GpuOperationTable::Row> GpuOperationTable::Take() {
  std::vector<Row> rows;
  for (auto& row : counts_) {
    if (row.calls || row.ns || row.issued_draws)
      rows.push_back(row);
    uint32_t id = row.id;
    row = {};
    row.id = id;
  }
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
    if (a.ns != b.ns)
      return a.ns > b.ns;
    return a.id < b.id;
  });
  return rows;
}
std::vector<std::string> GpuOperationTable::Format(const std::vector<Row>& rows, double frames,
                                                   size_t top,
                                                   const char* (*kind_name)(uint32_t)) const {
  if (frames <= 0)
    return {};
  top = std::min(top, rows.size());
  double total = 0, unlisted = 0, overflow_calls = 0;
  uint32_t overflow_rows = 0;
  std::array<double, kMaxKinds> kinds_ns{};
  for (size_t i = 0; i < rows.size(); ++i) {
    total += rows[i].ns;
    for (size_t kind = 0; kind < kinds_ns.size(); ++kind)
      kinds_ns[kind] += rows[i].kinds_ns[kind];
    if (i >= top)
      unlisted += rows[i].ns;
    if (rows[i].id == kMaxKeys) {
      overflow_calls += double(rows[i].calls);
      ++overflow_rows;
    }
  }
  std::vector<std::string> lines;
  lines.push_back(fmt::format(
      "GPU operations: {{\"gpu_ms\":{:.6f},\"rows\":{},\"listed\":{},"
      "\"unlisted_gpu_ms\":{:.6f},\"overflow_calls\":{:.6f},\"overflow_rows\":{},\"kinds_ms\":{}}}",
      total / frames / 1e6, rows.size(), top, unlisted / frames / 1e6, overflow_calls / frames,
      overflow_rows, KindJson(kinds_ns, frames, kind_name)));
  for (size_t i = 0; i < top; ++i) {
    const Row& row = rows[i];
    lines.push_back(fmt::format(
        "GPU operation: {{\"id\":{},\"key\":{},\"gpu_ms\":{:.6f},"
        "\"calls\":{:.6f},\"rectangles\":{:.6f},\"host_pixels\":{:.6f},"
        "\"issued_draws\":{:.6f},\"kinds_ms\":{}}}",
        row.id, KeyJson(keys_[row.id]), row.ns / frames / 1e6, double(row.calls) / frames,
        double(row.rectangles) / frames, double(row.host_pixels) / frames,
        double(row.issued_draws) / frames, KindJson(row.kinds_ns, frames, kind_name)));
  }
  return lines;
}
}  // namespace rex::graphics::native
