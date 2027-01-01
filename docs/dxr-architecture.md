# DXR Renderer Architecture (Draft, Strategy C)

Status: `IN PROGRESS` — design target for M2+; no code exists yet. Ownership and decision rationale: `docs/dxr-integration-decision.md`.

## 1. Placement in the engine

- New directory `src/render/dxr/` (Windows-only), added to `ts2render` behind `if(WIN32)` + option `NEOTS2_DXR` (default OFF until stable), compile definition `NEOTS2_DXR=1`.
- `make_renderer.hpp/.cpp`: add `Backend::NativeDxr`; `available()` returns whether the build has it (compile-time); `backendNamed("dxr")`; `makeRenderer` constructs `NativeDxrRenderer(platform::Window&, shaderFolder)` and performs runtime DXR capability probing, throwing `std::runtime_error` with the exact reason when unsupported.
- `app/main.cpp` `--renderer` usage text extended; `app/open_renderer.cpp` message made backend-neutral; launcher combo adds a "Direct3D 12 + DXR (experimental)" entry, still opt-in.
- Default backend, SDL GPU renderer, GL2 renderer and all non-Windows builds untouched.

## 2. Internal structure (proposed)

| Module | Responsibility |
| --- | --- |
| `dxr/device.*` | Adapter enumeration (`IDXGIFactory6`, preference HIGH_PERFORMANCE), output/HWND adapter match, `D3D12CreateDevice`, feature/tier queries (`OPTIONS5.RaytracingTier`, shader model, binding tier), debug layer enable via `render::debugChecks()`, device-removed reason reporting |
| `dxr/swapchain.*` | `IDXGISwapChain4` on the SDL HWND, flip model, resize/minimise, present modes mapped from `setWaitForScreen` |
| `dxr/descriptors.*` | Shader-visible CBV_SRV_UAV heap allocator, RTV/DSV heaps, sampler heap |
| `dxr/resources.*` | Comitted-upload/default buffers, textures, readback buffers, per-resource state tracking, deferred release on fence values, GPU VA bookkeeping |
| `dxr/shader.*` | DXC build integration (separate `lib_6_3`/`vs_6_x`/`ps_6_x` profiles for the native shader set), PSO library + hit/miss/raygen tables, root signatures |
| `dxr/accel.*` | BLAS cache keyed by (mesh index, mesh version), TLAS per frame-in-flight, scratch/result allocators, build flags, compaction (later) |
| `dxr/snapshot.*` | Immutable per-frame `SceneSnapshot` built on the render thread from `RendererState` + `scene::Scene` (geometry refs, transforms, visibility masks, material IDs, lights, camera) — the only input to ray tracing |
| `dxr/renderer.*` | `NativeDxrRenderer final : public RendererState, private ResourceQuery` — implements `IRenderer` (69 pure methods) |
| `dxr/raster.*` | Native raster path for UI sprites, particles, fullscreen passes (sky, film effects, held view/inset composite, censor) and the M2 diagnostic clear/triangle |
| `dxr/offscreen.*` | `drawToFile`, `drawViewToImage`, `drawInstancesToImage`, prepared-scene pictures via render target + readback buffer |

## 3. Frame structure (hybrid target, after M4)

1. Begin command list; barrier/transition back buffer.
2. Build/refresh TLAS from `SceneSnapshot` (BLAS cached; static ones uploaded at scene prepare time).
3. Raster pass: sky/clear, geometry via native raster **or** primary rays — see §4.
4. Ray work (when enabled per milestone): primary visibility (optional), shadow/visibility rays to lights (M5), reflection rays for classified materials (M6), AO rays (M6).
5. Raster overlays: water/transparent surfaces as currently deferred, particles, sprites/UI, film effects, held view/inset, censor.
6. Present.

## 4. Primary visibility vs raster

The first working native renderer (M3) should draw the scene with **native raster** using `FramePlan::collectDraws` output (opaque/layers/blended) to reproduce the baseline image and validate transforms/winding/shaders. Ray tracing then enters as additional passes (shadow rays first, then reflections, AO) composited with the raster result; a ray-traced primary visibility pass replacing raster draws is a later decision after measuring.

This keeps the initial risk low: the scene comes through the same CPU-side plan the SDL renderer uses, and each ray-traced effect is added and A/B-tested against the reference.

## 5. Synchronisation and lifetime

- 2 frames in flight (`FrameContext { allocator, list, fenceValue, TLAS, snapshot }`), one direct queue.
- Uploads: frame-recycled upload arena, resets when its fence completes.
- Deferred release queue: resources retired with the fence value at which they were last used.
- `uploaded()`: true when the fence of the scene-swap upload completed.
- Device removal: any `Failed`/`DXGI_ERROR_DEVICE_REMOVED` → latch `deviceLost_`, record `GetDeviceRemovedReason()`, stop submitting, let the app's existing terminal path run.

## 6. Non-goals in the first prototype

- No SDL GPU interop, no shared resources/handles, no cross-device copies.
- No path tracing, no NRD/DLSS or vendor ray-tracing GI libraries, no Agility SDK requirement (runtime-provided D3D12 only; verify tier value at runtime). Tier 1.1 features only behind explicit checks; baseline `lib_6_3`.
- No changes to simulation, save or scene-building code.
- No modification of original game assets; any material metadata is external and optional (prompt §12).

## 6a. Runtime constraint discovered in M1 (must be respected by `dxr/accel.*` and `dxr/device.*`)

The OS D3D12 runtime here is `10.0.19041.5794`. It rejects the newer `D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE` flag. `dxr/accel.*` must create AS result buffers as `D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS` directly in `D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE`, scratch as `ALLOW_UNORDERED_ACCESS` in `COMMON`, and use `UAV` barriers after each build (no state transitions into the AS state). See `docs/dxr-smoke-test.md` §6. Whether to also ship an Agility SDK `D3D12Core.dll` (which would make the newer pattern available) is an open decision; the smoke test proves it is not required for Tier 1.0 dispatch.

## 7. Open questions

1. Root-constant size limits (D3D12: 256 bytes) vs the SDL path pushing large uniform sets (`VertexUniforms` with 8 object lights, `FragmentUniforms` etc. in `frame_plan.hpp`) — may need a constant buffer instead of inline root constants.
2. Constant buffer / descriptor indexing strategy (SM 6.5 supports bindless-style, but baseline `lib_6_3` + Tier 1.0 does not allow unbounded descriptor ranges to be assumed) — start with bounded descriptor tables.
3. Whether a native `scene.frag.hlsl` port (86 KB, depends on `sdl_gpu.hlsli` macros) is feasible with a thin compatibility header, or whether the shader set should be compiled from the same sources with a `NEOTS2_DXR` define. Decide in M2 with a compile spike.

## 8. As implemented in M5.5 (in-game shell)

`src/render/dxr/native_dxr_renderer.hpp/.cpp` is the first in-game form of this design: one `NativeDxrRenderer final : public RendererState` owning an `ID3D12Device5` (`D3D12CreateDevice` on the DXGI adapter that drives the monitor of the game's SDL window, `FL 12_0`), one direct queue, one command allocator/list, a fence, an `IDXGISwapChain4` created with `CreateSwapChainForHwnd` on `platform::Window::nativeHandle()`, 2 back buffers, RTV heap, root signature with two root constants and one diagnostic-pattern PSO. DXR is verified at init (`D3D12_OPTIONS5::RaytracingTier >= 1.0`, `ID3D12Device5` QI); no acceleration structure is created in-game yet. `--gpu-debug` turns on the debug layer, GPU-based validation, DRED and an InfoQueue drained into the game log. Every draw waits for the fence (one frame in flight); `draw()` returns false while minimised; swapchain resize happens on the frame the window's pixel size changed. The device-removal latch (`deviceLost()` after 30 failed frames, reason logged, no mid-session backend switch) and the init-failure path (`makeRenderer` throws, `app/open_renderer.cpp` falls back to `defaultBackend()`) follow §5 and §10. Scene upload, BLAS/TLAS, the ray-visibility set and shadow passes remain to be added on top of this shell (M5.6+); see `docs/native-backend-m55.md`.
