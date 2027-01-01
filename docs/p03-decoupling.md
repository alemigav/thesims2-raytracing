# P0.3 regression fix — sun caster and GI ray scenes decoupled (v0.1.1)

## Problem

Making ray-traced sun the default on lots (`83e9de0`) silently replaced the GI ray scene with the
sun-caster set whenever the sun pass ran. Two previously fixed behaviours regressed:

- **Mirrors / reflections:** mirror glass and opaque-list geometry outside the sun-caster set were
  no longer in the TLAS the reflection rays traced.
- **Lot tree/fence shadows:** the AO/reflection ray scene lost the GI membership that the earlier
  flickering-black-box fix (`e28b1b2`) depended on, bringing tree/fence artefacts back in lot view.

## Fix (instance-mask union TLAS)

`prepareRayScene` now receives **both** lists from `drawScene3D`: the sun-caster list and the full GI
list (the opaque list minus skipped water, the same list used when sun was off). It packs them into
one TLAS with `InstanceMask` bits:

- Sun casters: mask `0x03` (bit `0x02` sun + bit `0x01` GI).
- GI-only draws: mask `0x01`.
- Terrain grid: mask `0x03` (it blocked sun before and still does); neighbourhood lot imposters
  and roads: mask `0x01` (GI only, as before when the sun scene was active).

`dxr_sun.hlsl` traces with mask `0x02` (sun casters only); `dxr_gi.hlsl` keeps mask `0x01` (full GI
scene). The shared `ShadowDraw` table carries one row per union instance; duplicated
opaque+sun-caster draws have identical rows, and BLASes are shared through the existing pointer
cache. The TLAS signature now mixes both lists and their masks, so cached TLAS reuse stays correct.

## Verified

- Default lot shot `--renderer dxr --gpu-debug` (`artifacts/dxr-m6/p03_decoupled_lot_dbg.png`,
  log `neots2-20270101-121348.log`): `0 debug errors, 0 debug warnings`, 4 BLAS built for the extra
  GI primitives (2100 total), 1 TLAS build of **7398 instances** (union of ~3765 sun casters and
  ~3633 GI instances), native frame still lists ray-traced sun shadows and reflections with all
  the lot's palm, fence, tree and building shadows present. New baseline hash `EE930246…`.
- Live lot at 1280×800 with AO 1.4 full-size (`p03_decoupled_live.png`, log
  `neots2-20270101-121526.log`): 138 frames presented in 3.25 s, `0 debug errors, 0 debug
  warnings`; frame 1 geometry 2.42 / TLAS 0.74 / sun 3.50 / AO 5.05 / scene 3.45 / reflections 0.34 /
  total 15.50 ms.
- These captures confirm the sun path still traces casters and the GI path runs against the full
  scene; the user-reported mirror and lot tree-shadow views were not separately re-photographed
  here, so the visual confirmation of those exact views remains for the next play-test.
