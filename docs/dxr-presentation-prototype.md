# Native D3D12 Presentation Prototype (Milestone 2)

Status: **VERIFIED** (2026-12-30) on the development machine.
Scope: presentation and window-lifecycle prototype for the native backend (Strategy C) — device, direct queue, DXGI flip-model swapchain on an **SDL-created Win32 window**, frame resources, a raster diagnostic pattern, resize/minimise/restore/fullscreen/shutdown. **No DXR yet, no NeoTS2 game integration yet** (`--renderer dxr` plumbing and `NativeDxrRenderer` come with the backend work; the SDL GPU fallback is untouched because no NeoTS2 source or CMake was modified).

## 1. What was built

Standalone CMake project in the repo, independent of NeoTS2's build:

| File | Purpose |
| --- | --- |
| `tools/dxr_proto/CMakeLists.txt` | Finds SDL 3 via `SDL3_DIR`, DXC like the other tools; compiles `fullscreen.hlsl` to `vs_6_0` / `ps_6_0`; copies shaders and `SDL3.dll` beside the exe |
| `tools/dxr_proto/fullscreen.hlsl` | Fullscreen-triangle VS (from `SV_VertexID`) + PS that computes a size-independent diagnostic pattern from pixel position: R/G gradients, constant blue, exact green disc (`(0,0.8,0)`), white crosshair at u/v = 0.5 ± 0.003 |
| `tools/dxr_proto/main.cpp` | SDL window/event loop + native D3D12: debug layer/GBV/DRED before device creation, adapter chosen by the DXGI **output that owns the SDL window's monitor**, `CreateSwapChainForHwnd` (flip-discard, 2 buffers, `R8G8B8A8_UNORM`), RTV heap/views, root signature (2 root constants: target size), graphics PSO, per-frame command list + fence wait + `Present(1,0)`, resize via `ResizeBuffers`, scripted lifecycle, readback verification + BMP capture |

Build: `build-dxr-proto/Release/` → `dxr_proto.exe` (70,144 B), `fullscreen_vs.dxil` (2,868 B), `fullscreen_ps.dxil` (3,624 B), `SDL3.dll` (2,737,152 B, the patched 3.4.22 build used by NeoTS2).
Run artifacts (log, five BMPs, PNG conversions): project-level `artifacts/dxr-proto/` (outside the repo).

## 2. Commands

```powershell
cmake -S thesims2-raytracing\tools\dxr_proto -B build-dxr-proto -G "Visual Studio 17 2022" -A x64 -DSDL3_DIR=deps\install\sdl3\cmake
cmake --build build-dxr-proto --config Release --parallel
build-dxr-proto\Release\dxr_proto.exe --out artifacts\dxr-proto
```

## 3. Runtime log (abridged, `artifacts/dxr-proto/proto_run.log`)

```
[sdl] version 3.4.22
[sdl] window created; HWND from documented property API; pixel size 960x600
[debug] D3D12 debug layer enabled / GPU-based validation requested
[adapter] [0] NVIDIA GeForce Turing-class GPU | ... | VRAM 8006 MB | owns window monitor=yes
[adapter] [1] Microsoft Basic Render Driver | ... | owns window monitor=no
[sdl] no SDL GPU device created; SDL owns the window and events, D3D12/DXGI owns presentation
[swapchain] flip-discard, 2 buffers, 960x600, format R8G8B8A8_UNORM, created on SDL HWND
[pipeline] raster PSO created (VS 6_0 + PS 6_0, fullscreen diagnostic pattern)
[event] SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED / FOCUS_GAINED
[capture] initial: 960x600 mismatches=0 (exact-marker pixels=11212, boundary pixels skipped=28) -> verified
[script] SDL_SetWindowSize(800, 520)
[event] SDL_EVENT_WINDOW_RESIZED / PIXEL_SIZE_CHANGED
[resize] swapchain resized to 800x520, RTVs recreated
[capture] after_resize: 800x520 mismatches=0 -> verified
[script] SDL_MinimizeWindow
[event] SDL_EVENT_WINDOW_MINIMIZED
[event] SDL_EVENT_WINDOW_FOCUS_LOST (alt-tab / focus change)
[present] window minimised: presenting skipped
[script] SDL_RestoreWindow
[event] SDL_EVENT_WINDOW_FOCUS_GAINED / RESTORED
[capture] after_restore: 800x520 mismatches=0 -> verified
[script] SDL_SetWindowFullscreen(FULLSCREEN)
[event] SDL_EVENT_WINDOW_ENTER_FULLSCREEN / RESIZED / PIXEL_SIZE_CHANGED
[resize] swapchain resized to 3440x1440, RTVs recreated
[capture] fullscreen: 3440x1440 mismatches=0 -> verified
[script] SDL_SetWindowFullscreen(0)
[event] SDL_EVENT_WINDOW_LEAVE_FULLSCREEN / RESIZED / PIXEL_SIZE_CHANGED
[resize] swapchain resized to 800x520, RTVs recreated
[capture] windowed_again: 800x520 mismatches=0 -> verified

== run summary ==
frames looped=655 presented=655 skipped_while_minimized=45 captures=5
events: minimized_observed=yes restore_seen=yes fullscreen_seen=yes
adapter matched window monitor: yes
[device] end of run: GetDeviceRemovedReason = 0x00000000 (S_OK (no device removal))
info-queue warnings=0 errors=0 failures=0
RESULT: PASS
```

Process exit code 0; wall time 7.3 s.

## 4. Evidence

- **Deterministic presentation:** each capture is compared pixel-by-pixel to the analytic pattern (`expectedPattern` mirrors `fullscreen.hlsl`): marker pixels exact, gradient pixels within ±1 UNORM, alpha 255; pixels whose centres sit on a threshold (disc edge / crosshair edge, 24–3168 per frame depending on size) are counted and skipped to avoid float-boundary ambiguity. Result: **0 mismatches** at all five sizes/states.
- **Visual:** `artifacts/dxr-proto/initial.png` (960×600), `after_resize.png` / `after_restore.png` / `windowed_again.png` (800×520), `fullscreen.png` (3440×1440). The pattern is correct and size-independent (disc remains round, crosshair centred).
- **Resize:** SDL resize events → `ResizeBuffers` → RTVs recreated; verified at the new size.
- **Minimise/restore:** presenting is skipped while `SDL_WINDOW_MINIMIZED` (45 iterations), resumes on restore; verified after restore.
- **Fullscreen on/off:** `SDL_SetWindowFullscreen(SDL_WINDOW_FULLSCREEN)` → desktop-sized 3440×1440 swapchain verified; returning to windowed resized back to 800×520 and verified. `SDL_EVENT_WINDOW_ENTER_FULLSCREEN` / `LEAVE_FULLSCREEN` events observed.
- **Focus change (alt-tab):** `SDL_EVENT_WINDOW_FOCUS_LOST` / `FOCUS_GAINED` events are logged and handled; presentation keeps running regardless of focus (no code path depends on focus). A human-driven alt-tab while the window stays visible was not scripted — the minimise/restore focus transitions are the closest automated evidence.
- **Shutdown:** swapchain released before `SDL_DestroyWindow`; GPU idle after every frame (fence wait); no live-object or info-queue errors.
- **Adapter/window match (prompt §20.4):** adapter selected by enumerating `IDXGIOutput::GetDesc().Monitor` against `MonitorFromWindow(hwnd)` — the test GPU owns the window monitor, Basic Render Driver does not. On a multi-GPU/multi-monitor system with a mismatch the prototype would fail init (as designed for the backend).
- **SDL GPU not claiming the window:** no `SDL_CreateGPUDevice` / `SDL_ClaimWindowForGPUDevice` call exists in the prototype; SDL is used only for window, events and base path (`SDL_GetBasePath`).
- **Fallback untouched:** no NeoTS2 file was modified for M2; the unmodified SDL GPU build was re-run afterwards (`neots2.exe … --menu --shot` → `drawing with NVIDIA GeForce Turing-class GPU (direct3d12)`, screenshot written, exit 0).

## 5. Acceptance checklist (prompt §9, Milestone 2)

| Criterion | Result |
| --- | --- |
| Device, queue, swapchain, frame resources created; SDL for window/events only | **Pass** |
| Resize verified | **Pass** (960×600 → 800×520, readback verified) |
| Minimise/restore verified | **Pass** (presenting skipped while minimised, resumes, verified) |
| Alt-tab verified | **Partial** — focus lost/gained events handled; manual alt-tab while visible not scripted |
| Fullscreen/windowed transitions verified | **Pass** (3440×1440 ↔ 800×520, both verified) |
| Shutdown verified | **Pass** (ordered release, clean exit 0, no device-removal errors) |
| SDL GPU renderer not claiming/presenting the same window | **Pass** (never created) |
| Diagnostic pattern without DXR | **Pass** (gradient + disc + crosshair, analytic verification) |
| No device-removal or resource-lifetime errors | **Pass** (debug layer + GBV on; 0 warnings/0 errors; `GetDeviceRemovedReason = S_OK`) |
| Does not break the fallback build | **Pass** (NeoTS2 untouched; SDL GPU run re-verified) |

## 6. Notes for the integrated backend (`NativeDxrRenderer`)

1. `SDL_GetWindowProperties` + `SDL_PROP_WINDOW_WIN32_HWND_POINTER` is the only window handle access used; it works as documented in SDL 3.4.22 on this machine. The same call already exists in `src/platform/sdl3/platform_sdl3.cpp:454-460`.
2. SDL3's `SDL_SetWindowFullscreen(FULLSCREEN)` produces a desktop-resolution (3440×1440 here) client area; the swapchain must handle a resize of that size on the event, not assume the window's original size.
3. `IDXGIOutput`/`IDXGISwapChain4`/`ID3D12Device` all work on the old OS runtime (10.0.19041.5794). `IDXGISwapChain1::CreateSwapChainForHwnd` (no REFIID overload) then `QI IDXGISwapChain4`.
4. Bindless/hot-path resource state: with debug layer + GBV enabled, `Present` and `ResizeBuffers` on the SDL HWND produced **no** warnings (a clean path for MILESTONE 3 scene upload to reuse).
5. Next integration items (not done in M2): `Backend::NativeDxr` in `make_renderer.*`, `NEOTS2_DXR` CMake option (Windows-only), `NativeDxrRenderer : public RendererState` implementing the IRenderer contract (see `docs/renderer-interface-coverage.md`), launcher/`--renderer dxr` plumbing, UI/sprite raster path, off-screen captures.

## 7. Limitations

- Diagnostic raster pattern only (one fullscreen triangle, no scene, no DXR, no textures, no depth).
- `Present(1, 0)` (vsync) only; `setWaitForScreen(false)` / tearing not exercised.
- One frame in flight with a full fence wait per frame (simple, deterministic; real backend will use 2 frames in flight).
- No window icon/title/fullscreen-exclusive handling beyond SDL defaults; manual alt-tab not scripted.
- Not integrated into NeoTS2; `--renderer dxr` does not exist yet.

## 8. Next smallest task

Milestone 3: renderer-neutral geometry ingestion — upload one known static mesh through `MeshPack` (`src/render/mesh_pack.hpp`) into a native D3D12 vertex/index buffer inside `tools/dxr_proto` (or a new `NativeDxrRenderer` skeleton), draw it in the native raster path, and compare its transform/silhouette/winding against the SDL GPU renderer's output for the same mesh. Acceptance: transform/winding proven, no geometry loss, coordinate-convention note written down.
