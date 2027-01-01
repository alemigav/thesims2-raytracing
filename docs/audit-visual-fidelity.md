# The Sims 2 Ray Tracing [NeoTS2] — whole-renderer audit: visual realism first

Date: 2026-12-31. Trigger: play-test feedback — "the ray tracing looks low resolution even with
full AO, there were shadow problems and flickering, and the mirror did not accurately reflect the
image." This audit stops feature work (M7 remainder, M8+) and reviews the native DXR renderer as
one system against the priority **visual realism with believable shadows**. Nothing here is
speculative where a file/line is named; where an item is a hypothesis it says so.

## 1. Symptom → root cause

### 1.1 "Ray tracing looks low resolution even with full AO"

| Cause | Where | Verdict |
| --- | --- | --- |
| **Silent half-size AO above 2.6 MP.** Our own T20 watchdog mitigation forces full-size AO requests to be traced at half resolution (1711×669 at 3422×1338) and bilinearly upsampled. So "full AO" on the user's 3440×1440-class display is never full resolution. | `native_dxr_renderer.cpp`: `kFullAoMaxPixels = 2600000`, `aoHalfHere`, `c.extra[2]`, `mat.aoInfo[2]` | **Confirmed fault.** This is the direct cause of the low-resolution look. It was a safety workaround, not a quality decision. |
| **8-sample un-denoised AO.** Even at true full size, AO is 8 random hemisphere rays per pixel; at strength 3 the exponent (`pow(vis,3)`) amplifies the variance into dark grain that reads as blocky/low-res data. | `dxr_gi.hlsl` AO loop (`kAoSamples = 8`, `kAoRadius = 1.0`) | Confirmed. Root cause of the "low res" feel even when full size is honoured. |
| **AO half-size upsample is small-kernel bilinear** from half texels to full pixels (no depth/normal-aware upsampling). | `dxr_scene.frag` `aoTexture.SampleLevel(lightMapSampler, (pixel+0.5)*aoInfo.xy)` when `aoInfo.z > 0.5` | Confirmed; acceptable only as an explicit user option, not as a forced mode. |
| Reflections themselves trace at full resolution (G-buffer and GI dispatch are full target size). Their softness comes from noise (1 spp) and fallback shading, not from resolution. | `recordPreSceneRays` / `recordReflectionPass` use `w × h` | Not a resolution bug. |

### 1.2 "Shadow problems and flickering"

| Cause | Where | Verdict |
| --- | --- | --- |
| **Classic mode has no real shadows, only AO.** With Sun Shadows = Classic (the user's setting) the only directional-looking shading is AO, which is contact darkening, not cast shadows. Trees/fences/houses cast no shadows at all; AO is then pushed to strength 3 to fake them, which explodes its noise. | `dxr_gi.hlsl` AO pass; no projected-shadow pass exists in the DXR backend (`dxr_scene.frag` header: "Not ported yet: lamp and Sim projected shadows") | Confirmed architectural gap. This is the main "shadow problems" item. |
| **AO noise pattern is static per pixel, never rotated/accumulated.** `rnd` is an interleaved-gradient hash of pixel id only, identical every frame; there is no temporal accumulation or spatial denoise. Any camera/object motion makes the fixed grain swim — perceived as flicker. | `dxr_gi.hlsl` `const float rnd = frac(52.9829189 * frac(dot(float2(id), ...)))` | Confirmed. Root cause of AO flicker. |
| **Single-sample reflections with mip-0 alpha tests.** One ray per pixel, hard cut-out tests at mip 0, no temporal reuse; foliage/edges inside reflections sparkle when moving. | `dxr_gi.hlsl` reflection loop; `GiHit` cut-out sampling `SampleLevel(..., 0)` | Confirmed. Root cause of reflection shimmer. |
| **Sun shadows are 8 fixed sun-disc samples, fixed pattern, no temporal rotation**; penumbra grain is static and swims with motion. | `dxr_sun.hlsl` golden-angle samples, `kSunDiscSamples = 8`, `kSunHalfAngleTan = 0.02` | Confirmed. |
| **Sun/AO receivers are incomplete.** Ray-traced sun visibility and AO are applied only in `dxr_scene.frag` (opaque/layers draws). Terrain, roads, lot imposters and the water sheet have their own shaders and receive neither; in Realistic mode ground/imposters stay lit by their raster light maps while objects cast shadows on them only in the scene-draw subset. | `dxr_scene.frag` (sunSeen/ao); no counterparts in `terrain.frag`/`imposter.frag`/`road.frag` | Confirmed. Makes "Realistic" look inconsistent (shadow problem). |
| **Realistic frames exclude mirrors and stand-ins from the TLAS** (sun-caster set is used for reflections too), so in Realistic mode reflections change content vs Classic. | `prepareRayScene(..., sunScene)` | Confirmed (documented T18 limit). |
| **TDR watchdog at 3422×1338 full-size AO + reflections** (reproduced twice). The auto-half workaround traded this for 1.1. | `docs/device-hang-t19.md` | Confirmed; must be solved with profiling/temporal work rather than a silent resolution cut. |
| Already fixed, verified: lot-view neighbour imposters and road stand-ins no longer block AO (flickering black boxes on trees/fences); NaN AO rays removed; TLAS instance count fixed. | `docs/device-hang-t19.md` | Closed. |

### 1.3 "The mirror did not accurately reflect the image"

| Cause | Where | Verdict |
| --- | --- | --- |
| **Off-screen / occluded reflected hits are flat-shaded and untextured.** `GiHit` only has the small cut-out texture array (51–73 masked textures, sampled for `flags & 1`). Opaque painted materials (walls, floors, furniture covers, pictures) have no texture in the ray shader, so the fallback is `material colour × light`. A wall mirror mostly reflects the room *behind the camera*, which is never in the colour copy → the mirror shows flat-coloured silhouettes instead of the room's textures. | `dxr_gi.hlsl` `GiHit` `texRgb` / `p.colour`; `ensureCutoutArray` packs only `state.cutoutImages` | **Confirmed — primary cause of inaccurate mirrors.** |
| **Mirror-to-mirror bounce ignores the hit normal's orientation.** `mirrorN = normalize(p.normalT.xyz)` comes from vertex normals; if it faces along the incoming ray, the new origin `hitPos + mirrorN*0.03` is placed on the wrong side and the reflected ray starts inside/behind the glass. Should flip the normal toward the incoming ray before reflecting and offsetting. | `dxr_gi.hlsl` `if (p.opaque == 2u)` | **Confirmed bug** — fixed in this pass (below). |
| **Reflections are sampled from the 8-bit colour copy** (`kFormat`, RGBA8) for visible hits; bright reflected light clips and the trace loses linear HDR range. | `recordReflectionPass` colour copy SRV uses `kFormat` | Confirmed quality limit (banding/clipping, not geometry error). |
| **Mirrors are in the ray scene only when sun shadows are off** (Classic). In Realistic the mirror itself still reflects (G-buffer path) but cannot appear in other mirrors/reflections. | `prepareRayScene` `mat->mirror ? 16u` only in the GI scene | Confirmed limit. |
| Mirrors do reflect the true traced geometry for visible hits (screen-space colour copy + depth test); geometry/plane are right. The inaccuracy is shading/content, not aim. | `dxr_gi.hlsl` raygen visual test | Strength to keep. |

### 1.4 Other faults found in the whole-project pass (not yet visible to the user)

| Severity | Finding | Where |
| --- | --- | --- |
| High (perf) | Live lots repack and re-upload the whole scene (100+ MB vertices, hundreds of textures, all BLAS rebuilt) on every simulation change; observed repeated `scene uploaded` lines every 1–2 s. Causes hitches and VRAM churn. | `NativeDxrRenderer::prepareScene` → `packScene` + `ensureSceneUploaded` |
| Medium | AO hemisphere basis/`normalize(0)` issues are fixed, but AO rays still treat alpha-tested foliage cards as opaque at mip 0 (aliasing of shadow shapes through leaves). | `dxr_gi.hlsl` AO retrace / `GiHit` cut-out sample |
| Medium | Reflection visibility test uses camera distance range; thin occluders can be sampled through (colour of a 1-px occluder copied onto the hit behind it). | `SceneDistance` 3×3 neighbourhood test |
| Medium | Roughness (PBR metadata) widens the cone with one ray per pixel — stochastic grain without denoise. | `dxr_gbuffer*.frag` jitter |
| Low | Emissive and metallic PBR only affect the raster/hit fallback; no light contribution from emissive geometry to AO/bounce (M9 scope). | — |
| Low | `dxr_scene.frag` still lacks `simLighting`, caustics, cel, snow, haze, detail textures, tile animation, projected shadows (the M7-r2 list). | `dxr_scene.frag` header |

## 2. What is solid and should be kept

- The single shared ray path (`dxr_gi.hlsl`) with TLAS instance/draw-table indirection, alpha cut-out
  retrace, mirror bounces and stackless closest-hit design is sound and path-tracing-compatible.
- Mirror aim/geometry, water reflection channel weights (after the pool mode-2 RGB fix), terrain /
  imposter / road stand-ins, TLAS caching, descriptor SRV cache, GPU-debug clean runs across lot
  default, sun+full AO, neighbourhood and metadata tests.
- The faithful default (no sidecar) is byte-identical to the pre-metadata renderer.

## 3. Revised priority plan — visual realism with shadow play

Ordered by visual payoff per risk. Feature work (M7-r2 material branches, refractions) stays
paused until P0/P1 land.

- **P0.1 — Give full-size AO back its resolution.** Remove the silent half-size override. Instead
  make full AO affordable at 3440×1440-class resolutions by *quality engineering*, not by
  downscaling: (a) instrument the AO/reflection/tonemap passes with GPU timestamps so the real cost
  is known; (b) add temporal accumulation for AO (and then reflections) with depth/normal
  disocclusion masks — the same history buffer doubles as the denoiser that M8/T21 needs; full-res
  AO at 8 spp accumulated over several frames is both sharper and smoother than half-size single
  frame. Keep Half Size only as the explicit game option. Re-test the 3422×1338 TDR with real
  numbers and, if needed, split the AO dispatch into bounded tiles/submissions.
- **P0.2 — Kill the grain/swimming.** Once history exists: per-frame rotated sample patterns
  (IGN + frame/Halton offset) fed into the accumulation; clamp history on camera cuts, scene loads,
  geometry/lighting/animation changes (the M8 reset list). Without temporal data first, no spatial
  blur is added (standing path-tracing rule).
- **P0.3 — Make shadows real in Classic mode too, or at least consistent.** Options, cheapest
  first: (a) add ray-traced sun shadow sampling as the default sun path with a denoised soft mask
  (reusing the sun-mask buffer), and/or (b) implement the missing receivers: terrain, roads and lot
  imposters sampling the sun mask + AO buffer (the neighbourhood ground currently receives neither).
  A cheap contact-shadow approximation from AO at realistic radii should be tuned alongside.
- **P1.1 — Accurate mirrors.** Extend the ray hit shading with a general material-texture array
  (all caster base textures packed into a Texture2DArray, or an indirection into the existing
  image array) and sample it for off-screen/occluded hits with the material's UV tile; keep the
  cut-out array for opacity. This is the single largest realism gain for mirrors.
- **P1.2 — Mirror bounce correctness.** Orient mirror hit normals toward the incoming ray before
  reflecting/offsetting (done, see below); lift the "mirrors only in Classic TLAS" limit by using
  instance masks or two TLAS builds so Realistic keeps them; raise bounce depth only if visibly
  needed.
- **P1.3 — Higher-integrity reflection colour.** Keep the colour copy linear/HDR (RGBA16F) and
  composite in the same space, or copy the colour target before gamma; this removes clipping in
  bright reflections.
- **P2 — Performance/hardening.** Live-lot scene-upload churn (delta uploads or content-hash
  caching), GPU timestamps, VRAM budgets, device-loss recovery; then resume M7-r2, M9, M10.

## 4. Fix landed with this audit

`dxr_gi.hlsl`, mirror bounce branch: orient the mirror hit normal toward the incoming ray
(`if (dot(dir, mirrorN) > 0.0) mirrorN = -mirrorN;`) before `reflect()` and the origin offset.
Verified: lot default `--gpu-debug` clean; hash change only where secondary mirror surfaces are
visible (the default overview contains none ⇒ hash unchanged, see `artifacts/dxr-m6/`). All other
P0/P1 items are queued for the next passes in the order above.

## 5. P0.1 first increment (landed): GPU timestamps + silent half-size AO removed

- **GPU timestamps per pass** are now recorded on the frame's command list (`stamp`/`resolveStamps`/
  `readStamps` in `native_dxr_renderer.cpp`; 8-slot timestamp query heap + read-back buffer; logged as
  `dxr: gpu passes (frame N): geometry … ms, TLAS … ms, sun … ms, AO … ms, scene … ms, reflections …
  ms, total … ms` on the first complete timed frame and every 180 frames after).
- **The silent half-size AO override is gone.** `kFullAoMaxPixels` / the forced `aoHalfHere` are
  removed; full-size AO is traced at full target resolution again and Half Size is only the game's
  own explicit option.
- **Measured on the RTX 2070, neighbourhood F001 capture at 3422×1338, full-size AO 8 samples,
  reflections on (release build):** geometry + water G-buffer pre-pass 9.0 ms, TLAS build 0.9 ms,
  sun 0 ms (Classic), **full-size AO 22.8 ms**, scene draws 12.6 ms, reflection rays + composite
  8.0 ms, **total 53.3 ms**. Under `--gpu-debug` the same frame reports AO 18.4 ms, total 394 ms
  (debug-layer overhead). 1280×800 lot default hash unchanged `83C04A28…`, `--gpu-debug` clean.
- **Consequence for the watchdog:** steady-state full AO is ~23 ms of the ~53 ms frame, so the
  3422×1338 device-hang was not caused by ordinary frame cost. The TDR remains open; the next
  action is a long-session soak with the 180-frame pass log (and logging any frame whose total
  spikes) to catch the event — prime suspects are the live scene repack/upload bursts and BLAS/TLAS
  work in the same submission, not the AO ray count. Until it is found, the alpha note tells users
  to pick Half Size / lower resolution if a timeout occurs.

## 6. P0.2 first increment (landed): temporal accumulation for AO

The AO ray generator (`dxr_gi.hlsl`) now accumulates over frames through a ping-pong RGBA16F
history at the AO target's resolution (full or half), with no new pass and no new target beyond the
two history textures (`giAoHistory[2]`):

- Each AO pixel computes its 8 rays as before, writes the raw value to `AoOut` and then blends with
  the previous frame's accumulated value (`history[1]` = 0.10 weight for the new sample, i.e. ~10
  frames to converge, 90 % history).
- Reprojection uses the previous AO frame's view-projection (`GiConstants.prevViewProjection`,
  stored when the AO pass records). The history sample is accepted only when the previous pixel is
  on screen and the camera distance stored in its alpha agrees with the current surface
  (`abs(hist.a - camDist) <= max(0.05 m, 2 %)`) — camera cuts, newly disoccluded surfaces and
  surfaces at different depths fall back to the raw sample instead of ghosting.
- History is reset on resize/target recreation, on scene upload and whenever an AO pass is skipped
  (`giAoHistValid`); the first frame after that writes the raw value.
- The scene shader reads the accumulated history (`kSrvAo` now points at the RGBA16F history of
  the frame, `.r`); the GI root signature gained two tables (t10 previous history, u2 written
  history); the reflection pass binds valid stand-ins.

Verification (`artifacts/dxr-m6/`, `artifacts/dxr-t19/`): lot default `--gpu-debug` unchanged
`83C04A28…` (AO off, history unused); lot `--ambient-occlusion 1.4 --full-size-occlusion --gpu-debug`
`424DD1C8…` with 0 debug errors/warnings (AO pass 2.05 ms). Note added with §7: `--shot` renders a
single off-screen frame, so every off-screen shot is the raw first-frame sample; the temporal blend
only appears in live frames.
neighbourhood F001 with the same AO options `--gpu-debug` clean (`p02_hood_ao_dbg.png`, AO 4.25 ms
on the first timed frame, no D3D12 messages, no state/validation errors). Grain and swimming under
trees are now averaged across frames at full resolution whenever the view is still or moving
slowly; large camera cuts intentionally restart the history. Per-frame rotated sample patterns and
a spatial pass are not added — the temporal filter is the denoiser base for M8.


## 7. P0.2 second increment (landed): rotated AO samples + normal-validated history

The first temporal increment averaged one fixed screen-space pattern, so it converged to the same
8-sample value. This increment makes the accumulation integrate genuinely different samples and
hardens its rejection; no new target, pass or root parameter was added.

- **Per-frame rotated sample pattern.** The renderer keeps an AO frame counter (`giAoFrame`, wrapped
  at 1024 so its float fraction stays exact) and passes it in `GiConstants.history.z`. The ray
  generator shifts the interleaved-gradient-noise offset by `frame × 0.618…` (golden ratio), so
  every frame traces a different 8-ray cosine pattern per pixel; after convergence the history holds
  the average of roughly 40 samples (exponential weights, new-sample weight 0.10).
- **History layout** (RGBA16F): `r` accumulated visibility, `gb` octahedral encoding of the oriented
  world normal, `a` camera distance. Pixels without ambient occlusion output (background, and the
  raster-only terrain / road / imposter / water-sheet pixels that carry no normal) write the
  sentinel `(1, 0, 0, −1)`; a camera distance of −1 can never pass the tolerance, so they cannot
  validate stale history on the next frame.
- **Rejection** now requires the stored normal to agree with the current pixel's oriented normal
  (`dot ≥ 0.99`, about 8°) in addition to the camera-distance tolerance (`max(0.05 m, 2 %)`). A
  surface that turned, or different geometry that moved into the pixel, rejects instead of keeping
  the old AO.
- **Still open in P0.2 / M8:** there are no motion vectors. A moving object that keeps its normal
  and stays within the distance tolerance (for example a Sim walking across the view) can accept
  stale history briefly; the stale value decays with the 0.10 weight (about 10 frames per e-fold).
  Reflections are still one raw sample per frame with a static per-pixel roughness jitter, so
  roughness-cone grain and reflection shimmer are unchanged; their temporal filter and per-frame
  jitter rotation are the next M8-GI increment.

Verification (`artifacts/dxr-m6/`, `artifacts/dxr-t19/`, RTX 2070, release build):

- Lot default `--renderer dxr` and `--renderer dxr --gpu-debug`: `83C04A28…` unchanged, 0 debug
  errors, 0 debug warnings (`p02b_lot_default`, `p02c_lot_default`).
- Lot `--ambient-occlusion 1.4 --full-size-occlusion --gpu-debug`: `424DD1C8…` unchanged with 0
  debug errors / 0 debug warnings (`p02c_lot_ao_dbg`). A single off-screen frame is the raw frame-0
  sample, so this confirms the new history encoding and normal packing leave the raw AO output
  exactly as before.
- Neighbourhood F001 `--ambient-occlusion 3 --full-size-occlusion --gpu-debug` (`p02c_hood_ao_dbg.png`):
  same view as the earlier `p02_hood_ao_dbg.png`; the PNG hash differs because live content differs
  slightly between runs (1360 vs 1357 scene draws), not because of AO. No D3D12 error entries in
  stdout/stderr (only the known debug-layer live-object termination warnings on stderr).
- **Live frames** are now captured on request: `artifacts/dxr-m6/live_shot.ps1` starts the game in
  the scripted neighbourhood tour at 1280×800, waits, grabs its own window with
  `tools/dxr_probe/grab_window.py` and closes only its own process. `p02c_hood_live.png` (final
  build, AO strength 3 full-size, after roughly 360 frames) is smooth: roofs, walls, grass under
  trees and the water-tower tank show even ambient shading without visible grain. Log
  `neots2-20261231-230116.log`: frame 1 geometry 5.03 / AO 17.46 / scene 15.87 / reflections 19.37 /
  total 58.69 ms; frame 180 geometry 0.87 / TLAS 0.42 / AO 5.16 / scene 1.65 / reflections 0.30 /
  total 8.40 ms; frame 360 geometry 0.47 / TLAS 0.32 / AO 5.50 / scene 0.95 / reflections 0.19 /
  total 7.44 ms. The extra history fetch did not measurably raise steady AO cost (5.2–5.5 ms at
  1280×800; the first frame is warm-up).
- **Raw-only A/B:** a temporary diagnostic build with the new-sample weight at 1.0 (the source was
  restored to 0.10 and rebuilt straight afterwards; the shipped binary is the 0.10 build) was
  captured the same way as `p02b_hood_raw.png`. Zoomed crops `p02b_cmp_houses.png` and
  `p02b_cmp_tower.png` put the raw capture on the left and the temporal capture on the right: the
  raw side shows fine AO grain on flat lit surfaces (water-tower tank, house walls and porches),
  the temporal side is smooth. Caveat: the tour camera pans and zooms, so the two captures are not
  pixel-identical (different pose and zoom, the hot-air balloon is in a different place); this is a
  visual before/after, not a per-pixel variance measurement.
- What `--shot` does and does not show: off-screen shots render exactly one frame, so AO hashes
  from them are raw single-sample results and temporal behaviour can only be judged from live
  frames. The earlier §6 wording implying the off-screen neighbourhood shot exercised the blend is
  corrected here.
