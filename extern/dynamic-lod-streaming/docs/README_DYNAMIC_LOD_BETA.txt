Dynamic LOD (v1.0.0-beta.1)
===========================

Dynamic LOD is a runtime GPU-driven streaming LOD engine for Skyrim SE / AE
that replaces offline LOD generators (DynDOLOD, xLODGen, TexGen) by streaming
distant terrain, trees, static objects, night lights, and distant effects
directly from your active load order.

See USER_TUNING_GUIDE.md in this archive for settings, INI recommendations,
and performance tuning.

IMPORTANT — Unofficial Overlay Package & Licensing Notice
---------------------------------------------------------
- This is an UNOFFICIAL overlay patch for the exact shader host named in this
  archive filename:
    * Community Shaders v2.0.2:   DynamicLOD-v1.0.0-beta.1-CS-2.0.2.zip
    * Bottled Shaders 2.0.7:      DynamicLOD-v1.0.0-beta.1-BottledShaders-2.0.7.zip
- Dynamic LOD is NOT affiliated with or endorsed by the Community Shaders or
  Bottled Shaders teams. No Community Shaders logo or brand artwork is
  redistributed in this package.
- Install the matching official host release underneath this overlay:
    * Official Community Shaders: https://www.nexusmods.com/skyrimspecialedition/mods/86492
    * Official Bottled Shaders:   https://github.com/InTheBottle/Bottled-Shaders
- Dynamic LOD source code (`core/` + `adapter/`): MIT License (see LICENSE)
    https://github.com/opteron-x86/dynamic-lod-streaming
- Modified `CommunityShaders.dll` & host shader integration: GPL-3.0 with
  Modding & Linking Exceptions (see COPYING.txt and EXCEPTIONS.md).
  Corresponding Source branches (shared GitHub fork network):
    * CS v2.0.2 branch:    https://github.com/opteron-x86/Bottled-Shaders/tree/v2.0.2-dynamic-lod
                           (branched directly from official Community Shaders tag v2.0.2)
    * Bottled 2.0.7:       https://github.com/opteron-x86/Bottled-Shaders/tree/feat/streamlod-m1a

Requirements
------------
- Skyrim SE (1.5.97) or AE (1.6.x) with SKSE64 and Address Library
- Exact matching host mod installed underneath this overlay:
  either Community Shaders v2.0.2 OR Bottled Shaders 2.0.7
- Microsoft Visual C++ 2015-2022 Redistributable (x64)

Installation (MO2 / Vortex)
---------------------------
1. Download the overlay zip that matches your installed shader host.
2. Install it as a normal mod and place it BELOW (overwriting) your matching
   Community Shaders v2.0.2 or Bottled Shaders 2.0.7 mod.
3. Disable existing DynDOLOD / xLODGen / TexGen output mods and offline
   Terrain Shadows heightmap packs.
   (Borderland .btr/.bto files shipped with new-land mods such as Beyond
   Skyrim: Bruma are preserved automatically outside playable LAND cells.)
4. Clear your shader cache once, or let shaders recompile on launch.

Highlights in v1.0.0-beta.1
---------------------------
- Zero offline LOD generation: scans your active load order (ESM/ESP/ESL, BSA,
  and loose files) in the background on startup and builds a persistent disk
  cache in `%LOCALAPPDATA%\StreamLOD\`. Add, remove, or swap mods without
  running DynDOLOD, xLODGen, or TexGen.
- Distant Terrain (CDLOD + Cascaded Virtual Texturing + 4K Horizon Atlas):
  smoothly morphed terrain rings from the active cell edge to the horizon with
  steep-slope/snow micro-detail, seamless active-cell blending, and a live
  16-bit heightmap feed directly into Terrain Shadows (no offline `.dds`
  heightmap packs required).
- Distant Trees (Near 3D Meshes + 360-Degree Octahedral Impostors): simplified
  near-ring 3D trees cross-fade seamlessly into GPU-baked hemi-octahedral
  impostors with depth parallax, wind/lighting parity, and water reflections.
- Distant Static Objects (3-Tier GPU-Instanced LOD): streams mountains, cliffs,
  castles, forts, cities, ruins, and exterior camps straight from your
  installed NIFs and vanilla/TruePBR textures with landmark protection and
  GPU frustum + Hi-Z occlusion culling.
- Distant Lights & Animated Effects: distant night point-light glows,
  waterfalls, river rapids, campfires, smoke, and GPU-animated windmills and
  waterwheels with exact TAA/DLSS/FSR motion vectors.
- Full World & Mod Ecosystem Integration:
    * Seasons of Skyrim (`Data/Seasons/*_WIN.ini` and `SnowOverSkyrim`) with
      automatic calendar tracking and live season overrides
    * Base Object Swapper (`*_SWAP.ini`) and live `EnableParent` tracking
    * Exterior worldspace LOD visible from inside walled cities (Whiterun,
      Solitude, etc.)
    * Automatic borderland preservation for partial-LAND new-land mods
      (e.g., Beyond Skyrim: Bruma)
    * Drop-in JSON rules (`StreamLOD/rules/*.json`) for mod author overrides
    * Full lighting, weather fog, snow cover, wetness, IBL, Cloud Shadows,
      Terrain Shadows, and water reflection parity
- One-Click Presets, Adaptive LOD & Cache Manager: Auto VRAM-aware quality
  presets (`Auto / Performance / Balanced / High / Ultra / Custom`), opt-in
  Adaptive LOD FPS/GPU-budget governor with landmark protection, an organized
  6-tab UI (`End -> LOD -> Dynamic LOD`), and automatic 8 GB LRU disk cache
  management with selective clearing.
- Multi-Host Support: runs natively on both upstream Community Shaders v2.0.2
  (Standard-Z) and Bottled Shaders 2.0.7 (Reverse-Z).

First Launch
------------
- First launch compiles shaders and runs a background load-order scan + asset
  cache build in `%LOCALAPPDATA%\StreamLOD\`. Subsequent launches reuse it.
- Press End -> LOD -> Dynamic LOD to open settings. Quality Preset defaults
  to Auto based on detected GPU VRAM.

Known Beta 1 Limitations
------------------------
- Distant Grass LOD is experimental and OFF by default (World & Effects ->
  Experimental).
- 3D World Map LOD is opt-in and OFF by default so authored map mods are
  preserved out of the box.
- VR stereo shader paths are wired, but Skyrim VR has not been live-tested yet.
- `CommunityShaders.pdb` is included in this archive so Crash Logger SSE
  produces full symbolicated stack traces if a crash occurs.

Bug Reports
-----------
Please include:
- Host overlay used (CS v2.0.2 or Bottled Shaders 2.0.7), GPU + VRAM, Skyrim
  version (SE/AE), and major tree/landscape/worldspace/season mods
- Screenshots with coordinates/area for visual issues
- GPU timings from Cache & Stats -> Live Performance & Status
- CommunityShaders.log / BottledShaders.log (and Crash Logger log if crashed)
