# The Sims 2 Ray Tracing [NeoTS2]

**A NeoTS2-compatible modification that adds an opt-in Windows-native Direct3D 12 + hardware DXR
ray-tracing renderer to [NeoTS2](https://github.com/Asli-s/NeoTS2), the open-source 64-bit engine
for The Sims 2.**

The project is called **The Sims 2 Ray Tracing [NeoTS2]**: ray tracing for The Sims 2 as a
NeoTS2-compatible modification (the bracketed `[NeoTS2]` marks the engine it builds on). It is an
independent modification built on top of the NeoTS2 source tree. It does not
replace NeoTS2 and is not the official NeoTS2 project: game simulation, UI, saves, tools and the
original SDL GPU renderer are NeoTS2's and are left as they are; this modification adds a new
backend (`--renderer dxr`) and everything that belongs to it. The upstream NeoTS2 README is kept
unaltered as [README.NeoTS2.md](README.NeoTS2.md) for attribution and reference; where the two
differ, NeoTS2's own repository is the authority on NeoTS2 itself.

- Compatibility: NeoTS2 `0.4.8-dev` source base (engine version string and launcher remain NeoTS2's).
- Modification branch: `feature/native-dxr-renderer`.
- Status: **alpha** — it runs the menu, neighbourhood and lots, and it has the known limits below.

> **You need your own copy of The Sims 2** (Legacy Collection / Ultimate Collection). Neither
> NeoTS2 nor this modification includes any game files.

## What the modification adds

An additional renderer backend, selected per launch, that draws NeoTS2's scenes natively with
Direct3D 12 and traces rays on the GPU's DXR hardware:

- **Ray-traced reflections** through one shared ray path: environment-cube materials, mirrors,
  glossy specular materials, and water (ponds, pools, the neighbourhood water sheet and the
  pool-style sea). Visible hits take the frame's rendered colour; off-screen hits are shaded with
  material data; mirrors bounce up to three times.
- **Ray-traced ambient occlusion** (optional, 8 samples, full or half size).
- **Ray-traced sun shadows** (optional, the game's Sun Shadows "Realistic" setting; soft sun disc,
  cut-out and wall-mask aware). "Classic" remains the recommended look for the hybrid renderer.
- **Neighbourhood pass**: roads, lot imposters, water sheet, pool-style sea, cars; terrain, lot
  imposters and roads join the ray scene as stand-in instances.
- **Material layer (M7, in progress)**: optional PBR metadata sidecar (albedo, roughness, metallic,
  dielectric IOR, emission, opacity, alpha-test cutoff) keyed by material name; with no sidecar the
  faithful default mode is byte-identical to the renderer without metadata.

Everything is opt-in: without `--renderer dxr` (or the launcher's Renderer choice) NeoTS2 runs its
normal renderer.

## Requirements

- Windows 10/11 x64.
- A DXR-capable GPU. Developed and verified on an **NVIDIA GeForce RTX 2070 (8 GB)**, driver
  32.0.16.1062. Other RTX-class cards are untested.
- Build toolchain of NeoTS2 (see [BUILDING.md](BUILDING.md), upstream's guide): CMake ≥ 3.20,
  Visual Studio 2022 with the C++ workload and Windows SDK (DXC), SDL 3, FreeType 2.13.
- Your own Sims 2 installation.

## Build

```
cmake -S . -B build -A x64 -DSDL3_DIR=<SDL3>/cmake -Dfreetype_DIR=<FreeType>/lib/cmake/freetype
cmake --build build --config Release --target neots2 --parallel
```

The DXR shaders (`src/render/shaders/dxr_*.hlsl` and the road/imposter/sky/terrain/UI shaders) are
compiled by the build into `build/Release/shaders/*.dxil`; the renderer loads them from the
`shaders` folder next to `neots2.exe`. `neots2.exe` and `neots2-launcher.exe` build as upstream.

## Run

- **Launcher:** build and start `neots2-launcher`, then choose **"Native DXR (experimental,
  Direct3D 12)"** in the Renderer box.
- **Command line:**

```
neots2.exe "<game install folder>" --menu --user "<save folder>" --renderer dxr --fit-screen --no-game-tips
```

- **Single lot shot / benchmark (no menu):**

```
neots2.exe "<game install folder>" "<...>\N001_Lot82.package" --renderer dxr --shot out.png
```

Other switches: `--renderer sdlgpu` forces NeoTS2's original renderer; `NEOTS2_DXR=1` selects DXR
through the environment; `--gpu-debug` enables the D3D12 debug layer and GPU-based validation
(slow); `--pool-style-ponds` and `--pool-style-sea` are optional look settings; `--sun-shadows`
(or the game's Realistic option) enables ray-traced sun shadows. If DXR cannot initialise, the
renderer logs why and falls back to SDL GPU at start-up; it cannot switch mid-session.

**How to tell DXR is active** in `logs/neots2-*.log`:

```
dxr: native Direct3D 12 / DXR renderer ready in 0.5 s (SDL GPU not initialised)
drawing with NVIDIA GeForce RTX 2070, driver 32.0.16.1062 (direct3d12 native dxr) in a 3422 x 1338 window
dxr: native frame 3422x1338: 4597 scene draws (… 2 water draws: 1 pond, 1 pool, 0 sea), … ray-traced reflections, ray-traced AO
```

If the GPU device is lost, the renderer logs `the graphics device was removed` once and stops
drawing; restart the game.

## Performance note (GPU watchdog)

Full-size 8-sample AO plus reflections is heavy above 1080p. **Above ~2.6 megapixels (2560×1080
and up, including 3440×1440) a requested full-size AO pass is traced at half size automatically**
(the same bilinear upsample as the game's Half Size option) to keep a GPU submission inside the
Windows watchdog; the log notes it once. 1080p and below keep full-size AO. If you still hit a
driver timeout (`DXGI_ERROR_DEVICE_HUNG`), choose AO Quality "Half Size" or turn AO off.

## Optional PBR metadata (sidecar)

Set `NEOTS2_PBR_MATERIALS` to a plain-text file, one material per line (`#` comments allowed):

```
# <material name, or * for every material without its own entry>   key=value ...
fenceMoroccanGate   roughness=0.35  metallic=0.6  albedo=1,1,1  ior=1.5  emission=1
*                   roughness=0.0
```

Keys: `albedo=r,g,b`, `roughness=0..1` (0 = off; above 0 widens the reflected lobe), `metallic=0..1`,
`ior=1..3` (dielectric F0), `emission=0..16`, `opacity=0..1`, `cutoff=0..1` (replaces the material's
alpha-test cutoff). Unset = faithful default mode. The modification never derives maps from game
textures automatically and never modifies game data; keep any curated metadata free of
proprietary content. Details: [docs/materials-m7.md](docs/materials-m7.md).

## Known limits (alpha)

- Not every NeoTS2 feature is rendered natively yet: skinned Sims, particle/effect playback,
  projected lamp/Sim shadows, snow, cel shading, caustics, haze, detail textures and other material
  branches are missing or partial in the DXR backend. Use `--renderer sdlgpu` for the complete
  NeoTS2 renderer.
- No temporal denoising yet: AO grain and reflection shimmer are expected. Path tracing, dynamic
  geometry and performance hardening are later milestones.
- Documented look differences: ray-traced water instead of mirrored-render water; pool-style sea
  has no screen-space mirror blur; Realistic sun-shadow frames leave mirrors/imposters out of the
  ray scene.
- Alpha stability: known GPU-watchdog risk at high resolutions with full-size AO (mitigated as
  described above), no device-loss recovery beyond a quiet bail-out.

The full list, verification hashes and evidence per milestone are in the docs below and in
[NATIVE_DXR_ALPHA.md](NATIVE_DXR_ALPHA.md).

## How this modification is organised

- `src/render/dxr/` — the native Direct3D 12 / DXR `IRenderer` backend (`native_dxr_renderer.*`).
- `src/render/shaders/dxr_*.hlsl` — the backend's HLSL shaders (scene, depth, G-buffer, GI/reflection/
  AO library, sun shadows, water, composite, pattern).
- `NATIVE_DXR_ALPHA.md` — alpha source-drop notes: build, run, verification, limits, credits.
- `docs/` — design and evidence documents: start at [docs/progress.md](docs/progress.md) (status,
  revised task board, path-tracing rules), [docs/m5-m6-closeout.md](docs/m5-m6-closeout.md)
  (closed M5–M6 register, verified baseline hashes), [docs/materials-m7.md](docs/materials-m7.md),
  [docs/device-hang-t19.md](docs/device-hang-t19.md), [docs/pool-reflection-fix.md](docs/pool-reflection-fix.md),
  and the per-slice reports (`native-backend-m55.md`, `native-raster-m56.md`,
  `native-raster-m57.md`, `native-sun-shadows-m58.md`, `native-reflections-ao-m6.md`,
  `terrain-t16.md`, `specular-reflections-t17.md`, `reflections-t18.md`, `neighborhood-t19.md`).
- Everything else in the tree is NeoTS2 as upstream ships it (see [README.NeoTS2.md](README.NeoTS2.md)
  and [BUILDING.md](BUILDING.md)).

## Credits, legal and license

- **NeoTS2** — engine, tools, launcher and renderer interface by Asli-s and NeoTS2 contributors
  (https://github.com/Asli-s/NeoTS2); the upstream credits and library list are in
  [README.NeoTS2.md](README.NeoTS2.md). This modification is not affiliated with or endorsed by the
  NeoTS2 project.
- **The Sims 2 Ray Tracing [NeoTS2]** — the modification's native DXR renderer (`src/render/dxr/`, `src/render/shaders/dxr_*`),
  its docs and PBR metadata layer; see `docs/progress.md` for what was added per milestone.
- **The Sims 2** is a trademark of Electronic Arts Inc.; The Sims and the plumbob are trademarks of
  Electronic Arts Inc. This is an independent fan modification, not affiliated with or endorsed by
  Electronic Arts or Maxis. No game assets are included or modified; you must own the game.
- **License:** NeoTS2 is licensed under MIT with the Commons Clause ([LICENSE](LICENSE)). That
  license covers the tree and this modification alike: you may use, modify, share and build mods on
  it, but not sell NeoTS2 itself or a product that is essentially NeoTS2. Third-party libraries
  (SDL 3, FreeType, Dear ImGui, stb, Lua, Speex, Noto Sans) keep their own licenses; see
  [docs/licensing-and-dependencies.md](docs/licensing-and-dependencies.md).
