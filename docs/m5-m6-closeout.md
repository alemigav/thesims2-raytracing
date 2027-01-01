# M5–M6 closeout register

Closed: 2026-12-31, branch `feature/native-dxr-renderer` at `134674b` (local only). This file is the
authoritative summary of what the M5 (native in-game backend) and M6 (reflections and ambient
occlusion) era delivered, what is verified, and what is explicitly handed to later milestones.
Details and per-step evidence stay in the individual documents named below.

## Milestones

| Scope | Status | Evidence | Result |
| --- | --- | --- | --- |
| M5 — hybrid ray-traced hard shadows (standalone) | VERIFIED | `hard-shadows-m5.md` | hard + sun-disc soft + alpha policy, 0 mismatches |
| M5b — engine-side shadow data | VERIFIED (tool scope) | `hard-shadows-m5.md` §12–13 | real alpha texture path; rest landed in-game in M5.8 |
| M5.5 — native D3D12/DXR backend shell in the game | VERIFIED | `native-backend-m55.md` | `Backend::NativeDxr`, `--renderer dxr`, `NEOTS2_DXR`, `IRenderer` implemented, fallback verified |
| M5.6 — native raster of the real lot scene | VERIFIED | `native-raster-m56.md` | scene mesh packing, opaque + layer lists, reversed-Z depth |
| M5.7 — textured materials, sky, terrain, UI sprites | VERIFIED | `native-raster-m57.md` | RGBA8 textures, base texture / cut-outs / light maps / unlit / pixel lights / specular / emissive, sky/terrain/UI reusing the game's DXIL |
| M5.8 — ray-traced sun shadows in-game | VERIFIED | `native-sun-shadows-m58.md` | per-caster BLAS cache, cached TLAS, 8-sample sun disc, cut-out/wall-mask retrace, `sunSeen` in scene shader, wall-mask bug fixed |
| M6 — reflections and AO | VERIFIED (first slice) + all follow-ups below | `native-reflections-ao-m6.md` | surface classification, G-buffer pre-pass, shared GI ray path (env-cube reflections, optional ray-traced AO), additive composite |
| T13 AO Half Size | done (denoise deferred to M8 by decision) | `native-reflections-ao-m6.md` §9 | half-size AO traced at ceil(w/2)×ceil(h/2), bilinear upsample; full size unchanged |
| T14 water: pond + pool | done | `native-reflections-ao-m6.md` §12 | `dxr_water.frag` + `dxr_water_gbuffer.frag`, ray-traced water reflections through the shared path |
| T15 blended list | done (first slice) | commit `c8e4fe9` | six blend kinds; drawn before the reflection pass |
| T16 terrain in the ray TLAS | done (made effective by the T19 hang fix) | `terrain-t16.md`, `device-hang-t19.md` | terrain grid BLAS + instance + hit branches; see the correction in `device-hang-t19.md` |
| T17 specular reflection category | done (first slice) | `specular-reflections-t17.md` | glossy non-env-cube materials trace mirror rays at restrained weight |
| T18 reflections beyond screen-space + lean pass | done | `reflections-t18.md` | textured/sun-masked hit fallback, mirror glass bounces in the raygen loop, early-out, SRV cache, fewer specular rays |
| T19 neighborhood | done: roads + lot imposters, water sheet, pool-style sea, stand-in instances, reflection fix pass | `neighborhood-t19.md`, `reflections-t18.md` (T19 fixes), `device-hang-t19.md` | roads/imposter pipelines, water-sheet mode 3, sea mode 4, imposters + roads in the GI ray scene, separate mirror/cut-out budgets, distance-relative colour-copy test, TLAS instance count fixed, NaN AO rays removed, device-loss aftermath quiet |
| T19 cars | moving cars are drawn (env-cube draws); their particle effects are not | `neighborhood-t19.md` | effect playback is out of scope for the native backend (see carried-over issues) |

## Current verified baseline (build of `134674b`, `--gpu-debug` where noted)

| Run | Result |
| --- | --- |
| Lot `N001_Lot82` default, `--renderer dxr` | `3DC18A6417DDE5BE685034F69436CC9CE3DE1514D1AB97D87DC925D7E5CB8BC2` (`artifacts/dxr-m6/t19_tdr_lot_dbg.png`), deterministic across runs, 0 debug errors/warnings, 0 stderr; 4597 draws, 2 water draws (1 pond, 1 pool), 962,321 triangles, sky yes, terrain no, ray-traced reflections |
| Lot sun + reflections + full AO (`--sun-shadows --ambient-occlusion 1.4 --full-size-occlusion`) | `C09987929B82185ACE3D1C89E9839348B708F73BB6693B88A400225147777D36` (`t19_tdr_lot_sun_ao.png`), 0 debug errors/warnings |
| SDL GPU reference, same lot | `6269B6FBCB14F2D01E75E96A979AC84E4726807E00692CB674BEB8B98288ECD5` (M5.7-era SDL reference, unchanged by DXR work) |
| Neighborhood `F001`, `--renderer dxr --gpu-debug` | `artifacts/dxr-t19/hood_tdr_dbg.png` `1F707324…`; terrain, lot imposters (54,043 tris) and roads (642 tris) BLAS built, all three in the TLAS; reflections + AO; no D3D12 validation messages |
| Neighborhood `F001 --pool-style-sea --gpu-debug` | `hood_tdr_sea_dbg.png` `343F2334…`; `1 water draws: 0 pond, 0 pool, 1 sea`; clean |
| Neighborhood at 3422×1338 (the hung session's window size) | `hood_tdr_big.png` `7C7CAB35…`, completes in ~12 s, no device loss |
| Gate close-ups (4 sides, `artifacts/dxr-t19/gate_fix_y*.png`) | fixed (single-ray) reflections on an env-cube fence material; ≤ 17/255 change on 1.2–1.5 % of the gate from the T19 reflection fixes |

Reproduce any row with the scripts under `artifacts/dxr-m6/run_t14.ps1` (lot) and
`artifacts/dxr-t19/hood.ps1` / `lotcam.ps1` / `hood_big.ps1` (neighborhood, close-ups, high-res).
Artifacts and `baseline-save/` live in the project root outside the repository.

## Carried over to later milestones (nothing else is open from M5/M6)

- **M7 (T20) — faithful material layer + optional PBR metadata.** The DXR material path covers the
  opaque/layer subset needed so far; the game's remaining material behaviour (normal-mapped/bumped
  lighting in the scene shader where not already ported, caustics, cel shading, snow, underwater
  and pool-sea haze, detail textures, tile animation, animated/skinned materials, roof/sim lighting
  variants) and a physically based material layer (albedo, roughness, metallic, normal, emission,
  opacity, IOR, optional sidecar metadata keyed by material name) are M7's scope. The T17 specular
  path deliberately has no roughness blur or Fresnel yet — that is the natural first M7 upgrade.
  (First slice landed the same day: `docs/materials-m7.md` — metadata sidecar, albedo/metallic/
  emission in the scene shader, roughness/metallic/IOR-aware reflection G-buffer.)
- **M8 (T21) — temporal reconstruction / denoising.** Single-sample AO grain and reflection
  shimmer are expected until then; no spatial-only blur is added (path-tracing compatibility rules
  in `progress.md`).
- **M9 (T22) — indirect lighting / path tracing.** One shared ray path is already in place;
  diffuse bounces, NEE/MIS and emissive sampling are M9.
- **M10 (T23) — dynamic and animated geometry.** Skinned Sims, particles/film, doors/windows,
  dynamic lights and day/night updates, cutaway visibility.
- **M11 (T24) — optimization and hardening.** Full-size AO + reflections at 3440×1440-class
  resolutions is heavy on an the test GPU; one live neighborhood session hit a GPU TDR at 3422×1338
  with full-size AO (diagnosis and immediate fixes in `device-hang-t19.md`). Device-loss handling
  beyond the quiet bail-out, GPU timestamps, workload budgets and VRAM/descriptor budgets are M11.

## Accepted look differences / known limits (documented, not blockers for the close)

- Water reflections are ray-traced rather than SDL's mirrored render: ponds and sea reflect traced
  sky/trees/terrain; the pool's traced reflection keeps the warm colours of the courtyard surfaces
  where SDL's mirrored render plus pool tint reads cyan (mauve wavy bands in the pool). A tint
  adjustment of the water reflection is a candidate M7/M8 look polish, not an M6 defect.
- Pool-style sea (`skirtSea`) has no screen-space ripple blur of its mirror image and no caustics
  beyond the generic blended overlays.
- With `--sun-shadows` (Realistic) the ray scene is the sun-caster set: mirror glass and the
  imposters/roads stand-ins are not in it; reflections still run but lack them (Classic mode, the
  option the user prefers, has them).
- Terrain, roads, lot imposters and the water sheet are raster-only: the first three are opaque
  stand-ins in the GI ray scene (occluders/visible colour), none of them is a ray receiver.
- Effect playback (particles, street effects, plumbob effects) is not implemented in the native
  backend; moving cars themselves are ordinary env-cube draws and are drawn.
- Realistic-night moonlit water and pool caustics beyond the generic overlays are not ported.
