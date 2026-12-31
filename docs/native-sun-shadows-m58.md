# M5.8 — Ray-traced sun shadows inside the native backend (first slice)

Status: **VERIFIED** for the scope below — in the lighting state where the SDL GPU renderer draws its sun map from the sun's view (`Shadows::sunLight`: `--sun-shadows` on the lot, "Sun Shadows at Realistic" in the game's graphics options), the native Direct3D 12 backend now casts the sun's shadows with hardware ray tracing instead: per-primitive BLASes for the sun casters cached per scene, a per-frame TLAS of the casters, a depth pre-pass with alpha-cutout discard, a DXR 1.0 ray-dispatch pass that traces one sun visibility ray per pixel (closest-hit only with stackless cut-out retrace), and the scene pixel shader removing the sun's share where the rays are blocked. Without `Shadows::sunLight` (the default lighting state) nothing changes — the M5.7 image is byte-identical. Hard 1-sample shadows only; soft sun-disc shadows, the live menu path, non-lot terrain, lamps and Sim/object projected shadows are not in this slice (listed in §8).

Branch: `feature/native-dxr-renderer` (local only). Parent commit `39ada94` (M5.7), base upstream `1b67a931`.
Machine and toolchain as in `docs/native-backend-m55.md` (RTX 2070, driver 32.0.16.1062, MSVC 14.44, `NEOTS2_DXR=ON`).
Artifacts: project-level `artifacts/dxr-m58/` (outside the repo).

## 1. Scope of this slice

1. **Caster BLASes.** On the first frame that needs sun shadows, every primitive used by `FramePlan::sunCasters` gets one single-geometry BLAS (indexed triangles from the scene's native vertex/index buffers, `R32_UINT` / 32-bit float positions, stride 68, `OPAQUE` geometry flag), built in one batch on a dedicated command allocator/list, cached in the scene state (`SceneState::blas` keyed by primitive; freed with the scene). Result buffers are created in the `RAYTRACING_ACCELERATION_STRUCTURE` state with `ALLOW_UNORDERED_ACCESS`, scratch in `COMMON`, UAV barriers after the builds (the pattern verified in M4/M5).
2. **Per-frame TLAS.** `D3D12_RAYTRACING_INSTANCE_DESC` and a `ShadowDraw` table (4 float4 rows per caster: vertex/index offsets, uv tile, alpha reference & colour alpha, cut-out and wall-mask slice, flags, turning uv) are written into mapped upload buffers; the TLAS (PREFER_FAST_TRACE, triangle cull disabled) is rebuilt in each shadow frame's command list from the caster draws, with a UAV barrier before the dispatch.
3. **Cut-out textures.** Every masked material's base texture (`AlphaMode::Mask`) and every wall-mask image (`Material::mask`) is packed at first use into one `Texture2DArray` (RGBA8, nearest-resampled to a common square side ≤ 512; 50 slices at 512×512 for the lot), so the hit shader can test cut-out alpha and wall-mask holes for any caster.
4. **Depth pre-pass.** The opaque list is drawn into the frame's depth buffer with `dxr_depth.frag` (the scene vertex shader; the pixel shader only discards alpha-tested texels, so cut-out foliage does not hide what stands behind it) and the same per-draw constants/descriptors as the main pass. The depth resource is then read by the ray generator as `R32_FLOAT` (`NON_PIXEL_SHADER_RESOURCE`), and returned to `DEPTH_WRITE` for the scene pass.
5. **Ray generation (`dxr_sun.hlsl`, lib_6_3).** For every pixel with depth > 0: reconstruct the world position from the reversed-Z depth and the inverse view-projection, offset the origin toward the sun by `max(4 × SunView::texel, 0.01)` world units, and trace a shadow ray (instance mask 0x01, hit group `SunHitGroup`). The closest-hit shader returns the hit distance and whether the surface is opaque:
   - opaque material (`cut.x == 0`) → blocks the sun;
   - masked material → sample the cut-out slice with the `SunCasterUniforms` uv tile/turn/offset and compare `material colour alpha × vertex alpha × texel alpha ≥ alphaReference` (as `sun_caster.frag.hlsl` does);
   - wall mask → `maskTexture` alpha ≥ 0.5 or the ray passes through the hole;
   - a non-blocking hit is retraced from `hitT + 1e-3`, up to 8 times (closest-hit only — any-hit shaders have no effect on this runtime/driver, `docs/hard-shadows-m5.md` §9).
   The result is written to a screen-sized `R8_UNORM` mask (`SunMask[pixel]` = 1 lit, 0 shadowed; the shader already supports N golden-angle sun-disc samples via `params`, this slice dispatches N = 1).
6. **Shading.** `dxr_scene.frag.hlsl` reads the mask (`sunMaskTexture.Load`, SRV table 4 of the scene root signature) and applies it exactly as `scene.frag.hlsl` applies the SDL sun map's `sunSeen`:
   - light-map path (floors, walls, terrain multiply): `held = map.a` (or `map.a² × facing` for a neighbour's ground), `missing = max(facing − held, 0)`; `lit = max(map.rgb − sunSplit.rgb × (held × (1 − vis) − missing × vis), 0)` — the authored sun term is replaced by what the rays see, not added on top;
   - vertex-lit objects: `light.rgb = max(light.rgb − sunShare.rgb × (1 − vis), 0)` using `sunShareLight()` from the game's `object_light.hlsli` (the VS now outputs it); per-pixel normal-mapped lights scale the sun's term (`pixelLightColors[k].w > 0.5`) by the visibility; specular is scaled by `lerp(vis, 1, sunShare.w)`; the "thing in a room" case adds `sunSplit × facing × vis`.
   `FramePlan::uniformsFor` fills `sunSplit`/`sunShare`/sun flags from `shadows_.sunLight` because the renderer sets `sunSeen_ = true` for the frame, the same switch the SDL renderer sets when its sun map is drawn.
7. **How the state reaches the renderer.** The app only handed `setShadows()` to renderers with `capabilities().projectedShadows` (Sims' projected shadows), which `NativeDxrRenderer` reports false. A narrow capability `sunShadows` (default false; SDL GPU/GL2 unchanged) is added: `app/lot_view.hpp`'s `animateActors` now calls `setShadows` when `projectedShadows || sunShadows`, and the live graphics options pass "Sun Shadows at Realistic" through when either is set. The native backend reports `sunShadows = true`; its `projectedShadows` stays false, so `FramePlan::collectDraws`' shadow-group selection — and therefore the default image — is unchanged.

## 2. Changes

| File | Change |
| --- | --- |
| `src/render/shaders/dxr_sun.hlsl` (new, 139 lines) | lib_6_3 ray-tracing library: `RayGen` (depth → world → sun ray, stackless retrace), `Miss`, `ShadowHit` (uv fetch from MeshPack vertices, uv tile/turn, cut-out and wall-mask alpha tests) |
| `src/render/shaders/dxr_depth.frag.hlsl` (new, 41 lines) | ps_6_0 depth pre-pass pixel shader: alpha-cutout discard only |
| `src/render/shaders/dxr_scene.vert.hlsl` (86 lines) | outputs `sunShare` (`sunShareLight` + specular's lamp share) |
| `src/render/shaders/dxr_scene.frag.hlsl` (153 lines) | reads `sunMaskTexture` (t3); `DxrMaterial` gains `sunSplit`/`sunWorld`; sun visibility applied in the light-map, vertex-lit (incl. per-pixel lights) and specular paths |
| `src/render/dxr/native_dxr_renderer.cpp` (3266 lines) | `ShadowDraw`/`SunConstants`; `SceneState::blas`, `blasBytes`, `blasBuilt`, `cutoutImages`; `Impl` sun members; `createSunPipeline` (root signature with two static samplers and descriptor tables, state object, shader table); `ensureSunMask`, `ensureCutoutArray`, `ensureShadowUpload`, `buildBlas`, `prepareSunShadows`, `recordSunShadows`; `uploadTextures` can run on another allocator/list (used for the cut-out array while the frame list is open); scene PSO set gains `sceneDepthOnly` and the scene root signature a fifth parameter (sun mask table); `recordFrame` restructured to write all draw constants first, then pre-pass → TLAS → dispatch → scene pass; frame log says `ray-traced sun shadows`; teardown releases the new resources |
| `src/render/irenderer.hpp` | `Capabilities::sunShadows` (default false) |
| `app/lot_view.hpp` | `setShadows` sent when `projectedShadows || sunShadows` |
| `app/game_graphics.cpp` | Sun Shadows at Realistic accepted when `projectedShadows || sunShadows` |
| `CMakeLists.txt` | under `NEOTS2_DXR`: compiles `dxr_depth.frag` (ps_6_0) and `dxr_sun.hlsl` (lib_6_3 → `dxr_sun.dxil`) |
| `docs/progress.md`, `docs/renderer-interface-coverage.md` | M5.8 row + statuses |

## 3. Commands and results

Same install/save/lot as M5.7 (`G:\SteamLibrary\steamapps\common\The Sims 2 Legacy Collection`, isolated `baseline-save\`, lot `N001_Lot82`); all runs with `--no-crash-dialog`; logs in `artifacts/dxr-m58/`.

| # | What | Command (abridged) | Result |
| --- | --- | --- | --- |
| 1 | Default lot shot (no sun shadows) | `neots2.exe "<install>" <lot> --time 3 --seed 1 --renderer dxr --shot artifacts\dxr-m58\lot_nosun.png` | exit 0 in 8.1 s; PNG SHA-256 `1f4140cc1d4146f4…` — **identical to the M5.7 shot**, 0 debug errors/warnings, stderr 0 B |
| 2 | Lot shot with ray-traced sun shadows | same + `--sun-shadows`, target `lot_sun.png` | exit 0 in 9.1 s; `dxr: sun shadows: 50 cut-out textures in a 512x512 array`; `built 2096 caster BLAS (2096 total, 16.28 MB, 6.29 MB scratch) in 959.7 ms`; `native frame 1280x800: 3641 scene draws (956 blended skipped), 938000 triangles, 0 sprites, sky yes, terrain no, ray-traced sun shadows`; `1 off-screen frames, 0 debug errors, 0 debug warnings`; stderr 0 B; PNG hash `e434b390bd07f64f…` |
| 3 | Same + `--gpu-debug` (debug layer + GBV) | same + `--gpu-debug`, target `lot_sun_dbg.png` | exit 0 in 38.2 s; **0 stderr lines**, `0 debug errors, 0 debug warnings` (only the informational GBV start-up message); PNG hash identical to #2 (`e434b390…`) |
| 4 | Determinism | SHA-256 of #2, #3, #5 | all identical: `e434b390bd07f64f43497add…` |
| 5 | Bench, shadows on | same + `--bench 5`, target `lot_sun_bench.png` | exit 0; `5 frames timed: gpu frame: 5 calls, 16.221 ms on average, 16.666 ms longest` (1280x800 off-screen incl. target/readback + shadows); PNG hash identical to #2 |
| 6 | Bench, shadows off (same build) | `--bench 5` without `--sun-shadows`, target `lot_nosun_bench.png` | exit 0; `5 frames timed: gpu frame: 5 calls, 12.493 ms on average, 13.022 ms longest` (M5.7 was 11.21 ms in an earlier session; ~1 ms run-to-run/box variance) |
| 7 | SDL GPU baseline with sun shadows | `--renderer sdlgpu --sun-shadows --shot sdl_sun.png` | exit 0; PNG `17175ed1950b25ec…` (different from SDL default `6269b6fb…` — SDL's own sun map / sun-apart light maps are active) |
| 8 | SDL GPU default lot (regression) | `--renderer sdlgpu --shot lot_sdl.png` | exit 0; hash `6269b6fbcb14f2d0…` — identical to M5.6/M5.7 baseline |
| 9 | Menu / neighbourhood regression | `--menu … --shot` and `--play 1 --shot` with `--renderer dxr` | exit 0; menu: 367 sprites, 0 scene draws; neighbourhood: 1694 draws, 61 sprites, terrain yes; unchanged from M5.7 |
| 10 | Live lot with `--sun-shadows` (window-only capture, `WM_CLOSE`) | `neots2.exe "<install>" <lot> --seed 1 --renderer dxr --sun-shadows` | exit 0 on `WM_CLOSE`; `413 frames presented in 3.81 s (9.2 ms average)`, 0 debug errors/warnings; **no sun pass ran** (`native frame …` without the suffix, no BLAS build) — the direct-lot live loop never calls `setSunCasters`, so `FramePlan::sunCasters` is empty (the app does not wire casters there for SDL either). Capture `live_sun.png` is the M5.7 look |

## 4. Visual evidence

| Pair (1280x800, same camera/seed) | Mean abs diff | Pixels differing by >24 |
| --- | --- | --- |
| native default (`lot_nosun.png`) vs native sun (`lot_sun.png`) | 3.13 / 255 | 5.5 % |
| native sun (`lot_sun.png`) vs SDL GPU sun (`sdl_sun.png`) | 7.43 / 255 | 12.9 % |
| native sun (`lot_sun.png`) vs SDL GPU default (`lot_sdl.png`) | 9.12 / 255 | 16.0 % |
| native default (`lot_nosun.png`) vs SDL GPU default (`lot_sdl.png`) | 7.69 / 255 | 13.1 % (the M5.7 baseline difference) |

Images: `sun_ab_sdl.png` (native sun left, SDL sun right), `sun_vs_nosun.png` (native sun left, native default right), `lot_sun_half.png`, and three-way zooms `tri_road.png`, `tri_court.png`, `tri_backyard.png` (native sun | SDL sun | native default).

- **Palm shadow on the road (`tri_road.png`).** The native sun image shows the palm's frond-shaped shadow falling across the road and the picket fence — the same shape, direction and position as the SDL sun-map shadow in the middle panel, including the gaps between fronds (the alpha-cut-out retrace works on the ray path). The default native panel has no such shadow.
- **Bridge and pond bed (`tri_court.png`).** The bridge and its railings cast their shadow onto the pond bed and bank in both the native and SDL sun images; the default native panel does not. The pond still shows the bed rather than water (blended/water pass not ported, M5.7 limitation).
- **House, roofs, courtyard (`sun_ab_sdl.png`).** Shadowed sides of towers, chimney and awning, and the shadow of the roof overhang on walls, line up with the SDL sun map; the remaining differences are the known M5.7 gaps (pond/pool water, reflections/AO, glass) plus shadow edge softness: the native edge is a hard 1-sample edge where SDL's 4096² sun map is filtered over 4 texels.
- The shadowed regions are darker than the default native image by the sun's share only (the authored sun term in light maps is removed where rays are blocked, added back where the map had it dark but the rays see the sun), not a blanket multiply.

## 5. Issues found and fixed during implementation

1. **No `setShadows` data.** The app gates `setShadows` on `capabilities().projectedShadows`; the native backend reports it false, so `shadows_.sunLight` / `toSun` / `sunCasters_` never arrived (`sunLight=0`). Reporting `projectedShadows = true` would also flip `FramePlan::collectDraws`' shadow-group selection and change the default image. Fixed with the narrow `sunShadows` capability and the two app-side gates (§1 item 7).
2. **State object rejected (`E_INVALIDARG`, later clear via `--gpu-debug`).** `RWTexture2D<unorm float>` cannot be bound as a root UAV descriptor ("SRV or UAV root descriptors can only be Raw or Structured buffers", debug layer #1194). The mask UAV is now a descriptor-table entry in the shader-visible heap (slot 13), its SRV at slot 12.
3. **Cut-out array upload failed silently.** `ensureCutoutArray` ran inside `recordFrame`, where the frame command list is already open; `uploadTextures` reset the main allocator/list and failed. `uploadTextures` now takes an optional allocator/list and the cut-out array is uploaded on the acceleration-structure list.
4. **Foliage holes to the sky.** The first depth pre-pass had no pixel shader, so a near leaf card's transparent texels wrote depth and depth-tested away the leaves behind them (screenshots showed sky-coloured holes through the tree canopies). The pre-pass now uses `dxr_depth.frag`, which discards exactly as the scene shader's alpha cutoff does.
5. **Depth pre-pass PSO linkage error (#660/#662).** `dxr_depth.frag` declared only two of the scene vertex shader's TEXCOORD outputs, so the two stages packed their registers differently; it now declares the same input signature as `dxr_scene.frag` and reads only uv and alpha.

## 6. Performance

| Measurement | Value | Notes |
| --- | --- | --- |
| Caster BLASes (lot, first shadow frame) | 2096 BLAS, 16.28 MB results, 6.29 MB scratch, 0.96–1.17 s (2.1 s under GBV) | one batch on the AS list; unique primitives among the 3760 caster draws; cached per scene state (rebuilt after `addMeshes`/`replaceMeshes`) |
| Cut-out array | 50 slices of 512×512 RGBA8, built once per scene upload | nearest resample of masked base textures and wall masks |
| TLAS | rebuilt every shadow frame: 3760 instances in the shot | instance descriptors + draw table written into mapped upload buffers |
| Off-screen frame 1280x800 | 16.22 ms avg / 16.67 ms longest (`--bench 5`, shadows on) vs 12.49 ms avg / 13.02 ms longest (off) | +~3.7 ms for the depth pre-pass, TLAS build, 1.02 M shadow rays and the mask read |
| Determinism | identical SHA-256 `e434b390bd07f64f…` across plain / `--gpu-debug` / `--bench` | seed 1, time 3 |

## 7. Limitations and things not verified

- **Hard shadows only.** One ray per pixel; the `dxr_sun.hlsl` sun-disc sampling (N samples, tan half-angle) is implemented but dispatched with N = 1. SDL's sun map is filtered over 4 texels, so SDL's edges are slightly softer. Origin bias is `max(4 × SunView::texel, 0.01)` toward the sun with no per-surface normal offset — no acne was seen on the lot, but grazing-angle leaks or edge detachment were not stress-tested.
- **Only in the `Shadows::sunLight` state** (`--sun-shadows` / Sun Shadows at Realistic). Without it the backend draws exactly the M5.7 image; ray-traced sun shadows are not applied on top of the default baked object-shadow/light-map state (the double-shadowing question of `docs/hard-shadows-m5.md` §11.3).
- **Casters depend on the app's `setSunCasters`.** The direct-lot live loop (`--renderer dxr <lot>` without `--shot`) does not call it, so live direct-lot runs show no sun shadows (the same gap exists for SDL's sun map there). The game's menu/live path (`app/menu.cpp`) does call it when Sun Shadows at Realistic is on, and `setShadows` is now sent each frame with `sunShadows` — but that live path was **not exercised** in this slice (the graphics option was not toggled).
- **Terrain pass not shadowed.** The painted terrain (neighbourhood) is drawn by the game's terrain shader, which is untouched; only the scene-mesh opaque list receives ray-traced shadows. The lot's ground is scene meshes and is shadowed; a neighbourhood shot is not.
- **Layers/blended not receivers or casters.** The mask is sampled at the opaque depth under a layered pixel; casters are only `FramePlan::sunCasters` (opaque + alpha-masked + blended-hair materials, walls/roofs/objects; glass and shadow groups excluded). Skinned casters (Sims) are excluded because `skinReady` is false.
- **Alpha details.** Cut-out and wall-mask textures are nearest-resampled to ≤ 512² for the array; hair dither (`cut.w`) is not ported; the wall-mask hole path is implemented (`sunCasterUniforms.mask`) but no lot caster was confirmed to exercise it yet; material `mask` + `maskMirrored` uv rules follow `sun_caster.frag.hlsl`.
- **First shadow frame stalls ~1 s** while the caster BLASes build (in the shot path this is inside the scene-upload/first-frame flow). The TLAS is rebuilt every frame even when nothing moved; there is no instance-transform caching, no BLAS compaction and no BVH build flags tuning yet.
- **No shadows from lamps** (lamp shadow maps are not ported), **no projected Sim/object shadows** (`projectedShadows` false), **no soft shadows**, no reflections/AO/glass/water (M5.7 gaps unchanged).
- **Not verified:** live menu realistic-sun path, night/twilight sun angles (direction changes come from `scene.shadowLook->toSun`; only the saved daytime state was rendered), neighbourhood/live direct-lot shadows, device-removal handling of the new allocator/list, multiple scenes in one session (scene swap clears the cut-out array and BLAS cache; rebuild not exercised), and the SDL/GL2 builds beyond the single-machine check that `sunShadows` defaults false.

## 8. Next smallest tasks

1. **Soft sun-disc shadows:** dispatch the existing `params` (N = 8 golden-angle samples, tan half-angle ≈ 0.01–0.02) and compare edge softness with `sdl_sun.png`; measure the ray cost.
2. **Cut the first-frame cost:** build caster BLASes during `ensureSceneUploaded` (or asynchronously) and avoid rebuilding the TLAS when the caster list and transforms are unchanged.
3. **Live verification:** exercise the menu/live path with Sun Shadows at Realistic on (window-only capture), confirming `setSunCasters` + `setShadows` per frame and per-frame TLAS stability.
4. Then the remaining M5.7 gaps (blended/water passes) and the prompt's later milestones (reflections/AO, PBR mapping, temporal, path tracing).
