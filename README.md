# The Sims 2 Ray Tracing [NeoTS2]

***This project was entirely vibecoded by Deepseek V4.1 flash 1214***

**Hardware ray tracing for The Sims 2, built as a NeoTS2-compatible modification.**

[The Sims 2 Ray Tracing [NeoTS2]](https://github.com/billduhr/thesims2-raytracing) adds an opt-in,
Windows-native **Direct3D 12 + DXR** renderer to [NeoTS2](https://github.com/Asli-s/NeoTS2), the
open-source 64-bit engine for The Sims 2. It is an independent modification on top of the NeoTS2
source tree — not the official NeoTS2 project — and it is **alpha software**: it runs the menu, the
neighbourhood and lots, with real ray-traced reflections, ambient occlusion, sun shadows and water,
but it does not yet reach full visual parity with NeoTS2's SDL GPU renderer.

**Showcase video (YouTube):** [I Added Ray Tracing to The Sims 2. It Looks Like a Different Game!](https://youtu.be/WP82kE5O2xI)

> **You need your own copy of The Sims 2** (Legacy Collection / Ultimate Collection). Neither NeoTS2
> nor this project includes any game files. The upstream NeoTS2 README is kept unaltered as
> [README.NeoTS2.md](README.NeoTS2.md) for attribution.

| | |
| --- | --- |
| Repository | <[https://github.com/billduhr/thesims2-raytracing](https://github.com/billduhr/thesims2-raytracing)> |
| Status | Alpha — v0.0.1 core release (Windows x64, shaders included) + source |
| Platform | Windows 10/11 x64 |
| Graphics | Direct3D 12 with hardware DXR ray tracing (opt-in backend `--renderer dxr`) |
| Engine base | NeoTS2 `0.4.8-dev` |
| License | MIT with the Commons Clause (same as NeoTS2) |

## What this project consists of

NeoTS2 already draws the game with SDL GPU. This project adds a second renderer backend inside
NeoTS2, in `src/render/dxr/`: a native Direct3D 12 device, swapchain and command submission that
rasterises the game's scene and traces rays against its geometry with DXR. Nothing else about
NeoTS2 changes: simulation, UI, saves, tools and the original renderer stay as upstream ships them,
and without `--renderer dxr` (or the launcher's Renderer choice) NeoTS2 runs normally.

The modification is made of:

- **A native D3D12/DXR renderer backend** (`src/render/dxr/`) implementing NeoTS2's renderer
  interface: scene uploads, textures, sky, terrain, neighbourhood passes, UI, water, ray-tracing
  pipelines and an off-screen picture path.
- **Its own HLSL shaders** (`src/render/shaders/dxr_*.hlsl`) for the scene, skinned geometry,
  G-buffers, ray-traced ambient occlusion and reflections, sun shadows, water and compositing,
  reusing NeoTS2's road/imposter/sky/terrain/UI shaders where they fit.
- **An optional PBR material sidecar** (`NEOTS2_PBR_MATERIALS`) for albedo, roughness, metallic,
  dielectric IOR, emission, opacity and alpha cutoff, keyed by material name.
- **Design and verification documents** in [docs/](docs/) recording each milestone, measured timings,
  hashes and the open bug/feature register.

## What has been achieved

**Working today in the DXR backend**

- **The game runs natively through D3D12/DXR:** menu, neighbourhood, lots, live frames, window
  resize and (via the launcher) the in-game renderer choice.
- **Raster scene:** opaque, layered and blended geometry with base textures, light maps,
  alpha-tested cut-outs, wall masks, normal-mapped per-pixel lights, specular, emissive, vertex
  colours, skybox, painted terrain, roads, lot imposters, the neighbourhood water sheet, pool-style
  sea and UI sprites.
- **Ray-traced reflections through one shared ray path** (`dxr_gi.hlsl`): environment-cube
  materials, mirror glass with up to three bounces, glossy specular materials, and water — ponds,
  pools, the water sheet and the pool-style sea. Visible hits take the frame's rendered colour;
  off-screen hits are shaded from material data.
- **Ray-traced ambient occlusion with temporal accumulation:** per-frame rotated sample patterns,
  RGBA16F ping-pong history, reprojection, camera-distance and normal rejection, full or half size.
  This replaces grain with converged full-resolution ambient visibility on still and slowly moving
  views, and is the base for the future denoiser.
- **Ray-traced sun shadows on lots, now the default sun path of the DXR renderer:** soft sun disc,
  cut-out and wall-mask aware, with a temporal sun-visibility history (rotated disc pattern,
  camera-distance and G-buffer-normal validation) and resets on sun-direction or target changes.
- **Neighbourhood:** terrain, roads and the water sheet are drawn, distant lots appear as
  imposters, cars and plants are shown, and terrain/roads receive ray-traced AO through the first
  P0.3 receiver increment.
- **Optional PBR metadata:** roughness cone, metallic/IOR reflection weighting and PBR-aware
  fallback shading; with no sidecar the faithful default mode is used.
- **Instrumentation:** GPU per-pass timestamps (`dxr: gpu passes …` logged for geometry, TLAS, sun,
  AO, scene, reflections and total), debug-layer (`--gpu-debug`) runs reported clean on the
  verified shots, deterministic off-screen baselines.

**In progress / first steps landed**

- **Skinned Sims:** the renderer has a GPU skinning pipeline (`dxr_skinned.vert.hlsl`) with morphs,
  weighted four-joint skinning and eye UV support, and uploads the skin and morph streams. Posed
  positions and normals now enter the ray scene too (M8-B dynamic BLASes rebuilt on pose changes),
  so animated Sims cast traced sun shadows, appear in AO and reflections. Close-up verification of
  poses, hair and faces in a live household is still pending.
- **Crash fix for animated households (2027-01-01):** the `DXGI_ERROR_DEVICE_HUNG` crash was traced
  to the M8-B in-place skinned-BLAS update and fixed by full rebuilds into persistent buffers. Scene
  changes during play are now coalesced instead of rebuilding on every call; true incremental
  uploads remain part of M8-C. Details and verification: [docs/bugfix-device-hung-sims.md](docs/bugfix-device-hung-sims.md).
- **Receiver passes (P0.3):** terrain and roads receive AO (and the ray sun when the sun pass runs);
  the first capture shows residual dark wedges at some road bends/terrain breaks that are still
  being tuned.
- **Bug-fix wave against the SDL GPU reference:** see [docs/bugfix-p0.md](docs/bugfix-p0.md).

## What is planned next (scope revised after the 2026-01-01 external code audit)

An external source-level audit confirmed the project has a credible native DXR foundation but is
still a hybrid rasterisation/ray-query renderer. Its findings are accepted in full; the detailed
response, revised milestones and task list are in
[docs/scope-revision-2026-01-01.md](docs/scope-revision-2026-01-01.md). Feature breadth is paused in
favour of a unified, animation-correct, material-complete ray world:

1. **M8-A — Unified ray-scene and material classification:** explicit per-feature inclusion
   (sun / AO / reflections / GI) per instance category, one shared ray-visible material record, and
   mirror/tree regression captures. The earlier instance-mask union TLAS is the first step; it
   restored GI membership but did not by itself fix mirror shading or animated geometry.
2. **M8-B — Animated geometry and dynamic acceleration structures:** deformed position/normal
   buffers for skinned/morphed geometry in the ray scene, BLAS builds from them (full rebuild per
   pose change; in-place updates proved unstable), pose/morph revisions independent of model
   transforms, and static/rigid/deforming update policies. First complete pass landed.
3. **M8-D — Ray-hit material evaluation:** general material textures and normal maps in the hit
   shader, metallic/roughness/emission/opacity evaluation independent of camera visibility, with
   the screen-space colour copy kept only as an optimisation. These two tracks (M8-B and M8-D) are
   the root-cause fixes for the still-open mirror and lot-view tree/shadow problems.
4. **M8-C — Incremental scene updates and frame resources:** resource generations and dirty-only
   uploads, incremental `replaceMeshes`, implemented renderer-interface methods (image/light-map
   fade/surroundings updates), asynchronous uploads and a multi-frame resource ring. This also
   targets city-view streaming and the high-resolution watchdog risk.
5. **M8-E — Motion vectors and temporal reconstruction:** motion-aware history validation for AO,
   sun and reflections, neighbourhood clamping, variance estimation, temporal denoising and
   separate diffuse/specular accumulation — before low-sample path tracing.
6. **M8-F — Game-renderer compatibility:** off-screen `drawInstancesToImage` (family cloud,
   portraits, Sim thumbnails), projected Sim/object/lamp shadows, remaining material/effect
   branches, and a maintained capability-by-capability compatibility matrix.
7. **Then M9–M11:** physically based transport (BSDF evaluation, next-event estimation/MIS, diffuse
   GI, progressive path tracing), advanced materials (transmission/caustics; Gaussian splatting
   only as a separate representation module), and release hardening.

Immediate bug-fix queue in parallel: mirrors, lot-view tree/fence shadows, receiver wedges and
lot-imposter/water-sheet receivers, neighbourhood traced sun, family cloud/portraits, and the
wall/floor seam. Detailed evidence lives in [docs/progress.md](docs/progress.md) and
[NATIVE_DXR_ALPHA.md](NATIVE_DXR_ALPHA.md).

## Download and play (ready-to-run, no build needed)

The current core release is **[v0.0.1](https://github.com/alemigav/thesims2-raytracing/releases/latest)**.
It replaces the earlier `v0.1` and `v0.1.1` builds, which have been withdrawn.

1. Download `TheSims2RayTracing-v0.0.1-Windows-x64.zip` from the release page.
2. Extract the whole zip to a new folder. It already contains everything needed to run:
   `neots2.exe`, `neots2-launcher.exe`, `SDL3.dll`, the `shaders\` folder with all 61 compiled
   shaders, and `README.txt`. Nothing else has to be downloaded or copied.
3. Run `neots2-launcher.exe`; if your Sims 2 folder is not listed, add it; **Native DXR
   (experimental, Direct3D 12)** is already selected under **Graphics → Renderer** on a fresh
   configuration (pick it if you changed it); choose a save folder and click **Play**.

You need your own Sims 2 Legacy/Ultimate Collection copy and a DXR-capable NVIDIA GPU. The
complete first-run steps, command-line form, switches and troubleshooting are in the packaged
`README.txt` (also kept in the repository as
[docs/release-v0.0.1-README.txt](docs/release-v0.0.1-README.txt)). The release page also lists the
standalone files (`neots2.exe`, `neots2-launcher.exe`, `SDL3.dll`, `shaders.zip`, `README.txt`)
for anyone updating an existing folder.

## Requirements

- Windows 10/11 x64.
- A DXR-capable NVIDIA GPU. Developed and verified on an **NVIDIA GeForce Turing-class GPU (8 GB)**,
  driver 32.0.16.1062. Other ray-tracing-capable cards are untested.
- NeoTS2's build toolchain: CMake ≥ 3.20, Visual Studio 2022 with the C++ workload and Windows SDK
  (DXC), SDL 3, FreeType 2.13 — see [BUILDING.md](BUILDING.md).
- Your own Sims 2 installation.

## Build

```powershell
git clone https://github.com/alemigav/thesims2-raytracing.git
cd thesims2-raytracing
cmake -S . -B build -A x64 -DNEOTS2_DXR=ON -DSDL3_DIR=<SDL3>/cmake -Dfreetype_DIR=<FreeType>/lib/cmake/freetype
cmake --build build --config Release --target neots2 neots2-launcher --parallel
```

The DXR shaders (`src/render/shaders/dxr_*.hlsl` and the reused road/imposter/sky/terrain/UI
shaders) compile to `build/Release/shaders/*.dxil`; the renderer loads them from the `shaders`
folder next to `neots2.exe`.

## Run

- **Launcher:** build and start `neots2-launcher`, then choose **"Native DXR (experimental,
  Direct3D 12)"** in the Renderer box.
- **Command line (live game):**

```powershell
neots2.exe "<game install folder>" --menu --user "<save folder>" --renderer dxr --fit-screen --no-game-tips
```

- **Single lot shot (off-screen picture, no menu):**

```powershell
neots2.exe "<game install folder>" "<...>\N001_Lot82.package" --renderer dxr --shot out.png
```

Useful switches: `--renderer sdlgpu` uses NeoTS2's original renderer; `NEOTS2_DXR=1` selects DXR
through the environment; `--gpu-debug` turns on the D3D12 debug layer and GPU-based validation
(slow, for verification); `--ambient-occlusion <strength>` and `--full-size-occlusion` /
Half Size control AO; `--pool-style-ponds` and `--pool-style-sea` are optional look settings.
Ray-traced sun shadows are the DXR renderer's default sun path on lots (the game's Sun Shadows
Classic/Realistic choice both use them in this backend; `--sun-shadows` remains an explicit CLI
switch). If DXR cannot start, the renderer logs why and falls back to SDL GPU at start-up; it
cannot switch mid-session.

**How to tell DXR is active** in `logs/neots2-*.log`:

```
dxr: native Direct3D 12 / DXR renderer ready in 0.5 s (SDL GPU not initialised)
drawing with NVIDIA GeForce Turing-class GPU, driver 32.0.16.1062 (direct3d12 native dxr) in a 1280 x 800 window
dxr: native frame 1280x800: 4606 scene draws (… 2 water draws: 1 pond, 1 pool, 0 sea), … ray-traced sun shadows, ray-traced reflections, ray-traced AO
dxr: gpu passes (frame 180): geometry 0.87 ms, TLAS 0.42 ms, sun 2.52 ms, AO 2.69 ms, scene 1.65 ms, reflections 0.30 ms, total 8.40 ms
```

If the GPU device is lost the renderer logs `the graphics device was removed` once and stops
drawing; restart the game.

**Performance:** full-size 8-sample AO is traced at full target resolution (the old automatic
half-size override above 2.6 MP was removed). On the test GPU at 1280×800 a live neighbourhood tour
with AO strength 3 full-size took about 7–8 ms per frame, and a live lot with ray sun + AO strength 3
full-size + reflections measured 8.5 ms total. The renderer logs per-pass GPU timestamps on the first
timed frame and every 180 frames. A device-hang/timeout risk at 3440×1440-class resolutions with
full-size AO plus reflections is still under investigation; if you hit a driver timeout
(`DXGI_ERROR_DEVICE_HUNG`), choose AO Quality "Half Size" or turn AO off.

## Optional PBR-style material metadata (sidecar)

This is a material-metadata extension, not a complete PBR renderer yet: roughness currently widens
the primary reflection cone rather than driving a sampled specular lobe, and IOR scales dielectric
F0 rather than refracting. Full physically based material evaluation is M8-D/M10 in the revised
scope. Set `NEOTS2_PBR_MATERIALS` to a plain-text file, one material per line (`#` comments allowed):

```
# <material name, or * for every material without its own entry>   key=value ...
fenceMoroccanGate   roughness=0.35  metallic=0.6  albedo=1,1,1  ior=1.5  emission=1
*                   roughness=0.0
```

Keys: `albedo=r,g,b`, `roughness=0..1` (0 = off; above 0 widens the reflected lobe), `metallic=0..1`,
`ior=1..3` (dielectric F0), `emission=0..16`, `opacity=0..1`, `cutoff=0..1` (replaces the material's
alpha-test cutoff). Unset = faithful default mode. The project never derives maps from game textures
automatically and never modifies game data; keep any curated metadata free of proprietary content.
Details: [docs/materials-m7.md](docs/materials-m7.md).

## Known issues and limitations (alpha)

- **Not full renderer parity yet:** projected Sim/lamp shadows, particles/effects playback,
  caustics, soft skin lighting, snow, cel shading, some `scene.frag` branches and many material
  features are missing or partial. Use `--renderer sdlgpu` for NeoTS2's complete renderer.
- **Family preview / portraits:** the city-view family cloud, family pictures and Sim thumbnails
  rely on `drawInstancesToImage`, which the DXR backend does not implement yet, so those pictures do
  not appear.
- **Sims:** GPU skinning is implemented and animated Sims are in the ray scene (traced sun
  shadows, AO, reflections), but close-up pose/hair/face verification is pending. Mesh additions and
  replacements during play are applied incrementally into reserved geometry buffers (only the new
  mesh bytes, images and cut-outs are uploaded; existing ray BLASes stay valid). `setSurroundings`
  refreshes the lot's imposter surroundings and sea haze incrementally too; a changed terrain
  paint/road/water-sheet, mesh removal or exhausting the reserved room still uses the full rebuild
  path, so rare hitches remain.
- **Neighbourhood hangs on earlier builds:** older crash reports (high-resolution neighbourhood
  flight, builds before the animated-household fix) were not individually re-tested; see
  [docs/device-hang-t19.md](docs/device-hang-t19.md) and
  [docs/bugfix-device-hung-sims.md](docs/bugfix-device-hung-sims.md).
- **Receivers:** terrain and roads receive AO (with residual dark wedges at some road bends/terrain
  breaks); lot imposters and the water sheet still receive neither AO nor sun. The neighbourhood
  overview has no traced sun pass yet, so its terrain/roads receive AO only.
- **Temporal filters:** no motion vectors yet; animated foliage shadows and fast disocclusions can
  blend with history or restart the history. Reflections remain single-sample per frame
  (roughness-cone grain/shimmer); off-screen reflection hits are flat-shaded without general
  material textures.
- **Visual bug under investigation:** a thin white background leak at some wall/floor junctions in
  home interiors.
- **Stability:** high-resolution (3440×1440-class) full-size AO + reflections can hit a GPU watchdog
  timeout; device loss is a quiet bail-out, not recovery. Report crashes with the
  `logs/neots2-*.log` and the `crash-*` folder.

## Repository layout and documentation

- `src/render/dxr/` — the native Direct3D 12 / DXR renderer backend (`native_dxr_renderer.*`).
- `src/render/shaders/dxr_*.hlsl` — the backend's HLSL shaders.
- `prebuilt/shaders/` — the 61 compiled DXIL shaders matching the v0.0.1 executable. The release
  zip already packages them as `shaders\` next to `neots2.exe`; they are kept here as well for
  source builds/reference, and GitHub's source archives include this folder.
- [NATIVE_DXR_ALPHA.md](NATIVE_DXR_ALPHA.md) — alpha source-drop notes: build, run, verification,
  limits, credits.
- [docs/progress.md](docs/progress.md) — milestone status, task board and path-tracing rules.
- [docs/audit-visual-fidelity.md](docs/audit-visual-fidelity.md) — visual-fidelity audit and the
  P0.1–P0.3 work (timestamps, temporal AO/sun, default ray sun, receivers).
- [docs/bugfix-p0.md](docs/bugfix-p0.md) — play-test bug triage against the SDL GPU reference.
- [docs/p03-receivers.md](docs/p03-receivers.md) — terrain/road receiver increment and open items.
- [docs/m5-m6-closeout.md](docs/m5-m6-closeout.md), [docs/materials-m7.md](docs/materials-m7.md),
  [docs/device-hang-t19.md](docs/device-hang-t19.md), [docs/pool-reflection-fix.md](docs/pool-reflection-fix.md)
  and the per-slice reports under `docs/`.
- Everything else in the tree is NeoTS2 as upstream ships it (see [README.NeoTS2.md](README.NeoTS2.md)
  and [BUILDING.md](BUILDING.md)).

## Credits, legal and license

- **NeoTS2** — engine, tools, launcher and renderer interface by Asli-s and NeoTS2 contributors
  (<https://github.com/Asli-s/NeoTS2>); upstream credits and library list are in
  [README.NeoTS2.md](README.NeoTS2.md). This modification is not affiliated with or endorsed by the
  NeoTS2 project.
- **The Sims 2 Ray Tracing [NeoTS2]** — the native DXR renderer (`src/render/dxr/`,
  `src/render/shaders/dxr_*`), its documentation and PBR metadata layer; see
  [docs/progress.md](docs/progress.md) for what was added per milestone.
- **The Sims 2** is a trademark of Electronic Arts Inc.; The Sims and the plumbob are trademarks of
  Electronic Arts Inc. This is an independent fan modification, not affiliated with or endorsed by
  Electronic Arts or Maxis. No game assets are included or modified; you must own the game.
- **License:** NeoTS2 is licensed under MIT with the Commons Clause ([LICENSE](LICENSE)). That
  license covers the tree and this modification alike: you may use, modify, share and build mods on
  it, but not sell NeoTS2 itself or a product that is essentially NeoTS2. Third-party libraries
  (SDL 3, FreeType, Dear ImGui, stb, Lua, Speex, Noto Sans) keep their own licenses; see
  [docs/licensing-and-dependencies.md](docs/licensing-and-dependencies.md).
