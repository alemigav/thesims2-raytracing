# P0.3 receivers — terrain and roads (first increment, 2026-01-01)

## What landed

- **Depth-only visibility pre-pass** (`recordReceiverDepth` in `native_dxr_renderer.cpp`): after the
  opaque/water G-buffer pre-pass and before the TLAS/sun/AO passes, terrain and roads are drawn with
  depth-only pipeline variants (`terrainDepthPipeline`, `roadDepthPipeline`, same vertex shaders and
  root signatures, no render targets) into the frame's depth buffer. The raster-only ground and
  roads are therefore present in the depth buffer the ray passes read.
- **AO normals from depth**: `dxr_gi.hlsl` no longer skips every pixel without a G-buffer normal.
  Terrain/road pixels reconstruct an oriented normal from the world positions of their depth
  neighbours (central/one-sided differences, rejecting silhouettes and degenerate cases) and trace
  the same cosine hemisphere AO; background/normal-less pixels still write the invalid sentinel.
- **Native receiver pixel shaders**: `dxr_terrain.frag.hlsl` and `dxr_road.frag.hlsl` (native copies
  of the game's terrain.frag / road.frag) sample the frame's accumulated AO buffer (`t5`) and, when
  the sun pass ran, the sun mask (`t6`) and multiply their colour by `max(pow(aoVis, strength), 0.05)`
  and `lerp(0.45, 1.0, sunSeen)`. Terrain and road root signatures gained the two descriptor tables
  and the visibility constants (`b1 space3`); the final draws bind them. SDL's own terrain.frag /
  road.frag are untouched.

## Verified

- `neots2 --menu ... --ambient-occlusion 3 --full-size-occlusion --gpu-debug` neighbourhood F001
  (`artifacts/dxr-t19/p03_rx_hood_dbg2.png`, 1280×800): native frame lists `terrain yes, ray-traced
  AO`, D3D12 debug layer reports no error entries; earlier pipeline-creation warnings about a pixel
  shader expecting a render target were removed by giving the depth-only PSOs no pixel shader.
- The shot shows AO shading on the neighbourhood terrain/roads around trees and buildings.
- **Known rough edge:** the same capture also shows a few hard dark triangular wedges at road bends
  and terrain height breaks, where the depth-derived normal/AO meets a discontinuity. These need a
  silhouette/normal clamp in the next tuning pass before this is called visually clean.
- Lot shots: lot82 has no terrain grid and its road/surroundings are mostly outside the tile; the
  default lot path was not re-baselined in this increment.

## Still open in P0.3

- **Lot imposters** (neighbourhood cards) and the **water sheet** do not sample AO/sun yet.
- **No traced sun pass in the neighbourhood overview**: there is no lighting direction/sun colour
  for that view yet, so terrain/roads receive AO only there (the sun branch is in the shaders and is
  used on sun-lit lot terrain).
- **Motion vectors for moving casters**: the sun/AO histories still validate by camera distance and
  (AO, and sun for G-buffer surfaces) normal; animated foliage continues to blend over the
  ~10-frame history.
- The AO-from-depth path is first-pass: discontinuities can produce dark wedges (above).
- **Clamp follow-up (landed):** depth-derived normals are now oriented toward the camera first and
  rejected when they are not clearly upward-facing (`n.z < 0.6`, ~53 degree slope), leaving AO at
  the sentinel value there. Re-captured hood shot `artifacts/dxr-t19/p03_rx_hood_clamp.png`: 2,032
  pixels changed vs the unclamped capture (grass slopes mainly; the bottom road-bend wedge changed
  in 120 pixels), but dark wedges at some road bends remain, so the clamp is a partial mitigation,
  not a complete fix. Top road-bend wedges did not change at all, suggesting they come from another
  pass/light-map artefact rather than the depth-derived AO normal.
