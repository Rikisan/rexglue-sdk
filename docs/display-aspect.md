# Wider aspect ratios in a title

Xbox 360 games draw a 16:9 (or 4:3) picture. Showing more of the world on a 21:9 or 32:9 screen is the
title's work: its camera, culling, HUD, menus and movies. The SDK supplies the setting, one resolved value
to draw for, and the presentation of what the title then draws. The API is `rex/ui/display_aspect.h`.

## Four separate quantities

| Quantity | Set by | Changed by this API |
|---|---|---|
| Output size (window, or the display in fullscreen) | `resolution`, `window_width` / `window_height`, `fullscreen` | no |
| Video mode the game is told (`VdQueryVideoMode`) | `resolution` or `video_mode_width` / `video_mode_height` | no |
| The game's render targets | the game | no |
| The camera's aspect ratio | the game's projection | yes: the title's hook |

A wide `resolution` alone keeps the game's camera. The game is told a video mode of the same shape
(3440 × 1440 becomes 1920 × 802), but like on the console it only learns that the mode is widescreen and
draws 16:9; without a title frame aspect the presenter shows such a mode 16:9, with bars at the sides
(`present_letterbox = true`) or stretched (`false`).

## The contract

- `display_aspect` (`original` by default, `auto`, or a ratio) is the user's request. `GetRequest()` resolves it:
  a fixed ratio is itself, `original` is 0:0, and `auto` is the shape of the picture the user chose. In
  borderless fullscreen the desktop keeps its own mode, so a `resolution` set there is that shape (a 16:9
  size on an ultrawide desktop: 16:9 with bars). Otherwise it is the output surface's shape as the
  presenter last connected to it: the window, which follows resizing, or the exclusive display mode,
  which is `resolution` itself. Before the presenter connects it is `resolution`'s shape, or 0:0 without
  one. `generation` changes whenever the result may have (`display_aspect` or `resolution` changed, the
  output changed shape, the window entered or left borderless fullscreen); it is never 0, so a title
  starting at 0 always applies once.
- The title decides what it can draw: typically `Clamp(request.ratio, {16, 9}, {32, 9})`, or nothing for
  `original`. It changes its own projection, then calls `SetTitleFrameAspect(ratio)` (0:0 when it draws
  the original shape again). A title's older fixed-ratio patch (a constant written into the camera) must
  call it too: without it the picture is shown 16:9 and squeezed.
- While a title frame aspect is set, every presenter (Vulkan, D3D12, D3D11, and the native renderer through
  the Vulkan one) shows the guest picture at that shape instead of the video mode's, fitted to the window by
  `present_letterbox` as usual. A title limited to 21:9 on a 32:9 screen gets bars at the sides.

The simplest correct implementation is anamorphic: the game keeps its render target sizes (1280 × 720) and
draws with a projection for the wider shape; the presenter widens the picture. The world then has correct
proportions. Anything drawn in screen space with its own fixed 16:9 layout (HUD, menus, subtitles,
full-screen movies) is widened too, and needs its own correction: keep its elements in
`CenteredRegion(width, height, {16, 9})` of the frame, or scale its horizontal coordinates by
`16/9 ÷ aspect` around the centre.

## Camera

Keep the vertical field of view and widen the horizontal one (Hor+):

- a projection matrix: `HorPlusScaleX(p[0][0], 16.0 / 9.0, aspect)`;
- a horizontal field of view in radians: `HorPlusFovX(fov_x, 16.0 / 9.0, aspect)`;
- a game that stores the aspect itself (a float the camera divides by): write `aspect` there.

Then check what depends on it: frustum and portal culling at the sides, view-model weapons, aiming and
screen-to-world picking, lens flares and other screen-space effects that assume 16:9, split-screen
viewports, cutscene cameras (often a separate path), and pre-rendered movies (usually best left 16:9:
call `SetTitleFrameAspect({})` while one plays, or pillarbox it in the HUD pass).

## Native renderer: temporal upscalers and frame generation

The title's scene markers (`rex/graphics/title_scene.h`) carry the projection the game actually used. With
the corrected projection the upscalers and frame generation get the wider camera from the matrices; the
render target sizes, scene placement and history stay as before, so FSR, XeSS, DLSS and frame generation
need no change. Their output rectangle is the presenter's (the widened picture), and the aspect they are
given (`inputs.aspect`, from the matrices) then matches it. Qualify them anyway with a camera change, as with
any change of the scene producer's matrices: motion, depth, the frame without the HUD, cutscene cuts.

Enlarging the game's render targets instead (a wider frame in pixels) is a different change: it needs a
review of the scene producer's bounds and of EDRAM use (the native renderer has the standard 10 MB EDRAM
only), and the upscalers' requalification.

## Launcher

The Display page's Aspect ratio row (`display_aspect`: Original, Match the screen, 21:9 as 64:27, 32:9) is
disabled in `common.toml`; a ratio written in the settings by hand is shown as a choice of its own. A title that implements
this lists it in its `launcher.toml`:

```toml
[common]
enable = ["display_aspect"]
```

`present_letterbox` has no row: with the shape right, keeping it is correct, and stretching only distorts.

## Live changes

`display_aspect` changes while the game runs, and `auto` follows a resized window or a fullscreen switch
through `generation`. A title that can rebuild its projection each frame follows at once; one that bakes
the aspect at start can apply the request once and document that a restart is needed.

## Test matrix

16:9 (no change from before), 2560 × 1080, 3440 × 1440 and 5120 × 1440; windowed, borderless and
exclusive fullscreen and the switches between them; every backend the title runs on; with the native
renderer also each upscaler and frame generation; menus, HUD, subtitles, movies, cutscenes and split screen.
