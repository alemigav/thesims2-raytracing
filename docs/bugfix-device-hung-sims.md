# Fix: `DXGI_ERROR_DEVICE_HUNG` when playing a household (2027-01-01)

Status: **fixed and verified** for the crash reported from build `19a281e` (M8-B). A second,
non-fatal contributor (full scene rebuilds during household load) is **mitigated by coalescing**;
true incremental geometry updates remain open under M8-C/C2.

## What the user saw

Build `0.4.8-dev.5+19a281e085-modified`, windowed 1920×1080, menu → neighborhood N002 → lot 10
(`logs/neots2-20270101-133743.log`):

- The household loads in a burst of full scene uploads (`1557 → … → 1603` meshes, 645 → 707 images)
  about every 1.3–1.7 s, each followed by ~1239 BLAS builds.
- The window stops responding for ~11 s during the burst (`slow frame: 11272 ms`).
- After the burst, GPU frames are healthy (~16–18 ms at 1920×1080).
- When play resumes and the Sims start moving, the next few frames are logged with growing draw
  counts, then `error: dxr: the graphics device was removed (0x887A0006, DXGI_ERROR_DEVICE_HUNG)
  after Present` and `slow frame: 6800 ms`.

The same failure was reproduced in an automated run of the copied profile (N002, lot 10,
1920×1080, `--play 4 --lot 10 --unpaused`): `nvlddmkm` event 153 (GPU error) fires immediately at
the frame in question, followed 4–7 s later by `Display` 4101 (driver reset) and the renderer's
device-removed error. Earlier crash reports in `logs/crash-*` show the same `nvlddmkm` 153 → 4101
pattern.

## Root cause: the skinned-BLAS update path

M8-B (`84777b9`) added dynamic bottom-level acceleration structures for animated (skinned) Sims.
On a pose change `recordSkinnedBlas` issued a `PERFORM_UPDATE` build whose
`SourceAccelerationStructureData` was left null. The D3D12 debug layer names it directly
(`--gpu-debug` live repro):

```
D3D12 ERROR: ID3D12CommandList::BuildRaytracingAccelerationStructure:
pDesc->SourceAccelerationStructureData must be non-null and 256 byte aligned
```

Setting `SourceAccelerationStructureData = dyn.address` removed the validation error, but the GPU
still hung on the first in-place update (no further validation messages; `RemoveDevice` reason
`DXGI_ERROR_DEVICE_HUNG`). Bisecting with temporary pass switches (since removed) showed:

| Ray work enabled | Result |
| --- | --- |
| none (ray scene and passes skipped) | clean for 62 s |
| skinned draws excluded from ray scene, all ray passes on | clean for 62 s |
| dynamic BLAS built once, never updated on pose change | clean for 62 s |
| every pose change rebuilds the BLAS into fresh buffers | clean for 62 s |

So the fault was specific to the in-place `PERFORM_UPDATE` operation on this driver
(NVIDIA GeForce RTX 2070, driver 32.0.16.1062).

**Fix:** `recordSkinnedBlas` now always does a full `PREFER_FAST_BUILD`
`BuildRaytracingAccelerationStructure` into the primitive's persistent result buffer, reusing the
same scratch buffer; no `PERFORM_UPDATE` is issued. Buffers are still allocated once per skinned
primitive, the per-build UAV barrier before the TLAS build is unchanged, and pose changes still
trigger a BLAS rebuild + TLAS rebuild. `skinned BLAS builds` now counts every pose rebuild
(`skinned BLAS updates` stays 0 and is kept only as a diagnostic).

## Contributing problem: full rebuild on every Sim part

While the household dressed, `Game::sendLotChanges` calls `addMeshes` / `replaceMeshes` for every
new Sim part or outfit. Both called `rebuildScene`, which waits for the GPU, re-packs the entire
scene (~80 MB vertices, 500+ textures decoded/uploaded again), pre-builds every BLAS and replaces
the scene state. Measured on the same repro: **14 full rebuilds in 47 s**, with multi-second
stalls and the window reported as not responding.

**Mitigation (interim, inside `NativeDxrRenderer`):** `addMeshes` / `replaceMeshes` now only note
that the live app scene changed. `Impl::noteGeometryChange` / `flushPendingGeometry` coalesce the
changes and run one rebuild from the frame loop:

- a lone change is uploaded after a 150 ms quiet period;
- a burst of changes (≤1 s apart, or following an upload less than 2 s ago) waits for 1.2 s of
  quiet, capped at 6 s so continuously changing scenes still update;
- explicit off-screen pictures (`drawToFile`, `drawViewToImage`, `benchmark`) force an immediate
  flush, so scripted shots are exact;
- `swap()` / `rebuildScene()` clear any pending pointer, and the stored pointer is the app's live
  `Scene` (`lot_` / `hood_.scene`), which outlives pending frames.

Result on the same live repro: the 16 growth events of the initial dressing burst (5 s of app
changes) collapse into **one** rebuild; an 85 s run performed 3 post-load rebuilds instead of
~14. `addMeshes`/`replaceMeshes` still ultimately do a full repack, so isolated late outfit/mesh
changes can still cost a short hitch until M8-C/C2 provides incremental uploads.

## Verification

| Run | Result |
| --- | --- |
| Default lot 82 off-screen shot, `--renderer dxr --gpu-debug`, 1280×800 | SHA-256 `EE9302466EAC7BEFDBDACCAB7A3FF7AFB0F5DE8AFE4A6EF6C96347115A0E233A` — unchanged baseline; 2097 static + 3 skinned BLAS builds; `0 debug errors, 0 debug warnings` |
| Live N002 lot 10, 1920×1080, unpaused high speed, 85 s | No device loss, no `nvlddmkm`/`Display` events; animated household (dancing, hugging, visitors); steady GPU passes ~21–24 ms at 1920×1080; initial burst coalesced to one rebuild |
| Same with `--gpu-debug` (GPU-based validation), 85 s | No device loss; only the debug-layer startup message, **0 validation errors/warnings** |
| Earlier bisect runs (same repro, 62 s each) | rays-off / skinned-excluded / no-update / rebuild-each-pose all clean; default config crashed before the fix |

Repro script and logs are local artefacts (`artifacts/repro.ps1`, `artifacts/repro/*.txt`, and
`build/Release/logs/neots2-20270101-14*.log`), outside version control.

## Scope / remaining work

- This diagnoses the crash from `19a281e`. Older hang reports (`logs/crash-20261231-*`,
  `logs/crash-20270101-1331*`) come from earlier builds, some with local modifications; they were
  not individually re-tested after this change. `docs/device-hang-t19.md` records the earlier
  T19/T20 findings.
- The coalescing layer began as a crash/stall mitigation. M8-C/C2 has since added the incremental
  path behind it (reserved geometry buffers, dirty-only mesh/image/cut-out uploads, resource
  generations, in-place mesh replacement; see `docs/scope-revision-2026-01-01.md` §9 and §11).
  `setSurroundings` now refreshes terrain/roads/water sheet/imposters incrementally and C3 async
  uploads are implemented (see `docs/scope-revision-2026-01-01.md` §13); C4 (frame ring) remains
  open, and a single-frame Present-deferral experiment was reverted after intermittent device
  hangs under `--gpu-debug`.
