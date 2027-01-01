# M6 — Reflections and ambient occlusion in the native backend (first slice)

Branch `feature/native-dxr-renderer`, base commit `b62852c` (M5.8 follow-ups + wall-mask fix).
Status: **IMPLEMENTED — VERIFIED** for the scope below (lot `N001_Lot82`, menu/neighbourhood paths; see §7 for what was not exercised).

## 1. Scope of this slice

From the engineering prompt §9 (Milestone 6): add specular reflections for selected material categories, add optional ray-traced AO, classify surfaces as opaque / alpha-tested / blended / dielectric / emissive / unsupported-special-case, handle mirrors and water only after the general ray path is correct, avoid expensive any-hit behaviour on all geometry by default.

What this slice does:

- **Surface classification** over the scene's materials, logged once per scene upload (§2).
- **Ray-traced reflections** for the environment-cube reflective material category (the standard materials whose `envCube` reflection is on: plate-glass windows, chrome fixtures, gates, the pool ladder, …): one mirror ray per reflective pixel against the frame's TLAS, closest-hit shading of the hit surface, sky-cube miss. The reflection replaces the environment-cube sample `scene.frag.hlsl` adds, scaled by the same `envCube.rgb`.
- **Optional ray-traced ambient occlusion**: when `IRenderer::setAmbientOcclusion(strength) > 0` (the game's Ambient Occlusion option or `--ambient-occlusion`), 8 cosine-weighted hemisphere rays per pixel within 1 world unit, no any-hit shaders.
- **Geometry pre-pass** shared with the sun shadows: depth plus an `RGBA16_FLOAT` G-buffer (world normal xyz, env-cube reflection flag w), with the same wall-mask and alpha-cutout discards as the scene shader.
- **No any-hit shaders anywhere**: sun, reflections and AO all use closest-hit-only hit groups; reflections do a stackless retrace past transparent cut-outs/wall-mask holes (up to 8), AO rays treat any hit within the radius as blocking.

Not in this slice: mirror-plane reflections, water (pool/pond/sea) reflections, textured hit shading for reflections, temporal/spatial denoise, terrain/neighbourhood receivers, blended-list materials, skinning (M7–M11 and M5.7/M5.8 gaps).

## 2. Surface classification

`packScene` counts every `scene::Material` by category into `SceneState::SurfaceClasses`; `ensureSceneUploaded` logs one line per scene upload. Final upload of lot `N001_Lot82` (three uploads during the shot: 368, 392, 395 materials):

```
dxr: surface classes: 395 materials - opaque 228, alpha-tested 46, blended 121 (0 hair);
emissive 13, env-cube 41/43 (max coef 0.40), specular 129;
special: mirror 1, pool 1, pond 2, sea 0, wireframe 2
dxr: env-cube reflective instances: 66 (fenceMoroccanGate@(10.5,24.5,0.0), poolLadder@(39.5,25.5,0.0),
bathtubShowerColonial@(30.5,31.5,0.8), …)
```

| Category | How it is found | Raster pass | Ray passes (reflections / AO) | Documented behaviour / limits |
| --- | --- | --- | --- | --- |
| Opaque | `AlphaMode::Opaque` | scene PS, depth write | in G-buffer and TLAS; opaque occluder and reflection hit | — |
| Alpha-tested | `AlphaMode::Mask` (46 materials) | scene PS discards below `alphaReference`; pre-pass uses `dxr_gbuffer.frag` (cut-out discard) | reflection hit tests the cut-out texture × material colour alpha × vertex alpha against `alphaReference` and retraces past transparent texels (max 8); AO rays also retrace past transparent cut-out texels and wall-mask holes (follow-up, §8) | — |
| Blended / additive | other `AlphaMode`s (121 materials) | **not drawn** (M5.7 gap: `blended` list skipped, 956 draws in the lot shot) | not in G-buffer or TLAS; no reflections/AO | glass panes in the blended list still show the wall hole / room behind them |
| Layers (double-sided overlay) | `layers` list | drawn blended after opaque | not in pre-pass: AO and reflection read the underlying opaque pixel's normal | — |
| Emissive | `emissive[] > 0` (13 materials) | emissive added after the AO multiply, so emissive light is not darkened | reflection hits ignore emissive (flat material colour shading) | — |
| Env-cube reflective | `envCube >= 0`, `envCubeCoef > 0`, cube uploadable, not water/mirror (41 materials, max coef 0.40, 66 instances) | `envCube` uniform set by FramePlan; G-buffer w = 1; scene PS adds `reflectionColor.rgb × envCube.rgb` | one mirror ray per pixel; miss samples the sky cube; hit returns material colour × (ambient + sun × facing) | hit shading is flat (no hit texture/light map/shadow); coefficient matches the game's env-cube scale |
| Specular (non-env-cube) | `specPower > 0` with `specCoef > 0` (129 materials) | unchanged per-vertex specular | no ray tracing | not part of this slice ("selected material categories" = env-cube category) |
| Mirror | `Material::mirror` (1 material, `SimpleMirrorReflection`, 9 `mirror*` instances in the lot) | drawn black under its reflection (unlit, `gi.z` set) — the composite adds the ray-traced reflection at scale 1; with GI unavailable it falls back to the unlit flat grey | flagged reflective in the G-buffer (scale 1): one mirror ray per pixel (follow-up, §8) | single-bounce ray reflection with screen-space hit colour (no mirrored-view pass / mirrored camera); off-screen or occluded hits fall back to flat shading |
| Pool water | `Material::poolSurface` (1 material) | **skipped** by `skipped()` (M5.7 gap) | excluded from TLAS and AO/reflection geometry | no water surface, no pool reflections |
| Pond water | `Material::pondWater` (2 materials) | **skipped** | excluded | pond shows its bed |
| Sea | `Material::skirtSea` (0 in this lot) | **skipped** | excluded | — |
| Wireframe | `Material::wireframe` (2 materials) | drawn as solid geometry (no wireframe path) | omitted from sun casters (M5.8 filter); included in the GI instance list when it comes from the opaque list | not special-cased |

## 3. Changes

### Files

- `src/render/shaders/dxr_gbuffer.frag.hlsl` (new): geometry pre-pass PS (depth + G-buffer); discards wall-mask holes and alpha cut-outs exactly like the scene PS; writes `(normalize(vertexNormal), envCube.w)`.
- `src/render/shaders/dxr_gbuffer_solid.frag.hlsl` (new): the same without texture reads or discards, for materials with neither a wall mask nor an alpha cutoff (mirrors the SDL AO pass's solid/holes split). Output identical (same hash).
- `src/render/shaders/dxr_gi.hlsl` (new, `lib_6_3`): `RayGen` (depth → world; optional 8-ray cosine-weighted hemisphere AO with interleaved-gradient rotation; one mirror ray for flagged pixels with up to 8 stackless cut-out retraces), `Miss` (sky cube via `SampleLevel`), `GiHit` (wall-mask/cut-out opacity test like `dxr_sun.hlsl`; flat shading `materialColour × (ambient + sunColour × |N·sunDir|)`, normal via `ObjectToWorld3x4()`).
- `src/render/shaders/dxr_scene.frag.hlsl`: new `aoTexture` (t5) and `reflectionTexture` (t6); `envCube[4]` and `gi[4]` in the material cbuffer; `ao = pow(aoVis, gi.x)` (floor 0.05 when on) multiplies the diffuse light before specular/emissive (SDL applies its AO the same way, before emissive/specular/env cube); reflection is added scaled by `envCube.rgb` in the light-map, unlit and vertex-lit paths.
- `src/render/shaders/dxr_sun.hlsl`: draw table stride 4 → 5 float4 rows (new row `e` = material colour rgb, for the GI hit shader).
- `src/render/dxr/native_dxr_renderer.cpp/.hpp`:
  - `DxrMaterial` grew `wallMask[4]`, `envCube[4]`, `gi[4]` (208 → 240 bytes); `ShadowDraw` grew row `e` (64 → 80 bytes); new `GiConstants` (160 bytes = 40 root constants).
  - Scene root signature param 6: table `t5..t6` (AO, reflection SRVs at heap slots 15, 16); SRV slots 14–18 for the G-buffer, AO, reflection and their UAVs; dynamic per-draw base moved 16 → 24.
  - New PSOs `sceneGbuffer`, `sceneGbufferSolid` (root = scene root sig, 1 RTV `R16G16B16A16_FLOAT`, D32 depth); new GI pipeline `giRootSignature`/`giState`/`giShaderTable` (`RayGen@0`, `Miss@64`, `GiHitGroup@128`; payload 24 B, attribute 8 B, recursion 1).
  - `ensureGiTargets(w,h)`: screen-sized `gbufferTarget` (RGBA16F RTV), `giAo` (R8_UNORM UAV), `giRefl` (RGBA16F UAV), states tracked like `sunMask`.
  - `prepareSunShadows` → `prepareRayScene` (also allocates the GI targets best-effort; fills draw-table row `e`); `recordSunShadows` → `recordRayPasses` (shared pre-pass with per-material PSO pick, TLAS build when the draw signature changed, sun dispatch when `sunOn`, GI dispatch when `giOn`, SRV creation and transitions).
  - `recordFrame`: when sun shadows are off the ray instances are the opaque list's draws (minus skipped water), so reflections/AO run without `--sun-shadows`; material constants carry `envCube` and `gi` (AO strength, reflection valid flag); table 6 binds the AO/reflection pair (or the white stand-in); frame log lists `, ray-traced sun shadows`, `, ray-traced reflections`, `, ray-traced AO`; teardown summary `dxr: rays: N sun frames, M reflection/AO frames (K with AO), T TLAS builds of I instances, B BLAS built`.
  - `hasEnvCube(index)` now true for uploadable cubes (six equal square faces; `SceneState::envCubeValid`), so `FramePlan::uniformsFor` turns the per-draw env-cube colour and flag on; the cube image itself is still not uploaded (no `TextureCube` binding).
  - `NativeDxrRenderer::setAmbientOcclusion(float)` override stores the strength (`Impl::aoStrength`, clamped ≥ 0; 0 = off, the default).
  - Classification: `SceneState::SurfaceClasses` filled in `packScene`, logged in `ensureSceneUploaded` together with the env-cube instance list.
- `CMakeLists.txt`: `dxr_gbuffer.frag` and `dxr_gbuffer_solid.frag` added to the scene shader list; `dxr_gi.hlsl` compiled as `lib_6_3` to `dxr_gi.dxil` (like `dxr_sun.hlsl`).

### Bugs found and fixed during implementation

1. **GI never armed.** The gate checked `gbufferTarget`/`giRtvHeap` before `prepareRayScene` had created them, so the first frame saw them null and the `if (sunOn || giPossible)` never ran again. Fix: gate on pipeline/state only, check the targets after `prepareRayScene`.
2. **Reflections had no effect at first** (`4D148628…` unchanged): `hasEnvCube` returned false, so `FramePlan` never set `fu.envCube[3] = 1`; every G-buffer reflection flag was 0. Fix: `hasEnvCube` mirrors SDL's `uploadCube` validity rule.
3. **AO blackened whole walls** (`pow(…, 0.6)` at the 0.05 floor): the G-buffer flipped the normal on `!SV_IsFrontFace`, and the native PSO's front-face convention differs from SDL's for the scene's winding, so hemisphere rays pointed into the surface and self-hit. Fix: the G-buffer stores the drawn vertex normal unflipped and the ray generator turns it toward the camera (`n = -n` when `dot(n, eye − pos) < 0`), which is robust to winding and inward normals.
4. **Debug-layer warning 820** (`ClearRenderTargetView` on a resource created without a clear value): `gbufferTarget` is now created with a matching `D3D12_CLEAR_VALUE`.

## 4. Commands and results

All runs: `neots2.exe "<install>" "baseline-save\Neighborhoods\N001\Lots\N001_Lot82.package" --time 3 --seed 1 --renderer dxr --no-crash-dialog [options] --shot <png>`; artifacts in the project-level `artifacts/dxr-m6/`. (These are the first-slice hashes; the follow-up of §8 changes the default and AO images — its hashes are in §8.)

| Run | Options | SHA-256 | Notes |
| --- | --- | --- | --- |
| Pre-M6 baseline | (wall-mask fix, no GI) | `4D14862844B62E1505001E4A6140F73653C5A9DB373963CD003AD0B3FBAB6B28` | `lot_mask.png` |
| M6 default (reflections) | — | `AA637AE33C71D09384E826ADA55B39920D753F03EE86A41FE781D578580C2AC7` | `gi2_default.png`, rerun `gi2_default2.png`, `--gpu-debug` `final_default_dbg.png`: identical |
| M6 AO low | `--ambient-occlusion 0.6` | `AAB411A84D673A34A2730F147D3EFAAD93FEABF75C385630E138B7D76C1F076C` | `gi2_ao_0v6.png` |
| M6 AO medium | `--ambient-occlusion 1.4` | `10E1498EEFF12875157A26CECBC710D3719D5BE21D3F10936C1B94AD09AF02B4` | `gi2_ao_1v4.png`, `--gpu-debug` `final_ao14_dbg.png`: identical |
| M6 sun + reflections + AO | `--sun-shadows --ambient-occlusion 1.4 --gpu-debug` | `6072F272149965AD18C0FD49759C2F233551BC5DB3908CC869EDAC09A08D301C` | `gi2_sun_ao_debug.png` |
| SDL default regression | `--renderer sdlgpu` | `6269B6FBCB14F2D01E75E96A979AC84E4726807E00692CB674BEB8B98288ECD5` | unchanged (`6269b6fb…`) |

Log lines (default shot, `--gpu-debug`):

```
dxr: rays: 51 cut-out textures in a 512x512 array
dxr: rays: built 2055 BLAS (2055 total, 21.69 MB, 7.88 MB scratch) in 398.7 ms
dxr: native frame 1280x800: 3641 scene draws (956 blended skipped), 938000 triangles, 0 sprites, sky yes, terrain no, ray-traced reflections
dxr: rays: 0 sun frames, 1 reflection/AO frames (0 with AO), 1 TLAS builds of 3632 instances, 2055 BLAS built
dxr: 1 off-screen frames, 0 debug errors, 0 debug warnings
```

With `--sun-shadows` the ray instances are the 3760 sun casters (2096 BLAS, 16.28 MB, 151–480 ms depending on load); the frame log adds `, ray-traced sun shadows, ray-traced reflections, ray-traced AO`. Every `--gpu-debug` run above: **0 debug errors, 0 debug warnings, 0 bytes on stderr**.

## 5. Visual evidence (`artifacts/dxr-m6/`)

- **Reflections** — `refl_ab_arch.png`, `refl_ab_house.png`, `refl_ab_towerlow.png` (left: pre-M6, right: M6 default): the tower's arched window panes and other env-cube surfaces now pick up the reflected scene/sky; `refl_diff_x8.png` (difference ×8) shows where. Diff pre-M6 → M6: **802 changed pixels** (540 above 8/255, max 67/255), bbox (185,206)–(1033,724), clustered on the tower windows/glass and small metal/glass fixtures. The effect is subtle by design: the game's env-cube coefficients max out at 0.40 and the reflection is added on top of the existing lit surface exactly where `scene.frag.hlsl` adds its cube sample.
- **AO** — `gi2_ao_crop_tower.png` (default / 0.6 / 1.4): corners, wall bases, under the balcony and between objects darken progressively; no halo bands, no blackening of the art direction. Amplified difference `gi2_ao14_diff_x6.png` shows the darkening concentrated in creases, foliage and contact areas. Diff vs default: 0.6 → 196,598 px changed (82,309 > 24/255); 1.4 → 196,627 px changed (136,377 > 24/255), max 242. (AO is off by default in the CLI; `--ambient-occlusion` turns it on.)
- **Live menu path** — `live_menu_m6b.png` (window-only `grab_window.py` capture): menu → `--play 3 --lot 82` with `neots2Props.xml` setting `realisticShadows=true` and `ambientOcclusion=2` (medium, 1.4; file removed afterwards). Log: `dxr: rays: built 2094 BLAS … in 151.6 ms`, `dxr: rays: 90 cut-out textures`, live frames `native frame 1280x800: 1929 scene draws (396 blended skipped), 557104 triangles, 17 sprites, sky yes, terrain no, ray-traced sun shadows, ray-traced reflections, ray-traced AO`, then 11907-sprite UI frames with the same three passes. The capture shows the lot cutaway with the game's dialogs and HUD over the native scene. The same run also exercised the neighbourhood view (921 draws, terrain yes, reflections + AO).

## 6. Performance (1280x800 off-screen, `--bench 10`, the test GPU)

Measured as `gpu frame` averages; the machine's GPU throughput varied noticeably between runs this session (same configuration repeated within 4–15%), so ranges over repeated runs are given:

| Configuration | Average frame | Runs |
| --- | --- | --- |
| M5.7 baseline (no rays, recorded earlier) | 11.2–12.5 ms | M5.7/M5.8 logs |
| M5.8 sun shadows only (recorded earlier) | 17.09 ms | `docs/native-sun-shadows-m58.md` |
| M6 reflections (shared pre-pass + GI dispatch) | 18.3–22.0 ms | 5 runs |
| M6 reflections + AO 1.4 | 19.9–22.3 ms | 5 runs |
| M6 sun shadows + reflections | 23.1–26.1 ms | 3 runs |
| M6 sun shadows + reflections + AO 1.4 | 23.9–26.6 ms | 3 runs |

Cost drivers: the geometry pre-pass (opaque list drawn a second time into depth + G-buffer; the solid variant skips two texture samples for the ~most materials without holes — the measured difference was inside the run-to-run noise, output hash identical) and the full-screen GI dispatch. 8 AO rays/pixel add roughly 1–2 ms; the 56k cut-out retraces only occur for actual transparent hits. First frame builds 2055 BLASes (21.69 MB, 7.88 MB scratch) in 70–434 ms depending on GPU load; later frames reuse the cached TLAS (`1 TLAS builds of 3632 instances` for a whole static shot) and BLASes.

## 7. Limitations and things not verified

- **Reflection hit shading** (first slice: flat material colour × (ambient + sun × facing); **superseded by the screen-space hit colour of §8**): the flat shading remains the fallback when the hit pixel is off-screen, behind the camera, or occluded in the frame's depth. Sky misses sample the bound sky cube (or the ambient colour when no sky).
- **Reflective category only**: env-cube materials (41 materials / 66 instances in the lot). Non-env-cube specular materials (`specCoef`/`specPower`, 129 materials) keep their per-vertex raster specular only; no textured glossy reflections.
- **AO approximations**: 8 rays within 1.0 world unit, no denoise (interleaved-gradient-rotated samples read as fine grain at high strength; temporal/spatial denoising is deferred to M8 per playtest feedback — see §9), no distance falloff beyond the hard radius, cut-out texels and wall-mask holes let AO rays through (follow-up, §8; retraces capped at 8), AO is applied to the diffuse light only (not to unlit surfaces, specular, emissive or reflections). Strength mapping `pow(visibility, strength)` with a 0.05 floor; the three game levels (0.6 / 1.4 / 2.0) darken progressively. The Half Size AO option is honoured since §9 (full size otherwise).
- **Special surfaces**: pool/pond/sea water is still skipped (not drawn, not a receiver and not in the TLAS); the blended list is still skipped (glass panes, 956 draws); wireframe materials render solid; terrain and neighbourhood ground are not ray receivers/occluders in the lot path (the GI instance list comes from the opaque list or sun casters, not the painted terrain); skinned meshes/Sims are absent (`skinReady` false). Mirrors are ray-reflected as of the §8 follow-up (single bounce, screen-space hit colour).
- **Layers** (`layers` list) are not in the pre-pass, so an over-surface reads the opaque pixel's normal and AO value.
- **TLAS caching**: keyed by the draw list signature; with sun shadows off the ray instances are the opaque list's draws, so camera culling changes rebuild the TLAS (and when the draw list is re-ordered, its 2055-primitive BLAS cache is still per primitive and reused; new primitives build on demand). `ensureShadowUpload` grows the instance/draw tables on demand; a reallocation invalidates the cached TLAS.
- **Not verified**: live AO quality on moving characters (Sims are not drawn natively yet), night/twilight lighting states, neighbourhood-shot determinism with GI, device-removal/teardown of the new targets (the teardown summary prints, but removal was not injected), multi-scene sessions beyond the menu run above, SDL/GL2 builds beyond the unchanged SDL default shot, and reflection/AO behaviour on other lots with different reflective material sets.

## 8. Follow-up completed (same milestone): screen-space reflection colours, mirrors, AO through cut-outs

Done after the first slice to close the cheapest limits of §7.

### Changes

- **Two dispatches instead of one.** `recordRayPasses` became `recordPreSceneRays` (geometry pre-pass + TLAS build + sun dispatch + AO dispatch only when `setAmbientOcclusion > 0`, otherwise no GI dispatch at all before the scene) and `recordReflectionPass` (after the opaque, terrain and layer lists are drawn, before the UI sprites). `recordFrame` takes the colour target resource; `present`/`renderOffscreen` pass the back-buffer/off-screen target.
- **Colour copy + composite pass.** `ensureGiTargets` also makes `colourCopy` (kFormat, screen-sized) and a second G-buffer target `gbufferTarget2`; `recordReflectionPass` copies the rendered frame into `colourCopy` (`CopyResource`, RENDER_TARGET → COPY_SOURCE → RENDER_TARGET), gives the reflection rays the copy as `t8` and the view-projection, and after the dispatch draws `dxr_composite.vert/frag.hlsl` full-screen with additive blending (ONE/ONE, alpha ZERO/ONE, no depth, `dxr_composite` root signature with one table of `t0..t2` = G-buffer, G-buffer scale, reflection). The scene shader no longer adds the reflection: it only applies AO, and draws mirror glass black (`gi.z > 0.5`), so the composite fills mirrors with reflection alone and adds env-cube reflections on top of the lit colour.
- **G-buffer second target.** `dxr_gbuffer.frag` and `dxr_gbuffer_solid.frag` write two targets: `(normal.xyz, reflect flag)` and `(reflection colour scale rgb)` — the material's `envCube.rgb` for an env-cube material, white for a mirror; mirror flag comes from `DxrMaterial.gi[2]`, set in `writeList` when `giOn` and `d.material->mirror`.
- **Screen-space hit colour.** In `dxr_gi.hlsl` the reflection hit's world position (`origin + dir * RayTCurrent()`) is projected with `viewProjection`; if it lies on-screen and the frame's depth at that pixel is not nearer than the hit (`sceneDepth <= hitDepth + 0.002`, reversed-Z), the reflection colour is `ColourTexture.Load(px).rgb`; otherwise the old flat shading (`material colour × (ambient + sun × facing)`) is used. Misses still sample the sky cube.
- **AO through cut-outs.** The AO hemisphere loop now retraces past hits whose closest-hit test says transparent (cut-out texels and wall-mask holes), capped at `kGiMaxRetrace` (8) per sample, instead of treating any hit as blocking.
- **GI constants as a root CBV.** The 240-byte `GiConstants` (now includes `viewProjection[16]` and `screen[4]`) would have made the GI root signature 75 of D3D12's 64 root-signature units; it moved to a root CBV (`cbuffer Gi : register(b1, space0)`) fed by two mapped 256-byte upload buffers (`giAoConstants`, `giReflConstants`), one per dispatch.
- **Mirror instances in the log.** `dxr: env-cube reflective instances` now also lists `mirror:` instances (9 in the lot: `mirrorMoroccan` ×7, `mirrorCentralAsian`, `MirrorFloorModerate`) and the scene bounds.

### Verification (artifacts in `artifacts/dxr-m6/`)

| Run | Options | SHA-256 |
| --- | --- | --- |
| Default (reflections) | — | `907999575F2719D8232D6DD1F125176BCCE8FF80A9716CE611F1E1DDCC933C84` (`gi3_default.png`) |
| Default under debug layer | `--gpu-debug` | identical hash (`gi3_default_dbg.png`), 0 debug errors, 0 debug warnings, 0 stderr bytes |
| AO medium | `--ambient-occlusion 1.4 --gpu-debug` | `427A49E615765CF81D170D722D5A27726EF6F090F7C4535D4442248D2F8A5134` (`gi3_ao14_dbg.png`), 0 debug errors/warnings |
| Sun + reflections + AO | `--sun-shadows --ambient-occlusion 1.4 --gpu-debug` | `FB699354CF6076329FC51A62C5ED3CD00004B6C77E97BF4D119A91595D784245` (`gi3_sun_ao_dbg.png`), 0 debug errors/warnings |
| SDL default regression | `--renderer sdlgpu` | `6269B6FBCB14F2D01E75E96A979AC84E4726807E00692CB674BEB8B98288ECD5` (unchanged) |
| Live menu lot path | `--menu … --play 3 --lot 82` | frames log `ray-traced reflections`; capture `live_menu_m6c.png`; 1166 BLAS (14.71 MB) in 22.4 ms after cuts; stderr only the game's usual slow-frame/effects warnings |

- **Reflection colour changes the image**: `gi3_default.png` vs the flat-shading build (`gi2_default.png`): 752 pixels changed (34 > 24/255, max 59); vs pre-M6 (`lot_mask.png`): 801 changed (199 > 24/255, max 66), bbox (185,206)–(1033,724) — the same reflective window/glass/fixture clusters as before; `gi3_ab_arch.png` shows the tower's arched window before/after.
- **Mirrors**: in the interior probe `probe_mu3.png` (cutaway level 2, camera near the ground-floor bathroom) the `mirrorMoroccan` glass above the sink reads RGB ≈ (28,7,5) — a dark scene colour — where the unlit material would have drawn `kMirrorOffGrey` 0.6 (≈153); the mirror pixel is black under the composite and filled with its ray-traced reflection. No dedicated pass framed a mirror in the default lot shot; the mirror behaviour is verified by that probe and the pixel values only.
- **AO through cut-outs**: `gi3_ao_crop_tower.png` (new default / new AO 1.4 / first-slice AO 1.4): same look on walls and corners; foliage/fences/lattice areas lose the slight over-darkening. AO 1.4 vs new default: 186,725 pixels changed (119,187 > 24/255, max 242; first slice: 196,627); first-slice AO 1.4 vs new AO 1.4: 59,437 pixels changed.
- **Performance** (`--bench 10`, 1280x800, the test GPU, same machine variance as §6): reflections 18.3–20.3 ms; reflections + AO 22.4 ms with one 34.9 ms outlier run; sun + reflections 24.4–30.1 ms (earlier 23.1–26.1); sun + reflections + AO one run 34.7 ms (outlier; earlier runs 23.9–26.6). The AO-only dispatch is skipped when AO is off; the reflection dispatch and composite always run when GI is on.

### Limits after the follow-up

- Reflection hit colour is **screen-space**: a hit that is off-screen, behind the camera, occluded in the depth buffer (or on the blended list / water / terrain, which are not drawn or not in the TLAS) falls back to the flat material-colour shading; a reflection of something that was never drawn this frame shows flat colour. There is one bounce only.
- Mirrors are single-bounce ray reflections with the same screen-space limits; there is still no mirrored-view render target, no recursive mirror, and the mirror does not appear in reflections (mirror surfaces are in the TLAS as their black raster material, so a reflection hitting a mirror sees black).
- AO still has no denoise (deferred to M8, §9) and its cut-out retrace is capped at 8 transparent hits per ray. Half-size AO is honoured since §9.
- Water (pond/pool/sea, skipped), blended list (skipped), non-env-cube specular materials (raster specular only), terrain in the TLAS, and layers in the pre-pass are unchanged from §7.

## 9. Half-size AO option (playtest follow-up; denoise deferred to M8)

After the first fullscreen playtest (3440×1440) the AO half-size option was implemented and the grain decision settled:

- **Half Size honoured.** `NativeDxrRenderer::setAmbientOcclusionHalfSize(bool)` is overridden; `ensureGiTargets(w, h, half)` creates the AO buffer at `ceil(w/2) × ceil(h/2)` when half is on (and remakes the GI targets when the option changes). The AO dispatch runs at the AO buffer's size; `dxr_gi.hlsl` maps each AO pixel to the top-left full-resolution texel of its block (`extra.z` = downscale 1 or 2, `screen.xy` = full target size) for depth/G-buffer reads and world reconstruction. `dxr_scene.frag` point-loads the AO buffer at full size and bilinearly upsamples it (`SampleLevel` with the clamped sampler `s1`) at half size; `DxrMaterial` grew `aoInfo[4]` (1/full size xy, half flag z) to 256 bytes.
- **Playtest semantics.** The CLI (`--ambient-occlusion`) passes half size unless `--full-size-occlusion` is given (the app's existing behaviour, same as SDL); the live game passes the saved "AO Quality" option (default Full Size).
- **Grain/denoise left to M8.** A spatial bilateral AO filter was prototyped and dropped by decision: a spatial-only blur is a dead end for the path-tracing trajectory — grain should be solved by M8's temporal accumulation and denoiser (with motion/history and guide buffers that also serve reflections and later path-traced lighting). The task list moved AO/reflection denoising into M8 (T21).
- **Verification.** Default shot unchanged `907999575F2719D8…`; AO 1.4 full size `427A49E615765CF8…` (identical to the pre-change full-size image); AO 1.4 half size `BF0ABFF333014CD9…` (`--gpu-debug`: 0 errors, 0 warnings, 0 stderr); AO 2.0 half size `1CF2F395D76BFDC5…`; sun + reflections + half-size AO `--gpu-debug` 0 errors/warnings/0 stderr; `t13c_ao_crop_base_full_half.png` (default / AO 1.4 full / AO 1.4 half) shows the half-size result matching full size at corners and silhouettes, with the bilinear upsample slightly softening the grain at top strength. At 1280×800 the `--bench 10` difference between full and half is inside the run-to-run noise (AO dispatch is a small part of the frame there); the 4× fewer AO rays matter at 3440×1440 and above.

## 10. Blended list drawn (T15, playtest follow-up)

The `blended` list was the biggest remaining raster gap (956 draws skipped in the lot shot; glass panes, decals, additive overlays, water). First slice now lands it without touching the water shaders (which live in the same list and stay skipped for T14):

- **Blend kinds.** The scene PSOs went from 2 to 6 blend kinds per two-sided flag, matching the SDL renderer's scene blend states: 0 opaque; 1 alpha blend (SRC_ALPHA / 1-SRC_ALPHA, alpha 1 / 1-SRC_ALPHA); 2 `AlphaMode::Add` (SRC_ALPHA / ONE, alpha 0 / 1); 3 `Sum` (ONE / ONE, alpha 0 / 1); 4 `Brighten` (ONE / SRC_ALPHA, alpha 0 / 1); 5 alpha blend writing depth (`blendedHair` / `blendWritesDepth`). Kinds 1–4 keep the depth test and not the write.
- **Drawing.** `writeList(blended)` and `drawList(blended, -1)` run after the layers list and before the reflection pass, so the colour copy taken for screen-space reflection colours includes the blended surfaces and reflections see them; the composite and UI sprites still come after. `drawList` picks the blend kind per material (`blendKind`). Water materials (`pondWater` / `poolSurface` / `skirtSea`) are still skipped by `skipped()` — 2 draws in the lot shot (`2 blended skipped` in the frame log), the opaque/layers/ray/TLAS paths are unchanged (blended surfaces are not ray occluders or receivers).
- **Not ported for blended draws**: special depth rules (`depthTestOff`, `overSurface` bias, wireframe fill, cel outlines, flat `Layer` mode uses alpha blend), and blended surfaces are not in the G-buffer pre-pass, so an env-cube reflection on a blended draw reads the opaque pixel's normal/flag.
- **Verification.** Default shot `6DBAEE41FF74CE9C1D441655F84D37F00E316044186673A0A4DA5E0FA2622F9E` (deterministic, identical under `--gpu-debug`: 0 debug errors, 0 warnings, 0 stderr bytes), frame log `4595 scene draws (2 blended skipped), 959701 triangles` (was 3641). 29,745 pixels changed vs the previous shot; mean abs diff to the SDL default shot improved 7.49 → 7.37 / 255 (12.96 % → 12.58 % of pixels over 24). Sun + reflections + full-size AO + blended under `--gpu-debug`: 0 errors/warnings, `950EAB58BE8A4689…`. `t15_ab_sdl_prev_now.png` / `t15_pool_ab.png`: glass, decals and the pool overlay now draw; the pool surface itself still awaits the water shader (T14).

## 11. Next

- M6 follow-up candidates still open: water surfaces via the ray path (T14: pond and pool done in §12, sea left), neighborhood roads/imposters/cars/sea (T19), terrain in the ray instance set (T16), non-env-cube specular reflections (T17), multi-bounce / mirrors in reflections (T18).
- Denoising (AO/reflection grain) and temporal reconstruction are in M8 (T21); the prompt's M7 (PBR/material layer) onward follows.

## 12. Water surfaces on the ray path (T14)

Pond and pool water (`pondWater`, `poolSurface` materials — 2 draws in lot N001_Lot82, 1 pond + 1 pool) now draw natively instead of being skipped in the blended list. The sea (`skirtSea`, 0 draws in this lot) stays skipped until its pass.

- **Split into base + reflection, one shared ray path.** `dxr_water.frag.hlsl` (base colour, scene vertex shader and root signature) draws the non-reflected part of the water in the blended pass; `dxr_water_gbuffer.frag.hlsl` (drawn right after the opaque geometry pre-pass in `recordPreSceneRays`, two G-buffer targets, depth test against the opaque depth, no depth write, no blend) writes the water's world normal and the reflection's colour scale + reflect flag into the shared G-buffer. The existing `dxr_gi.hlsl` reflection dispatch traces one mirror ray per water pixel through the same TLAS, closest-hit opacity test, screen-space colour copy and sky-cube miss as env-cube materials and mirrors, and `dxr_composite.frag` adds that reflection scaled by the water's own weight. No mirrored render target, no water-specific ray path.
- **Pond** (premultiplied `ONE / 1-SRC_ALPHA`): the two sliding ripple images multiplied at 0.3, the frozen-pond ice variant (two ice pictures at 5 and 17 tiles, 0.95, no reflection), see-through by the vertex alpha; the ray-traced reflection replaces the sky-cube reflection times the texture light (`scale = (1 - 0.3) · vertex alpha · textureLight`). Flat up normal; reflection ray origin at the water surface.
- **Pool** (`SRC_ALPHA / 1-SRC_ALPHA`): waves and four scrolling bump samples give the reflected normal (perturbed by the ripple xy), the view-angle alpha (`0.2 + 0.8·facing⁵`, lerped to 1 by murk), the tint `rgb·(1−murk) + 2·tint·murk` plus the per-pixel sun highlight; reflection scale `alpha · (1−murk)`. Both water base pipelines write depth (the SDL pool pipeline does not) so that the reflection pass reconstructs the water surface's world position from the depth buffer; at the pool floor's depth the mirror ray origin would sit under the water.
- **Constants.** `DxrMaterial` grew from 256 to 384 bytes (draw stride 1280 → 1536): `waterMode` (pond/pool, ice, water flag), `waterLight`, `waterMoon`, `waterView` (eye, lot seconds), `waterModel[4][4]`. Filled in `writeList` from the shared `FramePlan::pondUniformsFor` / `poolUniformsFor`; the pool's tint and murk are the raw material colour (not the texture-lit fragment colour). Water draws bind their ripples/bump map as `t0`/`t2` with the repeat sampler pair.
- **Not ported for water:** pool caustics and the pool shadow lighting (the SDL pool floor is much brighter than the DXR one, so the pool reads darker), realistic-night moonlit colouring (`moonlight.w` ignored), pond ripple distortion of the reflection (flat normal, as SDL's pond cube sampling), the sea, and water in lot pictures. Water is not in the ray TLAS (a reflection ray passes through water rather than refracting), and the composite adds a water reflection over any blended surface drawn in front of the water (same limit as mirror/env-cube reflections).

### Verification (artifacts in `artifacts/dxr-m6/`)

| Run | Options | SHA-256 |
| --- | --- | --- |
| Default (reflections + blended + water) | — | `AEF4FBCD824C28FB7EC4E31453E034049EE33765F3C6C828DD62EFB2216618EB` (`t14_default.png`), identical under `--gpu-debug` (`t14_default_dbg.png`) |
| Sun + reflections + full AO + water | `--sun-shadows --ambient-occlusion 1.4 --full-size-occlusion --gpu-debug` | `9FCC78195AA7F7D64C5BA79F9DB6C1A44BC76DF68BA89784E37E3BDF21527B05` (`t14_sun_ao_dbg.png`), 0 debug errors, 0 warnings, 0 stderr |
| SDL default regression | `--renderer sdlgpu` | `6269B6FBCB14F2D01E75E96A979AC84E4726807E00692CB674BEB8B98288ECD5` (unchanged) |

- Frame log: `4597 scene draws (0 blended skipped, 2 water draws: 1 pond, 1 pool), 962321 triangles` (4595 draws before), `ray-traced reflections`; `--gpu-debug`: 0 debug errors, 0 warnings, 0 stderr bytes. Two default runs gave the same hash.
- `t14_zoom_pond_refl.png` (DXR | SDL): the pond reflects the bridge, iron gate, palm and tower with the ripple pattern, where SDL's env-cube pond is a flat blue with a sky gradient. `t14_zoom_pool.png`: the pool water reflects the building's roof and walls over the pool floor; SDL's pool is brighter because its caustics-lit floor shows through the clear water (caustics not ported).
- Pixel samples: pond interior (95,105,171) DXR vs (74,86,137) SDL — same hue family, brighter because the ray-traced sky+scene replaces the darker env cube; pool (23,81,112) vs (31,136,166).
- Performance: no new ray dispatch (water pixels reuse the reflection dispatch; the pass adds 2 blended draws and 2 small G-buffer draws).
