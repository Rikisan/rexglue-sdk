// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
#pragma once
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

namespace rex::graphics::native {
// CPU-side ownership policy only. Image layout barriers still order pending
// GPU readers before a later full overwrite. Leased snapshots are never reused.
template <typename Image>
class ResolveImagePool {
 public:
  static constexpr size_t kCapacity = 16;
  void Keep(std::shared_ptr<Image> image) {
    if (images_.size() == kCapacity) {
      for (auto it = images_.begin(); it != images_.end(); ++it) {
        if (it->use_count() == 1) {
          images_.erase(it);
          break;
        }
      }
    }
    if (image && images_.size() < kCapacity)
      images_.push_back(std::move(image));
  }
  template <typename Matches>
  std::shared_ptr<Image> Take(bool complete_write, Matches matches) {
    if (!complete_write)
      return {};
    for (auto it = images_.begin(); it != images_.end(); ++it) {
      if (it->use_count() == 1 && matches(**it)) {
        auto result = std::move(*it);
        images_.erase(it);
        return result;
      }
    }
    return {};
  }
  void Clear() { images_.clear(); }
  size_t size() const { return images_.size(); }

 private:
  std::vector<std::shared_ptr<Image>> images_;
};
}  // namespace rex::graphics::native
