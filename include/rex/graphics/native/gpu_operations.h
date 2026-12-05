// Native renderer diagnostics. No title addresses or Vulkan handles in the keys.
// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace rex::graphics::native {

struct GpuOperationSurface {
  uint32_t depth = 0, format = 0, host_format = 0, base = 0, pitch = 0;
  uint32_t samples = 0, scale4 = 0, width = 0, height = 0;
  auto fields() const {
    return std::tie(depth, format, host_format, base, pitch, samples, scale4, width, height);
  }
  bool operator<(const GpuOperationSurface& other) const { return fields() < other.fields(); }
};

enum class GpuOperationKind : uint32_t { kTransfer, kResolve, kOverflow };

struct GpuOperationKey {
  GpuOperationKind kind = GpuOperationKind::kTransfer;
  GpuOperationSurface source, destination;
  // Guest pixels; transfer rectangles can be disjoint, so this is their bounds.
  std::array<int32_t, 4> rect{};
  // Transfer: parts in low bits, sample shading/export/sample mask in bits 8/9/10.
  // Resolve: copy command | sample selection << 8 | exponent bias byte << 16.
  uint32_t variant = 0;
  bool operator<(const GpuOperationKey& other) const {
    return std::tie(kind, source, destination, rect, variant) <
           std::tie(other.kind, other.source, other.destination, other.rect, other.variant);
  }
};

// Bounded, stable operation ids. Recorded work and completed GPU time can land
// in adjacent reporting windows, as with GpuPassTable. No extra waits for logging.
class GpuOperationTable {
 public:
  static constexpr uint32_t kNone = UINT32_MAX;
  static constexpr uint32_t kMaxKeys = 1024, kMaxKinds = 32;
  struct Row {
    uint32_t id = kNone;
    double ns = 0;
    std::array<double, kMaxKinds> kinds_ns{};
    uint64_t calls = 0, rectangles = 0, host_pixels = 0, issued_draws = 0;
  };
  uint32_t Intern(const GpuOperationKey& key);
  void Count(uint32_t id, uint64_t rectangles = 0, uint64_t host_pixels = 0,
             uint64_t issued_draws = 0);
  void CountCall(uint32_t id);
  void AddNs(uint32_t id, uint32_t kind, double ns);
  std::vector<Row> Take();
  std::vector<std::string> Format(const std::vector<Row>& rows, double frames, size_t top,
                                  const char* (*kind_name)(uint32_t)) const;

 private:
  std::map<GpuOperationKey, uint32_t> indices_;
  std::vector<GpuOperationKey> keys_;
  std::vector<Row> counts_;
};

}  // namespace rex::graphics::native
