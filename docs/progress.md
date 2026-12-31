# NeoTS2 Native DXR Renderer — Progress

Snapshot: 2026-12-30 audit pass against upstream `main` @ `1b67a931c3cab7180922a30505b5bc3db409cb8b`.
Branch: `feature/native-dxr-renderer` (local only; nothing pushed).

Status labels: `NOT STARTED` · `IN PROGRESS` · `BLOCKED` · `IMPLEMENTED — NOT VERIFIED` · `VERIFIED` · `REGRESSION`

| Milestone | Status | Evidence / notes |
| --- | --- | --- |
| M0 — Upstream audit (source-backed) | `VERIFIED` (audit only) | `docs/upstream-audit.md`, `docs/renderer-interface-coverage.md`, `docs/scene-to-dxr-map.md` |
| M0 — Architecture decision | `VERIFIED` (decision written) | `docs/dxr-integration-decision.md` → **Strategy C** |
| M0 — Hardware/toolchain inventory | `VERIFIED` | `docs/hardware-capabilities.md` (+ D3D12 probe output) |
| M0 — Build baseline of unmodified upstream | `VERIFIED` | SDL 3.4.22+patch and FreeType 2.13.3 built/installed; NeoTS2 `1b67a931` Release built (exit 0, 0 errors/warnings); artifacts + commands in `docs/baseline.md` §6 |
| M0 — Runtime baseline (menu / neighborhood / lot / live mode) | `IN PROGRESS` — menu, neighborhood N001, lot N001_Lot82 renders VERIFIED on SDL GPU/D3D12; live mode + save round-trip + launcher GUI NOT VERIFIED | Unpacked install `…\The Sims 2 Legacy Collection` works (`16 products`, `230 UI packages`, `6 neighborhoods` added to isolated `baseline-save/`); screenshots/logs in project-level `artifacts/baseline/`; see `docs/baseline.md` |
| M1 — Isolated native DXR dispatch smoke test | `VERIFIED` | `tools/dxr_smoke/` (standalone CMake, `lib_6_3`, triangle BLAS+TLAS, DispatchRays, readback verified 2888 hit / 13496 miss, 0 mismatches, 5/5 iterations, 0 debug errors, bit-identical output across processes) — `docs/dxr-smoke-test.md` |
| M2 — Native renderer window/presentation prototype | `VERIFIED` (prototype; alt-tab partial) | `tools/dxr_proto/` — SDL 3.4.22 window + native D3D12 device/queue/DXGI flip swapchain on the documented HWND, adapter matched to window monitor, raster diagnostic pattern; resize/minimise/restore/fullscreen/windowed/shutdown all verified by readback (0 mismatches, 0 debug errors, 655 frames presented, 45 skipped while minimised); SDL GPU never created; SDL GPU fallback re-verified. No NeoTS2 integration yet — `docs/dxr-presentation-prototype.md` |
| M3 — Renderer-neutral geometry ingestion | `VERIFIED` | `tools/mesh_ingest` (real `Assets`→`SceneBuilder`→`packMesh` of `fridgeCheap`: 1464 v / 2892 i / 6 prims) + `tools/dxr_mesh` (native D3D12 raster, tint draw, 438/438 projected triangle centroids match `FrameView::make`, 0 mismatches, 0 geometry loss, winding measured: CW-front majority → D3D12 default OK, content hash `0x5D953A723B4ADD0D`, identity/invalidation rules proposed) — `docs/mesh-ingestion-m3.md` |
| M4 — Static BLAS/TLAS and diagnostic ray queries | `VERIFIED` | `tools/dxr_as`: per-identity BLAS cache (6 primitive BLAS, hash `0x5D953A723B4ADD0D` verified), TLAS 12 instances with transforms, lib_6_3 closest-hit/miss diagnostic shader; 5 phases (3 cameras, instance move, replaced mesh + retire) — 327,680 rays, 115,115 hits, 0 mismatches vs CPU double reference; BLAS builds 2 / TLAS builds 3 as expected; 0 debug errors; AS memory accounted separately (peak 120,576 B) — `docs/blas-tlas-m4.md` |
| M5 — Hybrid ray-traced hard shadows | `VERIFIED` (standalone: hard + soft + alpha policy) | `tools/dxr_shadow`: phases A/B/C hard (0 mismatches, alpha 774/881/697, glass 448/746/199, room 1290/1290, 0 leaks) + phase D soft (8 sun-disc samples: 2608 penumbra px, 99.31% exact sample counts, ±1 sample on 328 px, no diff ≥2; room still 1290/1290); TLAS builds 3, 0 debug errors — `docs/hard-shadows-m5.md` §9-§10 |
| M5b — engine-side shadow data | `VERIFIED` (offline tool scope) — real alpha texture path (opaque + cutout) done; rest deferred to in-game backend | `mesh_ingest` selects the masked material with the most transparent texels (`fridgemoderatestainless_contents_full` 256x256, 45.9% transparent); `dxr_shadow`: 4 phases `RESULT: PASS`, 0 mismatches, alpha pass-throughs 683/767/610, soft 99.41% exact — `docs/hard-shadows-m5.md` §12-§13. Deferred (integrated backend): per-prim alpha on masked mesh prims, engine light list/cutaway, baked-shadow policy, SDL A/B |
| M5.5 — Native D3D12 / DXR backend shell inside the game (Task E steps 1–2, 5–6) | `VERIFIED` | `Backend::NativeDxr`, `--renderer dxr`, `NEOTS2_DXR` option (Windows + SDL 3 only, off by default), `NativeDxrRenderer` in `src/render/dxr/` implementing all `IRenderer` methods (device/queue/DXGI swapchain on SDL's HWND, DXR tier check, diagnostic pattern, off-screen readback → PNG). In-game: menu and lot `--shot` pattern pixel-verified (0 mismatches at 1280x720 / 1280x800), lot `--gpu-debug` clean (0 stderr lines, 0 debug errors), `--bench` timing, live lot loop presented 9,831 frames in 67.91 s (6.9 ms avg @ 144 Hz), external resize/minimise/restore, init-failure fallback to SDL GPU verified, SDL GPU still default and selectable. Scene/UI/shadows are **not** drawn natively yet — `docs/native-backend-m55.md` |
| M5.6 — Native raster of the real lot scene in-game (Task E step 4) | `NOT STARTED` | Upload `MeshPack` geometry, `FramePlan::collectDraws`/`FrameView`, depth buffer, pass the lot camera; acceptance in `docs/native-backend-m55.md` §8 |
| M6+ | `NOT STARTED` | See milestone table in the engineering prompt §9 |

## What was actually done in this pass

1. Cloned `https://github.com/Asli-s/NeoTS2` into `neots2-rtx/`; recorded commit, branch, clean tree.
2. Read README, BUILDING, LICENSE, CONTRIBUTING-relevant text, `CMakeLists.txt` renderer/SDL/shader sections, `third_party/sdl/README.md` and the patch marker lines.
3. Audited `src/render/irenderer.hpp`, `make_renderer.*`, `renderer.*`, `renderer_internals.hpp`, `frame_plan.*`, `mesh_pack.*`, `shared_state.*`, `src/scene/scene.hpp`, `src/platform/sdl3/platform_sdl3.cpp`, `app/main.cpp`, `app/open_renderer.cpp`, `app/menu.cpp`, `app/launcher/*`.
4. Confirmed against the public SDL 3.4.22 header (`include/SDL3/SDL_gpu.h` at tag `release-3.4.22`, commit `4efb4a0d95e8187a77f2574d197e6843e483c5bf`) that no documented native D3D12 interop exists in SDL GPU.
5. Built and ran a read-only D3D12 capability probe (`D3D12CreateDevice`, `CheckFeatureSupport`) on the RTX 2070; recorded DXR tier, shader model, binding tier, debug layer availability.
6. Wrote the Milestone 0 documents listed in the table above.

## What was **not** done

- No build of NeoTS2, SDL, or FreeType was attempted (prerequisites missing; see `docs/baseline.md`).
- No game was launched; no screenshot or baseline behaviour was captured.
- No renderer source code was modified. The only non-doc artifact is the probe under `tools/dxr_probe/` (untracked, outside the clone).
- No commits were pushed.

## Next smallest task

M5.6 — draw the real lot scene through `NativeDxrRenderer` with native D3D12 raster (Task E step 4): upload `MeshPack` geometry to native buffers, draw the opaque list from `FramePlan::collectDraws`/`FrameView::make` with a reversed-Z depth buffer, and pass the lot `--shot` camera check against the SDL GPU baseline. Acceptance criteria in `docs/native-backend-m55.md` §8.
