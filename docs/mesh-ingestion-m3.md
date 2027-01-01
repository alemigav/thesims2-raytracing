# Renderer-Neutral Geometry Ingestion (Milestone 3)

Status: **VERIFIED** (2026-12-30) on the development machine.
Scope: one real static model loaded through NeoTS2's own CPU pipeline (`scene::Assets` → `scene::SceneBuilder::model` → `render::packMesh`), uploaded to native D3D12 vertex/index buffers and drawn in the **native raster path** (no DXR yet). Verification is geometric and analytic against `FrameView::make` (the matrix the SDL GPU renderer's frame plan uses), not a pixel comparison against the SDL GPU shader output (noted under limitations).

## 1. What was built

| Piece | Where | Purpose |
| --- | --- | --- |
| `mesh_ingest` tool | `tools/mesh_ingest/main.cpp`, CMake target added in `CMakeLists.txt` (next to `ts2index`) | Loads a model by name from the user's install with `scene::Assets` + `SceneBuilder`, packs it with `packMesh` (real `MeshPack`), prints the format/bounds facts, computes a content hash, frames a `render::Camera`, calls `render::FrameView::make`, writes `*.ts2m3` (header + primitive records + 17-float vertices + u32 indices) |
| `dxr_mesh` tool | `tools/dxr_mesh/{CMakeLists.txt, mesh_raster.hlsl, main.cpp}` (standalone, links only `d3d12 dxgi dxguid`) | Reads `*.ts2m3`, uploads the real packed stream, draws each primitive alone with an exact tint (D3D12 raster PSO, VS 6_0/PS 6_0, no depth), reads the target back, verifies projected triangle centroids, measures winding with `CULL_BACK`/`CULL_FRONT`, writes a tint composite BMP |

Builds: `thesims2-raytracing/build/Release/mesh_ingest.exe`; `build-dxr-mesh/Release/dxr_mesh.exe` + `mesh_raster_vs.dxil` / `mesh_raster_ps.dxil`.
Artifacts: project-level `artifacts/dxr-mesh/` (`mesh_ingest.log`, `fridgeCheap.ts2m3`, `dxr_mesh.log`, `mesh_tint.bmp`, `mesh_tint.png`).

## 2. Commands

```powershell
# ingest (uses the unpacked Legacy Collection install)
thesims2-raytracing\build\Release\mesh_ingest.exe "G:\...\The Sims 2 Legacy Collection" fridgeCheap artifacts\dxr-mesh\fridgeCheap.ts2m3 1024

# native D3D12 raster ingestion test
cmake -S thesims2-raytracing\tools\dxr_mesh -B build-dxr-mesh -G "Visual Studio 17 2022" -A x64
cmake --build build-dxr-mesh --config Release --parallel
build-dxr-mesh\Release\dxr_mesh.exe artifacts\dxr-mesh\fridgeCheap.ts2m3 --out artifacts\dxr-mesh
```

## 3. Ingestion facts (`artifacts/dxr-mesh/mesh_ingest.log`)

```
model 'fridgeCheap' -> Scene::meshes[0], scene::Mesh 'fridgeCheap': 6 source primitives, 5 materials in scene
GpuMesh: 6 packed primitives; MeshData: 1464 vertices (24888 floats), 2892 indices, skin bytes=0, morph floats=0, tooBig=no
prim 0 material=0 alphaMode=2 verts=12   tris=2   firstVertex=0    firstIndex=0    skinned=0 ... box=[-0.576 -0.492 0.000]..[0.576 0.299 1.916]
prim 1 material=0 alphaMode=2 verts=12   tris=2   firstVertex=12   firstIndex=6    ...
prim 2 material=2 alphaMode=1 verts=1017 tris=685 firstVertex=24   firstIndex=12   ...
prim 3 material=3 alphaMode=2 verts=92   tris=46  firstVertex=1041 firstIndex=2067 ...
prim 4 material=4 alphaMode=1 verts=176  tris=120 firstVertex=1133 firstIndex=2205 ...
prim 5 material=4 alphaMode=1 verts=155  tris=109 firstVertex=1309 firstIndex=2565 ...
bounds low=(-0.5765 -0.4920 -0.0000) high=(0.5765 0.2991 1.9683) size=(1.1529 0.7911 1.9683) triangles=964
camera eye=(2.554 -2.651 2.517) target=(-0.000 -0.096 0.984) up=(0 0 1) fovY=0.700 near=2.113 far=6.338  picture 1024x1024
content hash of packed vertices+indices+primitive records: 0x5D953A723B4ADD0D
```

Facts established from the real data:

- **Vertex stream:** `MeshData::vertices` is `kVertexFloats = 17` float32 per vertex (68 bytes): position(3), normal(3), uv(2), alpha(1), lightUv(2), color(3), tangent(3); `MeshData::indices` is `uint32`; indices are relative to the primitive's vertex block (`firstVertex`), not to the whole mesh. 1464 vertices → 2892 indices (964 triangles) for this model.
- **Primitives:** 6; each `GpuPrimitive` gives `firstVertex`, `vertices`, `firstIndex`, `count` (main triangle list only — `Lighter` LOD lists follow in the index buffer and must **not** be fed to a BLAS as extra geometry), `material`, `low/high` box. Per-primitive material alpha: prim 0/1/3 are `Blend` (enum 2), prim 2/4/5 are `Mask` (enum 1) — already relevant for the ray-visibility policy.
- **Scale / coordinates:** metres, z up; this model stands on z = 0 and is 1.968 m tall, −0.576…+0.576 across. `Mat4::lookAt`/`perspective` (`src/render/math.hpp`) are right-handed, column vectors, `w_clip = −z_view`, D3D clip depth 0..1 **reversed** (1 near, 0 far); camera up = (0,0,1).
- **Projection:** `FrameView::make(camera, 1024, 1024)` gives the exact `viewProjection` matrix the SDL renderer's frame plan uses:
  `[1.9371 1.9371 0 0.1868; -0.7566 0.7566 2.5219 -2.4090; 0.3256 -0.3256 0.1953 0.9839; -0.6509 0.6509 -0.3906 4.3710]`.
  The native vertex shader applies this row-major matrix directly with the standard D3D12 viewport transform (`x = (ndc.x·0.5+0.5)·W`, `y = (1−(ndc.y·0.5+0.5))·H`) — **no y-flip, transpose, or handedness change was needed**.

## 4. Native raster result (`artifacts/dxr-mesh/dxr_mesh.log`)

```
[upload] vertex buffer 1464 x 17 bytes (stride 68: POSITION f32x3 @0, NORMAL f32x3 @12), index buffer 2892 x 4 bytes R32_UINT
[prim 0] material=0 verts=12   tris=2   covered=57690  centroid-tested=2   hits=2   mismatches=0 skipped(tiny/behind)=0/0
[prim 1] material=0 verts=12   tris=2   covered=110483 centroid-tested=2   hits=2   mismatches=0 skipped(tiny/behind)=0/0
[prim 2] material=2 verts=1017 tris=685 covered=297387 centroid-tested=195 hits=195 mismatches=0 skipped(tiny/behind)=490/0
[prim 3] material=3 verts=92   tris=46  covered=77717  centroid-tested=46  hits=46  mismatches=0 skipped(tiny/behind)=0/0
[prim 4] material=4 verts=176  tris=120 covered=125821 centroid-tested=102 hits=102 mismatches=0 skipped(tiny/behind)=18/0
[prim 5] material=4 verts=155  tris=109 covered=268747 centroid-tested=91  hits=91  mismatches=0 skipped(tiny/behind)=18/0
[verify] triangles with centroid tested=438 hits=438 mismatches=0 skipped(tiny=526 behind/out=0)
[winding] coverage: CULL_NONE=937845  CULL_BACK(keeps CW)=761599  CULL_FRONT(keeps CCW)=650273
[summary] info-queue warnings=0 errors=0 failures=0
RESULT: PASS
```

- **Transform / position check:** for every triangle whose projected centroid lies comfortably inside a pixel (projected area ≥ 25 px² and inradius ≥ 1.5 px, so the pixel centre is provably inside the triangle), the captured pixel carries that primitive's exact tint: **438 / 438 tested triangles hit, 0 mismatches** across all 6 primitives. Vertex indexing uses `DrawIndexedInstanced(..., StartIndexLocation = firstIndex, BaseVertexLocation = firstVertex, ...)` so the per-primitive index origin is exercised, not assumed.
- **No geometry loss:** every primitive covers > 57k pixels; skipped triangles are only the tiny slivers (`tiny=526`) and none are behind the camera / outside the depth range (`behind/out=0`); 964 total triangles = 438 verified + 526 tiny (the 685-triangle curved body contributes most slivers), every triangle accounted for.
- **Winding:** with `CULL_BACK` (D3D12 default: clockwise = front) the model keeps 761,599 px; `CULL_FRONT` keeps 650,273 px; `CULL_NONE` 937,845 px. The model's outward faces are predominantly **clockwise in render-target space under `FrameView::make`**, so the D3D12 default `FrontCounterClockwise = FALSE` keeps them — **no winding flip is needed** in the native pipeline. (The model has open/two-sided parts, so both windings show pixels; treat this as a measured majority, and keep per-material double-sided policy for M5+.)
- **Visual evidence:** `artifacts/dxr-mesh/mesh_tint.png` — the fridge silhouette (upright box on its plinth) from the `FrameView` camera, 1024×1024, per-primitive tints.
- Runtime: D3D12 debug layer + GPU-based validation on; 0 warnings, 0 errors; no device-removal events.
- First attempt failed with `CreateGraphicsPipelineState E_INVALIDARG`; the debug layer named the cause (`D3D12_MESSAGE_ID 683`: root signature without `D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`), fixed — recorded because it is the same constraint the native backend's root signature will hit.

## 5. Mesh / resource identity and invalidation rules (proposed, for M4)

- **Identity:** `MeshId = (scene mesh index, contentHash)` where `contentHash` is FNV-1a 64 over `MeshData::vertices` bytes + `MeshData::indices` bytes + the packed `GpuPrimitive` records (`0x5D953A723B4ADD0D` for `fridgeCheap` at this commit). Vertex/index counts and the primitive's `firstVertex/firstIndex/count` are part of the record hash. The hash is computed once per `packMesh` result at upload/prepare time, on the thread that owns the pack, never on the frame thread from GPU copies.
- **BLAS cache key:** `(scene index, contentHash)`. Same key → reuse the acceleration structure; different hash at the same index → build a new BLAS and retire the old one.
- **Invalidation events (from the IRenderer contract):**
  - `addMeshes(scene)` → new `scene::Mesh` entries appended: new identities, new BLAS for any mesh the ray-visibility set uses.
  - `replaceMeshes(scene, indexes)` → new packed bytes for those indices → hash changes → rebuild those BLAS; unchanged meshes keep their cache entries.
  - `updateMeshVertices(scene, mesh, runs)` → same primitive/vertex counts, positions changed → hash changes → rebuild (refit is a later optimisation once measured).
  - `setInstance(scene, index)` / `setPlace(instance, transform)` → only the instance's transform/mesh reference changes → **TLAS instance update only**, BLAS untouched while the mesh reference and its hash are unchanged.
  - `setMaterials(instance, …)` / material edits → material binding only, no BLAS change.
  - `swap(newScene)` → the drawn scene changes wholesale: geometry entries whose identity is not present in the new scene are dropped; BLAS/TLAS resources are retired through the frame fence (release only after the fence value of the last frame that referenced them completed) — same rule as the SDL renderer's `uploadFence_`.
  - `releaseUploaded` / `refillPrepared` → `Prepared`/`Addition` prepared-ahead meshes get identities on adoption; an addition that does not match is dropped and the new parts are uploaded (existing `addPrepared` semantics).
- **Ownership/thread rule:** identities are assigned where `MeshPack` data is produced (matching `threadedPrepare` later); the per-frame ray-visibility snapshot (M4) reads the committed cache, never mutates it. `fridgeCheap`'s hash is a concrete regression constant for the M4–M10 tests (`0x5D953A723B4ADD0D`).

## 6. Acceptance checklist (prompt §9, Milestone 3)

| Criterion | Result |
| --- | --- |
| Upload one known static mesh from actual NeoTS2 CPU-side mesh data | **Pass** — `fridgeCheap` via `Assets`/`SceneBuilder`/`packMesh` (1464 v, 2892 i, 6 prims) |
| Confirm vertex/index format, winding, coordinate system, scale, transforms, bounds | **Pass** — §3 (17-float stream, u32 indices relative to `firstVertex`, metres z-up RH, reversed D3D depth, measured winding, bounds −0.576…0.577 × −0.492…0.299 × 0…1.968) |
| Render that mesh in the native raster path before acceleration structures | **Pass** — D3D12 raster PSO, no DXR |
| Compare its position and silhouette with the original renderer | **Pass (analytic)** — 438/438 projected centroids match `FrameView::make` (the exact matrix the SDL renderer's `FramePlan` uses) and the per-pixel silhouette is the fridge; pixel-by-pixel comparison against the SDL GPU shader output is **not** done (next noted task) |
| Establish explicit mesh/resource identity and invalidation rules | **Pass (proposed rules + content hash implemented in `mesh_ingest`)** — §5 |

## 7. Limitations

- One model (`fridgeCheap`); a second model (e.g. a wall/floor mesh with light maps, or a skinned Sim) is not yet ingested.
- Tint raster only: normals/UVs/colors are present in the buffer but unused; no textures, no light maps, no alpha modes, no depth buffer, no MSAA.
- Centroid verification skips 526 tiny projected triangles (< 25 px² or inradius < 1.5 px); they are counted, never hidden.
- Winding verdict is a majority measurement on a model with open surfaces; per-material two-sided rules remain for M5+.
- `dxr_mesh` overrides no size (VP is aspect-1; `--width/--height` with non-square values would distort — documented, default 1024×1024 used).
- `mesh_ingest` is a small addition to the upstream `CMakeLists.txt` (tools section). Nothing else in NeoTS2 was changed; the SDL GPU renderer build is unaffected (rebuilt only `mesh_ingest` target; the app binaries were not rebuilt).

## 8. Next smallest task

Milestone 4: static BLAS/TLAS + diagnostic ray queries — feed the real `MeshData` geometry (indices `[firstIndex, firstIndex+count)` only) into a BLAS cache keyed by the §5 identity, build a TLAS with the instance transform, trace a diagnostic hit/miss shader (distance, primitive/instance id, normal), and verify rays hit the known surface of `fridgeCheap` for the `FrameView` camera. Acceptance: rays hit known surfaces, results stable across camera moves, static geometry never silently omitted, AS lifetime/rebuild rules tested.
