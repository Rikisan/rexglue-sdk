/**
 * @file        rex/system/gpu_ring_wait.h
 * @brief       The pause between polls of the XDK's command-ring space wait
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>

#include <rex/hook.h>
#include <rex/ppc/func.h>

namespace rex::system {

// The XDK's BlockUntilRingSpace polls a small function until the command
// processor's read pointer has freed enough of the command ring: nonzero keeps
// waiting, zero ends the wait. The poll itself is a few nops, so while the
// emulated GPU is behind the game's render thread spins flat out. A title hooks
// that poll (REX_GPU_RING_WAIT_HOOK) and chooses the pause between polls; the
// poll's result and its timeout logic stay the game's.
enum class GpuRingWaitMode : int32_t {
  // No pause, as on the console.
  kBusySpin = 0,
  // The core goes to the host scheduler (std::this_thread::yield).
  kYield = 1,
  // Sleeps 200 us (at least the timer resolution on Windows).
  kSleep = 2,
  // 64 CPU spin-wait hints (rex::thread::SpinPause): the thread stays on its
  // core and sees the freed space microseconds later, where a yield can come
  // back late. Best where the render thread is the frame's limit.
  kPause = 3,
};
inline constexpr int32_t kGpuRingWaitModeMax = 3;

// The pause after a poll that asked to keep waiting; `mode` is a
// GpuRingWaitMode value (others: no pause).
void PauseGpuRingWaitPoll(int32_t mode);

}  // namespace rex::system

// Hooks the title's ring-space poll (the guest function `poll`): runs the
// original, then pauses by `mode_expression` (an int32_t, the title's
// setting) while it asks to keep waiting.
#define REX_GPU_RING_WAIT_HOOK(poll, mode_expression)          \
  REX_EXTERN(__imp__##poll);                                   \
  REX_HOOK_RAW(poll) {                                         \
    __imp__##poll(ctx, base);                                  \
    if (ctx.r3.u32 != 0) {                                     \
      ::rex::system::PauseGpuRingWaitPoll(mode_expression);    \
    }                                                          \
  }
