# M7 / T20 — Faithful material layer and optional PBR metadata

Status: **first slice in** (branch `feature/native-dxr-renderer`). The faithful default mode is
byte-identical to the pre-M7 renderer (lot default `3DC18A64…`); the optional metadata layer is a
sidecar file the user points at, never committed and never derived from game data automatically.

## Scope (engineering prompt, Milestone 7)

Map the original NeoTS2 material model to the ray-tracing renderer without destructively modifying
game assets. Channels only where justified by source data or manually reviewed metadata: albedo,
roughness, metallic (normally low/zero), normal, emission, opacity/alpha-test cutoff, IOR for
selected dielectrics. Preserve textures and lighting by default. Sidecar metadata keyed by stable
local game-resource identifiers or hashes; never commit extracted textures or proprietary content;
do not infer physical maps from painted textures automatically; generated maps must be reviewable
and reversible. Acceptance: a faithful default mode that needs no modification of original data.

## Slice 1 — metadata layer and PBR-aware reflections

### The material record

`Impl::PbrMaterial` (`native_dxr_renderer.cpp`): albedo multiplier rgb (default 1,1,1), roughness
0..1 (default **0 = off**), metallic 0..1 (default 0), dielectric IOR (default 1.5, F0 = 0.04),
emission scale (default 1). A material with no metadata is the faithful default. It travels to the
shaders in two new `DxrMaterial` float4s after the water constants (`DxrMaterial` 400 → 432 bytes,
still inside the 1536-byte draw-constant stride): `pbr0 = (albedo rgb, roughness)`,
`pbr1 = (metallic, ior, emission, unused)`.

### Sidecar file (optional, external)

Environment variable `NEOTS2_PBR_MATERIALS` names a plain-text file; unset or empty = faithful
default mode (logged once at start-up: `dxr: PBR materials: faithful default mode`). Format, one
material per line, `#` starts a comment:

```
# <material name, or * for every material without its own entry>   key=value ...
fenceMoroccanGate   roughness=0.35  metallic=0.6  albedo=1,1,1  ior=1.5  emission=1
*                   roughness=0.0
```

Keys: `albedo=r,g,b`, `roughness=0..1`, `metallic=0..1`, `ior=1..3`, `emission=0..16`. Names are
the scene material names (`scene::Material::name`, case-insensitive) — stable local identifiers
that require no extracted content. Malformed tokens or lines are reported (`line N not
understood, skipped`) and the rest of the file still loads. An unknown path logs a warning and
falls back to faithful defaults. Reversible: remove the variable or the file.

### What the metadata drives

- **Scene shader (`dxr_scene.frag`, raster path).** `albedo` multiplies the diffuse colour/texture
  (all paths that use `albedo`, including unlit and light-map paths); `metallic` scales lit diffuse
  by `1 − metallic`; `emission` scales the emissive term. Defaults are identity.
- **Reflection G-buffer (`dxr_gbuffer.frag`, `dxr_gbuffer_solid.frag`).** For reflective pixels
  (specular category, environment-cube materials, mirrors):
  - reflection weight `= saturate(baseWeight · F0scale · (1 − metallic) + albedo · metallic)`
    for specular and env-cube categories (`baseWeight` is the T17/T14 weight, `F0scale =
    (((ior−1)/(ior+1))²)/0.04`, so IOR 1.5 gives 1 and the faithful weight is unchanged);
  - **roughness** > 0 jitters the stored reflection normal inside a disk of slope `alpha =
    roughness²`, hashed per pixel (interleaved gradient hash of the pixel coordinate) — one ray
    per pixel, so rough surfaces get a wider reflection lobe with stochastic grain that M8/T21 is
    meant to denoise. Roughness 0 skips the jitter entirely.
  - The shared GI ray pass, composite and colour-copy logic are untouched: they already read the
    normal and reflection scale from the G-buffer.

### Not in slice 1 (next slices of M7)

- Normal maps / normal strength: the ray path still reflects about the drawn vertex normal;
  painted bump maps are not reinterpreted as geometry (per the prompt's rule). The scene shader's
  remaining normal-mapped/faithful material behaviours (bump-mapped standard lighting, caustics,
  cel shading, snow, underwater and pool-sea haze, detail textures, tile animation, roof/sim
  lighting variants) are still the un-ported list in `dxr_scene.frag` and follow as the "faithful
  material layer" slice.
- Opacity / alpha-test cutoff override and IOR-driven refraction (transparency in the hit test)
  are not added; cut-out opacity stays the material's own.
- Ray-hit fallback shading (`dxr_gi.hlsl` `GiHit`) still uses the material colour and cut-out
  texel; per-hit albedo/roughness/emission from metadata (and a shadow-draw table row for it) is
  the next step, together with the `albedo`/`emission` channels on hits.
- No automatic derivation of roughness/normals from painted textures; no generated maps.

## Verification (`artifacts/dxr-m6/`, `artifacts/dxr-m7/`)

| Run | Sidecar | Result |
| --- | --- | --- |
| Lot default, `--gpu-debug` | none | `3DC18A6417DDE5BE…` (`t20_default_dbg.png`) — **identical** to the pre-M7 build; log `PBR materials: faithful default mode`; 0 debug errors/warnings |
| Lot default, `--gpu-debug` | `* roughness=0.45` | `10907E1A…` (`t20_pbr_rough_dbg.png`); 0 debug errors/warnings; vs default mean 0.018/255, 0.17 % of pixels > 4, 0.02 % > 24, max 40; changes sit only on reflective surfaces (`artifacts/dxr-m7/pbr_rough_diff.png`: pond edge, pool, windows, indoor highlights) |
| Lot default | `* albedo=0.85,0.85,1.0` | `F12E97F3…` (`t20_pbr_tint.png`); whole-scene tint/dim as expected: mean 2.39/255, 21.7 % > 4, max 39 |
| Lot default | `bad.txt` (two malformed lines, one valid entry) | 2 `line N not understood, skipped` warnings, 1 entry loaded, default hash `3DC18A64…` (`t20_pbr_bad.png`) — a malformed file cannot change the faithful look |

Test sidecars live in `artifacts/dxr-m7/` (outside the repository); no game assets or derived maps
are stored or committed. Run with e.g. `$env:NEOTS2_PBR_MATERIALS = "...\\rough.txt"` before
`artifacts\dxr-m6\run_t14.ps1`.
