# The Sims 2 Ray Tracing [NeoTS2] — alpha source drop

**The Sims 2 Ray Tracing [NeoTS2] is a NeoTS2-compatible modification** (not the official NeoTS2 release and not
affiliated with or endorsed by the NeoTS2 project): it takes the NeoTS2 source tree as its base
and adds an **opt-in Windows-native Direct3D 12 + hardware DXR renderer backend**
(`--renderer dxr`, Strategy C: a dedicated `IRenderer` backend). Game simulation, UI, saves and
NeoTS2's SDL GPU renderer are unchanged, and SDL GPU remains the default. Project entry point and
identity: [README.md](README.md); the upstream NeoTS2 readme is kept verbatim as
[README.NeoTS2.md](README.NeoTS2.md). This alpha runs the menu, the neighbourhood and lots with
ray-traced reflections, ambient occlusion, optional ray-traced sun shadows, water and a
neighbourhood pass, and it has the known limits listed below.

Branch: `feature/native-dxr-renderer` (local commits, not pushed). No game files are included or
modified; you need your own copy of The Sims 2 (Legacy Collection / Ultimate Collection) as
upstream NeoTS2 requires.

## Requirements

- Windows 10/11 x64.
- A DXR-capable GPU. Developed and verified on an **NVIDIA GeForce RTX 2070 (8 GB)**, driver
  32.0.16.1062, DXR tier 1.2, binding tier 3. Other RTX 20/30/40 cards should work but are untested.
- Build toolchain per upstream [BUILDING.md](BUILDING.md): CMake ≥ 3.20, Visual Studio 2022 with the
  C++ workload and Windows SDK (DXC), SDL 3 development package, FreeType 2.13.
- Your own Sims 2 installation (the app reads `The Sims 2 Legacy Collection` or Ultimate Collection
  from its folder).

## Build

From the repository root (the same commands as `BUILDING.md`, plus the shader target):

```
cmake -S . -B build -A x64 -DSDL3_DIR=<SDL3>/cmake -Dfreetype_DIR=<FreeType>/lib/cmake/freetype
cmake --build build --config Release --target neots2 --parallel
```

The HLSL shaders (`src/render/shaders/dxr_*.hlsl`, `road.*`, `imposter.*`, `sky.*`, `terrain.*`,
`ui.*`) are compiled with DXC by the build into `build/Release/shaders/*.dxil`; the renderer loads
them from the `shaders` folder next to `neots2.exe`. `neots2-launcher` is built the same way.

## Run

Use the launcher and pick **"Native DXR (experimental, Direct3D 12)"** in the Renderer box, or start
the app directly:

```
neots2.exe "<game install folder>" --menu --user "<save folder>" --renderer dxr --fit-screen --no-game-tips
```

A lot can also be viewed without the menu (useful for screenshots and benchmarks):

```
neots2.exe "<game install folder>" "<...>\N001_Lot82.package" --renderer dxr --shot out.png
```

Other switches: `--renderer sdlgpu` forces the original renderer; `NEOTS2_DXR=1` selects DXR
through the environment for the launcher; `--gpu-debug` turns on the D3D12 debug layer and
GPU-based validation (slow; reports `0 debug errors, N debug warnings` at exit on the off-screen
path); `--pool-style-sea` (neighbourhood) and `--pool-style-ponds` (lots) are optional look
options; `--sun-shadows` / the game's Sun Shadows "Realistic" option enables ray-traced sun
shadows. The game's AO Quality "Half Size" option is honoured (`--full-size-occlusion` forces full
size at CLI for tests).

**How to tell DXR is active** in `logs/neots2-*.log`:

```
dxr: native Direct3D 12 / DXR renderer ready in 0.5 s (SDL GPU not initialised)
drawing with NVIDIA GeForce RTX 2070, driver 32.0.16.1062 (direct3d12 native dxr) in a 3422 x 1338 window
dxr: native frame 3422x1338: 4597 scene draws (… 2 water draws: 1 pond, 1 pool, 0 sea), … ray-traced reflections, ray-traced AO
```

If DXR cannot start (no DXR GPU, unsupported system) the backend logs why and falls back to SDL GPU
at start-up; it cannot switch renderers mid-session. After a GPU device loss it logs
`the graphics device was removed` once and stops drawing — restart the game.

### Performance and GPU watchdog

Full-size 8-sample AO plus reflections at 1440p-class resolutions is heavy. **Above ~2.6 megapixels
(2560×1080 and up, including 3440×1440 / 3422×1338) a requested full-size AO pass is traced at half
size automatically** (bilinearly upsampled, like the game's Half Size option) to keep one GPU
submission inside the Windows watchdog; the log notes it once. 1080p and below keep full-size AO
as requested. If you still hit a driver timeout (`DXGI_ERROR_DEVICE_HUNG`) or want more headroom,
choose AO Quality "Half Size" or turn AO off; Sun Shadows "Classic" (the recommended setting for
the look) avoids the realistic shadow pass. M11 (optimisation/hardening) is where proper budgets,
GPU timestamps and device-loss handling are planned.

## What is in this alpha

Verified on the development machine with `--gpu-debug` (0 debug errors/warnings where the path
reports it):

- **Native D3D12/DXR backend** inside the game: device/queue/flip swapchain on the game's window,
  DXR tier check, fallback to SDL GPU, texture/sprite/sky/terrain/UI upload, UI sprites, skybox,
  painted terrain, the game's sun/terrain/UI shaders reused as DXIL.
- **Materials and lighting (opaque/layers/blended lists):** base textures, alpha-test cut-outs,
  wall masks, light maps, unlit, vertex and per-pixel normal-mapped lights, specular highlights,
  emissive, vertex colours, skinning is **not** ported (see limits).
- **Ray-traced sun shadows** (optional, Realistic): BLAS/TLAS cache, soft sun disc, cut-out and
  wall-mask aware.
- **Reflections and AO through one shared ray path** (`dxr_gi.hlsl`): ray-traced AO (optional,
  8 samples, half-size option), environment-cube / mirror / glossy specular reflections, textured
  and sun-masked hit fallback, mirror bounces, screen-space colour copy for visible hits,
  distance-relative visibility test.
- **Water:** ponds, pools, the neighbourhood water sheet and pool-style sea (`skirtSea`), all
  reflecting through the shared ray path.
- **Neighbourhood:** roads, lot imposters (terrain/walls/object slices/roofs), water sheet,
  pool-style sea, moving cars; terrain, lot imposters and roads as stand-in instances in the ray
  scene.
- **M7 material layer (slices 1–2):** optional PBR metadata sidecar (below) with albedo,
  roughness, metallic, dielectric IOR, emission, opacity and alpha-test cutoff; faithful default
  mode is byte-identical to the renderer without metadata; per-hit albedo/metallic/emission in the
  ray hit fallback.

### Optional PBR metadata sidecar

Set `NEOTS2_PBR_MATERIALS` to a plain-text file, one material per line (`#` comments allowed):

```
# <material name, or * for every material without its own entry>   key=value ...
fenceMoroccanGate   roughness=0.35  metallic=0.6  albedo=1,1,1  ior=1.5  emission=1
*                   roughness=0.0
```

Keys: `albedo=r,g,b` (diffuse multiplier), `roughness=0..1` (0 = off; above 0 widens the reflected
lobe by roughness² per pixel), `metallic=0..1` (diffuse fades, reflections take the albedo),
`ior=1..3` (dielectric F0 = ((ior−1)/(ior+1))², default 1.5), `emission=0..16` (emissive scale),
`opacity=0..1` (alpha multiplier), `cutoff=0..1` (replaces the material's alpha-test cutoff).
Unset variable = faithful default mode. Malformed lines are reported and skipped. The sidecar is
never committed and the renderer never derives maps from game textures automatically; keep any
curated metadata free of proprietary content.

## Known limits (see `docs/` for the full register)

- **Not a finished game renderer:** skinned Sims/skinning, particles/effects playback (street
  effects, plumbob particle effects), projected Sim/lamp shadows, snow, cel shading, caustics,
  underwater/pool-sea haze, detail textures, tile animation and other `scene.frag` branches are
  not ported or only partly; see `docs/progress.md`, `docs/materials-m7.md`.
- **Denoising/temporal reconstruction (M8) is not implemented:** single-sample AO grain and
  reflection shimmer are expected. No spatial-only blur is baked in by design (path-tracing
  compatibility rules in `docs/progress.md`).
- **Path tracing (M9), dynamic geometry/skinning (M10), optimisation/hardening (M11)** are future
  milestones.
- **Visual differences that are accepted/documented:** water reflections are ray-traced rather
  than SDL's mirrored render (ponds reflect traced sky/trees; pool reflections now carry all three
  colour channels — the earlier red/mauve pool cast was a channel-packing bug fixed in `0824ffd`,
  see `docs/pool-reflection-fix.md`). Pool-style sea has no screen-space mirror blur.
- **Ray scene limits:** with Sun Shadows "Realistic" the ray scene is the sun-caster set, so
  mirrors and the imposter/road stand-ins are not in it; terrain/roads/imposters are not ray
  receivers; the water sheet is not in the ray scene.
- **Stability:** the renderer ran the menu, neighbourhood and lots on the development machine; one
  live GPU watchdog timeout was reproduced at 3422×1338 with full-size AO + reflections in the
  neighbourhood and is mitigated by the automatic half-size AO above ~2.6 MP described above.
  Device loss handling is a quiet bail-out, not recovery. Report other crashes with the
  `logs/neots2-*.log` and the `crash-*` report folder.
- **Roughness/Fresnel:** specular reflection weight is coefficient/power based; metadata roughness
  only widens the reflection cone (one ray per pixel); no Fresnel-at-view or energy bookkeeping.

## References (inside this tree)

- `docs/progress.md` — milestone/backlog status, path-tracing compatibility rules.
- `docs/m5-m6-closeout.md` — formal M5–M6 register (T13–T19), verified baseline hashes, carried-over list.
- `docs/materials-m7.md` — M7 material layer/PBR metadata, channels, verification.
- `docs/device-hang-t19.md` — device-hang diagnosis, TLAS/NaN-AO fixes, stand-in AO fix, TDR workload cap.
- `docs/neighborhood-t19.md`, `docs/reflections-t18.md`, `docs/specular-reflections-t17.md`,
  `docs/terrain-t16.md`, `docs/native-reflections-ao-m6.md`, `docs/native-sun-shadows-m58.md`,
  `docs/native-raster-m57.md`, `docs/native-raster-m56.md`, `docs/native-backend-m55.md` — design and
  evidence per slice.
- `docs/hardware-capabilities.md`, `docs/dxr-integration-decision.md`, `docs/licensing-and-dependencies.md`.

Captures, logs and the isolated save referenced by the docs (`artifacts/`, `baseline-save/`,
`build/`) live outside this source tree in the development workspace and are not part of the zip.

## Credits and license

Upstream NeoTS2 by Asli-s and contributors ([README.NeoTS2.md](README.NeoTS2.md)); The Sims 2 Ray
Tracing [NeoTS2] is an independent NeoTS2-compatible modification (not the official NeoTS2 release, not affiliated with or
endorsed by the NeoTS2 project) that adds the native DXR backend on branch
`feature/native-dxr-renderer`. The upstream license (`LICENSE`, MIT with the Commons Clause) applies
to the whole tree; SDL 3, FreeType, Dear ImGui, stb and other dependencies keep their own licenses
— see `LICENSE` and `docs/licensing-and-dependencies.md`. The Sims 2 is a trademark of Electronic
Arts Inc.; no game assets are distributed or modified here.
