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

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/graphics/frame_stats.h>
#include <rex/graphics/register_draw.h>
#include <rex/graphics/register_file.h>
#include <rex/graphics/register_groups.h>
#include <rex/graphics/tiled_draw_survey.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/trace_writer.h>
#include <rex/graphics/title_scene.h>
#include <rex/graphics/xenos.h>
#include <rex/graphics/xenos_zpd_report.h>
#include <rex/memory.h>
#include <rex/memory/ring_buffer.h>
#include <rex/system/xthread.h>
#include <rex/thread.h>
#include <rex/ui/presenter.h>

namespace rex::stream {
class ByteStream;
}  // namespace rex::stream

namespace rex::graphics {

class GraphicsSystem;
class Shader;
class SharedMemory;

enum class ReadbackResolveMode {
  kDisabled,
  kFast,
  kSome,
  kFull,
};

// Occlusion queries - ZPD report mode.
enum class ZPDMode {
  kFake,     // Fake counter walk, no real GPU queries (fake)
  kFast,     // Real queries, speculative writes biased visible (fast)
  kFastAlt,  // Fast, but replays cached zero deltas too (fast-alt)
  kStrict,   // Real queries, waits before writeback (strict)
  kAsync,    // Real queries, writeback once resolved, never waits (async)
};

ZPDMode GetZPDMode();

// Shared pool capacity for D3D12 and Vulkan.
constexpr uint32_t kQueryPoolCapacity = 8192;

// Contiguous range of query indices for batched resolve/copy operations.
struct ResolveRange {
  uint32_t start;
  uint32_t count;
};

// Clock backstop for strict retire, triggered on the first failed guest wait.
constexpr uint64_t kStrictZPDRetireDeadlineMs = 2;
// The fast modes only need to keep queue growth in check.
constexpr uint64_t kFastZPDRetireDeadlineMs = 250;

// Cap for the fast-mode cached delta map.  Games reuse a small set of report
// addresses so this should never be hit, but prevents unbounded growth if a
// title cycles through unique addresses.  Clearing the cache has no
// correctness impact - it only removes speculative writeback hints.
constexpr size_t kFastZPDCacheMaxEntries = 1024;

struct SwapState {
  // Lock must be held when changing data in this structure.
  std::mutex mutex;
  // Dimensions of the framebuffer textures. Should match window size.
  uint32_t width = 0;
  uint32_t height = 0;
  // Current front buffer, being drawn to the screen.
  uintptr_t front_buffer_texture = 0;
  // Current back buffer, being updated by the CP.
  uintptr_t back_buffer_texture = 0;
  // Backend data
  void* backend_data = nullptr;
  // Whether the back buffer is dirty and a swap is pending.
  bool pending = false;
};

enum class SwapMode {
  kNormal,
  kIgnored,
};

enum class GammaRampType {
  kUnknown = 0,
  kTable,
  kPWL,
};

class CommandProcessor {
 public:
  enum class SwapPostEffect {
    kNone,
    kFxaa,
    kFxaaExtreme,
    // SMAA 1x (thirdparty/smaa), high preset.
    kSmaa,
  };

  CommandProcessor(GraphicsSystem* graphics_system, system::KernelState* kernel_state);
  virtual ~CommandProcessor();

  uint32_t counter() const { return counter_; }
  void increment_counter() { counter_++; }
  // Called after the guest's vblank interrupt handler has run.
  void OnVblankDispatched() { vblank_event_->Set(); }

  Shader* active_vertex_shader() const { return active_vertex_shader_; }
  Shader* active_pixel_shader() const { return active_pixel_shader_; }

  virtual bool Initialize();
  virtual void Shutdown();

  // The backend's name in the window title (for example "Direct3D 12 - RTV/DSV"
  // and the draw resolution scale). Empty: the graphics system's own name is
  // shown. Virtual so a graphics system can ask any command processor, its own
  // or a title plugin's (docs/gpu-plugins.md).
  virtual std::string GetWindowTitleText() const { return std::string(); }

  void CallInThread(std::function<void()> fn);

  // Ordered register/draw batches (register_draw.h), carried in the stream.
  // Implemented by the common processor; custom plugins may opt out.
  virtual uint32_t GetRegisterDrawProtocolVersion() const { return draw::kVersion; }
  bool QueryRegisterDrawStats(uint64_t* values, uint32_t count) const {
    if (!values || count < 3) return false;
    values[0] = register_draw_consumed_.load(std::memory_order_relaxed);
    values[1] = register_draw_completed_.load(std::memory_order_relaxed);
    values[2] = register_draw_rejected_.load(std::memory_order_relaxed);
    return true;
  }
  // Title scene markers (title_scene.h): titles negotiate the version before
  // emitting them. The stream, rather than CallInThread, provides ordering
  // with state, queries and fences.
  virtual uint32_t GetTitleSceneProtocolVersion() const { return 0; }
  title::SceneStats GetTitleSceneStats() const {
    return {title_scene_consumed_.load(std::memory_order_relaxed),
            title_scene_completed_.load(std::memory_order_relaxed),
            title_scene_failed_.load(std::memory_order_relaxed),
            title_scene_views_accepted_.load(std::memory_order_relaxed),
            title_scene_last_view_source_.load(std::memory_order_relaxed)};
  }
  // A backend's consumer verified and used a kView marker.
  void NoteTitleSceneViewAccepted(uint64_t source_hash) {
    title_scene_last_view_source_.store(source_hash, std::memory_order_relaxed);
    title_scene_views_accepted_.fetch_add(1, std::memory_order_relaxed);
  }
  virtual bool OnTitleSceneMarker(const title::SceneMarker&) { return false; }

  virtual void ClearCaches();

  // Requests a change of the draw resolution scale while the title is running.
  // Callable from any thread and cheap: it only records the request (replacing
  // an older one not applied yet). The command processor applies it between two
  // guest frames by recreating everything that depends on the scale (render
  // targets and the EDRAM buffer, the texture cache with the resolved textures,
  // translated shaders and pipelines), which causes a hitch, and the contents
  // of render targets and resolved textures are lost. If the new scale can't be
  // set up (not enough memory, for instance), 1x is used instead. With
  // force_rebuild, everything is recreated even if the scale stays the same.
  // Changing draw_resolution_scale_x, draw_resolution_scale_y or
  // resolution_scale requests the scale they configure (rexglue PR #524,
  // cod3 0014).
  static void RequestDrawResolutionScale(uint32_t x, uint32_t y, bool force_rebuild = false);
  virtual void InvalidateGpuMemory();

  // "Desired" is for the external thread managing the post-processing effect.
  SwapPostEffect GetDesiredSwapPostEffect() const { return swap_post_effect_desired_; }
  void SetDesiredSwapPostEffect(SwapPostEffect swap_post_effect);
  // Implementations must not make assumptions that the front buffer will
  // necessarily be a resolve destination - it may be a texture generated by any
  // means like written to by the CPU or loaded from a file (the disclaimer
  // screen right in the beginning of 4D530AA4 is not a resolved render target,
  // for instance).
  virtual void IssueSwap(uint32_t frontbuffer_ptr, uint32_t frontbuffer_width,
                         uint32_t frontbuffer_height) = 0;

  // May be called not only from the command processor thread when the command
  // processor is paused, and the termination of this function may be explicitly
  // awaited.
  virtual void InitializeShaderStorage(const std::filesystem::path& cache_root, uint32_t title_id,
                                       bool blocking,
                                       std::function<void()> completion_callback = nullptr);

  void InitializeRingBuffer(uint32_t ptr, uint32_t size_log2);
  void EnableReadPointerWriteBack(uint32_t ptr, uint32_t block_size_log2);

  void UpdateWritePointer(uint32_t value);

  // Records the next frame into a trace in root_path, starting at the next
  // swap. Callable from any thread; ignored while a trace is being recorded.
  void RequestFrameTrace(const std::filesystem::path& root_path);

  // Trace playback, on the command processor thread.
  // data: the packet dwords, big-endian.
  void ExecutePacket(const void* data, uint32_t count);
  // Makes waits on registers or memory pass at once: what the guest would
  // have written during the wait isn't in a trace.
  // trace_replay_draw_limit: the last draw a limited replay draws, its
  // shaders, targets and textures, logged.
  void LogTraceLimitDraw(uint32_t draw_index, reg::VGT_DRAW_INITIATOR vgt_draw_initiator);
  void set_trace_playback(bool trace_playback) {
    trace_playback_ = trace_playback;
    if (trace_playback) {
      trace_playback_draws_ = 0;
    }
  }
  // Draws (not copies) the playback met, run or skipped by
  // trace_replay_draw_limit.
  uint32_t trace_playback_draws() const { return trace_playback_draws_; }
  // occlusion_query_log: the replayed frame's occlusion query reports
  // retired (and logged) before the replay ends, waiting for the GPU.
  void RetireZPDReportsForTrace();
  virtual void TracePlaybackWroteMemory(uint32_t base_ptr, uint32_t length) = 0;
  void RestoreRegisters(uint32_t first_register, const uint32_t* values, uint32_t count);
  void RestoreGammaRamp(const reg::DC_LUT_30_COLOR* table_256_entry,
                        const reg::DC_LUT_PWL_DATA* pwl_rgb, uint32_t rw_component);
  void RestoreShader(xenos::ShaderType shader_type, const uint32_t* ucode_big_endian,
                     uint32_t dword_count);
  // Not done by default: the trace is drawn over empty EDRAM.
  virtual void RestoreEdramSnapshot(const void* snapshot, uint32_t size) {
    (void)snapshot;
    (void)size;
  }

  bool is_paused() const { return paused_; }
  void Pause();
  void Resume();

  bool Save(::rex::stream::ByteStream* stream);
  bool Restore(::rex::stream::ByteStream* stream);

 protected:
  struct IndexBufferInfo {
    xenos::IndexFormat format = xenos::IndexFormat::kInt16;
    xenos::Endian endianness = xenos::Endian::kNone;
    uint32_t count = 0;
    uint32_t guest_base = 0;
    size_t length = 0;
  };

  void WorkerThreadMain();
  // Writes the state the frame starts with after the trace is opened. The
  // implementations add the EDRAM and the memory written by the GPU, which
  // aren't in guest memory, and must make the next uploads go to the trace.
  virtual void InitializeTrace();
  virtual bool SetupContext() = 0;
  virtual void ShutdownContext() = 0;

  virtual void WriteRegister(uint32_t index, uint32_t value);
  uint32_t ReadRegisterValue(uint32_t index) const;
  virtual void WriteRegistersFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers);
  virtual void WriteRegisterRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                          uint32_t num_registers);
  // Whether a write to the register only stores its value: a known register
  // outside the shader constant blocks that WriteRegister does nothing else for
  // (not the scratch registers, COHER_STATUS_HOST or the gamma ramp). Backend
  // WriteRegister overrides handle only the constant blocks; one that handles
  // another register must take it out of this set.
  static bool IsPlainRegister(uint32_t index);
  // Stores a range made only of plain registers straight from the ring, if it
  // does not reach the ring's end. Returns false, reading nothing, otherwise.
  bool WritePlainRangeFromRing(memory::RingBuffer* ring, uint32_t base, uint32_t count);
  void WriteALURangeFromRing(memory::RingBuffer* ring, uint32_t base, uint32_t num_registers);
  void WriteFetchRangeFromRing(memory::RingBuffer* ring, uint32_t base, uint32_t num_registers);
  void WriteBoolRangeFromRing(memory::RingBuffer* ring, uint32_t base, uint32_t num_registers);
  void WriteLoopRangeFromRing(memory::RingBuffer* ring, uint32_t base, uint32_t num_registers);
  void WriteREGISTERSRangeFromRing(memory::RingBuffer* ring, uint32_t base, uint32_t num_registers);
  void WriteALURangeFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers);
  void WriteFetchRangeFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers);
  void WriteBoolRangeFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers);
  void WriteLoopRangeFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers);
  void WriteREGISTERSRangeFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers);

  // The gamma ramps the presenter applies: the guest's own, composed with the
  // display output transfer (display_output_transfer, command_processor.cpp).
  const reg::DC_LUT_30_COLOR* gamma_ramp_256_entry_table() const;
  const reg::DC_LUT_PWL_DATA* gamma_ramp_pwl_rgb() const;
  virtual void OnGammaRamp256EntryTableValueWritten() {}
  virtual void OnGammaRampPWLValueWritten() {}
  // The guest wrote a ramp value: the composed ramp is made again, then the
  // backend is told (the virtuals above).
  void GammaRamp256EntryTableValueWritten();
  void GammaRampPWLValueWritten();
  // At a swap: takes a changed display_output_transfer.
  void UpdateDisplayOutputTransfer();

  virtual void MakeCoherent();
  virtual void PrepareForWait();
  virtual void ReturnFromWait();

  virtual void PollCompletedSubmission() {}

  // Used by strict ZPD to distinguish normal in flight latency from a
  // genuinely stuck report.
  virtual uint64_t GetCompletedSubmission() const { return 0; }

  uint32_t ExecutePrimaryBuffer(uint32_t start_index, uint32_t end_index);
  virtual void OnPrimaryBufferEnd() {}
  // Guest memory that later commands read may have changed: new commands from
  // the guest, a wait for a value the guest writes, or a packet that writes
  // memory (see SharedMemory::AdvanceHotPageSyncPoint).
  virtual void OnGuestMemorySyncPoint() {}
  // For the upload statistics of frame_stats_interval.
  virtual SharedMemory* GetSharedMemoryForStats() const { return nullptr; }
  // frame_stats_interval: adds what the renderer counted since the last call
  // to `counters` and starts counting again (sets `reported`). Called at the
  // end of each window, and once when the statistics are switched on to drop
  // what came before. Command processor thread.
  virtual void CollectRendererFrameCounters(RendererFrameCounters& counters) {}
  // frame_stats_interval is on (as of the last swap): renderers time their
  // command buffers on the graphics card only then.
  bool frame_stats_enabled() const { return frame_stats_enabled_; }

  // TODO(boma): Add tracking for EVENT_WRITE_EXT reports.
  using ReportHandle = uint64_t;
  static constexpr ReportHandle kInvalidReportHandle = 0;

  enum class QueryOpenResult {
    kOpened,
    kDeferred,
    kPoolExhausted,
    kFailed,
  };

  // One EVENT_WRITE_ZPD. Measures the host query segments since the previous
  // report and owes the guest one write of the running counter. Reports
  // retire strictly in stream order.
  struct ZPDReport {
    ReportHandle handle = kInvalidReportHandle;
    // Set by the event that ends the measurement.
    uint32_t address = 0;
    // Guest sample counts. Each segment is normalized by its own scale area
    // when it resolves.
    XenosZPDReport delta;
    // Submission containing the most recently closed segment's resolve.
    uint64_t last_segment_end_submission = 0;
    uint32_t pending_segments = 0;
    // Fast modes write a guess at event time and correct it on retire.
    // The guessed delta is kept so later guesses can be re-based.
    XenosZPDReport speculative_value;
    XenosZPDReport speculative_delta;
    bool speculative = false;
    // For strict and async, when a report holds the D3D sentinel.
    // Only these are worth blocking a wait for.
    bool awaited = false;
    // Retired without all of its host results (a deadline): the count has a
    // floor of one sample.
    bool forced = false;
    // occlusion_query_log: when the event came (uptime in ms), and in a trace
    // replay the draws before it.
    uint64_t queued_ms = 0;
    uint32_t trace_draws = 0;
  };

  static constexpr uint64_t kInvalidVIZGeneration = 0;
  struct VIZQueryHandle {
    uint32_t id = 0;
    uint64_t generation = kInvalidVIZGeneration;
  };

  // Host query segment open for the ZPD report and/or VIZ ID currently being
  // measured. Both read the same resolve.
  struct ActiveQuerySegment {
    uint32_t scale_area = 0;
    bool segment_active = false;
    bool segment_pending_begin = false;
    bool count_total = false;
    bool hybrid = false;
    bool report = false;
    VIZQueryHandle viz;
    bool survey = false;
    bool report_measuring() const { return segment_pending_begin || (segment_active && report); }
  };

  virtual void EnsureQueryResources() {}
  virtual void ShutdownQueryResources() {}

  virtual bool IsQueryPoolReady() const { return false; }
  virtual bool CanOpenQuery() const { return true; }

  // Backend acquires a pool slot for the consumers in active_segment_,
  // records BeginQuery, tracks it internally.
  virtual QueryOpenResult OpenQuery(bool can_close_submission) { return QueryOpenResult::kFailed; }
  // Backend records EndQuery, queues a resolve for the active slot and the
  // VIZ predicate if there's a VIZ consumer. report_handle is invalid without
  // a report consumer.
  virtual bool CloseQuery(ReportHandle report_handle, const VIZQueryHandle& viz,
                          uint64_t& out_submission) {
    return false;
  }
  // Backend drains completed resolves and calls OnZPDQueryResolved and
  // OnVIZQueryResolved for each.
  virtual void PumpQueryResolves() {}
  // Backend waits for all pending segments of report_handle to resolve.
  virtual bool AwaitQueryResolve(ReportHandle report_handle, uint64_t wait_for_submission) {
    return false;
  }

  // Queues the current interval at report_address and starts the next one.
  void QueueZPDReport(uint32_t report_address);
  // Opens a new host query segment when CanOpenQuery is true.
  void OpenQuerySegment(bool can_close_submission);
  // Closes the current segment at a submission or render pass boundary.
  // The report and VIZ ID stay open and a new segment will open at the next
  // opportunity.
  void CloseQuerySegment();
  void EndZPDFrame() {
    CloseQuerySegment();
    active_segment_.segment_pending_begin = false;
  }
  // Splits the open segment when the draw scale or hybrid query Total counting
  // changes so each segment normalizes with one scale and counts one set of
  // draws, and when the VIZ ID or survey state changes. Also opens a pending
  // segment, once per draw.
  void UpdateQuerySegment(uint32_t scale_area, bool count_total, bool survey);

  // Called by backends when a host query resolve completes.
  // Accumulates the normalized sample counts into the report.
  void OnZPDQueryResolved(ReportHandle report_handle, const XenosZPDReport& raw_counts,
                          uint32_t scale_area);
  // Queued or current report, nullptr once retired. Handles are issued in
  // order, so the queue is indexed by the front handle.
  ZPDReport* FindZPDReport(ReportHandle report_handle);
  // Handles a strict report the guest is waiting on while the ring is empty.
  void PrepareZPDForWait();
  // Async: retires what resolved while the ring is empty, without blocking.
  void PollZPDForWait();
  // Called from PrepareForWait and submission boundaries so retired reports
  // reach the guest before it loops again. Fast modes give up on a stuck front
  // report after kFastZPDRetireDeadlineMs.
  void PumpPendingRetire();
  // Guest writeback.
  void WriteZPDReport(uint32_t report_address, const XenosZPDReport& value) {
    value.WriteTo(memory_->TranslatePhysical<xenos::xe_gpu_depth_sample_counts*>(report_address));
  }
  void ResetZPDState() {
    zpd_mode_ = GetZPDMode();
    active_segment_ = {};
    zpd_next_report_handle_ = 1;
    zpd_current_report_ = {};
    zpd_reports_.clear();
    zpd_awaited_report_count_ = 0;
    fast_zpd_report_cached_deltas_.clear();
    zpd_sample_counter_ = {};
    zpd_speculative_sample_counter_ = {};
    fake_zpd_sample_count_ = 0;
    zpd_pending_retire_start_ms_ = 0;
    zpd_force_fake_fallback_ = false;
  }

  // VIZ_QUERY has the scan converter track 64 query IDs. An ID is visible when
  // its geometry is still potentially visible after hi-Z. Without any
  // hierarchical state, we get answers from the survey's query segment instead.
  // Draws carrying a VIZ token then get predicated on the GPU. Anything
  // unmeasured, for whatever reason, stays visible.
  struct VIZQuery {
    uint64_t generation = kInvalidVIZGeneration;
    uint32_t pending_segments = 0;
    bool resolved = true;
    bool visible = true;
    bool active = false;
    // Survey reached the backend during this generation.
    bool surveyed = false;
    // OR of the resolved segments for this generation.
    bool accumulated_visible = false;
    // Something went wrong while measuring; this doesn't mean not-visible.
    bool fallback = false;
    uint64_t last_segment_end_submission = 0;
    // The backend has a survey result ready to use for predication.
    bool predicate_armed = false;
    // Once the predicate no longer covers the full unresolved query,
    // later segments can't make it exact again.
    bool predicate_blocked = false;
  };

  // Surveys ride the query segments as a consumer, see ActiveQuerySegment.
  void BeginVIZQuery(uint32_t id);
  void EndVIZQuery(uint32_t id);
  // Backend calls this for every draw under an active ID. Measured only if it
  // ran inside a segment carrying the ID.
  void OnVIZSurveyDraw(bool measured);
  // Backend reports a resolved segment here.
  void OnVIZQueryResolved(uint32_t id, uint64_t generation, bool visible);
  // Whether a draw with a VIZ token runs. If it does, viz_draw_predicate_
  // is set when the backend has to predicate it. Memexport and copy draws
  // pass through untouched, since a cull or a predicate would lose their side
  // effects.
  bool PrepareVIZDraw(uint32_t token);
  // Backend waits for the submission holding a VIZ segment's resolve.
  virtual void AwaitVIZQueryResolve(uint64_t wait_for_submission) {}

  // The backend stages a survey's result into its predicate buffer while the
  // generation can still use it, and arms or blocks the ID accordingly.
  bool CanArmVIZPredicate(uint32_t id, uint64_t generation) const {
    const VIZQuery& query = viz_queries_[id];
    return query.generation == generation && !query.predicate_armed && !query.predicate_blocked;
  }
  void ArmVIZPredicate(uint32_t id, uint64_t generation) {
    VIZQuery& query = viz_queries_[id];
    assert_true(query.generation == generation);
    assert_false(query.predicate_armed);
    assert_false(query.predicate_blocked);
    query.predicate_armed = true;
  }
  void BlockVIZPredicate(uint32_t id, uint64_t generation) {
    VIZQuery& query = viz_queries_[id];
    assert_true(query.generation == generation);
    query.predicate_armed = false;
    query.predicate_blocked = true;
  }
  // Whether the draw being issued runs under an armed predicate.
  bool IsVIZPredicateArmed() const {
    return viz_draw_predicate_.generation != kInvalidVIZGeneration &&
           viz_queries_[viz_draw_predicate_.id].predicate_armed;
  }
  void ResetVIZState() {
    active_segment_.viz = {};
    viz_draw_predicate_ = {};
    viz_pending_resolves_ = 0;
    for (VIZQuery& query : viz_queries_) {
      query = {};
    }
  }
  void ExecuteIndirectBuffer(uint32_t ptr, uint32_t length);
  bool ExecutePacket(memory::RingBuffer* reader);
  bool DispatchPacket(memory::RingBuffer* reader, uint32_t packet);
  // DispatchPacket timing the packet for gpu_pm4_survey.
  bool DispatchPacketSurveyed(memory::RingBuffer* reader, uint32_t packet);
  bool ExecutePacketTraced(memory::RingBuffer* reader, uint32_t packet);
  void OnTraceSwap();
  bool ExecutePacketType0(memory::RingBuffer* reader, uint32_t packet);
  bool ExecutePacketType1(memory::RingBuffer* reader, uint32_t packet);
  bool ExecutePacketType2(memory::RingBuffer* reader, uint32_t packet);
  bool ExecutePacketType3(memory::RingBuffer* reader, uint32_t packet);
  bool ExecutePacketType3_ME_INIT(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_NOP(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_INTERRUPT(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_XE_SWAP(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_INDIRECT_BUFFER(memory::RingBuffer* reader, uint32_t packet,
                                          uint32_t count);
  bool ExecutePacketType3_WAIT_REG_MEM(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_REG_RMW(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_REG_TO_MEM(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_MEM_WRITE(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_COND_WRITE(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_EVENT_WRITE(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_EVENT_WRITE_SHD(memory::RingBuffer* reader, uint32_t packet,
                                          uint32_t count);
  bool ExecutePacketType3_EVENT_WRITE_EXT(memory::RingBuffer* reader, uint32_t packet,
                                          uint32_t count);
  bool ExecutePacketType3_EVENT_WRITE_ZPD(memory::RingBuffer* reader, uint32_t packet,
                                          uint32_t count);
  bool ExecutePacketType3Draw(memory::RingBuffer* reader, uint32_t packet, const char* opcode_name,
                              uint32_t viz_query_condition, uint32_t count_remaining);
  bool ExecuteRegisterDraw(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  std::atomic<uint64_t> register_draw_consumed_{0}, register_draw_completed_{0}, register_draw_rejected_{0};
  bool ExecuteTitleScene(memory::RingBuffer* reader, uint32_t count);
  std::atomic<uint64_t> title_scene_consumed_{0}, title_scene_completed_{0}, title_scene_failed_{0};
  std::atomic<uint64_t> title_scene_views_accepted_{0}, title_scene_last_view_source_{0};
  bool ExecutePacketType3_DRAW_INDX(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_DRAW_INDX_2(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_SET_CONSTANT(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_SET_CONSTANT2(memory::RingBuffer* reader, uint32_t packet,
                                        uint32_t count);
  bool ExecutePacketType3_LOAD_ALU_CONSTANT(memory::RingBuffer* reader, uint32_t packet,
                                            uint32_t count);
  bool ExecutePacketType3_SET_SHADER_CONSTANTS(memory::RingBuffer* reader, uint32_t packet,
                                               uint32_t count);
  bool ExecutePacketType3_IM_LOAD(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_IM_LOAD_IMMEDIATE(memory::RingBuffer* reader,

                                            uint32_t packet, uint32_t count);
  bool ExecutePacketType3_INVALIDATE_STATE(memory::RingBuffer* reader, uint32_t packet,
                                           uint32_t count);
  bool ExecutePacketType3_VIZ_QUERY(memory::RingBuffer* reader, uint32_t packet, uint32_t count);

  virtual Shader* LoadShader(xenos::ShaderType shader_type, uint32_t guest_address,
                             const uint32_t* host_address, uint32_t dword_count) = 0;

  virtual bool IssueDraw(xenos::PrimitiveType prim_type, uint32_t index_count,
                         IndexBufferInfo* index_buffer_info, bool major_mode_explicit) = 0;
  virtual bool IssueCopy() = 0;

  // "Actual" is for the command processor thread, to be read by the
  // implementations.
  SwapPostEffect GetActualSwapPostEffect() const { return swap_post_effect_actual_; }

  // Shared readback resolve mode with backend legacy-flag alias support.
  ReadbackResolveMode GetReadbackResolveMode(bool legacy_readback_resolve_enabled) const;
  // Key of the resolve readback buffers of the current copy: the written range, plus whether
  // the copy is from depth or color and its destination format. A range that one pass resolves
  // every frame (a depth buffer) and another pass resolves once for the CPU to read (a color
  // image) then has a buffer per pass, so the rare copy is a first-seen key: "some" copies it
  // back, and "fast" does not hand the CPU the other pass's data of the previous resolve.
  uint64_t GetReadbackResolveKey(uint32_t written_address, uint32_t written_length) const;
  // Shared memexport readback enable state with backend legacy-flag override support.
  bool IsReadbackMemexportEnabled(bool legacy_backend_flag) const;

  // How many bytes of a resolve readback_resolve copies back: all of them, or
  // at a draw resolution scale the whole 32x32 tiles the downscale handles
  // (pixel_size_log2_out gets its texel size). 0 when it can't be copied back.
  static uint32_t GetResolveReadbackLength(uint32_t written_address, uint32_t written_length,
                                           reg::RB_COPY_DEST_INFO copy_dest_info, bool is_scaled,
                                           uint32_t& pixel_size_log2_out);

  // readback_resolve_cpu_reads_only: for the implementations, on the command
  // processor thread, after a resolve readback_resolve would copy back:
  // whether to copy it back now. Only destinations the guest has accessed
  // since they were first resolved to are. Any other one is read-watched
  // (rex/system/xmemory_read_watch.h): its first access waits while it is
  // copied back on the spot (ReadBackResolvesNow), and from then on it is
  // copied back after each resolve like before. `length` is what the copy
  // covers (GetResolveReadbackLength); buffer_key (GetReadbackResolveKey),
  // pixel_size_log2 and is_scaled are kept for that later copy.
  bool ShouldReadbackResolve(uint32_t physical_address, uint32_t length, uint64_t buffer_key,
                             uint32_t pixel_size_log2, bool is_scaled);

  // A resolve destination a guest thread is waiting for.
  struct ResolveFetch {
    uint32_t address;  // Physical.
    uint32_t length;
    // From its last resolve (ShouldReadbackResolve).
    uint64_t buffer_key;
    uint32_t pixel_size_log2;
    bool scaled;
    uint64_t serial;
    bool in_progress;  // Being copied back by the command processor thread.
    bool cancelled;    // The waiting thread gave up: don't write guest memory.
    // readback_resolve_full_deferred: the copy recorded at the destination's
    // last resolve has what the access needs; it is only waited for.
    bool deferred;
  };
  // For the implementations, on the command processor thread: copies resolve
  // destinations from the GPU's memory to host memory now, waiting for the
  // GPU. data_out gets a pointer to each one's bytes (nullptr where that
  // failed), valid until the next submission. Implementations that can't do
  // this return false from CanReadBackResolvesNow; every resolve is copied
  // back then.
  virtual bool CanReadBackResolvesNow() const { return false; }
  virtual void ReadBackResolvesNow(const ResolveFetch* /* fetches */, size_t count,
                                   std::vector<const uint8_t*>& data_out) {
    data_out.assign(count, nullptr);
  }
  // readback_resolve full with readback_resolve_full_deferred: for the
  // implementations, on the command processor thread, once a resolve's copy
  // back (all of it, or `pieces` of it) is recorded but not waited for:
  // whether the guest gets it at its next access to the destination instead
  // of now. The command processor thread then doesn't wait for the GPU at
  // the resolve; the access waits for the copy (CompleteDeferredReadbacks),
  // which has usually finished by then. False: copy it back now, as before.
  bool DeferResolveReadback(uint32_t physical_address, uint32_t length, bool all,
                            const std::vector<std::pair<uint32_t, uint32_t>>& pieces);
  // For the implementations that defer: waits for the copies recorded at
  // each fetched destination's last resolve and gives each one's bytes
  // (nullptr where it has none: that one is copied back the usual way).
  virtual bool CanDeferResolveReadbacks() const { return false; }
  virtual void CompleteDeferredReadbacks(const ResolveFetch* /* fetches */, size_t count,
                                         std::vector<const uint8_t*>& data_out) {
    data_out.assign(count, nullptr);
  }
  // For the implementations, after a resolve ShouldReadbackResolve said to
  // copy back: copies the resolve's bytes (`data`, `length` of them) into
  // guest memory at `physical_address`, all of them or, for a destination in
  // pieces (readback_resolve_cpu_pages_only), the pieces the guest reads.
  // Returns how many bytes were copied.
  uint64_t CopyResolveToGuest(uint32_t physical_address, uint32_t length, const uint8_t* data);
  // The same in two steps, for an implementation that also copies only the
  // pieces from the GPU: which pieces (offset, length) a resolve's copy back
  // is, or true for all of it; then the copy of those.
  bool GetResolveCopyPieces(uint32_t physical_address, uint32_t length,
                            std::vector<std::pair<uint32_t, uint32_t>>& pieces);
  uint64_t CopyResolvePiecesToGuest(uint32_t physical_address, uint32_t length,
                                    const uint8_t* data, bool all,
                                    const std::vector<std::pair<uint32_t, uint32_t>>& pieces);

  // Copies back the resolves guest threads are waiting for. On the command
  // processor thread between packets and while it waits; cheap when none.
  void ProcessResolveFetches() {
    if (resolve_fetch_requested_.load(std::memory_order_acquire)) {
      ProcessResolveFetchesNow();
    }
  }

  // For the implementations, on the command processor thread at the end of a
  // frame: whether a RequestDrawResolutionScale request should be applied now,
  // taking it. A request is returned only once it has stayed the same for a
  // whole frame: the scale cvars are usually changed one after another, each
  // making a request, and the combinations in between shouldn't each rebuild.
  bool TakeDrawResolutionScaleRequest(uint32_t& x_out, uint32_t& y_out, bool& force_rebuild_out);

  memory::Memory* memory_ = nullptr;
  system::KernelState* kernel_state_ = nullptr;
  GraphicsSystem* graphics_system_ = nullptr;
  RegisterFile* register_file_ = nullptr;

  ZPDMode zpd_mode_ = ZPDMode::kFast;

  ReportHandle zpd_next_report_handle_ = 1;
  // The report the next event will end. No handle means nothing is measuring.
  ZPDReport zpd_current_report_;
  ActiveQuerySegment active_segment_{};
  bool query_segment_opening_ = false;
  // Reports owed to the guest, in stream order.
  std::deque<ZPDReport> zpd_reports_;
  // Strict reports containing the D3D sentinel the guest polls.
  uint32_t zpd_awaited_report_count_ = 0;

  // frame_stats_interval: time between guest swaps.
  FrameStats frame_stats_;
  uint64_t frame_stats_last_swap_tick_ = 0;
  bool frame_stats_enabled_ = false;
  // The current frame's host ticks in IssueDraw and its draws, while on; its
  // resolves (draws in the EDRAM copy mode) apart.
  uint64_t frame_stats_draw_ticks_ = 0;
  uint32_t frame_stats_draws_ = 0;
  uint64_t frame_stats_copy_ticks_ = 0;
  uint32_t frame_stats_copies_ = 0;
  // The command processor thread waiting, not working: on an empty ring (for
  // the guest to write commands) and in WAIT_REG_MEM (for a value the guest or
  // its interrupt handler writes, usually the frame flip). Near zero while the
  // frame is slower than the refresh: this thread is the critical path.
  uint64_t frame_stats_idle_ticks_ = 0;
  uint64_t frame_stats_wait_reg_ticks_ = 0;
  // The WAIT_REG_MEM time by what it polled (memory << 32 | address, the
  // reference and condition): which guest value the frame waits for.
  struct WaitTarget {
    uint64_t ticks = 0, waits = 0;
    uint32_t ref = 0, mask = 0, function = 0;
  };
  std::unordered_map<uint64_t, WaitTarget> frame_stats_wait_targets_;
  // The ticks above (draws, resolves, waits) summed since the start, never
  // reset: an indirect buffer spanning a swap still gets its share.
  uint64_t frame_stats_busy_ticks_total_ = 0;
  // gpu_indirect_buffer_survey (doc 21 Q11).
  IndirectBufferSurvey indirect_buffer_survey_;
  // gpu_pm4_survey (doc 21 NV1): set at swaps while frame_stats_interval is on.
  bool pm4_survey_active_ = false;
  Pm4PacketSurvey pm4_survey_;
  // gpu_register_group_survey (doc 21 Y14): set at swaps like pm4_survey_active_.
  bool register_group_survey_active_ = false;
  register_groups::RegisterGroupSurvey register_group_survey_;
  // gpu_tiled_draw_survey (doc 21 NV22): set at swaps like pm4_survey_active_.
  bool tiled_draw_survey_active_ = false;
  TiledDrawSurvey tiled_draw_survey_;
  // Whether the type 3 packet being executed has the predicate bit (passed the
  // bin check), for gpu_tiled_draw_survey.
  bool current_packet_predicated_ = false;

  // The retired counter advances as intervals retire. The speculative counter
  // tracks the latest queued report so fast modes can monotonically write
  // increasing values at EVENT_WRITE_ZPD, using each report's last retired
  // delta as its next speculative prediction.
  XenosZPDReport zpd_sample_counter_;
  XenosZPDReport zpd_speculative_sample_counter_;
  std::unordered_map<uint32_t, XenosZPDReport> fast_zpd_report_cached_deltas_;

  bool zpd_force_fake_fallback_ = false;
  uint32_t fake_zpd_sample_count_ = 0;

  // Uptime in ms when the current retire backstop was armed.
  uint64_t zpd_pending_retire_start_ms_ = 0;

  // occlusion_query_log: a retired report logged (2), or counted into the
  // summary logged every few seconds (1).
  void LogRetiredZPDReport(const ZPDReport& report);
  struct ZPDLogStats {
    uint64_t window_start_ms = 0;
    uint32_t reports = 0;
    uint32_t zero = 0;
    uint32_t forced = 0;
    uint64_t lag_sum_ms = 0;
    uint64_t lag_max_ms = 0;
  };
  ZPDLogStats zpd_log_stats_;

  // Set by the backend when resolution scale changes.
  uint32_t zpd_draw_resolution_scale_x_ = 1;
  uint32_t zpd_draw_resolution_scale_y_ = 1;

  // Scale area for the segment being closed.
  uint32_t GetZPDScaleArea() const {
    return active_segment_.scale_area ? active_segment_.scale_area
                                      : zpd_draw_resolution_scale_x_ * zpd_draw_resolution_scale_y_;
  }

  // Represents the 64 slots of SC_VIZ_QUERY_STATUS_0/1.
  std::array<VIZQuery, 64> viz_queries_{};
  // Predicate for the draw being issued, set by PM4.
  VIZQueryHandle viz_draw_predicate_{};
  // Segments with an unresolved VIZ consumer.
  uint32_t viz_pending_resolves_ = 0;

  std::atomic<bool> worker_running_;
  system::object_ref<system::XHostThread> worker_thread_;

  std::mutex pending_fns_mutex_;
  std::queue<std::function<void()>> pending_fns_;
  std::atomic<bool> has_pending_fns_{false};

  // MicroEngine binary from PM4_ME_INIT
  std::vector<uint32_t> me_bin_;

  uint32_t counter_ = 0;

  uint32_t primary_buffer_ptr_ = 0;
  uint32_t primary_buffer_size_ = 0;

  uint32_t read_ptr_index_ = 0;
  uint32_t read_ptr_update_freq_ = 0;
  uint32_t read_ptr_writeback_ptr_ = 0;
  // Set by EnableReadPointerWriteBack (a guest thread): the worker writes the
  // read pointer back at once, so the title sees the consumer's position
  // before the next burst (upstream rexglue PR #588).
  std::atomic<bool> read_ptr_writeback_publish_{false};
  // Writes read_ptr_index_ to the write-back address, if one is set. Worker
  // thread only.
  void PublishReadPointer();

  std::unique_ptr<rex::thread::Event> write_ptr_index_event_;
  // Set after each guest vblank interrupt: WAIT_REG_MEM sleeps on it, so a value
  // the interrupt handler changes (the swap and flip waits) ends the wait at once.
  std::unique_ptr<rex::thread::Event> vblank_event_;
  std::atomic<uint32_t> write_ptr_index_;

  // Some titles submit writes beyond the emulated register file range in PM4
  // packets. Preserve these values so dependent packet logic can still observe
  // them instead of dropping the write entirely.
  std::unordered_map<uint32_t, uint32_t> extended_register_values_;
  // gpu_plain_register_ranges, read at the start of each primary buffer burst.
  bool plain_register_ranges_ = false;

  uint64_t bin_select_ = 0xFFFFFFFFull;
  uint64_t bin_mask_ = 0xFFFFFFFFull;

  Shader* active_vertex_shader_ = nullptr;
  Shader* active_pixel_shader_ = nullptr;

  TraceWriter trace_writer_;
  // kClaimed: RequestFrameTrace is writing trace_frame_path_.
  enum class TraceState { kDisabled, kClaimed, kRequested, kRecording };
  std::atomic<TraceState> trace_state_ = TraceState::kDisabled;
  std::filesystem::path trace_frame_path_;
  bool trace_swap_executed_ = false;
  bool trace_playback_ = false;
  uint32_t trace_playback_draws_ = 0;
  std::vector<uint32_t> trace_packet_;

  bool paused_ = false;

  // By default (such as for tools), post-processing is disabled.
  // "Desired" is for the external thread managing the post-processing effect.
  SwapPostEffect swap_post_effect_desired_ = SwapPostEffect::kNone;
  SwapPostEffect swap_post_effect_actual_ = SwapPostEffect::kNone;

  // Set by backend command processors to their legacy memexport readback cvar
  // name (for explicit-override compatibility).
  const char* legacy_readback_memexport_cvar_name_ = nullptr;

 private:
  // The pending draw resolution scale request seen at the previous end of a
  // frame (packed, 0 if none).
  uint32_t draw_resolution_scale_request_seen_ = 0;

  // readback_resolve_cpu_reads_only (see ShouldReadbackResolve).
  struct ResolveDestination {
    uint32_t address;  // Physical.
    uint32_t length;
    // From its last resolve.
    uint64_t buffer_key;
    uint32_t pixel_size_log2;
    bool scaled;
    // Its copy for the guest's first access, 0 if none.
    uint64_t fetch_serial;
    // The guest has accessed it: copied back after each resolve.
    bool cpu_reads;
    bool cpu_reads_logged;
    // readback_resolve_cpu_pages_only: the 4 KB pieces of it the guest has
    // touched, a bit each from the one holding `address`. After each resolve
    // only these are copied back; the others stay watched, and touching one
    // brings in this resolve's data (one fetch per resolve) and adds it here.
    std::vector<uint64_t> read_chunks;
    uint32_t read_chunk_count;
    // The guest's copy of all of it holds the last resolve's data (a whole
    // copy or a fetch since that resolve): touching a watched piece then only
    // needs it unwatched.
    bool current;
    // Copied back whole after each resolve: pages-only is off, or the guest
    // has touched too much of it for pieces to pay.
    bool whole;
    // readback_resolve_full_deferred: the last resolve's copy back is
    // recorded but not in guest memory yet (all of it, or deferred_pieces as
    // (offset, length)); those pieces are watched, and the guest's next access
    // brings it in.
    bool deferred_pending;
    bool deferred_all;
    std::vector<std::pair<uint32_t, uint32_t>> deferred_pieces;
  };
  // The 4 KB pieces readback_resolve_cpu_pages_only works in.
  static constexpr uint32_t kResolveChunkShift = 12;
  // Marks the pieces of a destination that a touched physical range covers
  // as read; returns whether any was new.
  static bool MarkResolveChunksRead(ResolveDestination& destination, uint32_t physical_address,
                                    uint32_t length);
  // Watches the pieces of a destination the guest hasn't touched (for the
  // data of the resolve just made).
  void WatchUnreadResolveChunks(const ResolveDestination& destination);
  // Called by the memory system on the thread that touched a read-watched
  // page, with the global critical region locked once.
  static std::pair<uint32_t, uint32_t> ResolveReadCallbackThunk(
      void* context, std::unique_lock<std::recursive_mutex>& global_lock,
      uint32_t physical_address_start, uint32_t length);
  std::pair<uint32_t, uint32_t> ResolveReadCallback(
      std::unique_lock<std::recursive_mutex>& global_lock, uint32_t physical_address_start,
      uint32_t length);
  void ProcessResolveFetchesNow();
  // Writes a fetched destination into guest memory, the pages still
  // read-watched only (the others were written or freed since its resolve).
  void CopyResolveFetchToGuest(const ResolveFetch& fetch, const uint8_t* data);
  // The same for a deferred copy back: only the pieces it holds, which are
  // then no longer watched.
  void CopyDeferredReadbackToGuest(ResolveDestination& destination, const ResolveFetch& fetch,
                                   const uint8_t* data);
  // Stops a destination's deferred copy back that the guest never asked for
  // (a new resolve replaces it). Its pieces stay watched, for the new copy or
  // a fetch at the guest's next access.
  void DropDeferredReadback(ResolveDestination& destination);
  // Stops watching a range without counting it as the guest's access:
  // DisablePhysicalMemoryReadWatch calls the read callbacks first, this one
  // among them, which would mark its pieces read and, under
  // resolve_fetch_mutex_, wait on itself. The caller holds the global lock.
  void UnwatchResolveRangeQuietly(uint32_t physical_address, uint32_t length);
  // A destination is remembered while the guest may still access it; past
  // this many, new ones are copied back after every resolve like before.
  static constexpr size_t kMaxResolveDestinations = 256;
  // Guarded by the global critical region.
  std::vector<ResolveDestination> resolve_destinations_;
  // CopyResolveToGuest's pieces (offset, length), kept for their storage.
  std::vector<std::pair<uint32_t, uint32_t>> resolve_copy_runs_;
  void* resolve_read_callback_handle_ = nullptr;
  // Host thread ID of the command processor thread, which can't wait for
  // itself.
  std::atomic<uint32_t> worker_thread_id_{0};
  std::mutex resolve_fetch_mutex_;
  std::condition_variable resolve_fetch_cv_;
  // Queued and in progress; guarded by resolve_fetch_mutex_ (taken after the
  // global critical region, never before).
  std::vector<ResolveFetch> resolve_fetches_;
  uint64_t resolve_fetch_next_serial_ = 1;
  std::atomic<bool> resolve_fetch_requested_{false};
  std::atomic<uint32_t> resolve_read_callbacks_running_{0};
  // Set while UnwatchResolveRangeQuietly runs (under the global lock, which
  // every read callback runs under too): ResolveReadCallback returns at once.
  bool resolve_unwatching_quietly_ = false;
  // Command processor thread only.
  std::vector<ResolveFetch> resolve_fetch_batch_;
  std::vector<const uint8_t*> resolve_fetch_data_;
  std::vector<ResolveFetch> resolve_fetch_deferred_batch_;
  std::vector<const uint8_t*> resolve_fetch_deferred_data_;

  reg::DC_LUT_30_COLOR gamma_ramp_256_entry_table_[256] = {};
  reg::DC_LUT_PWL_DATA gamma_ramp_pwl_rgb_[128][3] = {};
  uint32_t gamma_ramp_rw_component_ = 0;
  // The ramps as presented (the guest's composed with the display output
  // transfer), made again from the guest's when one of them is out of date.
  // Command processor thread only.
  mutable reg::DC_LUT_30_COLOR display_gamma_ramp_256_entry_table_[256] = {};
  mutable reg::DC_LUT_PWL_DATA display_gamma_ramp_pwl_rgb_[128][3] = {};
  mutable bool display_gamma_ramp_256_entry_table_stale_ = true;
  mutable bool display_gamma_ramp_pwl_stale_ = true;
  bool display_output_bt1886_ = false;
};

}  // namespace rex::graphics
