# M5.7 — Textured materials, sky, terrain and UI sprites through the native backend

Status: **VERIFIED** for the scope below — the native Direct3D 12 backend (`--renderer dxr`) now draws the game's real lot and neighborhood scenes with textured surfaces and light maps, the sky, the painted terrain and the UI sprites (the game's own compiled shaders are reused for sky, terrain and UI), and the main menu renders its full UI. Glass/water/blended surfaces, shadows (ray-traced or projected), environment cubes, skinning, particles, film effects, AO and the remaining material features are still **not** drawn natively (documented in §8).

Branch: `feature/native-dxr-renderer` (local only). Parent commit `4d685ab` (M5.6), base upstream `1b67a931`.
Machine and toolchain as in `docs/native-backend-m55.md` (the test GPU, driver 32.0.16.1062, MSVC 14.44, `NEOTS2_DXR=ON`).

Artifacts are in the project-level `artifacts/dxr-m57/` folder (outside the repo); logs named `<run>_stdout.log` / `<run>_stderr.log`.

## 1. Scope

M5.6 drew the lot's opaque geometry flat-shaded with a reversed-Z depth buffer. M5.7 adds:

1. **Scene images as native textures.** Every uploadable `scene.images` entry (complete RGBA or DXT, decoded to RGBA8) becomes an `R8G8B8A8_UNORM` texture with one level; `hasImage(index)` is true for those, so `FramePlan` binds the real image instead of its white stand-in. A 1×1 white texture fills the gaps. Per draw the renderer writes three shader-visible SRV descriptors (base, light map, normal map) and points the root signature at one of three sampler tables (repeat/clamped/point base, clamped light map, repeating normal map).
2. **A real scene material shader.** `dxr_scene.vert/frag.hlsl` now port the opaque/layered part of the game's `scene.vert/frag.hlsl`: `shownUv` (tile, turn, offset), base texture, material × vertex colour × alpha, `alphaCutoff` discard (alpha-tested cutouts), `alphaReplicate`, `TextureUse`, the light-map path for floors/walls and the terrain multiply, unlit, the vertex-lit object path **including the per-pixel normal-mapped lights** (tangent-space light vectors from the vertex shader and `normalMappedLight` in the pixel shader), the sky+sun fallback, per-vertex specular and emissive.
3. **Blended layering.** The `layers` list is now drawn with an alpha-blend pipeline (no depth write) after the opaque list; the `blended` list is still counted and skipped (§8).
4. **Sky, terrain and UI sprites reuse the game's own compiled DXIL** (`sky.vert/frag`, `terrain.vert/frag`, `ui.vert/frag` from the build's `shaders/` folder) with native root signatures that match their register spaces (`b0 space3`/`b0 space1`, `t0..t4/s0..s4 space2`):
   - **Sky:** cube sample before the scene when the scene's sky has been uploaded (perspective cameras only). The lot's skybox faces are taken from `scene.skybox` at scene upload — the same place the SDL renderer takes them (`renderer_upload.cpp:544`) — and can be replaced later by `setSkybox`/`setNeighborhoodSky`.
   - **Terrain:** the painted terrain grid (`render/terrain_mesh.hpp` `terrainGrid`) with its paint layers, alpha masks, cell textures, light map and underwater gradient, drawn between the opaque and layered lists, with `TerrainUniforms` and the `setTerrainTiles` repeat override. The lot's ground is scene meshes (terrain "no" in lot runs); the neighborhood's painted ground is the terrain (terrain "yes" in neighborhood runs).
   - **UI sprites:** quads from `RendererState::sprites_` (pixel-space, 6 vertices × 8 floats per sprite), grouped by texture and animation flag, with the game's `ui.vert/frag` and an alpha-blend, no-depth pipeline over the scene; sprite pictures are uploaded by texture index in `setSprites` (RGBA8, one level, re-uploaded when the size changes). `kInsetTexture` (the held-view inset picture) is skipped.
5. **Draw order per frame** (`recordFrame`): clear colour + depth → sky → opaque list → terrain → layered list (blended) → UI sprites; when there is neither a 3D scene to draw nor a sprite to show, the M5.5 diagnostic pattern is still drawn (e.g. `--menu --shot` before any scene upload).

Not in this milestone (tracked in §8): `blended` list and water (pond/pool/sea surfaces are skipped by material flag), shadows of any kind, environment cubes, ground bounce, caustics, skirt lamps, masks, cel shading, snow, underwater haze, highlight tiles, skin light / `simLighting`, light-map cross-fade, dynamic image replacement, `drawInstancesToImage`, particles, film effects, AO, censor, skinning, neighborhood roads/lot imposters/cars.

## 2. Changes

| File | Change |
| --- | --- |
| `src/render/dxr/native_dxr_renderer.cpp` (~2450 lines, +1368/−…) | `DxrMaterial` (160 bytes: color, sunDirection, lightMap, uvTile, emissive, extra, pixelLightColors[3], extra2); `SceneState` gains `imageData`/`images` (one RGBA8 texture per uploadable image), `skyFaces`, and the terrain set (grid buffers/views, paints/alphas/cells/light/gradient textures, `TerrainUniforms`); `Impl::uploadTextures` (staging buffer + `CopyTextureRegion` batch); `Impl::setSkyCube` (DXT decode, 6-face cube, `kSrvSky`); `Impl::setSpriteImages`; `Impl::fillStaticSrvs` / `ensureSrvCapacity` (growable shader-visible CBV/SRV/UAV heap); `Impl::textureFor`, `Impl::samplerPair`; `packScene` decodes images/terrain/skybox; `ensureSceneUploaded` uploads vertex/index buffers, all images in one job batch, terrain resources and the sky cube; scene root signature now CBV `b0` + CBV `b1` + 3-SRV table + 3-sampler table, 4 PSOs `[twoSided][blend]`, input layout extended with `TANGENT` at offset 56; sky/terrain/sprite root signatures + PSOs; `recordFrame` draws sky, opaque, terrain, layers, sprites; `setSprites`, `setSkybox`, `setNeighborhoodSky` implemented |
| `src/render/dxr/native_dxr_renderer.hpp` (79 lines) | comment updates only (same declarations) |
| `src/render/shaders/dxr_scene.vert.hlsl` (78 lines) | vs_6_0: MeshPack vertex (with tangent), `gameLight` from the game's `object_light.hlsli`, tangent-space per-pixel light vectors (`tangentLight` 0..2), reflected view, specular, cel outline/depth offset |
| `src/render/shaders/dxr_scene.frag.hlsl` (118 lines) | ps_6_0: `shownUv`, base texture, alpha replicate, TextureUse, albedo = colour × texel × vertex colour × alpha, `alphaCutoff` discard, light-map path (floors/walls/terrain), unlit, thumbnail, vertex-lit path + `normalMappedLight` (normal map `t2/s2`), sky+sun fallback, specular, emissive |
| `docs/renderer-interface-coverage.md` | M5.7 section and row statuses updated |

Unchanged: `RendererState`, `FramePlan`, `MeshPack`, `SdlGpuRenderer`, `defaultBackend()`, simulation/save/UI/platform code, `CMakeLists.txt` (the three extra shader pairs were already in the game's shader build; the DXR option already compiled `dxr_scene.vert/frag`).

`setImages`, `setImagePixels`, `setLightMapFade`, `setLightMapFadeFrom`, `setTerrainLightMap`, `setSurroundings` remain no-ops (images and terrain are taken from the scene at pack/upload time; light-map cross-fades and dynamic pixels are not uploaded). `hasEnvCube`, `hasFadeFrom`, `skinReady` remain false; `lightMapFade()` returns 0; `drawInstancesToImage` returns `nullopt`. `capabilities()` keeps every optional flag off, now commented for the M5.7 state.

## 3. Implementation notes

### 3.1 Descriptor and sampler layout

- CBV/SRV/UAV heap (shader-visible, initial 24,592 descriptors, grows if a frame needs more): 2 white, 3 sky cube, 4 sprite texture (dynamic), 5..9 terrain (paints array, alphas array, cells array, light map, gradient), 16… three per scene draw (base, light map, normal map) then one per sprite run. Each draw writes its own three descriptors because the GPU executes the list only after all of it is recorded.
- Sampler heap (24 slots): 0 repeat / 1 clamped / 2 point anisotropic(8×), 3 sprite (linear, clamp), 4..8 terrain's five, 9..11 the scene's repeat table (base repeat, light map clamped, normal repeat), 12..14 clamped table, 15..17 point table.
- `Impl::uploadTextures` places every pending subresource into one staging buffer with `GetCopyableFootprints`, copies rows, then records one command list of transitions/copies/final transitions into `PIXEL_SHADER_RESOURCE` and waits the fence. Scene images (297 then 312 for the lot), terrain textures, the sky cube and UI pictures all go through it.

### 3.2 Scene constants and shaders

- Per draw the mapped constants buffer holds `VertexUniforms` (784 B, the game's `Frame` cbuffer, at offset 0) and `DxrMaterial` (160 B, `Material` at offset 1024), stride 1280 B (`kDrawConstantStride`), root CBV `b0` and `b1` pointing into it. `DxrMaterial` carries `color`, `sunDirection`, `lightMap`, `uvTile`, `emissive`, `extra` (turn factors, hasTexture, alphaCutoff), `pixelLightColors[3]` and `extra2` (unlit, alphaReplicate, pixelLightCount, normalMapped).
- `dxr_scene.vert.hlsl` includes the game's `object_light.hlsli` unchanged, so `gameLight`, `towardLight`, `reflectedView`, `gameSpecular`, `skirtSunLight`, `celShadeLight` and `tangentLight` behave exactly as in the game's shader; only the cbuffer register differs (`b0` instead of `b0 space1`).
- `dxr_scene.frag.hlsl` follows `scene.frag.hlsl`'s `shade()` for the branches listed in §1 and mirrors it in code order (albedo → discard → light map → unlit → thumbnail → vertex-lit → fallback → specular → emissive).
- PSOs: four scene variants `[twoSided][blend]`; both currently rasterise with `CULL_NONE` (the lot's authored meshes wind clockwise-front while the procedural ground winds the other way; established in M3 and seen in the M5.7 visual pass) — per-primitive winding/culling is a later optimisation. Depth `D32_FLOAT`, reversed-Z (`GREATER_EQUAL`, clear 0), opaque writes depth, layered blend does not. Input layout: `POSITION@0, NORMAL@12, TEXCOORD0@24, TEXCOORD1@32 (alpha), TEXCOORD2@36 (light uv), COLOR0@44, TANGENT@56`, stride 68 B.
- Sky PSO: no depth, no blend, no input layout, 3 root 32-bit constants (`skyCamera(view, 1.0f)` = 12 floats) + cube SRV + sampler. Terrain PSO: depth test+write, input `TEXCOORD0..2` (position, normal, uv = 32 B vertex stride), VP 16 floats + `TerrainUniforms` 20 floats + 5 SRVs + 5 samplers. Sprite PSO: alpha blend, no depth, input `TEXCOORD0..2` (pos, uv, colour = 32 B stride), screen size 4 floats + picture (size, scale, moving) 4 floats + texture SRV + sprite sampler.

### 3.3 Scene lifecycle

- `packScene` builds `GpuMesh` list (as M5.6), decodes every `uploadable` image (`image_levels.hpp` `withPixels`/`complete`), packs the painted terrain when present (`terrainGrid`, paint textures, alphas, cell textures, light map, gradient, `TerrainUniforms` fields including `seaHaze`, `seaLevel`, `breakTiling = 0`, `reflected = 0`), and copies `scene.skybox` when it has six faces.
- `ensureSceneUploaded` uploads buffers and images, terrain resources, then calls `setSkyCube(state->skyFaces)` (clears the cube when the scene has none) before logging `dxr: scene uploaded: N meshes (N primitives, X MB vertices + Y MB indices), N images, terrain yes/no`.
- `addMeshes`/`replaceMeshes` still re-pack the whole scene (meshes, images, terrain, skybox) and re-upload it; the shot path grows 2064 → 2073 meshes and therefore uploads twice (plus a `setSkybox` by the daylight refresh).
- `setSkybox`/`setNeighborhoodSky` replace the cube (`dxr: sky cube uploaded (WxH, 6 faces)`).

## 4. Commands and results

All runs use `thesims2-raytracing\build\Release\neots2.exe` built from this change (`cmake --build thesims2-raytracing\build --config Release --target neots2 neots2-launcher --parallel`, exit 0) with the same install/save/lot as M5.6 (`G:\SteamLibrary\steamapps\common\The Sims 2 Legacy Collection`; isolated `baseline-save\`; `baseline-save\Neighborhoods\N001\Lots\N001_Lot82.package`). Scripted runs pass `--no-crash-dialog` (otherwise a previous killed live run's unexpected-exit report raises a modal dialog at start-up).

| # | What | Command (abridged; logs under `artifacts/dxr-m57/`; on-screen captures are window-only) | Result |
| --- | --- | --- | --- |
| 1 | Lot `N001_Lot82`, native, off-screen shot | `neots2.exe "<install>" <lot> --time 3 --seed 1 --renderer dxr --no-crash-dialog --shot artifacts\dxr-m57\lot_scene.png` | exit 0 in 7.1 s; `scene uploaded: 2073 meshes (5967 primitives, 81.97 MB vertices + 5.54 MB indices), 312 images, terrain no`; `native frame 1280x800: 3641 scene draws (956 blended skipped), 938000 triangles, 0 sprites, sky yes, terrain no`; `lot_scene.png` 1,666,638 B; `1 off-screen frames, 0 debug errors, 0 debug warnings`; stderr 0 B |
| 2 | Same + `--gpu-debug` | same + `--gpu-debug`, target `lot_gpudebug.png` | exit 0 in 23.1 s (GBV); **0 stderr lines**, `0 debug errors, 0 debug warnings`, only the informational GBV startup message (#1016); same PNG hash as #1 |
| 3 | Lot `--bench 5` | same + `--bench 5`, target `lot_bench.png` | exit 0; `5 frames timed: gpu frame: 5 calls, 11.207 ms on average, 11.595 ms longest` (1280x800 off-screen incl. target/readback creation, fence wait, 4 MB read-back copy); three extra runs 10.896–11.042 ms avg, 11.130–11.346 ms longest; `16 off-screen frames`; 0 debug errors/warnings; same PNG hash as #1 |
| 4 | Determinism | SHA-256 of #1, #2, #3 | all three identical: `1f4140cc1d4146f4…` |
| 5 | Main menu `--shot` | `neots2.exe "<install>" --menu --user baseline-save --size 1280 720 --renderer dxr --no-crash-dialog --shot artifacts\dxr-m57\menu_scene.png` | exit 0 in 5.0 s; `native frame 1280x720: 0 scene draws, 0 triangles, 367 sprites, sky no, terrain no`; stderr 0 B |
| 6 | Neighborhood F001 (`--play 1`) `--shot` | `neots2.exe "<install>" --menu --user baseline-save --size 1280 800 --seed 1 --play 1 --renderer dxr --no-crash-dialog --shot artifacts\dxr-m57\hood_scene.png` | exit 0 in 8.1 s; `scene uploaded: 327 meshes (722 primitives, 51.40 MB vertices + 5.30 MB indices), 135 images, terrain yes`; `native frame 1280x800: 1695 scene draws (633 blended skipped), 107488 triangles, 61 sprites, sky no, terrain yes`; stderr 348 B = three game warnings (unplayed decal/effect block, slow frame 820 ms in the neighborhood) |
| 7 | SDL GPU baselines at the same cameras/sizes | same commands with `--renderer sdlgpu` (targets `lot_scene_sdlgpu.png`, `menu_scene_sdlgpu.png`, `hood_scene_sdlgpu.png`) | all exit 0; `drawing with NVIDIA GeForce Turing-class GPU … (direct3d12)`; lot PNG hash `6269b6fbcb14f2d0…` identical to the M5.6 baseline file |
| 8 | Live lot (no shot): present, resize, close, **window-only** captures | `neots2.exe "<install>" <lot> --seed 1 --renderer dxr --no-crash-dialog`; `grab_window.py --pid <pid> --client` (window behind other windows, never foregrounded); external `MoveWindow` to 900x560, capture again, `WM_CLOSE` | clean close on `WM_CLOSE`; `scene uploaded: 2064 meshes …, 297 images, terrain no`; `native frame 1280x800: 3639 scene draws (948 blended skipped), 938793 triangles, 0 sprites, sky yes, terrain no`; `swapchain resized to 1201x709`; `762 frames presented in 6.10 s (8.0 ms average), 0 off-screen frames, 0 debug errors, 0 debug warnings`; stderr 0 B; captures `live_lot_initial.png` (1280x800 client) and `live_lot_resized.png` (1201x709 client) |
| 9 | Live menu, **window-only** capture | `neots2.exe "<install>" --menu --user baseline-save --size 1280 720 --renderer dxr --no-crash-dialog`; `grab_window.py --pid <pid> --client`; killed (the menu ignores `WM_CLOSE` in both backends) | `native frame 1280x720: … 367 sprites, sky no, terrain no`; stderr 0 B; `live_menu.png` (1280x720 client) shows the full main menu |
| 10 | SDL GPU live lot capture (baseline for #8) | `neots2.exe "<install>" <lot> --seed 1 --renderer sdlgpu` (captured the same way, 12 s in) | `live_lot_sdlgpu.png` (1280x800 client): same camera, sky and water drawn, **no UI panels** — the live lot view shows no UI sprites in either backend |
| 11 | SDL GPU still the default/fallback | #7; the diff touches only `src/render/dxr/*`, `src/render/shaders/dxr_scene.*`, docs | SDL GPU renders the same images as before; fallback code path unchanged since M5.5 (a missing `dxr_scene.*.dxil` follows the same check as `dxr_pattern.*`, not re-tested by renaming this round) |

Startup: renderer ready in 0.27–0.34 s. Scene upload (2073 meshes + 312 images + sky cube) and the second upload when the scene grows are included in the 7.1 s total shot time.

## 5. Visual evidence

Machine-checked differences between the native and SDL GPU images of the same run (per-pixel RGB absolute difference, 0–255 scale):

| Pair | Mean abs diff | Pixels differing by >24 |
| --- | --- | --- |
| Lot `lot_scene.png` vs `lot_scene_sdlgpu.png` (1280x800) | 7.69 / 255 | 13.1 % |
| Live lot `live_lot_initial.png` vs `live_lot_sdlgpu.png` (1280x800) | 7.69 / 255 | 13.1 % |
| Menu `menu_scene.png` vs `menu_scene_sdlgpu.png` (1280x720) | 1.65 / 255 | 2.5 % |
| Neighborhood `hood_scene.png` vs `hood_scene_sdlgpu.png` (1280x800) | 9.92 / 255 | 23.0 % |

(`artifacts/dxr-m57/lot_ab_side_by_side.png`, `live_lot_ab_sdlgpu.png`, `menu_ab_side_by_side.png`, `hood_ab_side_by_side.png`; previews `lot_scene_half.png`, `hood_scene_half.png`, `live_lot_resized_half.png`, `live_menu_half.png`; zooms `fence_cutout_zoom.png`, `palm_cutout_zoom.png`.)

**Lot (`lot_ab_side_by_side.png`, native left, SDL GPU right).** The native image now shows the lot as the game draws it: sky, terrain-painted lawn with worn patches, road with curbs, the white Moroccan picket fence (textured, with its alpha-cut-out silhouettes and gate), palm trees with cut-out fronds, bushes/flowers, brick roofs and stucco walls with their light-mapped shading, windows, doors, interior furniture, the bridge and the pond bed. Geometry, camera, textures, light maps and colours line up with SDL GPU. The remaining visible differences are exactly the unported passes: the **pond water** (blue surface pass in SDL, skipped natively — the pond bed shows through), the **pool surface** (lighter blue in SDL), **shadows** (sun/object shadows are baked in SDL's light maps/incidence passes; natively the light map alone is applied), **reflections/AO/glass**, and small brightness differences on some objects.

**Alpha-masked cutouts.** `palm_cutout_zoom.png` (palm and fence against the road, native left, SDL right) shows the palm fronds cut out along their alpha edges and the fence pickets drawn with their cut-out pattern; the palm's frond silhouette matches SDL's. `fence_cutout_zoom.png` shows the front fence and gate along the road: white textured pickets on both sides, the iron gate, the bridge and the pond bed (SDL: blue water, darker because of the water pass).

**Main menu (`menu_ab_side_by_side.png`).** The native capture shows the complete menu: SIMS 2 logo, panel, text labels, the three neighborhood thumbnails, the Learn to Play button, the spinning plumbob and the dark blurred background, laid out identically to SDL. The 2.5 % differing pixels are the animated menu characters (which pose/character shows differs per run) and the hover state of the Learn to Play icon; text, panels, logo and thumbnails match. `live_menu.png` is the same menu captured from the live window (window-only capture).

**Neighborhood (`hood_ab_side_by_side.png`).** The native neighborhood shows the painted terrain (grass, hills, sea-coloured ground where the terrain shader's sea haze applies), plants and rocks, the top bar and round panel UI (61 sprites) — but **not** the roads, lot imposters (1249 objects), cars or sea/water surface, which are separate passes/textures in the SDL renderer. This is a partial scene and the 23 % differing pixels are mostly those missing elements. It is recorded as evidence that the terrain and sprite passes work in a second scene, not as a complete neighborhood renderer.

## 6. Issues found and fixed during verification

1. **Live lot had no sky.** The native renderer only took the sky from `setSkybox`, which the app calls when the daylight refresh changes the sky; in live lot mode that refresh had already happened before the renderer existed, so the cube stayed empty (`sky no`), while the `--shot` path called it again and had sky. SDL uploads `scene.skybox` with every scene upload (`renderer_upload.cpp:544`). Fixed by carrying the scene's six skybox faces in `SceneState` (`packScene`) and uploading the cube in `ensureSceneUploaded`; `setSkybox` still replaces it. After the fix the live lot logs `sky yes` and the capture shows the blue sky (`live_lot_initial.png` before the fix: clear colour background).
2. **Per-pixel normal-mapped lights were missing.** The first textured render drew the white Moroccan fence at about half brightness (pixel (89,87,89) where SDL has (179,166,153)), nearly invisible against the road. Cause: the frame plan lists the three dominant lights in `VertexUniforms::pixelLights` (e.g. `(3, 0, 1, 2)` for the fence), `gameLight()` in the vertex shader skips lights lit per pixel, and the game's pixel shader adds them through `normalMappedLight` using a normal-mapped sample and per-vertex tangent-space light vectors. The first port had only the vertex light, so those surfaces received ambient only. Fixed by porting the tangent-space light vectors (`tangentLight` in the VS; `TANGENT` added to the input layout at offset 56) and `normalMappedLight` (PS; normal map bound at `t2/s2`; `pixelLightColors`/`pixelLightCount`/`normalMapped` in `DxrMaterial`). After the fix the fence is white and textured like SDL's, and the lot-vs-SDL mean absolute difference fell from 9.30 to 7.69 (pixels >24: 15.0 % → 13.1 %).

## 7. Performance

| Measurement | Value | Notes |
| --- | --- | --- |
| Renderer init | 0.27–0.34 s | includes the scene, sky, terrain and sprite pipelines and the two descriptor heaps |
| Scene upload (lot) | 2073 meshes, 5967 primitives, 81.97 MB V + 5.54 MB I, 312 images (RGBA8, one level), sky cube 256×256×6 | two uploads in the shot path (2064 → 2073 meshes); images and terrains are uploaded in one staging batch each |
| Off-screen frame, 1280x800 | 11.21 ms avg, 11.60 ms longest (`--bench 5`; three extra runs 10.90–11.04 ms avg) | 3641 draws / 938,000 triangles / sky; includes target/readback creation, fence wait and 4 MB copy; M5.6 flat pass was 8.31 ms |
| Live window loop, 1280x800 → 1201x709 | 8.0 ms avg over 762 frames (6.10 s) | vsync `Present(1,0)`; M5.6 flat pass 6.4 ms over 902 frames |
| Per-frame CPU work | 3641 × (`uniformsFor` + 944 B memcpy + 3 `CreateShaderResourceView` + 2 root CBV + 2 descriptor tables + draw) | descriptor writes per draw are the main added CPU cost; a descriptor ring/cache is the obvious optimisation |
| Determinism | identical SHA-256 `1f4140cc1d4146f4…` for the lot shot across plain, `--gpu-debug` and `--bench` | seed 1, time 3 |

## 8. Limitations and things not verified

- **Blended list still skipped** (956 draws in the 1280x800 lot shot, 948 live, 629–635 in the neighborhood) and the **water pass is not ported**: pond, pool and sea surfaces (`pondWater`, `poolSurface`, `skirtSea` materials) are skipped explicitly, so the pond shows its bed, the pool lacks its water layer, and the neighborhood has no sea. No glass, decals or sky effects.
- **No shadows at all** natively: no ray-traced sun shadows yet, no projected Sim/object shadows (`projectedShadows` false), no baked sun-shadow/light-map-incidence/lamps passes — the shader applies the light map but ignores `sunSplit`/`sunSeen`, incidence-map lamp blocking, caustics, street shadows and skirt lamps. Light-map cross-fades (`setLightMapFade`/`setLightMapFadeFrom`) and `setImages`/`setImagePixels` are no-ops, so live time-of-day/light changes that swap images do not reach the native renderer until the scene is repacked.
- **Material shader gaps:** environment cubes (`hasEnvCube` false — the cube is never sampled; `envCube` ignored), ground bounce, cel shading, snow, underwater haze, highlight tiles, `simLighting`/skin light, per-pixel sun share, and the floor/wall normal-map bump path (`lightMap.w`) are not ported. Only the object per-pixel lights are. (Wall cut-out masks `wallMask` were ported in the M5.8 follow-up — see `docs/native-sun-shadows-m58.md` §8.5.)
- **Both-sided rasterising** for every scene draw (`CULL_NONE`); back faces of closed geometry rely on depth. Per-primitive winding/culling is a later optimisation.
- **Images:** one mip level, no mip generation, no filtering beyond bilinear/anisotropic on one level (minification aliasing on distant textures); DXT decoded on the CPU to RGBA8; `maxTextureSize` 0; no texture streaming/dynamic updates.
- **No skinning** (`skinReady` false → skinned parts/Sims skipped), `drawInstancesToImage` still `nullopt`, no particles, film effects, AO, censor, held view/inset (`kInsetTexture` skipped), prepared-scene pictures.
- **Neighborhood is partial:** terrain, plants/rocks and UI sprites draw; roads, lot imposters, cars and sea/water do not (see §5). The neighborhood `--shot` is not deterministic in draw count between runs (1693–1698 draws; foliage/decorations vary).
- **Sub-optimal uploads:** `addMeshes`/`replaceMeshes` re-pack everything (meshes, images, terrain, skybox) and re-upload; the same sky cube is uploaded on each of the two scene uploads plus once more by the daylight refresh in the shot path.
- **Not verified in this round:** init-failure fallback by renaming a shader (path unchanged since M5.5), device removal, alt-tab/fullscreen (proto only), launcher UI selection of `dxr`, live menu `--gpu-debug` (the menu deliberately leaks the renderer at exit, see M5.5), long live runs, neighborhood live mode, night/twilight lighting states, weather/snow, and the SDL GPU regression beyond the three `--shot` baselines (all identical or as before).
- `--renderer dxr` remains opt-in; SDL GPU is still the default and fallback.

## 9. Next smallest task — M5.8: ray-traced sun shadows inside the native backend

With the raster opaque/terrain/sky/sprite passes in place, the next step toward the project's purpose is the first in-game DXR pass, kept small:

1. Build per-mesh BLASes from the packed vertex/index buffers (content-hash identity cache, as prototyped in `docs/mesh-ingest-m3.md` / `docs/blas-tlas-m4.md`) during `ensureSceneUploaded`, skipping skinned primitives; one TLAS per frame from the opaque-list instances (transform = `instance->transform`, `InstanceMask` from `noShadow`/shadow group, cutaway-aware).
2. Dispatch a shadow-ray pass (or per-pixel trace in the material shader via a raygen/hit/miss library) against the sun light of the instance's light set (`Shadows::toSun` / `scene::ObjectLighting`), with the stackless alpha-cutout retrace policy from `docs/hard-shadows-m5.md` §11.3 (closest-hit only, `Image.rgba` cutouts for `AlphaMode::Mask`).
3. Apply the sun fraction to the vertex-lit and light-map paths (replace the "sun always reaches" assumption), log TLAS/BLAS build and memory counts, and A/B the lot shot against `artifacts/dxr-m57/lot_scene_sdlgpu.png` (shadows under roofs, trees, fence, bridge).

Acceptance: lot `--shot` shows ray-traced sun shadows consistent with the SDL baseline's shadow direction/softness at the same camera; `--gpu-debug` 0 errors/warnings; frame time recorded; no regression in the M5.7 textured/terrain/sky/sprite checks.

Still open for later milestones: blended/water passes (pond/pool/sea), neighborhood roads/lot imposters, reflections/AO, PBR mapping, temporal/denoise, path tracing, dynamic geometry/skinning, optimisation/hardening.
