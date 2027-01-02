# Scope revision — 2026-01-01 (after the external code audit)

The external audit of the public repository is accepted as accurate on every structural point it
raises. Its central verdict — a credible native DXR foundation that is still a hybrid
rasterisation/ray-query renderer rather than a physically based, animation-ready ray tracer — is
correct. This document records the point-by-point assessment, the immediate bug-fix priorities,
and the revised milestones, task list and acceptance criteria from v0.1.1 onward.

## 1. Point-by-point assessment

| # | Audit finding | Our assessment against the code at v0.1.1 | Scope decision |
| --- | --- | --- | --- |
| 1 | Rasterised animation and ray-traced geometry are not synchronised | **Confirmed.** `dxr_skinned.vert.hlsl` poses skinned geometry only for raster; `prepareRayScene` skips `p.skinned`; BLASes are built from the static MeshPack vertex buffer; the TLAS signature has no joint/morph revision. Skinned primitives are therefore missing from sun/AO/reflection rays rather than wrong-pose — a structural gap either way. | **Highest priority.** Deformed position/normal buffer for ray tracing, BLAS build/update from it, independent pose/morph revisions, proper static/rigid/deforming AS classes. This is a root cause of lot-view tree/shadow problems (animated canopy/foliage and skinned objects are not in the ray world). |
| 2 | TLAS has an unwanted dependency on sun-shadow settings | **Confirmed for ≤ v0.1; partially mitigated in v0.1.1.** `prepareRayScene` used to choose sun casters or the opaque list as the single ray scene. v0.1.1 (`50b2823`) builds one union TLAS with instance masks: sun casters `0x03`, GI-only `0x01`, terrain `0x03`, stand-ins `0x01`, sun rays trace `0x02`, GI traces `0x01`. This restores GI membership but is not yet the independent per-feature classification the audit rightly asks for. | Replace the ad-hoc vector/mask rules with an explicit ray-scene classification (feature × instance-category table) and tests. Keep instance masks as the efficient mechanism; use separate TLAS builds where inclusion differs more deeply. |
| 3 | Reflections are not physically based | **Confirmed.** `dxr_gi.hlsl` takes the frame's colour copy for visible hits and otherwise uses flat material colour × (ambient + sun × visibility) with only cut-out textures; off-screen hits are not material-evaluated. The screen-space copy is a useful accelerator, not a foundation. | Full ray-hit material evaluation (albedo/base texture, normal maps/world shading normal, metallic, roughness, emission, opacity/alpha mode, later transmission/IOR). Screen-space colour copy demoted to optional visible-hit optimisation. This is the other root cause of the remaining mirror problem: membership alone does not texture or correctly light reflected off-screen surfaces. |
| 4 | PBR sidecar is metadata, not a complete PBR implementation | **Confirmed.** Roughness widens the primary reflected-ray cone in the G-buffer shader only; ray-hit evaluation does not sample a roughness lobe; IOR only scales dielectric F0 and does not refract. Emission/opacity/cutoff/albedo/metallic work as metadata. | Stop describing the renderer as PBR; call it "optional PBR-style material metadata". Adopt one shared `MaterialGPU`-style representation for raster and ray hits (roughness/metallic/transmission/IOR, texture handles, alpha mode/cutoff). |
| 5 | Acceleration structures are static-geometry oriented | **Confirmed.** `PREFER_FAST_TRACE` builds, static vertex buffers, no update flags; rigid moving objects rebuild via TLAS signature; deforming geometry is not handled. | Three geometry classes: static (build once), rigid moving (reuse BLAS, update TLAS transform), deforming (deformed buffer + BLAS update/rebuild + TLAS update). Track pose/morph revisions independently of transforms; avoid small animated objects invalidating static architecture. |
| 6 | Scene updates are expensive and incomplete | **Confirmed.** `addMeshes`/`replaceMeshes` re-pack and re-upload the whole scene; `setImages`, `setImagePixels`, `setLightMapFade`, `setLightMapFadeFrom`, `setTerrainLightMap`, `setSurroundings` are empty. This is also a likely contributor to city-view streaming/pop. | Resource-level versioning/generations for geometry, materials, textures, lights and AS; incremental `replaceMeshes`; dirty uploads; asynchronous upload queue; implement the missing renderer-interface methods. |
| 7 | Frame scheduler is unnecessarily synchronous | **Confirmed.** One main allocator/list, one AS batch list, `waitForGpu()` after every Present. GPU timings can still look good on a fast GPU, but there is no frames-in-flight pipeline. | Frame-resource ring (start with 3: allocator, descriptors/constants, fence), wait only on resource reuse/lifetime/readback, async uploads. |
| 8 | Temporal accumulation is only partially developed | **Confirmed.** AO history reprojects by camera + normal + camera distance; sun history by camera distance + G-buffer normal; no motion vectors, no previous depth/normal history, no neighbourhood clamp/variance estimate, no reflection history. | M8 temporal reconstruction: motion vectors for dynamic geometry, previous depth/normals, geometric validation, neighbourhood clamping, variance estimation, temporal denoiser, separate diffuse/specular accumulation policies. Do this before low-sample path tracing. |
| 9 | Game-renderer compatibility is incomplete | **Confirmed.** `drawInstancesToImage` returns `nullopt` (family cloud/portraits/Sim thumbnails missing), `projectedShadows=false`, environment cubes are placeholders for ray reflections, light-map fades are no-ops, several material/scene branches and effects are missing. `capabilities()` comments were stale after skinning landed. | Maintained compatibility matrix with one test per advertised capability; pre-alpha v0.2 gate covers visible gaps (Sims, family portraits, receivers) and documentation truthfulness. |
| 10–11 | Evolution to path tracing; modular architecture and staging | **Accepted.** Keep the DXR device/pipeline, AS, shader-table and timing infrastructure; do not stretch the AO/reflection shader into a path tracer. Both raster and ray tracing must consume the same authoritative scene/material/animation data. Gaussian splatting, if ever pursued, belongs in a separate geometry-representation module. | New milestone spine below (M8-A … M8-F, then M9 path tracing). |

Additional documentation drift found in this pass: `capabilities()` comment still says skinning is
missing; README/alpha notes must stay aligned with the new scope. Fixing comments/docs is included
under task **A4**.

## 2. Immediate bug-fix priorities (stop feature breadth until these are addressed)

1. **Mirror appearance (still open after v0.1.1).** The v0.1.1 TLAS decoupling restored GI membership
   but not ray-hit material fidelity. Implement the ray-visible material/texture representation and
   per-hit evaluation first (D1–D3), then re-test mirrors off-screen and in mirror-bounce views.
2. **Lot-view tree/fence/shadow artefacts (still open after v0.1.1).** Treat as animated-geometry +
   temporal correctness: get deformed/animated geometry into the same ray world as raster (B1–B4),
   add motion-aware history rejection (E1–E3), and test a swaying-tree + skinned-Sim lot view against
   the SDL reference under `--gpu-debug`.
3. **P0.3 receiver completion:** residual AO wedges at road bends/terrain breaks (separate from
   depth-normal clamp), lot imposters and water sheet receivers, neighbourhood sun pass (needs a
   lighting direction/colour source).
4. **Compatibility defects from play-test:** city-view family cloud/portraits
   (`drawInstancesToImage`), white seam at home wall/floor junctions, remaining play-test bugs.
5. **v0.1.x release hygiene:** every fix gets a clean `--gpu-debug` shot, live-frame check, updated
   compatibility matrix entry and release notes.

## 3. Revised milestones

The old M7-r2/M8–M11 ordering is superseded. M7 material work continues only as the shared material
model needed by ray hits; feature breadth waits on the M8 foundation.

| Milestone | Deliverable | Priority | Exit criteria |
| --- | --- | --- | --- |
| **M8-A — Unified ray-scene & material classification** | Explicit feature × instance-category classification (sun, AO, reflections, GI); shared ray-visible material record (base colour/texture, shading normal/normal map, metallic, roughness, emission, opacity/alpha mode, transmission/IOR hooks). | Highest | A1–A4 done; no feature reads another feature's inclusion list; capability matrix/comments truthful; mirror/tree regression captures added. |
| **M8-B — Animated geometry & dynamic acceleration structures** | Deformed position/normal buffer for skinned/morphed/animated geometry; BLAS build/update from deformed data; pose/morph revisions independent of transforms; static/rigid/deforming policy. | Highest | B1–B4 done; raster and RT geometry agree for animated objects; Sim/tree test passes against SDL reference. |
| **M8-C — Incremental scene updates & frame resources** | Resource-level generations for geometry/materials/textures/lights/AS; incremental `replaceMeshes`; implement no-op renderer methods; async upload queue; 3-frame resource ring with fences; remove per-frame full GPU wait. | High | C1–C4 done; changing a material/texture/pose does not repack/upload the whole scene; GPU timings include update/BLAS/TLAS/dispatch. |
| **M8-D — Ray-hit material evaluation** | `GiHit` evaluates the shared material record: base/normal textures, metallic/roughness/specular lobe, emission, opacity; screen-space copy only a visible-hit optimisation. | High | D1–D3 done; off-screen mirror/reflection hits textured and lit consistently; PBR wording and sidecar semantics documented honestly. |
| **M8-E — Motion vectors & temporal reconstruction** | Per-instance motion vectors, previous depth/normals, reprojection validation, neighbourhood clamping, variance estimate, temporal denoiser, separate diffuse/specular accumulation; reflection history. | High | E1–E4 done; animated foliage/Sim history validated without ghosting; AO/sun/reflection temporal tests pass. |
| **M8-F — Game-renderer compatibility** | `drawInstancesToImage` (portraits/family cloud/Sim thumbnails), projected Sim/object shadows, environment-cube/light-map fade/any remaining interface methods, compatibility matrix with tests. | High before public beta | F1–F3 done; every advertised capability has a test; family cloud and Sims visibly present. |
| **M9 — Physically based transport** | PBR BSDF evaluation, next-event estimation/MIS, light sampling, one indirect diffuse bounce → progressive path tracing with accumulation. | Next | M9-F/M9-G exits below; reproducible quality/performance vs hybrid renderer. |
| **M10 — Advanced materials & representation** | Transmission/refraction/IOR, caustics, advanced material branches; optional Gaussian-splatting module with its own intersection/AS/shading path (if pursued). | Later | Material/transport tests; no regression to core renderer. |
| **M11 — Hardening & release** | GPU budgets, watchdog/TDR soak, device-loss recovery UX, settings persistence, alpha/beta packaging, release automation. | Ongoing | Soak tests, release checklist, source/runtime assets current. |

## 4. Task list (new IDs)

### M8-A — Unified ray-scene & material classification
- **A1 (Highest):** formal `RaySceneClass` per instance/primitive: feature inclusion bits for sun,
  AO, reflections, GI; replace ad-hoc `sunCasters`/`giDraws`/mask rules with classified lists and
  tests. Keep instance masks; document each category (opaque, walls, glass/mirror, animated,
  raster-only imposters/roads, terrain, water).
- **A2 (Highest):** shared `MaterialGPU`-style record produced once per material for both raster
  scene material and ray-hit table; include texture indices, normal-map, alpha mode/cutoff,
  metallic/roughness/emission/transmission/IOR hooks.
- **A3:** regression captures for mirror (on-screen/off-screen/bounce) and lot tree/fence views under
  sun on/off; compare against SDL GPU.
- **A4:** truthfulness pass: capabilities comments, README/NATIVE wording ("PBR-style metadata",
  skinning state), compatibility matrix stub with one test per capability.

### M8-B — Animated geometry & dynamic acceleration structures
- **B1 (Highest):** compute deformed position/normal buffer for skinned (and animated canopy/swing)
  geometry via GPU skinning/compute or CPU reference; upload as ray vertex stream.
- **B2 (Highest):** build/refit/update BLAS from deformed geometry for deforming primitives; mark
  static BLASes immutable, rigid movers reuse BLAS with TLAS transform update; use update-oriented
  AS flags where appropriate.
- **B3 (Highest):** pose/morph revision counters per instance independent of transform/scene
  revisions; rebuild/update only affected BLAS/TLAS ranges.
- **B4:** include posed skinned/animated geometry in sun/AO/reflection/GI scenes; validate deformed
  meshes against SDL reference, not only static screenshots.

### M8-C — Incremental scene updates & frame resources
- **C1 (High):** implement `setImages`, `setImagePixels`, `setLightMapFade`,
  `setLightMapFadeFrom`, `setTerrainLightMap`, `setSurroundings`; no empty stubs for interface
  methods.
- **C2 (High):** resource generations for geometry/materials/textures/lights/AS; incremental
  `replaceMeshes`/`addMeshes`; dirty-only uploads; no whole-scene repack on sim changes.
- **C3 (High):** asynchronous upload queue (texture/mesh/AS jobs) with fence-tracked reuse.
- **C4 (High):** 3-frame resource ring (allocator, descriptors/constants, fence); remove the
  per-frame `waitForGpu()` after Present except for resource lifetime/readback.

### M8-D — Ray-hit material evaluation
- **D1 (High):** general ray-visible texture table/array (all caster base textures, later normal
  maps) with UV tiling; sample for off-screen/occluded hits.
- **D2 (High):** ray-hit shading evaluates the shared material record — base texture × colour,
  world shading normal, metallic/roughness specular, emission, opacity/alpha mode; screen-space
  colour copy remains only an optimisation.
- **D3 (High):** honest roughness/IOR semantics: sampled roughness lobe in ray-hit reflection;
  IOR/Fresnel weighting and transmission deferred to M10 where not implemented; sidecar docs and
  renderer naming updated accordingly.

### M8-E — Motion vectors & temporal reconstruction
- **E1 (High):** per-instance motion vectors for camera + dynamic geometry (from transforms and
  pose revisions); previous-depth/normal history.
- **E2 (High):** motion-aware reprojection with geometric validation for AO, sun and reflection
  histories; reset rules for camera cuts/scene/lighting changes.
- **E3 (High):** neighbourhood clamping and variance estimate to prevent history contamination;
  temporal denoiser; separate diffuse/specular accumulation policies.
- **E4:** reflection temporal accumulation buffer and tests; animated foliage/Sim history tests.

### M8-F — Game-renderer compatibility
- **F1 (High):** instances-only off-screen render path (`drawInstancesToImage`) with own lights,
  game alpha and skinned meshes → family cloud, family pictures, Sim thumbnails, recolour/decor
  pictures.
- **F2:** projected Sim/object/lamp shadow compatibility; environment-cube handling; remaining
  material/effect branches and interface methods surfaced by the compatibility matrix.
- **F3:** maintained compatibility matrix in `docs/` with automated/manual test evidence per
  advertised capability; fix capability/README drift.

### Cross-cutting P0 bug-fix queue (v0.1.x)
- **P0-a:** mirrors (depends on D1–D3; A3 captures).
- **P0-b:** lot-view tree/fence/shadow artefacts (depends on B1–B4, E2–E3).
- **P0-c:** receiver wedges at terrain/road breaks; lot imposters and water-sheet AO/sun; neighbourhood
  sun pass (needs lighting direction/colour).
- **P0-d:** family cloud/portraits (F1); white seam at wall/floor junctions; play-test regressions.
- **P0-e:** release hygiene: direct-file executable assets on GitHub, clean debug checks, updated
  notes and docs per fix.

## 5. Recommended sequence (commitment)

1. **M8-A** (classification + shared material record + truthfulness) — small, unblocks others.
2. **M8-B** (animated geometry + dynamic AS) in parallel with **M8-D** (ray-hit materials) — the two
   root causes of the mirror and tree problems.
3. **M8-C** (incremental updates + frame resources) — needed for streaming stability and performance.
4. **M8-E** (motion vectors + temporal reconstruction) — before any low-sample path tracing.
5. **M8-F** (game-renderer compatibility) — public-alpha gate.
6. Then **M9/M10** physically based transport and advanced materials; **M11** hardening/release.

Do not start M9 path tracing before M8-A/B/D acceptance criteria are met: building impressive
shaders on inconsistent geometry and material data is explicitly out of scope.

## 6. M8-A implementation progress (started 2026-01-01)

- **A1 — implemented (first pass):** ray-scene feature bits are now explicit in
  `native_dxr_renderer.cpp` (`kRayMaskAo=0x01`, `kRayMaskReflections=0x02`, `kRayMaskSun=0x04`,
  `kRayMaskGi=0x08`; scene/GI entries `0x0B`, sun-caster entries and terrain `0x0F`). `dxr_gi.hlsl`
  AO rays trace mask `0x01`, reflection rays trace mask `0x02`; `dxr_sun.hlsl` traces mask `0x04`.
  No feature reads another feature's inclusion list: sun casters and the GI list are classified
  into separate feature bits on their union instances. Categories are documented in code comments
  and in the compatibility matrix (opaque/layers scene, glass/mirror as GI geometry, terrain,
  raster-only imposter/road stand-ins).
- **A2 — implemented (shared material record):** `Impl::MaterialGpu` is built once per scene
  material (cached, cleared with scene upload) from the material fields plus optional PBR-style
  metadata: base colour/emissive/albedo multiplier, roughness, metallic, IOR, transmission hook,
  opacity, effective cutoff + override flag, alpha mode, base/normal/mask texture indices and
  emission scale. The raster `DxrMaterial` pbr fields and the ray draw table rows e..i are both
  filled from this record. `ShadowDraw` grew from 7 to 9 float4 rows (144 bytes); both ray shaders
  use stride 9; rows h/i are reserved for the M8-D ray-hit evaluator. Water keeps its own model
  with identity metadata as before.
- **A4 — implemented:** `capabilities()` comment corrected (GPU skinning is advertised for raster;
  ray scene does not include deformed geometry yet; off-screen instance pictures/projected shadows/
  env-cube textures etc. listed honestly); README/NATIVE wording changed from PBR to PBR-style
  metadata; new `docs/compatibility-matrix.md` lists every capability/interface method with status
  and evidence/test pointer.
- **A3 — not yet:** the mirror (on-screen/off-screen/bounce) and lot tree/fence regression capture
  set still needs to be recorded from user-visible mirror/tree views; current captures are the
  default lot and sun+AO lot shots only.

Verification at this point: default lot `--renderer dxr --gpu-debug`
(`artifacts/dxr-m6/m8a_lot_dbg.png`) gives the unchanged baseline `EE930246…` with 0 debug errors
/ 0 debug warnings, 7398-instance union TLAS, sun/reflection frames clean; sun + AO 1.4 full-size
`--gpu-debug` (`m8a_lot_sunao_dbg.png`, log `neots2-20270101-131021.log`) gives `B4D4A5CD…`,
1 sun / 1 reflection / 1 AO frame, `0 debug errors, 0 debug warnings`.

## 7. M8-B implementation progress (started 2026-01-01)

- **B1 — first pass landed (deformed ray positions):** CPU copies of each skinned primitive's
  bind-pose positions and per-vertex skin stream (plus the morph deltas) are retained at scene
  upload. Every frame `deformSkinnedPrimitive` applies the same morph deltas and weighted four-joint
  matrices as `dxr_skinned.vert` for each visible skinned ray instance, writing model-space
  positions into a persistent mapped `float3` upload buffer (`skinnedRayPositions`). Normals and
  tangents are not yet written to a deformed buffer; ray-hit shading of skinned surfaces still
  reads bind-pose normals from the original vertex stream (M8-D will consume deformed shading data).
- **B2 — dynamic BLAS landed (update policy revised after the device-hang fix):** each
  `(instance, primitive)` owns a dynamic BLAS built with `PREFER_FAST_BUILD` from the deformed
  position+normal slice (stride 24, original index buffer at `firstIndex`). A pose change does a
  full build into the same persistent result buffer with persistent scratch (never
  `PERFORM_UPDATE`: in-place updates hung the GPU on the test driver — see
  `docs/bugfix-device-hung-sims.md`). The frame-list build is recorded before the TLAS build and
  followed by a UAV barrier per BLAS. Static geometry keeps the existing immutable `state.blas`
  cache; `prepareRayScene` no longer puts skinned primitives in the static build list. Skinned
  rebuild counters are logged in the ray summary.
- **B3 — pose revisions landed (first pass):** `poseHashForInstance` hashes an instance's joint
  matrices and morph weights independently of its model transform; the TLAS signature mixes each
  skinned instance's pose hash and BLAS address, so the TLAS rebuilds when a pose changes and is
  reused when nothing moved. Still to do: split TLAS into static/deforming ranges or update only
  dirty instances, and track canopy/swing/non-skinned animated objects.
- **B4 — included in the ray world:** skinned draws appear in both the GI list and (where the frame
  planner includes them) the sun-caster list; both copies reference the posed dynamic BLAS, so sun
  shadows, AO and reflection rays now see the posed geometry instead of bind-pose or missing
  triangles.

Verification so far: default lot `--renderer dxr --gpu-debug` (`artifacts/dxr-m6/m8b_lot_dbg.png`,
log `neots2-20270101-132256.log`): unchanged baseline `EE930246…`, 0 debug errors / 0 warnings,
static BLAS 2097, union TLAS 7398 instances. Live lot at 1280×800 with AO 1.4 full-size
(`m8b_lot_live.png`, log `neots2-20270101-132359.log`): 116 frames presented, 6 skinned BLAS
builds, 0 skinned BLAS updates, 0 debug errors / 0 warnings — the static-pose lot did not change
joints during this run; the animated-household validation followed with the device-hang fix (see
§10 and `docs/bugfix-device-hung-sims.md`). Sun/AO/reflection screenshots of an animated Sim are
still to be captured;
the exact mirror/tree play-test views remain to be recorded under A3.

## 8. M8-A / M8-B closure status (2026-01-01)

### M8-A — closed
- **A1 closed:** explicit feature bits AO `0x01`, reflections `0x02`, sun `0x04`, GI `0x08` in the
  renderer and in `dxr_gi.hlsl` / `dxr_sun.hlsl`; instance categories carry only the bits they take
  part in; no feature reads another feature's inclusion list.
- **A2 closed:** `MaterialGpu` built once per scene material feeds both raster `DxrMaterial` and ray
  draw-table rows e..i (now a..j: 10 rows, 160 bytes). Shared base colour/emissive/albedo/roughness/
  metallic/IOR/transmission-hook/opacity/cutoff/alpha-mode/texture-index metadata.
- **A3 closed with available captures:** SDL reference default lot `artifacts/dxr-m6/p0_sdl_default.png`
  vs DXR posed-geometry baseline `artifacts/dxr-m6/m8b_normals_lot_dbg.png` (palms, fence, trees,
  pond/pool view), plus sun+AO full-size `m8a_lot_sunao_dbg.png`; both clean under `--gpu-debug`.
  The exact user mirror close-up view was not available as a scripted camera in this pass; mirror
  fidelity remains a visual play-test gate under M8-D (ray-hit material/texture evaluation), not a
  ray-scene-membership question.
- **A4 closed:** `docs/compatibility-matrix.md`, truthful `capabilities()` comment, README/NATIVE
  wording corrected to PBR-style metadata.

### M8-B — closed (first complete pass)
- **B1 closed:** CPU deformation now writes interleaved deformed **positions and normals** (6 floats
  per vertex) for every visible skinned ray instance, using the same morph position/normal deltas and
  weighted four-joint matrices as `dxr_skinned.vert`. Positions are read by the dynamic BLAS at
  stride 24; deformed normals are read by the GI hit shader from the same mapped buffer
  (`SkinnedVertices`, register `t11`). Static geometry keeps original normals.
- **B2 closed (policy revised — see §10):** one dynamic BLAS per `(instance, primitive)` built
  with `PREFER_FAST_BUILD` from persistent slices; a pose change rebuilds it in full into the same
  persistent result/scratch buffers (no `PERFORM_UPDATE`); per-build UAV barrier precedes the TLAS
  build; static primitives stay in the immutable cache.
- **B3 closed:** `poseHashForInstance` tracks joint matrices and morph weights independently of
  model-transform/scene revisions; the TLAS signature mixes pose hashes and dynamic BLAS addresses,
  so static frames reuse the TLAS and pose changes rebuild it. Per-instance dirty TLAS ranges are a
  future optimisation, not required for correctness.
- **B4 closed:** posed skinned geometry is referenced by both GI and sun-caster union instances, so
  AO, reflection and sun rays intersect the posed mesh; deformed normals shade generic skinned
  hits. Verified: default lot `--gpu-debug` baseline `EE930246…` unchanged, 3 skinned BLAS builds,
  `0 debug errors, 0 debug warnings`; live animated household at 1920×1080 (N002 lot 10) ran 85 s
  in normal and debug-layer modes with pose rebuilds and no device loss (§10). Rigid movers reuse
  their BLAS via TLAS transforms; non-skinned vertex animations (if any) still need the same
  deformation hook.
- **Remaining for M8-D/M10 (not M8-A/B):** general material texture/normal-map lookup for ray hits,
  sampled roughness lobe, refraction/transmission and the visible mirror improvement; temporal
  motion vectors and denoising (M8-E).

## 9. M8-C implementation progress (started 2026-01-01)

- **C1 — first pass landed (image and terrain light-map updates are no longer stubs):**
  - `setImages(scene, indexes, fade, levels)` re-uploads each changed image into its own texture slot
    via `Impl::reuploadSceneImage` (RGBA8 decoded upload, replaces only `state.images[index]`,
    invalidates cached descriptors and marks the cut-out array for rebuild) without touching geometry
    or acceleration structures.
  - `setImagePixels(index, image)` uses the same texture-only path (movie frames / recolour pixels).
  - `setTerrainLightMap(image)` re-uploads the terrain/road light map via
    `Impl::reuploadTerrainLightMap` (white fallback for a broken image) and recreates both SRVs
    (`kSrvTerrain+3` terrain, `kSrvRoads+1` roads).
  - `setLightMapFade(fade)` records the requested fade (`Impl::lightMapFade`); `setLightMapFadeFrom`
    holds new maps at once instead of cross-fading — the native scene shader still has a single
    light-map sample, so visual cross-fade is not implemented yet.
  - `setSurroundings(scene)` now refreshes the lot surroundings incrementally when only the lot's
    imposters and sea-haze setting changed (as `Game::showMargin` does): the existing imposter BLAS
    and textures are dropped, the new imposter mesh/textures are uploaded into the same state
    (`packImposters` / `uploadImposters`), `seaHaze` is updated and the TLAS is invalidated for
    the next frame; terrain paints, roads, the water sheet, geometry buffers, images and static
    mesh BLASes stay untouched. Other surroundings changes fall back to a full rebuild — see §12.
  - Corrected the stale `capabilities()` comment (posed skinned geometry now does enter the ray
    scene through M8-B dynamic BLASes).
- **C2 — first pass landed (incremental append/replace + resource generations):**
  - Shared scene vertex/index/skin/morph buffers are uploaded once with reserved capacity (their
    data plus half again, at least 8 MiB). `SceneState` tracks used and reserved bytes
    (`vertexBytesUsed/Capacity`, `indexBytesUsed/Capacity`, `skinBytes/Capacity`,
    `morphBytes/Capacity`). Existing buffers never move while the state lives, so every static BLAS,
    skinned ray BLAS, descriptor and vertex/index view keeps its GPU virtual address.
  - `addMeshes` growth and the indices passed to `replaceMeshes` are collected between frames
    (`Impl::pendingReplacedMeshes`). The quiet/burst coalescing from §10 still decides when to flush;
    `flushPendingGeometry` then calls `NativeDxrRenderer::updateSceneGeometry`, which tries
    `Impl::tryIncrementalGeometry` first and falls back to `rebuildScene` only when outside the
    incremental contract (mesh removal, a changed terrain object, shrinking env cubes, an old
    non-cut-out image newly needed as a cut-out, exhausted reserved room or missing vertex/index
    buffer).
  - Only the new/replaced meshes are packed (scratch `MeshData`), their `firstVertex`/`firstIndex`/
    `firstSkin` offsets and skin morph-vertex indices are rebased onto the end of the shared buffers,
    and just those bytes are appended with `CopyBufferRegion` (`Impl::appendBuffer`) into the
    reserved room. Skin/morph buffers are created on first use when a previously static scene gains
    its first skinned geometry (they are not referenced by acceleration structures).
  - Replaced mesh slots drop the old primitives' cached static BLAS entries, CPU skin copies and
    dynamic skinned-BLAS entries before being overwritten; appended meshes keep every existing
    primitive address. New skinned primitives get fresh CPU copies; new morph deltas are appended to
    `morphCpu`.
  - Only images beyond the previously uploaded count are decoded and uploaded; new environment cubes
    get their validity computed. The cut-out/wall-mask array is rebuilt only when the wanted set
    changes (and the TLAS is invalidated so draw-table cut-out slices are rewritten); otherwise old
    cut-out pixels and slice indices stay untouched.
  - Resource generations on `SceneState`: `geometryGeneration`, `meshGeneration` and
    `appearanceGeneration` increment with incremental updates; diagnostics count applied updates and
    fallbacks. The log line is `dxr: incremental geometry update: +N meshes, M replaced; … generation
    geometry X mesh Y appearance Z (update #K)`; a fallback logs why.
  - Closed in §13: terrain paints, roads and the water sheet are refreshed incrementally by
    `setSurroundings` (`packTerrainData`/`uploadTerrainData`), and dead ranges from replaced meshes
    are dropped by a geometry-only compaction (`compactGeometry`) when the reserved room runs out.
    Material-only changes still rely on the existing `addMaterials` copy path.
- **C3 — implemented (§13):** asynchronous upload queue. `uploadBuffer`, `uploadTextures` and
  `appendBuffer` record their copies on a 4-slot ring of dedicated allocators/lists and return
  without waiting for the copies; staging buffers are retired by the upload fence. Uploads execute
  on the same direct queue, ordered ahead of the next frame, and wait only for the most recently
  presented frame to finish before touching live resources. The explicit `onAllocator`/`onList`
  path used during renderer init stays synchronous.
- **C4 — still open:** one frame allocator/list and a single set of per-frame render/upload
  resources; `waitForGpu()` still runs after every Present, so only one frame is in flight. The
  3-frame resource ring/fences are not implemented. A single-frame deferral experiment (waiting at
  the start of the next Present instead of after the current one) produced intermittent
  `DXGI_ERROR_DEVICE_HUNG` during lot load under `--gpu-debug` and was reverted.

Verification: rebuilt cleanly; default lot `--renderer dxr --gpu-debug` (`artifacts/dxr-m6/m8c_lot_dbg.png`,
log `neots2-20270101-134006.log`) keeps baseline `EE930246…`, 0 debug errors / 0 debug warnings,
3 skinned BLAS builds. The new runtime texture-update entry points were compiled but not exercised by
the scripted static lot shot; live lighting/time-of-day changes are their validation case.
After the device-hang fix the same default-lot `--gpu-debug` baseline `EE930246…` was
re-verified on the final build (log `neots2-20270101-142802.log`), 0 debug errors/warnings.


## 10. Device-hang fix and geometry coalescing (2027-01-01)

Full write-up: `docs/bugfix-device-hung-sims.md`.

- **Crash fixed:** the `DXGI_ERROR_DEVICE_HUNG` reported from `19a281e` was the M8-B skinned-BLAS
  update path (`recordSkinnedBlas` issued `PERFORM_UPDATE` with a null source; the debug layer
  flagged id=1158, and in-place updates still hung the GPU after naming the source). Pose changes
  now do a full `PREFER_FAST_BUILD` rebuild into the primitive's persistent result buffer; no
  `PERFORM_UPDATE` is issued. Repro: copy of the user profile, N002 lot 10, 1920×1080, unpaused
  high speed. Before the fix: `nvlddmkm` 153 + `Display` 4101 events and device removed within
  ~40 s. After: 85 s normal and 85 s `--gpu-debug` live runs with an animated household, no device
  loss, zero D3D12 validation errors/warnings, GPU passes ~21–24 ms at 1920×1080. Default lot shot
  hash unchanged (`EE930246…`).
- **Stalls mitigated:** `addMeshes`/`replaceMeshes` now coalesce through
  `Impl::noteGeometryChange` / `flushPendingGeometry` (lone change 150 ms quiet; burst 1.2 s quiet,
  6 s cap; off-screen pictures flush immediately). On the repro the initial 16 geometry-growth
  events collapse into one rebuild and an 85 s run does 3 post-load rebuilds instead of ~14.
- **Still open:** C2 proper (incremental mesh/image/AS updates), C3 asynchronous uploads, C4 frame
  ring; isolated late geometry changes still pay a full repack hitch. Older hang reports from
  pre-M8-B builds were not individually re-tested.

## 11. M8-C C2 first pass — incremental geometry (2027-01-01)

Implemented in `src/render/dxr/native_dxr_renderer.cpp`; see §9 C2 for the mechanism.

Verification (local artefacts, logs under `build/Release/logs/`):

| Run | Result |
| --- | --- |
| Default lot 82 off-screen, `--renderer dxr --gpu-debug`, 1280×800 (`c2_release_shot.png`, `neots2-20270101-155728.log`) | Initial upload 2064 meshes, then `incremental geometry update: +10 meshes, 0 replaced; +1.05 MB vertices, +0.06 MB indices, +17 images, cut-outs refreshed; generation geometry 1 mesh 1 appearance 1`. Hash `EE930246…` identical to the full-rebuild baseline, `0 debug errors, 0 debug warnings`. Exercises new skin buffer creation, skinned CPU copies, new images, refreshed cut-outs and BLAS build for the appended meshes under GPU-based validation. |
| Forced replacement check (temporary test hook, removed): replace mesh index 0 and index 1500 during the same default-lot update, `--gpu-debug` (`c2_replace0.png`, `c2_replace1500.png`) | `+10 meshes, 1 replaced; … generation geometry 1 mesh 2 …`; both shots keep hash `EE930246…`, `0 debug errors, 0 debug warnings` — old BLAS/caches dropped and the slot rebuilt correctly. |
| Live N002 lot 10, 1920×1080, unpaused high speed, 75 s (`c2_final_live`, `neots2-20270101-155407.log`) | Initial lot upload `1376 meshes / 448 images`; one first fallback (`terrain object changed`, when the lot's terrain object first appears) rebuilt to `1422 meshes / 515 images`; then **6 incremental updates applied, 0 further full rebuilds**: +2/+1/+4/+2/+2/+4 meshes (up to generation geometry 6 mesh 6 appearance 6). Slow frames dropped from 2–4 s rebuild stalls to at most 543 ms (initial load) and ~230–250 ms on incremental updates; steady GPU passes 22–24 ms; no `nvlddmkm`/`Display` events, no device loss. |
| Same live run with `--gpu-debug` (`c2_live_dbg`, `neots2-20270101-155058.log`) | 5 incremental updates applied, 1 first-terrain fallback; only the debug-layer startup message, **0 D3D12 errors/warnings**; no device loss. |

Remaining: `setSurroundings` full-rebuild fallback, incremental surroundings refresh (C1 remainder),
dead-range compaction, C3 asynchronous uploads and C4 frame resource ring/fences.

## 12. M8-C C1 remainder — incremental surroundings refresh (2027-01-01)

Implemented in `src/render/dxr/native_dxr_renderer.cpp`: `Impl::packImposters` and
`Impl::uploadImposters` are now shared by the full scene upload and `Impl::refreshSurroundings`.
`NativeDxrRenderer::setSurroundings` first applies any pending incremental geometry change of the
same scene, then calls `refreshSurroundings`: when the terrain object is the packed one and (for
terrain-grid scenes) paints/roads/water sheet are unchanged, it waits for the GPU, drops only the
old imposter BLAS/textures, repacks and uploads the new imposter mesh and its textures, updates
`seaHaze`, bumps `SceneState::surroundingsGeneration`, invalidates the TLAS for the next frame and
logs `dxr: incremental surroundings refresh: …`. It works for terrain-less lot views too (their
terrain object carries neighbour backdrop imposters without a terrain grid). Any other change falls
back to `rebuildScene` with a logged reason.

Verification (local):

| Run | Result |
| --- | --- |
| Default lot 82 off-screen, `--gpu-debug` (`c1s_final_shot.png`, `neots2-20270101-164047.log`) | Hash `EE930246…` unchanged; incremental geometry `+10 meshes …`; `0 debug errors, 0 debug warnings`. |
| Live N002 lot 10, 1920×1080, 32 s, with a temporary test hook calling `setSurroundings` after each geometry update (`c1s_hook3`, `neots2-20270101-163821.log`) | 4 incremental surroundings refreshes (`93 lot imposter parts, 146 imposter textures, sea haze off; … generation surroundings 1…4`), 0 surroundings fallbacks, no device loss; geometry updates continued incrementally between them. |
| Same with `--gpu-debug` (`c1s_hook_dbg`, `neots2-20270101-163911.log`) | 4 surroundings refreshes, 0 fallbacks; only the debug-layer startup message, **0 D3D12 errors/warnings** (validates dropping the old imposter BLAS/textures, re-uploading the imposter mesh, and the refreshed TLAS build). |

The test hook was removed before commit. A real UI margin change (`Game::showMargin`) was not
scripted in this pass; it calls the same `setSurroundings(lot_)` path the hook exercised.
Terrain paint/road/water-sheet refresh, dead-range compaction and C3 followed in §13; C4 remains open.

## 13. M8-C — full terrain refresh, geometry compaction, async uploads (2027-01-01)

Implemented in `src/render/dxr/native_dxr_renderer.cpp`:

- **Terrain/surroundings refresh (C1 remainder).** The terrain block of `packScene` and the
  terrain/road/imposter/water-sheet block of `ensureSceneUploaded` were extracted into
  `Impl::packTerrainData` and `Impl::uploadTerrainData`, shared by the full pack/upload and by
  `Impl::refreshSurroundings`. A `setSurroundings` call on the same terrain object now waits for the
  GPU, drops the old terrain/road/imposter/water-sheet buffers, textures and BLASes, repacks and
  uploads all of it (paints, alphas, cells, light map, gradient, road quads and textures, imposters,
  water sheet and its tint/strength, terrain uniforms), rewrites the terrain/road static SRVs,
  bumps `surroundingsGeneration`, invalidates the TLAS and logs `dxr: incremental surroundings
  refresh: terrain … roads … water sheet … lot imposter parts …`. Mesh geometry buffers, images,
  static mesh BLASes and skinned ray state stay untouched. Remaining fallbacks: different terrain
  object, changed mesh/image/env-cube counts, GPU wait or upload failure.
- **Geometry-only compaction.** When an incremental update fails with `reserved geometry buffer
  room exhausted`, `Impl::compactGeometry` repacks every live mesh into new vertex/index/skin/morph
  buffers with fresh reserved slack, drops the old buffers (dead ranges included), rebuilds the
  skinned CPU copies and static caster BLASes, resets the dynamic skinned BLAS slots, invalidates
  the TLAS and logs `dxr: geometry compaction #N: … (was … with dead ranges) …`. It applies only
  while images, env cubes and the terrain object are unchanged; otherwise the full rebuild runs.
  `updateSceneGeometry` counts a successful compaction instead of a fallback.
- **Async upload queue (C3).** Uploads now use `Impl::UploadSlot` × 4 (dedicated direct command
  allocators/lists), a dedicated `uploadFence`/`uploadEvent` and a deferred `uploadStaging` list
  retired by fence value. `uploadBuffer`, `uploadTextures` (default path) and `appendBuffer` submit
  and return; copies are ordered before the next frame on the direct queue. They wait only for
  `lastPresentedFence` (the most recently presented frame) before touching live resources.
  Diagnostics counter `uploadsQueued` exists in `Impl`; the explicit `onAllocator`/`onList` upload
  path used during init stays synchronous.
- **C4 (frame ring) not done.** Present still signals the frame fence and calls `waitForGpu()`
  right after Present. Deferring that wait to the next Present was tried and reverted: with
  `--gpu-debug` two of three live runs hit `nvlddmkm` 153 and `DXGI_ERROR_DEVICE_HUNG` during lot
  load (`neots2-20270101-180636.log`, `neots2-20270101-181025.log`). A real multi-frame ring needs
  per-slot copies of the mapped upload buffers, descriptor heaps and every GPU render target.

Verification (temporary hooks removed before commit; logs under `build/Release/logs/`):

| Run | Result |
| --- | --- |
| Default lot 82 off-screen, `--renderer dxr --gpu-debug`, 1280×800 after C3/compaction (`c3shot.png`, `neots2-20270101-180409.log`) | Hash `EE930246…` unchanged, `0 debug errors, 0 debug warnings`. |
| Temporary swap hook forcing a refresh of the uploaded neighborhood terrain and of the lot terrain (`terr_swap2`, `neots2-20270101-175251.log`) | Neighborhood: `incremental surroundings refresh: terrain yes (5 layers, 98304 indices), roads 306 quads, water sheet 0 quads, 187 lot imposter parts (146 imposter textures) … generation surroundings 1`; lot: `terrain no … 93 lot imposter parts … (refresh #2)`. Both succeeded with geometry/images/static BLASes untouched, no D3D12 errors, no device loss. The hook toggled sea haze/reflection strength and one alpha byte. Water sheet was 0 quads in this neighborhood and was not separately exercised live. |
| Temporary hook forcing vertex room exhaustion on a later live update (`comp_live3`, `neots2-20270101-175919.log`, `--gpu-debug`) | `geometry compaction #1: 1435 meshes repacked into 80.01 MB vertices + 6.62 MB indices (was 79.83 + 6.61 MB with dead ranges), skin … morph …; static BLASes rebuilt; images, cut-outs, terrain and surroundings untouched`; subsequent updates continued incrementally; no D3D12 errors, no device loss. The run had no replaced meshes before the forced trigger, so reclamation of a measured dead range was not separately observed; the live log shows the repack including the pending appended meshes. |
| Live N002 lot 10, 1920×1080, unpaused high speed, 50 s, `--gpu-debug`, async uploads (`c3live2`, `neots2-20270101-181228.log`) | 6 incremental geometry updates applied, 1 first-terrain fallback; no D3D12 errors, no device loss, no upload-fence timeout. |

## 14. Visual fixes — skinned pre-pass and shadow cut-outs (2027-01-01)

- **Skinned Sim primitives now write depth and the G-buffer.** `Impl` creates three skinned pre-pass
  pipelines (`sceneDepthOnlySkinned`, `sceneGbufferSkinned`, `sceneGbufferSolidSkinned`) from
  `dxr_skinned.vert.dxil` + `dxr_depth.frag.dxil` / `dxr_gbuffer.frag.dxil` /
  `dxr_gbuffer_solid.frag.dxil`. `recordPreSceneRays` no longer skips skinned draws: it binds the
  joint/morph table (root SRV tables 7/8) and the vertex + skin streams with the primitive's own
  offsets, exactly as the raster skinned scene pass does. Sim pixels therefore carry their own
  depth, world normal and reflection flag into the reflection composite and AO, instead of leaving
  the background surface's G-buffer under them (which made Sims look transparent in front of
  mirrors, water and glossy floors).
- **Shadow cut-outs include blended-hair casters.** `packScene` and `tryIncrementalGeometry` now add
  base images of `blendedHair` materials to the cut-out image set (previously only `AlphaMode::Mask`
  base images and wall masks). Sun caster uniforms already give blended hair a 0.5 alpha cutoff, so
  those cards are now alpha-tested in sun rays instead of casting their whole rectangular card as an
  opaque shadow. Other caster classes keep their existing behaviour (sun casters admit only Opaque,
  Mask and blendedHair; other blended materials cast no shadow).
- **New default-lot baseline.** Default lot 82 off-screen 1280×800 `--renderer dxr --gpu-debug`
  (`simfix_shot.png`, `neots2-20270101-191509.log`): hash `3E92D4262FBDDB50BAECB7DFAD015FED6EBE9F5C937FCCB2C973196C85476149`
  (changed from `EE930246…` because Sim pixels now write their own depth/G-buffer and shade against
  their own AO/reflections), `0 debug errors, 0 debug warnings`, 2,097 BLAS, 3 skinned BLAS builds,
  51 cut-out textures.
- **Live check.** N002 lot 10, 1920×1080, 50 s, unpaused high speed, `--gpu-debug`
  (`simfix_live`, `neots2-20270101-191542.log`): 4 incremental geometry updates applied, first
  terrain fallback only; no D3D12 errors, no device loss, no upload-fence timeout.
- **Caveat.** The cut-out widening covers the blended-hair caster gap in the code; if a rectangular
  ground shadow still appears under a specific tree, that tree's leaf material is in another
  category (for example a non-Mask, non-hair blended card that is not in the sun-caster list, or a
  caster with cutoff zero) and its material flags need to be captured from the live scene.

## 15. M8-D — ray-hit material evaluation (2027-01-01)

Implemented in `src/render/dxr/native_dxr_renderer.cpp` and `src/render/shaders/dxr_gi.hlsl`
(recompiled `prebuilt/shaders/dxr_gi.dxil`):

- **D1 — general ray-hit texture table.** A reserved static range of `kSrvGiMax` = 4096 SRVs in the
  existing shader-visible heap (`kSrvGiBase`), filled by `Impl::fillGiTextureSrvs` from every
  uploaded scene image (base maps and normal maps, full resolution). Slots are rewritten only when
  the scene changes, new images are appended incrementally, or an image texture is replaced. The GI
  root signature gained descriptor table t12 (`GiTextures[]`) and both AO/reflection ray dispatches
  bind it. `GiHit` now samples the hit's real base texture through the shared material record's
  base-image index (`row h.x`) instead of relying on the 512-px cut-out array for colour.
- **D2 — shared material record in the hit shader.** `GiHit` evaluates `MaterialGpu` rows e..i:
  material colour × full-res base texture × albedo multiplier; normal map (`h.y`) perturbs the
  world shading normal through the interpolated vertex tangent frame; emission × texture; diffuse
  fades with metallic; opacity/cutoff and wall-mask tests stay as before. The visible surface still
  uses the screen-space colour copy; off-screen/occluded hits use this shading.
- **D3 — roughness/IOR semantics.** When the sidecar sets roughness or metallic, off-screen hits
  add a GGX sun specular lobe whose roughness is the sidecar roughness, F0 mixes the dielectric IOR
  value (`i.w`, default 1.5) with the albedo for metals; the primary reflection ray's roughness
  cone jitter was already in the G-buffer path. The faithful default (`f=(1,1,1,0)`, `g.w=0`)
  still evaluates to the previous diffuse + emission result. Transmission (`i.x`) remains a hook
  for M10; IOR is not used for Fresnel-weighted primary reflection weights and no refraction is
  implemented — say so in the docs rather than claiming full PBR.
- **Known limits after this pass:** off-screen hits have no secondary sun shadow ray (screen-space
  sun mask is used when the hit projects on screen, otherwise sunSeen = 1) and no AO estimate; the
  specular lobe is sun-only and active only when roughness/metallic is set; normal maps on skinned
  hits use the bind-pose tangent stream (deformed normals are exact, tangents approximate).
- **Verification.** Default lot 82 off-screen 1280×800 `--renderer dxr --gpu-debug`
  (`m8d_shot.png`, `neots2-20270101-224908.log`): new baseline hash
  `C967410FF70CA6F32CF6F34CF9E8A23C81FE37300038E8A67380A4FB532FBB36`, `0 debug errors,
  0 debug warnings`. The reflection image changes as expected (textured/lit off-screen hits); no
  descriptor-range or shader errors under GPU validation. Live N002 lot 10, 1080p, 50 s,
  unpaused high speed, `--gpu-debug` (`m8d_live`, `neots2-20270101-224929.log`): 3 incremental
  geometry updates including new images (ray-hit texture table updated incrementally), no D3D12
  errors, no device loss, no upload-fence timeout.

## 16. M8-F first pass — off-screen instance pictures (2027-01-01)

Implemented in `src/render/dxr/native_dxr_renderer.cpp`:

- **F1 — drawInstancesToImage.** `renderOffscreen` gained an instances-only picture mode. It saves
  and restores the shared renderer state (`instancesOnly_`, `ownLights_`, `objectLighting_`,
  `gameAlpha_`), clears the off-screen target to transparent black, and `recordFrame` skips the sky,
  terrain, lot imposters, roads, water sheet, ray passes and UI sprites for these pictures. The
  opaque, layers and blended instance lists come from `FramePlan::collectDraws`, which already
  honours `instancesOnly_`, `visible_`, own lighting and skinned primitives; the skinned pipelines
  pose Sims with the joint/morph buffer as in normal frames. `capabilities().offscreen` is now
  true.
- **Depth descriptor fix.** The off-screen picture depth now has its own DSV slot in the
  descriptor heap (slot 1); previously every off-screen picture overwrote the window depth's slot,
  leaving the next presented frame's `ClearDepthStencilView` pointing at a released resource
  (D3D12 debug error #1042). This was exposed once household portraits started using off-screen
  pictures.
- **F2 not done.** `projectedShadows` stays false: the game's projected Sim/object/lamp shadow
  pictures and street/skirt shadow maps are still not implemented in the native renderer. Effect
  playback, snow/cel/caustics and the remaining material branches are also unchanged.
- **F3 partial.** Compatibility matrix rows for off-screen instance pictures and the clean-shot
  baseline are updated; no automated test exists for drawInstancesToImage beyond the live portrait
  capture.

Verification:

| Run | Result |
| --- | --- |
| Default lot 82 off-screen, `--renderer dxr --gpu-debug` (`m8f_shot.png`, `neots2-20270101-231545.log`) | Hash `C967410F…` unchanged, `0 debug errors, 0 debug warnings`. |
| Live N002 lot 10, 1920×1080, 48 s, unpaused high speed, `--gpu-debug` (`m8f_live2`, `neots2-20270101-231741.log`) | `household portraits drawn`: 4 instance-only pictures at 256×256, 3–7 scene draws / 2.5k–3.7k triangles each, `sky no, terrain no`; no D3D12 messages, no device loss, no error after the dedicated DSV slot fix. A first run (`neots2-20270101-231600.log`) hit one `ClearDepthStencilView` stale-descriptor debug error before the fix. |

Remaining M8 items: M8-E temporal denoising/motion vectors, M8-C/C4 frame ring, M8-F projected
shadows / F2–F3 remainder, and the tree-shadow caveat for non-blended-hair caster materials.

## 17. Tree-shadow caveat — fallback shadow-group proxies hidden (2027-01-01)

Root cause found for the black squares under trees: they were the game's fallback **shadow-group
proxy meshes** (flat dark blob geometry the models carry for the game's projected-shadow system,
e.g. `groundshadow` groups). `FramePlan::collectDraws` falls back to those primitives when the
renderer reports `projectedShadows=false` and `shadowOptions_.groups` is on. The native DXR
renderer draws ray-traced sun/AO shadows instead, so these proxies appeared as dark rectangles on
the ground.

- `NativeDxrRenderer::setShadowOptions` now forces `groups = false` and stores the adjusted
  options, and the constructor starts with `shadowOptions_.groups = false`. The first time the game
  asks for shadow groups, the renderer logs `dxr: hiding the game's fallback shadow-group proxy
  meshes; ray-traced sun/AO shadows replace them`. They were already excluded from the ray casters
  (`eachCaster` skips `p.shadowGroup`).
- Verification: default lot 82 off-screen `--renderer dxr --gpu-debug` (`step1_shot.png`,
  `neots2-20270101-232602.log`) now draws **4035 scene draws / 962,257 triangles** instead of
  4606 / 964,812 — 571 shadow-group proxy draws and 2,555 proxy triangles removed — with the
  rendered image intact (ray-traced shadows still present), `0 debug errors, 0 debug warnings`.
  New baseline hash `8CF96B72A51BE8855D2F12A87C6AED5D15360C18EABCF6A863BF9A729B58CF75`.
- Live N002 lot 10, 1920×1080, 42 s, unpaused high speed, `--gpu-debug`
  (`neots2-20270101-232634.log`): suppression logged once, household portraits still render, no
  D3D12 errors, no device loss.
- Note: this removes the proxy squares under the ray-traced renderer. Projected shadow pictures
  (the game's own shadow maps, M8-F/F2) remain unimplemented; a tree leaf material that is not
  admitted as a sun caster still casts no ray-traced shadow (rather than a square).
