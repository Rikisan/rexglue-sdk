/**
 * @file        graphics/native/gpu_passes.cpp
 * @brief       Native renderer: the draws' render passes by their guest targets
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/graphics/native/gpu_passes.h>

#include <iterator>

#include <fmt/format.h>

#include <rex/graphics/xenos.h>

namespace rex::graphics::native {

size_t GpuPassKeyHash::operator()(const GpuPassKey& key) const {
  // FNV-1a over the fields.
  uint64_t hash = 14695981039346656037ull;
  auto mix = [&hash](uint32_t value) {
    hash ^= value;
    hash *= 1099511628211ull;
  };
  auto mix_target = [&mix](const GpuPassTarget& target) {
    mix(target.present);
    mix(target.format);
    mix(target.base_tiles);
    mix(target.pitch);
    mix(target.msaa);
    mix(target.scale4);
  };
  for (const GpuPassTarget& target : key.color) {
    mix_target(target);
  }
  mix_target(key.depth);
  mix(key.width);
  mix(key.height);
  return size_t(hash);
}

std::string GpuPassName(const GpuPassKey& key) {
  std::string name;
  const GpuPassTarget* first = nullptr;
  for (size_t i = 0; i < GpuPassKey::kColorCount; ++i) {
    const GpuPassTarget& target = key.color[i];
    if (!target.present) {
      continue;
    }
    if (!first) {
      first = &target;
    }
    name += fmt::format(
        "{}C{} {} @{}", name.empty() ? "" : ", ", i,
        xenos::GetColorRenderTargetFormatName(xenos::ColorRenderTargetFormat(target.format)),
        target.base_tiles);
  }
  if (key.depth.present) {
    if (!first) {
      first = &key.depth;
    }
    name += fmt::format(
        "{}D {} @{}", name.empty() ? "" : ", ",
        xenos::GetDepthRenderTargetFormatName(xenos::DepthRenderTargetFormat(key.depth.format)),
        key.depth.base_tiles);
  }
  if (!first) {
    return "no targets (memory export or VIZ)";
  }
  name += fmt::format(" | pitch {}, {}x MSAA, scale {:g}, {}x{}", first->pitch,
                      1u << std::min(first->msaa, 2u), double(first->scale4) / 4.0, key.width,
                      key.height);
  return name;
}

uint32_t GpuPassTable::Intern(const GpuPassKey& key) {
  const auto it = indices_.find(key);
  if (it != indices_.end()) {
    return it->second;
  }
  if (names_.size() >= kMaxPasses) {
    // The last entry, shared by the rest.
    if (names_.size() == kMaxPasses) {
      names_.push_back("other passes (more than the table holds)");
      labels_.push_back(fmt::format("#{} {}", kMaxPasses, names_.back()));
      counts_.emplace_back();
    }
    return kMaxPasses;
  }
  const uint32_t pass = uint32_t(names_.size());
  indices_.emplace(key, pass);
  names_.push_back(GpuPassName(key));
  labels_.push_back(fmt::format("#{} {}", pass, names_.back()));
  counts_.emplace_back();
  return pass;
}

std::vector<GpuPassTable::Row> GpuPassTable::Take() {
  std::vector<Row> rows;
  for (uint32_t pass = 0; pass < uint32_t(counts_.size()); ++pass) {
    Counts& counts = counts_[pass];
    bool any = counts.ns > 0.0 || counts.instances || counts.draws;
    for (uint64_t end : counts.ends) {
      any |= end != 0;
    }
    if (!any) {
      continue;
    }
    Row& row = rows.emplace_back();
    row.pass = pass;
    row.ns = counts.ns;
    row.instances = counts.instances;
    row.draws = counts.draws;
    row.pixels = counts.pixels;
    row.dynamic_register_draws = counts.dynamic_register_draws;
    std::copy(std::begin(counts.ends), std::end(counts.ends), std::begin(row.ends));
    counts = Counts();
  }
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
    if (a.ns != b.ns) {
      return a.ns > b.ns;
    }
    if (a.instances != b.instances) {
      return a.instances > b.instances;
    }
    return a.pass < b.pass;
  });
  return rows;
}

std::vector<std::string> GpuPassTable::Format(const std::vector<Row>& rows, double frames,
                                              size_t top, double gpu_ns,
                                              const char* (*end_name)(uint32_t reason)) const {
  std::vector<std::string> lines;
  if (frames <= 0.0) {
    return lines;
  }
  double passes_ns = 0.0;
  uint64_t instances = 0;
  for (const Row& row : rows) {
    passes_ns += row.ns;
    instances += row.instances;
  }
  auto ms = [frames](double ns) { return ns * 1.0e-6 / frames; };
  auto share = [gpu_ns](double ns) {
    return gpu_ns > 0.0 ? fmt::format(" {:5.1f} %", ns * 100.0 / gpu_ns) : std::string();
  };
  lines.push_back(fmt::format(
      "GPU time by pass a frame: {:.2f} ms in the draws' render passes{}, {:.1f} render passes "
      "of {} kinds (of {} seen); by time:",
      ms(passes_ns),
      gpu_ns > 0.0 ? fmt::format(" of {:.2f} ms on the graphics card", ms(gpu_ns)) : std::string(),
      double(instances) / frames, rows.size(), size()));
  const size_t shown = std::min(top, rows.size());
  for (size_t i = 0; i < shown; ++i) {
    const Row& row = rows[i];
    std::string ends;
    for (uint32_t reason = 0; reason < kEndReasons; ++reason) {
      if (row.ends[reason]) {
        ends += fmt::format("{}{} {:.1f}", ends.empty() ? "" : ", ", end_name(reason),
                            double(row.ends[reason]) / frames);
      }
    }
    // Host pixels a draw at most (scissor within the viewport), and draws
    // whose shaders index registers dynamically.
    std::string draw_detail;
    if (row.draws && row.pixels) {
      draw_detail = fmt::format(", {:.0f}k px a draw",
                                double(row.pixels) / double(row.draws) / 1000.0);
    }
    if (row.dynamic_register_draws) {
      draw_detail += fmt::format(", dynamic registers {:.1f}",
                                 double(row.dynamic_register_draws) / frames);
    }
    lines.push_back(fmt::format("  {:7.3f} ms{} | x{:.1f}, draws {:.1f}{}, ended by: {} | {}",
                                ms(row.ns), share(row.ns), double(row.instances) / frames,
                                double(row.draws) / frames, draw_detail,
                                ends.empty() ? "-" : ends,
                                row.pass < labels_.size() ? labels_[row.pass] : "?"));
  }
  if (shown < rows.size()) {
    double rest_ns = 0.0;
    uint64_t rest_instances = 0, rest_draws = 0;
    for (size_t i = shown; i < rows.size(); ++i) {
      rest_ns += rows[i].ns;
      rest_instances += rows[i].instances;
      rest_draws += rows[i].draws;
    }
    lines.push_back(fmt::format("  {:7.3f} ms{} | x{:.1f}, draws {:.1f} | the other {} kinds",
                                ms(rest_ns), share(rest_ns), double(rest_instances) / frames,
                                double(rest_draws) / frames, rows.size() - shown));
  }
  return lines;
}

}  // namespace rex::graphics::native
