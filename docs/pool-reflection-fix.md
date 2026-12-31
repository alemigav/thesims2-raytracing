# Pool reflection red-tint fix (T20-r1, play-test look bug)

Symptom (reported in live play): a red/mauve tint over the lot's pool in wavy patterns, strongest
along the far edge; the same traced reflections on ponds/sea looked correct.

Cause: in `dxr_water_gbuffer.frag.hlsl` the pool mode (mode 2) wrote its reflection weight as a
scalar into the red channel only:

```
o.reflect = float4(alpha * (1 - murk), 0.0, 0.0, 0.0);   // was: rgb = (w, 0, 0)
```

The G-buffer's second target holds the reflection's colour scale `rgb`; `dxr_composite.frag` adds
`reflection × scale`. With green and blue zero, only the red channel of the ray-traced pool
reflection was added on top of the cyan water — the water normals and ripples set the weight, so
the red-only reflection read as wavy red/mauve bands. It was not a tint or energy-balance issue
(the earlier hypothesis) but a channel-packing bug; ponds (mode 1), the water sheet (mode 3) and
the pool-style sea (mode 4) already wrote three-channel weights and were unaffected.

Fix: `o.reflect = float4(reflectWeight, reflectWeight, reflectWeight, 0.0)` with
`reflectWeight = alpha * (1 − murk)` — the same formula the pool always intended, now in all three
channels.

Verification (`artifacts/dxr-m6/`, `artifacts/dxr-t19/`):

| Run | Result |
| --- | --- |
| Lot `N001_Lot82` default, `--renderer dxr --gpu-debug` | `83C04A288982D317…` (`t20_r1_default_dbg.png`, was `3DC18A64…`); 0 debug errors/warnings; changes only where the pool water reflects |
| Pool close-up, same camera as the earlier SDL reference (`lotcam.ps1 -Yaw 0 -Pitch 28 -Dist 8 -Target "39.5 25.5 0.4"`) | `pool_fix_y0.png`; pool-basin mean colour (52, 123, 144) vs SDL (42, 127, 154) — was (52, 88, 109) before (`pool_fix_cmp.png`: fixed DXR / SDL / old DXR); whole-frame diff to SDL 8.96/255 (other differences are the pond-view/lighting residuals); `--gpu-debug` clean |
| Other water modes | untouched (mode 1/3/4 code unchanged); neighbourhood, pool-style sea, pond hashes follow from the same build |

Note: this changes the lot default baseline hash from `3DC18A64…` to `83C04A28…`; the previous
value is recorded in `docs/m5-m6-closeout.md` / `docs/device-hang-t19.md` as the pre-fix baseline.
