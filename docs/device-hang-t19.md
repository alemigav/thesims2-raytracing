# Device hang in the neighborhood (T19): diagnosis and fixes

Status: **fixes in** (`dxr_gi.hlsl`, `native_dxr_renderer.cpp`). The live hang itself was not
reproduced by the scripted single-frame capture at 3422×1338; the two defects found while
investigating it are fixed and verified, and the device-loss aftermath is now quiet.

## What happened (user session, 2026-12-31 18:53)

- Session `neots2-20261231-185313.log`: DXR at 3422×1338, neighborhood N001, ray-traced
  reflections + ray-traced AO, Classic shadows. ~76 frames at ~30 fps through the neighborhood
  flight and the first interactive frames (1,805–2,363 scene draws, 152 env-cube instances,
  391 road quads, 357 lot imposter parts, 41 cut-out textures).
- `18:53:40.512` built 3 BLAS (165 total); `18:53:40.515` last logged frame; then nothing for 6.4 s.
- `18:53:46.920 error: dxr: the graphics device was removed (0x887A0006, DXGI_ERROR_DEVICE_HUNG)
  after Present` and `slow frame: 6440 ms`. Windows System log: `nvlddmkm` error events at
  18:53:40 and `Display: nvlddmkm stopped responding and has successfully recovered` (TDR) at
  18:53:46. An the test GPU at driver 32.0.16.1062.
- Every later `making a WxH texture failed (0x887A0005)` / `texture staging buffer failed
  (0x887A0005)` is the dead device (`DXGI_ERROR_DEVICE_REMOVED`) answering the app's UI texture
  uploads while the renderer kept taking work.

## Defect 1: the TLAS was built without the extra instances (T16/T19)

`recordPreSceneRays` built the TLAS with `ti.NumDescs = casterCount`, the number of caster draws,
while `prepareRayScene` wrote `casters + terrain (+ lot imposters + roads)` descriptors and
returned that larger instance count. Instances past `casterCount` therefore never entered the
TLAS: the T16 terrain grid and the T19 follow-up stand-in instances were written but not traced
against. Fixed: `ti.NumDescs = tlasInstances` (the count `prepareRayScene` set for this frame).

Effect, measured on the same scripted neighborhood frame (`hood_tdr_dbg.png` `1F707324…` vs the
previous build's `hood_fix_dbg.png`): mean absolute difference 0.41/255, 1.23 % of pixels > 8,
0.90 % > 24, max 246. The changes sit on the pond/water-sheet reflections (they now see terrain,
imposters and roads as stand-ins), the cars' reflections, the AO edges of houses and rocks
(`hood_tdr_diff.png`). Sun-caster frames are unchanged: there the ray scene is the casters' set
(the terrain instance is still appended and `dxr_sun.hlsl` handles flag bit 8; imposters/roads
are left out as before).

## Defect 2: ambient-occlusion rays with NaN directions

The AO pass reads the G-buffer normal and does `normalize(gb.xyz)`. Pixels whose depth comes from
the raster-only passes (terrain, roads, lot imposters, the water sheet) have depth > 0 but a zero
G-buffer normal, so every such pixel shot 8 `TraceRay` calls with a NaN direction — tens of
millions of undefined-direction rays per frame at 3422×1338 full-size AO, for AO values nothing
reads. Fixed in `dxr_gi.hlsl`: the AO pass returns before tracing when `dot(gb.xyz, gb.xyz) < 1e-12`
(`AoOut` already holds 1.0). Pixels with a G-buffer normal are unaffected — the lot default and
sun+full-AO hashes are identical to the previous build.

## Defect 3: device-loss aftermath

Once `checkRemoved` sets `lost`, `waitForGpu` returns at once, `present` bails out, and the
texture / staging-buffer / upload-buffer / descriptor-heap error messages are suppressed instead
of logging one error per failed UI upload. `draw()` already returned early when `lost`.

## Verification (`artifacts/dxr-t19/`, `artifacts/dxr-m6/`)

| Run | Result |
| --- | --- |
| Lot default, `--gpu-debug` | `3DC18A6417DDE5BE…` (`t19_tdr_lot_dbg.png`) — identical to the previous build; 0 debug errors/warnings |
| Lot sun + reflections + full AO, `--gpu-debug` | `C09987929B82185ACE…` (`t19_tdr_lot_sun_ao.png`) — identical; 0 debug errors/warnings |
| Neighborhood F001, `--gpu-debug` | `hood_tdr_dbg.png` `1F707324…`; terrain/imposters/roads BLAS built; no D3D12 validation messages |
| Neighborhood F001 `--pool-style-sea --gpu-debug` | `hood_tdr_sea_dbg.png` `343F2334…`; `1 water draws: 0 pond, 0 pool, 1 sea`, clean |
| Neighborhood F001 `--sun-shadows --gpu-debug` | `hood_tdr_sun_dbg.png` `CD3A4FD9…`; the hood keeps the GI ray scene (no sun view there), clean |
| Neighborhood at 3422×1338 (same window size as the hung session) | `hood_tdr_big.png` `7C7CAB35…`, exit in 11.7 s, no device loss |

## Remaining risk

The scripted capture renders the neighborhood as a single captured frame; the hang happened in
the live, animated session and was not reproduced. The NaN-direction rays are the concrete
pathological input found and removed; if the driver still times out under sustained full-size AO
plus reflections at 3422×1338, the immediate workaround is AO Quality "Half Size" (or AO off), and
M11/T24 covers device-loss handling, GPU timestamps and workload budgets properly.

## Follow-up (T20 build): flickering black boxes on trees and fences in lot views

Reported in live play: entering lot 11 at 3422×1338 (Classic shadows, reflections + AO, AO
strength 3) turned the lot's real trees and fences into flickering near-black boxes.

- **Cause.** The live lot scene carries the neighbours' lot imposters as backdrop cards: the log
  shows `scene uploaded: … terrain no, roads 0, imposters 187` and then `lot imposters BLAS built
  (26559 triangles, 1.88 MB)`. Since the T19 stand-in slice, `prepareRayScene` appended that mesh
  to the GI ray scene as an opaque instance whenever an imposter mesh existed — including in lot
  views. Imposters are alpha-masked cards: their transparent parts are holes in the raster pass,
  not solid geometry, yet AO rays were blocked by the whole cards. With AO strength 3 real trees
  and fences in front of a card lost much of their hemisphere (`pow(vis, 3)` clamped at 0.05) in
  card-shaped patches, and the 8-sample AO noise made the patches shimmer while the camera or the
  simulation moved.
- **Fix.** (1) `prepareRayScene`: the lot-imposter and road stand-ins are only added when the
  scene has the neighbourhood's painted terrain (`state.hasTerrain`); a lot view's neighbour
  imposters are never ray-traced. (2) `dxr_gi.hlsl` `GiHit`: the stand-in branch (flags 32/64)
  returns a pass-through (`opaque = 0`) in the AO pass (`params.z > 0.5`) and stays an opaque hit
  for reflection rays: imposters are cards with holes and roads lie on ground the terrain already
  blocks, so neither may occlude AO. Terrain remains a normal opaque occluder.
- **Verification.** Lot 82 default `--gpu-debug`: `3DC18A64…` unchanged. Live menu → lot 11 at
  1280×800 (`artifacts/dxr-t19/t20_fix_lot11_live.png`): log shows `entering lot 11`, the lot's
  `scene uploaded: … terrain no, roads 0, imposters 115`, and no imposter BLAS or instance for it
  (the BLAS lines belong to the neighbourhood entered before). Neighbourhood F001 `--gpu-debug`
  (`artifacts/dxr-t19/hood_t20_fix_dbg.png`): terrain, lot imposters (54,043 tris) and roads BLAS
  still built and traced for reflections; vs the previous build mean abs 0.34/255, 0.96 % > 8,
  0.55 % > 24 — AO on real objects near houses/roads is no longer darkened by the stand-ins; no
  D3D12 validation messages.

## Reproduced TDR at 3422×1338 with full-size AO — automatic half-size AO above ~2.6 MP (T20 hardening)

A subsequent scripted menu run (20:09:55–20:10:37, build `e28b1b2`) reproduced the hang: live menu
in the 3422×1338 test save, flight through the neighbourhood (3650 scene draws, 250k triangles,
lane imposters 113,878 tris in the TLAS, reflections + AO with the saved full-size AO setting),
about 13 s of frames, then `DXGI_ERROR_DEVICE_HUNG after Present` again. With full-size 8-sample AO
at 4.58 MP (36.6 M rays per frame) plus reflections in one submission, the test GPU exceeded the
Windows GPU watchdog (> 2 s).

Mitigation in `native_dxr_renderer.cpp`: above `kFullAoMaxPixels = 2,600,000` pixels a requested
full-size AO pass is traced at half size instead (the same bilinear upsample as the game's Half
Size option; the log notes it once: `full-size AO above ~2.6 megapixels is traced at half size
automatically …`). 1080p and below keep full-size AO exactly as before; reflections are unchanged.

Verification: lot default `--gpu-debug` `3DC18A64…` and lot sun+full AO `C0998792…` at 1280×800
are unchanged; a 3422×1338 `--full-size-occlusion --ambient-occlusion 3 --gpu-debug` neighbourhood
capture logs the note and completes in 12.2 s with no device loss and no validation messages
(`artifacts/dxr-t19/t20_opt_hood_big_ao3.png`). At 3422×1338 the AO buffer is now 1711×669.

## Correction (P0.1): the automatic half-size AO was removed

GPU timestamp instrumentation showed full-size 8-sample AO at 3422×1338 costs about 22.8 ms of a
53.3 ms frame on the test GPU (release build; geometry 9.0, TLAS 0.9, scene 12.6, reflections 8.0),
so ordinary AO cost is not what tripped the watchdog. The silent auto-half override added above
(`kFullAoMaxPixels`) was therefore removed again; full-size AO is honoured at full target
resolution and Half Size remains the player's explicit option. The TDR trigger is still under
investigation (long-session soak with the per-pass log; suspects: live-lot scene repack/upload
bursts and same-submission BLAS work). See `docs/audit-visual-fidelity.md` §5.
