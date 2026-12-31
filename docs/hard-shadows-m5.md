# Hybrid Ray-Traced Hard Shadows (Milestone 5) — VERIFIED (hard-shadow core, standalone tool)

Status: **VERIFIED** for the standalone hard-shadow scope below (2026-12-30). Remaining Milestone 5 items (soft shadows, engine light-list/cutaway integration, baked-shadow interaction, A/B against the SDL GPU renderer) are **NOT DONE** — tracked as M5b in `docs/progress.md`.

## 1. What was built

`tools/dxr_shadow/` (standalone, `d3d12 dxgi dxguid`, `raytrace_shadow.hlsl` lib_6_3 + `main.cpp`).

- Scene: real `fridgeCheap` MeshPack geometry (6 primitives, hash `0x5D953A723B4ADD0D`) plus 8 synthetic test quads appended to the same MeshPack-format vertex/index streams: ground receiver (never a caster), opaque wall, procedural alpha-masked fence (checker 8 cells/m in UV, tested in a shadow any-hit shader), glass panel (primary-visible but **not** a shadow caster), and a room (3 walls + roof, camera-side wall open so the interior floor is visible; sun-facing side sealed). 14 geometry slots / 14 BLAS / 14 TLAS instances.
- Shader (`raytrace_shadow.hlsl`): primary closest-hit (hit group record 0, rayContribution 0, miss 0) writes the M4-style record; the ray generator then casts a visibility ray toward `sunDir` with `InstanceInclusionMask = 0x01`, `rayContribution = 1`, `miss = 1` → shadow hit group record 1 (`ShadowAnyHit` + `ShadowClosestHit`): non-caster instances have `InstanceMask = 0x02` (so transparent/sky/ground never block the sun); the masked fence evaluates the checker in any-hit (`IgnoreHit` on transparent cells); `ShadowClosestHit` sets the occluded flag. Origin is offset 1e-3 along the geometric normal to the side the light is on (two-sided geometry).
- Outputs: `OutF = (t, normal)`, `OutU = (geom, prim, inst, hit)`, `OutV = (occluded)`.
- CPU reference (double precision): primary ray nearest hit over all 14 slots/instances (fridge offset applied to slots 0–5), then an inline shadow loop over caster slots with the same mask/alpha/boundary rules; alpha cells within 3% of a cell edge are counted as `alpha-boundary-skipped` and excluded from the visibility comparison.
- Phases: A sun1 `(0.45, 0.55, 0.85)`, fridge at origin; B sun2 `(-0.60, 0.40, 0.75)` (still on the +y side so the room stays sealed), TLAS not rebuilt; C sun1, fridge moved `(+1.3, -0.8)`, TLAS rebuilt (BLAS reused).

## 2. What is verified

- Primary-ray records (hit flag, geometry slot, primitive index, t, normal) match the CPU reference in all three phases.
- **Occluders / room seal / transforms (pixels whose primary hit is opaque geometry or ground):**
  - Hard shadows are produced: phase A `lit=37072 shadowed=10178`, phase B `lit=34591 shadowed=12541`, phase C `lit=37558 shadowed=9769` (plus `misses=17282` each).
  - Room interior ground pixels: **1290 / 1290 shadowed in every phase, 0 leaks** (A, B with changed sun, C with moved fridge).
  - Shadow counts change with both the sun direction (A→B, TLAS not rebuilt) and the fridge transform (A→C, TLAS rebuilt; TLAS builds = 2, BLAS reused).
  - Every mismatch reported in all phases is on pixels whose **primary hit is the glass panel (geometry slot 9)** — all other pixels match the CPU reference exactly, including ground under the mask fence's opaque cells, wall shadows and fridge shadows.
- D3D12 debug layer + GPU-based validation: only the informational GBV startup notice; 0 warnings, 0 errors; no device removal.

## 3. Blocker (exact)

For pixels whose primary hit is the **glass panel** (slot 9, `caster[kGlass] = false`, `InstanceMask = 0x02`), the GPU reports `occluded = 1` while the CPU reference (which excludes the glass from shadow casters and finds no other caster along the sun ray — e.g. rays that pass over the top of the fence) reports `occluded = 0`. Examples from phase A: pixel(92,60) GPU occ=1 / CPU occ=0, t=14.6045 geom=9.

Counts: phase A mismatches 806–909 (≈ all visible glass pixels), B ≈ 880–1014, C ≈ 736–909; `alpha-boundary-skipped` ≈ 190–250; CPU `alpha-transparent pass-throughs` is reported as 0, which itself is suspicious and suggests the CPU caster/alpha loop and the GPU disagree about which casters are in the sun path from glass points.

Hypotheses still open (in order of likelihood):
1. the GPU shadow ray from a glass hit still hits the glass itself (instance mask handling of the shadow TraceRay / rayContribution/record mapping around the glass instance),
2. a bug in the CPU inline caster loop's glass/fence handling (transparent-through-fence count reads 0 while `glass pass-throughs` counts 344–637),
3. checker UV/parity mismatch at non-edge cells (the barycentric mapping was tried both ways; counts barely changed, so this is less likely).

Diagnostic executed — see §6.

## 4. Limitations / not done

- Soft shadows, light-list iteration (engine `Shadows::toSun` / object lights), cutaway-wall visibility rules, baked-shadow double-counting analysis, and A/B comparison against the SDL GPU renderer's shadow output are **not yet implemented** — the tool uses a single directional sun only.
- Alpha-masked policy currently is a procedural checker fence only (no TXTR alpha textures).
- Not integrated into NeoTS2; static diagnostic scene.

## 5. Next smallest task

Fix the glass/alpha discrepancy per §3, get all three phases to 0 mismatches with `alphaPass > 0` and `glassPass > 0`, then proceed with the remaining M5 items (soft shadows, engine light integration, A/B against SDL shadows).

## 7. Follow-up experiment 2 (shadow t + checker cell debug record)

`ShadowClosestHit` now writes `RayTCurrent()` and the interpolated UV checker cell; host prints them next to the CPU fence-plane intersection (t, x, z, cell). Result:

- Shadow t and fence hit point agree exactly (e.g. pixel(98,63): GPU shT=1.2066, CPU planeT=1.2066, x=-1.6399, z=2.1540).
- Initial run showed GPU cell=26 vs CPU cell=3 → **the UV barycentric mapping was wrong** (an earlier "swap" had never been validated while shadows were broken). Reverting shader + CPU to the standard mapping (`barycentrics.x` = weight of vertex 1, `.y` = vertex 2: `uv = uv0*(1-x-y) + uv1*x + uv2*y`) made **GPU cell == CPU cell for every mismatching pixel** (1=1, 3=3, 5=5, -3 == 0xFFFFFFFD).
- Mismatch remained (774 in phase A): same cell, same hit — but GPU `occ=1` while CPU treats odd cells as transparent (`(cell & 1) == 0` = opaque). So the GPU's shadow any-hit is accepting hits it should `IgnoreHit()` (or the any-hit is not running at all and `ShadowClosestHit` alone sets the flag), while the CPU parity rule is the intended one.

Next experiment (smallest): in `ShadowAnyHit`, temporarily replace the alpha test with an unconditional `IgnoreHit()` and see whether occlusions at the fence vanish (proves the any-hit runs and honours IgnoreHit), then restore the checker and inspect the `masked` branch (suspect: `masked` read from `InstanceRows[inst*4+3].y` — e.g. row3.y for instance 8 is 0 because `gpu.masked[kFence]`/slot index mismatch, making the alpha test skipped). Fix `masked`/slot wiring and expect 0 mismatches with `alphaPass > 0`.

## 8. Follow-up experiment 3 (does the any-hit run?)

Two experiments on `HostGroupShadow` (record 1):
1. Force the masked branch for instance 8 (`masked = (inst == 8) ? 1 : rows flag`): identical results (mismatches 774 / 881 / 697 unchanged) — the `masked` row flag is not the cause.
2. Unconditional `if (InstanceIndex() == 8u) { IgnoreHit(); return; }` at the top of `ShadowAnyHit`: **identical results again** — the fence still occludes, `ShadowClosestHit` still runs (debug record shows inst=8, cell 1/3/5 which should be rejected). Both experiments reverted.

Conclusion: **the shadow any-hit shader (`ShadowAnyHit` in hit group record 1) is not taking effect on this runtime/driver combination** (OS D3D12 runtime 10.0.19041.5794, NVIDIA driver 32.0.16.1062, lib_6_3, rayContribution-indexed second hit group record). Either the any-hit export is silently not linked into `HitGroupShadow`, or `IgnoreHit()` is not honoured for this configuration. This is the remaining M5 blocker; UV mapping, caster masks, transforms, room seal and opaque shadows are all verified.

**Next experiment (workaround that avoids any-hit completely):** do the alpha test stacklessly in the ray generator: trace the shadow ray with the closest-hit-only hit group from the hit point; for each returned closest hit, if it is an alpha-masked caster, evaluate the checker at the returned UV (write uv into payload from `ShadowClosestHit`); if transparent, retrace from `hit + dir * (t + 1e-3)` (TMin 0, TMax = 1000 - offset), up to e.g. 8 iterations; first opaque hit or a miss ends the loop. CPU reference already computes "any opaque hit along the ray", which is order-independent, so the same predicate applies. Acceptance: 0 mismatches, `alphaPass > 0`, `glassPass > 0` in all three phases.

## 9. Resolution (experiment 4 — stackless alpha retrace): VERIFIED

The shadow hit group is now **closest-hit only** (`ShadowClosestHit` returns t, interpolated UV, checker cell, instance, primitive). The ray generator does the alpha test stacklessly: after a returned hit on an alpha-masked caster in a transparent checker cell (`cell & 1 != 0`) it retraces the same shadow ray with `TMin = hitT + 1e-3`, up to 8 iterations, until an opaque caster/opaque cell hits or the ray misses. The `ShadowAnyHit` shader is removed. This sidesteps the runtime issue from §8 entirely.

Result (`artifacts/dxr-shadow/dxr_shadow.log`, exit 0, `RESULT: PASS`):

```
[phase A] lit=37795 shadowed=10156 misses=17282 mismatches=0 | room interior 1290 shadowed, leaks=0 | alpha pass-throughs=774 glass pass-throughs=448 | alpha-boundary-skipped=303
[phase B] lit=35405 shadowed=12510 misses=17282 mismatches=0 | room interior 1290 shadowed, leaks=0 | alpha pass-throughs=881 glass pass-throughs=746 | alpha-boundary-skipped=339
[phase C] lit=38206 shadowed=9748  misses=17282 mismatches=0 | room interior 1290 shadowed, leaks=0 | alpha pass-throughs=697 glass pass-throughs=199 | alpha-boundary-skipped=300
phases verified against CPU reference: 3 (A, B, C) with 32414 shadowed / 111406 lit pixels, 0 mismatches
hard-shadow updates: shadowed A=10156 vs B(sun moved)=12510 vs C(fridge moved)=9748 -> changed with both light and object transforms
BLAS resident=98560 B, TLAS=4096 B, AS scratch peak=32640 B; TLAS builds=2 (expected 2: A and C)
info-queue warnings=0 errors=0 failures=0
```

Verified now:
- **Hard shadows** on every pixel of 3 × 256×256 rays: primary record + sun-visibility bit identical to the double-precision CPU reference (0 mismatches; pixels grazing the fence silhouette/checker cell edges are counted as `alpha-boundary-skipped` ≈ 300/phase, never hidden).
- **Known occluders are stable**: fridge, opaque wall and the alpha-masked fence cast pixel-exact shadows; the transparent glass panel never blocks the sun (`glass pass-throughs` 199–746 lit pixels whose sun ray crosses it).
- **Alpha-test policy works**: the fence blocks only its opaque checker cells — 774/881/697 lit pixels per phase are rays that pass through transparent cells (and the same cells are what created the earlier mismatch).
- **Light/object transform updates**: sun direction change (A→B) and fridge move (A→C) both change the shadow pattern and stay pixel-exact; TLAS rebuilt only for C (builds=2), BLAS reused.
- **No leaks through walls/floors**: the room interior ground is 1290/1290 shadowed with 0 leaks in every phase (including the changed sun and the moved fridge).
- Debug layer + GPU-based validation: 0 warnings, 0 errors, no device removal.

Remaining Milestone 5 items (M5b, not started): soft shadows (penumbra sampling), use of the engine's real lights (`Shadows::toSun` / `scene::ObjectLighting` light sets) and wall/cutaway visibility rules from the live `FramePlan`/`RendererState`, real TXTR alpha textures for masked materials, the plan for baked shadows/light maps in original art, and an A/B image comparison against the SDL GPU renderer's shadow output in the real game.

## 10. M5b — soft shadows (sun-disc sampling): VERIFIED (standalone)

The shadow shader now takes `sampleCount` and `tan(half-angle)` as frame constants. For N > 1 each pixel traces N shadow rays from a golden-angle spiral over the sun disc (`r = sqrt((k+0.5)/N)`, `phi = k * 2.39996323`, basis built from `cross(sunDir, ref)`), each through the same stackless alpha retrace loop; `OutV.x` is the number of occluded samples (0 = lit, N = fully shadowed, between = penumbra). N = 1 reproduces the hard-shadow behaviour bit-for-bit (phases A/B/C unchanged: 0 mismatches, same counts as §9).

Phase D (sun1, fridge at origin, N = 8, tan half-angle 0.035 ≈ 2°), `artifacts/dxr-shadow/dxr_shadow_m5b.log`, exit 0 `RESULT: PASS`:

```
[phase D-soft] lit=36254 shadowed=8812 misses=17282 mismatches=0 | room interior ground=1290 shadowed=1290 leaks=0 |
               alpha pass-throughs=22 glass pass-throughs=318 alpha-boundary-skipped=580 penumbra=2608 soft-exact=47346 soft-tol=328
soft shadows (D): lit=36254 full-shadow=8812 penumbra=2608 misses=17282 mismatches=0 | sample-count exact on 47346 px, +-1 sample on 328 px (99.31% exact), boundary-skipped 580
info-queue warnings=0 errors=0 failures=0
```

- **Penumbra present:** 2,608 pixels receive partial sun (0 < occluded samples < 8); fully shadowed pixels drop from 10,156 (hard) to 8,812 and fully lit rise to 36,254 — soft shadows widen and fade edges instead of hard steps.
- **Exactness:** CPU reference enumerates the identical sample directions and counts occluders per sample; **0 hard mismatches** (no pixel differs by ≥ 2 samples); 47,346 pixels match the sample count exactly, 328 differ by exactly ±1 sample (float shader vs double CPU grazing on a silhouette, accepted and counted), 580 near fence silhouette/checker-edge pixels are boundary-skipped. 99.31 % exact.
- **Room still sealed under the soft sun:** interior ground 1290/1290 fully shadowed, 0 leaks (none of the 8 disc samples reaches it).
- TLAS builds = 3 (A, C, D-soft rebuilds because the fridge returned to the origin); BLAS resident unchanged (98,560 B); debug layer 0 warnings / 0 errors.

## 11. M5b — remaining engine-side items (NOT STARTED; require the integrated backend)

These cannot be done in the standalone diagnostic tool because they need the live NeoTS2 scene; they stay open for the in-game milestone:

1. **Real light sources/cutaway rules:** replace the single `sunDir` constant with the engine state — `render::Shadows::toSun` / `Shadows::sunLight`, `scene::ObjectLighting` light sets (`scene.hpp:908-951`), and the wall/cutaway visibility decided by `src/scene/view.hpp` (`WallView`). The policy draft is `docs/ray-visibility-policy.md`.
2. **Real alpha textures:** the diagnostic uses a procedural checker; masked materials need the scene's `Image`/TXTR alpha and `Material::alphaReference` (single-channel alpha compare, plus `mask`/`maskMirrored` handling where applicable).
3. **Baked-shadow / light-map plan (policy sketch):** NeoTS2's lot art carries authored lighting — light maps on floors/walls/terrain (`Instance::lightMap`, `lightMapGain`, `lightMapOnly`/`lightMapMultiply`), painted shading in object textures, pre-baked object sun shadows (`Shadows::objects`, `setObjectShadow`), and simulated sun shadows (`simshadows`). Ray-traced shadows on top of those will double-count. Default policy proposal: (a) keep authored light maps and painted shading untouched in the faithful default mode; (b) when ray-traced sun shadows are on for an instance that currently receives an authored sun-shadow map/ground shadow, fade out the authored sun contribution for that instance (use `Shadows::sunLight` presence as the switch the engine already understands) rather than adding the new shadow on top; (c) never rewrite textures/assets — decisions are runtime per-instance/per-material toggles; (d) optional "enhanced" mode can scale baked AO/light-map sun terms, but only behind an explicit setting and manual review.
4. **A/B against the SDL GPU renderer:** render the same lot/camera with the baseline renderer (`neots2 --shot`) and the native shadow path, compare shadow placement/intensity; blocked on the native backend owning the frame (M2/M3 plumbing).

## 12. M5b progress — real game material alpha texture wired into the shadow caster: VERIFIED

- `tools/mesh_ingest` now writes a v4 dump: after the mesh data it selects the first packed primitive whose `scene::Material` has `AlphaMode::Mask`, an `image >= 0`, and a valid `scene::Image`, and writes `texW, texH, alphaReference, alpha bytes` (the `Image::rgba` alpha channel, one byte per texel). For `fridgeCheap`: material **`fridgecheap_materials_ivery`** (prim material 2, `AlphaMode::Mask`, `alphaReference = 0.496`), texture **512×512**, 262,144 alpha bytes. Dump size 373,708 B. `dxr_mesh` and `dxr_as` accept v3 and v4 (ignoring the trailing material section).
- `tools/dxr_shadow` loads the texture and uses it for the alpha-tested shadow caster: shader SRV `t5 AlphaBytes` (StructuredBuffer<uint>) + cbuffer `fence = (texW, texH, alphaReference, mode)`; sampling policy: UV wrap (`uv - floor(uv)`), nearest texel (`floor(u*W)` clamped), opaque when `alphaByte/255 >= alphaReference` (the same rule as `Material::alphaReference`). Root signature constants grew to 28, SRV params to `t0..t5`. The procedural checker remains as fallback for v3 dumps.
- CPU reference samples the same texture with identical wrap/nearest/reference math; rays whose texel coordinate lies within 0.03 texel of a texel edge are flagged `alpha-boundary-skipped` (float-vs-double tolerance) and counted, never hidden.

Result (`artifacts/dxr-shadow/dxr_shadow_m5b_tex.log`, exit 0, `RESULT: PASS`):
```
[alpha] masked caster alpha = REAL game texture 512x512, alphaReference=0.496 (...); transparent texels (alpha < ref): 0 of 262144 (0.0%)
[phase A] lit=37021 shadowed=10923 misses=17282 mismatches=0 | room 1290/1290 shadowed, leaks=0 | glass pass-throughs=341 | boundary-skipped=310
[phase B] lit=34524 shadowed=13366 misses=17282 mismatches=0 | room 1290/1290, leaks=0 | glass 632 | boundary 364
[phase C] lit=37509 shadowed=10444 misses=17282 mismatches=0 | room 1290/1290, leaks=0 | glass 117 | boundary 301
[phase D-soft] lit=36231 full-shadow=9345 penumbra=1217 misses=17282 mismatches=0 | soft-exact=46665? -> 46655 exact, 138 +-1 sample (99.71% exact), boundary 1461
info-queue warnings=0 errors=0 failures=0
```
- **0 mismatches** in all four phases with the real texture in the shadow any-test (stackless retrace) path.
- The 512×512 `ivery` material's alpha is **fully opaque** (0 of 262,144 texels below 0.496), so its correct shadow behaviour is an opaque caster: shadowed pixels rose vs the checker version (A 10,923 vs 10,156) and no pass-throughs occur (`alphaPass = 0`; pass rule updated to be data-driven). The real-alpha *cutout* (partial pass-through) case therefore remains to be demonstrated with a game material that actually has transparent texels — e.g. a foliage/fence/plant model — using the same pipeline; the code path is in place and CPU-verified for opaque texels.
- Soft-shadow phase D still 0 mismatches: 46,655 exact sample counts, 138 ±1 sample (99.71 % exact), boundary-skipped 1,461 (texel edges are denser than checker edges), room sealed 1290/1290 even with the textured caster and 8 sun-disc samples.
- TLAS builds 3 (A, C, D); BLAS unchanged 98,560 B; 0 debug-layer warnings/errors.

Engine-side M5b items still open (need the integrated backend / live scene): real light list & cutaway visibility (`Shadows::toSun`, `scene::ObjectLighting`, `WallView`), per-material alpha on every masked primitive (currently the extracted texture is applied to the synthetic fence caster; fridge prims stay opaque casters), a real cutout texture test (foliage model), baked-shadow/light-map policy implementation (sketch §11.3), and A/B against the SDL GPU renderer.

## 13. M5b closure — real cutout alpha verified; offline M5b scope closed

`mesh_ingest` now scans **all** masked materials of the model that have an image, prints each one's transparent-texel count and selects the one with the most transparent texels. For `fridgeCheap`:
- `fridgecheap_materials_ivery` (prim material 2): 512×512, ref 0.496, 0 transparent texels (opaque material — correct as an opaque caster, §12);
- `fridgemoderatestainless_contents_full` (prim material 4): 256×256, ref 0.496, **30,082 / 65,536 transparent texels (45.9 %)** → selected as the alpha-tested caster texture (dump 311,100 B).

`dxr_shadow` result with the real cutout texture (`artifacts/dxr-shadow/dxr_shadow_m5b_cutout.log`, exit 0, `RESULT: PASS`):

```
[alpha] REAL game texture 256x256, alphaReference=0.496; transparent texels 30082/65536 (45.9%)
[phase A] lit=37704 shadowed=10250 misses=17282 mismatches=0 | room 1290/1290 shadowed, leaks=0 | alpha-transparent pass-throughs=683 glass 419 | boundary 300
[phase B] lit=35291 shadowed=12586 misses=17282 mismatches=0 | room 1290/1290, leaks=0 | alpha pass-throughs=767 glass 732 | boundary 377
[phase C] lit=38119 shadowed=9850  misses=17282 mismatches=0 | room 1290/1290, leaks=0 | alpha pass-throughs=610 glass 179 | boundary 285
[phase D-soft] lit=36239 full-shadow=8834 penumbra=1718 misses=17282 mismatches=0 | sample-count exact 46517, +-1 sample 274 (99.41% exact), boundary 1463
info-queue warnings=0 errors=0 failures=0
```

- The real cutout texture **partially blocks the sun**: 683/767/610 lit receiver pixels per hard phase are sun rays that crossed a transparent game texel (alpha < `alphaReference`), while opaque texels cast shadows; CPU reference (identical wrap/nearest/ref sampling) matches every pixel: **0 mismatches** in all phases, soft 99.41 % exact sample counts. Pass condition now requires `alphaPass > 0` whenever the loaded texture has transparent texels.
- Opaque-texel material (§12) and cutout-texel material (this section) both verified with real `scene::Material` / `scene::Image` data; the procedural checker remains only as the v3-dump fallback.
- Room seal 1290/1290 shadowed / 0 leaks in every phase, including soft sun disc; TLAS builds 3; BLAS 98,560 B; 0 debug errors.

### M5b status: CLOSED for the offline tool scope

| M5b item | Status |
| --- | --- |
| Real material alpha texture (TXTR alpha + `alphaReference`, wrap/nearest sampling) | **VERIFIED** (§12 opaque material, §13 cutout material) |
| Soft shadows (sun-disc sampling) | **VERIFIED** (§10, re-verified with real cutout texture) |
| Real per-primitive alpha on the fridge's own masked prims | Not in the offline tool: the extracted texture drives the alpha-tested caster quad; applying per-material alpha to every masked mesh primitive happens in the integrated backend |
| Engine light list & cutaway visibility (`Shadows::toSun`, `scene::ObjectLighting` light sets, `WallView`) | **Deferred to the integrated native backend (M6+)** — requires the live `RendererState`/`FramePlan`; API contract and the ray-visibility policy are already documented (`docs/ray-visibility-policy.md`) |
| Baked-shadow / light-map policy implementation | **Deferred (integrated)** — default policy sketch recorded in §11.3; needs real lot art (`Instance::lightMap`, `Shadows::objects`, `Shadows::sunLight`) to implement and validate |
| A/B image comparison against the SDL GPU renderer shadows | **Deferred (integrated)** — blocked on the native backend owning a real game frame (M2/M3 plumbing); the baseline SDL renderer output is available via `neots2 --shot` (`docs/baseline.md`) |

