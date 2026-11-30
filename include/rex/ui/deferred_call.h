/**
 * @file        ui/deferred_call.h
 * @brief       Coalesced UI callback with cancellation independent of its owner
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <utility>

namespace rex::ui {

// Construct, execute and cancel on the UI thread. Copies may be queued from
// other threads, without holding the owner's locks across the post. The post
// must defer execution to that UI thread and return whether it accepted it.
// Cancel before destroying the owner: even a producer that posts after cancel
// then holds only the shared state, never a live callback to the old owner.
class DeferredCall {
 public:
  explicit DeferredCall(std::function<void()> callback)
      : state_(std::make_shared<State>(std::move(callback))) {}

  template <typename Post>
  bool Queue(Post&& post) const {
    auto state = state_;
    if (state->pending.exchange(true, std::memory_order_relaxed)) {
      return true;
    }
    if (!post([state] {
          state->pending.store(false, std::memory_order_relaxed);
          // The callback may cancel itself through a reentrant window event.
          auto callback = state->callback;
          if (callback)
            callback();
        })) {
      state->pending.store(false, std::memory_order_relaxed);
      return false;
    }
    return true;
  }

  void CancelFromUIThread() { state_->callback = {}; }

 private:
  struct State {
    explicit State(std::function<void()> fn) : callback(std::move(fn)) {}
    std::atomic<bool> pending{false};
    std::function<void()> callback;  // UI thread only.
  };
  std::shared_ptr<State> state_;
};

}  // namespace rex::ui
