# Profiling the native renderer's GPU work

How to find where a frame of a title on the native renderer (`gpu_plugin = "native"`) spends
graphics card time, which of the game's passes cost the most, and what can be removed. Everything
here is off by default and works in every title that builds the native plugin; nothing in the
title has to change. Settings go in the title's settings file (`key = value`) or on the command
line (`title.exe --frame_stats_interval=5 --native_gpu_time_by_pass=true`).

## 1. First: is the frame waiting for the graphics card?

GPU work only pays off where the GPU is what the frame waits for. Run the heavy scene with
`frame_stats_interval = 5` and nothing else, with `vsync = false` and the title's own frame cap
off. At a cap the card may drop its clocks, and its time per frame then grows without more work:
PDZ measured 12.0 ms and 6.6 ms in two runs at the same 60 FPS cap, and 6.5 ms uncapped.

In the `Renderer:` line, compare the graphics card's time per frame with the frame time:

| What the line shows | Bound by | Where to work |
|---|---|---|
| GPU time close to the frame time, `GPU waits` in ms a frame large | the graphics card | this page |
| GPU time well below the frame time, the GPU command thread busy (little idle, little `WAIT_REG_MEM`) | the command processor (host CPU) | `IssueDraw` phases in the same line, a CPU profile ([codegen performance](codegen-performance.md) shows the sampler) |
| large `WAIT_REG_MEM` (the `WAIT_REG_MEM by target:` line names what it waits for) | usually the game's own CPU threads | the recompiled code, not the renderer |

Measured examples (RTX 4080, scale 2, late 2026): RDR is bound by the command processor
(GPU 9.5-11 ms), Fuse by its guest CPU threads (GPU about 10 ms, busy 35-38 %), Wet and PDZ by
their frame caps (PDZ uncapped is GPU-bound at 6.5 ms). On an integrated GPU (UHD 770, scale 1)
RDR is GPU-bound (62-69 ms). So GPU work matters most on weaker cards, at higher scales and
uncapped.

## 2. Time by kind of work

`native_gpu_time_by_kind = true` (restart) adds `GPU ms a frame by kind` to the `Renderer:` line:
draws, EDRAM transfers and their layout changes, resolves by step, texture loads, uploads, swap,
composite, other. It says whether the time is in the game's draws or in what the renderer does
around them:

- **EDRAM transfers** large: surfaces that share EDRAM tiles copy them to each other. Next:
  `native_profile_transfers = true` for one run (its `EDRAM claims by caller` names who claims
  and how many guest megapixels move), `native_log_edram` for the pairs.
- **Resolves** large: the steps show which (dump, memory write, image, texture copy, readback).
- **Texture loads / uploads** large: data the game changes every frame.
- **Draws** large: the game's own passes. Next: section 3.

## 3. Time by pass

`native_gpu_time_by_pass = true` (restart; it turns the timestamps by kind on too) splits the
draws by **pass**: a render pass of the native renderer named by its guest targets (colour
formats and EDRAM bases, depth, pitch, MSAA, scale, host size). A game draws its shadow map,
G-buffer, lighting, bloom and HUD to different targets, so each of those is a pass, recognised
from frame to frame.

Every `frame_stats_interval` seconds, before the `Renderer:` line, the log gets a table, a frame's
average, most time first (example of the format):

```
Native GPU time by pass a frame: 6.84 ms in the draws' render passes of 9.92 ms on the graphics card, 61.5 render passes of 14 kinds (of 15 seen); by time:
Native     2.130 ms  21.5 % | x4.0, draws 812.5, ended by: switch 2.0, resolve 1.0, texture load 1.0 | #2 C0 k_8_8_8_8 @0, D kD24S8 @1200 | pitch 1280, 2x MSAA, scale 2, 2560x1440
Native     1.410 ms  14.2 % | x1.0, draws 1.0, ended by: resolve 1.0 | #7 C0 k_16_16_16_16_FLOAT @0 | pitch 1280, 1x MSAA, scale 2, 2560x1440
...
Native     0.220 ms   2.2 % | x9.5, draws 40.0 | the other 6 kinds
```

| Column | Meaning |
|---|---|
| ms, % | GPU time a frame in this pass's render passes, and its share of the card's whole time |
| `xN` | render passes a frame with these targets: the pass may be split into several |
| `draws` | the game's draws a frame in it |
| `ended by` | why its render passes ended, a frame (another pass `switch`, `resolve`, `texture load`, `upload`, `EDRAM`, `submit`, ...) |
| `#N ...` | the pass: its number in this run, then its targets |

The number `#N` is the order in which the passes were first seen in this run: compare runs by
the name (the targets), not the number. The same `#N name` is the label of the pass in a GPU
capture (section 4).

Reading it:

- **Much time, few draws**: a full-screen pass (post-processing, lighting). At `resolution_scale`
  above 1 it costs the square of the scale. Candidates: a host replacement of the effect, or
  drawing it at a lower scale, in the title (section 5).
- **`xN` much larger than 1, ended by texture loads, uploads or resolves**: the pass is broken
  up, and every break stores and loads its targets again. The `native_hoist_uploads` and
  `native_hoist_texture_loads` options exist for that; the rest is a lead for the renderer.
- **A depth-only pass (`D ...` without `C`) with MSAA or at scale**: shadows; whether the game
  needs them at the scale is a title decision.
- **Passes at `scale 1` next to the same targets at the scale**: the renderer keeps both images
  of a surface; see the `resolve` counts of the `Renderer:` line.

How the time is measured: one timestamp (at the bottom of the pipe) wherever the kind of work or
the pass changes, and each interval goes to what began it. The graphics card overlaps work, so
a pass that follows a long one may get some of its drain; the times add up to the whole and are
right for comparing large shares, not for differences of a few microseconds. Commands moved
before a pass (hoisted uploads and texture loads) count as uploads and texture loads, not as the
pass. Up to 2046 timestamps a command buffer: `marks not written` in the `Renderer:` line counts
those dropped (their time goes to the last kind). The timestamps cost a little GPU and CPU time:
compare frame times with both timing options off.

NEDRAM transfers and resolves are outside the draws' passes. When they are a large share (on
integrated graphics they can be close to half of the card's time), `native_gpu_time_by_operation`
splits them by source and destination surface, rectangle and variant, so the expensive resolve
chain or format reinterpretation can be named: [Native GPU operation diagnostics](native-gpu-operations.md).

## 4. A GPU capture with the passes labelled

`gpu_debug_markers = true` (read at start; on by itself when RenderDoc is attached) puts the
native renderer's commands in Vulkan debug label regions (`VK_EXT_debug_utils`): each render
pass is a region named as in the table (`#2 C0 k_8_8_8_8 @0, D kD24S8 @1200 | ...`), the work
outside them a region by kind (`EDRAM`, `resolve image`, `texture loads`, `uploads`, `swap`, ...),
coloured by kind. In a capture tool the frame reads as the game's passes instead of thousands of
unnamed draws.

- **RenderDoc**: launch the title from RenderDoc (Vulkan), capture a heavy frame. The Event
  Browser shows the regions; its clock button times every event on the card. The Pipeline State
  and Texture Viewer show what a pass reads and writes, so a pass whose output nothing reads,
  or one drawn at a size the game then shrinks, can be seen directly.
- **NVIDIA Nsight Graphics, GPU Trace** (RTX): per-range time and unit throughput (shader, ROP,
  memory, texture), the tool for "why is this pass slow". Set `gpu_debug_markers = true`
  explicitly: only RenderDoc is detected.
- **Intel GPA, Graphics Frame Analyzer**: the same for Intel integrated graphics (UHD 770).

The labels cost driver time; leave them off for timing runs. A capture's per-draw times are from
replay inside the tool and are best for comparing passes within one frame.

## 5. Where a fix goes

| What the profile shows | Kind of fix | Where |
|---|---|---|
| Work the renderer adds the same way in every game (EDRAM transfers, resolve steps, split passes, uploads) | generic | the SDK's native renderer; helps every title, checked against each title's traces ([GPU frame traces](gpu-traces.md)) |
| One game's pass is expensive or unneeded (a full-screen effect, a shadow map at the scale) | title-specific | the title: settings for its scene contract, a hook on the game's function that draws the pass, or a host replacement of the effect, as the temporal upscalers do ([native scene contract](native-scene-contract.md)) |

A title-specific change is tied to the game's version (function addresses) and must be checked
against the picture; a generic one must keep every title's traces as they were.

Conditions for a fair A/B: the same scene and route, vsync off (or the cap far away), three or
more `frame_stats_interval` windows a side, A/B/A when the difference is under about 7 % (the
spread of two identical runs on a route), labels off, and the timing options off when comparing
whole frame times.

Check what actually ran before reading a result. `vulkan_device` is an index into the current
adapter list, not an identity: confirm the adapter name in the log (an "integrated GPU" run that
was really the discrete card at a capped 30 FPS looks like a plausible result). Compare builds
whose executable, runtime and every GPU plugin come from the same build. Compare the baseline
windows of each side with each other too: when the baseline drifts by as much as the effect, the
effect is not shown. Count the work (draws, passes) as well as the time, so two runs that drew
different scenes are not compared. Fewer copies, requests or submissions is not by itself a
shorter frame.

## 6. Notes kept in each title

Per title, a short page in the title's repository keeps what was found, so the next session starts
from it instead of from zero. A suggested layout:

```markdown
# <Title>: native GPU passes

Machine, scale, scene, build, date. Bound by: GPU / CP / guest CPU (frame_stats line).

| Pass (targets, from the native_gpu_time_by_pass table) | ms a frame | xN | draws | What it is in the game | Idea | Status |
|---|---|---|---|---|---|---|
| C0 k_8_8_8_8 @0, D kD24S8 @1200, 2x MSAA, scale 2 | 2.1 | 4 | 810 | main scene | split by texture loads | measured |
```

Identify a pass in the game with a capture (section 4): its output in the Texture Viewer usually
says at once whether it is the shadow map, a bloom chain or the HUD.
