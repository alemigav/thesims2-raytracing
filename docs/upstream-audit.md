# Upstream Source Audit — NeoTS2 @ `1b67a931`

Audit date: 2026-12-30 (local machine clock).
Repository: `https://github.com/Asli-s/NeoTS2`, cloned to `thesims2-raytracing/`.
Branch/commit: `main` → `1b67a931c3cab7180922a30505b5bc3db409cb8b` — *"Credit Renkoto in the README"*, author date 2026-12-30 11:29:32 +0300.
Working tree after clone: clean. Feature branch `feature/native-dxr-renderer` created from it; only `docs/` added on it.

All paths below are relative to `thesims2-raytracing/` at that commit unless stated otherwise.

## 1. Re-verification of the prompt's starting facts (§2)

| Prompt claim (2026-12-30 snapshot) | Result at `1b67a931` | Evidence |
| --- | --- | --- |
| 64-bit reimplementation, loads data from the user's own install; targets D3D12/Metal/Vulkan | Confirmed | `README.md:3-18` |
| Playable but early; neighborhoods/lots/live/Buy+Build/CAS/CC/saving listed as working, some Sim behaviour and EPs rough | Confirmed verbatim | `README.md:21-38` |
| Windows build: CMake ≥3.20, VS 2022 + C++ workload + Windows SDK (DXC), SDL 3, FreeType 2.13 | Confirmed (README shows the same `cmake -S . -B build -A x64 -DSDL3_DIR=… -Dfreetype_DIR=…`) | `BUILDING.md:5-17`, `README.md:81-90` |
| `project(NeoTS2 VERSION 0.4.8 …)` | Confirmed | `CMakeLists.txt:2` |
| `ts2renderplan` shared CPU-side library from `frame_plan.cpp`, `mesh_pack.cpp`, … | Confirmed, plus `film_grain.cpp`, `shared_state.cpp`, `system_cards.cpp`; links `ts2scene` | `CMakeLists.txt:723-726` |
| `IRenderer` in `src/render/irenderer.hpp`, selector in `src/render/make_renderer.*` | Confirmed | `src/render/irenderer.hpp:76-495`, `src/render/make_renderer.hpp:14-38` |
| `Backend` names `SdlGpu` and `OpenGL2` | Confirmed | `src/render/make_renderer.hpp:14-17` |
| SDL GPU renderer `renderer*.cpp` + OpenGL 2 fallback | Confirmed (`NEOTS2_SDLGPU`, `NEOTS2_GL2` compile definitions) | `CMakeLists.txt:1125-1137` |
| `IRenderer::Capabilities` fields: `bumpMapping, floorWallNormalMapping, waterReflection, terrainLayers, gpuSkinning, anisotropic, threadedPrepare, offscreen, projectedShadows, maxTextureSize, mostSmoothEdgeSamples, keptFrames, blockTextures, refill` | Confirmed — exact same 14 members | `src/render/irenderer.hpp:42-57` |
| SDL 3.4.22 + `d3d12-descriptor-heap.patch`; markers `NEOTS2_D3D12_HEAP_FIX`, `_SUBMIT_UNLOCK`, `_HEAP_GUARD`, `_BLOCK_COPY`; CMake checks them | Confirmed | `third_party/sdl/README.md:1-4,21-45,76-77`; `CMakeLists.txt:878-932`; patch lines 1-25 define all four markers |
| Upgrade path: drop patch when SDL upstream includes fixes (issue #16369 → planned 3.6.0; #15348 → 3.6.0) | Confirmed | `third_party/sdl/README.md:12,43,46,58-59` |
| Public SDL GPU API exposes no D3D12 device/queue/command-list pointer | Confirmed against the release header | `SDL_gpu.h` (tag `release-3.4.22`, commit `4efb4a0d…`): device-property keys only `SDL_PROP_GPU_DEVICE_NAME_STRING / DRIVER_NAME / DRIVER_VERSION / DRIVER_INFO` (lines 2592-2595); no `ID3D12*` or native-handle getter anywhere in the header |
| `LICENSE` = MIT + Commons Clause | Confirmed | `LICENSE:1-22` (condition), `LICENSE:26-46` (MIT text) |
| `src/scene/scene.hpp` comments: game coordinates x/y ground, z up; `types.hpp` camera up = (0,0,1) | Confirmed | `src/render/types.hpp:19-30`, `src/scene/scene.hpp:1043-1046` ("skybox cube map (z up)") |
| Renderer switch points: `Backend`, `available`, `defaultBackend`, `backendNamed`, `prepareWindow`, `makeRenderer` | Confirmed, exact set | `src/render/make_renderer.hpp:14-38`, `.cpp:29-89` |

No claim from the prompt was found stale in this checkout.

## 2. Renderer selection — every switch point found

| Switch point | Location | Notes for adding a backend |
| --- | --- | --- |
| `enum class Backend { SdlGpu, OpenGL2 }` | `src/render/make_renderer.hpp:14-17` | Add a third enumerator; keep `SdlGpu` first so `defaultBackend()` stays unchanged |
| `available(Backend)` | `make_renderer.cpp:29-42` | Compile-time only today (`#ifdef NEOTS2_SDLGPU/_GL2`). A runtime-unavailable native backend must not report `true` here unless `makeRenderer` can fail cleanly |
| `defaultBackend()` | `make_renderer.cpp:44-46` | `SdlGpu` if built, else `OpenGL2` — must not change |
| `backendNamed()` | `make_renderer.cpp:48-56` | Names `"sdlgpu"` / `"gl2"`; a new name (e.g. `"dxr"`) goes here |
| `prepareWindow()` | `make_renderer.cpp:58-73` | Only GL2 needs window flags today; native D3D12 needs none (DXGI swapchain created on the HWND) |
| `makeRenderer()` | `make_renderer.cpp:75-89` | Constructs `SdlGpuRenderer(platform::sdlWindow(window), shaderFolder)` or `GlRenderer`; throws `std::runtime_error` on failure |
| CLI `--renderer <name>` (lot/shot path) | `app/main.cpp:361-366` | Rejects unknown/unavailable names |
| CLI `--renderer <name>` (`--menu` path) | `app/main.cpp:427-435` | Prints `sdlgpu or gl2`; message must be extended |
| Default selection | `app/main.cpp:275` | `defaultBackend()` |
| Startup failure/fallback loop | `app/open_renderer.cpp:14-34` | Retries with `defaultBackend()` only when the failed backend is **not** the default; logs "The OpenGL 2 renderer couldn't start" hard-coded (line 28) — text must become backend-aware |
| Launcher setting | `src/settings/launcher_settings.hpp:18-19`, `.cpp:83-89,176-178` | Key `renderer`, accepted values `"sdlgpu"` / `"gl2"` / empty; **the game never reads this file** |
| Launcher UI | `app/launcher/launcher_ui.cpp:28-35,593,878-889,908-915` | Combo box: "" = "Automatic (Direct3D 12)" (+ `gl2` when built) |
| Launcher → game hand-off | `app/launcher/game_start.cpp:98-105` | Passes `--renderer <value>` on the command line when non-empty |
| `--gpu-debug` | `app/diagnostics.cpp:245-246,291-297` | Calls `render::setDebugChecks(true)`; native backend must honour the same flag for the D3D12 debug layer |
| `deviceLost()` consumers | `app/menu.cpp:1854-1859`, `app/main.cpp:900-903` | Mid-session loss is **terminal** (error dialog / loop exit); no automatic re-create |
| Shader folder | `app/main.cpp:109-119` (`<exe>/shaders`, `.dxil` on Windows) | Copied post-build by `CMakeLists.txt:1209-1210` |

No in-game renderer switch exists: `app/graphics_options_panel.cpp` has no backend references.

## 3. IRenderer — what the contract actually is

- 106 virtual declarations inside `src/render/irenderer.hpp` (including 4 trivial virtual destructors and nested helper bases `PreparedBase`, `AdditionBase`, `PicturesBase`, `ImposterTexturesBase`): **69 pure virtual**, **32 with default bodies**, **5 `= default` destructors**. Full per-method table: `docs/renderer-interface-coverage.md`.
- `Capabilities` (`irenderer.hpp:42-57`) governs only optional settings/passes. It does **not** excuse any of the 69 pure methods.
- The interface spans: prepared-scene lifecycle (`prepare/upload/swap/uploaded`), background prepare (`threadedPrepare`, `prepareAddition`, `addPrepared`, `releaseUploaded`, `refillPrepared`), incremental scene edits (`addMaterials`, `changeMaterials`, `addMeshes`, `replaceMeshes`, `updateMeshVertices`, `setInstance`, `setImages`, `setImagePixels`), animation state (`setJoints`, `setMorphWeights`, `setEyes`, `setPlace`), 2D overlays (`setSprites`, `showSprites`, `showParticles`, `setSpriteScale`), off-screen paths (`drawToFile`, `drawViewToImage`, `drawInstancesToImage`, `startPreparedImages/takePreparedImages`), presentation controls (`setWaitForScreen`, `setKeepFrames`, `showAgain`, `drawKept`, `holdView/setHeldView/dropHeldView`, `drawInset/dropInset`), film effects, censorship, shadows/lighting switches, and diagnostics (`backend`, `device`, `benchmark`).
- `RendererState` (`src/render/shared_state.hpp:20`) is an abstract base implementing `IRenderer` and holding the CPU mirror of the scene (`materials_`, `instances_`, `visible_`, `jointData_`, option flags, shadow state …). `SdlGpuRenderer final : public RendererState, private ResourceQuery` (`renderer.hpp:56`). A native backend can reuse `RendererState` for the same CPU state and `FramePlan` for CPU-side selection, exactly as the two existing renderers do.

## 4. Existing `ts2renderplan` boundary (facts that shape the DXR design)

- `FramePlan` (`src/render/frame_plan.hpp:494`) is a namespace-like struct of `static` functions — there is no `FramePlan` value object. The entry point is
  `FramePlan::collectDraws(const RendererState&, const ResourceQuery&, const FrameView&, std::vector<Draw>& opaque, std::vector<Draw>& layers, std::vector<Draw>& blended)` (`frame_plan.hpp:508-509`), called from `renderer_draw.cpp:665`.
- `FrameView` (`frame_plan.hpp:411-421`) carries camera, aspect, fovY, nearZ, height, `viewProjection`, `sun`. `Draw` (`frame_plan.hpp:433-444`) holds raw pointers to `GpuPrimitive`, `scene::Instance`, `scene::Material`, plus `layer`, `depth`, `sun`, `lighter`.
- **The draw lists are camera-frustum culled** (instance 64-block test `frame_plan.cpp:693-699`, mesh box `:708`, skinned box `:709`, primitive `boxOutside` `:716-719`), and contain screen-space LOD choices (`Lighter` lists via `pixelsPerUnit`, `frame_plan.cpp:663-678,711`). Therefore the plan is **not** a ray-visibility geometry set; a TLAS cannot be built from it (see `docs/ray-visibility-policy.md`).
- Geometry data itself is renderer-neutral: `GpuPrimitive`/`GpuMesh`/`MeshData` (`src/render/mesh_pack.hpp:46-112`) carry vertex floats (17 floats/vertex, `kVertexFloats`), 32-bit indices, skin stream (4 joints/4 weights, morph vertex id, eye UVs), morph deltas. `packMesh` (`mesh_pack.hpp:142`) builds them from `scene::Mesh` + `scene::Material`. The SDL-specific two-stream packing (`gpuStreams`, `kGpuVertexBytes=32`, `kGpuExtraBytes=20`, `mesh_pack.hpp:24-26,115-121`) is a separate, optional step.
- `GpuPrimitive` also stores raster-only facts (lighter lists, `alphaSort`, `groupIndex`, shadow-group flags, mirror plane). Useful subsets for DXR: `firstVertex`, `firstIndex`, `count`, `vertices`, `material`, `skinned`, `source`, box, `noShadow`.
- `RendererState` is mutated by the app through `IRenderer` setters and by `FramePlan::refreshInstanceBlocks/refreshSkinBoxes`; `Draw` pointers are valid only while those vectors are unchanged.

## 5. SDL3 GPU renderer — ownership and pipeline (summary)

- `SdlGpuRenderer` owns one `SDL_GPUDevice*` created in its constructor (`renderer.cpp:53`), claims the window (`renderer.cpp:63`), sets 1 frame in flight (`renderer.cpp:72`), loads precompiled DXIL from `<exe>/shaders` (`renderer_pipelines.cpp:45-58`, `renderer_internals.hpp:70-86`), and destroys everything in `destroy()` (`renderer.cpp:96-197`).
- The app builds scenes **on `std::async` worker threads while the main thread draws**, sharing that single `SDL_GPUDevice` (`capabilities().threadedPrepare == true`; `prepare()` at `renderer_upload.cpp:291-300` passes `device_`; lock `geometryLock_` at `renderer.hpp:799-803`; app call sites e.g. `app/game_lot_load.cpp:181,328,548`).
- Frame pass order (from `renderer_draw.cpp:623-710`): uploads → shadow maps (`frameShadows` :655) → caustics (:658) → `collectDraws` (:665) → pool/sea reflections (:671-685) → occlusion/AO (:693-697) → main pass (:703; sky, opaque, terrain, imposters, roads, alpha layers, water, blended, sprites) → censor (:702,918) → film effects (:706) → UI sprites over film (:707). `drawInset` renders a whole second view into a texture used as sprite `kInsetTexture`.
- Skinning/morphs/eyes are GPU vertex-shader work fed from a root-constant-addressed `ByteAddressBuffer` (`skinned.vert.hlsl:1-57`, upload `renderer_scene.cpp:914-945`). World-space skinned vertex output is never materialised on the CPU.
- Device loss: `noteFrame` marks `deviceLost_` after 30 consecutive failed frames (`renderer.cpp:256-268`), logged with `SDL_GetError()`.
- Only one file in `src/` uses native D3D12/DXGI: `src/render/gpu_report.cpp:17-19` — it **dynamically loads** `dxgi.dll`/`d3d12.dll` to log adapters, feature level, shader model, binding tier, `OPTIONS13`, and `IDXGIAdapter3::QueryVideoMemoryInfo` (`gpu_report.cpp:52-156,178-202`). This is a precedent for diagnostics only, not a rendering interop path.

## 6. Platform window facts relevant to Strategy C

- `Window::create` calls `SDL_CreateWindow` (`platform_sdl3.cpp:388-422`); GPU rendering adds no window flag. `Window::nativeHandle()` returns the Win32 `HWND` through the documented property API: `SDL_GetPointerProperty(SDL_GetWindowProperties(w), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr)` (`platform_sdl3.cpp:454-460`).
- Window lifetime: member of `Window`; `SDL_DestroyWindow` in its destructor (`platform_sdl3.cpp:383-386`). A native swapchain must be released **before** the SDL window is destroyed (destruction order in `app/main.cpp` around the `window` unique_ptr; to be confirmed when coding M2).
- `platform::Window` is an abstract `ts2::platform` type; only SDL3/SDL1.2 implementations exist. A native backend can keep using it and read `nativeHandle()`.

## 7. Scene data model (top-level facts; details in `docs/scene-to-dxr-map.md`)

- `scene::Scene` (`src/scene/scene.hpp:1026-1154`) owns `images`, `materials`, `meshes`, `instances`, `walls`, `terrain` (`PaintedTerrain`), `skybox`, `envCubes`, `lightSets`, `lightMaps`, `actors`, `objectActors`, `placedObjects`, plus lot callbacks. Everything is CPU-resident before upload; the renderer receives it by `const scene::Scene&`.
- `scene::Instance` (`scene.hpp:466-601`) is rich: transform (`scene::Transform`, `scene.hpp:23`), mesh index, `part` (Object/Floor/Roof/Wall/WallHub/Skirt/Grid/…), `level`, `hidden`, cut state (`cut`, `loweredEnds`, `walls`), light maps, snow, light sets, material overrides by `setMaterials`, `shapeColor`, `refusedLook`, `noReflection`, imposter links, `detailMesh`, seasonal model, shadow facts.
- `scene::Material` (`scene.hpp:133`) has `AlphaMode { Opaque, Mask, Blend, Layer, Add, Sum, Brighten }` (`scene.hpp:73`) and `TextureUse {…}`/`Shown { Always, ByDay, AtNight }` (`scene.hpp:203-213`); `scene::Primitive` (`scene.hpp:327`) and `scene::Mesh` (`scene.hpp:393`) hold the base geometry and skin/morph descriptions.
- Wall cutaway is decided **upstream of the renderer** in `src/scene/view.hpp:15` (`enum class WallView { Up, Cutaway, Down }`) / `src/scene/view.cpp`; the renderer only sees the resulting instance set and `Instance::cut`/`walls`/`visible_`.

## 8. Consequences for the DXR programme

1. The clean extension surface is: new `Backend` enumerator + `available/defaultBackend/backendNamed/prepareWindow/makeRenderer` + launcher/CLI text + `open_renderer.cpp` message + a new class deriving from `RendererState` (and reusing `MeshPack`/`FramePlan` where they fit). No parallel game loop is required by the source.
2. The renderer is a large behavioural contract (69 pure methods). A DXR backend that only implements `draw()` would break menu, UI, cutscenes, portraits, imposters, off-screen captures and prepare threading.
3. The existing `FramePlan` draw lists cannot be used as the ray-tracing geometry set (camera-culled, LOD-ed, raster-sorted). An explicit ray-visibility set must be built from `RendererState::visible_` + `scene::Scene` instance/part/cut state.
4. Skinned Sims are GPU-posed; a DXR BLAS for animated Sims requires a CPU/GPU pose materialisation step (separate strategy, Milestone 10).
5. Upstream is moving (active commits); this audit must be repeated on the commit actually built.
