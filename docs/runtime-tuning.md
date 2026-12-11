# Runtime settings added in the 2026-11-17 evening ports

| Setting | Default | When it changes | Effect |
|---|---|---|---|
| `log_async` | `true` | startup | One background writer for the log file. Console logs stay synchronous. |
| `host_frame_limit` | `0` (off) | live | Cap host presents, 1–1000 FPS, by skipping them. Guest execution does not wait. |
| `gpu_device_lost_breadcrumbs` | `true` | restart | Vulkan work markers (xenos and native) and D3D12 DRED without the debug layer. |
| `texture_replacement_preload_memory_limit` | `256` MB | restart | CPU staging budget for packs with top-level `preload = true` in `pack.toml`; 0 disables it. |

`present_cas_additional_sharpness`, `present_fsr_sharpness_reduction`,
`present_nis_sharpness` and `present_dither` now apply while running.
Effect selection still follows its existing restart policy.

Replacement images leave CPU preload staging on first use. The existing
`texture_replacement_memory_limit` still bounds GPU replacement images.
Unused replacements are evicted after 30 seconds, once their GPU work completes.

Async file logging copies message text before returning. Under queue pressure
lower-priority lines can be dropped, with a count logged afterwards. Errors and
critical messages are retained. Critical lines, `FlushLogging()` and shutdown
wait up to one second for queued writes; a blocked disk can therefore lose the
tail at a hard process exit. `DrainLogging(timeout_ms)` reports whether that
explicit drain succeeded. `log_async = false` retains synchronous file writes.

XMA resets reuse open decoders through FFmpeg's flush callback. Creation stays
lazy; a used decoder retains about 450 KB until its context is destroyed.
The FFmpeg one-line dependency is in
`memory/thirdparty/0745-ffmpeg-xmaframes-flush.patch`; commit it in the FFmpeg
fork and update the SDK gitlink together with SDK patch 0745.

Regenerate title PCH and code for the guest spinlock global-region tracking
(0744) and reservation helpers (0751). Rebuild all SDK modules and title hooks
against the same headers. See [codegen-atomics.md](codegen-atomics.md) for the
x64 granule model, fault recovery and its ARM64/ordinary-store limits.

On Vulkan, `REX_TEST_GPU_BREADCRUMBS=nv` selects checkpoints when both marker
extensions are available. Unsupported devices disable markers. The existing
`REX_TEST_GPU_LOSS_AT_FRAME` hook is simulated and does not reset the driver;
it deliberately avoids NV checkpoint queries on a healthy device. A report's
first unconfirmed operation is a candidate, not proof of the faulting draw.

## Guest waits: Sleep(0) loops and the command-ring space wait

| Setting | Default | When it changes | Effect |
|---|---|---|---|
| `kernel_zero_delay_pause_spins` | `0` | live | A guest delay of zero (`Sleep(0)`: a non-alertable `KeDelayExecutionThread` with a zero interval) yields the host thread to the scheduler, which can hand the core away and come back late. 1–4096: that many CPU pauses instead (`rex::thread::SpinPause`), with a real yield on every 8th zero delay in a row of a thread. For games whose threads poll each other in `Sleep(0)` loops: the waiting thread sees the event microseconds after it happens. Threads at below-normal priority keep their 100 µs sleep. 0: always yield. |

With `frame_stats_interval`, a line `Guest zero delays: N a frame, M yielded to the host scheduler` follows the
frame statistics when guest threads delayed by zero in that window. Thousands a frame point at a polling loop
whose pause decides how soon the waiting thread reacts; compare the frame time with
`kernel_zero_delay_pause_spins` at 0 and at 64 in the same scene.

The XDK's `BlockUntilRingSpace` polls a small function until the command processor has freed enough of the
command ring. That poll is a few nops, so the game's render thread spins flat out while the emulated GPU is behind.
A title hooks it with `REX_GPU_RING_WAIT_HOOK(<poll function>, <mode>)` (`rex/system/gpu_ring_wait.h`): the
original poll runs, then, while it asks to keep waiting, `rex::system::PauseGpuRingWaitPoll(mode)` pauses by the
title's own setting: `0` none (as on the console), `1` yield the core, `2` sleep 200 µs, `3` 64 CPU pauses (the
thread keeps its core and sees the freed space soonest; best where the render thread limits the frame, possibly
worse on CPUs with few cores, where the yield would let other threads run). The title keeps its setting's name,
default and launcher row; a hook with more to do (statistics) calls `PauseGpuRingWaitPoll` itself.

