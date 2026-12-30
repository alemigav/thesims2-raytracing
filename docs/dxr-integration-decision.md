# DXR Integration Decision

Status: **VERIFIED** for the source evidence this decision rests on (checkout `1b67a931`, SDL 3.4.22 release header, runtime probe on this machine). The integration itself is `NOT STARTED`.

## 1. Decision

**Strategy C — a dedicated native Direct3D 12 / DXR renderer backend inside `ts2render`, implemented as a new `ts2::render::Backend` that satisfies the existing `IRenderer` contract and reuses `RendererState`, `MeshPack` and the parts of `ts2renderplan` that are not raster-specific.**

SDL 3 remains the platform layer only: window creation, input/events, audio, timers, clipboard, gamepads. In native mode SDL GPU is not initialised at all — no `SDL_CreateGPUDevice`, no `SDL_ClaimWindowForGPUDevice`, no SDL swapchain for that window. The native backend owns the D3D12 device, direct queue, command allocators/lists, descriptor heaps, resources, fences, DXGI swapchain, presentation and DXR objects.

The backend is **opt-in** (launcher entry + `--renderer`), never the default, and leaves the SDL GPU renderer buildable and selectable on every platform.

## 2. Alternatives and why they were rejected

### Strategy A — supported interop with SDL GPU in the same device/queue: **rejected**

Evidence from the exact SDL release the project pins (`libsdl-org/SDL` tag `release-3.4.22`, commit `4efb4a0d95e8187a77f2574d197e6843e483c5bf`; header `include/SDL3/SDL_gpu.h`, 182,900 bytes, inspected locally):

- `SDL_GPUDevice` is opaque. The only device-introspection entry points are `SDL_GetGPUDeviceDriver`, `SDL_GetGPUShaderFormats`, `SDL_GetGPUDeviceProperties` (header lines around the exported declarations) and the property keys `SDL_PROP_GPU_DEVICE_NAME_STRING`, `_DRIVER_NAME_STRING`, `_DRIVER_VERSION_STRING`, `_DRIVER_INFO_STRING` (lines 2592-2595).
- A search of the whole header for `ID3D12`, `ID3D*`, `GetNative`, `Interop`, `void *` handle getters returns **nothing**. The `SDL_PROP_GPU_DEVICE_CREATE_D3D12_*` keys that do exist (lines 2390-2393) are *input* properties for `SDL_CreateGPUDeviceWithProperties` (allow-fewer-resource-slots, semantic name, Agility SDK version/path) — they configure creation, they do not hand back a device, queue, or command list.
- `SDL_PROP_RENDERER_D3D12_*` belongs to the separate 2D `SDL_Renderer` API and is not usable here (as the prompt §20.3 also warns).
- The SDL patch NeoTS2 applies (`third_party/sdl/d3d12-descriptor-heap.patch`, 17,716 bytes, 4 markers) touches descriptor-heap sizing, submit-lock/error paths, heap-guard on OOM and block-aligned mip copies. It does not add any interop surface; it hardens private internals that a DXR pass would then have to cooperate with invisibly.

Getting `DispatchRays` onto SDL's command stream would require reaching into `SDL_GPUDevice`'s private D3D12 structs, guessing descriptor-heap contents and submit ordering, and re-deriving the resource states SDL tracks internally. Constraint 3–6 of the prompt forbids exactly that. **Rejected.**

### Strategy B — maintained SDL3 D3D12 backend fork exposing an interop API: **rejected for now**

Possible in principle, but it means owning a fork of SDL's D3D12 backend *on top of* the existing NeoTS2 patch, defining ownership/synchronisation/resource-lifetime contracts for descriptor heaps, submit locks and swapchain acquisition across two masters (SDL GPU and DXR), and rebasing against every SDL release (upstream itself plans the relevant fixes for SDL 3.6.0, `third_party/sdl/README.md:12,43`). The complexity exceeds that of a native backend, and it keeps the DXR renderer hostage to SDL internals for no gain. **Rejected** — revisit only if SDL ever ships a documented GPU interop API (then this becomes Strategy A).

### Strategy D — compute-shader BVH tracer: **not a substitute**

Kept only as a possible diagnostic experiment if native DXR is ever blocked on this machine. It is not native hardware ray tracing and must never be presented as the target implementation.

## 3. Evidence inspected

| Area | What was inspected |
| --- | --- |
| NeoTS2 checkout | `1b67a931c3cab7180922a30505b5bc3db409cb8b`, clean; report in `docs/upstream-audit.md` |
| Renderer contract | `src/render/irenderer.hpp` (106 virtual entries: 69 pure, 32 default bodies, 5 `= default` dtors); `docs/renderer-interface-coverage.md` |
| Selection | `src/render/make_renderer.hpp:14-38`, `.cpp:29-89`; `app/main.cpp:275,361-366,427-435`; `app/open_renderer.cpp:14-34`; `src/settings/launcher_settings.*`; `app/launcher/*` |
| Shared CPU layer | `src/render/shared_state.hpp/.cpp` (`RendererState : public IRenderer`), `frame_plan.hpp/.cpp` (`FramePlan::collectDraws`, `FrameView`, `Draw`, culling), `mesh_pack.hpp/.cpp` |
| SDL GPU renderer | `renderer.hpp` (831 lines), `renderer.cpp`, `renderer_draw.cpp`, `renderer_scene.cpp`, `renderer_upload.cpp`, `renderer_pipelines.cpp`, `renderer_film.cpp`, `renderer_inset.cpp`, `renderer_censor.cpp`, `renderer_occlusion.cpp`, `renderer_sun_shadows.cpp`, `renderer_lamp_shadows.cpp`, `renderer_object_shadows.cpp`, `upload_pass.*`, `gpu_report.cpp` |
| Platform | `src/platform/platform.hpp`, `src/platform/sdl3/platform_sdl3.cpp` (window creation :388-422, `nativeHandle()` :454-460, destruction :383-386), `window_frame_win32.cpp` |
| Scene | `src/scene/scene.hpp` (`Scene` :1026-1154, `Instance` :466-601, `Material` :133, `Primitive` :327, `Mesh` :393, `PaintedTerrain` :665, `ObjectLighting` :908, `Light` :910), `src/scene/view.hpp:15` (WallView) |
| Build | `CMakeLists.txt` (SDL checks :878-932, DXC :938-945, shader rules :996-1074, `ts2render`/`ts2render_gl` :1123-1137, deploy :1206-1213, launcher :1269-1292) |
| SDL | `third_party/sdl/README.md`, `d3d12-descriptor-heap.patch`; public `SDL_gpu.h` at `release-3.4.22` |
| Runtime | D3D12 probe output in `docs/hardware-capabilities.md` |

## 4. Ownership model (one GPU owner)

| Object | Owner in native mode | Created / destroyed | Notes |
| --- | --- | --- | --- |
| `SDL_Window` | `ts2::platform::Window` (SDL) | existing path, `Window::create` (`platform_sdl3.cpp:388-422`) | No `SDL_WINDOW_*` GPU flag needed; no SDL GPU device exists |
| `HWND` | SDL window | borrowed via `Window::nativeHandle()` → `SDL_PROP_WINDOW_WIN32_HWND_POINTER` (`platform_sdl3.cpp:454-460`) | Documented API; lifetime = SDL window lifetime |
| `IDXGIFactory6` | native renderer | created in `makeRenderer`, released last | Used to pick the adapter that owns the window's output |
| Adapter matching | native renderer | — | See §5 |
| `ID3D12Device5` | native renderer | `D3D12CreateDevice(adapter, FL 11_0/12_0)`; released after all children | Debug layer enabled when `render::debugChecks()` is true (same `--gpu-debug` switch) |
| Direct queue (`ID3D12CommandQueue`) | native renderer | one queue for all work (graphics + compute + AS builds) | Single-queue design removes cross-queue fence complexity; AS builds asynchronously on the same queue where the API allows |
| Command allocators / `ID3D12GraphicsCommandList4` | native renderer | one bundle set per frame-in-flight (start with 2) | `DispatchRays` on list4 |
| Descriptor heaps (CBV_SRV_UAV, RTV, DSV, Sampler) | native renderer | persistent shader-visible heap(s) with own allocator | No SDL heaps exist in this mode |
| Resources (buffers, textures, render targets, readback) | native renderer | allocation service of the backend; frame-recycled upload arenas; deferred release queue keyed on fence values | State tracked by an explicit per-resource state field |
| Acceleration structures | native renderer | BLAS cache by mesh id beyond frame retirement; TLAS per frame-in-flight | Separate memory accounting (Milestone 4+) |
| Fences | native renderer | `ID3D12Fence` per frame-in-flight + one "retire" fence | `uploaded()` maps to the retire fence; `deviceLost()` to `GetDeviceRemovedReason()` |
| Swapchain (`IDXGISwapChain4`) | native renderer | `CreateSwapChainForHwnd(queue, hwnd, …)`; `ResizeBuffers` on WM_SIZE; released **before** `Window` is destroyed | Flip model; `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING` only if the present path adopts `setWaitForScreen(false)` (tearing supported per probe) |
| Presentation | native renderer | `Present(1, 0)` for wait-for-screen, `Present(0, ALLOW_TEARING)` otherwise | `setWaitForScreen`, `screenRefreshRate` via `IDXGIOutput`/`EnumDisplaySettings` |
| SDL subsystems (events, audio, timers, gamepads, clipboard, message boxes) | SDL as today | unchanged | `platform::*` untouched |

No resource is ever created by SDL GPU or shared with it; there is no cross-device or cross-API resource sharing.

## 5. Adapter, window and swapchain as one design (prompt §20.4)

- Enumerate adapters with `IDXGIFactory6::EnumAdapterByGpuPreference(DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE)` (the probe on this machine returns exactly one hardware adapter, so the common case is trivial).
- For window presentation, resolve the DXGI output that hosts the SDL window's monitor (from `MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY)` → `IDXGIOutput` → `IDXGIAdapter`) and **require** it to equal the chosen device adapter. If not (hybrid/multi-monitor), fail initialisation with a clear log and fall back — do not silently present across adapters.
- The swapchain is created on the HWND obtained above; alt-tab/minimise is handled by skipping `Present`/work while `IsIconic(hwnd)` or SDL reports minimized (the current renderer returns `false` from `draw` in that state; the native backend must do the same).
- Resize: `ResizeBuffers` must be preceded by releasing all back-buffer references and waiting on the queue fence; failure resurrects as a normal initialisation error, and the loop retries on the next frame.

## 6. UI and non-scene systems

The existing UI is not an engine scene graph; it is a flat list of textured quads (`render::Sprite`, `types.hpp:41-47`) plus particle quads, drawn on top of (and partly under) film effects, with textures uploaded by `setSprites` and whole-view captures (`kInsetTexture`, `holdView`, `drawInstancesToImage`, `drawFilm`). Therefore the native backend must provide, in raster mode on its own D3D12 pipeline:

- textured/alpha-blended sprite quads (the existing `ui.vert.hlsl`/`ui.frag.hlsl` logic is HLSL and can be recompiled for the native pipeline as `vs_6_x`/`ps_6_x`),
- particle quads (`particle.vert/frag.hlsl`),
- off-screen render+readback (`drawToFile`, `drawViewToImage`, `drawInstancesToImage`, prepared-scene pictures),
- film effects (`film_*.hlsl`) and the held-view/inset overlay textures — either ported raster passes or, initially, implemented through a shared "fullscreen quad" pass.

Whether the native backend can reuse the existing DXIL shaders unchanged depends on SDL's binding conventions baked into `sdl_gpu.hlsli` (register spaces/SDL slot layout). That is an implementation question for Milestone 2/3; the fallback is to keep the same HLSL math and own root-signature/shader resource layout in a `dxr/` shader set. Either way the *behavioural* contract is the `IRenderer` method and pixel-level comparison, not the shader files.

## 7. Does the native backend implement `IRenderer`? Yes — and how

- New class `NativeDxrRenderer final : public RendererState, private ResourceQuery` (namespace `ts2::render`, files under `src/render/dxr/`, compiled into `ts2render` only on Windows when `NEOTS2_DXR` is ON). Deriving from `RendererState` gives the same CPU-side scene mirror the SDL renderer and GL renderer use (`shared_state.hpp:20`), so all `RendererState`-implemented setters behave identically.
- All 69 pure methods must be implemented. The 32 default-bodied methods are audited individually in `docs/renderer-interface-coverage.md`; where the default body is "do nothing / return false/null", the backend either implements the feature or relies on the documented safe fallback (e.g. `startPreparedImages` returning null makes High lot imposters fall back — the call sites must be re-checked before relying on it).
- `Capabilities` returned by the native backend start conservative and honest: `threadedPrepare = false` at first (all uploads on the render thread — avoids the multi-thread `ID3D12Device` sharing problem the SDL renderer solves with locks), `keptFrames = false`, `projectedShadows = false` until ported, etc. Every false flag must be traced to the exact engine code it suppresses (next audit pass, `renderer-interface-coverage.md` column "capability guard").
- `threadedPrepare` stays `false` until a deliberate design for worker-thread uploads exists (e.g. a command-recording allocator per worker with a serialized queue submission, or main-thread replay). This is a behaviour difference from the SDL renderer that the app already tolerates via the capability flag.

## 8. `ts2renderplan` reuse / extension / rejection

| Piece | Verdict | Reason |
| --- | --- | --- |
| `RendererState` CPU mirror | **Reuse as-is** | Same base class the SDL and GL renderers use |
| `MeshPack` (`packMesh`, `MeshData`: 17-float vertices, 32-bit indices, skin/morph streams) | **Reuse as geometry source**; ignore `gpuStreams()` (SDL-specific 32+20 byte split) | API-neutral per `mesh_pack.hpp:1-3`; triangle data can feed BLAS input directly from `MeshData::vertices/indices` with a stride view |
| `FramePlan::collectDraws` (opaque/layers/blended lists) | **Reuse for the raster portion of the native frame**, not for ray tracing | Lists are camera-culled and screen-space LOD'd (`frame_plan.cpp:663-678,693-719`) |
| `DrawUniforms`/`uniformsFor` | **Possibly reuse for per-draw constants** | Pure CPU math, but naming/register conventions follow the SDL shaders; evaluate at M3 |
| `FrameView::make` | Reuse | Camera/aspect/near/far/viewProjection helper |
| `refreshInstanceBlocks`, `refreshSkinBoxes`, `meshShown` | Reuse | Keep the shared invalidation semantics |
| Shadow maps (`sunCasters`, `lampCasters`, `poolCasters`, `ShadowUniforms`) | **Do not reuse for ray tracing**; may reuse for raster shadow fallback | Raster shadow atlases are the thing ray-traced shadows are meant to replace |
| A ray-visibility geometry set / TLAS input list | **Missing — must be added** | Nearest existing material: `RendererState::instances_` + `visible_` + `scene::Scene` part/cut/imposter flags. Design in `docs/ray-visibility-policy.md`; propose an immutable per-frame `SceneSnapshot` produced on the render thread from `RendererState`, not from `FramePlan` |

## 9. Mutually exclusive modes

Yes. Selection is a single `Backend` value per process (`app/main.cpp:275,362,428`). In native mode `makeRenderer` constructs only the native renderer; SDL GPU is never created. In SDL GPU mode no native D3D12 rendering object is created (the existing `gpu_report.cpp` diagnostics remain). Both modes can be built into the same binary; only one is instantiated per run.

## 10. Failure behaviour

**Initialisation-time failure** (no DXR tier, no `ID3D12Device5`, device creation failure, adapter/window mismatch, swapchain failure, shader compile/load failure): `makeRenderer` throws `std::runtime_error` with the precise reason. `app/open_renderer.cpp:14-34` already catches, releases the window and retries with `defaultBackend()`; the message must be made backend-neutral, and the DXR reason logged. The default SDL GPU renderer path is unaffected.

**Runtime device removal** (after the native backend owns the window): the backend calls `ID3D12Device::GetDeviceRemovedReason()`, logs it, stops submitting, sets `deviceLost()` true, and must not attempt to keep presenting. The app currently treats `deviceLost()` as terminal (`app/menu.cpp:1854-1859`, `app/main.cpp:900-903`) and the SDL renderer has no mid-session recovery either. Transparent mid-session fallback to SDL GPU is **not** claimed: it would require tearing down the DXGI swapchain, creating an SDL GPU device on the same window, and reconstructing every GPU resource from `scene::Scene`/`RendererState`. The honest behaviour for M2 is: report, preserve any in-flight save (the app's existing path), and exit with the restart instruction; the prompt's fuller recovery path is a later, separately tested milestone.

**GPU memory exhaustion**: resource creation failure is reported with the failing size/kind; acceleration structures are budgeted against `IDXGIAdapter3::QueryVideoMemoryInfo` (`gpu_report.cpp:193-202` already shows the API); on failure, disable ray-traced features in a defined order or fail initialisation, never crash.

**Shutdown/resize**: release order = wait idle → release AS/views/descriptors/resources → release swapchain → release queue/device. SDL window destruction happens only after the renderer is destroyed (owned by the caller's `std::unique_ptr` ordering in `app/main.cpp`; to be enforced in the native renderer's destructor/driver by explicit release of swapchain in `~NativeDxrRenderer`).

## 11. Risks and unknowns

1. **Scale of `IRenderer`.** Porting all 69 pure methods and the optional passes (film, inset, held view, shadows, caustics, AO, imposter baking, prepared-scene pictures) is far more than "draw a frame". Risk of a long tail of nearly-working UI paths. Mitigation: implement in the order of the contract table, verify each against the SDL renderer with off-screen captures first (deterministic, no window focus issues).
2. **Shader portability.** Existing HLSL targets `vs_6_0/ps_6_0` via DXC and is written against SDL's binding conventions (`sdl_gpu.hlsli`). A native pipeline needs its own root signature/registers, or a compatibility layer. Unknown until M2 prototype.
3. **D3D12 debug layer availability at runtime** is confirmed on this machine, good for M1/M2.
4. **DXR tier 1.0 vs 1.1+**: runtime reports tier 12; baseline code must compile/run against `lib_6_3` Tier 1.0 semantics and only use RayQuery behind explicit checks.
5. **Upstream drift**: active repo; rebase cost grows with every upstream rendering change. Keep the diff additive (`src/render/dxr/`, small edits in `make_renderer.*`, `CMakeLists.txt`, launcher UI text).
6. **Windows-only**: guarded by `if(WIN32)`; macOS/Linux keep SDL GPU/GL2.
7. **No SDL GPU interop ever assumed** — if a future SDL adds one, re-evaluate Strategy A on its documented contract, not on this decision.

## 12. Minimal proof-of-concept plan

1. **M0 remaining** — build unmodified upstream (install patched SDL 3.4.22 + FreeType 2.13), capture baseline per `docs/baseline.md`. (Blocks everything runtime.)
2. **M1** — standalone `tools/dxr_smoke/` console target: D3D12 device on adapter 0, OPTIONS5 tier query, debug layer, root signature + one ray-tracing PSO with `lib_6_3`, one triangle BLAS + TLAS, shader table (64-byte records, 32-byte table alignment rules), `DispatchRays` to a UAV, readback verification of a hit pixel signature and a miss pixel signature, clean fence + release, repeatable. Deliverable `docs/dxr-smoke-test.md`.
3. **M2** — `NativeDxrRenderer` skeleton that only creates device/queue/swapchain on the SDL HWND, clears to a colour, presents, handles resize/minimise/alt-tab/shutdown, and is selectable with `--renderer dxr`; SDL GPU build untouched. Deliverable: no `IRenderer` game integration yet beyond the selection plumbing.
4. **M3+** — per `docs/progress.md` / prompt §9.

No integrated DXR code is written before step 1–2 pass.
