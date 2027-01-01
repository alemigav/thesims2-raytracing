# Renderer capability compatibility matrix

M8-A (A4) truthfulness deliverable. One row per capability advertised through
`NativeDxrRenderer::capabilities()` or documented as supported. Status values: **Verified** (test
evidence exists and currently passes), **Partial** (implemented with known scope limits),
**Missing** (not implemented; capability reported false or visual output absent), **Known bug**
(implemented but a failing regression is open). Every row must name a test or capture; update this
file whenever a capability or `capabilities()` value changes.

| Capability / feature | `capabilities()` flag | DXR backend status | Evidence / test | Open task |
| --- | --- | --- | --- | --- |
| Native D3D12 device, swapchain, live frames, resize | — | Verified | `docs/native-backend-m55.md`, `native-raster-m56/57.md`; live lot runs in `artifacts/dxr-m6/*live*` | — |
| Menu / neighbourhood / lot scene raster (opaque, layers, blended) | — | Verified (with feature gaps below) | `docs/native-raster-m57.md`, `docs/neighborhood-t19.md`; clean `--gpu-debug` lot shot `EE930246…` | — |
| Textures, light maps, cut-outs, wall masks, normal-mapped per-pixel lights, specular, emissive | `bumpMapping=false`, `floorWallNormalMapping=false`, `materialDetailBumps` etc. reported off | Partial: basic paths verified; several `scene.frag` branches missing | `docs/native-raster-m57.md`, `docs/native-sun-shadows-m58.md` §8.5 | F2/F3 |
| GPU skinning (raster) | `gpuSkinning=true` | Partial: `dxr_skinned.vert` poses morphs/joints/eyes for raster; close-up pose verification pending; skinned geometry not yet in the ray scene | `docs/bugfix-p0.md` §1; default lot draws +9 skinned draws (+2,491 tris), clean debug | B1–B4, F3 |
| Ray-traced sun shadows on lots | `sunShadows=true` | Verified: default sun path for DXR, soft sun disc, temporal history, cut-out/wall-mask aware | `docs/audit-visual-fidelity.md` §8, §8.1; `docs/p03-decoupling.md`; default lot `--gpu-debug` clean | — |
| Ray-traced ambient occlusion | — (`setAmbientOcclusion`) | Verified on opaque/layers; temporal accumulation + per-frame rotated samples | `docs/audit-visual-fidelity.md` §6, §7; live runs in `artifacts/dxr-m6/p02*`, `p03*` | E1–E4 |
| Terrain/road AO receivers | — | Partial: terrain and roads receive AO (and sun when traced); residual dark wedges at some road bends/terrain breaks | `docs/p03-receivers.md`, `p03_rx_hood_clamp.png` | P0-c |
| Lot imposter / water-sheet receivers | — | Missing | `docs/p03-receivers.md` | P0-c |
| Ray-traced reflections: env-cube, mirror, glossy, pond/pool water, water sheet, pool-style sea | `waterReflection=false` (ray path replaces it) | Partial: TLAS/GI membership restored in v0.1.1; visible-hit colour copy; off-screen hits flat-textured; mirror fidelity still reported wrong by play-test | `docs/reflections-t18.md`, `docs/neighborhood-t19.md`, `docs/p03-decoupling.md`; P0-a open | D1–D3, E4 |
| Environment-cube textures | `hasEnvCube` uses validity only | Missing as textures (replaced by ray-traced reflections) | `docs/native-reflections-ao-m6.md` | F2 |
| PBR-style material metadata (`NEOTS2_PBR_MATERIALS`) | — | Partial: albedo/roughness/metallic/IOR/emission/opacity/cutoff consumed; roughness only widens primary cone, IOR only scales F0; not full PBR | `docs/materials-m7.md`; README wording corrected | D3, M10 |
| Water: pond, pool, water sheet, pool-style sea | — | Verified rendering/reflections; receiver AO/sun missing | `docs/native-reflections-ao-m6.md` §12, `docs/pool-reflection-fix.md`, `docs/neighborhood-t19.md` | P0-c |
| Neighbourhood: terrain, roads, lot imposters, water sheet, cars, plants | — | Partial: terrain/roads AO; no traced sun pass; imposters/water sheet receivers missing; streaming stability under investigation | `docs/neighborhood-t19.md`, `docs/p03-receivers.md` | P0-c, C2 |
| Off-screen single-shot / benchmark (`drawToFile`, `drawViewToImage`) | `offscreen=false` | Verified for CLI/internal off-screen pictures | `docs/native-backend-m55.md`; portable package test `artifacts/release-v0.1.1/portable_test.png` | — |
| Instance-only off-screen pictures (`drawInstancesToImage`): family cloud, portraits, Sim thumbnails, recolour/decor pictures | `offscreen=false` | Missing (`nullopt`) | `docs/bugfix-p0.md` §2 | F1 |
| Projected Sim/object/lamp shadow pictures | `projectedShadows=false` | Missing | `docs/native-raster-m57.md` | F2 |
| Light-map fading / image pixel updates / surroundings updates (`setImages`, `setImagePixels`, `setLightMapFade*`, `setTerrainLightMap`, `setSurroundings`) | — | Missing (empty methods) | `docs/scope-revision-2026-01-01.md` §1 #6 | C1 |
| Particle/effects playback, snow, cel shading, caustics, haze, detail textures, other `scene.frag` branches | — | Missing / partial | `docs/native-raster-m57.md` §8 | F2 |
| Kept frames / presented-once frames | `keptFrames=false` | Missing (off) | `docs/native-backend-m55.md` | F2 |
| Block (compressed) textures as stored | `blockTextures=false` | Missing (DXT decoded on CPU) | `docs/native-raster-m57.md` | M11 |
| Prepared-scene release/refill | `refill=false` | Missing | `docs/native-backend-m55.md` / code | C2 |
| Motion-vector temporal reconstruction / denoiser | — | Missing (AO and sun use camera/distance/normal history only) | `docs/audit-visual-fidelity.md` §7, §8.1 | E1–E3 |
| Dynamic geometry in ray scene | — | Missing (skinned/animated geometry excluded) | `docs/scope-revision-2026-01-01.md` §1 #1 | B1–B4 |
| Per-pass GPU timestamps | — | Verified, but scene update / BLAS / TLAS / dispatch not yet separated in the log | `docs/audit-visual-fidelity.md` §5; `dxr: gpu passes` log | C4/E |
| Device-loss recovery | — | Missing (quiet bail-out only) | `docs/device-hang-t19.md` | M11 |
| A deterministic clean debug shot | — | Verified: default lot `--gpu-debug` 0 errors/0 warnings, new baseline `EE930246…` | log `neots2-20270101-121348.log` | — |
