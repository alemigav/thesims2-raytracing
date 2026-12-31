# Neighborhood view: roads and lot imposters (T19, first slice)

Status: **VERIFIED** for roads + lot imposters in the native Direct3D 12 / DXR backend
(`--renderer dxr`). The neighborhood's sea/water sheet and the cars (effect playback) are still
open; see Limits.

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

## Limits (still open)

- **Neighborhood water/sea surface** is not drawn yet: the game's water sheet (`waterSheet` +
  `water.vert/frag`, with the mirrored reflection texture, ripples and underwater gradient) and the
  optional pool-style sea (`skirtSea` material, still skipped in the blended list). T14's water pass
  covers lot ponds and pools only. The terrain shader's sea haze already colours the ground.
- **Cars and street/decoration effects** are effect playback in the game's effects system, which the
  native backend does not implement; 9 cars are placed on the roads by `neighborhood: 9 cars on its
  roads` but nothing draws them yet. Plazas/decals drawn through generic layers depend on the
  existing blended pass.
- Roads and imposters are raster-only: they are not part of the ray TLAS (no ray-traced sun
  shadows/AO on them, not visible in reflections). Terrain in the TLAS is T16.
- Imposter snow layers, per-part frustum culling and the imposter terrain's light-map tint beyond
  `lightMapTint` are not ported (not exercised by the default seed).
