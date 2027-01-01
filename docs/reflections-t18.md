# Reflections beyond the screen-space copy (T18) + lean/fast pass

Status: **VERIFIED** first slice. Kept inside the existing single reflection dispatch and its HDR
target — no new passes, buffers or render targets — and paired with three cheap performance fixes.

## Hit shading beyond the colour copy (off-screen or occluded hits)

`dxr_gi.hlsl` `GiHit` now shades an opaque hit that is not the visible surface at its projected
pixel with:

- the material colour `e.rgb` **times its texel** when the cut-out array holds the texture
  (`flags & 1`, i.e. masked/cut-out materials such as foliage and fences — the sampled RGBA is
  reused for both the alpha test and the colour, no extra fetch for untextured hits);
- the sun term **modulated by the frame's sun mask** where the hit projects on screen
  (`facing × SunMaskTexture.Load(px)`, new `t9` table + `GiConstants.sunExtra.x`, root signature
  param 12): an off-screen wall or tree in shadow now shades dark instead of sunlit. Hits outside
  the screen keep `sunSeen = 1`. When ray-traced sun shadows are off, the white stand-in and the
  flag give the old fully-lit fallback;
- the same ambient term as before.

Visible hits still take the frame's rendered colour from the colour copy (the dominant case).

## Mirrors visible in reflections (bounces inside the raygen loop)

- Mirror glass instances are flagged in the ray draw table (bit 16). `GiHit` returns the hit's
  world normal and distance with kind 2 ("mirror surface"); the raygen loop then reflects the ray
  from that normal, offsets the origin, and traces again — up to **3 bounces**, all inside the same
  `for (iter < maxRetrace)` loop (still recursion depth 1, still closest-hit only). A mirror facing
  a mirror now shows the second mirror's reflection and finally the scene/sky.
- Payload grew from 24 to 48 bytes (`colour`, `normalT`, `opaque` = 1 shaded / 2 mirror / 0 through).
- Limit: the mirror instance is in the TLAS only when the ray scene is the opaque list (sun shadows
  off — the default / Classic mode). With `--sun-shadows` (Realistic) the TLAS holds the sun casters,
  from which mirror glass is excluded, so mirrors are still absent from reflections in that mode
  (instance masks would let both sets share the TLAS; not done yet).
- Opaque hits are not re-traced: diffuse multi-bounce / path-traced indirect lighting is M9.

## Lean and fast: cheap wins added now

- **Reflection dispatch early-out.** In the reflection pass the raygen shader checks the G-buffer
  flag first and returns before loading depth, reconstructing the world position or normalising
  anything — non-reflective pixels (most of the 3422×1338 screen at 1440p+) cost one G-buffer load.
  The AO pass is unchanged.
- **Per-slot descriptor cache (`writeSrv`).** The per-draw base/light-map/normal/mask descriptors
  are rewritten only when the texture at that slot actually changes (cleared when the heap grows or a
  scene loads). On a static scene the ~18,000 `CreateShaderResourceView` calls per frame drop to
  zero; camera motion that reorders the blended list rewrites only the slots that changed.
- **Fewer specular rays.** T17's specular reflection now skips alpha-tested cut-out surfaces
  (`extra.w > 0`, e.g. foliage leaves), which were adding a ray per leaf pixel for little visible
  gain; hard glossy surfaces stay ray-reflected.
- **No new passes or targets.** T18 adds one root table (`t9`), 16 bytes of GI constants (256 B
  upload buffer already existed), a flag bit and a 48-byte payload; the dispatch count is unchanged.

### Measured (offscreen `--bench 5`, 1280×800, the test GPU)

| Mode | Now | Before (M6 report) |
| --- | --- | --- |
| Default: reflections + water + specular (T14–T18) | **15.7 ms** avg, 16.4 ms longest | 18–22 ms (M6 reflections only) |
| Sun shadows + reflections + full-size AO | **22.2 ms** avg, 24.1 ms longest | 24–35 ms |
| Sun shadows + reflections + half-size AO | **21.3 ms** avg, 23.5 ms longest | — |

## Verification (`artifacts/dxr-m6/`, `artifacts/dxr-t19/`)

| Run | Result |
| --- | --- |
| Default lot, `--gpu-debug` and plain (`--bench 5` run) | `312727BF7D1290326BF37DD4DD18E9CFB9C4CC50AB268F37F49FD11212FAF98B` both, 0 debug errors/warnings, 0 stderr; 4597 draws, 2 water draws |
| Sun + reflections + full AO, `--gpu-debug` | `B4C6A33CF79CBA1C6CE1793D7312A1266E8A9AA454FE8D0EB7AE2B42F9E0FA0E` (`t18_sun_ao_dbg.png`), 0 debug errors/warnings, 0 stderr |
| Neighborhood F001, `--gpu-debug` | `hood_t18_dbg.png`, `AA1BA755ACBA34CA…`; 2327 draws, terrain yes, reflections + AO, no GPU-validation errors (only the menu path's exit warnings) |
| Neighborhood T18 vs T16 | mean 0.14 / 255, 1,659 pixels > 24 (max 210): reflected trees/objects now carry texture and sun-mask shading in the pond/water-sheet reflections; vs SDL mean 2.62 (unchanged within hood run variance) |

## Limits after T18

- Single diffuse bounce is still not traced; mirror bounces are specular-only (up to 3).
- Textured fallback covers cut-out textures present in the cut-out array; other off-screen/occluded
  hits still use the flat material colour (no general texture array in the ray shader yet).
- Off-screen hits assume the sun reaches them; only on-screen projected hits read the sun mask.
- The water sheet's ponds still differ from SDL's mirrored-render water as noted in
  `neighborhood-t19.md` (brighter ray-traced sky reflection on the imposter-painted ponds).

## T19 follow-up fixes (reflection hardening)

Three defects found in play-testing after T18/T19 were fixed without new passes or targets:

- **Mirror bounces and cut-out retraces budgeted separately (`dxr_gi.hlsl`).** The reflection ray
  loop previously spent one `maxRetrace` (8) budget on both alpha cut-out pass-throughs and mirror
  bounces, so a mirror seen through a few cut-out layers (leaves, lace, masks) could run out of
  steps and fall back to flat ambient/sky. Cut-out pass-throughs now have their own counter (up to
  `maxRetrace` per reflected pixel, falling back to the sky along the ray's current direction when
  exhausted — the same result as before for rays without a mirror bounce) and mirror bounces their
  own (3, then ambient). The outer step bound is 64.
- **Distance-relative visibility test for the colour copy (`dxr_gi.hlsl` `SceneDistance`).** A
  reflected hit takes this frame's rendered colour only when it is the visible surface at its
  pixel. The old test compared raw reversed-Z depth values with a fixed `+0.002`, which is a
  distance-dependent share of the range (several percent at mid distances) and let hits behind
  occluders near depth steps flip between the rendered colour and the flat fallback from frame to
  frame. The hit's distance from the eye is now compared with the depth buffer's at that pixel:
  within `max(0.02, 0.4 %)` directly, or within the distance range of the pixel's 3×3 depth
  neighbourhood (covers slanted surfaces seen at grazing angles, where one pixel spans a long
  stretch of distances). Occluded hits now fall back deterministically.
- **Neighborhood stand-in instances (see `docs/neighborhood-t19.md`, fourth slice).** Lot imposters
  and road quads joined the GI ray scene so neighborhood reflections/AO see the houses and roads.

Verification (`artifacts/dxr-m6/`, `artifacts/dxr-t19/`):

| Run | Result |
| --- | --- |
| Default lot, `--gpu-debug` (twice) | `3DC18A6417DDE5BE…` both (`t19_fix_lot_dbg.png`, `t19_fix_lot_default2.png`); 4597 draws, 2 water draws; 0 debug errors/warnings, 0 stderr. vs T18 `312727BF…`: 3,207 pixels (0.31 %) changed by > 4, 104 (0.01 %) by > 24, max 66 — all on reflective surfaces (pond, pool, windows; `fix_lot_diff.png`) |
| Sun + reflections + full AO, `--gpu-debug` | `C09987929B82185ACE…` (`t19_fix_lot_sun_ao.png`, was `B4C6A33C…`); 0 debug errors/warnings |
| Gate close-ups (yaw 0/90/180/270, target `10.5 24.5 1.0`, dist 7) | `gate_fix_y*.png`; yaw 0 `984B4FBB…`, yaw 180 `CAEA3876…`; vs pre-fix gate close-ups the gate changes ≤ 17/255 on 1.2–1.5 % of the gate area, no visible change (`gate_fix_cmp.png`: fixed y0, old y0, fixed y180, old y180) |
| Neighborhood F001, `--gpu-debug` | `hood_fix_dbg.png` `7EA9EB45…`; lot imposters BLAS 54,043 tris / 3.81 MB, roads BLAS 642 tris / 0.04 MB; no GPU-validation messages; vs SDL same frame mean 2.65/255, >24: 1.98 % (run variance: cars/foliage differ between captures) |
| Lot `--bench 5` (1280×800) | 0 debug errors/warnings (the run reports its whole-run average, not comparable to the per-frame bench table above) |
