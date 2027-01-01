# P0 bug-fix pass — playtest findings (2026-01-01)

Compared against the SDL GPU ("SDR") renderer on the same baseline save and shots.

## Are the M6 follow-ups / M5.7 gaps related?

- The **M6 follow-ups** (T13–T19) were closed in `docs/m5-m6-closeout.md`; the remaining M6 limits
  (flat reflection fallback without textures, roughness grain, temporal reflection filter) do not
  cause the reported bugs.
- The **M5.7 gaps** do: the report's §8 explicitly lists *no skinning (`skinReady` false → skinned
  parts/Sims skipped)* and *`drawInstancesToImage` still `nullopt`*. These two directly explain the
  invisible Sims and the missing family members in the city-view family preview/cloud. Both are
  carried in M10/T23 of the old plan, but they are needed before a public alpha.

## 1. Invisible Sims — first fix (partially verified)

- **Cause:** `NativeDxrRenderer::skinReady` always returned false and `capabilities().gpuSkinning`
  was false, so `FramePlan::collectDraws` skipped every skinned primitive; the native scene shader
  had no skin path at all.
- **Fix in this pass:** new `dxr_skinned.vert.hlsl` (same lighting outputs as `dxr_scene.vert`, so
  `dxr_scene.frag` is shared) applies MeshPack's morph deltas and weighted 4-joint skinning from the
  renderer's joint table (`RendererState::jointData_`, uploaded each frame to a mapped buffer) and
  the per-vertex skin stream (`MeshPack::MeshData::skin` / `morphs`, now uploaded with the scene).
  Six blend-kind skinned pipelines are created; `skinReady` is true once the scene's skin buffer is
  uploaded; `gpuSkinning` is reported true. Skinned primitives stay out of the G-buffer pre-pass and
  the ray scene for now (they are posed only by the skinned scene pipeline).
- **Verified so far:** default lot `--renderer dxr --gpu-debug` runs with `0 debug errors,
  0 debug warnings`; scene draws went from 4597 to 4606 and triangles from 962,321 to 964,812
  (+9 skinned draws, +2,491 triangles); the new frame differs from the pre-fix frame in only 49
  pixels (one small silhouette at a doorway/wall), so the geometry is being submitted but the
  default exterior shot is too far/occluded to judge pose quality. Live lot cut-away ran 191 frames
  cleanly with the same build. A close-up household capture is still needed to confirm poses, hair,
  morphs and eyes visually.
- **Still missing:** skinned primitives do not cast ray sun shadows or appear in AO/reflections
  (ray scene skips them); `drawInstancesToImage` is still `nullopt`.

## 2. Family members missing in the city-view "cloud"

- **Cause:** family pictures / portraits / Sim thumbnails are produced through
  `IRenderer::drawInstancesToImage` (`app/portraits.cpp`, `app/game_sim_pictures.cpp`,
  `app/game_decorations.cpp`). `NativeDxrRenderer::drawInstancesToImage` returns `nullopt` and
  `capabilities().offscreen` is false, so the game has no pictures to show. Not an M6 issue.
- **Status:** open. Fix requires an instances-only off-screen render path (own lights, game alpha,
  skinned meshes) — depends on the skinning work above being verified. Not implemented in this pass.

## 3. City view: ground shows textures from other buildings, popping while zooming/panning

- **Status:** open, reproduction attempted: live scripted neighbourhood captures at 1280×800 with
  AO strength 3 full-size (`artifacts/dxr-m6/cityseq_*`) did not run because the save was in use;
  the earlier clean live captures show no pop. Next: capture a sequence during pan/zoom with the
  user's exact settings and inspect the streaming path (neighbourhood additions use
  `refillPrepared`/`releaseUploaded`/`prepared` pictures, all of which the native renderer currently
  stubs or reports unsupported: `refill=false`, default `releaseUploaded` false,
  `drawInstancesToImage` nullopt). Suspects: stale per-draw texture descriptors or materials across
  streaming scene swaps, or imposter texture indexing during LOD changes. Not fixed yet.

## 4. Home: white background leaking at wall/floor junctions

- **Status:** open. An SDL-vs-DXR A/B from the same exterior cut-away view
  (`artifacts/dxr-t19/bug_wall_dxr.png` vs `bug_wall_sdl.png`) shows large shading differences
  (native ray sun/AO darkening vs SDL) and bright edge slivers, but not yet the interior wall/floor
  seam reported. Needs a closer interior repro; candidates are missing trim/skirt geometry, depth
  precision at touching planes, or discard/wall-mask differences. Not fixed yet.
