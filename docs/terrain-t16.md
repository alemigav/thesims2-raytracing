# Terrain in the ray TLAS (T16)

Status: **VERIFIED** — the painted terrain grid (neighborhood ground, hills, pond beds) is now one
more instance in the per-frame ray TLAS, so it blocks sun and AO rays and appears in reflections.

## What was added (`src/render/dxr/native_dxr_renderer.cpp`, `dxr_sun.hlsl`, `dxr_gi.hlsl`)

- **Its own BLAS (`buildTerrainBlas`).** The terrain vertices are the terrain pass's 8-float layout
  (position, normal, grid coordinates), not MeshPack's 17 floats, so the terrain grid gets a
  geometry description of its own (`R32G32B32_FLOAT` stride 32, `R32_UINT` indices pointing at
  `SceneState::terrainIndexBuffer`) and one BLAS, built lazily on the first ray frame that finds
  `hasTerrain` and kept in `SceneState::terrainBlasBuffer` (per cluster of 64,000-triangle scenes:
  the F001 neighborhood grid is 32,768 triangles, 2.32 MB).
- **One more TLAS instance (`prepareRayScene`).** `ensureShadowUpload` reserves one extra slot.
  When the terrain BLAS exists the instance count becomes `casters.size() + 1`: identity transform,
  `InstanceID = casters.size()`, mask `0x01`, `TRIANGLE_CULL_DISABLE`. Its draw-table row has flag
  bit 3 set (`c.z = 8`) and a grass-ground colour in row `e` `(0.33, 0.40, 0.22)` for the flat
  shading fallback. The TLAS cache signature includes whether the terrain instance is present, so a
  static frame still reuses one build.
- **Hit shaders.** `dxr_sun.hlsl` `ShadowHit` and `dxr_gi.hlsl` `GiHit` check `(flags & 8)` before
  touching the MeshPack vertex/index buffers: the terrain hit is always opaque (no cut-outs), uses
  an up normal and the row-`e` colour for the flat fallback
  (`e·(ambient + sun·|N·sun|)`). Consequences:
  - **AO**: hemisphere rays from objects, trees, water-adjacent pixels etc. are now blocked by
    the ground and hills (contact occlusion against terrain).
  - **Sun shadows**: sun rays from any caster pixel are blocked by terrain (hills shade what is
    behind them).
  - **Reflections**: mirror rays hitting terrain take the frame's rendered colour when the hit is
    the visible surface (screen-space check, so hills/ground show their real colour in pond, pool
    and water-sheet reflections) and the flat grass colour otherwise.
- **Lot view**: lot scenes have no `scene.terrain` (`terrain no` in the lot frame log — lot ground
  comes from its own draws), so lot shots are byte-identical; T16 takes effect in the neighborhood
  (and any scene that uploads a painted terrain).

## Verification (`artifacts/dxr-t19/`)

| Run | Result |
| --- | --- |
| Lot default, `--renderer dxr --gpu-debug` | `AEF4FBCD824C28FB…` unchanged (4597 draws, 2 water draws), 0 debug errors/warnings, 0 stderr |
| Lot sun + reflections + full AO, `--gpu-debug` | `9FCC78195AA7F7D6…` unchanged, 0 debug errors/warnings, 0 stderr |
| Neighborhood F001, `--gpu-debug` | `hood_t16_dbg.png`, `13F82DCE782607F8…`; log `dxr: rays: terrain BLAS built (32768 triangles, 2.32 MB)`; no GPU-based-validation messages (only the menu path's known live-object exit warnings); 2325 draws, 119,178 triangles, terrain yes, ray-traced reflections, ray-traced AO |
| vs previous neighborhood DXR shot (no terrain in TLAS) | mean 0.05 / 255, 0.1 % pixels > 24, concentrated on the ponds (reflections now meet terrain) and ground-contact AO spots |
| vs SDL GPU neighborhood shot | mean 2.63 / 255 (> 24: 0.5 %), unchanged within hood run-to-run foliage variance |

## Limits (still open)

- **Terrain is an occluder/reflected surface, not yet a receiver**: the terrain pass uses the game's
  `terrain.frag` (paints, light map, underwater gradient), which does not sample the DXR sun mask
  or AO buffer — terrain pixels themselves show no ray-traced AO or sun-shadow darkening from
  objects above them.
- Roads, lot imposters and the water sheet are still raster-only (not in the TLAS).
- The terrain BLAS is built once per scene state; terrain edits (ground paint tool, lot
  moves) would need a rebuild/refit — not exercised yet.
- Lot ground (not part of `scene.terrain`) is unaffected; its own draws are the T17/T18 candidates.
