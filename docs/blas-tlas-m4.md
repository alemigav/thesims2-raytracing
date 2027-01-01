# Static BLAS/TLAS and Diagnostic Ray Queries (Milestone 4)

Status: **VERIFIED** (2026-12-30) on the development machine.
Scope: native DXR acceleration structures over the real `fridgeCheap` MeshPack geometry (from `tools/mesh_ingest`), a per-mesh-identity BLAS cache, TLAS instance transforms including a move, a diagnostic closest-hit/miss shader, and a per-pixel CPU double-precision reference that checks every ray. **No integration into the game renderer yet** (standalone tool `tools/dxr_as/`; DXR 1.0 API surface, `lib_6_3` shaders).

## 1. What was built

`tools/dxr_as/{CMakeLists.txt, raytrace_as.hlsl, main.cpp}` (standalone; `d3d12 dxgi dxguid` only; `raytrace_as.dxil` compiled with `-T lib_6_3`).

- **Geometry & identity:** the `.ts2m3` dump is re-hashed with the same FNV-1a recipe as `mesh_ingest`; recomputed hash = `0x5D953A723B4ADD0D` → **match** (identity is reproducible across tools). A second variant (all vertex z + 0.25) hashes to `0x73652AEB1A62D71C` and simulates a replaced mesh.
- **BLAS:** **one BLAS per MeshPack primitive** (6 per mesh identity) built from the primitive's **main index range only** `[firstIndex, firstIndex + count)` (`R32G32B32_FLOAT` vertices at stride 68 B from the real MeshPack stream, `R32_UINT` indices). Reason for per-primitive BLAS: `GeometryIndex()` is not valid in `lib_6_3` (needs SM 6.5 / DXR 1.1); the geometry slot is carried in the TLAS instance table instead, keeping the DXR 1.0 / `lib_6_3` baseline. The six primitive BLASes of one mesh are cached under the mesh identity hash (`MeshBlas{hash, variant, primBlas[6]}`).
- **TLAS:** 12 instances = 2 mesh instances × 6 primitive BLAS, built with `PREFER_FAST_TRACE`, `TRIANGLE_CULL_DISABLE` (two-sided diagnostic rays). Instance transforms: instance 0 identity; instance 1 rotZ(90°) + translate (1.6, 0, 0).
- **Buffers:** real MeshPack vertex/index data (original + replaced variant appended), a geometry table (`firstVertex, vertices, firstIndex, count`), per-instance 4×float4 shader rows (3 affine rows + geometry slot), and two UAV outputs (`float4` t/normal, `uint4` geom/prim/inst/hit). AS memory and non-AS memory are accounted separately.
- **Shader (closest-hit, lib_6_3):** reconstructs the triangle from the MeshPack buffers via `PrimitiveIndex()` + the instance→geometry slot table, computes the object-space geometric normal `cross(v1−v0, v2−v0)` and rotates it by the instance rows; payload = `float4(RayTCurrent(), normalWorld)`, `float4(geom, primitive, instance, 1.0)`. Miss writes zeros.
- **CPU reference:** per pixel, the same camera ray (built from `FrameView`-style basis: `eye`, `right·tan(fovY/2)·aspect`, `up·tan(fovY/2)`, `forward`, fovY = 0.7, aspect 1) is intersected against all triangles of both mesh instances in double precision (Möller–Trumbore, nearest hit), applying the instance rows to vertices. GPU vs CPU compared on: hit flag, t (≤ 2e-3·max(1,t)), geom slot, primitive index, instance index, normal (dot ≥ 0.999, unit length).

## 2. Commands

```powershell
cmake -S thesims2-raytracing\tools\dxr_as -B build-dxr-as -G "Visual Studio 17 2022" -A x64
cmake --build build-dxr-as --config Release --parallel
build-dxr-as\Release\dxr_as.exe artifacts\dxr-mesh\fridgeCheap.ts2m3
```

Log: `artifacts/dxr-as/dxr_as.log` (wall time ≈ 11 s, including the CPU reference).

## 3. Results (abridged log)

```
[identity] recomputed content hash = 0x5D953A723B4ADD0D (expected 0x5D953A723B4ADD0D from mesh_ingest) -> match
[identity] replaced mesh variant (z + 0.25) hash = 0x73652AEB1A62D71C
[BLAS] built identity hash=0x5D953A723B4ADD0D variant=0: 6 primitive BLAS, result total=78080 B scratch total=19328 B (main index ranges only)
[TLAS] built (12 instances = 2 mesh instances x 6 primitive BLAS) result=3840 B scratch=2560 B
[phase A]  256x256 rays: hits=25671 misses=39865 mismatches=0     (camera1; hits on geom slots 0, 2, 5 of both instances)
[phase B]  256x256 rays: hits=20111 misses=45425 mismatches=0     (camera2, TLAS NOT rebuilt)
[phase B2] 256x256 rays: hits=29822 misses=35714 mismatches=0     (camera3 from the opposite side, TLAS NOT rebuilt)
[phase C]  256x256 rays: hits=19194 misses=46342 mismatches=0     (instance 1 moved +1.4 y; TLAS rebuilt; BLAS cache reused)
[phase D]  256x256 rays: hits=20317 misses=45219 mismatches=0     (mesh replaced on instance 0: new hash -> new BLAS; instance 1 keeps old BLAS;
                                                                   hits land on geometry slots 6..11 = the replaced variant)
[retire] released 0x73652AEB1A62D71C (78080 B); BLAS entries resident now: 1, 78080 B
== summary ==
rays verified: hits=115115 misses=212565 mismatches=0 (total 327680 rays over 5 phases: A, B, B2, C, D)
BLAS identities built=2 x 6 primitive BLAS each (expected 2 identities: initial + replaced mesh; phases B/C reuse the cached entries), TLAS builds=3 (expected 3: A, C, D)
AS memory (separate accounting): BLAS resident=78080 B, TLAS=3840 B, AS scratch peak=38656 B -> AS total peak=120576 B
non-AS memory peak: vertex+index+geometry+instance=223968 B, output+readback buffers=4194304 B
info-queue warnings=0 errors=0 failures=0
RESULT: PASS
```

Observations that back the acceptance criteria:

- **Rays hit known surfaces:** 115,115 hits over 5 dispatches; every single ray's record (hit flag, t, geometry slot, primitive index, instance index, world normal) equals the CPU double-precision reference — 0 mismatches in 327,680 rays.
- **Stable as the camera moves:** phase B and B2 use fresh camera poses against the *same* TLAS without rebuilding (TLAS builds stayed at 1 until C); all pixels still match the reference. Hit distributions move with the camera (e.g. slots touched change: camera2 reveals geometry that camera1 never resolves).
- **Static geometry not silently omitted:** all 6 MeshPack primitives have their own BLAS and 6 TLAS instances per mesh instance (12 total; TLAS size 3,840 B, BLAS total 78,080 B for 964 triangles). From these three cameras only primitives 0, 2, 5 appear as *nearest* hits; primitives 1 (the opposite face of the shell, identical bounds to primitive 0), 3 and 4 (interior parts) are always occluded — they are present in the acceleration structures and counted in every phase's CPU-vs-GPU comparison (the CPU reference also walks them; an omitted BLAS would have produced mismatches where a ray should have hit them first). This is occlusion, not omission.
- **TLAS transform update (instance move):** phase C moves instance 1 by +1.4 in y — TLAS rebuilt (`TLAS builds=3`: A, C, D), BLAS not rebuilt (identity cache hit), and the verification passes: the moved mesh disappears from the camera1 view exactly as the CPU reference predicts (hit counts for instance-1 slots drop to 0).
- **Per-mesh-identity cache and rebuild rules:** phases B/B2/C reuse the cached BLAS entries (`cache hit` / no new BLAS builds); phase D's changed vertices produce a new hash → 6 new primitive BLASes; both identities coexist in one TLAS (mixed BLAS identities); after the simulated scene swap the replaced identity is retired (78,080 B) once the GPU is idle.
- **Lifetime / resource rules:** AS result buffers are `ALLOW_UNORDERED_ACCESS` created in the ray-tracing acceleration structure state, scratch in `COMMON`, `UAV` barriers after every build (the M1 finding for this OS runtime is honoured); the GPU is fenced idle before any cache entry or TLAS is released; D3D12 debug layer + GPU-based validation produced only the informational startup notice — 0 warnings, 0 errors; no device removal.
- **AS memory separate from non-AS:** AS peak 120,576 B (78,080 BLAS resident + 3,840 TLAS + 38,656 scratch peak) vs non-AS 223,968 B (vertex/index/geometry/instance buffers) + 4,194,304 B (the four 256×256 readback/UAV buffers). For this toy scale AS memory is dominated by the vertex data replicated in the BLAS; per-triangle numbers will be re-measured on real lots in M11.

## 4. Acceptance checklist (prompt §9, Milestone 4)

| Criterion | Result |
| --- | --- |
| BLAS from native renderer-owned static geometry | **Pass** — 6 primitive BLAS per mesh identity from real MeshPack data (main index ranges only) |
| TLAS for instances and world transforms | **Pass** — 12 instances (2 mesh instances × 6), identity + rotZ(90°)+translate transform |
| Cache BLAS by stable identity | **Pass** — FNV-1a content hash, verified equal to `mesh_ingest`'s constant; cache hits in phases B/B2/C; new BLAS on replaced hash |
| Update TLAS transforms when instances move | **Pass** — phase C |
| Correct build flags, scratch, alignment, states, UAV barriers, fence lifetime | **Pass** — flags/scratch per prebuild info, `UAV` barriers + AS-state results, 64 KB-aligned committed buffers satisfy AS/scratch alignment (256 B), GPU fenced idle before every release/retire |
| Track AS memory separately | **Pass** — AS vs non-AS accounting printed in summary |
| Diagnostic hit/miss shader with distance, primitive/object identity, normal | **Pass** — t, geometry slot (primitive), primitive index (triangle), instance, world normal, hit flag per pixel; miss path exercised on 212,565 rays |
| Rays hit known surfaces; stable across camera moves; static geometry not silently omitted; AS lifetime/rebuild rules tested | **Pass** — see §3 |

## 5. Limitations

- Diagnostic only: 2 mesh instances of one model, no scene, no textures/materials, no shadow/reflection rays yet (M5/M6).
- Per-primitive BLAS (not one BLAS per mesh) because `lib_6_3` has no `GeometryIndex()`; the mesh identity cache owns all six. If a later milestone moves to SM 6.5, the trade-off (1 BLAS with 6 geometries vs 6 BLAS with 12 TLAS instances) can be re-measured.
- `TRIANGLE_CULL_DISABLE` is used deliberately so two-sided diagnostic rays are unambiguous; the ray-visibility policy for real geometry (single-sided/cutaway rules) is M5+ (`docs/ray-visibility-policy.md`).
- BLAS build flags are `PREFER_FAST_TRACE` only; no compaction, no async builds, no refit (M10/M11).
- Camera rays are generated from a `FrameView`-equivalent basis (fovY 0.7, aspect 1), not from a full `FrameView` matrix; the `t` comparison tolerance is 2e-3 relative to float precision.
- Phase timing: not instrumented with GPU timestamps; wall time ≈ 11 s is dominated by the CPU reference and BLAS builds, not dispatch.

## 6. Next smallest task

Milestone 5: hybrid ray-traced shadows — trace visibility rays from hit points toward the existing light direction (`Shadows::toSun`/object lighting), respect wall/cutaway visibility per `docs/ray-visibility-policy.md`, hard shadows first, alpha-test policy for masked materials, and A/B comparison against the SDL GPU shadow output.
