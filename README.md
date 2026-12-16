# PCSX2 3D Ripper

An unofficial, experimental fork of **PCSX2 v2.8.2** that captures PS2 scenes
as self-contained **glTF 2.0 (`.glb`)** or **Wavefront OBJ/MTL/PNG** 3D models.

## Features

- **Single-file glTF 2.0 (`.glb`) export** (default, no external scripts needed):
  - Embeds all PNG textures in-memory with per-draw `REPEAT` / `CLAMP_TO_EDGE`
    samplers, `KHR_materials_unlit` materials, linear vertex colors + vertex alpha
    (`COLOR_0`), automatic `OPAQUE`/`MASK`/`BLEND` modes, and a calibrated
    **`CaptureCam`** perspective camera.
  - Organizes draws into clean scene groups (`Scene_3D`, `Wide_Environment`,
    `Backdrops_BG`, `Overlays_Flat`, `Offscreen_RT`, `Shadow_Volumes`) ready for
    direct drag-and-drop import into Blender, Unity, Godot, or any glTF viewer.
  - Classic **OBJ + MTL + PNG** and **GLB + OBJ** modes remain selectable.
- **Automatic Hardware ↔ Software renderer switch**: pressing **Shift+F8** while
  playing on Vulkan, Direct3D 11/12, or OpenGL temporarily switches to Software
  for the 3D capture frame and automatically switches back when done.
- **Accurate, proportional view-space reconstruction**:
  - Perspective divide undone using per-vertex `Q` (`1/w`) and a calibrated depth
    buffer fit for draws without `Q`.
  - Dynamic display aspect ratio (`4:3`, `16:9`, `10:7`, widescreen patches) and
    dominant 3D scissor viewport center, preserving proportions on `640×448`,
    field-rendered `640×224`, and `512×448` games.
  - Two-stage automatic horizontal FOV calibration: (1) orthogonal plane triples
    (floors + perpendicular walls, texture-independent) and (2) rotation/pitch-invariant
    3D square-texel Jacobian using actual exported texture dimensions.
  - Skips hardware `ADC`/`XYZ3` non-kick strip-break vertices so disconnected
    strips never produce stray connecting triangles.
- **Clean geometry & scene defaults**:
  - Automatic stencil shadow volume / non-color mask filtering (`_shadow`),
    optional 10m median-depth scale normalization, optional horizon leveling
    (rotates `CaptureCam` to match), and OSD summary feedback after every capture.
  - Keeps capture open for up to 8 VSyncs for 30fps games and loading transitions.

## Usage

1. Run PCSX2 and configure your BIOS and controller (any renderer works — Vulkan,
   Direct3D 11/12, OpenGL, or Software).
2. *(Optional)* Configure 3D capture options under **Settings > Graphics > Media
   Capture > 3D Screenshot Capture Setup**.
3. Start a game and display the scene you want to capture.
4. Press **Shift+F8** while emulation is running, or select
   **Tools > Save Single Frame GS Dump**.
5. Find the `.glb` (or `.obj`/`.mtl`/`.png`) files under
   `snaps/screenshots_3d/<game_title_serial>/` in the PCSX2 data directory.

In Blender, simply use **File > Import > glTF 2.0 (`.glb`)** — textures, vertex
colors, alpha blending, scene groups, and `CaptureCam` are imported automatically
with zero manual shader setup. A standard `.gs.zst` dump is saved alongside the
3D capture.

### Settings (`Settings > Graphics > Media Capture` or `PCSX2.ini [EmuCore/GS]`)

- `Screenshot3DFormat` (default `0`): `0` = `GLB (glTF 2.0, Single File)`,
  `1` = `OBJ + MTL + PNG`, `2` = `GLB + OBJ`.
- `Screenshot3DFOV` (default `0` = Auto): horizontal field of view in degrees.
  Leave at `0` for automatic geometric/texel calibration, or set a manual angle
  for scenes with no architectural or textured cues.
- `Screenshot3DNormalizeScale` (default `true`): scales exported scenes so the
  median 3D depth is 10 meters.
- `Screenshot3DLevelHorizon` (default `false`): rotates the scene and `CaptureCam`
  so the detected ground plane lies flat on the horizontal plane.
- `Screenshot3DExcludeShadow` (default `true`): omits stencil shadow volumes and
  non-color mask draws (`_shadow`).
- `Screenshot3DExcludeFlat` (default `false`): omits flat 2D HUD overlays (`_flat`).
- `Screenshot3DDumpRaw` (default `false`): also write `<shot>.raw.csv` with raw GS
  vertex data for calibration/debugging.

## Limitations

Framebuffer post-processing effects (bloom, motion blur, heat haze, depth of
field) and skeletal rigging are not present in GS vertex streams. Games whose
depth buffer is not an affine function of `1/w` fall back to `1/w = z / z_max`
for draws without `Q`, preserving depth order but not exact depth scale.

## Building

Follow the [PCSX2 build guide](https://pcsx2.net/docs/advanced/building/) for
platform prerequisites. On Windows x64, extract the prebuilt dependency bundle
from [pcsx2-windows-dependencies](https://github.com/PCSX2/pcsx2-windows-dependencies/releases)
to `deps/`, then from a Visual Studio 2022 x64 developer prompt:

```powershell
cmake -S . -B build -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_PREFIX_PATH="$PWD/deps" `
  -DQT_BUILD=ON `
  -DDISABLE_ADVANCE_SIMD=ON
cmake --build build --target pcsx2-qt --parallel
```

## Credits and license

- [PCSX2](https://github.com/PCSX2/pcsx2): emulator and stable release base.
- [scurest](https://github.com/scurest/pcsx2): original 3D screenshot feature.

Base release: [v2.8.2](https://github.com/PCSX2/pcsx2/releases/tag/v2.8.2),
commit `fd9d310ccbb6b8b62c976da8886a3c8fd3a10ff3`.
This is not an official PCSX2 binary. See [COPYING.GPLv3](COPYING.GPLv3) for the license.
