# Ray-traced reflections for glossy specular materials (T17)

Status: **VERIFIED** first slice — materials with a specular highlight and no environment cube now
reflect the traced scene through the shared G-buffer / GI ray / composite path, in addition to the
raster specular highlight the scene shader already drew.

## Material data

`VertexUniforms::specular` (rgb the material's specular coefficient, w its power) was already in the
per-draw `Frame` constants for the vertex-shader highlight (filled by `FramePlan` when
`specularHighlights_` and `specPower > 0`). `writeList` copies it into a new `DxrMaterial::specular[4]`
(`DxrMaterial` 384 → 400 bytes; the field sits right after `gi` and is declared in `dxr_scene.frag`,
`dxr_water.frag`, `dxr_water_gbuffer.frag`, `dxr_gbuffer.frag` and `dxr_gbuffer_solid.frag` so every
shader's constant layout stays aligned).

Lot `N001_Lot82` distribution (final upload, 395 materials): 129 specular materials —
49 with power < 8 (matte, avg coefficient 0.33), 63 with power 8–15 (avg 0.47), 15 with power 16–31
(avg 0.33), 2 with power 32–63 (avg 0.40), none above. 61 of the 129 have no environment cube and
are not water/mirror: the **ray-reflected** category (`specular 129 (61 ray-reflected)` in the
classification log).

## Shading rule (both G-buffer shaders)

In `dxr_gbuffer.frag.hlsl` and `dxr_gbuffer_solid.frag.hlsl`:

- mirror (`gi.z`): unchanged — black raster glass, reflection scale 1.
- environment cube (`envCube.w`): unchanged — reflection scale `envCube.rgb`.
- otherwise, a specular material with **power ≥ 8** and a non-zero coefficient becomes reflective:
  `specSmooth = saturate((power − 2) / 22)`, reflection scale
  `specWeight = saturate(specular.rgb * (specSmooth * 0.8))`, normal from the drawn vertex normal
  (flat up for terrain-like surfaces as before). The shared reflection dispatch traces one mirror
  ray per such pixel and `dxr_composite.frag` adds `reflection × specWeight` over the scene.

The scene shader's raster highlight (sun/lamp Phong term) is still drawn; the traced reflection adds
the environment the highlight cannot show (window light, sky, nearby objects on glossy floors, tiles,
counters, appliances, foliage). No roughness blur is applied: weight varies with power, direction
stays the mirror direction.

## Verification (`artifacts/dxr-m6/`)

| Run | Result |
| --- | --- |
| Default lot (`--time 3 --seed 1 --renderer dxr`), with and without `--gpu-debug` | `1C67D4F7CAF97E8B995264BF8ACC6226B4023A2FBCF8EDA970719ED46CEE725C` (`t17_default_dbg.png` / `t17_default.png`, identical); 4597 draws, 2 water draws, `ray-traced reflections`; 0 debug errors, 0 warnings, 0 stderr |
| Sun + reflections + full AO (`--sun-shadows --ambient-occlusion 1.4 --full-size-occlusion --gpu-debug`) | `D069DAD718578D22F1D472DB5EBC3E2BC1D4764F3CD44766B189CF248EABD163` (`t17_sun_ao_dbg.png`); 0 stderr |
| vs T14 default (`AEF4FBCD…`) | mean absolute difference 0.36 / 255; 20,677 pixels (2.0 %) changed by > 4, 5,231 (0.5 %) by > 24, maximum 45 — a restrained sheen, not a second mirror; `t17_ab.png`, `t17_zoom.png` / `t17_zoom2.png` |

Changes concentrate on surfaces whose materials carry power 8–15 highlights: foliage and bushes
(leaves catch the sky), the tower's flat roof (subtle sheen), and indoor glossy furniture / floors
(in the interior part of the frame). The SDL GPU renderer is unaffected (DXR-only code; no SDL run
needed).

## Limits

- No roughness-aware sampling: all reflected pixels shoot the mirror direction; the material's
  power only scales the weight (a glossy floor reflects like a faint mirror rather than a blurred
  one). Roughness/normal mapping from M7 metadata is the natural upgrade.
- No Fresnel or view-angle weighting, and no energy bookkeeping against the raster highlight.
- Reflected hits on foliage and other non-visible or off-screen geometry use the flat fallback
  shading of `dxr_gi.hlsl` (same limits as env-cube and mirror reflections; T18).
- Matte materials (power < 8, 49 in the lot) stay raster-only; materials that already have an
  environment cube keep the env-cube reflection scale (no specular boost on top).
- Cost: rays are only traced for flagged pixels, but the flagged set is large (floors, foliage,
  furniture); the reflection dispatch's per-pixel work grows accordingly (not yet measured
  separately with timestamps — M11).
