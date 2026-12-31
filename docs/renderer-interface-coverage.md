# IRenderer Interface Coverage Matrix

Source: `src/render/irenderer.hpp` @ `1b67a931c3cab7180922a30505b5bc3db409cb8b` (497 lines).
Regenerate with: parse every `virtual` declaration in that header; re-run whenever upstream changes (prompt §20.1).

## Summary

| Metric | Count |
| --- | --- |
| `virtual` declarations in `irenderer.hpp` (incl. 5 `= default` dtors and nested helper bases) | 106 |
| Pure virtual (`= 0`) | 69 |
| Default implementation (inline body) | 32 |
| `= default` destructor | 5 |
| Native DXR backend methods implemented | **69/69** pure methods present in `NativeDxrRenderer` (M5.7: in-game raster with textured materials, sky, terrain and UI sprites — see below) |

**Key finding for capability semantics:** in this checkout the engine reads only six `Capabilities` fields outside the renderer implementations: `keptFrames` (`app/game_graphics.cpp:145`), `projectedShadows` (`app/game_graphics.cpp:300-301`, `app/lot_view.hpp:580`, `src/render/frame_plan.cpp:687`), `threadedPrepare` (`app/game_lot_load.cpp:548`, `app/game_snow.cpp:87`, `app/game_surroundings.cpp:1000`, `app/imposter_baker.cpp:80,221`), `blockTextures` (`app/game_surroundings.cpp:1012`), `refill` (`app/game_surroundings.cpp:1380`), `mostSmoothEdgeSamples` (`app/menu.cpp:282`). The other eight fields (`bumpMapping`, `floorWallNormalMapping`, `waterReflection`, `terrainLayers`, `gpuSkinning`, `anisotropic`, `offscreen`, `maxTextureSize`) are set by the renderers themselves (see `src/render/gl/gl_renderer.cpp:89-95`) and are **not** consulted by app code — the renderer is expected to honour the corresponding setting itself ("A renderer given a setting it lacks leaves it alone", `irenderer.hpp:41`). A false capability never removes the obligation to implement a pure method.

## M5.5 native backend status (in-game shell)

`NativeDxrRenderer` (`src/render/dxr/native_dxr_renderer.hpp/.cpp`) exists and is selectable with `--renderer dxr` (built with `NEOTS2_DXR`, Windows + SDL 3). Every pure method is present: 27 declared as native overrides, 46 inherited from `RendererState` (they only update the CPU mirror), 28 default bodies relied on, 5 default destructors. What has a GPU effect today is device/swapchain setup plus the deterministic diagnostic pattern (`draw`, `drawToFile`, `drawViewToImage`, `benchmark`); nothing of the scene, UI, shadows or effects is drawn natively and nothing is ray traced in-game yet. Evidence and per-run results: `docs/native-backend-m55.md`.

- **Declared on `NativeDxrRenderer`** (28): `addMaterials`, `addMeshes`, `backend`, `benchmark`, `capabilities`, `device`, `deviceLost`, `draw`, `drawInstancesToImage`, `drawToFile`, `drawViewToImage`, `prepare`, `releaseSome`, `replaceMeshes`, `setAmbientOcclusion` (M6), `setImagePixels`, `setImages`, `setLightMapFade`, `setLightMapFadeFrom`, `setNeighborhoodSky`, `setSkybox`, `setSprites`, `setSurroundings`, `setTerrainLightMap`, `setWaitForScreen`, `swap`, `upload`, `uploaded`.
- **Inherited from `RendererState`** (46): `changeMaterials`, `posedInView`, `replaceLightSets`, `setBumpMapping`, `setCensorBoxes`, `setClearColor`, `setDetailedTrees`, `setEyes`, `setFloorAndWallNormalMapping`, `setHighlight`, `setImposterAlpha`, `setImposterLight`, `setImpostersLeftOut`, `setImpostersShown`, `setInstance`, `setJoints`, `setLights`, `setLotTime`, `setMaterialDetailBumps`, `setMaterials`, `setMorphWeights`, `setNeighborGrounds`, `setNoReflection`, `setObjectLighting`, `setObjectShadow`, `setPlace`, `setReflections`, `setRefusedLook`, `setSeaReflections`, `setShadowOptions`, `setShadows`, `setShapeColor`, `setSnowCursor`, `setSnowShimmer`, `setSoftSkinLight`, `setSpecularHighlights`, `setSpriteScale`, `setStreetShadow`, `setSunCasters`, `setTerrainTiles`, `setTileHighlight`, `setTime`, `setWaterReflections`, `show`, `showParticles`, `showSprites`.
- **Default bodies relied on** (27): `addImposters`, `addPrepared`, `drawInset`, `drawKept`, `dropHeldView`, `dropInset`, `holdView`, `imagesUploaded`, `leaveOutPrepared`, `makePreparedLevels`, `prepareAddition`, `prepareImposterTextures`, `refillPrepared`, `releasePictureTargets`, `releaseUploaded`, `screenRefreshRate`, `setAmbientOcclusionHalfSize`, `setFilmEffects`, `setHeldView`, `setKeepFrames`, `setSeaLight`, `setSmoothEdges`, `setTerrainGround`, `showAgain`, `startPreparedImages`, `takePreparedImages`, `updateMeshVertices`.

## M5.6 native raster status

`NativeDxrRenderer` now implements the scene bridge for real (`docs/native-raster-m56.md`): `packMesh` of every `scene.meshes` entry into one native vertex/index buffer pair, `RendererState::copyScene`/`swapScene` for the CPU mirror, `ResourceQuery` (real `meshes()`, everything else false), `FrameView::make` + `FramePlan::collectDraws` + `uniformsFor` driving native draws of the `opaque` and `layers` lists with a reversed-Z depth buffer and a texture-less flat shader. Still open: `hasImage` stays false (no textures), no sky/terrain/water pass, `blended` list skipped, `skinReady` false (skinned parts skipped), `drawInstancesToImage` nullopt, sprites/particles/effects/AO/censor not drawn. `addMeshes`/`replaceMeshes` re-pack the whole mesh set (they do not append incrementally).

## M5.7 native raster status (textures, sky, terrain, UI sprites)

`NativeDxrRenderer` now uploads the scene's images as RGBA8 textures (single level, DXT decoded on the CPU), draws the opaque and layered lists with a port of the game's material shader (base texture, alpha cutoff cut-outs, alpha replicate, light maps, unlit, vertex light plus the per-pixel normal-mapped lights, specular, emissive), draws the sky and the painted terrain with the game's own compiled `sky`/`terrain` shaders and the UI sprite quads with the game's `ui` shader, and takes the lot's skybox from `scene.skybox` at upload (as the SDL renderer does). `hasImage` is true for uploaded images; `hasFadeFrom` and `skinReady` remain false (`hasEnvCube` became true for uploadable cubes in M6; wall masks were ported in the M5.8 follow-up). Still open: `blended` list and water (`pondWater`/`poolSurface`/`skirtSea` skipped), environment cube images, ground bounce/caustics/cel/snow/skin light/light-map fade, dynamic `setImages`/`setImagePixels`, `drawInstancesToImage`, particles/film/censor/inset, and neighborhood roads/lot imposters. Evidence and A/B numbers: `docs/native-raster-m57.md` (shadows: `docs/native-sun-shadows-m58.md`; reflections/AO: `docs/native-reflections-ao-m6.md`).

## M5.8 native sun shadows status

`NativeDxrRenderer` reports `Capabilities::sunShadows = true`: when the app calls `setShadows` (now gated on `projectedShadows || sunShadows`) with `Shadows::sunLight` present — the `--sun-shadows` / Sun Shadows at Realistic lighting state — the scene's sun casters get per-primitive BLASes cached in the scene state, a per-frame TLAS is built from the caster draws, a depth pre-pass with alpha-test discard runs, and the DXR 1.0 pass `dxr_sun.hlsl` traces a sun visibility ray per pixel with a stackless cut-out retrace, writing a screen-sized mask that `dxr_scene.frag` applies like `sunSeen` in `scene.frag`. Still open: soft sun-disc samples, live menu path verification, terrain/neighbourhood receivers, lamp and projected Sim/object shadows, BLAS-build/TLAS cost reductions. Evidence: `docs/native-sun-shadows-m58.md`.

## M6 native reflections and AO status

`NativeDxrRenderer` adds ray-traced reflections and ambient occlusion (`docs/native-reflections-ao-m6.md`). Every 3D scene frame now runs a shared geometry pre-pass (depth + two `RGBA16_FLOAT` G-buffer targets: world normal and reflection flag, then the reflection colour scale; solid materials skip the texture reads via `dxr_gbuffer_solid.frag`), a TLAS over the frame's ray instances (sun casters when sun shadows are on, otherwise the opaque list's draws), and the DXR 1.0 library `dxr_gi.hlsl`: one mirror ray per reflective pixel (env-cube materials and mirror glass; stackless cut-out retrace, sky-cube miss) and, when `setAmbientOcclusion(strength) > 0` (now a real override, used by `--ambient-occlusion` and the game's Ambient Occlusion option), 8 cosine-weighted hemisphere rays per pixel in a 1-unit radius that pass through cut-out texels and wall-mask holes. GI runs as two dispatches: AO before the scene (skipped when AO is off) and reflections after it; the reflection pass copies the rendered frame, takes the hit's colour from that copy when the projected hit is the visible surface at its pixel (flat material-colour shading otherwise), and `dxr_composite.frag` adds the reflection additively scaled by the surface's reflection scale (the material's `envCube.rgb`, or 1 for mirrors, which `dxr_scene.frag` draws black). `dxr_scene.frag` multiplies the diffuse light by `visibility^strength` (floor 0.05). `hasEnvCube` is now true for uploadable cubes (six equal square faces) so the frame plan turns the per-draw env-cube flag and colour on; the cube image itself is still not uploaded. The `blended` list is drawn since the T15 slice (six blend kinds matching SDL: alpha blend, Add, Sum, Brighten, depth-writing alpha; drawn after layers and before the reflection pass), with water (`pondWater`/`poolSurface`/`skirtSea`) still skipped; terrain is not a ray receiver and skinning stays off. Evidence: `docs/native-reflections-ao-m6.md` (§8: screen-space hit colours, mirrors, AO through cut-outs; §9: half-size AO; §10: blended list).

## Threading / ownership requirements (from the contract comments)

- `prepare(scene)` may run on a worker thread when `capabilities().threadedPrepare` is true and must then upload on that thread (`irenderer.hpp:120-122`; the SDL renderer shares its single device under `geometryLock_`, `renderer.hpp:799-803`; app uses `std::async`).
- `prepareAddition`, `prepareImposterTextures` likewise (`irenderer.hpp:258-268,349-354`).
- Everything else is called from the game/drawing thread.
- `Prepared`, `Addition`, `Pictures`, `ImposterTextures` are opaque renderer-owned handles; `Prepared`/`Addition` are only handed back to the renderer that made them (`irenderer.hpp:98-114`).

## Table

Columns: header line | declaration | pure/default | renderer-typed call sites found in `app/` + `src/` (regex on lines mentioning `renderer`; excludes `src/render/renderer*`, `src/render/gl/`, `shared_state.*`; an upper bound used to rank effort) | capability guard(s) | native backend status | unsupported behaviour / test — the native-implementation column was filled in by the M5.5 shell pass (`docs/native-backend-m55.md`) and updated through M5.7 (`docs/native-raster-m57.md`); the last column stays open until the DXR passes land.

| Line | Declaration | Kind | Call-site density | Capability guard | Native implementation | Unsupported behaviour / test |
| --- | --- | --- | --- | --- | --- | --- |
<!-- rows generated from irenderer.hpp; regenerate after upstream changes -->
| 78 | `~IRenderer() = default` | default-decl | 0 in 0 files; — | — | — (default dtor) | — |
| 87 | `~PreparedBase() = default` | default-decl | 0 in 0 files; — | — | — (default dtor) | — |
| 90 | `void releaseSome(std::size_t textures) = 0` | pure | 0 in 0 files; — | — | Implemented (M5.5): empty shell | — |
| 116 | `Capabilities capabilities() const = 0` | pure | 12 in 7 files; `app/game_graphics.cpp`:3, `app/game_surroundings.cpp`:3 | read by app (see above) | Implemented (M5.8): honest caps; `sunShadows` true (ray-traced sun shadows consume `setShadows`), `projectedShadows` false (no Sim/object projected shadow pictures), normal-map bump on floors/walls, reflections, skinning, kept frames, block textures off. M6 adds no capability flag: ray-traced reflections run whenever a 3D frame draws, AO when `setAmbientOcclusion > 0` | — |
| 122 | `Prepared prepare(const scene::Scene& scene) const = 0` | pure | 4 in 4 files; `app/game_lot_dialogs.cpp`:1, `app/game_lot_load.cpp`:1 | `threadedPrepare` | Implemented (M5.7): packs scene meshes, images, skybox and terrain; mirrors state | — |
| 124 | `void upload(Prepared prepared) = 0` | pure | 3 in 2 files; `app/game_neighborhood.cpp`:2, `app/main.cpp`:1 | — | Implemented (M5.7): swaps scene; uploads buffers, image textures, terrain resources and the sky cube | — |
| 126 | `Prepared swap(Prepared prepared) = 0` | pure | 2 in 1 files; `app/game_lot_load.cpp`:2 | — | Implemented (M5.7): swaps scene and native resources both ways | — |
| 129 | `bool uploaded() = 0` | pure | 4 in 2 files; `app/menu.cpp`:3, `app/game_create_sim.cpp`:1 | — | Implemented (M5.5): true | — |
| 132 | `void show(std::vector<std::uint8_t> visible) = 0` | pure | 54 in 26 files; `app/game_sim_pictures.cpp`:11, `app/portraits.cpp`:5 | — | Inherited `RendererState` (CPU mirror only) | — |
| 133 | `bool posedInView(std::size_t instance, const Camera& camera, unsigned width, unsigned height) const = 0` | pure | 1 in 1 files; `app/sims_in_view.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 136 | `void setSprites(const std::vector<std::pair<int, const scene::Image*>>& images) = 0` | pure | 1 in 1 files; `app/menu.cpp`:1 | — | Implemented (M5.7): uploads UI pictures by texture index (RGBA8, one level) | — |
| 138 | `void setClearColor(float r, float g, float b) = 0` | pure | 2 in 2 files; `app/game_neighborhood.cpp`:1, `app/menu.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 141 | `void showSprites(std::vector<Sprite>& sprites, bool scene = true) = 0` | pure | 1 in 1 files; `app/menu.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 144 | `void showParticles(std::vector<scene::ParticleVertex>& vertices, std::vector<ParticleBatch>& batches) = 0` | pure | 3 in 1 files; `app/game_effects.cpp`:3 | — | Inherited `RendererState` (CPU mirror only; particles not drawn natively) | — |
| 147 | `void setSpriteScale(float scale) = 0` | pure | 1 in 1 files; `app/menu.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 151 | `bool draw(const Camera& camera) = 0` | pure | 2 in 2 files; `app/main.cpp`:1, `app/menu.cpp`:1 | — | Implemented (M5.7): sky, opaque, terrain, layered and sprite passes to the swapchain (or pattern) | — |
| 154 | `bool deviceLost() const` | default-body | 2 in 2 files; `app/main.cpp`:1, `app/menu.cpp`:1 | — | Implemented (M5.5): 30-failed-frame latch | — |
| 157 | `bool drawToFile(const Camera& camera, unsigned width, unsigned height, const std::filesystem::path& path) = 0` | pure | 3 in 2 files; `app/menu.cpp`:2, `app/main.cpp`:1 | `offscreen` | Implemented (M5.7): the same passes off-screen + PNG | — |
| 159 | `std::optional<scene::Image> drawViewToImage(const Camera& camera, unsigned width, unsigned height) = 0` | pure | 3 in 1 files; `app/game_snapshot.cpp`:3 | `offscreen` | Implemented (M5.7): the same passes off-screen image | — |
| 166 | `std::optional<scene::Image> drawInstancesToImage(const Camera& camera, unsigned width, unsigned height, std…` | pure | 8 in 4 files; `app/portraits.cpp`:5, `app/game_decorations.cpp`:1 | `offscreen` | No-op: returns nullopt (M5.8+) | — |
| 182 | `bool makePreparedLevels(Prepared& scene, std::size_t textures)` | default-body | 1 in 1 files; `app/imposter_baker.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 189 | `void releasePictureTargets()` | default-body | 1 in 1 files; `app/game_surroundings.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 193 | `~PicturesBase() = default` | default-decl | 0 in 0 files; — | — | — (default dtor) | — |
| 199 | `Pictures startPreparedImages(Prepared& scene, const std::vector<PreparedShot>& shots)` | default-body | 1 in 1 files; `app/imposter_baker.cpp`:1 | `offscreen`? | Default body relied on (see native-backend-m55.md §3) | — |
| 206 | `std::optional<std::vector<scene::Image>> takePreparedImages(PicturesBase& pictures)` | default-body | 1 in 1 files; `app/imposter_baker.cpp`:1 | `offscreen`? | Default body relied on (see native-backend-m55.md §3) | — |
| 212 | `std::string backend() const = 0` | pure | 0 in 0 files; — | — | Implemented (M5.5): "direct3d12" | — |
| 214 | `std::string device() const = 0` | pure | 2 in 2 files; `app/main.cpp`:1, `app/menu.cpp`:1 | — | Implemented (M5.5): adapter/driver + native marker | — |
| 217 | `void benchmark(const Camera& camera, unsigned width, unsigned height, int frames) = 0` | pure | 1 in 1 files; `app/main.cpp`:1 | — | Implemented (M5.7): off-screen timing of the full passes | — |
| 221 | `void setJoints(std::size_t instance, const std::vector<scene::Transform>& joints) = 0` | pure | 7 in 3 files; `app/portraits.cpp`:5, `app/game_sim_pictures.cpp`:1 | `gpuSkinning` (contract-level) | Inherited `RendererState` (CPU mirror only) | — |
| 224 | `void setMorphWeights(std::size_t instance, const std::vector<float>& weights) = 0` | pure | 7 in 3 files; `app/portraits.cpp`:5, `app/game_sim_pictures.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 227 | `void setEyes(std::size_t instance, const std::array<float, 4>& eyes) = 0` | pure | 6 in 2 files; `app/portraits.cpp`:5, `app/lot_view.hpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 229 | `void setPlace(std::size_t instance, const scene::Transform& transform) = 0` | pure | 13 in 8 files; `app/game_decorations.cpp`:3, `app/game_effects.cpp`:2 | — | Inherited `RendererState` (CPU mirror only) | — |
| 232 | `void setMaterials(std::size_t instance, std::vector<int> materials) = 0` | pure | 3 in 3 files; `app/game_recolour_window.cpp`:1, `app/main.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 235 | `void addMaterials(const scene::Scene& scene) = 0` | pure | 38 in 17 files; `app/game_effects.cpp`:6, `app/game_recolour_window.cpp`:4 | — | Implemented (M5.7): mirrors materials and light sets | — |
| 236 | `void changeMaterials(const scene::Scene& scene, const std::vector<int>& indexes) = 0` | pure | 2 in 1 files; `app/game_recolour_window.cpp`:2 | — | Inherited `RendererState` (CPU mirror only) | — |
| 238 | `void addMeshes(const scene::Scene& scene) = 0` | pure | 24 in 16 files; `app/game_sim_pictures.cpp`:4, `app/family_picture_save.cpp`:3 | — | Implemented (M5.7): re-packs and uploads grown mesh list, images, terrain, skybox | — |
| 241 | `std::size_t imagesUploaded() const` | default-body | 1 in 1 files; `app/menu.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 244 | `void replaceMeshes(const scene::Scene& scene, const std::vector<std::size_t>& indexes) = 0` | pure | 10 in 8 files; `app/game_move_lot.cpp`:2, `app/game_walls.cpp`:2 | — | Implemented (M5.7): re-packs and uploads mesh list, images, terrain, skybox | — |
| 247 | `void updateMeshVertices(const scene::Scene& scene, std::size_t mesh, const std::vector<std::pair<std::uint3…` | default-body | 6 in 5 files; `app/game_walls.cpp`:2, `app/game_create_sim_face_sliders.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 255 | `~AdditionBase() = default` | default-decl | 0 in 0 files; — | — | — (default dtor) | — |
| 263 | `Addition prepareAddition(const scene::Scene& add, const std::vector<int>& shared, bool removable) const` | default-body | 0 in 0 files; — | `threadedPrepare` | Default body relied on (see native-backend-m55.md §3) | — |
| 271 | `void leaveOutPrepared(Addition& addition, const std::vector<std::size_t>& positions) const` | default-body | 1 in 1 files; `app/game_surroundings.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 278 | `void addPrepared(const scene::Scene& scene, Addition addition)` | default-body | 2 in 2 files; `app/game_snow.cpp`:1, `app/game_surroundings.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 285 | `bool releaseUploaded(const std::vector<std::size_t>& meshes, const std::vector<int>& images, const std::vec…` | default-body | 2 in 2 files; `app/game_surroundings.cpp`:1, `app/menu.cpp`:1 | `refill` | Default body relied on (see native-backend-m55.md §3) | — |
| 294 | `bool refillPrepared(Addition addition, std::size_t firstMesh, std::size_t firstMaterial, const std::vector<…` | default-body | 1 in 1 files; `app/game_surroundings.cpp`:1 | `refill` | Default body relied on (see native-backend-m55.md §3) | — |
| 305 | `void setInstance(const scene::Scene& scene, std::size_t index) = 0` | pure | 43 in 15 files; `app/game_snow.cpp`:10, `app/game_sim_pictures.cpp`:9 | — | Inherited `RendererState` (CPU mirror only) | — |
| 307 | `void setLights(const scene::Scene& scene, std::size_t index) = 0` | pure | 4 in 3 files; `app/main.cpp`:2, `app/lot_daylight.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 310 | `void replaceLightSets(const scene::Scene& scene) = 0` | pure | 1 in 1 files; `app/lot_daylight.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 314 | `void setImages(const scene::Scene& scene, const std::vector<int>& indexes, bool fade = false, bool levels =…` | pure | 9 in 6 files; `app/game_recolour_window.cpp`:3, `app/game_surroundings.cpp`:2 | `refill`/`keptFrames` no; fade path | No-op: images are taken from the scene at pack/upload time; live replacement and fade not uploaded | — |
| 318 | `void setImagePixels(int index, const scene::Image& image) = 0` | pure | 1 in 1 files; `app/tv_stations.cpp`:1 | — | No-op: dynamic pixels not uploaded | — |
| 320 | `void setLightMapFade(float fade) = 0` | pure | 3 in 1 files; `app/lot_daylight.cpp`:3 | — | No-op: light-map cross-fade not implemented (current map only) | — |
| 322 | `void setLightMapFadeFrom(const std::map<int, scene::Image>& images) = 0` | pure | 1 in 1 files; `app/lot_daylight.cpp`:1 | — | No-op: cross-fade from-image not uploaded | — |
| 325 | `void setSkybox(const std::vector<scene::Image>& faces) = 0` | pure | 1 in 1 files; `app/lot_daylight.cpp`:1 | — | Implemented (M5.7): uploads/replaces the lot sky cube (6 faces, RGBA8, one level) | — |
| 328 | `void setTerrainLightMap(const scene::Image& lightMap) = 0` | pure | 1 in 1 files; `app/menu.cpp`:1 | — | No-op: terrain light map taken from the scene at upload | — |
| 332 | `void setTerrainGround(const scene::PaintedTerrain&)` | default-body | 1 in 1 files; `app/game_move_lot.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 335 | `void setSeaLight(float)` | default-body | 1 in 1 files; `app/menu.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 339 | `void setNeighborhoodSky(const std::vector<scene::Image>& faces) = 0` | pure | 2 in 2 files; `app/game_lot_load.cpp`:1, `app/menu.cpp`:1 | — | Implemented (M5.7): replaces the sky cube (same path as `setSkybox`) | — |
| 342 | `void setSurroundings(const scene::Scene& scene) = 0` | pure | 1 in 1 files; `app/game_surroundings.cpp`:1 | — | No-op: surroundings are scene meshes/terrain already uploaded | — |
| 346 | `~ImposterTexturesBase() = default` | default-decl | 0 in 0 files; — | — | — (default dtor) | — |
| 351 | `ImposterTextures prepareImposterTextures(const scene::SharedImages& images) const` | default-body | 1 in 1 files; `app/imposter_baker.cpp`:1 | `threadedPrepare` | Default body relied on (see native-backend-m55.md §3) | — |
| 359 | `void addImposters(const scene::Scene& scene, ImposterTextures ahead = {})` | default-body | 4 in 3 files; `app/game_place_lot.cpp`:2, `app/game_move_lot.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 365 | `void setImposterLight(const std::array<float, 3>& light) = 0` | pure | 7 in 4 files; `app/game_lot_load.cpp`:2, `app/game_neighborhood.cpp`:2 | — | Inherited `RendererState` (CPU mirror only) | — |
| 368 | `void setImpostersShown(bool shown) = 0` | pure | 2 in 2 files; `app/game_lot_load.cpp`:1, `app/game_surroundings.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 373 | `void setImposterAlpha(std::uint32_t lot, float alpha) = 0` | pure | 3 in 1 files; `app/game_surroundings.cpp`:3 | — | Inherited `RendererState` (CPU mirror only) | — |
| 376 | `void setImpostersLeftOut(std::set<std::uint32_t> lots) = 0` | pure | 6 in 4 files; `app/game_neighborhood.cpp`:3, `app/game_lot_load.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 378 | `void setObjectLighting(std::optional<scene::ObjectLighting> lighting) = 0` | pure | 4 in 3 files; `app/lot_daylight.cpp`:2, `app/game_lot_load.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 382 | `void setTime(float seconds) = 0` | pure | 5 in 3 files; `app/menu.cpp`:3, `app/game_create_sim.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 385 | `void setLotTime(double seconds) = 0` | pure | 2 in 2 files; `app/menu.cpp`:1, `app/lot_view.hpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 388 | `void setShadowOptions(const scene::objectshadow::Options& options) = 0` | pure | 1 in 1 files; `app/game_graphics.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 390 | `void setReflections(bool on) = 0` | pure | 2 in 1 files; `app/game_graphics.cpp`:2 | — | Inherited `RendererState` (CPU mirror only) | — |
| 392 | `void setWaterReflections(bool on) = 0` | pure | 2 in 1 files; `app/game_graphics.cpp`:2 | — | Inherited `RendererState` (CPU mirror only) | — |
| 395 | `void setSmoothEdges(int samples)` | default-body | 3 in 3 files; `app/game_graphics.cpp`:1, `app/main.cpp`:1 | `mostSmoothEdgeSamples` | Default body relied on (see native-backend-m55.md §3) | — |
| 398 | `void setNeighborGrounds(const std::vector<std::array<float, 4>>& lots)` | default-body | 2 in 2 files; `app/game_lot_load.cpp`:1, `app/game_surroundings.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 401 | `void setAmbientOcclusion(float strength)` | default-body | 3 in 3 files; `app/game_graphics.cpp`:1, `app/main.cpp`:1 | — | Implemented (M6): stores the strength; `> 0` turns on the ray-traced AO pass and the scene shader multiplies the diffuse light by `visibility^strength` (floor 0.05); 0 (the default) leaves AO off | No denoise yet (grain at high strength; deferred to M8 temporal reconstruction/denoise), 8 rays per pixel |
| 404 | `void setAmbientOcclusionHalfSize(bool half)` | default-body | 3 in 3 files; `app/game_graphics.cpp`:1, `app/main.cpp`:1 | — | Implemented (M6 follow-up): AO traced at `ceil(w/2)×ceil(h/2)` and bilinearly upsampled when on; full size otherwise; GI targets remade when the option changes | — |
| 406 | `void setFilmEffects(const std::optional<FilmEffects>& effects)` | default-body | 1 in 1 files; `app/menu.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 409 | `bool holdView(const Camera& camera)` | default-body | 2 in 2 files; `app/game_cutscene.cpp`:1, `app/game_hood_flight.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 411 | `void setHeldView(float strength)` | default-body | 4 in 2 files; `app/game_cutscene.cpp`:2, `app/game_hood_flight.cpp`:2 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 412 | `void dropHeldView()` | default-body | 2 in 2 files; `app/game_cutscene.cpp`:1, `app/game_hood_flight.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 415 | `bool drawInset(const Camera& camera, unsigned width, unsigned height)` | default-body | 1 in 1 files; `app/game_picture.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 421 | `void dropInset()` | default-body | 1 in 1 files; `app/game_picture.cpp`:1 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 426 | `void setTerrainTiles(float tiles)` | default-body | 2 in 2 files; `app/game_graphics.cpp`:1, `app/menu.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 429 | `void setDetailedTrees(bool on)` | default-body | 2 in 2 files; `app/game_graphics.cpp`:1, `app/menu.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 431 | `void setSeaReflections(bool on) = 0` | pure | 1 in 1 files; `app/game_effects.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 434 | `void setSpecularHighlights(bool on) = 0` | pure | 1 in 1 files; `app/game_graphics.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 437 | `void setWaitForScreen(bool on) = 0` | pure | 1 in 1 files; `app/game_graphics.cpp`:1 | — | Implemented (M5.5): Present sync interval/tearing | — |
| 439 | `double screenRefreshRate() const` | default-body | 2 in 1 files; `app/game_graphics.cpp`:2 | — | Default body relied on (see native-backend-m55.md §3) | — |
| 441 | `void setKeepFrames(bool on)` | default-body | 3 in 1 files; `app/game_graphics.cpp`:3 | `keptFrames` | Default body relied on (see native-backend-m55.md §3) | — |
| 444 | `bool showAgain()` | default-body | 2 in 1 files; `app/game_graphics.cpp`:2 | `keptFrames` | Default body relied on (see native-backend-m55.md §3) | — |
| 447 | `bool drawKept(const Camera& camera)` | default-body | 1 in 1 files; `app/menu.cpp`:1 | `keptFrames` | Default body relied on (see native-backend-m55.md §3) | — |
| 451 | `void setBumpMapping(bool on) = 0` | pure | 3 in 3 files; `app/game_graphics.cpp`:1, `app/main.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 454 | `void setMaterialDetailBumps(bool on) = 0` | pure | 1 in 1 files; `app/game_graphics.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 457 | `void setFloorAndWallNormalMapping(bool on) = 0` | pure | 3 in 3 files; `app/game_graphics.cpp`:1, `app/main.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 460 | `void setSoftSkinLight(bool on) = 0` | pure | 1 in 1 files; `app/game_graphics.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 463 | `void setSnowShimmer(bool on) = 0` | pure | 1 in 1 files; `app/game_graphics.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 466 | `void setSnowCursor(std::optional<std::array<float, 3>> ground) = 0` | pure | 1 in 1 files; `app/game_snow.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 469 | `void setSunCasters(std::vector<std::uint8_t> casters) = 0` | pure | 2 in 2 files; `app/main.cpp`:1, `app/menu.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 473 | `void setStreetShadow(int image, const std::array<std::array<float, 4>, 2>& rows) = 0` | pure | 2 in 1 files; `app/game_lot_load.cpp`:2 | — | Inherited `RendererState` (CPU mirror only) | — |
| 476 | `void setShadows(Shadows shadows) = 0` | pure | 1 in 1 files; `app/lot_view.hpp`:1 | `projectedShadows` or `sunShadows` (M5.8; via `setShadowOptions`/shadows data) | Inherited `RendererState`; the app sends it when `projectedShadows || sunShadows`: `toSun`/`sunLight`/`sunCasters` drive the ray-traced sun shadow pass; Sim/object shadow lists it carries are not drawn natively | — |
| 478 | `void setHighlight(std::uint32_t object, float ambient) = 0` | pure | 2 in 2 files; `app/game_lot_load.cpp`:1, `app/menu.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 481 | `void setCensorBoxes(std::vector<scene::CensorBox> boxes) = 0` | pure | 1 in 1 files; `app/lot_view.hpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 483 | `void setTileHighlight(std::optional<TileHighlight> highlight) = 0` | pure | 2 in 2 files; `app/game_lot_load.cpp`:1, `app/menu.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 486 | `void setShapeColor(std::size_t instance, std::optional<std::array<float, 4>> color) = 0` | pure | 13 in 6 files; `app/game_decorations.cpp`:4, `app/game_surroundings.cpp`:3 | — | Inherited `RendererState` (CPU mirror only) | — |
| 489 | `void setRefusedLook(std::size_t instance, bool on) = 0` | pure | 4 in 3 files; `app/game_recolour_window.cpp`:2, `app/game_walls.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 492 | `void setNoReflection(std::size_t instance, bool on) = 0` | pure | 1 in 1 files; `app/menu.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
| 494 | `void setObjectShadow(std::size_t instance, scene::objectshadow::Kind shadow) = 0` | pure | 2 in 2 files; `app/main.cpp`:1, `app/menu.cpp`:1 | — | Inherited `RendererState` (CPU mirror only) | — |
