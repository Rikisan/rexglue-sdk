/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <string_view>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/perf/counter.h>
#include <rex/chrono/clock.h>
#include <rex/graphics/command_processor.h>
#include <rex/graphics/draw_resolution_scale_request.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/graphics_system.h>
#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/graphics/pipeline/texture/cache.h>
#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/sampler_info.h>
#include <rex/graphics/shared_memory.h>
#include <rex/graphics/util/display_transfer.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/xenos.h>
#include <rex/graphics/xenos_event_write.h>
#include <rex/hash.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory.h>
#include <rex/memory/ring_buffer.h>
#include <rex/stream.h>
#include <rex/system/kernel_state.h>
#include <rex/system/user_module.h>
#include <rex/system/xthread.h>
#include <rex/system/xmemory_read_watch.h>
#include <rex/thread.h>

REXCVAR_DEFINE_BOOL(vsync, true, "GPU", "Enable vertical sync");
REXCVAR_DEFINE_INT32(trace_replay_draw_limit, -1, "GPU/Trace",
                     "In a GPU trace replay, only the first N draws are drawn (copies, clears and "
                     "the swap still run), and the N-th is logged with its shaders and textures; "
                     "for finding the first draw two renderers disagree on "
                     "(tools/gpu_traces/bisect_draws.py). -1: all")
    .range(-1, INT32_MAX);

REXCVAR_DEFINE_INT32(frame_stats_interval, 0, "GPU",
                     "Log guest frame pacing (fps and frame time percentiles between swaps), the "
                     "renderer's draw and graphics card times and the uploads every this many "
                     "seconds; 0 = off")
    .range(0, 3600);

REXCVAR_DEFINE_BOOL(gpu_indirect_buffer_survey, false, "GPU",
                    "With frame_stats_interval: log how many indirect buffers (the command "
                    "buffers titles replay) run each frame with the same contents as at their "
                    "last run, and the command processor's time in them outside draws, "
                    "resolves and waits (what remembering their decoding could save at most); "
                    "hashes each buffer, so it costs CPU time")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(gpu_pm4_survey, false, "GPU",
                    "With frame_stats_interval: log the command processor's time a frame by "
                    "packet kind (register writes, constants, events, draws, ...) outside draws, "
                    "resolves and waits: what decoding on a thread of its own or a cheaper kind "
                    "could save at most; times every packet, so it costs CPU time")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(gpu_register_group_survey, false, "GPU",
                    "With frame_stats_interval: log how many draws leave each group of render "
                    "state (render targets, pipeline state, constants, textures, samplers, vertex "
                    "fetch, ...) as the draw before set it: what skipping per-draw work for "
                    "unchanged state could save at most; compares about 3,400 registers a draw, "
                    "so it costs CPU time")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(gpu_tiled_draw_survey, false, "GPU",
                    "With frame_stats_interval: log the predicated draws a frame, how many "
                    "frames are drawn in tiles (predicated tiling) and how many draws repeat one "
                    "an earlier tile of the frame drew, with their command processor time: what "
                    "drawing the first tile over the whole frame could save at most")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(gpu_plain_register_ranges, true, "GPU",
                    "Store a range of registers that only keep their value (render state, no side "
                    "effect, outside the shader constants) in the command processor's packet loop, "
                    "without the backend's register write calls (read at each ring buffer burst)");

REXCVAR_DEFINE_BOOL(clear_memory_page_state, false, "GPU",
                    "Refresh page-valid state from GPU-written memory at frame end, so the "
                    "CPU and GPU see data the GPU wrote (fixes missing character models in "
                    "'Team Ninja' games). Costs re-uploads every frame.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_STRING(occlusion_query, "fast", "GPU",
                      "Controls hardware occlusion query behavior for EVENT_WRITE_ZPD.\n"
                      "Used for effects like lens flares, object culling, and auto-exposure.\n"
                      " fake: Write a fake result without asking the GPU. Safe for most games,\n"
                      "       though some effects may look slightly wrong.\n"
                      " fast: Ask the GPU but don't wait for the answer. Writes a cached\n"
                      "       result immediately and updates it when the GPU catches up.\n"
                      "       Cached results bias toward visible when guessing. (default)\n"
                      " fast-alt: Variant of fast mode that keeps cached zero results for\n"
                      "           unresolved reports. May improve effects relying on precise\n"
                      "           visibility, but may be less stable for occlusion culling.\n"
                      " strict: Ask the GPU and wait for the real result before continuing.\n"
                      "         Most accurate, but may be somewhat less performant.\n"
                      " async: Ask the GPU and write the real result once it arrives, without\n"
                      "        waiting. Until then the query reads as not ready. As accurate\n"
                      "        as strict for titles that poll results frames later (lens\n"
                      "        flares), but titles that spin on a result wait longer.")
    .allowed({"fake", "fast", "fast-alt", "strict", "async"})
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(occlusion_query_full_counters, false, "GPU",
                    "Controls in-shader emulation of the ZFail, StencilFail and Total ZPD "
                    "counters to supplement both native and counter-based ZPass testing.\n"
                    "Most titles only use the ZPass counter, so this is off by default since "
                    "it's typically slow and rife with readback sync.\n"
                    "RTV/FBO approximates Total and ZFail, whereas ROV/FSI uses depth/stencil "
                    "tests in-shader to count everything like Xenos does.")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(occlusion_query_viz, false, "GPU",
                    "Enables VIZ_QUERY (VIZ) visibility tests for draws with a VIZ token. "
                    "VIZ is the 360's version of conditional rendering / predication queries.\n"
                    "Titles mostly use it to combat overdraw, but it can also be used for "
                    "post-process effects like lens flares. When enabled, coarse occlusion "
                    "queries feed predicates which, when available, can skip draws that "
                    "aren't visible.\n"
                    "Since VIZ is primarily a GPU mechanism, most readback sync is avoided. "
                    "With that said, VIZ and standard occlusion queries can both cause a "
                    "noticeable penalty with ROV and FSI, especially when combined.")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_INT32(occlusion_query_log, 0, "GPU",
                     "Log the occlusion query reports as they reach the game: 0 off, 1 a summary "
                     "every 5 seconds (reports, how many hidden, forced by a deadline, delay), "
                     "2 every report (its address, samples, delay; in a trace replay the draws "
                     "before it, and all of the frame's reports are waited for)")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_STRING(readback_resolve, "none", "GPU",
                      "Controls CPU readback of render-to-texture resolve results.\n"
                      " none: Disable readback (default)\n"
                      " fast: Read previous frame (delayed, copy every frame)\n"
                      " some: Read previous frame (delayed, copy on cache miss)\n"
                      " full: Immediate sync readback (accurate but stalls)")
    .allowed({"none", "fast", "some", "full"})
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(readback_resolve_log, false, "GPU",
                    "readback_resolve: log the destinations copied back, skipped and first read "
                    "by the CPU")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(readback_resolve_cpu_reads_only, true, "GPU",
                    "readback_resolve: copy back only resolves the game's CPU accesses. The "
                    "others are watched instead: the first access waits while that one is "
                    "copied back, and it is copied back after every resolve from then on")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(readback_resolve_cpu_pages_only, true, "GPU",
                    "readback_resolve_cpu_reads_only: of a destination the game's CPU reads, copy "
                    "back after each resolve only the 4 KB pieces it has touched. The rest stay "
                    "watched, and touching one brings in its data then (off: all of it after "
                    "every resolve, as before)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(readback_resolve_full_deferred, true, "GPU",
                    "readback_resolve full: a resolve the game's CPU reads is copied back as the "
                    "GPU gets to it, but brought into guest memory at the CPU's next access to it "
                    "(which waits for the copy if it hasn't finished), so the GPU thread doesn't "
                    "wait for the GPU at every such resolve. Same data; off: it waits there, as "
                    "before")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(readback_resolve_cpu_wait_limit_ms, 10000, "GPU",
                     "readback_resolve_cpu_reads_only: how long the CPU's first access to a "
                     "resolve waits for its copy (which waits for the host GPU) before going "
                     "ahead with the older contents; raise it for a software GPU")
    .range(100, 600000)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(readback_resolve_half_pixel_offset, false, "GPU",
                    "When resolution scaling and readback resolve are enabled, resolve "
                    "downscaling keeps one supersample out of each scaled pixel block.\n"
                    "This selects the center of the block instead of the top-left corner, "
                    "which can be closer to where the GPU would have sampled the original "
                    "pixel, and can help with thin features and edge coverage.\n"
                    "Both choices give a real rendered value, but they can disagree where "
                    "geometry edges fall inside a pixel block.\n"
                    "This matters when the CPU reads the resolve as data instead of an image, "
                    "such as for gamma correction readbacks, occlusion checks, and GPU buffers "
                    "reused later in the frame.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(readback_memexport, true, "GPU",
                    "Enable CPU readback of shader memexport writes for guest memory "
                    "coherency (can reduce correctness issues, but may add GPU/CPU sync cost)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(readback_memexport_fast, true, "GPU",
                    "Use fast double-buffered memexport readback when possible, with "
                    "automatic fallback to full synchronous readback")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

// How the picture reaches the screen. The game's output is what the display
// it was told about (kernel_display_gamma_type) expects. "none" sends it as it
// is. "bt1886" shows it the way an HDTV does: decoded with BT.1886 (gamma 2.4,
// black at 0) and encoded again for a PC display (sRGB); with
// kernel_display_gamma_type 2 (BT.709, the console's) that is the console's
// picture on a TV. BT.709 and sRGB share their primaries and white point, so
// only the tone curve changes. It is folded into the gamma ramp the presenter
// applies anyway (no extra pass), and a change shows at the next frame.
REXCVAR_DEFINE_STRING(display_output_transfer, "none", "GPU",
                      "How the picture is shown: none (as the game made it) or bt1886 (as an HDTV "
                      "shows it, BT.1886 gamma 2.4, encoded for an sRGB PC display)")
    .allowed({"none", "bt1886"})
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(async_shader_compilation, true, "GPU",
                    "Compile shaders and create pipelines asynchronously in background "
                    "threads. This reduces stutter but may cause brief visual artifacts while "
                    "pipelines are being prepared.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(async_pipeline_wait_ms, 0, "GPU",
                     "With async_shader_compilation, how long a draw waits for its pipeline "
                     "still being created in the background before it is skipped (pop-in). 0: "
                     "never waits. A few milliseconds keep fast pipelines from popping in at the "
                     "cost of short pauses while new ones are made")
    .range(0, 100)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(async_depth_only_pipelines, false, "GPU",
                    "With async_shader_compilation, also create pipelines without a pixel "
                    "shader (shadow maps, depth pre-passes) in the background. Removes rare long "
                    "pauses when one is new to the driver, but shadows and objects drawn after a "
                    "depth pre-pass can be missing until it is ready. Draws that only export to "
                    "memory always wait for their pipeline")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(gpu_idle_spin_count, -1, "GPU",
                     "How many times the idle GPU command thread checks for new commands, "
                     "yielding its CPU core in between, before it sleeps until the game sends "
                     "more. -1 = auto: 501 with 6 or more logical CPUs, 0 (sleep at once) with "
                     "fewer")
    .range(-1, 100000)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace rex::graphics {

namespace {
void StoreCompletionRelease(void* host, uint32_t value) {
  std::atomic_ref<uint32_t>(*static_cast<uint32_t*>(host)).store(value, std::memory_order_release);
}
uint32_t LoadCompletionAcquire(const void* host) {
  return std::atomic_ref<uint32_t>(*const_cast<uint32_t*>(static_cast<const uint32_t*>(host)))
      .load(std::memory_order_acquire);
}
}  // namespace

using namespace rex::graphics::xenos;

namespace {

// How many times the idle GPU command thread checks for new commands before it
// sleeps (gpu_idle_spin_count). Spinning sees them a little sooner, but pays
// off only with CPU cores to spare: on a 2-4 core PC the game's threads want
// every core, and a yield can leave this thread waiting for another thread's
// time slice, while a sleeping thread runs as soon as its event is set
// (rexglue PR #524, cod3 0022).
uint32_t GetIdleSpinLimit() {
  const int32_t setting = REXCVAR_GET(gpu_idle_spin_count);
  if (setting >= 0) {
    return uint32_t(setting);
  }
  return rex::thread::logical_processor_count() >= 6 ? 501 : 0;  // 501: the old fixed count
}

ReadbackResolveMode ParseReadbackResolveMode(std::string_view value) {
  if (value == "fast") {
    return ReadbackResolveMode::kFast;
  }
  if (value == "some") {
    return ReadbackResolveMode::kSome;
  }
  if (value == "full") {
    return ReadbackResolveMode::kFull;
  }
  return ReadbackResolveMode::kDisabled;
}

// The pending RequestDrawResolutionScale request (packed as in
// draw_resolution_scale_request.h), 0 if none. Static rather than a member so
// the cvar change callbacks don't need the command processor (they may run on
// any thread at any time).
std::atomic<uint32_t> pending_draw_resolution_scale_request{0};

// Set by display_output_transfer's change callback (any thread), taken at the
// next swap (UpdateDisplayOutputTransfer). Starts set, so the first swap reads it.
std::atomic<bool> g_display_output_transfer_changed{true};

// Cvars that configure the draw resolution scale (combined by
// TextureCache::GetConfigDrawResolutionScale).
constexpr const char* kDrawResolutionScaleCvars[] = {
    "draw_resolution_scale_x",
    "draw_resolution_scale_y",
    "resolution_scale",
};

}  // namespace

ZPDMode GetZPDMode() {
  const std::string& mode = REXCVAR_GET(occlusion_query);
  if (mode == "fake") {
    return ZPDMode::kFake;
  } else if (mode == "strict") {
    return ZPDMode::kStrict;
  } else if (mode == "fast-alt") {
    return ZPDMode::kFastAlt;
  } else if (mode == "async") {
    return ZPDMode::kAsync;
  }
  return ZPDMode::kFast;
}

CommandProcessor::CommandProcessor(GraphicsSystem* graphics_system,
                                   system::KernelState* kernel_state)
    : memory_(graphics_system->memory()),
      kernel_state_(kernel_state),
      graphics_system_(graphics_system),
      register_file_(graphics_system_->register_file()),
      trace_writer_(graphics_system->memory()->physical_membase()),
      worker_running_(true),
      write_ptr_index_event_(rex::thread::Event::CreateAutoResetEvent(false)),
      vblank_event_(rex::thread::Event::CreateAutoResetEvent(false)),
      write_ptr_index_(0) {
  assert_not_null(write_ptr_index_event_);
  assert_not_null(vblank_event_);
}

CommandProcessor::~CommandProcessor() = default;

bool CommandProcessor::Initialize() {
  // Initialize the gamma ramps to their default (linear) values - taken from
  // what games set when starting with the sRGB (return value 1)
  // VdGetCurrentDisplayGamma.
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t value = i * 0x3FF / 0xFF;
    reg::DC_LUT_30_COLOR& gamma_ramp_entry = gamma_ramp_256_entry_table_[i];
    gamma_ramp_entry.color_10_blue = value;
    gamma_ramp_entry.color_10_green = value;
    gamma_ramp_entry.color_10_red = value;
  }
  for (uint32_t i = 0; i < 128; ++i) {
    reg::DC_LUT_PWL_DATA gamma_ramp_entry = {};
    gamma_ramp_entry.base = (i * 0xFFFF / 0x7F) & ~UINT32_C(0x3F);
    gamma_ramp_entry.delta = i < 0x7F ? 0x200 : 0;
    for (uint32_t j = 0; j < 3; ++j) {
      gamma_ramp_pwl_rgb_[i][j] = gamma_ramp_entry;
    }
  }

  // Let the draw resolution scale cvars be changed while running. The callbacks
  // run on the thread changing the cvar, so they only record the request for
  // the command processor thread.
  rex::cvar::RegisterChangeCallback("display_output_transfer", [](std::string_view, std::string_view) {
    g_display_output_transfer_changed.store(true, std::memory_order_release);
  });
  for (const char* cvar_name : kDrawResolutionScaleCvars) {
    rex::cvar::RegisterChangeCallback(cvar_name, [](std::string_view, std::string_view) {
      uint32_t x, y;
      TextureCache::GetConfigDrawResolutionScale(x, y);
      RequestDrawResolutionScale(x, y);
    });
  }

  // readback_resolve_cpu_reads_only: the guest's accesses to resolve
  // destinations that aren't copied back.
  resolve_read_callback_handle_ =
      memory::RegisterPhysicalMemoryReadCallback(ResolveReadCallbackThunk, this);

  worker_running_ = true;
  worker_thread_ = system::object_ref<system::XHostThread>(
      new system::XHostThread(kernel_state_, 128 * 1024, 0, [this]() {
        WorkerThreadMain();
        return 0;
      }));
  worker_thread_->set_name("GPU Commands");
  worker_thread_->Create();

  return true;
}

void CommandProcessor::Shutdown() {
  // The callbacks are code of the GPU plugin, which may be unloaded after the
  // shutdown, while the cvar registry may outlive it. This removes all the
  // callbacks of these cvars, but they're defined by the GPU emulation.
  rex::cvar::UnregisterChangeCallbacks("display_output_transfer");
  for (const char* cvar_name : kDrawResolutionScaleCvars) {
    rex::cvar::UnregisterChangeCallbacks(cvar_name);
  }

  worker_running_ = false;
  write_ptr_index_event_->Set();
  worker_thread_->Wait(0, 0, 0, nullptr);
  worker_thread_.reset();

  // Nothing can copy back resolves anymore: release the threads waiting for
  // one, and leave no guest memory inaccessible.
  if (resolve_read_callback_handle_) {
    memory::UnregisterPhysicalMemoryReadCallback(resolve_read_callback_handle_);
    resolve_read_callback_handle_ = nullptr;
    {
      std::lock_guard<std::mutex> fetch_lock(resolve_fetch_mutex_);
      resolve_fetches_.clear();
    }
    resolve_fetch_cv_.notify_all();
    while (resolve_read_callbacks_running_.load(std::memory_order_acquire)) {
      rex::thread::Sleep(std::chrono::milliseconds(1));
    }
    std::vector<ResolveDestination> destinations;
    {
      auto global_lock = rex::thread::global_critical_region::AcquireDirect();
      destinations.swap(resolve_destinations_);
    }
    // Any of them may be watched, wholly or in pieces.
    for (const ResolveDestination& destination : destinations) {
      memory::DisablePhysicalMemoryReadWatch(*memory_, destination.address, destination.length);
    }
  }
}

void CommandProcessor::RequestDrawResolutionScale(uint32_t x, uint32_t y, bool force_rebuild) {
  x = std::clamp(x, UINT32_C(1), TextureCache::kMaxDrawResolutionScaleAlongAxis);
  y = std::clamp(y, UINT32_C(1), TextureCache::kMaxDrawResolutionScaleAlongAxis);
  // Merged: a forced rebuild not taken yet stays forced.
  StoreDrawResolutionScaleRequest(pending_draw_resolution_scale_request, x, y, force_rebuild);
}

bool CommandProcessor::TakeDrawResolutionScaleRequest(uint32_t& x_out, uint32_t& y_out,
                                                      bool& force_rebuild_out) {
  uint32_t request = pending_draw_resolution_scale_request.load(std::memory_order_acquire);
  if (request != draw_resolution_scale_request_seen_) {
    // New (or no) request: wait until the end of the next frame to see if it's
    // final.
    draw_resolution_scale_request_seen_ = request;
    return false;
  }
  if (!request) {
    return false;
  }
  draw_resolution_scale_request_seen_ = 0;
  if (!pending_draw_resolution_scale_request.compare_exchange_strong(
          request, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
    // Replaced by a newer request just now.
    return false;
  }
  x_out = request & 0xFF;
  y_out = (request >> 8) & 0xFF;
  force_rebuild_out = (request & kDrawResolutionScaleRequestForceRebuild) != 0;
  return true;
}

void CommandProcessor::InitializeShaderStorage(const std::filesystem::path& cache_root,
                                               uint32_t title_id, bool blocking,
                                               std::function<void()> completion_callback) {
  if (completion_callback) {
    completion_callback();
  }
}

void CommandProcessor::CallInThread(std::function<void()> fn) {
  {
    std::unique_lock lock(pending_fns_mutex_);
    if (!pending_fns_.empty() || !system::XThread::IsInThread(worker_thread_.get())) {
      pending_fns_.push(std::move(fn));
      has_pending_fns_.store(true, std::memory_order_relaxed);
      lock.unlock();
      write_ptr_index_event_->Set();
      return;
    }
  }
  fn();
}

void CommandProcessor::ClearCaches() {}

void CommandProcessor::InvalidateGpuMemory() {}

ReadbackResolveMode CommandProcessor::GetReadbackResolveMode(
    bool legacy_readback_resolve_enabled) const {
  ReadbackResolveMode shared_mode = ParseReadbackResolveMode(REXCVAR_GET(readback_resolve));
  bool shared_mode_overrides_legacy = shared_mode != ReadbackResolveMode::kDisabled ||
                                      rex::cvar::HasNonDefaultValue("readback_resolve");
  if (shared_mode_overrides_legacy) {
    return shared_mode;
  }
  return legacy_readback_resolve_enabled ? ReadbackResolveMode::kFast
                                         : ReadbackResolveMode::kDisabled;
}

uint64_t CommandProcessor::GetReadbackResolveKey(uint32_t written_address,
                                                 uint32_t written_length) const {
  const RegisterFile& regs = *register_file_;
  reg::RB_COPY_CONTROL copy_control = regs.Get<reg::RB_COPY_CONTROL>();
  reg::RB_COPY_DEST_INFO dest_info = regs.Get<reg::RB_COPY_DEST_INFO>();
  // Not the exponent bias, the EDRAM base or the size: they may change from frame to frame
  // in the same pass, and each change would be a GPU wait.
  uint64_t signature = uint64_t(copy_control.copy_src_select >= 4) |
                       (uint64_t(dest_info.copy_dest_format) << 1) |
                       (uint64_t(dest_info.copy_dest_number) << 7) |
                       (uint64_t(dest_info.copy_dest_endian) << 10) |
                       (uint64_t(dest_info.copy_dest_swap) << 13) |
                       (uint64_t(dest_info.copy_dest_array) << 14) |
                       (uint64_t(dest_info.copy_dest_slice) << 15);
  // Distinct keys for distinct signatures; signature 0 (a color copy to k_1_REVERSE) keeps
  // the plain (address, length) key.
  return ((uint64_t(written_address) << 32) | uint64_t(written_length)) ^
         (signature * UINT64_C(0x9E3779B97F4A7C15));
}

bool CommandProcessor::IsReadbackMemexportEnabled(bool legacy_backend_flag) const {
  if (legacy_readback_memexport_cvar_name_ &&
      rex::cvar::HasNonDefaultValue(legacy_readback_memexport_cvar_name_)) {
    return legacy_backend_flag;
  }
  return REXCVAR_GET(readback_memexport);
}

void CommandProcessor::SetDesiredSwapPostEffect(SwapPostEffect swap_post_effect) {
  if (swap_post_effect_desired_ == swap_post_effect) {
    return;
  }
  swap_post_effect_desired_ = swap_post_effect;
  CallInThread([this, swap_post_effect]() { swap_post_effect_actual_ = swap_post_effect; });
}

void CommandProcessor::WorkerThreadMain() {
  worker_thread_id_.store(rex::thread::current_thread_system_id(), std::memory_order_release);
  if (!SetupContext()) {
    rex::FatalError("Unable to setup command processor internal state");
    return;
  }

  while (worker_running_) {
    while (has_pending_fns_.load(std::memory_order_relaxed)) {
      std::function<void()> fn;
      {
        std::lock_guard lock(pending_fns_mutex_);
        fn = std::move(pending_fns_.front());
        pending_fns_.pop();
        has_pending_fns_.store(!pending_fns_.empty(), std::memory_order_relaxed);
      }
      fn();
    }

    uint32_t write_ptr_index = write_ptr_index_.load();
    if (write_ptr_index == 0xBAADF00D || read_ptr_index_ == write_ptr_index) {
      SCOPE_profile_cpu_i("gpu", "rex::graphics::CommandProcessor::Stall");
      // We've run out of commands to execute.
      // We spin here waiting for new ones, as the overhead of waiting on our
      // event is too high.
      PrepareForWait();
      const uint64_t idle_start_tick =
          frame_stats_enabled_ ? rex::chrono::Clock::QueryHostTickCount() : 0;
      const uint32_t spin_limit = GetIdleSpinLimit();
      uint32_t loop_count = 0;
      do {
        // If we spin around too much, revert to a "low-power" state.
        if (loop_count >= spin_limit) {
          const int wait_time_ms = 5;
          rex::thread::Wait(write_ptr_index_event_.get(), true,
                            std::chrono::milliseconds(wait_time_ms));
          // Kept current while idle, as the console's CP does: a title can
          // reset the word and poll it for the consumer's position.
          PublishReadPointer();
          // Strict ZPD may still owe the guest a report it's spinning on with
          // nothing left in the ring. Async keeps retiring what resolves.
          if ((zpd_mode_ == ZPDMode::kStrict && zpd_awaited_report_count_) ||
              (zpd_mode_ == ZPDMode::kAsync && !zpd_reports_.empty())) {
            PrepareForWait();
          }
        }

        if (read_ptr_writeback_publish_.load(std::memory_order_relaxed) &&
            read_ptr_writeback_publish_.exchange(false, std::memory_order_acquire)) {
          PublishReadPointer();
        }
        rex::thread::MaybeYield();
        ProcessResolveFetches();
        loop_count++;
        write_ptr_index = write_ptr_index_.load();
      } while (worker_running_ && !has_pending_fns_.load(std::memory_order_relaxed) &&
               (write_ptr_index == 0xBAADF00D || read_ptr_index_ == write_ptr_index));
      if (idle_start_tick) {
        frame_stats_idle_ticks_ += rex::chrono::Clock::QueryHostTickCount() - idle_start_tick;
      }
      ReturnFromWait();
      if (!worker_running_ || has_pending_fns_.load(std::memory_order_relaxed)) {
        continue;
      }
    }
    assert_true(read_ptr_index_ != write_ptr_index);

    // Execute. Note that we handle wraparound transparently.
    read_ptr_index_ = ExecutePrimaryBuffer(read_ptr_index_, write_ptr_index);

    // ExecutePrimaryBuffer republishes this every read_ptr_update_freq_ dwords
    // as it drains, this is the final position for the burst.
    PublishReadPointer();

    // FIXME: We're supposed to process the WAIT_UNTIL register at this point,
    // but no games seem to actually use it.
  }

  ShutdownContext();
}

void CommandProcessor::Pause() {
  if (paused_) {
    return;
  }
  paused_ = true;

  thread::Fence fence;
  CallInThread([&fence]() {
    fence.Signal();
    thread::Thread::GetCurrentThread()->Suspend();
  });

  fence.Wait();
}

void CommandProcessor::Resume() {
  if (!paused_) {
    return;
  }
  paused_ = false;

  worker_thread_->thread()->Resume();
}

bool CommandProcessor::Save(::rex::stream::ByteStream* stream) {
  assert_true(paused_);

  stream->Write<uint32_t>(primary_buffer_ptr_);
  stream->Write<uint32_t>(primary_buffer_size_);
  stream->Write<uint32_t>(read_ptr_index_);
  stream->Write<uint32_t>(read_ptr_update_freq_);
  stream->Write<uint32_t>(read_ptr_writeback_ptr_);
  stream->Write<uint32_t>(write_ptr_index_.load());

  return true;
}

bool CommandProcessor::Restore(::rex::stream::ByteStream* stream) {
  assert_true(paused_);

  primary_buffer_ptr_ = stream->Read<uint32_t>();
  primary_buffer_size_ = stream->Read<uint32_t>();
  read_ptr_index_ = stream->Read<uint32_t>();
  read_ptr_update_freq_ = stream->Read<uint32_t>();
  read_ptr_writeback_ptr_ = stream->Read<uint32_t>();
  write_ptr_index_.store(stream->Read<uint32_t>());

  return true;
}

bool CommandProcessor::SetupContext() {
  ResetVIZState();
  ResetZPDState();
  return true;
}

void CommandProcessor::ShutdownContext() {
  ResetVIZState();
  ResetZPDState();
}

void CommandProcessor::InitializeRingBuffer(uint32_t ptr, uint32_t size_log2) {
  // Both pointers go back to the start of the new ring together, with the
  // worker held (0xBAADF00D: nothing to read) until they do. Resetting only
  // the read pointer let the worker run the new ring up to the old ring's
  // write pointer, out of step with the title's commands (canary, edge
  // bc33e74f3). A title initializes its ring once; this matters for a second
  // initialization (an in-process relaunch).
  write_ptr_index_ = 0xBAADF00D;
  read_ptr_index_ = 0;
  primary_buffer_ptr_ = ptr;
  primary_buffer_size_ = uint32_t(1) << (size_log2 + 3);
  write_ptr_index_ = 0;
}

void CommandProcessor::EnableReadPointerWriteBack(uint32_t ptr, uint32_t block_size_log2) {
  // CP_RB_RPTR_ADDR Ring Buffer Read Pointer Address 0x70C
  // ptr = RB_RPTR_ADDR, pointer to write back the address to.
  read_ptr_writeback_ptr_ = ptr;
  // CP_RB_CNTL Ring Buffer Control 0x704
  // block_size = RB_BLKSZ, log2 of the number of quadwords read between
  // updates of the read pointer. Kept in dwords, the unit read_ptr_index_ and
  // the write-back use. Usually 6, so 128 dwords.
  read_ptr_update_freq_ = (uint32_t(1) << std::min(block_size_log2, 19u)) * 2;
  // The worker writes the current position at once (it may be idle and have
  // nothing to drain for a while).
  read_ptr_writeback_publish_.store(true, std::memory_order_release);
  write_ptr_index_event_->Set();
}

void CommandProcessor::PublishReadPointer() {
  const uint32_t writeback_ptr = read_ptr_writeback_ptr_;
  if (writeback_ptr) {
    memory_->TranslatePhysical<rex::be<uint32_t>*>(writeback_ptr)
        ->store(read_ptr_index_, std::memory_order_release);
  }
}

void CommandProcessor::UpdateWritePointer(uint32_t value) {
  write_ptr_index_ = value;
  write_ptr_index_event_->Set();
}

uint32_t CommandProcessor::ReadRegisterValue(uint32_t index) const {
  if (index < RegisterFile::kRegisterCount) {
    return register_file_->values[index];
  }
  auto it = extended_register_values_.find(index);
  return it != extended_register_values_.end() ? it->second : 0;
}

namespace {
// RegisterFile::GetRegisterInfo is a switch over every known register. Calling it
// on each register write, only to log writes to unknown registers, cost more than
// the rest of the write; look the registers up once instead.
class KnownRegisters {
 public:
  KnownRegisters() {
    for (uint32_t i = 0; i < RegisterFile::kRegisterCount; ++i) {
      if (RegisterFile::GetRegisterInfo(i)) {
        bits_[i >> 6] |= uint64_t(1) << (i & 63);
      }
    }
  }
  bool IsKnown(uint32_t index) const { return (bits_[index >> 6] >> (index & 63)) & 1; }

 private:
  uint64_t bits_[(RegisterFile::kRegisterCount + 63) / 64] = {};
};
const KnownRegisters known_registers;

// The registers a write only stores (CommandProcessor::IsPlainRegister).
class PlainRegisters {
 public:
  PlainRegisters() {
    for (uint32_t i = 0; i < RegisterFile::kRegisterCount; ++i) {
      // Keep in sync with CommandProcessor::WriteRegister.
      const bool side_effect = (i >= XE_GPU_REG_SCRATCH_REG0 && i <= XE_GPU_REG_SCRATCH_REG7) ||
                               i == XE_GPU_REG_COHER_STATUS_HOST ||
                               i == XE_GPU_REG_DC_LUT_RW_INDEX ||
                               i == XE_GPU_REG_DC_LUT_SEQ_COLOR ||
                               i == XE_GPU_REG_DC_LUT_PWL_DATA || i == XE_GPU_REG_DC_LUT_30_COLOR;
      // The backends' WriteRegister and WriteRegistersFromMem handle these.
      const bool constant =
          (i >= XE_GPU_REG_SHADER_CONSTANT_000_X && i <= XE_GPU_REG_SHADER_CONSTANT_511_W) ||
          (i >= XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 &&
           i <= XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5) ||
          (i >= XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031 && i <= XE_GPU_REG_SHADER_CONSTANT_LOOP_31);
      if (!side_effect && !constant && known_registers.IsKnown(i)) {
        bits_[i >> 6] |= uint64_t(1) << (i & 63);
      }
    }
  }
  bool IsPlain(uint32_t index) const {
    return index < RegisterFile::kRegisterCount && ((bits_[index >> 6] >> (index & 63)) & 1);
  }

 private:
  uint64_t bits_[(RegisterFile::kRegisterCount + 63) / 64] = {};
};
const PlainRegisters plain_registers;
}  // namespace

bool CommandProcessor::IsPlainRegister(uint32_t index) {
  return plain_registers.IsPlain(index);
}

void CommandProcessor::WriteRegister(uint32_t index, uint32_t value) {
  RegisterFile& regs = *register_file_;
  if (index >= RegisterFile::kRegisterCount) {
    auto [it, inserted] = extended_register_values_.insert_or_assign(index, value);
    (void)it;
    if (inserted) {
      REXGPU_WARN(
          "CommandProcessor::WriteRegister index out of bounds: {} (stored as extended register)",
          index);
    }
    return;
  }

  // Volatile for the WAIT_REG_MEM loop.
  const_cast<volatile uint32_t&>(regs.values[index]) = value;
  if (!known_registers.IsKnown(index)) {
    REXGPU_DEBUG("GPU: Write to unknown register ({:04X} = {:08X})", index, value);
  }

  // Scratch register writeback.
  if (index >= XE_GPU_REG_SCRATCH_REG0 && index <= XE_GPU_REG_SCRATCH_REG7) {
    uint32_t scratch_reg = index - XE_GPU_REG_SCRATCH_REG0;
    if ((1 << scratch_reg) & regs.values[XE_GPU_REG_SCRATCH_UMSK]) {
      // Enabled - write to address.
      uint32_t scratch_addr = regs.values[XE_GPU_REG_SCRATCH_ADDR];
      uint32_t mem_addr = scratch_addr + (scratch_reg * 4);
      memory_->TranslatePhysical<rex::be<uint32_t>*>(mem_addr)->store(value,
                                                                      std::memory_order_release);
    }
  } else {
    switch (index) {
      // If this is a COHER register, set the dirty flag.
      // This will block the command processor the next time it WAIT_REG_MEMs
      // and allow us to synchronize the memory.
      case XE_GPU_REG_COHER_STATUS_HOST: {
        const_cast<volatile uint32_t&>(regs.values[index]) |= UINT32_C(0x80000000);
      } break;

      case XE_GPU_REG_DC_LUT_RW_INDEX: {
        // Reset the sequential read / write component index (see the M56
        // DC_LUT_SEQ_COLOR documentation).
        gamma_ramp_rw_component_ = 0;
      } break;

      case XE_GPU_REG_DC_LUT_SEQ_COLOR: {
        // Should be in the 256-entry table writing mode.
        assert_zero(regs[XE_GPU_REG_DC_LUT_RW_MODE] & 0b1);
        auto gamma_ramp_rw_index = regs.Get<reg::DC_LUT_RW_INDEX>();
        // DC_LUT_SEQ_COLOR is in the red, green, blue order, but the write
        // enable mask is blue, green, red.
        bool write_gamma_ramp_component = (regs[XE_GPU_REG_DC_LUT_WRITE_EN_MASK] &
                                           (UINT32_C(1) << (2 - gamma_ramp_rw_component_))) != 0;
        if (write_gamma_ramp_component) {
          reg::DC_LUT_30_COLOR& gamma_ramp_entry =
              gamma_ramp_256_entry_table_[gamma_ramp_rw_index.rw_index];
          // Bits 0:5 are hardwired to zero.
          uint32_t gamma_ramp_seq_color = regs.Get<reg::DC_LUT_SEQ_COLOR>().seq_color >> 6;
          switch (gamma_ramp_rw_component_) {
            case 0:
              gamma_ramp_entry.color_10_red = gamma_ramp_seq_color;
              break;
            case 1:
              gamma_ramp_entry.color_10_green = gamma_ramp_seq_color;
              break;
            case 2:
              gamma_ramp_entry.color_10_blue = gamma_ramp_seq_color;
              break;
          }
        }
        if (++gamma_ramp_rw_component_ >= 3) {
          gamma_ramp_rw_component_ = 0;
          reg::DC_LUT_RW_INDEX new_gamma_ramp_rw_index = gamma_ramp_rw_index;
          ++new_gamma_ramp_rw_index.rw_index;
          WriteRegister(XE_GPU_REG_DC_LUT_RW_INDEX,
                        rex::memory::Reinterpret<uint32_t>(new_gamma_ramp_rw_index));
        }
        if (write_gamma_ramp_component) {
          GammaRamp256EntryTableValueWritten();
        }
      } break;

      case XE_GPU_REG_DC_LUT_PWL_DATA: {
        // Should be in the PWL writing mode.
        assert_not_zero(regs[XE_GPU_REG_DC_LUT_RW_MODE] & 0b1);
        auto gamma_ramp_rw_index = regs.Get<reg::DC_LUT_RW_INDEX>();
        // Bit 7 of the index is ignored for PWL.
        uint32_t gamma_ramp_rw_index_pwl = gamma_ramp_rw_index.rw_index & 0x7F;
        // DC_LUT_PWL_DATA is likely in the red, green, blue order because
        // DC_LUT_SEQ_COLOR is, but the write enable mask is blue, green, red.
        bool write_gamma_ramp_component = (regs[XE_GPU_REG_DC_LUT_WRITE_EN_MASK] &
                                           (UINT32_C(1) << (2 - gamma_ramp_rw_component_))) != 0;
        if (write_gamma_ramp_component) {
          reg::DC_LUT_PWL_DATA& gamma_ramp_entry =
              gamma_ramp_pwl_rgb_[gamma_ramp_rw_index_pwl][gamma_ramp_rw_component_];
          auto gamma_ramp_value = regs.Get<reg::DC_LUT_PWL_DATA>();
          // Bits 0:5 are hardwired to zero.
          gamma_ramp_entry.base = gamma_ramp_value.base & ~UINT32_C(0x3F);
          gamma_ramp_entry.delta = gamma_ramp_value.delta & ~UINT32_C(0x3F);
        }
        if (++gamma_ramp_rw_component_ >= 3) {
          gamma_ramp_rw_component_ = 0;
          reg::DC_LUT_RW_INDEX new_gamma_ramp_rw_index = gamma_ramp_rw_index;
          // TODO(Triang3l): Should this increase beyond 7 bits for PWL?
          // Direct3D 9 explicitly sets rw_index to 0x80 after writing the last
          // PWL entry. However, the DC_LUT_RW_INDEX documentation says that for
          // PWL, the bit 7 is ignored.
          new_gamma_ramp_rw_index.rw_index = (gamma_ramp_rw_index.rw_index & ~UINT32_C(0x7F)) |
                                             ((gamma_ramp_rw_index_pwl + 1) & 0x7F);
          WriteRegister(XE_GPU_REG_DC_LUT_RW_INDEX,
                        rex::memory::Reinterpret<uint32_t>(new_gamma_ramp_rw_index));
        }
        if (write_gamma_ramp_component) {
          GammaRampPWLValueWritten();
        }
      } break;

      case XE_GPU_REG_DC_LUT_30_COLOR: {
        // Should be in the 256-entry table writing mode.
        assert_zero(regs[XE_GPU_REG_DC_LUT_RW_MODE] & 0b1);
        auto gamma_ramp_rw_index = regs.Get<reg::DC_LUT_RW_INDEX>();
        uint32_t gamma_ramp_write_enable_mask = regs[XE_GPU_REG_DC_LUT_WRITE_EN_MASK] & 0b111;
        if (gamma_ramp_write_enable_mask) {
          reg::DC_LUT_30_COLOR& gamma_ramp_entry =
              gamma_ramp_256_entry_table_[gamma_ramp_rw_index.rw_index];
          auto gamma_ramp_value = regs.Get<reg::DC_LUT_30_COLOR>();
          if (gamma_ramp_write_enable_mask & 0b001) {
            gamma_ramp_entry.color_10_blue = gamma_ramp_value.color_10_blue;
          }
          if (gamma_ramp_write_enable_mask & 0b010) {
            gamma_ramp_entry.color_10_green = gamma_ramp_value.color_10_green;
          }
          if (gamma_ramp_write_enable_mask & 0b100) {
            gamma_ramp_entry.color_10_red = gamma_ramp_value.color_10_red;
          }
        }
        // TODO(Triang3l): Should this reset the component write index? If this
        // increase is assumed to behave like a full DC_LUT_RW_INDEX write, it
        // probably should. Currently this also calls WriteRegister for
        // DC_LUT_RW_INDEX, which resets gamma_ramp_rw_component_ as well.
        gamma_ramp_rw_component_ = 0;
        reg::DC_LUT_RW_INDEX new_gamma_ramp_rw_index = gamma_ramp_rw_index;
        ++new_gamma_ramp_rw_index.rw_index;
        WriteRegister(XE_GPU_REG_DC_LUT_RW_INDEX,
                      rex::memory::Reinterpret<uint32_t>(new_gamma_ramp_rw_index));
        if (gamma_ramp_write_enable_mask) {
          GammaRamp256EntryTableValueWritten();
        }
      } break;
    }
  }
}

void CommandProcessor::WriteRegistersFromMem(uint32_t start_index, uint32_t* base,
                                             uint32_t num_registers) {
  for (uint32_t i = 0; i < num_registers; ++i) {
    uint32_t data = memory::load_and_swap<uint32_t>(base + i);
    const uint32_t index = start_index + i;
    if (plain_registers.IsPlain(index)) {
      // All WriteRegister would do: store it (volatile for WAIT_REG_MEM), without
      // a virtual call for each register of the range.
      const_cast<volatile uint32_t&>(register_file_->values[index]) = data;
    } else {
      WriteRegister(index, data);
    }
  }
}

void CommandProcessor::WriteRegisterRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                                  uint32_t num_registers) {
  if (!num_registers) {
    return;
  }
  // Nearly every range is contiguous in the ring: write it and advance the read
  // offset here, as BeginRead and EndRead would (their no-wrap case), without
  // two calls into the runtime for each range.
  const size_t range_bytes = size_t(num_registers) * sizeof(uint32_t);
  const size_t read_offset = ring->read_offset();
  if (read_offset + range_bytes < ring->capacity()) {
    WriteRegistersFromMem(base, reinterpret_cast<uint32_t*>(ring->buffer() + read_offset),
                          num_registers);
    ring->set_read_offset_within(read_offset + range_bytes);
    return;
  }
  memory::RingBuffer::ReadRange range = ring->BeginRead(size_t(num_registers) * sizeof(uint32_t));
  if (range.first_length != 0) {
    uint32_t first_count = uint32_t(range.first_length / sizeof(uint32_t));
    WriteRegistersFromMem(base, reinterpret_cast<uint32_t*>(const_cast<uint8_t*>(range.first)),
                          first_count);
    base += first_count;
  }
  if (range.second_length != 0) {
    WriteRegistersFromMem(base, reinterpret_cast<uint32_t*>(const_cast<uint8_t*>(range.second)),
                          uint32_t(range.second_length / sizeof(uint32_t)));
  }
  ring->EndRead(range);
}

bool CommandProcessor::WritePlainRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                               uint32_t count) {
  const uint32_t end = base + count;
  if (!count || end > RegisterFile::kRegisterCount) {
    return false;
  }
  const size_t range_bytes = size_t(count) * sizeof(uint32_t);
  const size_t read_offset = ring->read_offset();
  if (read_offset + range_bytes >= ring->capacity()) {
    return false;
  }
  for (uint32_t i = base; i < end; ++i) {
    if (!plain_registers.IsPlain(i)) {
      return false;
    }
  }
  const uint32_t* source = reinterpret_cast<const uint32_t*>(ring->buffer() + read_offset);
  uint32_t* values = register_file_->values;
  for (uint32_t i = 0; i < count; ++i) {
    // Volatile like the store in WriteRegister (WAIT_REG_MEM polls).
    const_cast<volatile uint32_t&>(values[base + i]) = memory::load_and_swap<uint32_t>(source + i);
  }
  ring->set_read_offset_within(read_offset + range_bytes);
  return true;
}

void CommandProcessor::WriteALURangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                             uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4000, num_registers);
}

void CommandProcessor::WriteFetchRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                               uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4800, num_registers);
}

void CommandProcessor::WriteBoolRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                              uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4900, num_registers);
}

void CommandProcessor::WriteLoopRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                              uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4908, num_registers);
}

void CommandProcessor::WriteREGISTERSRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                                   uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x2000, num_registers);
}

void CommandProcessor::WriteALURangeFromMem(uint32_t start_index, uint32_t* base,
                                            uint32_t num_registers) {
  WriteRegistersFromMem(start_index + 0x4000, base, num_registers);
}

void CommandProcessor::WriteFetchRangeFromMem(uint32_t start_index, uint32_t* base,
                                              uint32_t num_registers) {
  WriteRegistersFromMem(start_index + 0x4800, base, num_registers);
}

void CommandProcessor::WriteBoolRangeFromMem(uint32_t start_index, uint32_t* base,
                                             uint32_t num_registers) {
  WriteRegistersFromMem(start_index + 0x4900, base, num_registers);
}

void CommandProcessor::WriteLoopRangeFromMem(uint32_t start_index, uint32_t* base,
                                             uint32_t num_registers) {
  WriteRegistersFromMem(start_index + 0x4908, base, num_registers);
}

void CommandProcessor::WriteREGISTERSRangeFromMem(uint32_t start_index, uint32_t* base,
                                                  uint32_t num_registers) {
  WriteRegistersFromMem(start_index + 0x2000, base, num_registers);
}

void CommandProcessor::MakeCoherent() {
  SCOPE_profile_cpu_f("gpu");

  // Status host often has 0x01000000 or 0x03000000.
  // This is likely toggling VC (vertex cache) or TC (texture cache).
  // Or, it also has a direction in here maybe - there is probably
  // some way to check for dest coherency (what all the COHER_DEST_BASE_*
  // registers are for).
  // Best docs I've found on this are here:
  // https://web.archive.org/web/20160711162346/https://amd-dev.wpengine.netdna-cdn.com/wordpress/media/2013/10/R6xx_R7xx_3D.pdf
  // https://cgit.freedesktop.org/xorg/driver/xf86-video-radeonhd/tree/src/r6xx_accel.c?id=3f8b6eccd9dba116cc4801e7f80ce21a879c67d2#n454

  // Volatile because this may be called from the WAIT_REG_MEM loop.
  volatile uint32_t* regs_volatile = register_file_->values;
  auto status_host = rex::memory::Reinterpret<reg::COHER_STATUS_HOST>(
      uint32_t(regs_volatile[XE_GPU_REG_COHER_STATUS_HOST]));
  uint32_t base_host = regs_volatile[XE_GPU_REG_COHER_BASE_HOST];
  uint32_t size_host = regs_volatile[XE_GPU_REG_COHER_SIZE_HOST];

  if (!status_host.status) {
    return;
  }

  const char* action = "N/A";
  if (status_host.vc_action_ena && status_host.tc_action_ena) {
    action = "VC | TC";
  } else if (status_host.tc_action_ena) {
    action = "TC";
  } else if (status_host.vc_action_ena) {
    action = "VC";
  }

  // TODO(benvanik): notify resource cache of base->size and type.
  REXGPU_TRACE("Make {:08X} -> {:08X} ({}b) coherent, action = {}", base_host,
               base_host + size_host, size_host, action);

  // Mark coherent.
  regs_volatile[XE_GPU_REG_COHER_STATUS_HOST] = 0;
}

void CommandProcessor::PrepareForWait() {
  if (zpd_mode_ == ZPDMode::kStrict && zpd_awaited_report_count_) {
    PrepareZPDForWait();
  } else if (zpd_mode_ == ZPDMode::kAsync && !zpd_reports_.empty()) {
    PollZPDForWait();
  }
  if (viz_pending_resolves_) {
    PollCompletedSubmission();
  }
}

uint32_t CommandProcessor::GetResolveReadbackLength(uint32_t written_address,
                                                    uint32_t written_length,
                                                    reg::RB_COPY_DEST_INFO copy_dest_info,
                                                    bool is_scaled,
                                                    uint32_t& pixel_size_log2_out) {
  pixel_size_log2_out = 0;
  if (!is_scaled) {
    return written_length;
  }
  // With resolution scaling, the resolve went to the scaled resolve buffer,
  // and a compute downscale back to 1x is needed before readback. The same
  // destination format and texel size derivation that GetResolveInfo
  // calculated the written extent with.
  uint32_t pixel_size_log2 = draw_util::GetResolveDownscalePixelSizeLog2(copy_dest_info);
  // The scaled addressing is periodic per guest group - the written extent
  // must be group-aligned for the reversal to be valid (tiled destinations
  // are 32x32-tile-aligned, so this normally holds).
  uint32_t group_bytes_log2 = pixel_size_log2 <= 2 ? 7 : 6;
  if (written_address & ((UINT32_C(1) << group_bytes_log2) - 1)) {
    REXGPU_DEBUG(
        "Skipping readback of a resolution-scaled resolve to 0x{:08X} - the "
        "destination is not aligned to the scaled addressing group size",
        written_address);
    return 0;
  }
  uint32_t tile_bytes = (32 * 32) << pixel_size_log2;
  uint32_t tile_count = written_length / tile_bytes;
  if (!tile_count) {
    return 0;
  }
  uint32_t readback_length = tile_count * tile_bytes;
  if (readback_length != written_length) {
    // Only whole 32x32-texel tiles are downscaled - don't copy a garbage
    // tail to the guest.
    REXGPU_DEBUG(
        "Readback of a resolution-scaled resolve to 0x{:08X}: length {} is "
        "not a multiple of the {}-byte tile, truncating to {}",
        written_address, written_length, tile_bytes, readback_length);
  }
  pixel_size_log2_out = pixel_size_log2;
  return readback_length;
}

bool CommandProcessor::ShouldReadbackResolve(uint32_t physical_address, uint32_t length,
                                             uint64_t buffer_key, uint32_t pixel_size_log2,
                                             bool is_scaled) {
  if (!REXCVAR_GET(readback_resolve_cpu_reads_only) || !resolve_read_callback_handle_ ||
      !CanReadBackResolvesNow()) {
    return true;
  }
  physical_address &= 0x1FFFFFFF;
  auto global_lock = rex::thread::global_critical_region::AcquireDirect();
  ResolveDestination* destination = nullptr;
  for (ResolveDestination& existing : resolve_destinations_) {
    if (existing.address == physical_address && existing.length == length) {
      destination = &existing;
      break;
    }
  }
  if (!destination) {
    if (resolve_destinations_.size() >= kMaxResolveDestinations) {
      // Something resolves to ever new places: copy those back as before.
      return true;
    }
    destination = &resolve_destinations_.emplace_back();
    *destination = {};
    destination->address = physical_address;
    destination->length = length;
    if (REXCVAR_GET(readback_resolve_log)) {
      REXGPU_INFO("Resolve readback: {:08X} ({} bytes) is copied back once the CPU accesses it",
                  physical_address, length);
    }
  }
  destination->buffer_key = buffer_key;
  destination->pixel_size_log2 = pixel_size_log2;
  destination->scaled = is_scaled;
  if (destination->cpu_reads) {
    if (!destination->cpu_reads_logged) {
      destination->cpu_reads_logged = true;
      if (REXCVAR_GET(readback_resolve_log)) {
        REXGPU_INFO("Resolve readback: the CPU accesses {:08X} ({} bytes), copying it back",
                    physical_address, length);
      }
    }
    if (!REXCVAR_GET(readback_resolve_cpu_pages_only)) {
      destination->whole = true;
    }
    if (!destination->whole) {
      // In pieces: the ones the guest has touched are copied back now
      // (CopyResolveToGuest); the others are watched for this data.
      destination->current = false;
      WatchUnreadResolveChunks(*destination);
    }
    return true;
  }
  // Watch it again for the new data: a write past the guest's views, a
  // release or a protection change may have dropped parts of the watch since
  // the last resolve. Pages still watched cost a quick check.
  memory::EnablePhysicalMemoryReadWatch(*memory_, physical_address, length);
  return false;
}

std::pair<uint32_t, uint32_t> CommandProcessor::ResolveReadCallbackThunk(
    void* context, std::unique_lock<std::recursive_mutex>& global_lock,
    uint32_t physical_address_start, uint32_t length) {
  return reinterpret_cast<CommandProcessor*>(context)->ResolveReadCallback(
      global_lock, physical_address_start, length);
}

std::pair<uint32_t, uint32_t> CommandProcessor::ResolveReadCallback(
    std::unique_lock<std::recursive_mutex>& global_lock, uint32_t physical_address_start,
    uint32_t length) {
  if (resolve_unwatching_quietly_) {
    // This thread is unwatching a range itself (UnwatchResolveRangeQuietly).
    return {physical_address_start, 0};
  }
  resolve_read_callbacks_running_.fetch_add(1, std::memory_order_acq_rel);
  // The command processor thread can't wait for itself (guest interrupt
  // callbacks run on it): the access sees the old contents then. Nor can a
  // thread whose lock this can't release for the wait.
  const bool can_wait =
      worker_running_ && CanReadBackResolvesNow() && global_lock.owns_lock() &&
      rex::thread::current_thread_system_id() != worker_thread_id_.load(std::memory_order_acquire);
  const uint64_t touched_end = uint64_t(physical_address_start) + length;
  uint64_t unwatch_start = physical_address_start, unwatch_end = touched_end;
  // Destinations overlapping one page are few.
  uint64_t wait_serials[8];
  size_t wait_count = 0;
  {
    std::lock_guard<std::mutex> fetch_lock(resolve_fetch_mutex_);
    for (ResolveDestination& destination : resolve_destinations_) {
      const uint64_t destination_end = uint64_t(destination.address) + destination.length;
      if (destination.address >= touched_end || destination_end <= physical_address_start) {
        continue;
      }
      // In pieces (readback_resolve_cpu_pages_only): only the touched piece is
      // unwatched, and only it is copied back after each resolve from now on.
      // Once the guest has touched too much of it, all of it again.
      bool new_pieces = false;
      if (!destination.whole && REXCVAR_GET(readback_resolve_cpu_pages_only)) {
        new_pieces = MarkResolveChunksRead(destination, physical_address_start, length);
        const uint32_t chunk_count =
            uint32_t(((destination_end - 1) >> kResolveChunkShift) -
                     (destination.address >> kResolveChunkShift) + 1);
        if (destination.read_chunk_count > std::max<uint32_t>(16, chunk_count / 8)) {
          destination.whole = true;
        }
      } else {
        destination.whole = true;
      }
      if (destination.whole) {
        // Unwatch all of it: one fault per destination, not per page.
        unwatch_start = std::min(unwatch_start, uint64_t(destination.address));
        unwatch_end = std::max(unwatch_end, destination_end);
      }
      // The first access since it was resolved to, or a piece whose data the
      // last resolve hasn't brought in yet: copy it back now (the copy fills
      // every piece still watched).
      const bool first_access = !destination.cpu_reads;
      const bool needs_data = first_access || !destination.current;
      destination.cpu_reads = true;
      if (needs_data) {
        bool pending = false;
        for (const ResolveFetch& fetch : resolve_fetches_) {
          pending |= destination.fetch_serial && fetch.serial == destination.fetch_serial;
        }
        if (can_wait && !pending) {
          // readback_resolve_full_deferred: the copy recorded at the last
          // resolve has what this access needs, unless it touched a piece
          // that copy left out; then a new copy of all of it replaces it.
          const bool deferred =
              destination.deferred_pending && (destination.deferred_all || !new_pieces);
          if (!deferred) {
            destination.deferred_pending = false;
          }
          destination.fetch_serial = resolve_fetch_next_serial_++;
          ResolveFetch& fetch = resolve_fetches_.emplace_back();
          fetch.address = destination.address;
          fetch.length = destination.length;
          fetch.buffer_key = destination.buffer_key;
          fetch.pixel_size_log2 = destination.pixel_size_log2;
          fetch.scaled = destination.scaled;
          fetch.serial = destination.fetch_serial;
          fetch.in_progress = false;
          fetch.cancelled = false;
          fetch.deferred = deferred;
        } else if (!can_wait && REXCVAR_GET(readback_resolve_log)) {
          REXGPU_INFO(
              "Resolve readback: {:08X} accessed where it can't wait for its copy (the GPU "
              "thread); this access sees the older contents",
              destination.address);
        }
      }
      // Also wait for a copy another thread asked for and is waiting for.
      if (can_wait && destination.fetch_serial && wait_count < rex::countof(wait_serials)) {
        for (const ResolveFetch& fetch : resolve_fetches_) {
          if (fetch.serial == destination.fetch_serial) {
            wait_serials[wait_count++] = destination.fetch_serial;
            break;
          }
        }
      }
    }
  }

  if (wait_count) {
    resolve_fetch_requested_.store(true, std::memory_order_release);
    // Wake the command processor thread wherever it sleeps: idle, or in a
    // WAIT_REG_MEM (which only rechecks its value if woken early).
    write_ptr_index_event_->Set();
    vblank_event_->Set();
    const auto wait_start = std::chrono::steady_clock::now();
    bool timed_out = false;
    // The command processor thread may need the global critical region
    // before it gets to the copy.
    global_lock.unlock();
    {
      std::unique_lock<std::mutex> fetch_lock(resolve_fetch_mutex_);
      auto waiting = [&]() {
        for (const ResolveFetch& fetch : resolve_fetches_) {
          for (size_t i = 0; i < wait_count; ++i) {
            if (fetch.serial == wait_serials[i]) {
              return true;
            }
          }
        }
        return false;
      };
      const auto wait_limit =
          std::chrono::milliseconds(REXCVAR_GET(readback_resolve_cpu_wait_limit_ms));
      if (!resolve_fetch_cv_.wait_for(fetch_lock, wait_limit, [&]() { return !waiting(); })) {
        // Go ahead with the old contents: a queued copy is dropped, one in
        // progress won't be written to guest memory.
        timed_out = true;
        for (auto it = resolve_fetches_.begin(); it != resolve_fetches_.end();) {
          bool mine = false;
          for (size_t i = 0; i < wait_count; ++i) {
            mine |= it->serial == wait_serials[i];
          }
          if (mine && !it->in_progress) {
            it = resolve_fetches_.erase(it);
            continue;
          }
          if (mine) {
            it->cancelled = true;
          }
          ++it;
        }
      }
    }
    global_lock.lock();
    if (timed_out) {
      REXGPU_WARN(
          "Resolve readback: the CPU accessed {:08X} before it was copied back, and the copy "
          "took over {} ms (readback_resolve_cpu_wait_limit_ms); it sees the older contents",
          physical_address_start, REXCVAR_GET(readback_resolve_cpu_wait_limit_ms));
    } else if (REXCVAR_GET(readback_resolve_log)) {
      REXGPU_INFO("Resolve readback: the CPU's access to {:08X} waited {} ms for its copy",
                  physical_address_start,
                  std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - wait_start)
                      .count());
    }
  }

  resolve_read_callbacks_running_.fetch_sub(1, std::memory_order_acq_rel);
  return {uint32_t(unwatch_start), uint32_t(unwatch_end - unwatch_start)};
}

void CommandProcessor::ProcessResolveFetchesNow() {
  resolve_fetch_requested_.store(false, std::memory_order_relaxed);
  resolve_fetch_batch_.clear();
  resolve_fetch_deferred_batch_.clear();
  {
    std::lock_guard<std::mutex> fetch_lock(resolve_fetch_mutex_);
    for (ResolveFetch& fetch : resolve_fetches_) {
      if (!fetch.in_progress && !fetch.cancelled) {
        fetch.in_progress = true;
        (fetch.deferred ? resolve_fetch_deferred_batch_ : resolve_fetch_batch_).push_back(fetch);
      }
    }
  }
  if (resolve_fetch_batch_.empty() && resolve_fetch_deferred_batch_.empty()) {
    return;
  }

  // Deferred copies (readback_resolve_full_deferred) were recorded at their
  // resolves: only waited for. One without its copy any more is copied back
  // the usual way.
  if (!resolve_fetch_deferred_batch_.empty()) {
    CompleteDeferredReadbacks(resolve_fetch_deferred_batch_.data(),
                              resolve_fetch_deferred_batch_.size(),
                              resolve_fetch_deferred_data_);
    size_t kept = 0;
    for (size_t i = 0; i < resolve_fetch_deferred_batch_.size(); ++i) {
      if (i < resolve_fetch_deferred_data_.size() && resolve_fetch_deferred_data_[i]) {
        resolve_fetch_deferred_batch_[kept] = resolve_fetch_deferred_batch_[i];
        resolve_fetch_deferred_data_[kept] = resolve_fetch_deferred_data_[i];
        ++kept;
      } else {
        ResolveFetch fetch = resolve_fetch_deferred_batch_[i];
        fetch.deferred = false;
        resolve_fetch_batch_.push_back(fetch);
      }
    }
    resolve_fetch_deferred_batch_.resize(kept);
    resolve_fetch_deferred_data_.resize(kept);
  }

  // Waits for the host GPU.
  resolve_fetch_data_.clear();
  if (!resolve_fetch_batch_.empty()) {
    ReadBackResolvesNow(resolve_fetch_batch_.data(), resolve_fetch_batch_.size(),
                        resolve_fetch_data_);
  }

  {
    // The global critical region guards the read watch state the copy checks.
    auto global_lock = rex::thread::global_critical_region::AcquireDirect();
    std::lock_guard<std::mutex> fetch_lock(resolve_fetch_mutex_);
    auto finish = [&](const ResolveFetch& done, const uint8_t* data) {
      auto it = std::find_if(resolve_fetches_.begin(), resolve_fetches_.end(),
                             [&](const ResolveFetch& fetch) { return fetch.serial == done.serial; });
      if (it == resolve_fetches_.end()) {
        return;
      }
      if (!it->cancelled && data) {
        for (ResolveDestination& destination : resolve_destinations_) {
          if (destination.address != done.address || destination.length != done.length) {
            continue;
          }
          if (done.deferred) {
            CopyDeferredReadbackToGuest(destination, done, data);
          } else {
            CopyResolveFetchToGuest(done, data);
            // Every piece still watched now has the last resolve's data.
            destination.current = true;
            destination.deferred_pending = false;
          }
        }
      }
      resolve_fetches_.erase(it);
    };
    for (size_t i = 0; i < resolve_fetch_deferred_batch_.size(); ++i) {
      finish(resolve_fetch_deferred_batch_[i], resolve_fetch_deferred_data_[i]);
    }
    for (size_t i = 0; i < resolve_fetch_batch_.size(); ++i) {
      finish(resolve_fetch_batch_[i],
             i < resolve_fetch_data_.size() ? resolve_fetch_data_[i] : nullptr);
    }
  }
  resolve_fetch_cv_.notify_all();
}

void CommandProcessor::CopyResolveFetchToGuest(const ResolveFetch& fetch, const uint8_t* data) {
  // 4 KB is the smallest guest page; a host page is never smaller.
  constexpr uint32_t kChunk = 4096;
  const uint64_t end = uint64_t(fetch.address) + fetch.length;
  uint64_t run_start = UINT64_MAX;
  uint64_t copied = 0;
  auto copy_run = [&](uint64_t run_end) {
    if (run_start != UINT64_MAX && run_end > run_start) {
      std::memcpy(memory_->TranslatePhysical(uint32_t(run_start)),
                  data + (run_start - fetch.address), size_t(run_end - run_start));
      copied += run_end - run_start;
    }
    run_start = UINT64_MAX;
  };
  for (uint64_t chunk = fetch.address & ~uint64_t(kChunk - 1); chunk < end; chunk += kChunk) {
    const uint64_t part_start = std::max(chunk, uint64_t(fetch.address));
    if (memory::IsPhysicalMemoryReadWatched(*memory_, uint32_t(chunk))) {
      if (run_start == UINT64_MAX) {
        run_start = part_start;
      }
    } else {
      copy_run(part_start);
    }
  }
  copy_run(end);
  if (REXCVAR_GET(readback_resolve_log)) {
    REXGPU_INFO("Resolve readback: copied back {:08X} ({} of {} bytes) for the CPU's access",
                fetch.address, copied, fetch.length);
  }
}

void CommandProcessor::CopyDeferredReadbackToGuest(ResolveDestination& destination,
                                                   const ResolveFetch& fetch,
                                                   const uint8_t* data) {
  if (!destination.deferred_pending) {
    // A later resolve brought its data in already.
    return;
  }
  destination.deferred_pending = false;
  if (destination.deferred_all) {
    CopyResolveFetchToGuest(fetch, data);
    destination.current = true;
    return;
  }
  // Only the pieces the copy holds; the ones the guest hasn't touched stay
  // watched and stale (touching one makes a new copy of all of it).
  constexpr uint32_t kChunk = uint32_t(1) << kResolveChunkShift;
  uint64_t copied = 0;
  for (const auto& [offset, piece_length] : destination.deferred_pieces) {
    const uint64_t start = uint64_t(fetch.address) + offset;
    const uint64_t end = start + piece_length;
    for (uint64_t part = start; part < end;) {
      const uint64_t part_end = std::min(end, (part & ~uint64_t(kChunk - 1)) + kChunk);
      // Pages written or freed since the resolve aren't watched any more:
      // they keep what was put there.
      if (memory::IsPhysicalMemoryReadWatched(*memory_, uint32_t(part))) {
        std::memcpy(memory_->TranslatePhysical(uint32_t(part)), data + (part - fetch.address),
                    size_t(part_end - part));
        copied += part_end - part;
      }
      part = part_end;
    }
    UnwatchResolveRangeQuietly(uint32_t(start), piece_length);
  }
  if (REXCVAR_GET(readback_resolve_log)) {
    REXGPU_INFO("Resolve readback: brought in {:08X} ({} bytes) at the CPU's access (deferred)",
                fetch.address, copied);
  }
}

void CommandProcessor::DropDeferredReadback(ResolveDestination& destination) {
  if (!destination.deferred_pending) {
    return;
  }
  // Its pieces stay watched: the copy of the resolve being made replaces it
  // and watches them again, or else the guest's next access fetches that one.
  // Unwatching them here would let the guest read older contents meanwhile.
  destination.deferred_pending = false;
  destination.current = false;
}

void CommandProcessor::UnwatchResolveRangeQuietly(uint32_t physical_address, uint32_t length) {
  resolve_unwatching_quietly_ = true;
  memory::DisablePhysicalMemoryReadWatch(*memory_, physical_address, length);
  resolve_unwatching_quietly_ = false;
}

bool CommandProcessor::DeferResolveReadback(
    uint32_t physical_address, uint32_t length, bool all,
    const std::vector<std::pair<uint32_t, uint32_t>>& pieces) {
  if (!REXCVAR_GET(readback_resolve_full_deferred) ||
      !REXCVAR_GET(readback_resolve_cpu_reads_only) || !resolve_read_callback_handle_ ||
      !CanReadBackResolvesNow() || !CanDeferResolveReadbacks()) {
    return false;
  }
  physical_address &= 0x1FFFFFFF;
  auto global_lock = rex::thread::global_critical_region::AcquireDirect();
  for (ResolveDestination& destination : resolve_destinations_) {
    if (destination.address != physical_address || destination.length != length) {
      continue;
    }
    // Only one the guest reads is copied back at all (ShouldReadbackResolve).
    if (!destination.cpu_reads) {
      return false;
    }
    destination.deferred_pending = true;
    destination.deferred_all = all;
    destination.current = false;
    if (all) {
      destination.deferred_pieces.clear();
      memory::EnablePhysicalMemoryReadWatch(*memory_, physical_address, length);
    } else {
      destination.deferred_pieces.assign(pieces.begin(), pieces.end());
      for (const auto& [offset, piece_length] : pieces) {
        memory::EnablePhysicalMemoryReadWatch(*memory_, physical_address + offset, piece_length);
      }
    }
    return true;
  }
  return false;
}

bool CommandProcessor::MarkResolveChunksRead(ResolveDestination& destination,
                                             uint32_t physical_address, uint32_t length) {
  const uint64_t destination_end = uint64_t(destination.address) + destination.length;
  const uint64_t first = std::max(uint64_t(physical_address), uint64_t(destination.address));
  const uint64_t end = std::min(uint64_t(physical_address) + length, destination_end);
  if (first >= end) {
    return false;
  }
  const uint32_t base_chunk = destination.address >> kResolveChunkShift;
  const uint32_t chunk_count =
      uint32_t(((destination_end - 1) >> kResolveChunkShift) - base_chunk + 1);
  destination.read_chunks.resize((chunk_count + 63) / 64);
  bool any_new = false;
  for (uint64_t chunk = first >> kResolveChunkShift; chunk <= (end - 1) >> kResolveChunkShift;
       ++chunk) {
    const uint32_t index = uint32_t(chunk) - base_chunk;
    uint64_t& bits = destination.read_chunks[index >> 6];
    const uint64_t bit = uint64_t(1) << (index & 63);
    if (!(bits & bit)) {
      bits |= bit;
      ++destination.read_chunk_count;
      any_new = true;
    }
  }
  return any_new;
}

void CommandProcessor::WatchUnreadResolveChunks(const ResolveDestination& destination) {
  const uint64_t destination_end = uint64_t(destination.address) + destination.length;
  const uint32_t base_chunk = destination.address >> kResolveChunkShift;
  const uint32_t chunk_count =
      uint32_t(((destination_end - 1) >> kResolveChunkShift) - base_chunk + 1);
  uint32_t run_first = UINT32_MAX;
  auto watch_run = [&](uint32_t run_end) {
    if (run_first == UINT32_MAX) {
      return;
    }
    const uint64_t start = std::max(uint64_t(base_chunk + run_first) << kResolveChunkShift,
                                    uint64_t(destination.address));
    const uint64_t end =
        std::min(uint64_t(base_chunk + run_end) << kResolveChunkShift, destination_end);
    if (end > start) {
      memory::EnablePhysicalMemoryReadWatch(*memory_, uint32_t(start), uint32_t(end - start));
    }
    run_first = UINT32_MAX;
  };
  for (uint32_t i = 0; i < chunk_count; ++i) {
    const bool read = (i >> 6) < destination.read_chunks.size() &&
                      (destination.read_chunks[i >> 6] & (uint64_t(1) << (i & 63)));
    if (read) {
      watch_run(i);
    } else if (run_first == UINT32_MAX) {
      run_first = i;
    }
  }
  watch_run(chunk_count);
}

bool CommandProcessor::GetResolveCopyPieces(uint32_t physical_address, uint32_t length,
                                            std::vector<std::pair<uint32_t, uint32_t>>& pieces) {
  pieces.clear();
  const uint32_t address = physical_address & 0x1FFFFFFF;
  auto global_lock = rex::thread::global_critical_region::AcquireDirect();
  for (ResolveDestination& destination : resolve_destinations_) {
    if (destination.address != address || destination.length != length) {
      continue;
    }
    // A deferred copy the guest never asked for: this resolve's replaces it.
    DropDeferredReadback(destination);
    if (!destination.cpu_reads || destination.whole) {
      destination.current = true;
      return true;
    }
    const uint64_t destination_end = uint64_t(address) + length;
    const uint32_t base_chunk = address >> kResolveChunkShift;
    const uint32_t chunk_count =
        uint32_t(((destination_end - 1) >> kResolveChunkShift) - base_chunk + 1);
    for (uint32_t i = 0; i < chunk_count; ++i) {
      if ((i >> 6) >= destination.read_chunks.size() ||
          !(destination.read_chunks[i >> 6] & (uint64_t(1) << (i & 63)))) {
        continue;
      }
      const uint64_t start =
          std::max(uint64_t(base_chunk + i) << kResolveChunkShift, uint64_t(address));
      const uint64_t end =
          std::min(uint64_t(base_chunk + i + 1) << kResolveChunkShift, destination_end);
      const uint32_t offset = uint32_t(start - address);
      if (!pieces.empty() && pieces.back().first + pieces.back().second == offset) {
        pieces.back().second += uint32_t(end - start);
      } else {
        pieces.emplace_back(offset, uint32_t(end - start));
      }
    }
    return false;
  }
  return true;
}

uint64_t CommandProcessor::CopyResolvePiecesToGuest(
    uint32_t physical_address, uint32_t length, const uint8_t* data, bool all,
    const std::vector<std::pair<uint32_t, uint32_t>>& pieces) {
  uint8_t* guest = memory_->TranslatePhysical(physical_address);
  if (!guest || !length) {
    return 0;
  }
  if (all) {
    std::memcpy(guest, data, length);
    return length;
  }
  uint64_t copied = 0;
  for (const auto& [offset, piece_length] : pieces) {
    std::memcpy(guest + offset, data + offset, piece_length);
    copied += piece_length;
  }
  return copied;
}

uint64_t CommandProcessor::CopyResolveToGuest(uint32_t physical_address, uint32_t length,
                                              const uint8_t* data) {
  // The pieces are worked out under the lock that guards the destinations,
  // and copied outside it (all of it may be megabytes).
  const bool all = GetResolveCopyPieces(physical_address, length, resolve_copy_runs_);
  return CopyResolvePiecesToGuest(physical_address, length, data, all, resolve_copy_runs_);
}

void CommandProcessor::ReturnFromWait() {}

uint32_t CommandProcessor::ExecutePrimaryBuffer(uint32_t read_index, uint32_t write_index) {
  SCOPE_profile_cpu_f("gpu");

  // Execute commands!
  memory::RingBuffer reader(memory_->TranslatePhysical(primary_buffer_ptr_), primary_buffer_size_);
  reader.set_read_offset(read_index * sizeof(uint32_t));
  reader.set_write_offset(write_index * sizeof(uint32_t));
  plain_register_ranges_ = REXCVAR_GET(gpu_plain_register_ranges);

  // The guest polls the read pointer write-back to see how much ring space it
  // has, and hardware advances it as the ring drains. Publishing only once the
  // burst ends leaves the guest waiting on work we have already done, so
  // republish every RB_BLKSZ dwords on the way through. A zero stride means
  // the guest never armed the write-back.
  const uint32_t writeback_stride = read_ptr_update_freq_ * uint32_t(sizeof(uint32_t));
  auto remaining = reader.read_count();
  auto remaining_at_writeback = remaining;
  // The guest wrote what these commands read before handing them over.
  OnGuestMemorySyncPoint();
  do {
    ProcessResolveFetches();
    if (!ExecutePacket(&reader)) {
      // This probably should be fatal - but we're going to continue anyways.
      REXGPU_ERROR("**** PRIMARY RINGBUFFER: Failed to execute packet.");
      assert_always();
      break;
    }
    remaining = reader.read_count();
    // remaining only grows back if a malformed packet ran the read offset past
    // the end of the burst, and then there is nothing honest to publish.
    if (writeback_stride && remaining <= remaining_at_writeback &&
        remaining_at_writeback - remaining >= writeback_stride) {
      // Re-read the target, the guest can re-point or disable the write-back
      // from its own thread while we are draining.
      uint32_t writeback_ptr = read_ptr_writeback_ptr_;
      if (writeback_ptr) {
        // Publishing the read pointer hands that ring space back, so it has to
        // land after our reads of it.
        std::atomic_thread_fence(std::memory_order_release);
        memory_->TranslatePhysical<rex::be<uint32_t>*>(writeback_ptr)
            ->store(uint32_t(reader.read_offset() / sizeof(uint32_t)), std::memory_order_release);
      }
      remaining_at_writeback = remaining;
    }
  } while (remaining);

  OnPrimaryBufferEnd();

  return write_index;
}

void CommandProcessor::ExecuteIndirectBuffer(uint32_t ptr, uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  uint8_t* const data = memory_->TranslatePhysical(ptr);

  // gpu_indirect_buffer_survey: its contents against its last run here, and
  // the time in it (doc 21 Q11).
  const bool survey = frame_stats_enabled_ && REXCVAR_GET(gpu_indirect_buffer_survey);
  IndirectBufferSurvey::Kind survey_kind = IndirectBufferSurvey::kNew;
  uint64_t survey_start_tick = 0;
  uint64_t survey_busy_start = 0;
  if (survey) {
    const uint64_t hash_start_tick = rex::chrono::Clock::QueryHostTickCount();
    survey_kind = indirect_buffer_survey_.Classify(
        ptr, count, XXH3_64bits(data, size_t(count) * sizeof(uint32_t)));
    survey_start_tick = rex::chrono::Clock::QueryHostTickCount();
    indirect_buffer_survey_.AddHashTicks(survey_start_tick - hash_start_tick);
    survey_busy_start = frame_stats_busy_ticks_total_;
  }

  // Execute commands!
  memory::RingBuffer reader(data, count * sizeof(uint32_t));
  reader.set_write_offset(count * sizeof(uint32_t));
  do {
    ProcessResolveFetches();
    if (!ExecutePacket(&reader)) {
      // Return up a level if we encounter a bad packet.
      REXGPU_ERROR("**** INDIRECT RINGBUFFER: Failed to execute packet.");
      assert_always();
      break;
    }
  } while (reader.read_count());

  if (survey) {
    const uint64_t ticks = rex::chrono::Clock::QueryHostTickCount() - survey_start_tick;
    const uint64_t busy = frame_stats_busy_ticks_total_ - survey_busy_start;
    indirect_buffer_survey_.Add(survey_kind, count, ticks, ticks - std::min(busy, ticks));
  }
}

void CommandProcessor::ExecutePacket(const void* data, uint32_t count) {
  // The ring buffer only reads, but takes a non-const pointer.
  memory::RingBuffer reader(const_cast<uint8_t*>(static_cast<const uint8_t*>(data)),
                            count * sizeof(uint32_t));
  reader.set_write_offset(count * sizeof(uint32_t));
  do {
    if (!ExecutePacket(&reader)) {
      REXGPU_ERROR("**** ExecutePacket: Failed to execute packet.");
      assert_always();
      break;
    }
  } while (reader.read_count());
}

void CommandProcessor::RequestFrameTrace(const std::filesystem::path& root_path) {
  // Claimed first, so two requests can't both write the path.
  TraceState expected = TraceState::kDisabled;
  if (!trace_state_.compare_exchange_strong(expected, TraceState::kClaimed,
                                            std::memory_order_acquire)) {
    REXGPU_WARN("GPU trace: a trace is already being recorded");
    return;
  }
  trace_frame_path_ = root_path;
  trace_state_.store(TraceState::kRequested, std::memory_order_release);
}

void CommandProcessor::RestoreRegisters(uint32_t first_register, const uint32_t* values,
                                        uint32_t count) {
  if (first_register >= RegisterFile::kRegisterCount) {
    return;
  }
  count = std::min(count, uint32_t(RegisterFile::kRegisterCount) - first_register);
  // Copied, not written: the side effects of the writes already happened when
  // the trace was recorded, and a fresh command processor considers everything
  // derived from the registers out of date anyway.
  std::memcpy(register_file_->values + first_register, values, sizeof(uint32_t) * count);
}

void CommandProcessor::RestoreGammaRamp(const reg::DC_LUT_30_COLOR* table_256_entry,
                                        const reg::DC_LUT_PWL_DATA* pwl_rgb,
                                        uint32_t rw_component) {
  std::memcpy(gamma_ramp_256_entry_table_, table_256_entry, sizeof(gamma_ramp_256_entry_table_));
  std::memcpy(gamma_ramp_pwl_rgb_, pwl_rgb, sizeof(gamma_ramp_pwl_rgb_));
  gamma_ramp_rw_component_ = rw_component;
  display_gamma_ramp_256_entry_table_stale_ = true;
  display_gamma_ramp_pwl_stale_ = true;
  OnGammaRamp256EntryTableValueWritten();
  OnGammaRampPWLValueWritten();
}

void CommandProcessor::RestoreShader(xenos::ShaderType shader_type,
                                     const uint32_t* ucode_big_endian, uint32_t dword_count) {
  Shader* shader = LoadShader(shader_type, 0, ucode_big_endian, dword_count);
  if (shader_type == xenos::ShaderType::kVertex) {
    active_vertex_shader_ = shader;
  } else if (shader_type == xenos::ShaderType::kPixel) {
    active_pixel_shader_ = shader;
  }
}

void CommandProcessor::InitializeTrace() {
  trace_writer_.WriteRegisters(0, register_file_->values, RegisterFile::kRegisterCount);
  trace_writer_.WriteGammaRamp(gamma_ramp_256_entry_table_, &gamma_ramp_pwl_rgb_[0][0],
                               gamma_ramp_rw_component_);
  // A frame may draw with the shaders a previous one loaded.
  if (active_vertex_shader_) {
    trace_writer_.WriteShader(uint32_t(xenos::ShaderType::kVertex),
                              active_vertex_shader_->ucode_dwords(),
                              uint32_t(active_vertex_shader_->ucode_dword_count()));
  }
  if (active_pixel_shader_) {
    trace_writer_.WriteShader(uint32_t(xenos::ShaderType::kPixel),
                              active_pixel_shader_->ucode_dwords(),
                              uint32_t(active_pixel_shader_->ucode_dword_count()));
  }
}

void CommandProcessor::OnTraceSwap() {
  if (trace_writer_.is_open()) {
    trace_writer_.WriteSwap();
    trace_writer_.Close();
    trace_state_.store(TraceState::kDisabled, std::memory_order_release);
    return;
  }
  // A trace starts at the beginning of a frame. Acquire: the request thread
  // wrote trace_frame_path_ before kRequested; while it is still kClaimed, wait
  // for the next swap.
  if (trace_state_.load(std::memory_order_acquire) != TraceState::kRequested) {
    return;
  }
  const uint32_t title_id =
      kernel_state_ && kernel_state_->GetExecutableModule() ? kernel_state_->title_id() : 0;
  auto path = trace_frame_path_ / fmt::format("{:08X}_{}.{}", title_id, counter_, kTraceExtension);
  if (!trace_writer_.Open(path, title_id)) {
    trace_state_.store(TraceState::kDisabled, std::memory_order_release);
    return;
  }
  trace_state_.store(TraceState::kRecording, std::memory_order_release);
  InitializeTrace();
}

namespace {
// Out of line, so the packet function below needs no stack frame for the log
// call.
#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline) void WarnUninitializedPacket() {
#else
__attribute__((noinline, cold)) void WarnUninitializedPacket() {
#endif
  REXGPU_WARN("GPU packet is CDCDCDCD - probably read uninitialized memory!");
}
}  // namespace

bool CommandProcessor::DispatchPacketSurveyed(memory::RingBuffer* reader, uint32_t packet) {
  const uint32_t type = packet >> 30;
  const uint32_t opcode = (packet >> 8) & 0x7F;
  auto dispatch = [&]() {
    switch (type) {
      case 0x03:
        return ExecutePacketType3(reader, packet);
      case 0x00:
        return ExecutePacketType0(reader, packet);
      default:
        return ExecutePacketType1(reader, packet);
    }
  };
  // An indirect buffer isn't counted itself: the packets it runs are.
  if (type == 0x03 && (opcode == PM4_INDIRECT_BUFFER || opcode == PM4_INDIRECT_BUFFER_PFD)) {
    return dispatch();
  }
  const uint32_t dwords = type == 0x01 ? 2 : ((packet >> 16) & 0x3FFF) + 1;
  const uint64_t busy_start = frame_stats_busy_ticks_total_;
  const uint64_t start = rex::chrono::Clock::QueryHostTickCount();
  const bool result = dispatch();
  const uint64_t ticks = rex::chrono::Clock::QueryHostTickCount() - start;
  const uint64_t busy = frame_stats_busy_ticks_total_ - busy_start;
  pm4_survey_.Add(type == 0x03   ? opcode
                  : type == 0x00 ? Pm4PacketSurvey::kType0
                                 : Pm4PacketSurvey::kType1,
                  dwords, ticks - std::min(busy, ticks));
  return result;
}

inline bool CommandProcessor::DispatchPacket(memory::RingBuffer* reader, uint32_t packet) {
  if (pm4_survey_active_) [[unlikely]] {
    return DispatchPacketSurveyed(reader, packet);
  }
  switch (packet >> 30) {
    case 0x03:
      return ExecutePacketType3(reader, packet);
    case 0x00:
      return ExecutePacketType0(reader, packet);
    default:
      return ExecutePacketType1(reader, packet);
  }
}

bool CommandProcessor::ExecutePacketTraced(memory::RingBuffer* reader, uint32_t packet) {
  const uint32_t packet_type = packet >> 30;
  const uint32_t data_dwords = packet_type == 0x01 ? 2 : ((packet >> 16) & 0x3FFF) + 1;
  // An indirect buffer isn't recorded itself: the packets it runs are.
  const uint32_t opcode = (packet >> 8) & 0x7F;
  const bool indirect =
      packet_type == 0x03 && (opcode == PM4_INDIRECT_BUFFER || opcode == PM4_INDIRECT_BUFFER_PFD);
  const bool recording = trace_writer_.is_open() && !indirect &&
                         reader->read_count() >= data_dwords * sizeof(uint32_t);
  if (recording) {
    trace_packet_.resize(1 + data_dwords);
    trace_packet_[0] = rex::byte_swap(packet);
    memory::RingBuffer peek = *reader;
    for (uint32_t i = 1; i <= data_dwords; ++i) {
      trace_packet_[i] = rex::byte_swap(peek.ReadAndSwap<uint32_t>());
    }
    trace_writer_.WritePacketStart(trace_packet_.data(), 1 + data_dwords);
  }
  const bool result = DispatchPacket(reader, packet);
  if (recording) {
    trace_writer_.WritePacketEnd();
  }
  if (trace_swap_executed_) {
    trace_swap_executed_ = false;
    OnTraceSwap();
  }
  return result;
}

bool CommandProcessor::ExecutePacket(memory::RingBuffer* reader) {
  uint32_t packet = reader->ReadAndSwap<uint32_t>();
  // Zero words and type-2 packets do nothing. The D3D library pads its command
  // buffers with type-2 packets (millions a second in some titles): skip a
  // whole run of them here instead of returning to the caller's loop for each.
  while (packet == 0 || (packet >> 30) == 0x02) {
    if (!reader->read_count()) {
      return true;
    }
    packet = reader->ReadAndSwap<uint32_t>();
  }

  if (packet == 0xCDCDCDCD) [[unlikely]] {
    WarnUninitializedPacket();
  }

  if (trace_state_.load(std::memory_order_relaxed) != TraceState::kDisabled) [[unlikely]] {
    return ExecutePacketTraced(reader, packet);
  }
  return DispatchPacket(reader, packet);
}

bool CommandProcessor::ExecutePacketType0(memory::RingBuffer* reader, uint32_t packet) {
  // Type-0 packet.
  // Write count registers in sequence to the registers starting at
  // (base_index << 2).

  uint32_t count = ((packet >> 16) & 0x3FFF) + 1;
  if (reader->read_count() < count * sizeof(uint32_t)) {
    REXGPU_ERROR("ExecutePacketType0 overflow (read count {:08X}, packet count {:08X})",
                 reader->read_count(), count * sizeof(uint32_t));
    return false;
  }

  uint32_t base_index = (packet & 0x7FFF);
  uint32_t write_one_reg = (packet >> 15) & 0x1;
  if (!write_one_reg) {
    // Render state the backend only stores, straight from the ring.
    if (plain_register_ranges_ && WritePlainRangeFromRing(reader, base_index, count)) {
      return true;
    }
    // Consecutive registers: as a range, so the backend can take the constant
    // blocks (most of these packets) in one go rather than one virtual
    // WriteRegister call per register.
    WriteRegisterRangeFromRing(reader, base_index, count);
    return true;
  }
  // Every word to one register that is only stored (the last one stays),
  // without a virtual call for each.
  if (plain_register_ranges_ && plain_registers.IsPlain(base_index)) {
    volatile uint32_t& value = const_cast<volatile uint32_t&>(register_file_->values[base_index]);
    for (uint32_t m = 0; m < count; m++) {
      value = reader->ReadAndSwap<uint32_t>();
    }
    return true;
  }
  for (uint32_t m = 0; m < count; m++) {
    uint32_t reg_data = reader->ReadAndSwap<uint32_t>();
    WriteRegister(base_index, reg_data);
  }

  return true;
}

bool CommandProcessor::ExecutePacketType1(memory::RingBuffer* reader, uint32_t packet) {
  // Type-1 packet.
  // Contains two registers of data. Type-0 should be more common.
  uint32_t reg_index_1 = packet & 0x7FF;
  uint32_t reg_index_2 = (packet >> 11) & 0x7FF;
  uint32_t reg_data_1 = reader->ReadAndSwap<uint32_t>();
  uint32_t reg_data_2 = reader->ReadAndSwap<uint32_t>();
  WriteRegister(reg_index_1, reg_data_1);
  WriteRegister(reg_index_2, reg_data_2);
  return true;
}

bool CommandProcessor::ExecutePacketType2(memory::RingBuffer* reader, uint32_t packet) {
  // Type-2 packet.
  // No-op. Do nothing.
  return true;
}

bool CommandProcessor::ExecutePacketType3(memory::RingBuffer* reader, uint32_t packet) {
  // Type-3 packet.
  uint32_t opcode = (packet >> 8) & 0x7F;
  uint32_t count = ((packet >> 16) & 0x3FFF) + 1;
  auto data_start_offset = reader->read_offset();

  if (reader->read_count() < count * sizeof(uint32_t)) {
    REXGPU_ERROR("ExecutePacketType3 overflow (read count {:08X}, packet count {:08X})",
                 reader->read_count(), count * sizeof(uint32_t));
    return false;
  }

  // & 1 == predicate - when set, we do bin check to see if we should execute
  // the packet. Only type 3 packets are affected.
  // We also skip predicated swaps, as they are never valid (probably?).
  current_packet_predicated_ = (packet & 1) != 0;
  // The draw batch owns an inner predicate; its outer wrapper must never
  // predicate the register writes. Let its validator reject a bad wrapper.
  if ((packet & 1) && opcode != draw::kOpcode) {
    bool any_pass = (bin_select_ & bin_mask_) != 0;
    if (!any_pass || opcode == PM4_XE_SWAP) {
      reader->AdvanceRead(count * sizeof(uint32_t));
      return true;
    }
  }

  bool result = false;
  switch (opcode) {
    case draw::kOpcode:
      result = ExecuteRegisterDraw(reader, packet, count);
      break;
    case title::kSceneOpcode:
      result = ExecuteTitleScene(reader, count);
      break;
    case PM4_ME_INIT:
      result = ExecutePacketType3_ME_INIT(reader, packet, count);
      break;
    case PM4_NOP:
      result = ExecutePacketType3_NOP(reader, packet, count);
      break;
    case PM4_INTERRUPT:
      result = ExecutePacketType3_INTERRUPT(reader, packet, count);
      break;
    case PM4_XE_SWAP:
      result = ExecutePacketType3_XE_SWAP(reader, packet, count);
      break;
    case PM4_INDIRECT_BUFFER:
    case PM4_INDIRECT_BUFFER_PFD:
      result = ExecutePacketType3_INDIRECT_BUFFER(reader, packet, count);
      break;
    case PM4_WAIT_REG_MEM:
      result = ExecutePacketType3_WAIT_REG_MEM(reader, packet, count);
      break;
    case PM4_REG_RMW:
      result = ExecutePacketType3_REG_RMW(reader, packet, count);
      break;
    case PM4_REG_TO_MEM:
      result = ExecutePacketType3_REG_TO_MEM(reader, packet, count);
      break;
    case PM4_MEM_WRITE:
      result = ExecutePacketType3_MEM_WRITE(reader, packet, count);
      break;
    case PM4_COND_WRITE:
      result = ExecutePacketType3_COND_WRITE(reader, packet, count);
      break;
    case PM4_EVENT_WRITE:
      result = ExecutePacketType3_EVENT_WRITE(reader, packet, count);
      break;
    case PM4_EVENT_WRITE_SHD:
    // Cache flush done event: the same initiator / address / value layout as
    // SHD, and it can carry a fence write.
    case PM4_EVENT_WRITE_CFL:
      result = ExecutePacketType3_EVENT_WRITE_SHD(reader, packet, count);
      break;
    case PM4_EVENT_WRITE_EXT:
      result = ExecutePacketType3_EVENT_WRITE_EXT(reader, packet, count);
      break;
    case PM4_EVENT_WRITE_ZPD:
      result = ExecutePacketType3_EVENT_WRITE_ZPD(reader, packet, count);
      break;
    case PM4_DRAW_INDX:
      result = ExecutePacketType3_DRAW_INDX(reader, packet, count);
      break;
    case PM4_DRAW_INDX_2:
      result = ExecutePacketType3_DRAW_INDX_2(reader, packet, count);
      break;
    case PM4_SET_CONSTANT:
      result = ExecutePacketType3_SET_CONSTANT(reader, packet, count);
      break;
    case PM4_SET_CONSTANT2:
      result = ExecutePacketType3_SET_CONSTANT2(reader, packet, count);
      break;
    case PM4_LOAD_ALU_CONSTANT:
      result = ExecutePacketType3_LOAD_ALU_CONSTANT(reader, packet, count);
      break;
    case PM4_SET_SHADER_CONSTANTS:
      result = ExecutePacketType3_SET_SHADER_CONSTANTS(reader, packet, count);
      break;
    case PM4_IM_LOAD:
      result = ExecutePacketType3_IM_LOAD(reader, packet, count);
      break;
    case PM4_IM_LOAD_IMMEDIATE:
      result = ExecutePacketType3_IM_LOAD_IMMEDIATE(reader, packet, count);
      break;
    case PM4_INVALIDATE_STATE:
      result = ExecutePacketType3_INVALIDATE_STATE(reader, packet, count);
      break;
    case PM4_VIZ_QUERY:
      result = ExecutePacketType3_VIZ_QUERY(reader, packet, count);
      break;

    case PM4_SET_BIN_MASK_LO: {
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      bin_mask_ = (bin_mask_ & 0xFFFFFFFF00000000ull) | value;
      result = true;
    } break;
    case PM4_SET_BIN_MASK_HI: {
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      bin_mask_ = (bin_mask_ & 0xFFFFFFFFull) | (static_cast<uint64_t>(value) << 32);
      result = true;
    } break;
    case PM4_SET_BIN_SELECT_LO: {
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      bin_select_ = (bin_select_ & 0xFFFFFFFF00000000ull) | value;
      result = true;
    } break;
    case PM4_SET_BIN_SELECT_HI: {
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      bin_select_ = (bin_select_ & 0xFFFFFFFFull) | (static_cast<uint64_t>(value) << 32);
      result = true;
    } break;
    case PM4_SET_BIN_MASK: {
      assert_true(count == 2);
      uint64_t val_hi = reader->ReadAndSwap<uint32_t>();
      uint64_t val_lo = reader->ReadAndSwap<uint32_t>();
      bin_mask_ = (val_hi << 32) | val_lo;
      result = true;
    } break;
    case PM4_SET_BIN_SELECT: {
      assert_true(count == 2);
      uint64_t val_hi = reader->ReadAndSwap<uint32_t>();
      uint64_t val_lo = reader->ReadAndSwap<uint32_t>();
      bin_select_ = (val_hi << 32) | val_lo;
      result = true;
    } break;
    case PM4_CONTEXT_UPDATE: {
      assert_true(count == 1);
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      REXGPU_INFO("GPU context update = {:08X}", value);
      assert_true(value == 0);
      result = true;
      break;
    }
    case PM4_WAIT_FOR_IDLE: {
      // This opcode is used by 5454084E while going / being ingame.
      assert_true(count == 1);
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      REXGPU_INFO("GPU wait for idle = {:08X}", value);
      result = true;
      break;
    }
    case PM4_WAIT_IB_PFD_COMPLETE: {
      // Waits for earlier INDIRECT_BUFFER_PFD base and size writes.
      // No wait is needed since we process indirect buffers synchronously.
      reader->AdvanceRead(count * sizeof(uint32_t));
      result = true;
      break;
    }

    default:
      REXGPU_INFO("Unimplemented GPU OPCODE: 0x{:02X}\t\tCOUNT: {}\n", opcode, count);
      assert_always();
      reader->AdvanceRead(count * sizeof(uint32_t));
      break;
  }

  switch (opcode) {
    case PM4_WAIT_REG_MEM:
    case PM4_REG_TO_MEM:
    case PM4_MEM_WRITE:
    case PM4_COND_WRITE:
    case PM4_EVENT_WRITE_SHD:
    case PM4_EVENT_WRITE_CFL:
    case PM4_EVENT_WRITE_EXT:
    case PM4_INTERRUPT:
      OnGuestMemorySyncPoint();
      break;
    default:
      break;
  }

  assert_true(reader->read_offset() ==
              (data_start_offset + (count * sizeof(uint32_t))) % reader->capacity());
  return result;
}

bool CommandProcessor::ExecutePacketType3_ME_INIT(memory::RingBuffer* reader, uint32_t packet,
                                                  uint32_t count) {
  // initialize CP's micro-engine
  me_bin_.clear();
  for (uint32_t i = 0; i < count; i++) {
    me_bin_.push_back(reader->ReadAndSwap<uint32_t>());
  }

  return true;
}

bool CommandProcessor::ExecutePacketType3_NOP(memory::RingBuffer* reader, uint32_t packet,
                                              uint32_t count) {
  // skip N 32-bit words to get to the next packet
  // No-op, ignore some data.
  reader->AdvanceRead(count * sizeof(uint32_t));
  return true;
}

bool CommandProcessor::ExecutePacketType3_INTERRUPT(memory::RingBuffer* reader, uint32_t packet,
                                                    uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  // generate interrupt from the command stream
  uint32_t cpu_mask = reader->ReadAndSwap<uint32_t>();
  for (int n = 0; n < 6; n++) {
    if (cpu_mask & (1 << n)) {
      if (graphics_system_) {
        graphics_system_->DispatchInterruptCallback(1, n);
      }
    }
  }
  return true;
}

void CommandProcessor::GammaRamp256EntryTableValueWritten() {
  display_gamma_ramp_256_entry_table_stale_ = true;
  OnGammaRamp256EntryTableValueWritten();
}

void CommandProcessor::GammaRampPWLValueWritten() {
  display_gamma_ramp_pwl_stale_ = true;
  OnGammaRampPWLValueWritten();
}

void CommandProcessor::UpdateDisplayOutputTransfer() {
  if (!g_display_output_transfer_changed.exchange(false, std::memory_order_acq_rel)) return;
  const bool bt1886 = REXCVAR_GET(display_output_transfer) == "bt1886";
  if (bt1886 == display_output_bt1886_) return;
  display_output_bt1886_ = bt1886;
  REXGPU_INFO("Display output: {}", bt1886 ? "BT.1886 (an HDTV's gamma 2.4) shown on an sRGB display"
                                           : "as the game made it");
  GammaRamp256EntryTableValueWritten();
  GammaRampPWLValueWritten();
}

const reg::DC_LUT_30_COLOR* CommandProcessor::gamma_ramp_256_entry_table() const {
  if (display_gamma_ramp_256_entry_table_stale_) {
    display_gamma_ramp_256_entry_table_stale_ = false;
    for (uint32_t i = 0; i < 256; ++i) {
      reg::DC_LUT_30_COLOR entry = gamma_ramp_256_entry_table_[i];
      if (display_output_bt1886_) {
        entry.color_10_red = display_transfer::Bt1886ToSrgb10(entry.color_10_red);
        entry.color_10_green = display_transfer::Bt1886ToSrgb10(entry.color_10_green);
        entry.color_10_blue = display_transfer::Bt1886ToSrgb10(entry.color_10_blue);
      }
      display_gamma_ramp_256_entry_table_[i] = entry;
    }
  }
  return display_gamma_ramp_256_entry_table_;
}

const reg::DC_LUT_PWL_DATA* CommandProcessor::gamma_ramp_pwl_rgb() const {
  if (display_gamma_ramp_pwl_stale_) {
    display_gamma_ramp_pwl_stale_ = false;
    if (!display_output_bt1886_) {
      std::memcpy(display_gamma_ramp_pwl_rgb_, gamma_ramp_pwl_rgb_, sizeof(gamma_ramp_pwl_rgb_));
    } else {
      for (uint32_t channel = 0; channel < 3; ++channel) {
        for (uint32_t i = 0; i < 128; ++i) {
          display_gamma_ramp_pwl_rgb_[i][channel] =
              display_transfer::Bt1886ToSrgbPwl(gamma_ramp_pwl_rgb_[i][channel]);
        }
      }
    }
  }
  return display_gamma_ramp_pwl_rgb_[0];
}

bool CommandProcessor::ExecutePacketType3_XE_SWAP(memory::RingBuffer* reader, uint32_t packet,
                                                  uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  {
    static uint64_t last_frame_tick = 0;
    uint64_t now = rex::chrono::Clock::QueryHostTickCount();
    if (last_frame_tick) {
      uint64_t freq = rex::chrono::Clock::QueryHostTickFrequency();
      int64_t dt_us = static_cast<int64_t>((now - last_frame_tick) * 1000000 / freq);
      PROFILE_FRAME_TIME_US(dt_us);
      PROFILE_FPS(freq / (now - last_frame_tick));
    }
    last_frame_tick = now;
  }
#endif
  rex::perf::Profiler::Flip();

  if (memory_->memory_watch_stats_enabled()) {
    memory_->AdvanceMemoryWatchStatsFrame();
  }
  SharedMemory* stats_shared_memory = GetSharedMemoryForStats();
  if (int32_t interval = REXCVAR_GET(frame_stats_interval); interval > 0) {
    frame_stats_enabled_ = true;
    rex::system::XThread::SetZeroDelayCounting(true);
    pm4_survey_active_ = REXCVAR_GET(gpu_pm4_survey);
    register_group_survey_active_ = REXCVAR_GET(gpu_register_group_survey);
    // The frame that ends here, then the census for the next one.
    if (tiled_draw_survey_active_) {
      tiled_draw_survey_.EndFrame();
    }
    tiled_draw_survey_active_ = REXCVAR_GET(gpu_tiled_draw_survey);
    if (stats_shared_memory) {
      stats_shared_memory->SetUploadStatsEnabled(true);
    }
    uint64_t now = rex::chrono::Clock::QueryHostTickCount();
    if (frame_stats_last_swap_tick_) {
      uint64_t freq = rex::chrono::Clock::QueryHostTickFrequency();
      frame_stats_.Add(double(now - frame_stats_last_swap_tick_) * 1000.0 / double(freq),
                       double(frame_stats_draw_ticks_) * 1000.0 / double(freq),
                       frame_stats_draws_,
                       double(frame_stats_copy_ticks_) * 1000.0 / double(freq),
                       frame_stats_copies_,
                       double(frame_stats_idle_ticks_) * 1000.0 / double(freq),
                       double(frame_stats_wait_reg_ticks_) * 1000.0 / double(freq));
      if (frame_stats_.window_seconds() >= double(interval)) {
        FrameStats::Summary summary = frame_stats_.Take();
        REXGPU_INFO("Frame pacing: {}", FrameStats::Format(summary));
        RendererFrameCounters renderer_counters;
        renderer_counters.frames = summary.frames;
        CollectRendererFrameCounters(renderer_counters);
        REXGPU_INFO("Renderer: {}", FrameStats::FormatRenderer(summary, renderer_counters));
        if (!frame_stats_wait_targets_.empty()) {
          // The three longest waits by target, per frame.
          std::vector<std::pair<uint64_t, WaitTarget>> targets(frame_stats_wait_targets_.begin(),
                                                               frame_stats_wait_targets_.end());
          std::sort(targets.begin(), targets.end(),
                    [](const auto& a, const auto& b) { return a.second.ticks > b.second.ticks; });
          static constexpr const char* kFunctions[] = {"never", "<", "<=", "==", "!=", ">=", ">", "always"};
          const double freq = double(rex::chrono::Clock::QueryHostTickFrequency());
          const double frames = double(std::max<uint64_t>(summary.frames, 1));
          std::string line;
          for (size_t i = 0; i < targets.size() && i < 3; ++i) {
            const auto& [key, target] = targets[i];
            line += fmt::format("{}{} {:08X} {} {:X} (mask {:X}): {:.2f} ms, {:.1f} waits a frame",
                                line.empty() ? "" : "; ", (key >> 32) ? "memory" : "register",
                                uint32_t(key), kFunctions[target.function], target.ref, target.mask,
                                double(target.ticks) * 1000.0 / freq / frames, double(target.waits) / frames);
          }
          REXGPU_INFO("WAIT_REG_MEM by target: {}", line);
          frame_stats_wait_targets_.clear();
        }
        if (REXCVAR_GET(gpu_indirect_buffer_survey)) {
          const std::string survey_line = indirect_buffer_survey_.Format(
              summary.frames, rex::chrono::Clock::QueryHostTickFrequency());
          REXGPU_INFO("Indirect buffers: {}",
                      survey_line.empty() ? std::string("none") : survey_line);
        }
        indirect_buffer_survey_.ResetCounts();
        if (REXCVAR_GET(gpu_pm4_survey)) {
          const std::string pm4_line =
              pm4_survey_.Format(summary.frames, rex::chrono::Clock::QueryHostTickFrequency());
          REXGPU_INFO("PM4 packets: {}", pm4_line.empty() ? std::string("none") : pm4_line);
        }
        pm4_survey_.ResetCounts();
        if (REXCVAR_GET(gpu_register_group_survey)) {
          const std::string groups_line = register_group_survey_.Format(summary.frames);
          REXGPU_INFO("Register groups: {}",
                      groups_line.empty() ? std::string("no draws") : groups_line);
        }
        register_group_survey_.ResetCounts();
        if (REXCVAR_GET(gpu_tiled_draw_survey)) {
          const std::string tiled_line = tiled_draw_survey_.Format(
              summary.frames, rex::chrono::Clock::QueryHostTickFrequency());
          REXGPU_INFO("Tiled draws: {}", tiled_line.empty() ? std::string("no draws") : tiled_line);
        }
        tiled_draw_survey_.ResetCounts();
        if (memory_->memory_watch_stats_enabled()) {
          for (const auto& line : memory::FormatMemoryWatchStats(
                   memory_->TakeMemoryWatchStats(), summary.frames, freq)) {
            REXGPU_INFO("Memory watch: {}", line);
          }
        }
        if (stats_shared_memory) {
          REXGPU_INFO("Shared memory uploads: {}",
                      stats_shared_memory->FormatUploadStats(stats_shared_memory->TakeUploadStats(),
                                                             summary.frames));
        }
        // Guest threads polling in Sleep(0) loops (kernel_zero_delay_pause_spins).
        uint64_t zero_delays, zero_delay_yields;
        rex::system::XThread::TakeZeroDelayCounts(zero_delays, zero_delay_yields);
        if (zero_delays) {
          const double frames = double(std::max<uint64_t>(summary.frames, 1));
          REXGPU_INFO("Guest zero delays: {:.0f} a frame, {:.0f} yielded to the host scheduler",
                      double(zero_delays) / frames, double(zero_delay_yields) / frames);
        }
      }
    } else {
      if (memory_->memory_watch_stats_enabled()) {
        memory_->TakeMemoryWatchStats();
      }
      // The first window: the renderer's counts from before are dropped.
      uint64_t zero_delays, zero_delay_yields;
      rex::system::XThread::TakeZeroDelayCounts(zero_delays, zero_delay_yields);
      RendererFrameCounters renderer_counters;
      CollectRendererFrameCounters(renderer_counters);
      indirect_buffer_survey_.ResetCounts();
      pm4_survey_.ResetCounts();
      register_group_survey_.ResetCounts();
      tiled_draw_survey_.ResetCounts();
      frame_stats_wait_targets_.clear();
    }
    frame_stats_last_swap_tick_ = now;
    frame_stats_draw_ticks_ = 0;
    frame_stats_draws_ = 0;
    frame_stats_copy_ticks_ = 0;
    frame_stats_copies_ = 0;
    frame_stats_idle_ticks_ = 0;
    frame_stats_wait_reg_ticks_ = 0;
  } else if (frame_stats_last_swap_tick_) {
    rex::system::XThread::SetZeroDelayCounting(false);
    if (memory_->memory_watch_stats_enabled()) {
      memory_->TakeMemoryWatchStats();
    }
    // Switched off while running: start over when it is switched on again, so
    // no frame time spans the off period and no partial window carries over.
    frame_stats_enabled_ = false;
    pm4_survey_active_ = false;
    register_group_survey_active_ = false;
    tiled_draw_survey_active_ = false;
    frame_stats_last_swap_tick_ = 0;
    frame_stats_draw_ticks_ = 0;
    frame_stats_draws_ = 0;
    frame_stats_copy_ticks_ = 0;
    frame_stats_copies_ = 0;
    frame_stats_idle_ticks_ = 0;
    frame_stats_wait_reg_ticks_ = 0;
    frame_stats_wait_targets_.clear();
    frame_stats_.Take();
    if (stats_shared_memory) {
      stats_shared_memory->SetUploadStatsEnabled(false);
      stats_shared_memory->TakeUploadStats();
    }
  }

  // Xenia-specific VdSwap hook.
  // VdSwap will post this to tell us we need to swap the screen/fire an
  // interrupt.
  // 63 words here, but only the first has any data.
  uint32_t magic = reader->ReadAndSwap<memory::fourcc_t>();
  assert_true(magic == kSwapSignature);

  // TODO(benvanik): only swap frontbuffer ptr.
  uint32_t frontbuffer_ptr = reader->ReadAndSwap<uint32_t>();
  uint32_t frontbuffer_width = reader->ReadAndSwap<uint32_t>();
  uint32_t frontbuffer_height = reader->ReadAndSwap<uint32_t>();
  reader->AdvanceRead((count - 4) * sizeof(uint32_t));

  UpdateDisplayOutputTransfer();
  IssueSwap(frontbuffer_ptr, frontbuffer_width, frontbuffer_height);
  if (trace_state_.load(std::memory_order_relaxed) != TraceState::kDisabled) {
    trace_swap_executed_ = true;
  }

  // counter_ is the vblank counter (advanced by MarkVblank), not a swap counter:
  // counting swaps too makes the guest see extra vblanks and run fast when
  // frames are cheap (xenia-edge 39a65586c).
  return true;
}

bool CommandProcessor::ExecutePacketType3_INDIRECT_BUFFER(memory::RingBuffer* reader,
                                                          uint32_t packet, uint32_t count) {
  // indirect buffer dispatch
  uint32_t list_ptr = CpuToGpu(reader->ReadAndSwap<uint32_t>());
  uint32_t list_length = reader->ReadAndSwap<uint32_t>();
  assert_zero(list_length & ~0xFFFFF);
  list_length &= 0xFFFFF;
  ExecuteIndirectBuffer(GpuToCpu(list_ptr), list_length);
  return true;
}

bool CommandProcessor::ExecutePacketType3_WAIT_REG_MEM(memory::RingBuffer* reader, uint32_t packet,
                                                       uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  // wait until a register or memory location is a specific value

  uint32_t wait_info = reader->ReadAndSwap<uint32_t>();
  uint32_t poll_reg_addr = reader->ReadAndSwap<uint32_t>();
  uint32_t ref = reader->ReadAndSwap<uint32_t>();
  uint32_t mask = reader->ReadAndSwap<uint32_t>();
  uint32_t wait = reader->ReadAndSwap<uint32_t>();

  bool is_memory = (wait_info & 0x10) != 0;

  // frame_stats_interval: the time until the value matched (0 when it did at once).
  const uint64_t wait_start_tick =
      frame_stats_enabled_ ? rex::chrono::Clock::QueryHostTickCount() : 0;
  bool matched = false;
  do {
    uint32_t value = 0;
    if (is_memory) {
      value = LoadCompletionAcquire(memory_->TranslatePhysical(poll_reg_addr & ~uint32_t(0x3)));
      value = xenos::GpuSwap(value, static_cast<xenos::Endian>(poll_reg_addr & 0x3));
    } else {
      value = ReadRegisterValue(poll_reg_addr);
      if (poll_reg_addr == XE_GPU_REG_COHER_STATUS_HOST) {
        MakeCoherent();
        value = ReadRegisterValue(poll_reg_addr);
      }
    }
    switch (wait_info & 0x7) {
      case 0x0:  // Never.
        matched = false;
        break;
      case 0x1:  // Less than reference.
        matched = (value & mask) < ref;
        break;
      case 0x2:  // Less than or equal to reference.
        matched = (value & mask) <= ref;
        break;
      case 0x3:  // Equal to reference.
        matched = (value & mask) == ref;
        break;
      case 0x4:  // Not equal to reference.
        matched = (value & mask) != ref;
        break;
      case 0x5:  // Greater than or equal to reference.
        matched = (value & mask) >= ref;
        break;
      case 0x6:  // Greater than reference.
        matched = (value & mask) > ref;
        break;
      case 0x7:  // Always
        matched = true;
        break;
    }
    if (!matched && trace_playback_) {
      break;
    }
    if (!matched) {
      // Wait.
      if (wait >= 0x100) {
        PrepareForWait();
        if (!REXCVAR_GET(vsync)) {
          // User wants it fast and dangerous.
          rex::thread::MaybeYield();
        } else {
          // Sleep, but wake up after a guest vblank interrupt: games wait here
          // for values their interrupt handler changes (the frame flip), and a
          // full sleep added up to a millisecond to every such wait.
          rex::thread::Wait(vblank_event_.get(), false, std::chrono::milliseconds(wait / 0x100));
        }
        rex::thread::SyncMemory();
        ReturnFromWait();
        // The memory may be written by a guest thread that is waiting for a
        // resolve to be copied back.
        ProcessResolveFetches();
      } else {
        rex::thread::MaybeYield();
        ProcessResolveFetches();
      }
      // Short-circuited exit, also from a short poll (wait below 0x100, which
      // spins): a title spinning on one must not hold up shutdown or an
      // in-process relaunch (edge 811732525).
      if (!worker_running_) {
        return false;
      }
    }
  } while (!matched);
  if (wait_start_tick) {
    const uint64_t wait_ticks = rex::chrono::Clock::QueryHostTickCount() - wait_start_tick;
    frame_stats_wait_reg_ticks_ += wait_ticks;
    frame_stats_busy_ticks_total_ += wait_ticks;
    if (wait_ticks && frame_stats_wait_targets_.size() < 64) {
      auto& target = frame_stats_wait_targets_[uint64_t(is_memory) << 32 | poll_reg_addr];
      target.ticks += wait_ticks; ++target.waits;
      target.ref = ref; target.mask = mask; target.function = wait_info & 7;
    }
  }

  // Once, with the value that ended the wait, not on every poll.
  if (is_memory) {
    trace_writer_.WriteMemoryRead(poll_reg_addr & ~uint32_t(0x3), sizeof(uint32_t));
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_REG_RMW(memory::RingBuffer* reader, uint32_t packet,
                                                  uint32_t count) {
  // register read/modify/write
  // ? (used during shader upload and edram setup)
  uint32_t rmw_info = reader->ReadAndSwap<uint32_t>();
  uint32_t and_mask = reader->ReadAndSwap<uint32_t>();
  uint32_t or_mask = reader->ReadAndSwap<uint32_t>();
  uint32_t value = register_file_->values[rmw_info & 0x1FFF];
  if ((rmw_info >> 31) & 0x1) {
    // & reg
    value &= register_file_->values[and_mask & 0x1FFF];
  } else {
    // & imm
    value &= and_mask;
  }
  if ((rmw_info >> 30) & 0x1) {
    // | reg
    value |= register_file_->values[or_mask & 0x1FFF];
  } else {
    // | imm
    value |= or_mask;
  }
  WriteRegister(rmw_info & 0x1FFF, value);
  return true;
}

bool CommandProcessor::ExecutePacketType3_REG_TO_MEM(memory::RingBuffer* reader, uint32_t packet,
                                                     uint32_t count) {
  // Copy Register to Memory (?)
  // Count is 2, assuming a Register Addr and a Memory Addr.

  uint32_t reg_addr = reader->ReadAndSwap<uint32_t>();
  uint32_t mem_addr = reader->ReadAndSwap<uint32_t>();

  uint32_t reg_val = ReadRegisterValue(reg_addr);

  auto endianness = static_cast<xenos::Endian>(mem_addr & 0x3);
  mem_addr &= ~0x3;
  reg_val = GpuSwap(reg_val, endianness);
  StoreCompletionRelease(memory_->TranslatePhysical(mem_addr), reg_val);

  return true;
}

bool CommandProcessor::ExecutePacketType3_MEM_WRITE(memory::RingBuffer* reader, uint32_t packet,
                                                    uint32_t count) {
  uint32_t write_addr = reader->ReadAndSwap<uint32_t>();
  for (uint32_t i = 0; i < count - 1; i++) {
    uint32_t write_data = reader->ReadAndSwap<uint32_t>();

    auto endianness = static_cast<xenos::Endian>(write_addr & 0x3);
    auto addr = write_addr & ~0x3;
    write_data = GpuSwap(write_data, endianness);
    StoreCompletionRelease(memory_->TranslatePhysical(addr), write_data);
    write_addr += 4;
  }

  return true;
}

bool CommandProcessor::ExecutePacketType3_COND_WRITE(memory::RingBuffer* reader, uint32_t packet,
                                                     uint32_t count) {
  // conditional write to memory or register
  uint32_t wait_info = reader->ReadAndSwap<uint32_t>();
  uint32_t poll_reg_addr = reader->ReadAndSwap<uint32_t>();
  uint32_t ref = reader->ReadAndSwap<uint32_t>();
  uint32_t mask = reader->ReadAndSwap<uint32_t>();
  uint32_t write_reg_addr = reader->ReadAndSwap<uint32_t>();
  uint32_t write_data = reader->ReadAndSwap<uint32_t>();
  uint32_t value;
  if (wait_info & 0x10) {
    // Memory.
    auto endianness = static_cast<xenos::Endian>(poll_reg_addr & 0x3);
    poll_reg_addr &= ~0x3;
    trace_writer_.WriteMemoryRead(poll_reg_addr, sizeof(uint32_t));
    value = LoadCompletionAcquire(memory_->TranslatePhysical(poll_reg_addr));
    value = GpuSwap(value, endianness);
  } else {
    // Register.
    value = ReadRegisterValue(poll_reg_addr);
  }
  bool matched = false;
  switch (wait_info & 0x7) {
    case 0x0:  // Never.
      matched = false;
      break;
    case 0x1:  // Less than reference.
      matched = (value & mask) < ref;
      break;
    case 0x2:  // Less than or equal to reference.
      matched = (value & mask) <= ref;
      break;
    case 0x3:  // Equal to reference.
      matched = (value & mask) == ref;
      break;
    case 0x4:  // Not equal to reference.
      matched = (value & mask) != ref;
      break;
    case 0x5:  // Greater than or equal to reference.
      matched = (value & mask) >= ref;
      break;
    case 0x6:  // Greater than reference.
      matched = (value & mask) > ref;
      break;
    case 0x7:  // Always
      matched = true;
      break;
  }
  if (matched) {
    // Write.
    if (wait_info & 0x100) {
      // Memory.
      auto endianness = static_cast<xenos::Endian>(write_reg_addr & 0x3);
      write_reg_addr &= ~0x3;
      write_data = GpuSwap(write_data, endianness);
      StoreCompletionRelease(memory_->TranslatePhysical(write_reg_addr), write_data);
    } else {
      // Register.
      WriteRegister(write_reg_addr, write_data);
    }
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE(memory::RingBuffer* reader, uint32_t packet,
                                                      uint32_t count) {
  // generate an event that creates a write to memory when completed
  uint32_t initiator = reader->ReadAndSwap<uint32_t>();
  // Writeback initiator.
  WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);
  if (count == 1) {
    // Just an event flag? Where does this write?
  } else {
    // Write to an address.
    assert_always();
    reader->AdvanceRead((count - 1) * sizeof(uint32_t));
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE_SHD(memory::RingBuffer* reader,
                                                          uint32_t packet, uint32_t count) {
  // generate a VS|PS_done event
  uint32_t initiator = reader->ReadAndSwap<uint32_t>();
  uint32_t address = reader->ReadAndSwap<uint32_t>();
  uint32_t value = reader->ReadAndSwap<uint32_t>();

  // Writeback initiator.
  WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);
  uint32_t data_value;
  if ((initiator >> 31) & 0x1) {
    // Write counter (GPU vblank counter?).
    data_value = counter_;
  } else {
    // Write value.
    data_value = value;
  }
  auto endianness = static_cast<xenos::Endian>(address & 0x3);
  address &= ~0x3;
  data_value = GpuSwap(data_value, endianness);
  // An address in the guest's writeback range lands in the 0x7F000000 window,
  // which is the first 16 MiB of physical memory.
  const uint32_t physical_address =
      EventWriteShdPhysicalAddress(address, register_file_->values[XE_GPU_REG_WRITEBACK_START],
                                   register_file_->values[XE_GPU_REG_WRITEBACK_SIZE]);
  StoreCompletionRelease(memory_->TranslatePhysical(physical_address), data_value);
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE_EXT(memory::RingBuffer* reader,
                                                          uint32_t packet, uint32_t count) {
  // generate a screen extent event
  uint32_t initiator = reader->ReadAndSwap<uint32_t>();
  uint32_t address = reader->ReadAndSwap<uint32_t>();
  // Writeback initiator.
  WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);
  auto endianness = static_cast<xenos::Endian>(address & 0x3);
  address &= ~0x3;

  // Let us hope we can fake this.
  // This callback tells the driver the xy coordinates affected by a previous
  // drawcall.
  // https://www.google.com/patents/US20060055701
  uint16_t extents[] = {
      0 >> 3,                                    // min x
      xenos::kTexture2DCubeMaxWidthHeight >> 3,  // max x
      0 >> 3,                                    // min y
      xenos::kTexture2DCubeMaxWidthHeight >> 3,  // max y
      0,                                         // min z
      1,                                         // max z
  };
  assert_true(endianness == xenos::Endian::k8in16);
  memory::copy_and_swap_16_unaligned(memory_->TranslatePhysical(address), extents,
                                     rex::countof(extents));
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE_ZPD(memory::RingBuffer* reader,
                                                          uint32_t packet, uint32_t count) {
  assert_true(count == 1);
  uint32_t initiator = reader->ReadAndSwap<uint32_t>();
  // Writeback initiator.
  WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);

  uint32_t report_address = register_file_->values[XE_GPU_REG_RB_SAMPLE_COUNT_ADDR];
  // RB_SAMPLE_COUNT_CTL is unused by real hardware.

  if (!report_address) {
    return true;
  }

  if (zpd_mode_ != ZPDMode::kFake && !zpd_force_fake_fallback_) {
    // Z-Pass Done (ZPD) facilitates all D3D occlusion queries.
    // D3D fills the counters (usually ZPass_A + ZPass_B, but some 2005-2006 D3D
    // versions use ZFail_A + ZFail_B, and sometimes even both counters' B
    // fields are kept zero) with a swapped 0xFFFFFEED sentinel while counting.
    // Rather than trying to clumsily infer boundaries here, the command
    // processor treats each event as a free-running sample counter snapshot.
    // VIZ_QUERY is a coarse hi-Z visibility test, not strictly an OQ.
    QueueZPDReport(report_address);
    return true;
  }

  // Fake / fallback mode.
  int32_t fake_lower_threshold = REXCVAR_GET(occlusion_query_fake_lower_threshold);
  if (fake_lower_threshold < 0) {
    return true;
  }
  fake_zpd_sample_count_ =
      (fake_zpd_sample_count_ <= static_cast<uint32_t>(fake_lower_threshold))
          ? static_cast<uint32_t>(REXCVAR_GET(occlusion_query_fake_upper_threshold))
          : fake_zpd_sample_count_ - 1;

  zpd_speculative_sample_counter_ += XenosZPDReport::FromNativeQuery(fake_zpd_sample_count_);
  zpd_sample_counter_ = zpd_speculative_sample_counter_;
  WriteZPDReport(report_address, zpd_sample_counter_);
  return true;
}

void CommandProcessor::LogTraceLimitDraw(uint32_t draw_index,
                                         reg::VGT_DRAW_INITIATOR vgt_draw_initiator) {
  const RegisterFile& regs = *register_file_;
  auto rb_surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  auto rb_depthcontrol = regs.Get<reg::RB_DEPTHCONTROL>();
  auto rb_depth_info = regs.Get<reg::RB_DEPTH_INFO>();
  std::string targets;
  uint32_t color_mask = regs[XE_GPU_REG_RB_COLOR_MASK];
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if (!((color_mask >> (i * 4)) & 0xF)) {
      continue;
    }
    auto color_info = regs.Get<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::rt_register_indices[i]);
    targets += fmt::format(" RT{} base {} format {}", i, uint32_t(color_info.color_base),
                           uint32_t(color_info.color_format));
  }
  if (rb_depthcontrol.z_enable || rb_depthcontrol.stencil_enable) {
    targets += fmt::format(" depth base {} format {}", uint32_t(rb_depth_info.depth_base),
                           uint32_t(rb_depth_info.depth_format));
  }
  REXGPU_INFO(
      "GPU trace: draw limit {}: the last draw drawn is #{}: VS {:016X}, PS {:016X}, primitive "
      "{}, {} indices; pitch {}, MSAA {};{}",
      draw_index + 1, draw_index,
      active_vertex_shader_ ? active_vertex_shader_->ucode_data_hash() : 0,
      active_pixel_shader_ ? active_pixel_shader_->ucode_data_hash() : 0,
      uint32_t(vgt_draw_initiator.prim_type), uint32_t(vgt_draw_initiator.num_indices),
      uint32_t(rb_surface_info.surface_pitch), uint32_t(rb_surface_info.msaa_samples),
      targets.empty() ? std::string(" no targets") : targets);
  for (const Shader* shader : {active_vertex_shader_, active_pixel_shader_}) {
    if (!shader || !shader->is_ucode_analyzed()) {
      continue;
    }
    for (const Shader::TextureBinding& binding : shader->texture_bindings()) {
      xenos::xe_gpu_texture_fetch_t fetch = regs.GetTextureFetch(binding.fetch_constant);
      REXGPU_INFO(
          "GPU trace:   {} fetch {}: base {:08X} mips {:08X}, format {}, dimension {}, size "
          "{}x{}, tiled {}, signs {}{}{}{}, swizzle {:03X}, clamp {}/{}/{}",
          shader == active_vertex_shader_ ? "VS" : "PS", binding.fetch_constant,
          uint32_t(fetch.base_address) << 12, uint32_t(fetch.mip_address) << 12,
          uint32_t(fetch.format), uint32_t(fetch.dimension), uint32_t(fetch.size_2d.width) + 1,
          uint32_t(fetch.size_2d.height) + 1, uint32_t(fetch.tiled), uint32_t(fetch.sign_x),
          uint32_t(fetch.sign_y), uint32_t(fetch.sign_z), uint32_t(fetch.sign_w),
          uint32_t(fetch.swizzle), uint32_t(fetch.clamp_x), uint32_t(fetch.clamp_y),
          uint32_t(fetch.clamp_z));
    }
  }
}

bool CommandProcessor::ExecuteTitleScene(memory::RingBuffer* reader, uint32_t count) {
  // Always consumed and never a packet failure (that would drop the rest of
  // the buffer): an unsupported backend, version or malformed marker, or a
  // consumer error, only counts as failed (a trace replayed elsewhere, too).
  title::SceneMarker marker;
  bool decoded = false;
  if (count == title::kSceneWords && GetTitleSceneProtocolVersion() == title::kSceneProtocolVersion) {
    std::array<uint32_t, title::kSceneWords> words{};
    for (auto& word : words) word = reader->ReadAndSwap<uint32_t>();
    decoded = title::DecodeScene(words, marker);
  } else {
    reader->AdvanceRead(count * sizeof(uint32_t));
  }
  ++title_scene_consumed_;
  if (decoded && OnTitleSceneMarker(marker)) ++title_scene_completed_; else ++title_scene_failed_;
  return true;
}

bool CommandProcessor::ExecutePacketType3Draw(memory::RingBuffer* reader, uint32_t packet,
                                              const char* opcode_name, uint32_t viz_query_condition,
                                              uint32_t count_remaining) {
  // viz_query_condition is the VIZ token.
  // Bit 8 makes the draw conditional on the ID's visibility in bits 0:5,
  // from an earlier PM4_VIZ_QUERY.

  assert_not_zero(count_remaining);
  if (!count_remaining) {
    REXGPU_ERROR("{}: Packet too small, can't read VGT_DRAW_INITIATOR", opcode_name);
    return false;
  }
  reg::VGT_DRAW_INITIATOR vgt_draw_initiator;
  vgt_draw_initiator.value = reader->ReadAndSwap<uint32_t>();
  --count_remaining;
  WriteRegister(XE_GPU_REG_VGT_DRAW_INITIATOR, vgt_draw_initiator.value);

  bool draw_succeeded = true;
  // TODO(Triang3l): Remove IndexBufferInfo and replace handling of all this
  // with PrimitiveProcessor when the old Vulkan renderer is removed.
  bool is_indexed = false;
  IndexBufferInfo index_buffer_info;
  switch (vgt_draw_initiator.source_select) {
    case xenos::SourceSelect::kDMA: {
      // Indexed draw.
      is_indexed = true;

      // Two separate bounds checks so if there's only one missing register
      // value out of two, one uint32_t will be skipped in the command buffer,
      // not two.
      assert_not_zero(count_remaining);
      if (!count_remaining) {
        REXGPU_ERROR("{}: Packet too small, can't read VGT_DMA_BASE", opcode_name);
        return false;
      }
      uint32_t vgt_dma_base = reader->ReadAndSwap<uint32_t>();
      --count_remaining;
      WriteRegister(XE_GPU_REG_VGT_DMA_BASE, vgt_dma_base);
      reg::VGT_DMA_SIZE vgt_dma_size;
      assert_not_zero(count_remaining);
      if (!count_remaining) {
        REXGPU_ERROR("{}: Packet too small, can't read VGT_DMA_SIZE", opcode_name);
        return false;
      }
      vgt_dma_size.value = reader->ReadAndSwap<uint32_t>();
      --count_remaining;
      WriteRegister(XE_GPU_REG_VGT_DMA_SIZE, vgt_dma_size.value);

      uint32_t index_size_bytes = vgt_draw_initiator.index_size == xenos::IndexFormat::kInt16
                                      ? sizeof(uint16_t)
                                      : sizeof(uint32_t);
      // The base address must already be word-aligned according to the R6xx
      // documentation, but for safety.
      index_buffer_info.guest_base = vgt_dma_base & ~(index_size_bytes - 1);
      index_buffer_info.endianness = vgt_dma_size.swap_mode;
      index_buffer_info.format = vgt_draw_initiator.index_size;
      index_buffer_info.length = vgt_dma_size.num_words * index_size_bytes;
      index_buffer_info.count = vgt_draw_initiator.num_indices;
    } break;
    case xenos::SourceSelect::kImmediate: {
      // TODO(Triang3l): VGT_IMMED_DATA.
      REXGPU_ERROR(
          "{}: Using immediate vertex indices, which are not supported yet. "
          "Report the game to Xenia developers!",
          opcode_name, uint32_t(vgt_draw_initiator.source_select));
      draw_succeeded = false;
      assert_always();
    } break;
    case xenos::SourceSelect::kAutoIndex: {
      // Auto draw.
      index_buffer_info.guest_base = 0;
      index_buffer_info.length = 0;
    } break;
    default: {
      // Invalid source selection.
      draw_succeeded = false;
      assert_unhandled_case(vgt_draw_initiator.source_select);
    } break;
  }

  // Skip to the next command, for example, if there are immediate indexes that
  // we don't support yet.
  reader->AdvanceRead(count_remaining * sizeof(uint32_t));

  // trace_replay_draw_limit: in a replay, the draws (not the copies) after the
  // first N are skipped; the N-th is logged.
  bool skipped_by_trace_limit = false;
  if (draw_succeeded && trace_playback_) {
    auto edram_mode = register_file_->Get<reg::RB_MODECONTROL>().edram_mode;
    if (edram_mode == xenos::EdramMode::kColorDepth ||
        edram_mode == xenos::EdramMode::kDepthOnly) {
      uint32_t draw_index = trace_playback_draws_++;
      int32_t draw_limit = REXCVAR_GET(trace_replay_draw_limit);
      if (draw_limit >= 0) {
        if (draw_index >= uint32_t(draw_limit)) {
          skipped_by_trace_limit = true;
        } else if (draw_index + 1 == uint32_t(draw_limit)) {
          LogTraceLimitDraw(draw_index, vgt_draw_initiator);
        }
      }
    }
  }

  if (draw_succeeded && !skipped_by_trace_limit) {
    // A consumer draw whose survey is still outstanding runs under the
    // backend's predicate instead of blocking. Surveys themselves are
    // ordinary draws here.
    if (PrepareVIZDraw(viz_query_condition)) {
      bool major_mode_explicit =
          xenos::IsMajorModeExplicit(vgt_draw_initiator.major_mode, vgt_draw_initiator.prim_type);
      // frame_stats_interval: the command processor thread's time in the
      // renderer's draw, resolves apart.
      uint64_t draw_start_tick =
          frame_stats_enabled_ ? rex::chrono::Clock::QueryHostTickCount() : 0;
      const bool draw_is_copy =
          draw_start_tick &&
          register_file_->Get<reg::RB_MODECONTROL>().edram_mode == xenos::EdramMode::kCopy;
      // gpu_register_group_survey: draws, not resolves.
      if (register_group_survey_active_ &&
          register_file_->Get<reg::RB_MODECONTROL>().edram_mode != xenos::EdramMode::kCopy) {
        register_group_survey_.Observe(register_file_->values);
      }
      draw_succeeded = IssueDraw(vgt_draw_initiator.prim_type, vgt_draw_initiator.num_indices,
                                 is_indexed ? &index_buffer_info : nullptr, major_mode_explicit);
      if (draw_start_tick) {
        uint64_t draw_ticks = rex::chrono::Clock::QueryHostTickCount() - draw_start_tick;
        if (draw_is_copy) {
          frame_stats_copy_ticks_ += draw_ticks;
          ++frame_stats_copies_;
          frame_stats_busy_ticks_total_ += draw_ticks;
        } else {
          frame_stats_draw_ticks_ += draw_ticks;
          ++frame_stats_draws_;
          frame_stats_busy_ticks_total_ += draw_ticks;
          if (tiled_draw_survey_active_) {
            // What the draw draws: the initiator, the index buffer and offset,
            // the shaders and the first vertex buffer.
            uint32_t key_words[9] = {
                vgt_draw_initiator.value,
                register_file_->values[XE_GPU_REG_VGT_DMA_BASE],
                register_file_->values[XE_GPU_REG_VGT_DMA_SIZE],
                register_file_->values[XE_GPU_REG_VGT_INDX_OFFSET],
            };
            if (active_vertex_shader_) {
              const uint64_t vs_hash = active_vertex_shader_->ucode_data_hash();
              key_words[4] = uint32_t(vs_hash);
              key_words[5] = uint32_t(vs_hash >> 32);
              if (!active_vertex_shader_->vertex_bindings().empty()) {
                key_words[6] = register_file_
                                   ->GetVertexFetch(
                                       active_vertex_shader_->vertex_bindings()[0].fetch_constant)
                                   .address;
              }
            }
            if (active_pixel_shader_) {
              const uint64_t ps_hash = active_pixel_shader_->ucode_data_hash();
              key_words[7] = uint32_t(ps_hash);
              key_words[8] = uint32_t(ps_hash >> 32);
            }
            tiled_draw_survey_.Observe(current_packet_predicated_, bin_select_,
                                       XXH3_64bits(key_words, sizeof(key_words)), draw_ticks);
          }
        }
      }
      viz_draw_predicate_ = {};
      if (!draw_succeeded) {
        auto vgt_output_path_cntl = register_file_->Get<reg::VGT_OUTPUT_PATH_CNTL>();
        auto vgt_hos_cntl = register_file_->Get<reg::VGT_HOS_CNTL>();
        auto rb_modecontrol = register_file_->Get<reg::RB_MODECONTROL>();
        REXGPU_ERROR(
            "{}({}, {}, {}): Failed in backend "
            "(major_mode={}, explicit_major={}, path_select={}, tess_mode={}, edram_mode={})",
            opcode_name, static_cast<uint32_t>(vgt_draw_initiator.num_indices),
            uint32_t(vgt_draw_initiator.prim_type), uint32_t(vgt_draw_initiator.source_select),
            uint32_t(vgt_draw_initiator.major_mode), uint32_t(major_mode_explicit),
            uint32_t(vgt_output_path_cntl.path_select), uint32_t(vgt_hos_cntl.tess_mode),
            uint32_t(rb_modecontrol.edram_mode));
      }
    }
  }

  if (!draw_succeeded) {
    OnVIZSurveyDraw(false);
  }

  // If read the packed correctly, but merely couldn't execute it (because of,
  // for instance, features not supported by the host), don't terminate command
  // buffer processing as that would leave rendering in a way more inconsistent
  // state than just a single dropped draw command.
  return true;
}

bool CommandProcessor::ExecutePacketType3_DRAW_INDX(memory::RingBuffer* reader, uint32_t packet,
                                                    uint32_t count) {
  // "initiate fetch of index buffer and draw"
  // Generally used by Xbox 360 Direct3D 9 for kDMA and kAutoIndex sources.
  // With a viz query token as the first one.
  uint32_t count_remaining = count;
  assert_not_zero(count_remaining);
  if (!count_remaining) {
    REXGPU_ERROR("PM4_DRAW_INDX: Packet too small, can't read the viz query token");
    return false;
  }
  uint32_t viz_query_condition = reader->ReadAndSwap<uint32_t>();
  --count_remaining;
  return ExecutePacketType3Draw(reader, packet, "PM4_DRAW_INDX", viz_query_condition,
                                count_remaining);
}

bool CommandProcessor::ExecutePacketType3_DRAW_INDX_2(memory::RingBuffer* reader, uint32_t packet,
                                                      uint32_t count) {
  // "draw using supplied indices in packet"
  // Generally used by Xbox 360 Direct3D 9 for kAutoIndex source.
  // No viz query token.
  return ExecutePacketType3Draw(reader, packet, "PM4_DRAW_INDX_2", 0, count);
}

bool CommandProcessor::ExecutePacketType3_SET_CONSTANT(memory::RingBuffer* reader, uint32_t packet,
                                                       uint32_t count) {
  // load constant into chip and to memory
  // PM4_REG(reg) ((0x4 << 16) | (GSL_HAL_SUBBLOCK_OFFSET(reg)))
  //                                     reg - 0x2000
  uint32_t offset_type = reader->ReadAndSwap<uint32_t>();
  uint32_t index = offset_type & 0x7FF;
  uint32_t type = (offset_type >> 16) & 0xFF;
  uint32_t count_registers = count - 1;
  switch (type) {
    case 0:  // ALU
      WriteALURangeFromRing(reader, index, count_registers);
      break;
    case 1:  // FETCH
      WriteFetchRangeFromRing(reader, index, count_registers);
      break;
    case 2:  // BOOL
      WriteBoolRangeFromRing(reader, index, count_registers);
      break;
    case 3:  // LOOP
      WriteLoopRangeFromRing(reader, index, count_registers);
      break;
    case 4:  // REGISTERS
      // As in ExecutePacketType0.
      if (plain_register_ranges_ &&
          WritePlainRangeFromRing(reader, index + 0x2000, count_registers)) {
        break;
      }
      WriteREGISTERSRangeFromRing(reader, index, count_registers);
      break;
    default:
      assert_always();
      reader->AdvanceRead((count - 1) * sizeof(uint32_t));
      return true;
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_SET_CONSTANT2(memory::RingBuffer* reader, uint32_t packet,
                                                        uint32_t count) {
  uint32_t offset_type = reader->ReadAndSwap<uint32_t>();
  uint32_t index = offset_type & 0xFFFF;
  // As in ExecutePacketType0.
  if (plain_register_ranges_ && WritePlainRangeFromRing(reader, index, count - 1)) {
    return true;
  }
  WriteRegisterRangeFromRing(reader, index, count - 1);
  return true;
}

bool CommandProcessor::ExecutePacketType3_LOAD_ALU_CONSTANT(memory::RingBuffer* reader,
                                                            uint32_t packet, uint32_t count) {
  // load constants from memory
  uint32_t address = reader->ReadAndSwap<uint32_t>();
  address &= 0x3FFFFFFF;
  uint32_t offset_type = reader->ReadAndSwap<uint32_t>();
  uint32_t index = offset_type & 0x7FF;
  uint32_t size_dwords = reader->ReadAndSwap<uint32_t>();
  size_dwords &= 0xFFF;
  uint32_t type = (offset_type >> 16) & 0xFF;
  trace_writer_.WriteMemoryRead(address, size_dwords * sizeof(uint32_t));
  uint32_t* xlat_address = memory_->TranslatePhysical<uint32_t*>(address);
  switch (type) {
    case 0:  // ALU
      WriteALURangeFromMem(index, xlat_address, size_dwords);
      break;
    case 1:  // FETCH
      WriteFetchRangeFromMem(index, xlat_address, size_dwords);
      break;
    case 2:  // BOOL
      WriteBoolRangeFromMem(index, xlat_address, size_dwords);
      break;
    case 3:  // LOOP
      WriteLoopRangeFromMem(index, xlat_address, size_dwords);
      break;
    case 4:  // REGISTERS
      WriteREGISTERSRangeFromMem(index, xlat_address, size_dwords);
      break;
    default:
      assert_always();
      return true;
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_SET_SHADER_CONSTANTS(memory::RingBuffer* reader,
                                                               uint32_t packet, uint32_t count) {
  uint32_t offset_type = reader->ReadAndSwap<uint32_t>();
  uint32_t index = offset_type & 0xFFFF;
  WriteRegisterRangeFromRing(reader, index, count - 1);
  return true;
}

bool CommandProcessor::ExecutePacketType3_IM_LOAD(memory::RingBuffer* reader, uint32_t packet,
                                                  uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  // load sequencer instruction memory (pointer-based)
  uint32_t addr_type = reader->ReadAndSwap<uint32_t>();
  auto shader_type = static_cast<xenos::ShaderType>(addr_type & 0x3);
  uint32_t addr = addr_type & ~0x3;
  uint32_t start_size = reader->ReadAndSwap<uint32_t>();
  uint32_t start = start_size >> 16;
  uint32_t size_dwords = start_size & 0xFFFF;  // dwords
  assert_true(start == 0);

  trace_writer_.WriteMemoryRead(addr, size_dwords * sizeof(uint32_t));
  auto shader =
      LoadShader(shader_type, addr, memory_->TranslatePhysical<uint32_t*>(addr), size_dwords);
  switch (shader_type) {
    case xenos::ShaderType::kVertex:
      active_vertex_shader_ = shader;
      break;
    case xenos::ShaderType::kPixel:
      active_pixel_shader_ = shader;
      break;
    default:
      assert_unhandled_case(shader_type);
      return false;
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_IM_LOAD_IMMEDIATE(memory::RingBuffer* reader,
                                                            uint32_t packet, uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  // load sequencer instruction memory (code embedded in packet)
  uint32_t dword0 = reader->ReadAndSwap<uint32_t>();
  uint32_t dword1 = reader->ReadAndSwap<uint32_t>();
  auto shader_type = static_cast<xenos::ShaderType>(dword0);
  uint32_t start_size = dword1;
  uint32_t start = start_size >> 16;
  uint32_t size_dwords = start_size & 0xFFFF;  // dwords
  assert_true(start == 0);
  assert_true(reader->read_count() >= size_dwords * 4);
  assert_true(count - 2 >= size_dwords);
  auto shader = LoadShader(shader_type, uint32_t(reader->read_ptr()),
                           reinterpret_cast<uint32_t*>(reader->read_ptr()), size_dwords);
  switch (shader_type) {
    case xenos::ShaderType::kVertex:
      active_vertex_shader_ = shader;
      break;
    case xenos::ShaderType::kPixel:
      active_pixel_shader_ = shader;
      break;
    default:
      assert_unhandled_case(shader_type);
      return false;
  }
  reader->AdvanceRead(size_dwords * sizeof(uint32_t));
  return true;
}

bool CommandProcessor::ExecutePacketType3_INVALIDATE_STATE(memory::RingBuffer* reader,
                                                           uint32_t packet, uint32_t count) {
  // selective invalidation of state pointers
  /*uint32_t mask =*/reader->ReadAndSwap<uint32_t>();
  // driver_->InvalidateState(mask);
  return true;
}

bool CommandProcessor::ExecutePacketType3_VIZ_QUERY(memory::RingBuffer* reader, uint32_t packet,
                                                    uint32_t count) {
  // https://www.google.com/patents/US20050195186
  // VIZ_QUERY (VIZ) is Xenos' GPU-side conditional rendering / predication
  // query mechanism. It's not actually an occlusion query like EVENT_WRITE_ZPD.
  // There's no sample counts to return to the guest and no buffer that the CPU
  // needs to read. Mercifully, VIZ has distinct BEGIN and END event types which
  // clear the internal state of the scan converter.
  //
  // The scan converter tracks a state of 64 IDs, and geometry submissions
  // between BEGIN/END events update one of those IDs, and later draw packets
  // can use the results so the command processor can discard them. It's
  // actually pretty similar to modern D3D12 predication or Vulkan conditional
  // rendering, except geometry can be killed by hi-Z before any later tests.
  //
  // As a close-enough approximation, native occlusion queries are used for host
  // RT and ZPass-like counting in-shader for interlock, and any passing sample
  // is treated like a visible result.
  assert_true(count == 1);

  uint32_t dword0 = reader->ReadAndSwap<uint32_t>();

  uint32_t id = dword0 & 0x3F;
  uint32_t end = dword0 & 0x100;
  if (!end) {
    WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, VIZQUERY_START);
    if (REXCVAR_GET(occlusion_query_viz)) {
      BeginVIZQuery(id);
    }
  } else {
    WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, VIZQUERY_END);
    if (REXCVAR_GET(occlusion_query_viz)) {
      EndVIZQuery(id);
    }
  }

  return true;
}

void CommandProcessor::BeginVIZQuery(uint32_t id) {
  if (active_segment_.viz.generation != kInvalidVIZGeneration) {
    CloseQuerySegment();
    active_segment_.viz = {};
  }

  VIZQuery& query = viz_queries_[id];

  const uint64_t generation = query.generation + 1;
  query = {};
  query.generation = generation;
  query.resolved = false;
  query.active = true;
}

void CommandProcessor::EndVIZQuery(uint32_t id) {
  VIZQuery& query = viz_queries_[id];

  if (active_segment_.viz.id == id && active_segment_.viz.generation == query.generation) {
    CloseQuerySegment();
    active_segment_.viz = {};
  }
  query.active = false;

  if (query.resolved) {
    return;
  }

  if (!query.surveyed) {
    // No survey draw ever reached the backend, a real not-visible.
    query.resolved = true;
    query.visible = false;
  } else if (query.fallback || !query.pending_segments) {
    // Fallbacks are visible, no matter what pending segments say.
    query.resolved = true;
    query.visible = query.fallback || query.accumulated_visible;
  }
}

void CommandProcessor::OnVIZSurveyDraw(bool measured) {
  const reg::PA_SC_VIZ_QUERY viz_query = register_file_->Get<reg::PA_SC_VIZ_QUERY>();
  if (!viz_query.viz_query_ena) {
    return;
  }
  VIZQuery& query = viz_queries_[viz_query.viz_query_id];
  if (!query.active) {
    return;
  }
  query.surveyed = true;
  if (measured && active_segment_.segment_active &&
      active_segment_.viz.id == viz_query.viz_query_id &&
      active_segment_.viz.generation == query.generation) {
    return;
  }
  query.fallback = true;
}

void CommandProcessor::OnVIZQueryResolved(uint32_t id, uint64_t generation, bool visible) {
  if (viz_pending_resolves_) {
    --viz_pending_resolves_;
  }

  VIZQuery& query = viz_queries_[id];
  if (query.generation != generation) {
    return;
  }

  if (query.pending_segments) {
    --query.pending_segments;
  }

  query.accumulated_visible |= visible;
  // Retire the answer once the query is closed and all segments have resolved.
  if (!query.resolved && !query.active && !query.pending_segments) {
    query.resolved = true;
    query.visible = query.fallback || query.accumulated_visible;
  }
}

bool CommandProcessor::PrepareVIZDraw(uint32_t token) {
  viz_draw_predicate_ = {};
  if (!(token & 0x100)) {
    return true;
  }

  const uint32_t id = token & 0x3F;
  VIZQuery& query = viz_queries_[id];

  if (!query.resolved) {
    // Pick up resolves that already completed.
    PumpQueryResolves();
  }

  if (!query.resolved && query.pending_segments) {
    // The predicate stands in for the answer only while it covers the whole
    // query, so not after a fallback or with a segment still open on the ID.
    if (query.predicate_armed && !query.fallback &&
        !(active_segment_.viz.generation != kInvalidVIZGeneration &&
          active_segment_.viz.id == id)) {
      viz_draw_predicate_.id = id;
      viz_draw_predicate_.generation = query.generation;
      // Don't wait on an open query.
    } else if (!query.active) {
      // Segments resolve in submission order, so the newest is the answer.
      AwaitVIZQueryResolve(query.last_segment_end_submission);
    }
  }

  const bool draw =
      viz_draw_predicate_.generation != kInvalidVIZGeneration || !query.resolved || query.visible;
  if (draw && viz_draw_predicate_.generation == kInvalidVIZGeneration) {
    return true;
  }

  // Only culled or predicated draws pay for the memexport and copy checks.
  // Any unanalyzed memexport shader might export.
  const bool memexport_used_vertex =
      active_vertex_shader_ && (!active_vertex_shader_->is_ucode_analyzed() ||
                                active_vertex_shader_->memexport_eM_written());
  const bool memexport_used_pixel =
      active_pixel_shader_ &&
      (!active_pixel_shader_->is_ucode_analyzed() || active_pixel_shader_->memexport_eM_written());
  if (!memexport_used_vertex && !memexport_used_pixel &&
      register_file_->Get<reg::RB_MODECONTROL>().edram_mode != xenos::EdramMode::kCopy) {
    return draw;
  }

  viz_draw_predicate_ = {};
  return true;
}

// Only called by EVENT_WRITE_ZPD. This closes the report's segment since the
// last event and queues its counter snapshot.
void CommandProcessor::QueueZPDReport(uint32_t report_address) {
  if (active_segment_.report) {
    CloseQuerySegment();
  }

  ZPDReport& report = zpd_current_report_;
  report.address = report_address;
  if (REXCVAR_GET(occlusion_query_log)) {
    report.queued_ms = chrono::Clock::QueryHostUptimeMillis();
    report.trace_draws = trace_playback_draws_;
  }
  if (zpd_mode_ == ZPDMode::kStrict || zpd_mode_ == ZPDMode::kAsync) {
    // Nothing is written until the report retires, so the guest keeps seeing
    // the sentinel and reads the query as not ready.
    // See EVENT_WRITE_ZPD for additional information on the pending sentinel.
    const uint32_t kPendingSentinel = rex::byte_swap(0xFFFFFEEDu);
    const auto* guest =
        memory_->TranslatePhysical<xenos::xe_gpu_depth_sample_counts*>(report_address);
    report.awaited = guest->ZPass_A.load(std::memory_order_acquire) == kPendingSentinel ||
                     guest->ZFail_A.load(std::memory_order_acquire) == kPendingSentinel;
  } else {
    // Fast modes write a guess now and correct it when the real delta lands.
    // Unknown still means visible. Replaying the last real delta for the same
    // report is usually a better guess than one fake sample. fast-alt is the
    // same as fast, but can replay zeroes, which often improves correctness
    // (545107FC, 454108D4, 4D5307D2), but stale zeroes tend to break occlusion
    // culling tests, resulting in popping primitives (4D5308AB, 4D530805).
    auto cache_it = fast_zpd_report_cached_deltas_.find(report_address);
    if (cache_it != fast_zpd_report_cached_deltas_.end() &&
        (cache_it->second.z_pass || zpd_mode_ == ZPDMode::kFastAlt)) {
      report.speculative_delta = cache_it->second;
    } else {
      report.speculative_delta = XenosZPDReport::FromNativeQuery(1);
    }
    zpd_speculative_sample_counter_ += report.speculative_delta;
    report.speculative_value = zpd_speculative_sample_counter_;
    report.speculative = true;
    WriteZPDReport(report_address, report.speculative_value);
  }
  zpd_awaited_report_count_ += report.awaited;
  zpd_reports_.push_back(report);

  // The next report's segment opens at its first draw.
  // Report runs without draws between them never use any pool slots.
  zpd_current_report_ = {};
  zpd_current_report_.handle = zpd_next_report_handle_++;
  active_segment_.segment_pending_begin = true;
}

void CommandProcessor::OpenQuerySegment(bool can_close_submission) {
  ActiveQuerySegment& segment = active_segment_;
  if (segment.segment_active || query_segment_opening_ || !CanOpenQuery()) {
    return;
  }
  const bool report = zpd_current_report_.handle != kInvalidReportHandle &&
                      segment.segment_pending_begin && !segment.survey;
  const bool viz = segment.viz.generation != kInvalidVIZGeneration;
  if (!report && !viz) {
    return;
  }

  EnsureQueryResources();
  if (!IsQueryPoolReady()) {
    if (viz) {
      viz_queries_[segment.viz.id].fallback = true;
    }
    if (report) {
      // Fall back to fake results for the rest of the session.
      zpd_force_fake_fallback_ = true;
      zpd_current_report_ = {};
      segment = {};
    } else {
      segment.viz = {};
    }
    return;
  }

  // Frees any slots from completed submissions before asking for new ones.
  PumpQueryResolves();

  segment.report = report;
  query_segment_opening_ = true;
  QueryOpenResult result = OpenQuery(can_close_submission);
  query_segment_opening_ = false;
  if (result == QueryOpenResult::kPoolExhausted && zpd_mode_ != ZPDMode::kStrict) {
    // Fast modes favor forward progress over accuracy. Report at least one
    // passing sample instead of waiting for a slot to become available.
    if (report) {
      zpd_current_report_.delta.z_pass = std::max<uint64_t>(zpd_current_report_.delta.z_pass, 1);
      segment.segment_pending_begin = false;
    }
    if (viz) {
      viz_queries_[segment.viz.id].fallback = true;
    }
    segment.report = false;
    segment.viz = {};
    return;
  }
  if (result != QueryOpenResult::kOpened) {
    segment.report = false;
    // A deferred segment opens at the next opportunity with these consumers.
    if (result != QueryOpenResult::kDeferred && viz) {
      viz_queries_[segment.viz.id].fallback = true;
      segment.viz = {};
    }
    return;
  }
  segment.segment_active = true;
  if (report) {
    segment.segment_pending_begin = false;
  }
}

// Closes the active host segment without ending the report.
// BeginQuery/EndQuery can't cross D3D12 command list or Vulkan render pass
// boundaries. The result accumulates across all pieces.
void CommandProcessor::CloseQuerySegment() {
  ActiveQuerySegment& segment = active_segment_;
  if (!segment.segment_active) {
    return;
  }
  uint64_t submission = 0;
  const bool closed = CloseQuery(segment.report ? zpd_current_report_.handle : kInvalidReportHandle,
                                 segment.viz, submission);
  if (segment.report && closed) {
    zpd_current_report_.pending_segments++;
    zpd_current_report_.last_segment_end_submission = submission;
  }
  if (segment.viz.generation != kInvalidVIZGeneration) {
    VIZQuery& query = viz_queries_[segment.viz.id];
    if (closed) {
      ++query.pending_segments;
      query.last_segment_end_submission = submission;
      ++viz_pending_resolves_;
    } else {
      // The segment is lost but its draws ran, so the query stays visible.
      query.fallback = true;
    }
  }
  // The report resumes at the next opportunity if this segment counted for
  // it, or if it was still waiting for one around a survey.
  const bool pending_begin = segment.report || segment.segment_pending_begin;
  segment = {};
  segment.segment_pending_begin = pending_begin;
}

void CommandProcessor::UpdateQuerySegment(uint32_t scale_area, bool count_total, bool survey) {
  ActiveQuerySegment& segment = active_segment_;
  const reg::PA_SC_VIZ_QUERY viz_query = register_file_->Get<reg::PA_SC_VIZ_QUERY>();
  const VIZQuery& viz_active = viz_queries_[viz_query.viz_query_id];
  const bool viz = REXCVAR_GET(occlusion_query_viz) && viz_query.viz_query_ena && viz_active.active;
  // Surveys are killed after hi-Z on hardware, so no report counts them.
  const bool report = !survey && segment.report_measuring();
  if (!segment.report && !report && !viz) {
    return;
  }
  count_total &= report;

  // Close the segment and start a fresh one for this draw when the draw scale
  // or hybrid Total counting changed in the middle of a report, when a report
  // would share a segment with surveys, or when a new ID would inherit earlier
  // draws. Later draws without the ID only err towards visible.
  if (segment.segment_active &&
      ((segment.report && ((segment.scale_area && segment.scale_area != scale_area) ||
                           segment.count_total != count_total)) ||
       segment.report != report ||
       (viz && !(segment.viz.id == viz_query.viz_query_id &&
                 segment.viz.generation == viz_active.generation)))) {
    CloseQuerySegment();
  }

  segment.scale_area = scale_area;
  segment.count_total = count_total;

  if (segment.segment_active) {
    return;
  }
  segment.survey = survey;
  segment.viz = {};
  if (viz) {
    segment.viz.id = viz_query.viz_query_id;
    segment.viz.generation = viz_active.generation;
  }
  OpenQuerySegment(false);
}

void CommandProcessor::OnZPDQueryResolved(ReportHandle report_handle,
                                          const XenosZPDReport& raw_counts, uint32_t scale_area) {
  ZPDReport* report = FindZPDReport(report_handle);
  if (!report) {
    return;
  }
  assert_true(report->pending_segments);
  --report->pending_segments;
  report->delta += raw_counts.Normalized(scale_area);
}

CommandProcessor::ZPDReport* CommandProcessor::FindZPDReport(ReportHandle report_handle) {
  if (report_handle == kInvalidReportHandle) {
    return nullptr;
  }
  if (zpd_current_report_.handle == report_handle) {
    return &zpd_current_report_;
  }
  if (!zpd_reports_.empty() && report_handle >= zpd_reports_.front().handle) {
    size_t index = size_t(report_handle - zpd_reports_.front().handle);
    if (index < zpd_reports_.size()) {
      assert_true(zpd_reports_[index].handle == report_handle);
      return &zpd_reports_[index];
    }
  }
  return nullptr;
}

void CommandProcessor::PrepareZPDForWait() {
  ReportHandle awaited_handle = kInvalidReportHandle;
  for (const ZPDReport& report : zpd_reports_) {
    if (report.awaited) {
      awaited_handle = report.handle;
      break;
    }
  }
  if (awaited_handle == kInvalidReportHandle) {
    return;
  }

  PollCompletedSubmission();
  PumpPendingRetire();

  // Draw-less queries still can't be written until the reports ahead resolve.
  ZPDReport* wait_report = FindZPDReport(awaited_handle);
  if (wait_report && !wait_report->pending_segments && zpd_reports_.front().pending_segments) {
    wait_report = &zpd_reports_.front();
  }
  if (!wait_report || !wait_report->pending_segments) {
    return;
  }
  if (AwaitQueryResolve(wait_report->handle, wait_report->last_segment_end_submission)) {
    PumpPendingRetire();
    return;
  }

  uint64_t now_ms = chrono::Clock::QueryHostUptimeMillis();
  if (!zpd_pending_retire_start_ms_) {
    zpd_pending_retire_start_ms_ = now_ms;
    return;
  }
  if (now_ms - zpd_pending_retire_start_ms_ < kStrictZPDRetireDeadlineMs) {
    return;
  }

  ZPDReport& front = zpd_reports_.front();
  // Keep what resolved, with a floor of one so culling doesn't flash occluded.
  front.delta.z_pass = std::max<uint64_t>(front.delta.z_pass, 1);
  front.pending_segments = 0;
  front.forced = true;
  PumpPendingRetire();
}

void CommandProcessor::PollZPDForWait() {
  // The completed submission is otherwise only refreshed when a submission
  // begins, so results that landed in the meantime would wait for the guest's
  // next frame.
  PollCompletedSubmission();
  PumpPendingRetire();
}

void CommandProcessor::PumpPendingRetire() {
  bool rebase_needed = false;
  while (!zpd_reports_.empty()) {
    ZPDReport& front = zpd_reports_.front();
    if (front.pending_segments) {
      if (zpd_mode_ == ZPDMode::kStrict) {
        break;
      }
      // A stuck front report would block everything behind it.
      uint64_t now_ms = chrono::Clock::QueryHostUptimeMillis();
      if (!zpd_pending_retire_start_ms_) {
        zpd_pending_retire_start_ms_ = now_ms;
        break;
      }
      if (now_ms - zpd_pending_retire_start_ms_ < kFastZPDRetireDeadlineMs) {
        break;
      }
      front.delta.z_pass = std::max<uint64_t>(front.delta.z_pass, 1);
      front.pending_segments = 0;
      front.forced = true;
    }
    zpd_pending_retire_start_ms_ = 0;

    if (REXCVAR_GET(occlusion_query_log)) {
      LogRetiredZPDReport(front);
    }
    zpd_sample_counter_ += front.delta;
    if (front.speculative) {
      if (fast_zpd_report_cached_deltas_.size() >= kFastZPDCacheMaxEntries &&
          !fast_zpd_report_cached_deltas_.count(front.address)) {
        fast_zpd_report_cached_deltas_.clear();
      }
      fast_zpd_report_cached_deltas_[front.address] = front.delta;
    }
    if (!front.speculative) {
      WriteZPDReport(front.address, zpd_sample_counter_);
    } else if (front.speculative_value != zpd_sample_counter_) {
      WriteZPDReport(front.address, zpd_sample_counter_);
      rebase_needed = true;
    }
    if (front.awaited) {
      assert_true(zpd_awaited_report_count_);
      --zpd_awaited_report_count_;
    }
    zpd_reports_.pop_front();
  }

  if (rebase_needed) {
    XenosZPDReport running = zpd_sample_counter_;
    for (ZPDReport& report : zpd_reports_) {
      assert_true(report.speculative);
      running += report.speculative_delta;
      if (report.speculative_value != running) {
        WriteZPDReport(report.address, running);
        report.speculative_value = running;
      }
    }
    zpd_speculative_sample_counter_ = running;
  } else if (zpd_reports_.empty()) {
    zpd_speculative_sample_counter_ = zpd_sample_counter_;
  }
}

void CommandProcessor::LogRetiredZPDReport(const ZPDReport& report) {
  const uint64_t now_ms = chrono::Clock::QueryHostUptimeMillis();
  // Logging turned on after the event: no time for it.
  const uint64_t lag_ms = report.queued_ms ? now_ms - report.queued_ms : 0;
  if (REXCVAR_GET(occlusion_query_log) >= 2) {
    REXGPU_INFO(
        "Occlusion query log: report {} at {:08X}: {} samples passed, {} failed; retired after "
        "{} ms{}{}",
        report.handle, report.address, report.delta.z_pass, report.delta.z_fail, lag_ms,
        report.forced ? ", forced by a deadline (at least 1 sample)" : "",
        trace_playback_ ? fmt::format(", {} draws of the trace before it", report.trace_draws)
                        : std::string());
    return;
  }
  ZPDLogStats& stats = zpd_log_stats_;
  if (!stats.window_start_ms) {
    stats.window_start_ms = now_ms;
  }
  ++stats.reports;
  stats.zero += report.delta.z_pass == 0;
  stats.forced += report.forced;
  stats.lag_sum_ms += lag_ms;
  stats.lag_max_ms = std::max(stats.lag_max_ms, lag_ms);
  if (now_ms - stats.window_start_ms < 5000) {
    return;
  }
  REXGPU_INFO(
      "Occlusion query log: {} reports in {:.1f} s, {} with no sample passed, {} forced by a "
      "deadline; retired {:.1f} ms after the event on average, at most {} ms",
      stats.reports, double(now_ms - stats.window_start_ms) / 1000.0, stats.zero, stats.forced,
      double(stats.lag_sum_ms) / double(stats.reports), stats.lag_max_ms);
  stats = {};
  stats.window_start_ms = now_ms;
}

void CommandProcessor::RetireZPDReportsForTrace() {
  if (!REXCVAR_GET(occlusion_query_log) || zpd_mode_ == ZPDMode::kFake ||
      zpd_force_fake_fallback_) {
    return;
  }
  // The queued reports in order, each waited for (the report still open,
  // without its event, isn't one of them). A report whose results can't be
  // waited for retires as the deadline does it.
  while (!zpd_reports_.empty()) {
    ZPDReport& front = zpd_reports_.front();
    if (front.pending_segments &&
        !AwaitQueryResolve(front.handle, front.last_segment_end_submission)) {
      ZPDReport* report = FindZPDReport(front.handle);
      if (report && report->pending_segments) {
        report->delta.z_pass = std::max<uint64_t>(report->delta.z_pass, 1);
        report->pending_segments = 0;
        report->forced = true;
      }
    }
    size_t count = zpd_reports_.size();
    PumpPendingRetire();
    if (zpd_reports_.size() >= count) {
      break;
    }
  }
}

}  // namespace rex::graphics
