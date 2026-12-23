# DoomVK

Fixes that make **DOOM Eternal** and **Detroit: Become Human** (Steam, Windows versions) run well on Apple
Silicon Macs through **CrossOver**. Measured on an M3 Pro, macOS 26: DOOM Eternal 120 fps in the menu,
Detroit a steady 60 fps in gameplay.

## Use

1. In CrossOver, have a bottle with Steam, and install one or both games there.
2. Open **Install Game Fixes.app** (from `dist/` after building, or a release zip). It finds CrossOver, the bottle
   and the games, then installs everything into `~/Library/Application Support/DoomVK Fixes` and makes a
   Spotlight app per game in `~/Applications`.
3. Move the installer to the Trash. Open the games from Spotlight.

The installer isn't notarized: if macOS refuses to open it, right-click it and choose Open.
**Detroit, first time only:** let the shader compile finish (6 to 10 minutes, window in front), go through the
language/brightness setup, then quit and open it again before you play. That second start gets the 60 fps settings and
uses far less memory. Later starts skip the compile.

For Detroit, allow the two prompts on its first launch (control System Events, Accessibility): the app then
presses OK on the game's "graphics card not officially supported" box, which otherwise appears every launch.
Each game's log is in `~/Library/Logs` (`doom-eternal.log`, `detroit.log`), with a `doomvk: NN fps` line every 5 s.

## What it fixes

- **A Vulkan shim (`doomvk.c`) between the game and MoltenVK.** CrossOver loads it through `CX_LIBVULKAN`
  (with the wined3d backend). It runs the games on upstream MoltenVK 1.4.2, about 3x faster than CrossOver's
  1.2.10, and falls back to CrossOver's own MoltenVK if DOOM Eternal dies during startup. On top of that it:
  - reports what MoltenVK supports correctly (vertex-stage subgroups, MoltenVK #2818) and drops features that
    aren't there;
  - sizes descriptor pools so they don't run dry;
  - rebuilds Detroit's vertex shaders that read inputs the pipeline doesn't provide, and retries them without the
    pipeline cache (MoltenVK's cache can hand back a shader converted for another vertex layout);
  - gives Detroit a placeholder pipeline cache when MoltenVK's grows past 1 GiB (2.2 GB here). The game can't save
    one that big, so without this it recompiles its shaders for 6 minutes on every launch;
  - defers `vkFreeMemory` until the images and buffers bound to that memory are gone (MoltenVK 1.4.2 aborts
    otherwise);
  - presents with vsync (no flicker; `DOOMVK_VSYNC`) and can cap the frame rate (`DOOMVK_FPS_CAP`).
- **MoltenVK settings per game** (`doom.env`, `detroit.env`): Metal argument buffers and MTLHeap on (4 → 18 fps in
  DOOM), command buffer prefill off (on, frames drew out of order).
- **Launch** (`installer/play.zsh`): starts Steam if needed, runs DOOM windowed past its launcher (which hangs under
  Wine), runs Detroit from its own folder (it opens its data relative to the current folder), writes
  `steam_appid.txt`, and turns the bottle's Retina mode off so the game window fills the screen.
- **Detroit settings**: until its first-run setup is finished, Detroit resets to auto-detected settings (30 fps cap,
  double resolution, Ultra). The launcher then puts back the ones that hold 60: screen resolution, 60 fps limit,
  and shadows, volumetric lighting, reflections and motion blur on Medium (`detroit-GraphicOptions.JSON.tuned`).
- **Detroit cutscene blur** (found by [RisenSamurai](https://github.com/RisenSamurai/Detroit-Become-Human-Performance-boost-MetalFX)): under MoltenVK the forced
  dialogue depth of field draws blurry cutouts over faces. The launcher turns DoF off and flips the one exe byte
  that forces it (backup kept as `DetroitBecomeHuman.exe.before-dof-fix`; re-applied after Steam restores the exe).
- **MetalFX upscaling** (`DOOMVK_METALFX=1`, idea and approach from RisenSamurai's MIT-licensed layer): the game draws
  at its own resolution and Apple's MetalFX spatial scaler upscales each frame to the Retina size
  (`DOOMVK_METALFX_OUT`, default 2x, never past the screen's real pixels) instead of macOS stretching it.
  On for DOOM Eternal; off by default for Detroit, whose gameplay isn't tested with it yet.
- **Apps**: the game apps declare microphone and camera usage texts; without them macOS kills a Wine game that
  touches either.

## Build

Needs Xcode's command line tools. Put the macOS `libMoltenVK.dylib` from the
[MoltenVK 1.4.2 release](https://github.com/KhronosGroup/MoltenVK/releases) in `mvk-1.4.2/`, then run
`./build.sh`. It self-tests the shim, then makes `dist/Install Game Fixes.app` and a zip of it.

## Notes

- CrossOver only: the shim hooks in through CrossOver's `CX_LIBVULKAN`.
- After a CrossOver update, open the installer again (it copies CrossOver's MoltenVK for the fallback).

## FPS counter

Off by default. To show it, set `DOOMVK_HUD=1` in the game's file in
`~/Library/Application Support/DoomVK Fixes` (`doom.env` or `detroit.env`), or in this repo before building.
It's a small green label in the screen's top-right corner, shown only while the game is in front.

## Credits

- **[RisenSamurai](https://github.com/RisenSamurai)**, [Detroit-Become-Human-Performance-boost-MetalFX](https://github.com/RisenSamurai/Detroit-Become-Human-Performance-boost-MetalFX)
  (MIT, Copyright (c) 2026 Vladislav): the Detroit cutscene blur fix (the depth-of-field byte patch) and the
  MetalFX upscaling approach (stand-in swapchain images upscaled with `MTLFXSpatialScaler`), which DoomVK's
  `metalfx.m` and swapchain code are adapted from.
- [MoltenVK](https://github.com/KhronosGroup/MoltenVK) and [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers)
  (Apache-2.0, The Khronos Group).

## License

MIT, see [LICENSE](LICENSE). Parts adapted from RisenSamurai's project keep their MIT notice, above.
