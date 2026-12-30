# Ray Visibility Policy (Draft)

Status: `IN PROGRESS` — policy proposal grounded in the source facts below; final rules must be validated with controlled test scenes (M4/M5).

## 1. Why the raster draw list cannot drive the TLAS

`FramePlan::collectDraws` (`frame_plan.hpp:508-509`) emits three vectors that are:

- **camera-frustum culled** at instance-block, mesh, skinned-box and primitive level (`frame_plan.cpp:693-699,708-719`);
- **LOD-selected** by screen-space size (`Lighter` lists via `pixelsPerUnit`, `frame_plan.cpp:663-678,711`);
- **visibility-filtered** by `RendererState::visible_` (`frame_plan.cpp:701`), me/terrain `shownNow` day/night material state (`:742`), hidden-material skips (`:735`);
- **sorted for raster blending** (`:758-774`).

A mirror reflection, an off-screen occluder blocking the sun, or an object outside the view that should still bounce light would be missing. Rays must not be traced against this list.

## 2. Source of truth for ray geometry

`RendererState::instances_`/`materials_` + `visible_` (`shared_state.hpp:156-179`) + `scene::Instance` flags (`scene.hpp:466-601`). The proposed `SceneSnapshot` (per frame, render thread) records for each instance: mesh id + version, world transform, part type, level, cut state, object id, and a **participation mask** across ray types.

## 3. Per-category participation (proposed initial rules)

| Geometry category | Camera rays | Shadow rays (sun/lamps) | Reflection rays | AO rays | Indirect rays | Notes |
| --- | --- | --- | --- | --- | --- | --- |
| Lot objects / furniture (opaque) | yes | yes | yes | yes | later | unless game-hidden (`Instance::hidden`, script-hidden) |
| Floors / walls / roofs / stairs | yes | yes | yes | yes | later | must respect cut state as rendered, see §4 |
| Walls cut away by `WallView::Cutaway` | as rendered | **only if the engine considers them physically present** — open question §4 | as rendered | as rendered | later | avoid light leaking through cutaways vs missing occluders |
| Terrain / painted ground / roads | yes | yes | yes | yes | later | |
| Objects with `Instance::noReflection` | yes | yes | **no** (matches SDL `setNoReflection`) | yes | later | vampires, plumbobs (`scene.hpp:571-572`) |
| Alpha-tested foliage/hair/fences | yes | yes — **alpha-tested**, not opaque-box shadows | yes | optional | later | any-hit with material opacity threshold; documented cost |
| Blended glass / water / mirrors | per material policy | no (do not block sun as opaque) | reflection ray only after general path correct | optional | later | mirrors/water are M6+ |
| Sprites / particles / UI | no | no | no | no | no | 2D overlays only |
| Imposters (lot/neighbourhood) | as rendered (raster texture) | no | no | no | no | billboards, not scene geometry |
| Objects hidden by game logic (`hidden`, `kHiddenMaterial`, `Shown::ByDay/AtNight` mismatches) | no | no | no | no | no | distinguish "hidden by the game" from "not in camera frustum" |
| Censor-covered regions | presented only | n/a | n/a | n/a | n/a | renderer overlay |

Rules are keyed by `scene::Instance::part`, `scene::Material::AlphaMode`, and the instance flags; they must be computed from engine state, not inferred from the raster plan.

## 4. Open questions requiring controlled tests

1. **Cutaway walls:** the engine decides cut state before the renderer (`src/scene/view.hpp:15`, `view.cpp`). Should a cut-away segment of wall still block a shadow ray? Physically the wall exists; visually the camera sees through it. Options: (a) trace against the same cut geometry the camera sees (consistent with raster, possible sun leaks visible in cutaway views), (b) trace against the full wall set (physically correct, shadows appear where user sees "through" a wall). Decide with the M5 test scenes and document; default to (a) for visual consistency with the reference until proven otherwise.
2. Double-sided walls/faces: `GpuPrimitive` boxes and winding; ray hits are two-sided by default in DXR unless masked. Decide per-material culling masks.
3. Mirrors (`GpuPrimitive::mirror`, `glassJoint`) and flat water: analytic plane reflection vs ray hit — defer to M6.
4. Objects marked `shadowFacts`/`noShadow`/`wallShadows` are raster shadow-control flags; they should **not** automatically suppress ray-traced shadow casting unless the user-facing option says so.
5. What `RendererState::visible_` hides in edit modes (Buy/Build hover, catalog props) — decide whether hidden instances stay in the TLAS with a mask.

## 5. Test scenes needed

Furnished room with an off-screen occluder; room with windows and exterior; cutaway vs walls-up views; night lot with multiple lamps; alpha-tested foliage; mirror/water room. To be specified in `docs/test-scenes.md` and captured with BOTH renderers.
