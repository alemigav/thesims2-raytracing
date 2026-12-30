# Isolated Native DXR Smoke Test (Milestone 1)

Status: `NOT STARTED`. No native ray-tracing dispatch has been performed yet.

## What exists now

Only a read-only capability probe (built and run on the RTX 2070):

- Source: `tools/dxr_probe/d3d12_caps_probe.cpp` (project folder, not in this repo).
- Output recorded in `docs/hardware-capabilities.md`: D3D12 device OK, `OPTIONS5.RaytracingTier = 12`, `ID3D12Device5` OK, `ID3D12GraphicsCommandList4` OK, `HighestShaderModel 6.5`, debug layer available, tearing supported, 8006 MB VRAM.
- It creates **no** acceleration structure, **no** shader, **no** DispatchRays and performs no readback — it therefore does not satisfy any smoke-test acceptance criterion.

## Planned smoke test (to be created after M0 build baseline)

Location: `tools/dxr_smoke/` (console exe, CMake target, Windows-only, no SDL dependency).

1. Enumerate adapters, create D3D12 device on adapter 0 with debug layer when available; log tier + `GetDeviceRemovedReason` on removal.
2. Compile (via DXC, build step) `lib_6_3` raygen/miss/hit-group library for a Tier 1.0 baseline; record required profile and DXC version.
3. Create one triangle BLAS (vertex buffer, triangle geometry desc, `PREFER_FAST_TRACE`), one TLAS instance, scratch/result buffers with documented alignment, UAV output texture.
4. Root signature + ray-tracing state object with a shader table honouring `D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT` (64) and `D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT` (32) rules.
5. `DispatchRays` at small resolution: rays that hit the triangle write a hit-signature colour, miss rays write the miss-signature colour.
6. Read back and assert both signatures deterministically; additionally save a PNG for visual evidence.
7. Clean release after fence completion; repeatable runs (N iterations) with no device-removal errors; debug-layer messages captured (warnings vs errors distinguished).

Acceptance = prompt §6 criteria. Until all are met, no in-game renderer integration starts.
