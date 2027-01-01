# M5.6 — Native raster of the real lot scene in-game (Task E step 4, first pass)

Status: **VERIFIED** for the scope below — the game's own lot scene is drawn by the native Direct3D 12 backend (`--renderer dxr`) through `FramePlan::collectDraws` with a native vertex/index buffer pair, a reversed-Z depth buffer and a texture-less flat-shaded pixel shader. Geometry, transforms, culling and draw order match the SDL GPU baseline for the opaque and layered lists; textures, terrain, sky, water, blended surfaces, shadows, UI sprites and the optional passes are **not** drawn natively yet (documented below).

Branch: `feature/native-dxr-renderer` (local only). Parent commit `df72f29` (M5.5 shell), base upstream `1b67a931`.
Machine and toolchain as in `docs/native-backend-m55.md` (the test GPU, driver 32.0.16.1062, MSVC 14.44, `NEOTS2_DXR=ON`).

Artifacts are in the project-level `artifacts/dxr-m56/` folder (outside the repo).

## 1. Scope

M5.5 proved the backend could own the device and swapchain and run inside the game. M5.6 is Task E step 4 ("render a known static scene/mesh before building acceleration structures"), done for real scene data from the game's own `scene::Scene`:

1. `prepare(scene)` packs every `scene.meshes` entry with `render::packMesh` into one `MeshData` vertex/index pair (as the SDL GPU renderer does in `SceneGpu::uploadMeshes`, `renderer_upload.cpp:592-613`) and mirrors the scene's materials/instances/light sets through `RendererState::copyScene`. `swap`/`upload` swap the CPU mirror (`RendererState::swapScene`) and the native `SceneState`, then create native vertex/index buffers on the default heap via an upload-heap staging copy.
2. `draw()` / `drawToFile()` / `drawViewToImage()` / `benchmark()` record a frame that clears to `clear_` and draws the frame plan's lists:
   - `FrameView::make(camera, w, h)` for the view-projection;
   - `FramePlan::refreshInstanceBlocks`, `FramePlan::refreshSkinBoxes`, `FramePlan::collectDraws` for the culled, sorted `opaque`, `layers` and `blended` lists (the same calls the SDL GPU renderer makes at `renderer_draw.cpp:652-665`);
   - `FramePlan::uniformsFor(state, resources, view, draw, 0)` per draw for ambient light, directional lights, material colour and the unlit flag;
   - one root constant buffer per draw at `b0` (CPU mapped upload buffer, 512-byte stride), `DrawIndexedInstanced(count, 1, firstIndex, firstVertex, 0)` — `firstVertex` as base vertex because MeshPack indices are primitive-local (measured in M3);
   - reversed-Z depth (`D32_FLOAT`, clear 0.0, `GREATER_EQUAL`), clockwise-front back-face culling (M3 winding measurement), input layout of the 68-byte MeshPack vertex (position @0, normal @12, uv @24, alpha @32, colour @44).
3. Draws the `opaque` and `layers` lists only; `blended` is skipped for now and counted in the log. Skinned primitives are skipped because `ResourceQuery::skinReady` is false; no textures/cubes are uploaded, so `hasImage`/`hasEnvCube`/`hasFadeFrom` return false and the frame plan treats every texture as its white stand-in.
4. When no scene is uploaded, the scene is empty, or nothing is in view (e.g. the `--menu --shot` path before any scene exists), the frame falls back to the M5.5 diagnostic pattern — the M5.5 verification still passes.
5. Scene growth and replacement: `addMaterials` mirrors materials/light sets; `addMeshes` re-packs and re-uploads when `scene.meshes` grew (same count = nothing new); `replaceMeshes` re-packs and re-uploads. `setPlace`/`setInstance`/`setLights`/other setters come from `RendererState` as before.

Not in this milestone (tracked in §7): textures and material colour fidelity, alpha test, terrain/ground, sky, water, mirrors, blended surfaces, shadows (raster or ray-traced), UI sprites/particles, particles, film effects, AO, censor, held view/inset, skinning, prepared-scene pictures (`drawInstancesToImage` still returns `nullopt`).

## 2. Changes

| File | Change |
| --- | --- |
| `src/render/dxr/native_dxr_renderer.hpp` (79 lines) | `NativeDxrRenderer` now also derives `private ResourceQuery` (includes `render/frame_plan.hpp`); declares the five query overrides, `rebuildScene`, nested `SceneState` and `scene_` |
| `src/render/dxr/native_dxr_renderer.cpp` (1361 lines) | `SceneConstants` (464 bytes, `static_assert`); `SceneState` (packed meshes, CPU bytes, `ID3D12Resource` vertex/index buffers + views); `Impl::PreparedScene`; `Impl::packScene`, `ensureSceneUploaded`, `uploadBuffer` (staging + `CopyBufferRegion`), `ensureDrawConstants`, `ensureWindowDepth`; scene root signature (root CBV `b0`) and scene PSO (input layout, depth, cull back, `D32_FLOAT`); `recordFrame`; `present(camera)` and `renderOffscreen(camera)` now take the camera and bind a depth buffer; `prepare`/`upload`/`swap`/`addMaterials`/`addMeshes`/`replaceMeshes`/`draw*`/`benchmark` implement the flow; DSV heap and depth-buffer releases in teardown |
| `src/render/shaders/dxr_scene.vert.hlsl` | vs_6_0: MeshPack vertex in, `model` + `viewProjection` applied as row-major column-vector matrices, world normal/uv/alpha/vertex colour out |
| `src/render/shaders/dxr_scene.frag.hlsl` | ps_6_0 flat pass: material colour (× vertex colour when the primitive has one), unlit flag, two-sided Lambert from the draw's ambient + its 8 directional lights |
| `CMakeLists.txt` | under `NEOTS2_DXR`, compiles `dxr_scene.vert/frag` through the existing DXC + no-doubles rule into `shaders/dxr_scene.*.dxil` |

Unchanged: `RendererState`, `FramePlan`, `MeshPack`, `SdlGpuRenderer`, `defaultBackend()`, simulation/save/UI/platform code. The only change outside the DXR files is the shader list entry in `CMakeLists.txt`.

Also new outside the repo: `tools/dxr_probe/grab_window.py` — captures **one window's own pixels** (`PrintWindow` + `PW_RENDERFULLCONTENT`, DPI-aware, optional `--client` crop) without taking focus or reading the rest of the desktop, so live verification no longer grabs the operator's screen. `tools/dxr_probe/grab_screen.py` is no longer used.

## 3. Frame recording (as implemented)

`Impl::recordFrame` (`native_dxr_renderer.cpp:777-861`):

- Clear RTV to `clear_` (alpha 1), clear DSV to `0.0f` (reversed-Z far).
- If no scene pipeline / no `scene_` / no meshes / no index buffer → pattern PSO into the RTV without a depth view (M5.5 look).
- Else `FrameView::make(camera, w, h)`, refresh instance blocks and skin boxes, `collectDraws(...)`.
- `opaque.size() + layers.size() == 0` → pattern.
- `ensureDrawConstants(total)`: grows a persistently mapped `UPLOAD` buffer (stride 512 B, 256-byte aligned) when a frame has more draws than before; waits for the GPU before replacing the old one.
- Bind scene root signature + PSO, the single vertex buffer view (stride 68 B) and index buffer view (`R32_UINT`), triangle list.
- Per draw: `uniformsFor(r, r, view, d, 0)` → copy `frame.viewProjection`, `frame.model`, `fragment.color`, `frame.ambient`, `fragment.sunDirection`, `frame.lightDirections[8]`, `frame.lightColors[8]`, `frame.eye`, `fragment.unlit`, `primitive->vertexColors` into `SceneConstants` → `memcpy` at `index * 512` → `SetGraphicsRootConstantBufferView(0, gpuAddress + offset)` → `DrawIndexedInstanced(d.count(), 1, d.firstIndex(), d.primitive->firstVertex, 0)`.
- One log line when the draw or triangle count changes: `dxr: native raster frame WxH: N draws (O opaque, L layered, B blended skipped), T triangles`.

Buffers and targets:
- `ensureSceneUploaded` (`:663-695`): vertex bytes `vertices * 4`, index bytes `indices * 4`; staging upload buffer (mapped) → `CopyBufferRegion` → transition to `VERTEX_AND_CONSTANT_BUFFER` / `INDEX_BUFFER`; CPU copies freed; logs `dxr: scene geometry uploaded: … meshes, … primitives, … MB vertices + … MB indices`. Buffer size is aligned to 256 bytes; vertex view size is the exact byte length, stride 68, index format `DXGI_FORMAT_R32_UINT`.
- `ensureWindowDepth` (`:738-775`): `D32_FLOAT` `ALLOW_DEPTH_STENCIL` committed texture at swapchain size, DSV at the single DSV heap descriptor; remade when the window pixel size changes (so resize works with depth).
- `renderOffscreen` (`:978-1098`): creates the `R8G8B8A8_UNORM` target with a matching `D3D12_CLEAR_VALUE` (removes debug warning 820), a `D32_FLOAT` depth target, the readback buffer; transitions target and depth in, calls `recordFrame`, transitions both out, copies to readback, maps rows into `scene::Image`.
- `present` (`:927-976`): transitions back buffer `PRESENT→RENDER_TARGET`, window depth `COMMON→DEPTH_WRITE`, records, transitions both back, executes, presents (`waitForScreen` ? `Present(1,0)` : `Present(0, ALLOW_TEARING)`), waits the fence.

## 4. Commands and results

All runs use `thesims2-raytracing\build\Release\neots2.exe` built from this change (`cmake --build thesims2-raytracing\build --config Release --target neots2 --parallel`, exit 0, 0 warnings/errors) and the same install/save/lot as M5.5 (`G:\SteamLibrary\steamapps\common\The Sims 2 Legacy Collection`; isolated `baseline-save\`; `baseline-save\Neighborhoods\N001\Lots\N001_Lot82.package`).

| # | What | Command (abridged; logs under `artifacts/dxr-m56/`) | Result |
| --- | --- | --- | --- |
| 1 | Lot, native raster, off-screen shot | `neots2.exe "<install>" <lot> --time 3 --seed 1 --renderer dxr --shot artifacts\dxr-m56\lot_scene.png` | exit 0 in 10.1 s; scene built (722 objects, 620 walls, 19 roofs, 9 terrain paints); `scene geometry uploaded: 2073 meshes, 5967 primitives, 81.97 MB vertices + 5.54 MB indices`; `native raster frame 1280x800: 3641 draws (3632 opaque, 9 layered, 956 blended skipped), 938000 triangles`; wrote `lot_scene.png` (229,334 B); `1 off-screen frames, 0 debug errors, 0 debug warnings` |
| 2 | SDL GPU baseline at the same camera and size | same + `--renderer sdlgpu`, target `lot_scene_sdlgpu.png` | exit 0; `drawing with NVIDIA GeForce Turing-class GPU, driver 32.0.16.1062 (direct3d12)`; wrote 1280x800 PNG — side-by-side in §5 |
| 3 | Lot, `--gpu-debug` | same as #1 + `--gpu-debug`, target `lot_scene_gpudebug.png` | exit 0; **0 stderr lines**, `0 debug errors, 0 debug warnings` (after fixing debug warning #820 by passing a clear value to the off-screen target), only the informational GBV startup message (#1016) |
| 4 | Lot, `--bench 5` | same as #1 + `--bench 5`, target `lot_scene_bench.png` | exit 0; `5 frames timed: gpu frame: 5 calls, 8.311 ms on average, 9.439 ms longest` (1280x800, off-screen path incl. target creation, fence wait and 4 MB read-back copy); 16 off-screen frames; 0 debug errors/warnings |
| 5 | Determinism | SHA-256 of #1, #3, #4 outputs | all three files identical: `b5f4d79e31351dfc…` |
| 6 | Lot live (no shot): present the scene, resize, close; **window-only** captures | `neots2.exe "<install>" <lot> --seed 1 --renderer dxr`; `grab_window.py --pid <pid> --client` while the window was behind other windows; external `MoveWindow` to 900x560, capture again, `WM_CLOSE` | exit clean after summary; `native raster frame 1280x800: 3639 draws (3630 opaque, 9 layered, 948 blended skipped), 938793 triangles`; `swapchain resized to 1201x709`; `902 frames presented in 5.75 s (6.4 ms average), 0 off-screen frames, 0 debug errors, 0 debug warnings`; captures `live_scene_initial.png` (1280x800 client) and `live_scene_resized.png` (1201x709 client) show the lot through the native renderer; 0 stderr lines |
| 7 | Main menu `--shot` still falls back to the pattern | `neots2.exe "<install>" --menu --user baseline-save --size 1280 720 --renderer dxr --shot …` | exit 0; no scene uploaded before the menu picture, so `recordFrame` draws the pattern: pixel verify PASS (1280x720, 0 mismatches, 17,012 markers, 48 boundary skipped) — M5.5 behaviour intact |
| 8 | SDL GPU still the default/fallback | #2 above (explicit `--renderer sdlgpu`); default path unchanged by the diff (only `CMakeLists.txt` shader list and `src/render/dxr/*` changed) | exit 0, SDL GPU renders the textured lot (see right half of §5) |

Startup timing: renderer ready in 0.33–0.59 s; scene geometry upload (first, 2073 meshes) added ~0.2 s on this machine; the `--time 3` shot rebuilds once more when the scene grows from 2064 to 2073 meshes (`addMeshes`), then skips further `addMeshes` calls with the same mesh count.

## 5. Visual evidence (A/B)

`artifacts/dxr-m56/lot_ab_side_by_side.png` (640x400 halves of both 1280x800 shots, same lot, same `--time 3 --seed 1` camera, captured with window-only / off-screen paths):

- **Left — native D3D12 raster (`lot_scene.png`):** the lot's full opaque geometry from the baseline camera: the L-shaped house with its towers, all roofs and wall segments, the perimeter fence, palm trees along the fence and in the yard, the bushes, and the interior furniture (counters, tables, beds and shelves visible through the cutaway). Depth, culling and winding are consistent (no inside-out shells, no z-fighting blooms); draw order matches the plan.
- **Right — SDL GPU baseline (`lot_scene_sdlgpu.png`):** the same scene fully textured with terrain, lawn, pond/water, road, sky, roof/wall textures, foliage, light maps, shadows and glass.

Side-by-side layout, silhouettes, roof ridges, tower positions and tree/fence placement line up; the visible differences are exactly the features not yet implemented natively: no textures/material colours (flat cream from material colour × ambient/directional lights), no terrain/ground plane (ground is the terrain pass, not instances), no sky (clear colour), no water/pond, no foliage textures, no light maps, no shadows, no blended/transparent surfaces (glass, water, decals), no UI (the shot has none).

Other captures: `live_scene_initial.png`, `live_scene_resized.png` (window-client captures taken while the window was behind the operator's other windows), `menu_dxr_m56.png` (pattern fallback), `lot_scene_gpudebug.png` (identical pixels), previews `*_half.png`.

## 6. Performance

| Measurement | Value | Notes |
| --- | --- | --- |
| Renderer init | 0.33–0.59 s | includes both pipelines now |
| Scene geometry upload | 81.97 MB vertices + 5.54 MB indices | 2073 meshes / 5967 primitives; one-time per scene (+ one growth rebuild in the shot path) |
| Frame build + GPU, 1280x800, off-screen | 8.31 ms average, 9.44 ms longest (`--bench 5`) | 3641 draws / 938,000 triangles; includes per-frame target/readback creation, fence wait and CPU row copy; flat shader has no texture fetches |
| Live window loop, 1280x800 → 1201x709 | 6.4 ms average over 902 frames (5.75 s) | `Present(1,0)` vsync; scene raster only (no sky/UI/shadow passes yet) |
| Determinism | identical SHA-256 across plain / `--gpu-debug` / `--bench` shots | seed 1, time 3 |

Frame-plan cost (CPU) is included in the numbers above; there are 3641 `uniformsFor` calls + 3641 `memcpy`s of 464 bytes + 3641 `SetGraphicsRootConstantBufferView` + draws per frame.

## 7. Limitations and things not verified

- **Flat, texture-less shading.** `dxr_scene.frag.hlsl` reads neither textures nor light maps/normal maps; materials show their `FragmentUniforms::color` × ambient + directional lights (or unlit), two-sided. `hasImage`/`hasEnvCube`/`hasFadeFrom` are false. Alpha-tested surfaces render opaque.
- **No terrain, sky, water, road, imposters.** Those are separate passes in the SDL renderer (`drawTerrain`, `drawSky`, `drawWater`, … at `renderer_draw.cpp:877-915`) and are not implemented natively yet; the lot's ground therefore shows the clear colour in the native shot.
- **No blended list.** `blended` draws are counted in the log and skipped (`956 skipped` in the shot frame). No glass, water surfaces, decals, precipitation or sky effects.
- **No skinning.** `skinReady` is false, so skinned primitives (Sims) are skipped by `collectDraws`; the lot shot's geometry is static + placed instances only.
- **No UI, sprites, particles, film effects, AO, censor, held view/inset, or prepared-scene pictures.** `drawInstancesToImage` still returns `nullopt`; `setSprites` is a no-op; `capabilities()` keeps every optional feature flag false.
- **Scene growth re-packs everything.** `addMeshes`/`replaceMeshes` rebuild the whole vertex/index buffer pair (~0.2 s for this lot) rather than appending; fine for the shot path and rare growth, not for per-frame churn. Live lot runs that change the mesh set will hitch.
- **Live run had no UI** in the window (UI sprites are not drawn natively); the window title bar updates normally, and input/camera still work through SDL as before.
- **Menu live / neighborhood / non-lot scenes** were not re-verified with native raster beyond the menu `--shot` pattern check; the neighborhood scene uses terrain + water + sky passes that are not drawn natively yet (a neighborhood `--renderer dxr --shot` would show instances only over the clear colour).
- **Device removal** and **fallback** logic are unchanged from M5.5 (fallback verified there: missing shader → SDL GPU); the new missing-shader message for `dxr_scene.*.dxil` follows the same path but was not re-tested by renaming.
- `dxr_scene.*.hlsl` is a first-pass shader set; the real material shader (`scene.frag.hlsl` port or a native equivalent) replaces/extends it in M5.7.

## 8. Next smallest task — M5.7: textured materials and UI sprites through the native backend

1. **Textures and images.** `SceneState` uploads `scene.images` as `R8G8B8A8_UNORM` textures (decode via `image_levels.hpp` helpers as the SDL renderer does; start with the main level only, no mips/DXT), a 1×1 white stand-in, SRV descriptor table + sampler (repeat/clamped) in the root signature, `hasImage(index)` true for uploaded images, and `dxr_scene.frag` samples `baseTexture`/`baseSampler` like `scene.frag.hlsl`'s `showTexture` path: `color × texture`, `alphaCutoff` discard for `AlphaMode::Mask`, `alphaReplicate`, `lightMap` gain with the scene's floor/wall light maps (`lightMaps` images uploaded as single-level textures).
2. **Sky and ground.** Port the sky pass (`sky.vert/frag`) and the terrain ground (for a lot: `PaintedTerrain` grid via `terrain_mesh.hpp` helpers, or the lot's ground mesh if it is part of the scene) so the A/B no longer shows the clear colour around the house.
3. **UI sprites** (`render::Sprite` list from `showSprites`) with `ui.vert/frag` logic: textured/colour quads in pixel space over the scene, so the live window shows the real UI.
4. Acceptance: `--renderer dxr --shot` on `N001_Lot82` shows textured walls, floors, roofs, furniture and the sky/ground at the same camera as `artifacts/dxr-m56/lot_scene_sdlgpu.png`; side-by-side review recorded; alpha-masked cutouts verified on a fence/plant; `--gpu-debug` 0 errors/warnings; frame time recorded; `--menu` live shows text and panels; SDL GPU default unchanged.
