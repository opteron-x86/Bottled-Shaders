# Dynamic LOD User Guide

Dynamic LOD streams distant terrain, trees, static objects, night lights, and effects on the GPU directly from your active load order (plugins, BSAs, loose meshes, PBR/Complex Material setups, Base Object Swapper, and Seasons of Skyrim). Offline LOD generation tools such as DynDOLOD, xLODGen, and TexGen are not required.

## Installation & Setup

1. Install Dynamic LOD below your Bottled Shaders / Community Shaders base mod.
2. Disable existing offline LOD outputs:
   - DynDOLOD Output, xLODGen Output, and TexGen Output
   - Offline Terrain Shadows heightmap `.dds` packs (Dynamic LOD supplies a live 16-bit heightmap to Terrain Shadows automatically)
   - Standalone LOD resource/billboard packs (such as DynDOLOD Resources) unless another mod requires them as a master
   - Keep borderland `.btr`/`.bto` files shipped with new-land mods (for example, Beyond Skyrim: Bruma); Dynamic LOD preserves them outside playable terrain cells.
   - Keep NGIO `.cgid` grass caches if you use grass mods or plan to test Distant Grass LOD.
3. Launch Skyrim. On the first visit to a worldspace, Dynamic LOD scans your load order in the background and caches assets in `%LOCALAPPDATA%\StreamLOD\`. Subsequent launches reuse that cache.
4. Open the in-game menu (`End` -> **LOD -> Dynamic LOD**). Leave **Quality Preset** on **Auto** unless you want to tune individual settings.

### Recommended SkyrimPrefs.ini Values

Dynamic LOD hands off to Skyrim's live 3D models at the edge of the loaded cell grid (`uGridsToLoad=5`, ~10,240 units). If your `SkyrimPrefs.ini` object fade distance is lower than the loaded cell border, Skyrim itself will fade live models out before you reach the LOD boundary. For consistent transitions, verify these values under `[LOD]` in `SkyrimPrefs.ini`:

```ini
fLODFadeOutMultObjects=15.0000
fLODFadeOutMultItems=15.0000
fLODFadeOutMultActors=15.0000
```

## Quality Presets

**Auto** queries your GPU's dedicated VRAM via DXGI and applies the matching tier below. Adjusting any preset-controlled slider switches the preset indicator to **Custom** without resetting other options.

| Preset | VRAM Tier | Trees | Terrain | Static Objects | Horizon |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Performance** | <= 8 GB | 256px impostors, 3D trees to 16k (25%, 48 species) | 256x256 mesh, 2K atlas, 128 RVT pages | 512 models, Near 65%, Mid 25% @ 16k, Far 10% @ 49k, Cull 4.5 px | 262k units |
| **Balanced** | 10-12 GB | 512px impostors, 3D trees to 28k (35%, 96 species) | 256x256 mesh, Auto 4K/2K atlas, 256 RVT pages | 1,024 models, Near 85%, Mid 30% @ 22k, Far 12% @ 65k, Cull 3.5 px | 320k units |
| **High** | 16 GB | 512px impostors, 3D trees to 36k (50%, 160 species) | 512x512 mesh, Auto 4K/2K atlas, 512px near tiles | 1,536 models, Near 100%, Mid 35% @ 28k, Far 14% @ 75k, Cull 3.0 px | 360k units |
| **Ultra** | 20-24+ GB | 1024px impostors, 3D trees to 48k (65%, all species) | 512x512 mesh, 4K atlas, 384 RVT pages | Unlimited models, Near 100%, Mid 45% @ 36k, Far 18% @ 90k, Cull 2.0 px | 420k units |

Reference scale: 1 Skyrim exterior cell is `4,096` units. A default 5x5 loaded grid extends ~`10,240` units (~2.5 cells) from the player; `28,000` units is ~7 cells; `320,000` units spans the Tamriel map.

## Adaptive LOD

Located under **General -> Adaptive LOD** (disabled by default).

Adaptive LOD adjusts **tree** and **non-landmark static object** distances and culling thresholds per frame in GPU constant buffers, with no reloads or cache rebuilds. Terrain, water, night lights, effects, and major landmarks (Dragonsreach, Blue Palace, High Hrothgar, castles, keeps, towers, bridges, temples, statues, mountains, and other large structures) are protected and remain at full configured quality.

### Scaling Modes

- **Target Frame Rate (FPS):** Scales down when total FPS drops below the configured target. Includes a CPU-bound guard: if Dynamic LOD's own GPU time is under `0.85 ms`, Adaptive LOD assumes another subsystem or the CPU is the bottleneck and leaves LOD unchanged.
- **Target Dynamic LOD GPU Budget (ms):** Caps Dynamic LOD's GPU time directly (default `3.0 ms`), independent of FPS caps, VSync, or frame generation.

### Scaling Stages

Downscaling happens in stages with a 0.8-second recovery delay to prevent oscillation:

1. **Mild load:** Shifts non-landmark static objects into Mid/Far LOD tiers sooner and raises small-object pixel culling.
2. **Moderate load:** Shortens the near 3D tree distance so trees transition to octahedral impostors sooner.
3. **Aggressive Scaling (opt-in, off by default):** Lowers the quality floor from `40%` to `15%` and trims maximum draw distance for trees and non-landmark objects under heavy GPU load.

## Settings Reference

Each tab places common controls at the top and fine-tuning options under **Advanced**.

### General

- **Quality Preset & VRAM Bar:** Selects a baseline tier and displays current VRAM usage against the OS budget (green < 75%, amber < 90%, red >= 90%).
- **Adaptive LOD:** Enables automatic per-frame scaling for trees and non-landmark objects.
- **Active LOD Systems:** Master toggles for Distant Trees, Near 3D Trees, Distant Terrain, Static Objects, Distant Night Lights, and Distant Effects.
- **Advanced:**
  - **Depth Prepass Mode:** Controls which LOD systems write to Skyrim's depth buffer before volumetric fog, clouds, godrays, and SSGI execute.
    - *Off:* Lowest GPU cost; distant mist/clouds may appear in front of distant mountains.
    - *Terrain & Trees Only:* Lower-cost option for 8 GB GPUs.
    - *Terrain, Trees & Large Occluders (Default):* Occludes fog and lighting behind terrain, trees, mountains, cliffs, and castles while skipping small clutter.
    - *Full (All Objects):* Writes all distant static objects to depth; higher GPU cost for minimal visual difference.
  - **Max Horizon Distance:** Maximum draw distance for trees and objects.
  - **Small-Tree Cull Size:** Culls distant trees whose projected screen height falls below this pixel threshold.
  - **Skip Off-Screen LOD / Hide LOD Inside Loaded Cells / Hide LOD Behind Mountains (Hi-Z):** Core GPU culling passes. Keep all three enabled.
  - **Occlusion Safety Margin:** Depth bias for Hi-Z occlusion culling. Increase slightly only if geometry on sharp mountain ridges flickers.
  - **Render Distant LOD in Water Reflections:** Includes distant terrain, trees, and objects in water reflection passes.
  - **Honor Base Object Swapper (`*_SWAP.ini`) & Custom JSON Rules:** Applies BOS rules and optional `StreamLOD/rules/*.json` overrides.

### Trees

Trees render in two stages: simplified 3D meshes outside the loaded cells, cross-fading into 360-degree octahedral impostors at greater distances.

- **Impostor Quality:** Texture resolution and view grid per species (`256px / 6x6`, `512px / 8x8`, `1024px / 12x12`).
- **Enable Near 3D Tree Meshes & 3D Tree Distance:** Distance to render real 3D tree meshes before blending into impostors. Reducing this to `16,000-28,000` units saves GPU time in dense forests.
- **Advanced:**
  - **Suppress Native Tree LOD (`.btt`):** Hides Skyrim's vanilla tree billboards. Keep enabled.
  - **3D-to-Impostor Blend Width:** Distance band over which 3D trees and impostors cross-fade (`3,000-5,000` units recommended).
  - **3D Tree Detail Budget:** Triangle retention target for simplified 3D LOD trees (`30-50%` typical).
  - **Max Loaded 3D Tree Species / Max Unique Tree Impostors:** Upper bounds for VRAM control on large tree load orders.
  - **Tree Bakes Per Frame:** Rate of initial GPU impostor baking when visiting an uncached region.
  - **Minimum Tree Size:** Excludes small shrubs and ferns from tree LOD budgets.
  - **Leaf Edge Sharpness (Alpha Cutoff):** Lower values make canopies fuller; higher values make foliage edges crisper.
  - **3D Depth Illusion (Impostor Parallax):** Depth parallax strength between octahedral camera views.
  - **New Asset Fade-In Speed:** Fade duration when a newly streamed asset becomes ready.
  - **Loaded-Cell Transition Smoothness:** Dissolve duration for Dynamic LOD after Skyrim finishes attaching and fading in live cell models (`0.35-0.50 s` default).

### Terrain

Terrain uses a GPU clipmap fed by a 16-bit world heightmap, a full-world Horizon Atlas, and streamed Runtime Virtual Texturing (RVT) pages with normal/PBR support.

- **Terrain Mesh Quality (`128 / 256 / 512`):** Vertex density of the clipmap rings. `256` suits most GPUs; `512` preserves sharper silhouettes on distant ridges.
- **Horizon Texture Atlas:** Full-worldspace baked albedo atlas (`Auto` selects 4K for large worldspaces such as Tamriel and 2K for smaller ones).
- **High-Res Near Terrain Textures:** Streams higher-resolution terrain pages just outside the active 5x5 grid.
- **Feed Live Heightmap to Terrain Shadows:** Supplies Dynamic LOD's 16-bit heightmap directly to Terrain Shadows for all worldspaces without offline `.dds` heightmaps.
- **Advanced:**
  - **Suppress Native Terrain LOD (`.btr`):** Hides offline `.btr` terrain meshes inside covered LAND cells. Keep enabled.
  - **Stream High-Detail Terrain Tiles (RVT) / Near Tile Resolution / Pool Size / Bakes Per Frame:** Controls RVT page resolution, VRAM pool capacity, and streaming speed.
  - **Steep-Slope & Snow Surface Detail:** Procedural micro-detail strength on steep cliffs and snow slopes.
  - **Prefer Live Heightmap Over Disk `.dds`:** Overrides leftover disk-based Terrain Shadows `.dds` files.
  - **Render Fallback Ocean Plane:** Optional distant water plane for custom worldspaces lacking vanilla water LOD. Leave disabled normally.

### Objects

Static objects (mountains, cliffs, architecture, ruins, forts, bridges, rocks) use a 3-tier LOD system (Near, Mid-Range, Far-Horizon) with smooth cross-fades between tiers. Pre-authored `_lod` meshes and major landmarks are protected against aggressive mesh decimation.

- **Max Object Distance (`0 = Unlimited`):** Maximum render distance for static objects.
- **Near Object Detail (`%`):** Triangle budget for near static objects (`75-85%` saves VRAM and GPU time with minimal visual difference vs `100%`).
- **Mid-Range Switch Distance:** Distance at which objects cross-fade from Near Detail to Mid-Range Detail (`22,000-28,000` units typical).
- **Advanced:**
  - **Suppress Native Object LOD (`.bto`):** Hides offline `.bto` object LOD while keeping Skylighting occlusion intact. Keep enabled.
  - **Max Loaded Unique Models (`0 = Unlimited`):** Spatial LRU cap on resident static models in VRAM (`1,024-1,536` for 12-16 GB GPUs; `512` for 8 GB GPUs).
  - **Mid-Range Object Detail (`%`) & Far-Horizon Switch Distance / Detail (`%`):** Typical values are `30-40%` for Mid-Range and `12-18%` for Far-Horizon. Setting Mid-Range to `100%` keeps full-detail meshes out to 75,000+ units and significantly increases GPU frame time.
  - **Small-Object Cull Size (`px`):** Fades out and culls non-landmark objects smaller than this projected size. Raising this from `2.0 px` to `3.5-4.5 px` reduces draw cost in dense vistas.
  - **Large Occluder Min Size (`units`):** Minimum radius required for static objects to render in *Terrain, Trees & Large Occluders* depth prepass mode.
  - **Prefer Authored `_lod_0.nif` Meshes:** When disabled (default), Dynamic LOD simplifies the full meshes from your active load order so textures, Parallax, Complex Material, and PBR match close-range geometry. Enable only if you prefer lightweight authored `_lod_0.nif` meshes.
  - **Render Static Objects in Water Reflections:** Draws distant objects in water reflections.

### World & Effects

- **Distant Night Lights:** Renders distant exterior torches, lanterns, braziers, and campfires at night. Includes **Light Intensity** and **Light Glow Size** sliders.
- **Distant Effects:** Renders animated distant waterfalls, river rapids, fires, and smoke plumes.
- **Exterior LOD Inside Walled Cities:** Renders surrounding exterior Tamriel terrain, trees, and landmarks while inside walled cities (Whiterun, Solitude, Windhelm, Markarth, Riften).
- **Preserve Borderland LOD Outside Playable Area:** Keeps authored out-of-bounds `.btr`/`.bto` scenery outside playable LAND cells.
- **Seasons of Skyrim Support:** Reads `Data\SKSE\Plugins\po3_SeasonsOfSkyrim.ini` and seasonal swap files under `Data\Seasons\` (`MainFormSwap_WIN.ini`, `*_WIN.ini`, `*_SPR.ini`, `*_SUM.ini`, `*_AUT.ini`) to swap distant terrain textures, static objects, and trees—plus dynamic winter snow when `SnowOverSkyrim.esp` is active.
  - *Auto:* Follows `Season Type` and the month-to-season table in `po3_SeasonsOfSkyrim.ini` along with Skyrim's in-game calendar.
  - *Manual Season Selection (`Spring`/`Summer`/`Autumn`/`Winter`):* Overrides Dynamic LOD immediately for previewing. Active cells around the player are still controlled by `po3_SeasonsOfSkyrim.dll`, which updates active cells when you change the in-game month and transition from an interior to an exterior (or set `Season Type = 1..4` in `po3_SeasonsOfSkyrim.ini`).
- **Experimental:** Work-in-progress features disabled by default (Distant Grass LOD).

### Cache & Stats

- **Worldspace Streaming & Pre-Warm:**
  - *Pre-warm Current Worldspace Faster:* Raises background upload budgets to finish caching a new worldspace sooner.
  - *Rescan Load Order:* Re-indexes plugins, BSAs, and loose files without restarting Skyrim.
- **Disk Cache Manager:**
  - Reports file counts and sizes under `%LOCALAPPDATA%\StreamLOD\` for World Index, Tree Impostors, 3D Trees, Terrain Atlases, Static Objects, and Other.
  - **Auto Disk Cache Limit (`default: 8 GB`, `0 = Unlimited`):** Evicts the oldest unused cache files on startup whenever total size exceeds the cap. The World Index and recently accessed assets are preserved.
  - **Prune Old Files Now:** Runs oldest-first pruning immediately in the background.
  - **Clear / Clear All:** Deletes a single cache bucket or all buckets on a background thread and rebakes on demand. This tab remains interactive even when **Enable Dynamic LOD** is unchecked.
- **Live Performance & Status:** Displays live draw call counts, per-subsystem GPU times, and resident/visible model counts.

## Performance Tuning

- **Lower GPU time in wide vistas (Whiterun, Solitude, mountain overlooks):**
  1. Enable **Adaptive LOD** in **General** (Target FPS or `3.0 ms` GPU budget).
  2. In **Objects**, keep **Near Object Detail** at `75-85%`, **Mid-Range Object Detail** at `30-40%`, and **Small-Object Cull Size** at `3.5-4.5 px`.
  3. Keep **Depth Prepass Mode** on *Terrain, Trees & Large Occluders*.
- **Lower VRAM usage (VRAM bar amber or red):**
  1. Select one preset tier lower (for example, High -> Balanced).
  2. In **Objects -> Advanced**, set **Max Loaded Unique Models** to `1024` (or `512` on 8 GB GPUs).
  3. In **Terrain -> Advanced**, lower **Terrain Tile Pool Size** (`128-192`) or set **Near Terrain Tile Resolution** to `256x256`.

## Troubleshooting

- **Do caches need manual rebuilding after adding or updating mods?**
  No. Cache entries are content-hashed from source plugins, meshes, and textures; modified assets rebake automatically, and unused older files are pruned by **Auto Disk Cache Limit**.
- **Why can the Static Objects cache grow beyond 10 GB after testing many slider values?**
  Changing Near/Mid/Far detail ratios writes new content-hashed entries while keeping previous ones for quick switching. **Auto Disk Cache Limit** (default `8 GB`) evicts unused entries on startup, or you can run **Prune Old Files Now** from **Cache & Stats**.
- **Visual defect on a specific distant building or tree:**
  1. Open **Cache & Stats** and click **Clear** next to **Static Objects** (or **Tree Impostors**).
  2. Under **Objects -> Advanced**, check that **Prefer Authored `_lod_0.nif` Meshes** is off.
  3. If the issue persists, record the location/coordinates, a screenshot, and `CommunityShaders.log`.
