# M5.5 — Native D3D12 / DXR backend shell inside the game (Task E steps 1–2, 5–6)

Status: **VERIFIED** — the game itself creates, drives, presents and tears down the native Direct3D 12 / DXR renderer under `--renderer dxr`; the SDL GPU renderer remains the default and the fallback; the real scene raster through this backend (Task E step 4) is the next step and is **not** part of this milestone.

Branch: `feature/native-dxr-renderer` (local only; parent commit `1a91eea`). Base upstream commit `1b67a931c3cab7180922a30505b5bc3db409cb8b`.
Machine: Windows 10 Pro 22H2 19045, the test GPU (`10DE:1F07`, 8006 MB), driver 32.0.16.1062, OS D3D12 runtime 10.0.19041.5794, DXR tier 12 (1.0), binding tier 3.

All artifacts referenced below live outside the repository in the project-level `artifacts/dxr-m55/` folder. Log lines quoted here are from the redirected stdout/stderr files saved there.

## 1. Scope and what this milestone proves

M5.5 inserts the first real in-game checkpoint between the offline experiments (M1–M4, M5/M5b) and the remaining backend work, because nothing built so far had ever run inside the game process. It covers:

1. `Backend::NativeDxr` selection plumbing (`make_renderer.*`, `--renderer dxr`, launcher setting/choice under `NEOTS2_DXR`, CMake option `NEOTS2_DXR`, Windows + SDL 3 only).
2. `NativeDxrRenderer` (`src/render/dxr/`): a full `IRenderer` implementation deriving `RendererState` whose native D3D12 device, direct queue, DXGI flip-model swapchain, fence, debug layer and DXR-tier check live on the HWND of the SDL window the game already created — **no SDL GPU device is created** in this mode.
3. Deterministic diagnostic-pattern rendering (`dxr_pattern.vert/frag.hlsl`) through two game paths:
   - `draw()` → swapchain present inside the real game loops (lot loop `app/main.cpp:841-906`, menu loop `app/menu.cpp:1832-1864`);
   - `drawToFile()` / `drawViewToImage()` → native off-screen render target, read-back, PNG through `platform::savePng` (`app/main.cpp:819`, `app/menu.cpp:1595,2175`).
4. Failure behaviour: `makeRenderer` throws a precise `std::runtime_error`; `app/open_renderer.cpp:14-34` logs it with a backend-neutral name and falls back to the default SDL GPU renderer. `defaultBackend()` still returns `SdlGpu`.
5. SDL GPU stays default and selectable; regression shots with `--renderer sdlgpu` and with no `--renderer` after the change.

What this milestone does **not** do: it does not draw the scene, textures, sprites, particles or shadows through the native backend, it does not create acceleration structures in-game, and it does not implement mid-session fallback after device removal (prompt §20.6 — fail safely with the recorded reason, never flip backends). Every scene/UI upload method is present and accepted, but has no GPU effect yet.

## 2. Changes

| File | Change |
| --- | --- |
| `src/render/make_renderer.hpp:14-18,28-30` | `Backend::NativeDxr`; `backendLabel(Backend)` for user-facing fallback text |
| `src/render/make_renderer.cpp:15-16,44-47,64-66,70-78,107-110` | `NEOTS2_DXR` include, `available()`, `backendNamed("dxr")`, `backendLabel`, `makeRenderer` → `NativeDxrRenderer` |
| `src/render/dxr/native_dxr_renderer.hpp` (64 lines) | `NativeDxrRenderer final : public RendererState`; overrides the 27 `IRenderer` methods the shell implements |
| `src/render/dxr/native_dxr_renderer.cpp` (861 lines) | device/adapter/swapchain/pipeline/pattern/off-screen/teardown; debug-layer InfoQueue; DXR tier check; `Impl` pimpl keeps `<d3d12.h>` out of headers |
| `src/render/shaders/dxr_pattern.vert.hlsl`, `dxr_pattern.frag.hlsl` | diagnostic pattern (vs_6_0/ps_6_0, root constants b0 = target size): R/G gradient, constant blue, green disc (0, 204, 0), white crosshair |
| `app/open_renderer.cpp:28-33` | fallback log/message use `backendLabel(backend)` instead of hard-coded "OpenGL 2"; text is unchanged for GL2 ("The OpenGL 2 renderer couldn't start:") |
| `app/main.cpp:7,26,427-441` | usage text gains `dxr`; unknown-renderer message lists available names (`sdlgpu or dxr`, `… or gl2`, `… or dxr` when built) |
| `src/settings/launcher_settings.cpp:85,176` | accepts/persists `renderer=dxr` |
| `app/launcher/launcher_ui.cpp:34-37,894-896`, `launcher_ui.hpp:41`, `launcher_settings.hpp:18` | "Native DXR (experimental, Direct3D 12)" choice only when the launcher is built with `NEOTS2_DXR`; stored `dxr` is dropped on builds without it (same rule as `gl2`) |
| `CMakeLists.txt:999-1009,1021-1026,1158-1163,1304-1307` | `option(NEOTS2_DXR … OFF)`; only effective with `WIN32` + SDL 3; compiles `dxr_pattern.vert/frag` through the existing DXC/no-doubles rule into `<build>/shaders/dxr_pattern.*.dxil`; adds `src/render/dxr/native_dxr_renderer.cpp`, links `d3d12 dxgi`, defines `NEOTS2_DXR=1` for `ts2render` and `neots2-launcher` |

Not changed: any simulation, gameplay, save, scene-building, UI or platform code; `SdlGpuRenderer` and `RendererState`; `defaultBackend()`; the SDL patch; `FramePlan`/`MeshPack`.

## 3. `NativeDxrRenderer` as implemented (shell)

Construction order (`Impl::init`, `native_dxr_renderer.cpp:176-428`), each step throwing `std::runtime_error("native dxr: …")` on failure:

1. `platform::Window::nativeHandle()` → `HWND`; missing handle throws (`:181-184`).
2. With `--gpu-debug` (`render::debugChecks()`): `D3D12GetDebugInterface` → debug layer, GPU-based validation, DRED (auto breadcrumbs + page fault); unavailable layer is a logged warning, not fatal (`:186-207`).
3. `CreateDXGIFactory2` (`:209-212`).
4. Adapter by `EnumAdapterByGpuPreference(HIGH_PERFORMANCE)` filtered by "an `IDXGIOutput` of this adapter is `MonitorFromWindow(hwnd)`". No adapter owns the window's monitor → throws; the backend never presents across adapters (decision §5) (`:214-247`).
5. Driver version via `IDXGIAdapter::CheckInterfaceSupport` (`:249-257`); `D3D12CreateDevice(FL 12_0)` (`:259-262`).
6. `D3D12_OPTIONS` binding tier, `D3D12_OPTIONS5::RaytracingTier` (must be ≥ `D3D12_RAYTRACING_TIER_1_0`, else throws with the reported tier), `QueryInterface(ID3D12Device5)` (`:264-281`).
7. Direct queue, one command allocator/list, fence + `CreateEventW` (`:283-309`).
8. `DXGI_FEATURE_PRESENT_ALLOW_TEARING` query → swapchain flags; `CreateSwapChainForHwnd(queue, hwnd, …)` flip-discard, 2 buffers, `R8G8B8A8_UNORM`, sized from `Window::sizeInPixels`; `QI IDXGISwapChain4`; `MakeWindowAssociation(NO_ALT_ENTER)` (`:311-350`).
9. RTV heap (2 swapchain buffers + 1 reusable off-screen descriptor) and back-buffer views (`:352-371,430-441`).
10. Root signature: 2 root constants at `b0`, visibility ALL; PSO: no input layout, no depth, cull none, blend off, `R8G8B8A8_UNORM` RTV (`:373-426`).
11. Shaders loaded from `<shaderFolder>/dxr_pattern.vert.dxil` / `dxr_pattern.frag.dxil`; missing/empty throws with the folder path (`:390-397`).
12. `info.drain("init")` — debug-layer messages go to the game log and are counted (`:428`).

Per-frame `draw()` (`:667-676`): returns `false` while `Window::minimized()` (the app then waits 16 ms, matching SDL renderer semantics); `syncSize()` resizes the swapchain (`waitForGpu` → `ResizeBuffers` → recreate RTVs, logged) when the window's pixel size changed (`:511-540`); `presentPattern()` records: reset allocator/list → barrier `PRESENT→RENDER_TARGET` on `GetCurrentBackBufferIndex()` → pattern draw → barrier back to `PRESENT` → `ExecuteCommandLists` → `Present(waitForScreen ? 1 : 0, waitForScreen ? 0 : DXGI_PRESENT_ALLOW_TEARING)` → fence wait → `GetDeviceRemovedReason()` check (`:542-600`). 30 consecutive failed frames latch `deviceLost_` (same threshold/pattern as `SdlGpuRenderer::noteFrame`, `renderer.cpp:256-268`).

Off-screen path (`renderOffscreen`, `:602-698`): committed `R8G8B8A8_UNORM` render target in `COMMON` → `ALLOW_RENDER_TARGET` → pattern draw into the reusable off-screen RTV → `COPY_SOURCE` → `CopyTextureRegion` into a READBACK buffer sized by `GetCopyableFootprints` → fence wait → `Map` → rows copied with the footprint `RowPitch` into `scene::Image` (rows from the top) → `Unmap`. `drawToFile` then writes PNG with `platform::savePng`; `drawViewToImage` returns the image; `drawInstancesToImage` returns `nullopt`.

Teardown (`destroy`, `:700-745`): fence wait (unless lost) → debug InfoQueue drain → one summary line (frames presented, seconds, ms average, off-screen frames, debug errors/warnings) → close event handle → release PSO/root signature/heaps/swapchain/list/allocator/fence/queue/device5/device/adapter/factory in that order (swapchain before queue/device). The constructor wraps `init` in try/catch and calls `destroy` before rethrowing so a failed start leaves nothing alive.

`capabilities()` (`:760-779`): honest for the shell — `bumpMapping`, `floorWallNormalMapping`, `waterReflection`, `terrainLayers`, `gpuSkinning`, `anisotropic`, `threadedPrepare`, `offscreen`, `projectedShadows`, `keptFrames`, `blockTextures`, `refill` all `false`; `maxTextureSize = 0`; `mostSmoothEdgeSamples = 1`. None of these flags is read by app code for anything the shell does (see `docs/renderer-interface-coverage.md`).

`backend()` returns `"direct3d12"`; `device()` returns `"<adapter>, driver <ver> (direct3d12 native dxr)"`; the game logs `drawing with <device()>` (`app/main.cpp:705`, `app/menu.cpp:2238`), which is the log signature distinguishing the backends:

- SDL GPU: `drawing with NVIDIA GeForce Turing-class GPU, driver 32.0.16.1062 (direct3d12)`
- native: `drawing with NVIDIA GeForce Turing-class GPU, driver 32.0.16.1062 (direct3d12 native dxr)`

The remaining `IRenderer` methods are either inherited from `RendererState` (CPU mirror only) or implemented as accepted no-ops: `prepare` returns an empty `PreparedShell`, `upload`/`swap` drop their argument, `uploaded()` is `true`, `setSprites`/`addMaterials`/`addMeshes`/`replaceMeshes`/`setImages`/`setImagePixels`/`setLightMapFade`/`setLightMapFadeFrom`/`setSkybox`/`setTerrainLightMap`/`setNeighborhoodSky`/`setSurroundings` do nothing, `setWaitForScreen` stores the sync interval. Per-method classification is in `docs/renderer-interface-coverage.md`.

## 4. Commands and results

All runs use `thesims2-raytracing\build\Release\neots2.exe` built from this change (Release, VS 2022 generator, MSVC 14.44, SDK 10.0.26100.0, 0 errors/0 warnings) with `NEOTS2_DXR=ON`:

```
cmake -S thesims2-raytracing -B thesims2-raytracing\build -DNEOTS2_DXR=ON
cmake --build thesims2-raytracing\build --config Release --target neots2 neots2-launcher --parallel
```

Install: `G:\SteamLibrary\steamapps\common\The Sims 2 Legacy Collection` (unpacked, the only install this checkout can read). Save folder: isolated `baseline-save\` in the project root; user's real saves untouched. Lot: `baseline-save\Neighborhoods\N001\Lots\N001_Lot82.package`.

| # | What | Command (abridged; full lines in `artifacts/dxr-m55/*.log`) | Result |
| --- | --- | --- | --- |
| 1 | Main menu, native backend, off-screen shot | `neots2.exe "<install>" --menu --user baseline-save --size 1280 720 --renderer dxr --shot artifacts\dxr-m55\menu_dxr.png` | exit 0; 16 products, 238 UI packages, 13 font faces, 6 neighborhoods; native renderer ready in 0.36 s; `drawing with … (direct3d12 native dxr) in a 1280 x 720 window`; wrote PNG; pixel verify **PASS** (1280x720, 0 mismatches, 17,012 exact markers, 48 boundary pixels, alpha 255 everywhere) |
| 2 | Main menu, `--gpu-debug` | same + `--gpu-debug`, target `menu_dxr_gpudebug.png` | exit 0; `dxr: D3D12 debug layer on (--gpu-debug)`; GBV enabled; init message id=1016 logged and filtered as info; pixel verify **PASS** (identical 17,012/48 counts). Stderr at process exit: D3D12 live-object warnings — the menu deliberately never destroys the renderer (`app/menu.cpp:2250-2253` `rendererOwner.release()`), see §6 |
| 3 | Lot N001_Lot82, native backend, off-screen shot | `neots2.exe "<install>" baseline-save\Neighborhoods\N001\Lots\N001_Lot82.package --time 3 --seed 1 --renderer dxr --shot artifacts\dxr-m55\lot_dxr.png` | exit 0 in 11.2 s; real lot scene built (722 objects, 620 walls, 19 roofs, 9 terrain paints; 204 windows/doors, 24 rooms); native renderer ready in 0.96 s; pixel verify **PASS** (1280x800, 0 mismatches, 18,388 markers, 60 boundary); destructor ran: `dxr: 1 off-screen frames, 0 debug errors, 0 debug warnings` |
| 4 | Lot, `--gpu-debug` | same + `--gpu-debug`, target `lot_dxr_gpudebug.png` | exit 0; debug layer + GBV; **0 stderr lines** (clean release of every D3D12 object in the lot path); `0 debug errors, 0 debug warnings`; pixel verify **PASS** |
| 5 | Lot, `--bench 3` | same + `--bench 3`, target `lot_dxr_bench.png` | exit 0; `3 frames timed: gpu frame: 3 calls, 4.765 ms on average, 5.213 ms longest`; 14 off-screen frames (10 warm-up + 3 timed + shot); 0 debug errors/warnings; pixel verify **PASS** |
| 6 | Lot live (no shot): present, resize, minimise, restore, close | `neots2.exe "<install>" <lot> --seed 1 --renderer dxr` + external `MoveWindow`, `ShowWindow(SW_MINIMIZE/SW_RESTORE)`, `PostMessage(WM_CLOSE)`; desktop grabs `live_1.png`, `live_2_resized.png`, `live_3_restored.png` (3440x1440) | window shown with the pattern (see §5); log: `dxr: swapchain resized to 1201x709`, `dxr: 9831 frames presented in 67.91 s (6.9 ms average), 0 off-screen frames, 0 debug errors, 0 debug warnings`; exited on WM_CLOSE after the summary line was written (harness did not capture the exit code) |
| 7 | Menu live (no shot) | `neots2.exe "<install>" --menu --user baseline-save --size 1280 720 --renderer dxr`; window brought to front, desktop grab `menu_live2.png` | window created hidden then shown by the game after its first `draw()`; pattern visible in the NeoTS2 window; log `drawing with … (direct3d12 native dxr) in a 1280 x 720 window`; menu prints its own `slow frame` warnings while loading. The main menu does not exit on WM_CLOSE — the SDL GPU menu behaves identically (verified), so this is upstream menu behaviour, not the backend; the run was killed (upstream `crash-…-unexpected` marker written by the game's own hang watcher) |
| 8 | Init failure → fallback | rename `build\Release\shaders\dxr_pattern.vert.dxil` to `.bak`, run #1's command into `fallback_menu.png`, restore the file | exit 0; stderr: `error: The native DXR renderer couldn't start: native dxr: missing compiled shaders in …\build\Release\shaders (dxr_pattern.vert.dxil / dxr_pattern.frag.dxil)`; stdout: `renderer: the GPU device took 0.5 s and the shaders and pipelines 0.2 s`, `drawing with NVIDIA GeForce Turing-class GPU, driver 32.0.16.1062 (direct3d12) in a 1280 x 720 window`; wrote `fallback_menu.png` 1,885,557 B — the real menu UI rendered by SDL GPU |
| 9 | SDL GPU regression | #1's command with `--renderer sdlgpu` → `sdlgpu_menu_after_m55.png`; and with no `--renderer` → `default_menu_after_m55.png` | both exit 0; both log the SDL GPU device and `(direct3d12)` (not native dxr); PNGs 1,886,107 B / 1,878,738 B, real menu UI |
| 10 | Unknown renderer name | `neots2.exe "<install>" --menu --renderer bogus` | `Unknown renderer: use sdlgpu or dxr` (this build has no GL2); exit 1 |

Additional observation from #1–#4: a second DXGI adapter exists on this machine (`Microsoft Basic Render Driver`) and is correctly rejected as not owning the window monitor; only adapter 0 (`NVIDIA GeForce Turing-class GPU`) matches.

## 5. Visual evidence

All in `artifacts/dxr-m55/` (outside the repo):

- `menu_dxr.png` — 1280x720 PNG written by the native off-screen path from the game's `--menu --shot` flow: gradient + green disc + crosshair; pixel-verified by `tools/dxr_probe/verify_pattern.py` (project-level).
- `lot_dxr.png`, `lot_dxr_gpudebug.png`, `lot_dxr_bench.png` — 1280x800 PNGs written from the lot `--shot` flow after the full lot scene + 3 s of simulation were built; pixel-verified.
- `live_3_restored.png` (and `live_1_half.png`, `live_2_resized_half.png`, `live_3_restored_half.png` previews) — real desktop captures while the lot loop ran under the native renderer; `live_3_restored.png` shows the actual `NeoTS2 - walls up, storey 4 of 4` window (after the external resize and minimise/restore) displaying the native pattern across its whole client area.
- `menu_live2.png` — real desktop capture showing the `NeoTS2` main-menu window displaying the native pattern (the game shows the window after its first `draw()`).
- `fallback_menu.png` — the SDL GPU menu after native init failed (real UI, not the pattern).
- `sdlgpu_menu_after_m55.png`, `default_menu_after_m55.png` — SDL GPU and default selection after the change.

Note: desktop captures contain the operator's other windows (browser, editor); they are kept only under `artifacts/` and are never committed to the repository.

## 6. Performance and startup

| Measurement | Value | Notes |
| --- | --- | --- |
| Native renderer init (menu, no debug layer) | 0.36 s | device + swapchain + pipeline; shell only |
| Native renderer init (lot, no debug layer) | 0.96 s | includes adapter enumeration; shell only |
| Native renderer init with `--gpu-debug` (GBV on) | 2.18 s (menu) / 0.54 s (lot) | debug layer cost |
| Off-screen pattern 1280x800, `--bench 3` | 4.765 ms average, 5.213 ms longest per frame | render + copy + fence wait; not representative of scene rendering |
| Live lot window loop | 9,831 frames in 67.91 s = 6.9 ms average | default `setWaitForScreen(true)` → `Present(1,0)` at the monitor's 144 Hz (6.94 ms); the menu's `Game` calls `setWaitForScreen(false)`, exercising `Present(0, DXGI_PRESENT_ALLOW_TEARING)` (not visually checked for tearing) |
| VRAM / DXR memory | not measured | no acceleration structures are created in-game yet; M4's standalone AS accounting stands |

## 7. Limitations and things not verified

- **Scene not drawn.** `draw`, `drawToFile`, `drawViewToImage`, `benchmark` render only the diagnostic pattern. Textures, meshes, sprites, particles, AO, shadows, film effects, held view, inset, censor, tile highlights, imposters, terrain, water and prepared-scene pictures have no visual effect through this backend yet. `drawInstancesToImage` returns `nullopt`; `offscreen` cap is `false`.
- **No acceleration structures in-game yet.** The device is checked for `ID3D12Device5` and DXR tier 1.0 at startup, but nothing is built or traced; the M4/M5/M5b tools remain standalone.
- **Menu exit live-object warnings under `--gpu-debug`.** The menu path leaks the renderer on purpose (`app/menu.cpp:2253`), so the D3D12 debug layer reports live objects on stderr at process exit. The lot path destroys the renderer and leaves the debug layer silent (0 stderr lines, 0 errors/warnings). Not fixed here because the leak is upstream's choice for both renderers.
- **Menu does not quit on WM_CLOSE** in either backend (verified with SDL GPU); unchanged upstream behaviour. The lot loop does exit and ran the native destructor.
- **Resize** was exercised once in-game through an external `MoveWindow` (swapchain resized 1201x709, RTVs recreated, pattern verified visually); fullscreen/alt-tab and repeated resizes were verified in the M2 standalone prototype, not re-run in-game here.
- **Device removal mid-session** is handled as designed (latch, log `GetDeviceRemovedReason()`, `deviceLost()` after 30 failed frames, app's terminal message) but was not forced during this pass; only `S_OK` was observed.
- **Launcher.** The "Native DXR (experimental, Direct3D 12)" choice and `renderer=dxr` setting are built when `NEOTS2_DXR` is on; the launcher GUI was not clicked in this pass (launcher GUI was already unverified in the baseline).
- **`NEOTS2_DXR` defaults to `OFF`.** Our build enabled it explicitly (`-DNEOTS2_DXR=ON`); a default configure still produces the SDL GPU-only game.
- `dxr_pattern.*.hlsl` are diagnostic shaders; they remain until the native scene pipeline replaces them (or stay as a smoke pattern behind the backend).
- `screenRefreshRate()` is not overridden (returns 0 = unknown); `backend()` name is `"direct3d12"` while `device()` carries the `native dxr` marker.

## 8. Next smallest task — M5.6: native raster of the real lot scene in-game (Task E step 4)

Before any in-game acceleration structures, the native backend must draw the real static scene with its own raster pipeline. Smallest next experiment:

1. Upload the drawn scene's geometry for real: on `upload(Prepared)`/`addMeshes`/`setInstance`, copy `scene::MeshPack` data (17 floats/vertex, u32 indices, per-primitive `firstVertex`/`firstIndex`) into native D3D12 vertex/index buffers on the default heap via an upload buffer; keep the content-hash identity rules from `docs/mesh-ingestion-m3.md`.
2. Draw one lot with the existing camera: `FrameView::make(camera, w, h)` + `FramePlan::collectDraws(...)` for the opaque list; constant buffer with the view-projection and per-draw transform; depth buffer `D32_FLOAT` with reversed-Z (1 near, 0 far), CW-front culling (measured in M3); start with a flat-lit or texture-less opaque pass to validate transforms, then port the scene pixel shader (decide: thin compatibility prelude over the existing HLSL vs a `src/render/shaders/dxr/` set reusing the math; the SDL file only needs `LOCATION`, `COMBINED`, `ROW`, `STORAGE` macros on D3D12, but resource binding conventions differ).
3. Acceptance: `neots2.exe "<install>" <lot> --time 3 --seed 1 --renderer dxr --shot artifacts\dxr-m56\lot_scene.png` shows the lot's opaque geometry from the same camera as `artifacts/baseline/lot_N001_Lot82.png`; side-by-side review recorded in the milestone doc; 0 debug errors with `--gpu-debug`; screenshot and frame-time numbers recorded; SDL GPU default unchanged.
4. Only after that: UI sprites (`Sprite`), textures/materials, blended pass, then in-game DXR shadows (BLAS/TLAS from the same packed geometry, `Shadows::toSun`/`shadowOptions_`, cutaway `WallView`, per-material `alphaReference` + `Image.rgba` alpha, baked-shadow policy per `docs/hard-shadows-m5.md` §11.3).
