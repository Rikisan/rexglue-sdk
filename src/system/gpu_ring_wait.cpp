/**
 * @file        system/gpu_ring_wait.cpp
 * @brief       The pause between polls of the XDK's command-ring space wait
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/system/gpu_ring_wait.h>

#include <chrono>
#include <thread>

#include <rex/thread.h>

namespace rex::system {

namespace {
constexpr std::chrono::microseconds kRingWaitSleep{200};
// Measured in one title from 64 to 1024 with the same frame rate.
constexpr uint32_t kRingWaitPauses = 64;
}  // namespace

void PauseGpuRingWaitPoll(int32_t mode) {
  switch (GpuRingWaitMode(mode)) {
    case GpuRingWaitMode::kYield:
      std::this_thread::yield();
      break;
    case GpuRingWaitMode::kSleep:
      std::this_thread::sleep_for(kRingWaitSleep);
      break;
    case GpuRingWaitMode::kPause:
      rex::thread::SpinPause(kRingWaitPauses);
      break;
    default:
      break;
  }
}

}  // namespace rex::system
