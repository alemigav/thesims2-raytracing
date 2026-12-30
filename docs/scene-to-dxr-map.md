# Scene-to-DXR Map (initial)

Status: `IN PROGRESS` — top-level mapping verified at `1b67a931`; per-primitive/per-material detailed tracing is planned for the Milestone 3 pass. Nothing in this document is a substitute for reading the exact checkout being built.

## 1. Where the data lives

| Layer | Type | Location | Nature |
| --- | --- | --- | --- |
| Authoritative scene | `scene::Scene` | `src/scene/scene.hpp:1026-1154` | CPU vectors: `images`, `materials`, `meshes`, `instances`, `walls`, `skybox`, `envCubes`, `lightSets`, `lightMaps`, `actors`, `objectActors`, `placedObjects`, `terrain` (`PaintedTerrain`), lot callbacks |
| Mesh description | `scene::Mesh` / `scene::Primitive` | `scene.hpp:393`, `:327` | Source vertices/indices, skin joints, morphs; material index per primitive; LOD "lighter" lists |
| Material | `scene::Material` | `scene.hpp:133` | `AlphaMode {Opaque, Mask, Blend, Layer, Add, Sum, Brighten}` (:73), texture refs, colour, `TextureUse`, `Shown {Always, ByDay, AtNight}` (:203-213), lightmap / mirror / water flags |
| Instance | `scene::Instance` | `scene.hpp:466-601` | `mesh`, `transform`, `part` (Object/Floor/Roof/Wall/WallHub/Skirt/Grid/UpperGrid/ActiveGrid, :410), `level`, `hidden`, cut state, light map ids, `lightSet`, `snow`, `shapeColor`, `refusedLook`, `noReflection`, imposter links, `detailMesh`, `shadow*`, seasonal model |
| Renderer-neutral GPU layout | `MeshPack` (`GpuMesh`, `GpuPrimitive`, `MeshData`) | `src/render/mesh_pack.hpp:46-144` | 17 floats/vertex, 32-bit indices, skin stream (4 joints/4 weights + morph vertex id + eye UVs), morph deltas; SDL-specific two-stream layout is separate (`gpuStreams`, :115-121) |
| CPU state mirror inside renderer | `RendererState` | `src/render/shared_state.hpp:20`, fields :127-239 | `materials_`, `instances_`, `instanceMaterials_`, `visible_`, joint/morph/eye arrays, option flags, shadows, instance blocks, skin boxes |
| Per-frame selection | `FramePlan::collectDraws` → `opaque/layers/blended` `std::vector<Draw>` | `frame_plan.hpp:494-509`; call `renderer_draw.cpp:665` | Camera-culled, LOD-selected, sorted. **Not** a complete ray-geometry set |
| Camera / frame inputs | `render::Camera`, `FrameView` | `types.hpp:20-34`, `frame_plan.hpp:411-421` | z-up game coordinates; up = (0,0,1) |
| Shadows / lights | `Shadows`, `ShadowCaster`, `scene::ObjectLighting`, `scene::Light`, `scene::ShadowLamp`, `LightMaps` | `types.hpp:57-88`; `scene.hpp:908-993` | Projected-shadow casters and lamps for raster shadows |
| Cutaway / visibility | `WallView {Up, Cutaway, Down}` in `src/scene/view.hpp:15` / `view.cpp`; `Instance::cut/loweredEnds/walls/halfWall` | scene layer, upstream of renderer | Renderer sees only the resulting instances plus `visible_` |

Data flow each frame (SDL renderer): app sets `IRenderer` state → `RendererState` mutates → `draw(camera)` → `FramePlan::collectDraws` → per-pass draws. Updates arrive incrementally through `IRenderer` (see `docs/renderer-interface-coverage.md`).

## 2. Category mapping (verified vs open)

| Category | Where | CPU data available? | Update frequency | DXR handling (planned) | Scope |
| --- | --- | --- | --- | --- | --- |
| Static lot/neighbourhood meshes (furniture, roads, walls, floors, roofs) | `Scene::meshes/instances` → `MeshPack` | Yes, full triangles in `MeshData` (float vertices + u32 indices) | per lot / per upload | BLAS per `GpuMesh` (cached by mesh index + mesh version); TLAS instance per `scene::Instance` with world transform | M3–M4 |
| Instanced/repeated geometry | multiple `Instance` with same `mesh`; `RepeatedDraw` for raster batching (`frame_plan.hpp:488-492`) | Yes | static | one BLAS, many TLAS instances | M4 |
| Terrain, painted ground, roads | `Scene::terrain` (`PaintedTerrain`, `scene.hpp:665`), `terrain_mesh.*` | Yes (built into meshes by scene code) | per lot/season | BLAS + TLAS; vertex paint/lightmaps as material data | M4+ |
| Skinned/animated Sims (and articulated objects) | `scene::Actor` (`scene.hpp:779`), `Skinned` (`:831`), `jointData_` (`shared_state.hpp:183-188`), `skinned.vert.hlsl` | **Pose only on GPU today** — joints 3×4 matrices + morph weights uploaded as storage buffer (`renderer_scene.cpp:914-945`) | per frame | Requires CPU or compute materialisation of posed vertices → BLAS refit/rebuild per animated instance, or a two-level scheme. Explicitly **not** rigid TLAS transform | M10 |
| Rigid moving objects / transforms | `Instance::transform`, `IRenderer::setPlace` (`renderer.cpp`/`shared_state.cpp`) | Yes | per frame/event | TLAS instance transform update only; BLAS static | M10 |
| Doors/windows/stairs | `Instance::objectType` 8-12, child parts, cut variants | Yes | event | static BLAS + TLAS; visibility per state | M10 |
| Water / pools / sea / ponds | dedicated materials + mesh primitives (`skirtSea`, `poolWater`, pond water) | Yes | reflective/animated | Analytic planes + ray queries; defer until general path works | M6 |
| Mirrors / glass | `GpuPrimitive::mirror/plane/glassJoint`, material `mirror` | Yes (plane data in `GpuPrimitive`) | per frame for moving glass | Replace raster mirror pass with reflection rays once primary hits are trustworthy | M6 |
| Alpha-tested (leaves, hair, fences, foliage; snow) | `AlphaMode::Mask`, `scene::Primitive::eyeUvs`, `Instance::snow` | Texture + UV yes | static/animated | Any-hit alpha test in hit group; explicit opacity policy needed | M5–M7 |
| Blended/translucent | `AlphaMode::{Blend, Layer, Add, Sum, Brighten}` | Yes | per frame sort | Deferred: ray-traced transparency is not in the early milestones; raster fallback or later pass | M6 |
| Sky / skybox / environment cubes | `Scene::skybox`, `envCubes` | Yes (`Image` faces) | lot/time of day | Environment texture for miss shader; not geometry | M5+ |
| Lights (directional/sun, object lights, lamps, neighbourhood) | `scene::ObjectLighting/Light`, `Shadows::toSun`, `sunLight`, `setShadowOptions` | Yes (CPU structs) | per frame/day-night | Explicit light list for shadow/visibility rays; keep original lighting as reference | M5 |
| Particles | `ParticleVertex`, `ParticleBatch` (`types.hpp:49-55`), `showParticles` | Yes (CPU billboard quads) | per frame | Keep 2D overlay raster; not ray-traced | M2/M3 raster |
| UI / text / sprites | `Sprite`, `setSprites`, `showSprites`, `setSpriteScale` | Yes (textured quads) | per frame | Raster overlay pass on native D3D12 | M2/M3 |
| Cutscene / held view / film effects | `holdView/setHeldView`, `setFilmEffects`, `renderer_film.cpp` | Yes (captured textures + parameters) | event/per frame | Raster post/capture passes | M2/M3 |
| Inset second view | `drawInset`, `kInsetTexture` | — | per frame when used | Second render target rendered via same DXR frame path | M2/M3 |
| Neighbourhood imposters / lot imposters | `ImposterPart` (`scene.hpp:736`), `setSurroundings`, `startPreparedImages`, `prepareImposterTextures` | Prepared CPU images + GPU textures | per lot/neighbourhood | Keep as textured raster imposters initially; prepared-scene pictures need an off-screen path | M3+ |
| Lot skirt / snow cover / seasonal models | `Instance::{snow, neighborSnow, skirt*, seasonal}`, `SeasonalModel` | Yes | per lot/season | static BLAS per swapped mesh, TLAS update | M10 |
| Neighbourhood water reflections | `setWaterReflections`, `setSeaReflections`, `setNeighborhoodSky` | Yes | per frame | ray-traced reflection surface | M6 |

## 3. Concrete gaps / questions to resolve in the Milestone 3 pass

1. Exact vertex/index memory layout produced by `packMesh` for each primitive type (seam splitting, duplicate vertices, index width) and whether `MeshData::vertices` can be handed to `D3D12_RAYTRACING_GEOMETRY_DESC` as a strided buffer without a copy.
2. Winding/orientation conventions in game coordinates (z-up, x/y ground) vs DXR's right-handed triangle orientation and row-major/column-major matrix convention used by `frame_plan.hpp` (`Mat4`). Must be proven by rendering a known mesh (M3), not assumed.
3. Where `RendererState::instances_` can change during a frame (thread safety): the app may call `setInstance`/`show` between frames; worker-thread `prepare()` only touches `gpu_` and the upload path (see `docs/upstream-audit.md` §5). A ray-visibility snapshot must be taken on the render thread.
4. How `scene::Mesh` primitives map to `GpuMesh` (visibility of hidden/material-overridden primitives via `scene::kHiddenMaterial`) — reuse `FramePlan::meshShown` semantics or read directly.
5. Whether particles, sprites and film passes can reuse the existing HLSL or need native variants (see decision §6).
6. Legacy Collection specifics for pack-relative texture/material data (baseline run will reveal).
