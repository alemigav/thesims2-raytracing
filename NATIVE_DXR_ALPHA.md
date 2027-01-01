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
- A DXR-capable GPU. Developed and verified on an **NVIDIA GeForce Turing-class GPU (8 GB)**, driver
  32.0.16.1062, DXR tier 1.2, binding tier 3. Other NVIDIA ray-tracing-capable cards (Turing and newer) should work but are untested.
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
options; ray-traced sun shadows are the native DXR renderer's default sun path (in the live game
whatever the game's Sun Shadows option says: Classic is treated as ray-traced because the projected
shadow pictures are not ported; `--sun-shadows` remains the explicit CLI flag for the lot path).
The game's AO Quality "Half Size" option is honoured (`--full-size-occlusion` forces full size at CLI
for tests).

**How to tell DXR is active** in `logs/neots2-*.log`:

```
dxr: native Direct3D 12 / DXR renderer ready in 0.5 s (SDL GPU not initialised)
drawing with NVIDIA GeForce Turing-class GPU, driver 32.0.16.1062 (direct3d12 native dxr) in a 3422 x 1338 window
dxr: native frame 3422x1338: 4597 scene draws (… 2 water draws: 1 pond, 1 pool, 0 sea), … ray-traced reflections, ray-traced AO
```

If DXR cannot start (no DXR GPU, unsupported system) the backend logs why and falls back to SDL GPU
at start-up; it cannot switch renderers mid-session. After a GPU device loss it logs
`the graphics device was removed` once and stops drawing — restart the game.

### Performance and GPU watchdog

Full-size 8-sample AO plus reflections at 1440p-class resolutions is heavy. A full-size AO request
is honoured at the full target resolution again (the earlier silent half-size override above
~2.6 MP was removed by the audit's P0.1 so the image stays sharp; full-size AO measured 22.8 ms of
a 53.3 ms frame at 3422×1338 on the test GPU). The renderer records per-pass GPU timestamps and logs
`dxr: gpu passes (frame N): geometry … ms, TLAS … ms, sun … ms, AO … ms, scene … ms, reflections …
ms, total … ms` on the first timed frame and every 180 frames. In the scripted neighbourhood tour
at 1280×800 with AO strength 3 full-size, steady live frames take about 7–8 ms in total (no lot
sun). A live lot at 1280×800 with the default ray-traced sun, AO strength 3 full-size and
reflections measured 8.5 ms total (sun 2.5 ms, AO 2.7 ms); the temporal sun filter runs on lots by
default now. If you hit a driver timeout (`DXGI_ERROR_DEVICE_HUNG`) or want more headroom, choose
AO Quality "Half Size" or turn AO off; the game's Sun Shadows Classic/Realistic choice no longer
changes the native DXR path. The 3422×1338 device-hang is still under investigation — steady
full-size AO measured ~23 ms, so it is not ordinary frame cost (`docs/audit-visual-fidelity.md` §5).

## What is in this alpha

Verified on the development machine with `--gpu-debug` (0 debug errors/warnings where the path
reports it):

- **Native D3D12/DXR backend** inside the game: device/queue/flip swapchain on the game's window,
  DXR tier check, fallback to SDL GPU, texture/sprite/sky/terrain/UI upload, UI sprites, skybox,
  painted terrain, the game's sun/terrain/UI shaders reused as DXIL.
- **Materials and lighting (opaque/layers/blended lists):** base textures, alpha-test cut-outs,
  wall masks, light maps, unlit, vertex and per-pixel normal-mapped lights, specular highlights,
  emissive, vertex colours, skinning is **not** ported (see limits).
- **Ray-traced sun shadows** (default sun path for native DXR; the CLI lot path uses them by
  default too, `--sun-shadows` is still accepted): BLAS/TLAS cache, soft sun disc, cut-out and
  wall-mask aware. The visibility is accumulated over live frames through an RGBA16F history
  (camera-distance rejection, oriented G-buffer normal agreement where the scene has one, resets
  when the sun direction or target size changes, sun-disc pattern rotated every frame by the golden
  angle) so penumbrae integrate many more disc samples than the eight traced per frame.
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
- **Denoising/temporal reconstruction (M8) is only partly in:** ambient occlusion is accumulated
  over live frames (ping-pong RGBA16F history, reprojection by the previous view-projection,
  rejection by camera distance and oriented surface normal, sample pattern rotated every frame),
  which smooths AO grain on still and slowly moving views. Ray-traced sun visibility is accumulated
  the same way (camera-distance rejection plus the oriented G-buffer normal where the surface has
  one, sun-disc pattern rotated every frame, history reset on sun-direction/target change). There
  are no motion vectors yet, so a moving object can briefly
  keep a stale-AO or stale-sun trail, animated foliage shadows smooth with the ~10-frame history,
  and camera cuts restart the histories. Reflections remain single-sample per frame (roughness-cone
  grain, shimmer) and no temporal filter is applied to them yet. No spatial-only blur is baked in by
  design (path-tracing compatibility rules in `docs/progress.md`). Off-screen `--shot` renders one
  frame and so always shows the raw, unaccumulated first frame.
- **Path tracing (M9), dynamic geometry/skinning (M10), optimisation/hardening (M11)** are future
  milestones.
- **Visual differences that are accepted/documented:** water reflections are ray-traced rather
  than SDL's mirrored render (ponds reflect traced sky/trees; pool reflections now carry all three
  colour channels — the earlier red/mauve pool cast was a channel-packing bug fixed in `0824ffd`,
  see `docs/pool-reflection-fix.md`). Pool-style sea has no screen-space mirror blur.
- **Ray scene:** one TLAS holds both the sun casters (InstanceMask bit 0x02) and the full GI scene
  (bit 0x01, including mirror glass and the neighbourhood imposter/road stand-ins); sun rays trace
  only casters while AO/reflection rays trace the full GI scene. Terrain and roads receive AO (and
  ray sun when a sun pass runs) through the first receiver increment; lot imposters and the water
  sheet do not yet; the neighbourhood overview has no traced sun pass.
- **Stability:** the renderer ran the menu, neighbourhood and lots on the development machine; one
  live GPU watchdog timeout was reproduced at 3422×1338 with full-size AO + reflections in the
  neighbourhood. The automatic half-size cap that briefly mitigated it was removed again (P0.1)
  and the cause is still open; the per-pass log above is the instrument for finding it
  (`docs/audit-visual-fidelity.md` §5). At 1280×800 the scripted neighbourhood tour ran 360+ live
  frames cleanly. Device loss handling is a quiet bail-out, not recovery. Report other crashes with the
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
