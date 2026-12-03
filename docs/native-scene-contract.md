# Native scene contract (temporal inputs)

Native Vulkan only. Gives a title the inputs a temporal upscaler / frame generator needs
(FSR 3.1, XeSS SR, DLSS): owned scene color and depth history, jitter, motion vectors
and masks. The SDK holds no title knowledge; the title annotates its own command stream
and the SDK verifies every claim against the draw it actually executed.

Reference producer: PerfectDarkZeroRecomp `src/render/engine/scene_probe.cpp`.

## Split of work

| Title (producer) | SDK (consumer, `src/graphics/native/scene_*`) |
|---|---|
| Finds the world shader, camera constants, scene viewport, end-of-scene and before-HUD points | Verifies the camera against the executed VS (`camera_register`), viewport and `P x V` consistency |
| Writes markers (`rex/graphics/title_scene.h`) into its PM4 stream | Retains color/depth per frame (6 GPU slots, fence-retired) |
| Sends simulated `delta_time`, history resets (cuts, teleports, control changes) | Applies Halton jitter to scene draws only; motion excludes jitter; object motion from the scene draws themselves |
| Picks `locked_distance` (first-person weapon), `kLockedVolume` (followed third-person character), `kSceneAutoOpaque` | Camera motion from depth, sky/far and camera-locked classes (distance or volume), reactive mask from the opaque snapshot |

## Markers (protocol 5, opcode 0x66, 64 words; 3 and 4 still accepted)

| Point | When | SDK action |
|---|---|---|
| `kView` + `kSceneCamera` | right after the first draw that uses the camera | verify, start the frame's view; a later accepted one of the frame replaces it, a refused one keeps it |
| `kOpaqueEnd` (optional) | opaque/translucent boundary | opaque snapshot (or use `kSceneAutoOpaque`) |
| `kSceneEnd` | scene color/depth final, before post | retain + compute; jitter stops |
| `kPostEnd` | before the HUD; the bound target is the frame without the HUD | debug view output; frame generation's hudless snapshot |
| `kFrameEnd` | before Swap | reports; arm next frame's jitter |
| `kLockedVolume` (4) | after `kView`, before `kSceneEnd`; up to 4 | view-space box (`locked_box` min/max) moving with the camera: a third-person character the camera follows; its pixels get zero motion, or their object's own motion where it is known (`native_scene_object_motion_depth_band`) |

A producer may annotate several draws of a frame (Fuse: the 1st, 8th and 32nd camera draw), so a draw the
backend skipped (`view-last-draw`, e.g. its pipeline still building) costs no view. Without `camera_register`
the view needs a recorded draw of this frame with the same targets, not that draw's shader. Refusals by reason:
`frame-consumer.json` `reject_reasons`.

A `kView` without `kSceneCamera` explicitly cancels the active view, jitter, object-motion
capture and scene scaling (for example on entering an unsupported split-screen view).
Use `kProbe` for diagnostics that should leave the active view in place.

The scene viewport may sit anywhere in its target on whole pixels (letterboxed scenes); the
marker's `width`/`height` are its size, the SDK takes its origin from the verified draw.

Camera block: `view` 3x4, `projection` 4x4, `view_projection` 4x4; row-major, column vectors,
Direct3D clip (z/w in [0,1]). Frames must be consecutive; a gap resets history.
The four `camera_register` constants may contain the rows or columns of `view_projection`;
either layout must match bit for bit. The active VS must read all four constants directly.
Indexed reads elsewhere (such as bone matrices) are allowed, but do not count as evidence
of a direct camera read. The normal translator binding map is unchanged.

Protocol 4 (any marker of a frame): `frame_x/y/width/height` (words 18-19) where the scene viewport
appears in the front buffer, guest pixels (0: at the origin 1:1); flag `kSceneNoFrameGeneration` (16):
no generated frame before this one. A producer checks `GetTitleSceneProtocolVersion() >= ` its own.

Protocol 5: `kSceneHudlessStretch` (32), valid only on `kPostEnd`, declares that the bound
target contains the complete frame without the HUD before the title's final full-frame
resize. It permits bilinear resizing to the swap dimensions for frame generation. Do not
set it for a crop, scene-only target or a composition that still needs other passes.
Without the flag, the HUDless image must match both guest and host output dimensions.
Versions 3 and 4 cannot use the flag; unknown flags and its use on other points are rejected.

## Porting a title

1. Find the world VS and where its camera constants are (capture: `native_scene_probe_*`).
2. Producer: on the camera draw emit `kView` with the matrices, `camera_register`, viewport;
   emit `kSceneEnd`/`kPostEnd` around composition and `kFrameEnd` before Swap. Append inside
   already-reserved ring space only; never reorder or re-run title work. A marker that finds the
   segment full may be placed once the title's own call made room: `kSceneEnd` right after its
   resolve (the bound target is unchanged until the next draw; a resolve through an alias format at
   the same EDRAM base retains the view's surface), `kFrameEnd` after the swap (the presented frame
   is then taken at the present from its complete scene and HUD-less image, and the next frame's
   1x scene interval, opened at the swap, stays open).
3. Resets: set `kSceneReset` on camera cuts, teleports, control changes; give `delta_time`.
   Shader variants (per level): `QueryTitleSceneStats(stats, 5)` gives accepted views and the last
   accepted `source_hash`, so a producer can offer a candidate shader as `kView` and keep it once
   the SDK verified it (PDZ: after a second without views).
4. Produce while the consumer is on: read `native_temporal_upscaler` / `native_scene_frames` by name
   (`rex::cvar::GetFlagByName`; the plugin's flags are registered before the title loads), again on
   change (`RegisterChangeCallback`), switching at a Swap. Track shader identities from the start.
5. Run with `native_scene_frames=true`, check `native_scene_debug` 1-4 and `frame-consumer.json`
   (`rejected`/`last_reject_reason`, `resets`, `jitter_draws`, `opaque_snapshots`).
6. Enable `native_scene_jitter=8`: debug 3 (motion) must stay gray on a still camera.

## Cvars

`native_scene_frames` (restart), `native_scene_debug` 0-5 (5: pixels with object motion), `native_scene_object_motion` (restart), `native_scene_jitter` phases (0 off),
`native_scene_frame_images` (diagnostics).

Debug output scales the retained view's active rectangle into the pre-HUD
target. Its grow-only allocation may be larger (for example after 2x native AA
switches to 1x scene upscale); unused texels are not part of the preview.
Nearest sampling preserves individual diagnostic pixels at the active edge.

## Outputs per slot

| Image | Format | Content |
|---|---|---|
| color | RGBA16F | scene color (source range, LDR if the title is LDR) |
| depth | R32F | raw host depth |
| motion | RGBA16F | xy current -> previous image pixels without jitter (the view in the image's corner; the previous view may have another size), z expected previous depth, w coverage |
| masks | RGBA8 | reactive, camera-locked, sky/far, coverage |

Camera facts for providers: `scene::DeriveCamera` (near, far, fov, depth inversion).

## Object motion (no title work)

`native_scene_object_motion` (default on, restart; needs `vertexPipelineStoresAndAtomics`). From the frame after a
retained view, every draw into the scene depth over the scene viewport that writes depth (triangles, host vertex
shader, no memexport or shader depth) stores its final host clip position per vertex (the translator's
`SetMotionCapture`: binding 3 of set 0, `motion_capture_*` system constants; 20 bytes per vertex, two frames,
`native_scene_object_motion_vertices`). At `kSceneEnd` each draw is matched to the previous retained frame's
(shaders, index and vertex buffers, vertex count, index offset; ties by the closest float constants: the title's
identity registers `native_scene_object_motion_identity`, e.g. the world transform, when the shader reads them,
else its first used ones, which may include camera-dependent matrices that swap copies of a mesh while the camera
turns), drawn again
from the stored positions with the previous ones (`ObjectMotion`), and where it is the visible surface (its depth at
the retained depth's sample 0) gives the previous uv and depth; elsewhere camera motion. Camera-locked classes keep
zero motion, unless their own object motion is known: with `native_scene_object_motion_depth_band` (default on) a
draw squeezed into a narrow viewport depth band (range under 0.01: a first-person view model) is kept also with
shader depth, matched without its index and vertex buffer addresses (rebuilt per frame), and, with shader depth,
taken as the visible surface wherever the retained depth is inside its band; camera-locked pixels then take that
motion (the weapon's sway) instead of zero (`object_motion_policy.h`). Report: `frame-consumer.json` `object_motion` (`matched_draws`, `budget_skips`, `peak_vertices`).
An extent-only reset (letterbox bars moving) keeps camera/object motion and frame generation history
(`extent_continues`); temporal upscalers still start anew. Scene images only grow (a smaller view uses their corner),
so viewport steps cost no GPU wait; the scene pass fills them to the largest view so far (`extent_guest_*`, the view's
edge repeated) and the upscalers take that constant size (one context, history kept across letterbox steps), the
view's part copied back; `image_growths`, `retain_slow`, `retain_max_ms` in the report.

## Temporal upscaler (AMD FSR, Intel XeSS SR, NVIDIA DLSS SR)

`native_temporal_upscaler=fsr3|fsr4|xess|dlss` (Windows; `fsr` = `fsr3`), switchable while running, provider included.
AMD FSR: SDK 2.4 signed Vulkan DLLs, downloaded and staged by `cmake/rexglue_fsr_sdk.cmake`
(`REXGLUE_ENABLE_FSR_SDK`, pinned commit + SHA-256, license copied as `amd_fsr_sdk_license.md`). fsr4: FSR 4 only
where the GPU offers it (`rex/ui/vulkan/fsr_versions.h`), else FSR 3.1, also while running.
Intel XeSS SR: `libxess.dll` of SDK 3.0.2 (SR 2.0.2), `cmake/rexglue_xess_sdk.cmake` (`REXGLUE_ENABLE_XESS_SDK`,
~78 MB, license and notices copied as `intel_xess_*.txt`). Hardware (Intel's guide): Intel Iris Xe or later (Intel implementation; UHD 770 reported the cross-vendor one), other vendors with `shaderStorageImageWriteWithoutFormat` + `mutableDescriptorType` (DP4a recommended); Windows 10/11 x64. XeSS's instance/device extensions and features are
enabled whenever the DLL is there (`rex/ui/vulkan/xess.h`; a device that fails with them is created without), so
switching needs no restart. Pipelines build in the background on first use, cached per GPU in
`<cache_root>/shaders/local/xess_vk_<vendor>_<device>.bin` (beside the renderer's driver cache); the preset follows the render/output ratio (Native AA 1x .. Ultra Performance
3x); the output size re-initialises XeSS after it settles (4 frames). A provider's ratio limit (`MaxUpscaleRatio`: XeSS 3x, FSR none) keeps the scene at the scale above it (native-resolution AA, logged and in `logs/upscaler.log`). Inputs: the same color, `ndc_depth_`, RGBA16F
motion (RG used), jitter; no sharpening; `native_xess_responsive_mask` (off) gives the reactive mask.
NVIDIA DLSS SR / DLAA: DLSS SDK 310.9.16, `cmake/rexglue_dlss_sdk.cmake` (`REXGLUE_ENABLE_DLSS_SDK`; off with
fuzzers/sanitizers): NGX headers, its static library linked into rexruntime only (one NGX per process),
`nvngx_dlss.dll` / `nvngx_dlssg.dll` and the license copied as `nvidia_dlss_sdk_license.txt`. `rex/ui/vulkan/ngx.h`
(`vulkan_ngx.cpp`) is NGX's only user, under one lock (NGX is not thread-safe); the project ID is derived from the
executable's name (no title input); NGX logs go to `logs/ngx`, warnings and errors to our log (`NGX: ...`). Its
instance and device requirements are added at start when NGX reports them (not NVIDIA, old driver: none; a device
that fails with them is created without). Mode by the output/input ratio (1: DLAA, else the NGX mode whose range
holds the input: 2x Performance), up to 3x (`MaxUpscaleRatio`). A new output size gets a new feature at once, the
old one released after its submissions (`Submitter::DestroyAfter`); a frame in another format (LDR/HDR) goes through
the current feature, re-created after 30 such frames. Flags: low-resolution motion, depth inversion from the
projection, HDR + auto exposure for a float scene; jitter as FSR's. Create/evaluate run in `CmdExternal` on the
submission thread. `native_dlss_preset` (default/j/k/l/m).
Any failure (no DLL, platform, device, context, dispatch) keeps the original image and logs why.
Native-resolution AA: at `kSceneEnd` the output replaces the scene color (RGB), so place
`kSceneEnd` before the title resolves the scene for post/composition. While it runs,
`swap_post_effect` is skipped (logged). Jitter phases come from the provider unless `native_scene_jitter`
is set. Cvars: `native_fsr_sharpness`, `native_fsr_color_space` (auto by guest format / srgb / linear / hdr; XeSS:
srgb/linear = LDR input), `native_fsr_reactive`, `native_fsr_debug_checking`, `native_xess_responsive_mask`.
Report: `frame-consumer.json` `upscaler` / `upscaled` / `upscaler_skips`, plus
`upscaler_skip_reasons` and `last_upscaler_skip_frame/session`. Reasons survive later
successful frames; their first occurrence is logged with its title frame/session.
One line for players in
`logs/upscaler.log` (version and GPU, or why not), shown by the launcher. Launcher rows: `docs/launcher.md`
(the title lists them in `[common] enable`).

MSAA scene targets are supported: provider inputs are resolved, and the output render pass
and pipeline match the destination sample count. The RGB write mask and attachment LOAD
preserve the title's destination alpha per sample. The HUDless snapshot also resolves MSAA.

**Real upscale** (`native_scene_upscale`, default off; needs a resolution scale above 1 and an active
upscaler; off = native-resolution AA). `native_temporal_upscaler` alone turns `native_scene_frames` on.
The scene interval opens at the SDK's swap while views arrive (within 30 swaps of the last
accepted `kView`) and the upscaler runs, and closes at `kSceneEnd` (also `kPostEnd`, `kFrameEnd`
if it was lost). In it the scene's surfaces (the view's color/depth and every target drawn with
them) get their own 1x images (`RenderTargets` scene policy); those draws use
the 1x pixel shader variant, their resolves become ordinary 1x textures. At `kSceneEnd` the upscaler writes
the scene at the scale into the surface's scaled image, so post, composition and HUD stay at the
scale. Occlusion counts are normalized per scale segment. Report: `upscaled_width/height`,
`scene_interval`. The title only has to place `kSceneEnd` before the scene's resolve.

## Frame generation (AMD FSR, NVIDIA DLSS)

`native_frame_generation=fsr3|fsr4|dlss` (presenter, Windows, restart; fsr4 as the upscaler's, FSR 4
generation and swapchain together or FSR 3 for both): AMD's proxy swapchain
(`amd_fidelityfx_framegeneration_vk.dll`) on extra queues `VulkanDevice` creates then (present,
acquire, and with `native_frame_generation_async` a compute queue: generation overlaps the next
frame, the hudless image is double-buffered); turns
`native_scene_frames` on. Per real frame the native renderer writes, at the swap, into the presenter's
images of the guest output: depth (guest clip z/w) and motion placed by the frame rectangle (outside
it still and far), and the `kPostEnd` snapshot through the same gamma pass (the frame without the HUD).
The presenter paints that hudless image like the frame, records Prepare (camera from the view) and
configures generation; overlays, repaints, NIS and `kSceneNoFrameGeneration` frames are shown as they
are. Real frames are held at ~half the display's refresh rate (detected). Diagnostics
`native_frame_generation_debug` 1-4 (4: inputs over the hudless frame: the rectangle must fit).
Report: `frame-consumer.json` `frame_generation`; log every 10 s (real / shown FPS);
`logs/frame_generation.log` for the launcher.

Before replacing a ready frame with valid generation inputs, the producer waits for the
presenter to acquire it: the next frame's motion may refer to that frame. It retries paint
requests and allows recovery after a 100 ms deadline, without waiting from the UI thread
or when painting is disabled or the window is detached. A paint call itself may block;
100 ms is a loop deadline, not a hard bound on the entire refresh. This changes producer
pacing when the consumer falls behind. Logs report mailbox waits and timeouts.
`frame_generation` reports include HUDless guest/host sizes, guest/output sizes,
the scene rectangle in output pixels, the last written world scale and stretch count;
the scene report also includes `previous_jitter` and `meters_per_unit`.

The FSR Vulkan bridges share `rex/ui/vulkan/fsr_spirv.h`: at shader-module creation,
32-bit scalar 2D storage images use `Unknown` format with read/write-without-format
capabilities. Image types accessed through `OpImageTexelPointer` retain their
concrete formats; modules using float image atomics are conservatively unchanged.
Identical image types and dependent pointer, sampled-image and function types are
coalesced, with type references updated separately from numeric literals. Without
this step, normalization can create invalid duplicate non-aggregate types. Modules
with decorated merged types or recursive pointers are left unchanged.
Both device features must be available and enabled; otherwise FSR reports unavailable.
Provider binaries are unchanged. The format-only adapter failed WET's rebuilt
validation run; the coalescing revision then passed SR Vulkan/synchronization
validation on 634 retained frames. WET's DLSS FG
debug-4 input run passed Vulkan/synchronization checks with 293 written input sets;
debug 4 suppresses generation and does not validate generated frames. Actual DLSS
generation was subsequently observed, but failed render-pass and synchronization
validation, including NGX-owned resource layouts. The presenter now shares subpass
dependencies between the swapchain and HUDless passes, and its NGX boundary
barriers cover all command stages and memory accesses. The rebuilt run recorded
610 generated frames and no render-pass compatibility errors, but synchronization
hazards and NGX resource-layout errors remain under `nv.ngx.dlssg.Evaluate`.
This does not establish a clean DLSS FG path or the cause of those diagnostics.

The remaining clear/copy hazards and layout messages have counterparts in
[NVIDIA issue 84](https://github.com/NVIDIA-RTX/Streamline/issues/84), acknowledged
as nvbug 5482287. The presenter now prefills the generated output from the real
frame with transfer synchronization, and requests
`NVSDK_NGX_DLSSG_EvalFlags_UpdateOnlyInsideExtents`: NGX preserves the pixels
outside the scene rectangle instead of its default copy there. This uses the
pinned SDK's public API and leaves the DLL unchanged. It targets the copy path;
NGX-internal clears/layouts remain a separate issue. The changed evaluation path
was exercised by WET's `final-dlss-rect` run: 630 generated frames and no reported
copy hazards. NGX-owned clear/fill/layout errors remain, so strict validation
still fails. This is not a clean DLSS FG qualification.
DLSS FG's `mvecScale` now normalizes the pixel displacement by the depth/motion
image's width and height, as required by the pinned `nvsdk_ngx_params_dlssg.h`;
the earlier scale 1 followed SR's pixel convention. The clip-space jitter
conversion is unchanged. The rebuilt run logged the normalized factors and the
user reported excellent visuals; broader motion-quality coverage is still limited.

SR provider switches now wait for DLSS SR's deferred replays before destroying
the upscaler object (retiring its NGX handle alone did not protect the replay's
user pointer). SR history is valid only when the provider's last dispatched
scene lease equals the scene referenced by the motion vectors. Off/skipped
intervals and provider changes request a reset; the lease advances on dispatch,
even if write-back subsequently fails. Reports include `upscaler_history_resets`.
WET's `final-lifecycle` run exercised the changes without a crash (14 SR reset
requests, 1041 AMD generated frames, no capture losses). It did expose a XeSS
queue API conflict: the pinned runtime calls `vkGetDeviceQueue`, which is invalid
for AMD FG's internally synchronized queues. XeSS context creation now rejects
that combination before entering the DLL, with an explicit reason. XeSS with FG
off/DLSS and AMD FG with FSR/DLSS SR keep their paths. This guard is pending a
rebuilt check; it restricts a combination, rather than making it supported.

Diagnostic consumer reports now persist once a second at frame end instead of
every 300 title frames. Under heavy validation the old interval left WET's final
snapshot at frame 1800 while the producer reached 2081 and switched SR again;
the host hard-exits before SDK teardown. The new cadence also awaits a rebuilt
check. Persisted counters describe their snapshot, not necessarily process totals.

WET's first AMD FG run recorded 408 generated frames, but failed validation:
timeline semaphores were not enabled, proxy pipelines had zero static line width,
replacement images ended in `PRESENT_SRC_KHR`, and RGB stores targeted RGBA images.
The SDK now enables supported timeline semaphores when AMD FG is requested and
checks the enabled feature before creating its proxy. Replacement images end
in `SHADER_READ_ONLY_OPTIMAL` as required by AMD; a swapchain-kind change also
invalidates the cached render pass. The shader bridge expands float3 storage
writes to float4 with opaque alpha, preserving RGB and leaving float4 writes alone.
The rebuilt WET menu/level-restart run recorded 1094 generated frames and no
timeline/layout/RGB component-count diagnostics. It still reported integer
optical-flow format mismatches, two zero-static-line-width errors and three
concurrent queue-access errors during generation switches.

The AMD swapchain imports its Vulkan pipeline/wait calls directly, bypassing
the backend's proc-address bridge; the ineffective pipeline correction was removed.
AMD FG now enables supported `wideLines` and
`VK_KHR_internally_synchronized_queues`, creating all device queues with its
internally-synchronized flag and retrieving them via `vkGetDeviceQueue2`.
This covers private proxy waits concurrent with its own presents and the renderer's
submissions. Unsupported features make AMD FG unavailable with an explicit reason;
other rendering modes keep their existing queue creation. The shader adapter now
also normalizes non-atomic uint/sint storage images used by optical flow.
The tested RTX 4080 supports both queue/pipeline features; a temporary device
and flagged queues in all six families passed Vulkan validation. Integer/atomic
SPIR-V references pass `spirv-val`. The rebuilt WET `fg-fsr3-queues-fix` run then
passed Vulkan/synchronization validation across a menu/level restart: 876 generated
frames, 903 retained SR frames all processed, 901 FG input sets and no rendering,
queue threading or storage-format errors. Object-motion capture had no budget
skips or dropped frames; all 949 views reached scene end, with no failed SDK
commands. This validates the AMD fixes on the tested RTX 4080; it does not resolve
the separate DLSS FG evaluation diagnostics or establish coverage on other GPUs.

Queue policy, revised (pending a rebuilt check). The concurrent accesses came from
`ffxConfigure` switching generation on/off (AMD's own `vkQueueWaitIdle` on its
present queue and `vkDeviceWaitIdle`, on the caller's thread) while its presenter
thread presented and the renderer submitted. `amd_fidelityfx_framegeneration_vk.dll`
imports `vkQueueSubmit`, `vkQueuePresentKHR`, `vkQueueWaitIdle` and
`vkDeviceWaitIdle` from vulkan-1.dll; `VulkanFrameGeneration::Create` loads that DLL
beside the loader and redirects those imports in memory (the file is unchanged, MIT):
each call takes the queue's `VulkanDevice::Queue` lock like the renderer's, and
`vkDeviceWaitIdle` waits for each queue in turn under its lock, never holding all
(no deadlock with a batch awaiting a later submit). The backend's proc-address
bridge returns the same hooks. Queues are created with flags 0 again, so XeSS's
`vkGetDeviceQueue` is valid and XeSS SR works with AMD FG; XeSS context calls
(create, init, destroy) hold `VulkanDevice::AcquireAllQueues` because XeSS submits
and waits on its own queue. `vulkan_internally_synchronized_queues` (default off)
restores the previous policy for A/B; XeSS is then rejected as before. AMD FG no
longer requires the extension (UHD 770 lacks it). FG context destruction now follows
AMD's order: Configure(off), WaitForPresents, destroy. Not covered: a provider loaded
from elsewhere (AMD's driver-side FSR 4) keeps its direct calls.

FSR storage formats: formatless access needs each bound format to support it
(VUID-vkCmdDispatch-OpTypeImage-07027/07028), beyond the global features. The FSR
proc-address bridges now check the formats of every storage image FidelityFX
creates (and the RGBA16F upscaler output) with `VkFormatProperties3`, once each,
and log `lacks formatless storage access` for a missing one.

Protocol compatibility does not provide C++ binary compatibility: the new Shader and
Presenter members require rebuilding the runtime, GPU plugins and title together.

NVIDIA DLSS Frame Generation (`dlss`, GeForce RTX 40 and newer; `vulkan_dlss_frame_generation.cpp`): the same inputs
plus the camera (`FrameGenerationInputs`: `view_to_clip`, `clip_to_previous_clip` in float64, the scene moved into the
frame's clip space by both frames' rectangles; jitter in clip space). No proxy: the regular swapchain with two more
images (usage TRANSFER). After the presenter's own pass (UI drawn) it copies the real frame, evaluates NGX into the
second image and shows the generated frame at once, the real one from a thread of its own (FIFO: at the next vblank,
else after half a real frame). History follows the frame the motion refers to (`previous_frame`), so frames
without a scene in between (cutscenes give the scene every other frame) don't break it. Linearized depth scale:
`native_dlss_frame_generation_depth_scale` (0 = near in meters / 0.2 mm); `native_dlss_frame_generation_hudless`
(off: the final frame only). The same real frame limit as AMD's. Not yet: Reflex, HDR output.

Qualification notes: the opt-in internally synchronized queues and the XeSS
rejection they need are local integration choices, not a general AMD restriction
on third-party SR. Queue host synchronization does not replace context
serialization or GPU resource lifetime synchronization. The 0.2 mm automatic DLSS
depth scale is an inherited SDK heuristic, not a required NVIDIA conversion.
NGX's default is 1.0. BackbufferFrameID now follows NGX's contract: +1 per real
backbuffer, including those presented without generation (pending a rebuilt
check); history continuity still follows `previous_frame`, and the DLSS stats
line counts evaluations that continued over such backbuffers. WET's remaining
DLSS-G diagnostics are inside `nv.ngx.dlssg.Evaluate` between NGX's own commands
(two fills of its buffer without a barrier, a clear after its own transition,
its images expected in GENERAL): not fixable by caller barriers; the layer's
duplicate limit hid later repeats. See the
[pinned NVIDIA definitions](https://github.com/NVIDIA/DLSS/blob/9981c6350dc58c0ce21f024fd65e31e851c31689/include/nvsdk_ngx_defs_dlssg.h).
FG statistics count enabled generation paths / recorded evaluations, not
independently verified optical interpolation or monitor scanout. Passing one
WET run does not qualify these changes for every title, GPU or provider version.

## DLSS Frame Generation: interim acceptance (NVIDIA issue open)

With the pinned DLSS 310.9.16 (`nvngx_dlssg.dll`, the newest public release as of
1 December 2026; Streamline 2.14.16 of the same day lists no such fix), Vulkan
synchronization validation reports errors inside `nv.ngx.dlssg.Evaluate` between
NGX's own commands: a `vkCmdFillBuffer` write-after-write on its own buffer in every
evaluation, and in each feature's first evaluation clear-after-transition hazards
and `VUID-vkCmdDraw-None-09600` on its own images. Caller barriers cannot order
commands inside NGX. This matches
[NVIDIA Streamline issue 84](https://github.com/NVIDIA-RTX/Streamline/issues/84)
(open, labels bug/ack, nvbug 5482287).

Until NVIDIA ships a fix, DLSS FG is accepted when a run under validation and
synchronization validation has no error other than these NGX-internal ones, the
layer's duplicate-message limit was not reached
(`VK_LAYER_DUPLICATE_MESSAGE_LIMIT=1000000`), generation is evidenced (more shown
than real frames) and the picture is checked by eye. WET's checker expresses this as
`scene_trace_report.py --allow-ngx-internal` (a strict run without it still fails,
as it should). WET runs on RTX 4080 meeting it: DLSS SR + DLSS FG with menu/level
reload (498 NGX lines, 0 other), FSR SR + DLSS FG with four swapchain recreations
(305 NGX lines, 0 other). Re-run strictly when a newer `nvngx_dlssg.dll` is pinned;
drop the allowance once it is clean.

## Compatibility of the local changes for other titles

Source: the title protocol (`title_scene.h`, markers, protocol 5) and title-facing
cvars are unchanged; producers of PDZ, Fuse, GoldenEye and PDR need no edits. The
only new cvar, `vulkan_internally_synchronized_queues`, defaults to off.

Binary: class layouts in public headers changed (`VulkanDevice`, `VulkanPresenter`
paint context, `SceneFrames`, `NativeCommandProcessor`, both FG classes): rebuild
runtime, GPU plugins and title together.

Behavior changes in shared paths (not regression-tested outside WET / RTX 4080):

| Change | Applies to | Effect to check elsewhere |
|---|---|---|
| Presenter render-pass dependencies (ALL_COMMANDS/MEMORY, no BY_REGION) | every Vulkan presenter | correct and conservative; cost not measured |
| Device enables supported int16/float16, formatless storage, compute derivatives | Vulkan GPU emulation devices (native and xenos) | enable-if-supported only; no new device requirement |
| FSR SR/FG require formatless storage reads/writes; FG also wideLines, timeline semaphores | FSR providers | unavailable (with a reason) on GPUs lacking them, where they ran with validation errors before |
| FSR SPIR-V adapter rewrites provider shaders | every FSR SR/FG | validated on FSR 3.1.6 kernels only; FSR 4 (RDNA 4) kernels untested |
| AMD FG: queue imports under the renderer's locks, flags-0 queues, AMD's destruction order | AMD FG | closest to the original queue setup; XeSS SR + AMD FG now allowed |
| XeSS context calls hold all queue locks | XeSS SR | short stall on XeSS creation/initialization |
| DLSS SR destructor waits for deferred replays | DLSS SR | short stall on provider switch/shutdown |
| SR history resets when the provider missed the previous scene | every SR | more (correct) resets after off/skip/switch |
| DLSS FG motion scale 1/size (was 1), output prefill + `UpdateOnlyInsideExtents`, BackbufferFrameID per backbuffer | DLSS FG | per NGX contract; recheck visuals, fast motion and cutscenes where the scene comes every other frame (PDZ) |
| Object-motion image `TRANSFER_DST` usage | object motion | validation fix |
| Reports every second, new report fields | with a report directory | diagnostics only |

A per-title smoke run before adopting: FG off baseline, one SR, AMD FG and DLSS FG
each with validation and synchronization validation, a cutscene and a level
restart.

## Limits

One main view (`view_id` 0). Object motion: depth-writing triangle draws only (no particles, translucency, memexport geometry; shader depth only in a depth band); a draw drawn several times per frame is matched by its constants; overlapping depth band draws with shader depth keep the later one's motion.
Scene scale 1x only (other ratios need scaled-texture sampling across scales). Surfaces aliased
by the scene and other passes before `kSceneEnd` render at 1x. Frame generation: no UI resource
(hudless only). DLSS: no Ray Reconstruction or multi-frame generation.
Not available on D3D12/D3D11 or the xenos plugin.
