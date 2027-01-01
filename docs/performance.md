# Performance Report

Status: `NOT STARTED` — no measurements exist yet. All numbers below are the required template only; nothing may be filled with estimates or vendor claims.

## Measurement protocol (to follow from Milestone 2 onward)

- GPU/device ID + driver version; CPU model + RAM.
- Display resolution and internal tracing resolution.
- Scene/lot identity (text; never bundled assets).
- Visible triangle/instance counts.
- BLAS/TLAS memory; build/update time.
- Samples per pixel, bounce count, ray counts, denoiser settings (if any).
- GPU frame time per pass and total; CPU frame time + submission/sync time.
- VRAM usage/budget/peak allocation.
- Median and p95 frame time over a defined capture window; no average-FPS-only claims.
- Image-quality observations and artifacts.
- Separate first-run shader-compilation / AS-build cost from steady state.

## Known hardware baseline (this machine)

| Item | Value |
| --- | --- |
| GPU | NVIDIA GeForce Turing-class GPU, `10DE:1F07`, 8006 MB dedicated VRAM |
| Driver | 32.0.16.1062 (2026-10-06) |
| CPU | Intel Core i7-6700K, 4C/8T |
| RAM | 16 GB |
| OS | Windows 10 Pro 22H2 (19045) |
| DXR tier (runtime) | 12 (≥ Tier 1.1; header enum shows up to 1.1) |
| Shader model | 6.5 |

Conservative initial profiling modes: diagnostic ray dispatch, 1 spp, low internal resolution, no unnecessary bounces; establish measurements before presets.

## Series to be recorded

| Date | Commit | Config | Scene | Pass | Median ms | p95 ms | VRAM MB | AS MB | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| — | `1b67a931` | SDL GPU baseline | — | — | NOT STARTED | — | — | n/a | baseline renderer |
