# Neighborhood view: roads and lot imposters (T19, first slice)

Status: **VERIFIED** for roads + lot imposters, the water sheet and the pool-style sea
(`skirtSea`) in the native Direct3D 12 / DXR backend (`--renderer dxr`). The cars and street
effects (effect playback) are still open; see Limits.

## What was missing

The SDL GPU renderer draws a neighborhood as: sky → opaque/layers/blended draws → painted terrain →
**terrain imposters** → **roads** → **building imposters** (walls, object slices, roofs) → layers →
water → sprites. The first native raster pass (M5.7) ported sky, the generic draw lists, the painted
terrain and UI sprites only, so the neighborhood showed grass, plants, rocks and the UI, but no
roads, houses or cars ("trees/objects but no city" in the playtest notes). Roads and lot imposters
are not part of `FramePlan::collectDraws`: they live in `scene::PaintedTerrain` (`roads`,
`roadTextures`, `imposters`, `imposterTextures`) and SDL draws them in dedicated passes with the
game's `road.vert/frag` and `imposter.vert/frag` shaders.

## What was added (`src/render/dxr/native_dxr_renderer.cpp`)

- **Ingestion (`packScene`).** When the scene has painted terrain, the DXR `SceneState` now also
  takes the road mesh from `render/terrain_mesh.hpp::roadQuads` (a quad per road tile, 6 floats a
  vertex: position, uv, road-texture index; `roadLightMapSize = lightMapScale * tileSize`) and the
  lot imposter mesh from `imposterParts` (7 floats a vertex: position, uv, second uv; one draw per
  part with kind, lot, texture, light map, tint, index range and base vertex). Only the imposter
  textures the parts use are decoded (`withPixels`/`complete`, as for scene images); road textures
  are kept as one array.
- **Upload (`ensureSceneUploaded`).** Road vertex/index buffers + one `RGBA8` texture array for the
  road textures; imposter vertex/index buffers + one `RGBA8` texture per used imposter picture. The
  terrain light map (uploaded with the terrain) is bound to the roads too. Logged as
  `dxr: neighborhood: 321 road quads (1926 indices), 270 lot imposter parts (229 textures)`; the
  `scene uploaded` line gained `roads N, imposters N`.
- **Root signatures and pipelines (`init`).** Two native root signatures matching the game shaders'
  register spaces: view-projection at `b0 space1` (vertex), the pass constants at `b0 space3`
  (pixel: 4 floats for `Road { lightMapSize }`, 12 floats for `Part { tint, cutoff, mode, light,
  alpha }`), the texture tables and a sampler pair at `s0..s1 space2`.
  - `roadPipeline`: `road.vert/frag`, `SRC_ALPHA / 1-SRC_ALPHA`, depth test + write, cull none.
  - Imposter pipelines (`imposter.vert/frag`, 28-byte layout, depth test, counter-clockwise cull
    back except roofs): `imposterLightPipeline` (mode 0: terrain light map multiplied over what is
    below, `DEST_COLOR / 1-SRC_ALPHA`, no depth write), `imposterTerrainPipeline` (mode 1, lot
    terrain picture over it, `ONE / 1-SRC_ALPHA`, no depth write), `imposterWallPipeline` (mode 1,
    premultiplied alpha test, depth write; walls use cutoff 64/255, object slices 127/255),
    `imposterRoofPipeline` (mode 2, opaque, two-sided), `imposterFadedWallPipeline` /
    `imposterFadedRoofPipeline` (`SRC_ALPHA / 1-SRC_ALPHA`, no depth write, for `setImposterAlpha`
    fades). Snow layers (`imposterSnow` and the snow passes) are not ported.
  - The light-map pipeline's alpha blend factor is `ONE` (not `DEST_COLOR`): D3D12 rejects a
    colour-only factor as `SrcBlendAlpha` (`CreateBlendState … 0x9 … invalid`, which broke renderer
    start-up until fixed).
- **Drawing (`recordFrame`).** After the terrain and before the layers, in the SDL order:
  `drawImposterParts(building=false)` → `drawRoads` → `drawImposterParts(building=true)`. Imposters
  honour `impostersShown_`, `imposterLeftOut(lot)` and `imposterAlpha(lot)` and take
  `imposterLight_`; box culling of parts is not done. The imposter textures' descriptors are
  written each frame right after the dynamic per-draw slots (`kSrvRoads = 21`, 22 hold the road
  array and the terrain light map for the road pass; `fillStaticSrvs` rewrites them if the
  descriptor heap grows).
- **Test hook.** The neighborhood shot is `neots2.exe "<install>" --menu --user baseline-save
  --size 1280 800 --seed 1 --play 1 --renderer dxr --no-crash-dialog --shot <png>` (same as M5.7).

## Verification (artifacts in `artifacts/dxr-t19/`)

| Run | Options | Result |
| --- | --- | --- |
| Lot default (regression after the fix) | `--time 3 --seed 1 --renderer dxr --gpu-debug` | `AEF4FBCD824C28FB…` — identical to the T14 default shot; 4597 draws; 0 debug errors/warnings |
| Neighborhood F001 (`--play 1`, seed 1) DXR | `--gpu-debug` | `hood_dxr_dbg.png`, `78989C93FC666984…`; `2325 scene draws (0 blended skipped, 0 water draws), 112640 triangles, 61 sprites, sky no, terrain yes, ray-traced reflections, ray-traced AO`; 321 road quads, 270 lot imposter parts, 229 textures; no GPU-based-validation messages (only the menu path's known live-object warnings at process exit) |
| Neighborhood F001 SDL GPU | same arguments, `--renderer sdlgpu` | `hood_sdl_new.png`, `36E79588D84E5762…` |
| DXR vs SDL neighborhood shot | 1280×800 | mean absolute difference **2.57 / 255**, pixels > 24: **0.3 %** (M5.7 before roads/imposters: 9.92 / 255, 23.0 %); `hood_ab.png` (DXR left, SDL right) |

The images show the full neighborhood: asphalt roads with junctions and markings, the terraced
lots' houses with roofs and painted grounds, ponds, rocks, trees and the UI, matching the SDL
reference in layout, colour and brightness.

## Water sheet (T19, second slice): ray-traced sea surface

The neighborhood's sea/water sheet (`scene::PaintedTerrain::waterTiles` → `waterSheet(t)`, a quad
per wet tile at `waterLevel`) now draws through the T14 water shaders' new **sheet mode** (mode 3)
and the shared ray path, in place of SDL's mirrored-render-target water pass:

- **Ingestion and upload.** `packScene` builds the sheet only under the SDL renderer's own
  `uploadWater` conditions (`!poolStyleSea && sky.size() == 6 && ripples.width`), repacking the
  5-float sheet vertices into MeshPack's 17-float layout (position, normal up, tile uv, alpha 1,
  white colour) so `dxr_scene.vert` can draw them; `ensureSceneUploaded` uploads its vertex/index
  buffers. F001: `water sheet 3371 quads (20226 indices), reflection tint (0.55,0.60,0.65) strength
  0.75`.
- **Base + ray-traced reflection.** The sheet's constants row is appended after the scene draws
  (`waterMode = 3`, `waterLight = tint rgb + strength`, `waterView = eye + time`, identity model).
  `dxr_water.frag` mode 3 emits premultiplied `(0, strength)` through the pond base pipeline
  (`ONE / 1-SRC_ALPHA`, depth write so the reflection pass reconstructs the water surface from
  depth); `dxr_water_gbuffer.frag` mode 3 writes normal up and reflection scale
  `tint × strength`; the shared `dxr_gi.hlsl` reflection dispatch traces the mirror rays and
  `dxr_composite.frag` adds them, i.e. `dst·(1 − strength) + R·tint·strength`, with `R` the
  ray-traced radiance where SDL blends two offset samples of its mirrored scene render.
- **Verification** (`artifacts/dxr-t19/`): neighborhood DXR shot with `--gpu-debug`
  (`hood_sheet_dbg.png`, `2E495E8413B7388F…`): `2326 scene draws, 117731 triangles, 61 sprites,
  terrain yes, ray-traced reflections, ray-traced AO`; no GPU-validation messages (only the menu
  path's exit warnings). Lot default shot unchanged `AEF4FBCD…`, 0 debug errors/warnings, 0 stderr.
  The sheet changed 2,530 pixels > 24/255 (0.25 %), all on the three ponds of the central lot
  (`sheet_zoom2.png`: before | with sheet | SDL). As hood shots vary in foliage draws between runs,
  the SDL comparison (mean 2.64 vs 2.57 / 24-level 0.5 % vs 0.3 %, mostly run variance) is
  indicative only.
- **Known differences vs SDL on the ponds.** SDL samples a horizontally flipped mirrored render at
  the same pixel (plus a rippled second offset sample); the DXR sheet reflects the real scene by
  traced rays, so the ponds show sky/trees at physically reflected directions with a brighter sky
  (raw sky cube vs SDL's tinted mirrored render). Reflection rays that hit vegetation use the
  current flat hit colour (grey-green) instead of a textured/visible colour — that is T18's
  textured/off-screen hit shading; hills and lot imposters are not in the TLAS yet (T16), so only
  sky, plants and opaque draws appear in the sheet's reflections.

## Pool-style sea (T19, third slice): `skirtSea` as water mode 4

`skirtSea` materials (`lotSkirtSea` / `neighborhoodPoolWater`: the neighborhood's pool-style sea and
ponds under `--pool-style-sea`, a lot's pool-style sea, and a beach lot's skirt sea) are no longer
skipped in the blended list. They go through the T14 water shaders' new **sea mode** (mode 4) and
the shared ray path — no new pass, pipeline or target: the existing pool base pipeline
(`SRC_ALPHA / 1-SRC_ALPHA`, depth write) and the same water G-buffer target — where SDL blends
over a mirrored render target (`sea.vert/frag`).

- **Classification.** `waterKind` returns 4 for a `skirtSea` material whose bump image
  (`normalMap`) exists (the same condition as `skirtSeaMaterial`). The frame log now reads
  `N water draws: P pond, Q pool, S sea`; `surface classes` already counted `sea N`.
- **Uniforms.** The sea draw takes `FramePlan::seaUniformsFor` (tint by day/night, mirror scale,
  time, model) and then the same pool-style adjustments as `SdlGpuRenderer::drawSkirtSea`:
  - neighborhood `poolStyleSea` (`SceneState::terrainPoolStyleSea`): scale `kHoodPool {0.8, 1, 1, 0}`
    for `seaPoolWater` (a lot's pool), `kHoodPond {0.48, 0.66, 0.9, 0.2}` for the instance named
    `scene::kNeighborhoodPondsName`, else `kHoodSea {0.56, 0.63, 0.6, -0.06}`; tint zeroed;
  - otherwise a draw on an instance with `poolWater` (a lot's pool in a pool-style hood): `kHoodSea`
    scale, tint zeroed;
  - otherwise the plain sea uniform (tint `{-0.3, 0.1, 0.1}` day / `{-0.3, -0.2, -0.1}` night,
    scale 1, opacity add 0).
  They travel in the existing `DxrMaterial` water fields: `waterLight.rgb` = tint,
  `waterMoon.rgb` = mirror scale, `waterMoon.w` = opacity add, `waterView.w` = time,
  `waterModel` = placement. t0 is white, t2 is the bump map (`poolShape-body-bump`), repeat pair.
- **Shaders.** `dxr_water.frag` mode 4 evaluates `sea.vert/frag`'s two small sine waves and four
  scrolling bump samples in the surface's own frame, the tangent-frame facing against the ripple,
  `alpha = saturate(0.1 + 0.9·facing^0.5)·0.5`, plus the mesh's `uv.x` (the sea's depth
  see-through, as the game's vertex data has it), the scale's opacity add and the vertex alpha:
  `A = saturate(reflAlpha + uv.x + scale.a) · saturate(vertexAlpha)`; it returns the straight-alpha
  `(saturate(tint), A)`. `dxr_water_gbuffer.frag` mode 4 writes the wave-tilted normal plus half
  the bump ripple and the reflection weight `scale.rgb · A`, so the shared reflection dispatch
  traces the mirror ray and the composite adds `R · scale · A` in place of SDL's mirrored image,
  giving `dst·(1−A) + tint·A + R·scale·A`.
- **Verification** (`artifacts/dxr-t19/`): neighborhood F001 with `--pool-style-sea --gpu-debug`
  (`hood_sea_dbg.png`, `D329C5F8AFF01BEA…`): `2330 scene draws (0 blended skipped, 1 water draws:
  0 pond, 0 pool, 1 sea), 124878 triangles, 61 sprites, …, ray-traced reflections, ray-traced AO`;
  `surface classes … special: … sea 1`; no D3D12 messages beyond the start-up debug-layer note, no
  GPU-validation errors. SDL reference `hood_sea_sdl.png` (`72F3CF80DA733D26…`). DXR sea vs SDL:
  mean 2.45/255, >24: 1.44 % (mostly foliage run variance); vs the DXR shot without the sea
  (`hood_t18_dbg.png`): mean 0.14/255, 0.30 % of pixels > 8 — the change is confined to the ponds,
  whose mean colour moved from (95.3, 102.4, 72.7) to (90.4, 97.0, 65.8), SDL (91.3, 97.8, 66.9)
  (`sea_cmp_pond_mid.png` / `sea_cmp_pond_tl.png`: DXR sea | SDL | DXR without sea, 3× zoom).
  - Lot default shot `--gpu-debug`: `312727BF7D129032…` unchanged, `2 water draws: 1 pond, 1 pool,
    0 sea`, 0 debug errors / 0 stderr.
  - Non-pool-style neighborhood (`--gpu-debug`) still takes the sheet path: `water sheet 3371
    quads`, `0 water draws`, `ray-traced reflections, ray-traced AO`, clean (`hood_t19_regress.png`).

## Lot imposters and roads in the ray scene (T19, fourth slice)

Play-testing showed glossy neighborhood objects (the moving cars' paint and glass, the water tower,
solar nets, the T17 specular materials) reflecting terrain and trees where the houses and roads
behind them should be, with sparkle on top: reflections traced against a ray scene that held only
terrain and the generic opaque draws. The two raster-only neighborhood passes now join the ray
scene as opaque stand-in instances:

- **Meshes.** One BLAS each over the passes' own vertex buffers (`buildFixedLayoutBlas`, shared
  with the terrain grid): the lot imposters' mesh (`kImposterFloats` 7-float vertices, stride 28 B;
  its index list is made absolute at pack time — each part's local indices plus its vertex offset —
  so the whole mesh is one BLAS and the raster draws pass no base vertex) and the road quads
  (`kRoadFloats` 6-float vertices, stride 24 B). F001: `lot imposters BLAS built (54043 triangles,
  3.81 MB)`, `roads BLAS built (642 triangles, 0.04 MB)`, built once per scene on the first GI ray
  frame.
- **Instances.** Appended after the casters and the terrain instance when the ray scene is the GI
  scene (sun shadows off, `prepareRayScene(..., sunScene=false)`): identity transform, two-sided
  mask 0x01, draw-table flag bit 5 (32) for the imposters and bit 6 (64) for the roads, and a flat
  fallback colour in row `e` (light warm wall tone; asphalt grey).
- **Hit shading (`dxr_gi.hlsl` `GiHit`).** Both flags are opaque stand-in hits returning the row
  colour times `ambient + sunColor * 0.6`. A hit that is the visible surface at its pixel never
  reaches that fallback: the ray generator takes this frame's rendered colour through the colour
  copy as for any opaque hit, so the houses and roads reflected on screen carry their real shaded,
  textured colour; only off-screen or occluded hits show the flat tone. They also block AO rays.
- **Sun frames.** With `--sun-shadows` the ray scene is the sun-caster set and the imposters/roads
  are left out, as mirror glass is (T18); reflections in sun mode still lack them.
- **Not changed.** The stand-ins are not receivers: the imposters/roads draw no ray-traced sun
  shadow or AO of their own; the water sheet remains outside the ray scene.
- **Correction (see `docs/device-hang-t19.md`).** The TLAS build in `recordPreSceneRays` used
  `ti.NumDescs = casterCount`, so the instances written after the casters (the terrain grid and
  these stand-ins) were not actually built into the TLAS until that was fixed to `tlasInstances`.
  The results below were captured before that fix and show the frame with the stand-ins absent;
  after the fix the neighborhood frame changes as measured in `device-hang-t19.md` (`hood_tdr_dbg.png`).

Verification (`artifacts/dxr-t19/`):

| Run | Result |
| --- | --- |
| Neighborhood F001, `--gpu-debug` | `hood_fix_dbg.png` `7EA9EB45AE3CAE6A…`: `lot imposters BLAS built (54043 triangles, 3.81 MB)`, `roads BLAS built (642 triangles, 0.04 MB)`; `1360 scene draws … ray-traced reflections, ray-traced AO`; no D3D12 validation messages (only the start-up debug-layer note and the menu path's known exit warnings); SDL reference `hood_fix_sdl.png` `DE439D9A…`: mean 2.65/255, >24: 1.98 % (cars and foliage differ between captures) |
| Neighborhood F001 `--pool-style-sea --gpu-debug` | `hood_fix_sea_dbg.png` `FADAC1CE9416FA49…`: `1 water draws: 0 pond, 0 pool, 1 sea`, reflections + AO, clean |
| 2560×1600 neighborhood close-ups | `hood_fix_hi.png` `A2B44862E164CDB6…`; crops `hi_crossing.png` (cars on the road by the yellow house), `hi_park.png` (ponds reflecting trees/sky), `hi_tower.png` |
| Lot default / sun+full AO / gate close-ups | unchanged behavior on the lot (no imposters/roads there); see `docs/reflections-t18.md` T19 fixes |

## Limits (still open)

- **Sea limits.** The ray-traced reflection replaces SDL's mirrored image, so the screen-space
  ripple shift/blur of that image (`time.y`, the hood's murky-pond look), its 12-tap blur and the
  tone of the mirrored render are not reproduced; the sea uses half the bump ripple in its
  reflection normal (to keep the ray-traced mirror calm). Pool-style sea caustics on the ground
  under it (`addPoolStyleSea`) come from the generic blended layer draws, unchanged. Sea draws are
  raster only: not in the TLAS, not an AO/reflection occluder. A non-pool-style beach lot's sea
  (the plain sea uniform, tint and `uv.x` depth see-through) was not exercised by the test scenes.
- **Water-sheet ripples**: the sheet's reflection normal is flat up; SDL's ripple-driven double
  sample (shimmer) is not reproduced (the ray-traced reflection replaces it). The sheet is raster
  only: not in the TLAS, not an AO/reflection occluder.
- **Cars and street/decoration effects** are effect playback in the game's effects system, which the
  native backend does not implement; 9 cars are placed on the roads by `neighborhood: 9 cars on its
  roads` but nothing draws them yet. Plazas/decals drawn through generic layers depend on the
  existing blended pass.
- Roads and imposters are rasterized, not ray receivers: since the fourth slice they are opaque
  stand-in instances in the GI ray scene (sun shadows off), so reflections and AO see them, but
  they receive no ray-traced sun shadows or AO themselves, are not in the sun-caster TLAS, and
  their reflected off-screen colour is a flat fallback tone. Terrain in the TLAS is T16.
- The water sheet is not in the ray scene; the neighborhood's traced reflections of the sky/trees
  on it now also see the imposters and roads as stand-ins.
- Imposter snow layers, per-part frustum culling and the imposter terrain's light-map tint beyond
  `lightMapTint` are not ported (not exercised by the default seed).
