# Isolated Native DXR Smoke Test (Milestone 1)

Status: **VERIFIED** (2026-12-30) on the development machine.
Scope: standalone native D3D12/DXR proof. **Not** in-game renderer integration and not connected to SDL GPU.

## 1. What was built

New standalone CMake project in the repo (independent of NeoTS2's CMake, SDL and FreeType; Windows-only):

| File | Purpose |
| --- | --- |
| `tools/dxr_smoke/CMakeLists.txt` | Finds DXC (PATH or Windows SDK glob, same rule as `CMakeLists.txt:938-945`), compiles `raytracing.hlsl` with `-T lib_6_3`, copies `raytracing.dxil` beside the exe, links `d3d12 dxgi dxguid` |
| `tools/dxr_smoke/raytracing.hlsl` | Shader library: `RayGen`, `Miss`, `ClosestHit`; orthographic rays along +Z through one triangle; hit = `(0.0,0.8,0.0)` → bytes `(0,204,0,255)`, miss = `(0.0,0.2,1.0)` → bytes `(0,51,255,255)` |
| `tools/dxr_smoke/main.cpp` | Native device/queue/fence setup, debug layer + GPU-based validation + DRED, `ID3D12Device5`, `ID3D12GraphicsCommandList4`, root signature (UAV table + root SRV TLAS), `ID3D12StateObject`, triangle BLAS (`R32G32B32_FLOAT` vertices + `R32_UINT` index buffer), TLAS (1 instance, `TRIANGLE_CULL_DISABLE`), shader table, `DispatchRays` to a `R8G8B8A8_UNORM` UAV, readback, per-pixel analytic verification, BMP output, device-removal reporting |

Build location: `build-dxr-smoke/` (project root, outside the clone).
Run artifacts (logs, BMP, PNG): project-level `artifacts/dxr-smoke/` (outside the repo; contain local paths).

## 2. Commands

```powershell
cmake -S thesims2-raytracing\tools\dxr_smoke -B build-dxr-smoke -G "Visual Studio 17 2022" -A x64
cmake --build build-dxr-smoke --config Release --parallel
build-dxr-smoke\Release\dxr_smoke.exe --iterations 5 --size 128 --out artifacts\dxr-smoke\raytrace_output.bmp
```

Build-time shader line (emitted by CMake; DXC reported by the configure step):

```
C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64/dxc.exe -nologo -T lib_6_3 -Fo raytracing.dxil raytracing.hlsl
dxc version: dxcompiler.dll: 1.9(5184-21d28f72)(1.9.2602.17) - 1.9.2602.17
```

Output: `raytracing.dxil` = 5,300 bytes; `dxr_smoke.exe` = 72,704 bytes (Release x64, MSVC 14.44.35207).

## 3. Environment (recorded by the tool itself)

| Item | Value |
| --- | --- |
| Adapter selected | NVIDIA GeForce Turing-class GPU, `10DE:1F07`, 8006 MB dedicated VRAM, hardware (adapter 0, high-performance preference) |
| Driver | 32.0.16.1062 |
| OS D3D12 runtime | `D3D12.dll` / `D3D12Core.dll` / `d3d12SDKLayers.dll` **10.0.19041.5794** (Windows 10 22H2, no Agility SDK) |
| `D3D12_FEATURE_D3D12_OPTIONS5.RaytracingTier` | **12** (newer than the SDK header's enum max 1.1 = 11; the numeric value is the evidence) |
| `ResourceBindingTier` | 3 |
| Interfaces | `ID3D12Device5` OK, `ID3D12GraphicsCommandList4` OK, `ID3D12Device1` OK |
| Debug layer | enabled before device creation; GPU-based validation requested and active (`info-queue` id 1016 startup notice); DRED auto-breadcrumbs + page-fault reporting forced on |
| DXC | 1.9.2602.17 (Windows SDK 10.0.26100.0); shader profile `lib_6_3` |

## 4. Runtime result (`artifacts/dxr-smoke/smoke_run.log`)

```
[pipeline] ray-tracing state object created: raygen + miss + closest-hit (triangles)
[iter 1] 128x128  BLAS 2560 B (scratch 1664 B)  TLAS 2048 B (scratch 1920 B)  hit=2888 miss=13496 mismatches=0 center=(0,204,0,255)
[iter 1] verified=yes in 52.71 ms (CPU wall, includes fence wait)
[iter 2] ... hit=2888 miss=13496 mismatches=0 center=(0,204,0,255)   verified=yes 30.10 ms
[iter 3] ... verified=yes 24.52 ms
[iter 4] ... verified=yes 26.26 ms
[iter 5] ... verified=yes 13.44 ms
[device] end of run: GetDeviceRemovedReason = 0x00000000 (S_OK (no device removal))

== summary ==
iterations verified: 5 / 5
info-queue warnings: 0, errors: 0
RESULT: PASS
```

Info-queue: one informational message (GPU-based validation enabled notice); **0 warnings, 0 errors** during the whole run (init, iteration, release). Note that the first two failing attempts during development were caught by the debug layer (see §6); the final binary produces none.

Repeatability:

- Fresh-process run 2 (`--iterations 5`): identical counts every iteration; `RESULT: PASS`; `GetDeviceRemovedReason = S_OK`.
- `raytrace_output.bmp` SHA-256 (run 1) == run 2: `07F70561C9DE1552D8E3EA1E6D1EEA1FDC3A5687493C242E93B122F05692DA4D` — bit-identical output across processes.
- Run with `--no-gpu-validation` (2 iterations): `RESULT: PASS`.

Independent verification (Python/Pillow, separate implementation of the triangle test): image 128×128, hit pixels 2888, miss pixels 13496, unexpected pixels 0, centre pixel `(0, 204, 0)`. Matches the tool's internal verifier and the analytic expectation exactly; no pixel centre lies on a triangle edge, so the classification is exact.

Visual evidence: `artifacts/dxr-smoke/raytrace_output.png` (converted from the BMP) — green hit triangle over the blue miss field.

## 5. Acceptance checklist (prompt §6)

| Criterion | Result |
| --- | --- |
| D3D12 device and required interfaces created, or exact failure recorded | **Pass** — `ID3D12Device5`, `ID3D12GraphicsCommandList4` created on the test GPU |
| Runtime DXR tier recorded | **Pass** — `RaytracingTier = 12` |
| Valid DXR dispatch completes | **Pass** — `DispatchRays` 128×128, 5/5 iterations |
| BLAS/TLAS construction succeeds and traversal gives expected hit/miss signatures (not just a constant fill) | **Pass** — indexed triangle BLAS + 1-instance TLAS; per-pixel hit/miss classification matches an analytic expectation exactly (0 mismatches); centre ray hits, corner rays miss |
| Diagnostic output contains expected pattern/readback signature | **Pass** — BMP + PNG, SHA-256 stable across runs |
| No device-removal error | **Pass** — `S_OK` after creation, after each GPU wait, at end of run |
| GPU resources released cleanly after GPU completion | **Pass (by construction + evidence)** — every iteration waits on its fence before its resources are released; release order is explicit in `wmain`; no info-queue errors and clean process exit. (A live-object report is not printed: `ReportLiveDeviceObjects` output goes to the debugger, not stdout.) |
| Repeatable | **Pass** — two fresh processes, 5 iterations each, same counts and identical output hash |
| Runs after window resize if it presents to a window | **N/A** — this smoke test uses the readback path (prompt allows "or read it back for deterministic automated verification"); window/presentation lifecycle is Milestone 2 |

## 6. Findings that affect later milestones

1. **OS D3D12 runtime is old (10.0.19041.5794).** It reports `RaytracingTier = 12` and runs Tier 1.0 dispatch fine, but it does **not** recognise the newer `D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE` (0x100) from SDK 10.0.26100 — `CreateCommittedResource` rejects it (`D3D12_MESSAGE_ID 719: Flags has unrecognized bits 0x100`). The classic form works on this runtime: AS result buffers as `D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS` created directly in `D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE`, scratch as `ALLOW_UNORDERED_ACCESS` in `COMMON`, and `UAV` barriers after each `BuildRaytracingAccelerationStructure` (no state transition into the AS state — the debug layer rejects that for buffers without the new flag: `D3D12_MESSAGE_ID 526/523`).
   Consequence for the native renderer: either keep AS buffers on this legacy-compatible creation pattern, or ship an Agility SDK `D3D12Core.dll` (this is also what SDL warns about at runtime: `UnrestrictedBufferTextureCopyPitchSupported` feature check failed). Decision deferred to M2/M4; the smoke test proves no Agility SDK is needed to dispatch.
2. **SDL's runtime warning is explained:** `CheckFeatureSupport for UnrestrictedBufferTextureCopyPitchSupported failed` comes from the same old OS runtime (the feature bit is newer than 19041's runtime). Baseline logs show `copies from any row pitch: unknown`; harmless for the baseline runs observed.
3. **Debug layer + GPU-based validation catches real state/flag errors immediately** (it rejected both wrong variants tried during development); keeping it on for M2/M3 is strongly recommended.
4. Shader-table/record alignment assertions in code passed (table VA 64-byte aligned, records at offsets 0/64/128, 32-byte records, `D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES` = 32).

## 7. Limitations

- One triangle, one opaque geometry, one hit group, no any-hit/intersection shaders, no local root signatures, no callables, recursion depth 1.
- No window/swapchain presentation path exercised (readback only).
- `deviceLost`/DRED reporting code paths exist (`reportDeviceRemoval`) but were not force-triggered; no removal occurred.
- No GPU timestamp profiling; timings above are CPU wall-clock including fence wait (first iteration includes DXC-independent pipeline warm-up).
- Not integrated into the repo's main `CMakeLists.txt` (standalone project under `tools/dxr_smoke/`); integration comes with the native backend work.

## 8. Next smallest task

Milestone 2: `NativeDxrRenderer` skeleton (opt-in `Backend`, device/queue/DXGI swapchain on the SDL-created HWND, clear + present, resize/minimise/alt-tab/shutdown) per `docs/dxr-architecture.md` — acceptance: `--renderer dxr` presents a diagnostic clear/pattern, no device-removal or live-object errors, SDL GPU fallback untouched.
