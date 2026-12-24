# DoomVK

Fixes that make **DOOM Eternal** and **Detroit: Become Human** (Steam, Windows versions) run well on Apple
Silicon Macs through **CrossOver**. Measured on an M3 Pro, macOS 26: DOOM Eternal 120 fps in the menu,
Detroit a steady 60 fps in its first chapter. [Before and after](#performance).

## Use

1. In CrossOver, have a bottle with Steam, and install one or both games there.
2. Open **Install Game Fixes.app** (from `dist/` after building, or a release zip). It finds CrossOver, the bottle
   and the games, then installs everything into `~/Library/Application Support/DoomVK Fixes` and makes a
   Spotlight app per game in `~/Applications`.
3. Move the installer to the Trash. Open the games from Spotlight.

The installer isn't notarized, so macOS blocks it at first: try to open it once, then go to System Settings → Privacy &
Security, scroll down and click **Open Anyway**. (On macOS 14 and older, right-click it and choose Open.)

**Updating:** close the games, then download and open the new installer. It replaces the fixes and keeps the settings you
changed in `doom.env` and `detroit.env`. Games, saves and compiled shaders aren't touched.

**Detroit, first time only:** let the shader compile finish (10 to 15 minutes on an M3 Pro, window in front), go through the
language/brightness setup, then quit and open it again before you play. That second start gets the 60 fps settings and
uses far less memory. Later starts skip that long
compile, but new areas can still slow down for a short while as their shaders are built.

For Detroit, allow the two prompts on its first launch (control System Events, Accessibility): the app then
presses OK on the game's "graphics card not officially supported" box, which otherwise appears every launch.
Each game's log is in `~/Library/Logs` (`doom-eternal.log`, `detroit.log`), with a `doomvk: NN fps` line every 5 s.

## Performance

Measured on one Mac: M3 Pro, 18 GB, macOS 26, CrossOver 26.3. Other Macs will differ.

| DOOM Eternal | Before | After |
|---|---|---|
| Starting the game | refuses to start | starts |
| Main menu | 4 fps when first running | **120 fps** (the screen's limit; about 166 fps uncapped) |
| Gameplay, 3456x1948 | not playable | about 48 fps on average, lows of 34 |
| Flicker | whole screen, HUD and objects | gone |

| Detroit: Become Human | Before | After |
|---|---|---|
| Picture | black screen | works |
| Gameplay (first chapter, 1728x1117) | 50 to 52 fps on Ultra, once it ran | **59 to 60 fps** with the tuned settings |
| Memory after the first shader compile | 14 GB | **2.6 GB** (5 to 9 GB while playing) |
| Speed right after that compile | 5 fps | **56 fps** |
| Long shader compile at startup | 6 to 10 minutes on every start | first start only, about 14 minutes |
| Building shaders in a new area | about 75 a second, 1 to 3 fps | **about 220 a second**, short dips |

Which DOOM fix gave what, in the menu:

| Step | fps |
|---|---|
| Bigger descriptor pools with overflow | 2 to 4 |
| GPU memory in Metal heaps (`MVK_CONFIG_USE_MTLHEAP=1`) | 18 |
| Recording Metal commands on the game's threads (later turned off: it caused the flicker) | 49 |
| MoltenVK 1.4.2 instead of 1.2.10 | about 166, now capped at 120 by vsync |

Known problems: Detroit builds shaders when you reach a new area, so expect a short slowdown there (about 15 seconds
here, over a minute before v1.7). Its heaviest scenes can drop to 12 to 18 fps on an M3 Pro at 3456x2234.

Fixed in v1.7.1 and the v1.9 beta: a flat purple or mirror-like sheet across the sky or a room in some DOOM Eternal levels (seen in Exultia).

Fixed in v1.6: the Detroit freeze in the first chapter, near the fish tank. Confirmed on two Macs, an M3 Pro and an M4
MacBook Air with 16 GB.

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
  - keeps MoltenVK's pipeline cache out of Detroit (`DOOMVK_NO_PIPELINE_CACHE`): one lock around it made 11 loading
    threads build one shader at a time, and it held gigabytes of shader source. macOS's own shader cache still applies;
  - skips a pipeline that failed to build, and what it would draw: Detroit uses it anyway, which crashed MoltenVK and
    froze the picture for good;
  - rewrites the shader that draws DOOM Eternal's water: it marks triangles to throw away with a position of minus
    infinity, but Apple GPUs draw some of them stretched across the scene. NaN makes them disappear as intended;
  - logs freezes: what the game was waiting for and how much memory it used;
  - defers `vkFreeMemory` until the images and buffers bound to that memory are gone (MoltenVK 1.4.2 aborts
    otherwise);
  - presents with vsync (no flicker; `DOOMVK_VSYNC`) and can cap the frame rate (`DOOMVK_FPS_CAP`).
- **MoltenVK settings per game** (`doom.env`, `detroit.env`): Metal argument buffers and MTLHeap on (4 → 18 fps in
  DOOM), command buffer prefill off (on, frames drew out of order).
- **Launch** (`installer/play.zsh`): starts Steam if needed, runs DOOM windowed past its launcher (which hangs under
  Wine), runs Detroit from its own folder (it opens its data relative to the current folder), writes
  `steam_appid.txt`, and turns the bottle's Retina mode off so the game window fills the screen.
- **Detroit's compiled shaders**: the launcher keeps a backup and puts it back if a crash or force quit loses them.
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
