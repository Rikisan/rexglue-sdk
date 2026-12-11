/**
 * @file        graphics/native/gpu_passes.h
 * @brief       Native renderer: the draws' render passes by their guest targets, for GPU time by
 *              pass (native_gpu_time_by_pass) and debug labels (gpu_debug_markers)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rex::graphics::native {

// One attachment of a draws' render pass, as the guest set it up: the same
// from frame to frame (unlike host images and framebuffers, which come and
// go), so a pass of the game's frame (its shadow map, G-buffer, bloom...) is
// recognised across frames by its targets.
struct GpuPassTarget {
  bool present = false;
  // xenos::ColorRenderTargetFormat (the key format) or
  // xenos::DepthRenderTargetFormat.
  uint32_t format = 0;
  // EDRAM base in tiles, surface pitch in pixels, xenos::MsaaSamples.
  uint32_t base_tiles = 0;
  uint32_t pitch = 0;
  uint32_t msaa = 0;
  // Resolution scale in quarters (4 = 1x).
  uint32_t scale4 = 0;

  bool operator==(const GpuPassTarget&) const = default;
};

struct GpuPassKey {
  static constexpr size_t kColorCount = 4;
  GpuPassTarget color[kColorCount];
  GpuPassTarget depth;
  // The render pass's host extent; 0 for a pass without targets (memory
  // export or VIZ surveys only, whose extent follows the draw).
  uint32_t width = 0;
  uint32_t height = 0;

  bool operator==(const GpuPassKey&) const = default;
};

struct GpuPassKeyHash {
  size_t operator()(const GpuPassKey& key) const;
};

// "C0 k_8_8_8_8 @0, D kD24S8 @1200 | pitch 1280, 1x MSAA, scale 2, 2560x1440".
std::string GpuPassName(const GpuPassKey& key);

// The passes seen, each with an index that stays the same for the run (in
// the log's table and the debug labels' names), and what they cost since the
// last Take. Not thread-safe: the command processor thread's.
class GpuPassTable {
 public:
  static constexpr uint32_t kNone = UINT32_MAX;
  // Past this many different passes, the rest share one entry.
  static constexpr uint32_t kMaxPasses = 4096;
  // Why a pass's render pass ended (RenderPassEnd), by index.
  static constexpr uint32_t kEndReasons = 16;

  // The pass's index; its name made on first sight.
  uint32_t Intern(const GpuPassKey& key);
  size_t size() const { return names_.size(); }
  // Its name, with its index ("#3 C0 ..."); the label of its render passes.
  const std::string& label(uint32_t pass) const { return labels_[pass]; }

  void AddNs(uint32_t pass, double ns) {
    if (pass < counts_.size()) {
      counts_[pass].ns += ns;
    }
  }
  void CountInstance(uint32_t pass) {
    if (pass < counts_.size()) {
      ++counts_[pass].instances;
    }
  }
  // A draw: its host pixels at most (scissor within the viewport), and
  // whether one of its shaders indexes registers dynamically (a register
  // array in private memory on the host: slow on some GPUs).
  void CountDraw(uint32_t pass, uint64_t pixels = 0, bool dynamic_registers = false) {
    if (pass < counts_.size()) {
      ++counts_[pass].draws;
      counts_[pass].pixels += pixels;
      counts_[pass].dynamic_register_draws += uint64_t(dynamic_registers);
    }
  }
  void CountEnd(uint32_t pass, uint32_t reason) {
    if (pass < counts_.size()) {
      ++counts_[pass].ends[std::min(reason, kEndReasons - 1)];
    }
  }

  struct Row {
    uint32_t pass = kNone;
    double ns = 0.0;
    uint64_t instances = 0;
    uint64_t draws = 0;
    uint64_t pixels = 0;
    uint64_t dynamic_register_draws = 0;
    uint64_t ends[kEndReasons] = {};
  };
  // The passes with anything counted since the last call, most GPU time
  // first (then most render passes, then index); the counts start again.
  std::vector<Row> Take();

  // The table for the log, a frame, a line each: a summary, then the first
  // `top` of `rows` (from Take), then the rest summed. `gpu_ns`: the graphics
  // card's whole time in those frames (for the shares; 0: none shown),
  // `end_name`: RenderPassEnd's names.
  std::vector<std::string> Format(const std::vector<Row>& rows, double frames, size_t top,
                                  double gpu_ns, const char* (*end_name)(uint32_t reason)) const;

 private:
  struct Counts {
    double ns = 0.0;
    uint64_t instances = 0;
    uint64_t draws = 0;
    uint64_t pixels = 0;
    uint64_t dynamic_register_draws = 0;
    uint64_t ends[kEndReasons] = {};
  };
  std::unordered_map<GpuPassKey, uint32_t, GpuPassKeyHash> indices_;
  std::vector<std::string> names_;
  std::vector<std::string> labels_;
  std::vector<Counts> counts_;
};

// A command buffer's GPU time, between its start and end timestamps
// (`total` ticks), given out by the marks written in it: `start` from the
// start, then each mark from its offset to the next one's or the end.
// `marks` are (offset from the start, mark), offsets at most `total`, in
// recording order; sorted here by offset, as the graphics card wrote them
// (commands hoisted before a render pass run before commands recorded
// earlier). add(mark, ticks) for each interval, zero-length ones too.
template <typename Mark, typename Add>
void AttributeGpuTicks(const Mark& start, std::vector<std::pair<uint64_t, Mark>>& marks,
                       uint64_t total, Add&& add) {
  std::stable_sort(marks.begin(), marks.end(),
                   [](const auto& a, const auto& b) { return a.first < b.first; });
  Mark current = start;
  uint64_t previous = 0;
  for (const auto& [offset, mark] : marks) {
    const uint64_t until = std::min(offset, total);
    add(current, until - previous);
    previous = until;
    current = mark;
  }
  add(current, total - previous);
}

}  // namespace rex::graphics::native
