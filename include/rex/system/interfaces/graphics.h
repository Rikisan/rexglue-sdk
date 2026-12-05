/**
 * @file        system/interfaces/graphics.h
 * @brief       Abstract graphics system interface for dependency injection
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>

#include <rex/system/xtypes.h>

// Forward declarations
namespace rex::runtime {
class FunctionDispatcher;
}
namespace rex::ui {
class GraphicsProvider;
class Presenter;
class WindowedAppContext;
}  // namespace rex::ui
namespace rex::system {
class KernelState;
}

namespace rex::system {

class IGraphicsSystem {
 public:
  virtual ~IGraphicsSystem() = default;

  // Build the provider + presenter. Safe to call standalone (without a
  // Runtime) to stand up a window + ImGui for an installer. Idempotent.
  // Must be called before SetupGuestGpu if presentation is desired: some
  // backends (e.g. Vulkan) bake swapchain support into the provider, and
  // a headless provider from SetupGuestGpu cannot be upgraded in place.
  virtual X_STATUS SetupPresentation(ui::WindowedAppContext* app_context) = 0;

  // Wire the GPU into the guest address space: MMIO, command processor,
  // vsync worker. Needs the Runtime's dispatcher + kernel state. If
  // SetupPresentation has not been called, a headless provider is built.
  virtual X_STATUS SetupGuestGpu(runtime::FunctionDispatcher* function_dispatcher,
                                 KernelState* kernel_state) = 0;

  virtual bool has_presentation() const = 0;

  // --- Optional capabilities, default no-op -------------------------------

  // Ordered register/draw batches. 0: unsupported; stats: consumed, completed, rejected.
  virtual uint32_t GetRegisterDrawProtocolVersion() const { return 0; }
  virtual bool QueryRegisterDrawStats(uint64_t* values, uint32_t count) const {
    (void)values; (void)count; return false;
  }

  // Title scene markers (rex/graphics/title_scene.h): 0 when unsupported.
  // Optional, so custom GPU plugins need not expose their CommandProcessor
  // across the DLL boundary. Stats: consumed, completed, failed (count >= 3),
  // then views accepted and the last accepted view's source_hash (count >= 5).
  virtual uint32_t GetTitleSceneProtocolVersion() const { return 0; }
  virtual bool QueryTitleSceneStats(uint64_t* values, uint32_t count) const {
    (void)values; (void)count; return false;
  }

  // Host presentation objects for ReXApp's overlay wiring; custom systems may
  // leave these null.
  virtual ui::GraphicsProvider* provider() const { return nullptr; }
  virtual ui::Presenter* presenter() const { return nullptr; }

  // Guest GPU services reached from the xboxkrnl Vd* exports.
  virtual void SetInterruptCallback(uint32_t callback, uint32_t user_data) {
    (void)callback;
    (void)user_data;
  }
  virtual void InitializeRingBuffer(uint32_t ptr, uint32_t size_log2) {
    (void)ptr;
    (void)size_log2;
  }
  virtual void EnableReadPointerWriteBack(uint32_t ptr, uint32_t block_size_log2) {
    (void)ptr;
    (void)block_size_log2;
  }

  // Persistent shader/pipeline storage under the cache root. Default: none.
  // completion_callback (may be null) is called when the storage is fully
  // loaded, possibly on another thread when not blocking.
  virtual void InitializeShaderStorage(const std::filesystem::path& cache_root, uint32_t title_id,
                                       bool blocking,
                                       std::function<void()> completion_callback = nullptr) {
    (void)cache_root;
    (void)title_id;
    (void)blocking;
    if (completion_callback) {
      completion_callback();
    }
  }

  // GPU frame traces. Recording starts at the next swap and writes into the
  // trace_gpu_prefix directory. Playing draws a recorded frame with no title
  // running, blocking until its swap; false if it couldn't be played.
  virtual void RequestFrameTrace() {}
  virtual bool PlayFrameTrace(const std::filesystem::path& path) {
    (void)path;
    return false;
  }

  // One-shot convenience for callers that don't care about the split.
  X_STATUS Setup(runtime::FunctionDispatcher* function_dispatcher, KernelState* kernel_state,
                 ui::WindowedAppContext* app_context, bool with_presentation) {
    if (with_presentation && !has_presentation()) {
      X_STATUS status = SetupPresentation(app_context);
      if (XFAILED(status)) {
        return status;
      }
    }
    return SetupGuestGpu(function_dispatcher, kernel_state);
  }

  virtual void Shutdown() = 0;
};

}  // namespace rex::system
