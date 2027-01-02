// M6 native D3D12: ray-traced ambient occlusion and reflections (lib_6_3).
// Dispatched twice per frame:
//  - before the scene draws (params.z > 0.5, extra.y == 0): ambient occlusion. One ray generator
//    per pixel reads the frame's depth and the geometry pre-pass's G-buffer (world normal), casts
//    params.x cosine-weighted hemisphere rays within params.y world units, and writes
//    AoOut[pixel] = fraction of rays that saw the sky (1 = open). Any closest hit blocks except a
//    transparent cut-out texel or wall-mask hole, which the ray passes through (stackless retrace,
//    closest-hit only: no any-hit shaders anywhere).
//  - after the scene draws (extra.y > 0.5, params.z == 0): reflections. One mirror ray per
//    reflective pixel (the G-buffer's flag; everything else leaves at once without loading depth).
//    Transparent cut-out texels and wall-mask holes are retraced past; a mirror glass (flag bit 16)
//    reflects the ray again from its own normal, up to three bounces inside the same loop (no
//    recursion, payload only); an opaque hit takes its colour from the frame's rendered colour copy
//    when it is the visible surface at its projected pixel, otherwise it is shaded here: material
//    colour times its texture when the cut-out array holds it, times the sun (facing, and the frame's
//    sun mask where the hit projects on screen) and the ambient light; a miss samples the sky cube.
//    Writes ReflOut[pixel] = rgb radiance (the composite pass scales it by the surface's reflection
//    scale: the material's env-cube colour, 1 for a mirror, or the specular weight).
//
// Vertex stream: MeshPack's 17 floats per vertex (see dxr_sun.hlsl).
// Draw table per ray instance (10 float4 rows, written by the renderer):
//   a = (firstVertex, firstIndex, uvTile.x, uvTile.y)
//   b = (uvTile.z, uvTile.w, alphaRef, material colour alpha; alphaRef and alpha carry the T20 PBR opacity/cutoff overrides)
//   c = (cut-out slice + 1, wall-mask slice + 1, flags, hair flag)
//       flags: 1 texture, 2 wall mask, 4 mask mirrored, 8 terrain grid, 16 mirror glass,
//              32 lot imposters' mesh and 64 road quads (T19: raster-only passes as opaque stand-in
//              instances of the GI scene; their vertices are not MeshPack's and nothing is fetched)
//   T19: the ray generator gives cut-out pass-throughs and mirror bounces separate budgets, and
//   decides whether a reflected hit is the visible surface at its pixel by comparing camera distances
//   (relative tolerance) rather than raw reversed-Z depth values.
//   d = (turn u, turn v, 0, 0)
//   e = (material colour rgb, 0)
//   f = (T20 PBR albedo multiplier rgb, metallic)
//   g = (T20 emission coefficient rgb, roughness)
//   h = (base texture image index, normal texture image index, mask image index, alpha mode)
//   i = (transmission hook, emission scale, effective alpha cutoff, IOR)
//   j = (first deformed skinned vertex slot, -1: static)

RaytracingAccelerationStructure SceneBVH : register(t0, space0);
StructuredBuffer<float> Vertices : register(t1, space0);
StructuredBuffer<uint> Indices : register(t2, space0);
Texture2D<float> DepthTexture : register(t3, space0);
Texture2DArray<float4> CutoutTextures : register(t4, space0);
// M8-D: the scene's image textures (base maps and normal maps), one SRV per scene image, indexed by
// the shared material record's image indices (rows h). The root signature binds 4096 descriptors.
Texture2D<float4> GiTextures[] : register(t12, space0);
StructuredBuffer<float4> Draws : register(t5, space0);
StructuredBuffer<float> SkinnedVertices : register(t11, space0);  // M8-B: interleaved deformed pos+normal (6 floats per vertex)
Texture2D<float4> GbufferTexture : register(t6, space0);  // xyz: world normal, w: 1 when reflective
TextureCube<float4> SkyCube : register(t7, space0);
Texture2D<float4> ColourTexture : register(t8, space0);   // the frame's rendered colour copy (reflection pass)
Texture2D<float> SunMaskTexture : register(t9, space0);   // the frame's sun visibility (white when sun rays are off)
RWTexture2D<unorm float> AoOut : register(u0, space0);
RWTexture2D<float4> ReflOut : register(u1, space0);
Texture2D<float4> AoHistory : register(t10, space0);       // P0.2: previous frame's accumulated AO (r visibility, gb octahedral normal, a camera distance)
RWTexture2D<float4> AoHistoryOut : register(u2, space0);   // P0.2: this frame's accumulated AO history (same layout)
SamplerState linearWrap : register(s0);   // linear, wrap (cut-out textures, sky cube)
SamplerState linearClamp : register(s1);  // linear, clamp (wall masks)

cbuffer Gi : register(b1, space0) {
    row_major float4x4 inverseViewProjection;  // clip space back to the world
    row_major float4x4 viewProjection;         // world to clip space (projects a reflection hit to its pixel)
    float4 eye;           // xyz: the camera's position
    float4 sunDirection;  // xyz: unit vector toward the lighting state's sun, w: reflection origin bias
    float4 sunColor;      // rgb: the sun's light on a hit surface
    float4 ambient;       // rgb: the ambient light on a hit surface
    float4 params;        // x: AO rays, y: AO radius, z: 1 when AO is computed, w: most cut-out retraces
    float4 extra;         // x: 1 when the sky cube is bound, y: 1 when reflections are computed, z: the AO pass's downscale (1 or 2)
    float4 screen;        // xy: the full target's size in pixels
    float4 sunExtra;      // x: 1 when the frame's sun mask holds ray-traced sun visibility
    row_major float4x4 prevViewProjection;  // P0.2: previous AO frame's view-projection (reprojection into its history)
    float4 history;       // P0.2: x 1 when the previous AO history is valid, y weight of the new sample (1 = no history), z AO frame index (rotates the sample pattern)
};

struct GiPayload {
    float4 colour;   // rgb: the shaded colour of the last opaque hit
    float4 normalT;  // xyz: a mirror hit's world normal; w: hit distance t, 0 on a miss
    uint opaque;     // 1 shaded opaque hit, 2 mirror surface (bounce), 0 miss or cut-out pass-through
};

// T19: distance from the camera to the visible surface at a pixel of the frame's depth buffer, 0 when
// the pixel is background.
float SceneDistance(int2 px) {
    px = clamp(px, int2(0, 0), int2(screen.xy) - 1);
    const float d = DepthTexture.Load(int3(px, 0));
    if (d <= 0.0) {
        return 0.0;
    }
    const float2 c = float2(((float)px.x + 0.5) / screen.x * 2.0 - 1.0, 1.0 - ((float)px.y + 0.5) / screen.y * 2.0);
    const float4 w = mul(inverseViewProjection, float4(c, d, 1.0));
    return length(w.xyz / w.w - eye.xyz);
}

// P0.3 receivers: the world position the frame's depth buffer holds at a pixel (eye when background).
float3 WorldAtPixel(int2 px, out bool valid) {
    px = clamp(px, int2(0, 0), int2(screen.xy) - 1);
    const float d = DepthTexture.Load(int3(px, 0));
    valid = d > 0.0;
    if (!valid) {
        return eye.xyz;
    }
    const float2 c = float2(((float)px.x + 0.5) / screen.x * 2.0 - 1.0, 1.0 - ((float)px.y + 0.5) / screen.y * 2.0);
    const float4 w = mul(inverseViewProjection, float4(c, d, 1.0));
    return w.xyz / w.w;
}

[shader("raygeneration")]
void RayGen() {
    const uint2 id = DispatchRaysIndex().xy;
    const bool aoPass = params.z > 0.5;
    const bool reflPass = extra.y > 0.5;
    // The AO pass may run at a fraction of the frame's size (the game's "AO Quality: Half Size"):
    // extra.z is its downscale (1 or 2), screen.xy the full target's size; each AO pixel then stands
    // for the top-left full-resolution texel of its block (the same mapping dxr_ao_blur uses).
    const uint aoScale = aoPass ? max(1u, (uint)(extra.z + 0.5)) : 1u;
    const uint2 fullDims = uint2(screen.xy);
    const uint2 full = aoPass ? min(id * aoScale, fullDims - 1u) : id;
    if (aoPass) {
        AoOut[id] = 1.0;
        // Invalid history marker: camera distance -1 never matches a real surface, so pixels without
        // ambient visibility (background, normal-less raster-only passes) reject the next frame too.
        AoHistoryOut[id] = float4(1.0, 0.0, 0.0, -1.0);
    }
    if (reflPass) {
        ReflOut[id] = float4(0.0, 0.0, 0.0, 1.0);
        // Cheap exit: a pixel the G-buffer did not mark reflective never loads depth or traces.
        if (GbufferTexture.Load(int3(id, 0)).w < 0.5) {
            return;
        }
    }
    const float depth = DepthTexture.Load(int3(full, 0));
    if (depth <= 0.0) {
        return;  // the background: open and nothing to reflect
    }
    const float nx = ((float)full.x + 0.5) / screen.x * 2.0 - 1.0;
    const float ny = 1.0 - ((float)full.y + 0.5) / screen.y * 2.0;
    const float4 world = mul(inverseViewProjection, float4(nx, ny, depth, 1.0));
    const float3 pos = world.xyz / world.w;
    const float4 gb = GbufferTexture.Load(int3(full, 0));
    const int maxRetrace = max(1, (int)params.w);

    if (params.z > 0.5) {
        // P0.3 receivers: pixels without a G-buffer normal (the raster-only terrain and roads that
        // were drawn into the depth pre-pass) derive their normal from the depth buffer's world
        // positions; the former NaN guard still applies to pixels where no surface normal can be
        // reconstructed (background, silhouettes with too few valid neighbours).
        float3 n;
        const bool depthNormal = dot(gb.xyz, gb.xyz) <= 1e-12;
        if (!depthNormal) {
            n = normalize(gb.xyz);
        } else {
            bool vR = false, vL = false, vU = false, vD = false;
            const float3 pR = WorldAtPixel(full + int2(1, 0), vR);
            const float3 pL = WorldAtPixel(full - int2(1, 0), vL);
            const float3 pU = WorldAtPixel(full + int2(0, 1), vU);
            const float3 pD = WorldAtPixel(full - int2(0, 1), vD);
            float3 tx = float3(0.0, 0.0, 0.0), ty = float3(0.0, 0.0, 0.0);
            if (vR && vL && length(pR - pL) < 4.0) {
                tx = pR - pL;
            } else if (vR && length(pR - pos) < 2.0) {
                tx = pR - pos;
            } else if (vL && length(pos - pL) < 2.0) {
                tx = pos - pL;
            }
            if (vU && vD && length(pU - pD) < 4.0) {
                ty = pU - pD;
            } else if (vU && length(pU - pos) < 2.0) {
                ty = pU - pos;
            } else if (vD && length(pos - pD) < 2.0) {
                ty = pos - pD;
            }
            const float3 cn = cross(ty, tx);
            if (dot(tx, tx) < 1e-10 || dot(ty, ty) < 1e-10 || dot(cn, cn) < 1e-12) {
                return;  // AoOut was set to 1.0 above; no surface orientation here
            }
            n = normalize(cn);
        }
        // The drawn normal, turned toward the camera, so the hemisphere stays on the visible side of
        // the surface whatever its winding or stored normal direction.
        if (dot(n, eye.xyz - pos) < 0.0) {
            n = -n;
        }
        if (depthNormal) {
            // P0.3 clamp: depth-derived normals come from finite differences, so a height break or a
            // road edge can tilt the normal almost sideways and turn the hemisphere into the ground
            // (hard dark wedges at AO strength). Terrain and roads are ground-like surfaces: reject
            // any reconstructed normal that is not clearly upward-facing (up to a ~53 degree slope)
            // instead of shading it; AO stays 1 there and the history sentinel is written.
            if (n.z < 0.6) {
                return;
            }
        }
        const uint sampleCount = max(1u, (uint)params.x);
        const float3 refAxis = abs(n.z) < 0.99 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
        const float3 t1 = normalize(cross(n, refAxis));
        const float3 t2 = cross(n, t1);
        // Interleaved gradient noise turns the sample pattern per pixel, so the error reads as fine
        // grain rather than as bands of the ray pattern. P0.2: the AO frame index shifts the pattern
        // every frame by the golden ratio, so temporal accumulation integrates successive distinct
        // 8-ray patterns (about 40 samples after convergence) instead of one static screen-fixed one.
        const float rnd = frac(52.9829189 * frac(dot(float2(id), float2(0.06711056, 0.00583715))) + history.z * 0.61803398875);
        const float3 origin = pos + n * 0.01;
        uint open = 0u;
        for (uint k = 0u; k < sampleCount; ++k) {
            const float u = ((float)k + rnd) / (float)sampleCount;
            const float r = sqrt(u);
            const float phi = 6.2831853 * frac(rnd + (float)k * 0.61803398875);
            const float cosTheta = sqrt(1.0 - u);
            const float3 dir = normalize(t1 * (cos(phi) * r) + t2 * (sin(phi) * r) + n * cosTheta);
            float tMin = 1e-3;
            bool blocked = false;
            for (int iter = 0; iter < maxRetrace; ++iter) {
                RayDesc ray;
                ray.Origin = origin;
                ray.Direction = dir;
                ray.TMin = tMin;
                ray.TMax = params.y;
                GiPayload p = { float4(0.0, 0.0, 0.0, 0.0), float4(0.0, 0.0, 0.0, 0.0), 0u };
                // M8-A feature mask: AO rays trace instances with the AO bit (0x01).
                TraceRay(SceneBVH, RAY_FLAG_NONE, 0x01, 0, 0, 0, ray, p);
                if (p.normalT.w <= 0.0) {
                    break;  // nothing more along this sample
                }
                if (p.opaque != 0u) {
                    blocked = true;
                    break;
                }
                tMin = p.normalT.w + 1e-3;  // a cut-out texel or a wall-mask hole: keep going past it
            }
            if (!blocked) {
                ++open;
            }
        }
        const float aoNow = (float)open / (float)sampleCount;
        AoOut[id] = aoNow;
        // P0.2: temporal accumulation. Reproject this pixel's world position into the previous AO
        // frame; accept its history only when it lies on screen, the camera distance stored with it
        // agrees with this surface (disocclusion / camera-cut rejection) and the stored oriented
        // normal agrees with this pixel's (a surface that turned, or different geometry in front,
        // rejects instead of leaving its AO behind). A still or slowly moving camera converges to
        // smooth full-resolution AO; anything rejected uses the raw value.
        const float camDist = length(pos - eye.xyz);
        // Octahedral normal encoding into [0, 1]^2 (history g, b; 16-bit floats keep it within ~0.1 degree).
        const float invL1 = 1.0 / (abs(n.x) + abs(n.y) + abs(n.z));
        const float3 o = n * invL1;
        const float2 octEnc = (o.z >= 0.0 ? o.xy : (1.0 - abs(o.yx)) * float2(o.x >= 0.0 ? 1.0 : -1.0, o.y >= 0.0 ? 1.0 : -1.0)) * 0.5 + 0.5;
        float accumulated = aoNow;
        if (history.x > 0.5) {
            const float4 pc = mul(prevViewProjection, float4(pos, 1.0));
            if (pc.w > 1e-4) {
                const float2 puv = float2(pc.x / pc.w * 0.5 + 0.5, 1.0 - (pc.y / pc.w * 0.5 + 0.5));
                if (puv.x > 0.0 && puv.x < 1.0 && puv.y > 0.0 && puv.y < 1.0) {
                    const float4 hst = AoHistory.SampleLevel(linearClamp, puv, 0);
                    const float tol = max(0.05, camDist * 0.02);
                    const float2 e = hst.gb * 2.0 - 1.0;
                    float3 pn = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
                    if (pn.z < 0.0) {
                        pn.xy = (1.0 - abs(pn.yx)) * float2(pn.x >= 0.0 ? 1.0 : -1.0, pn.y >= 0.0 ? 1.0 : -1.0);
                    }
                    // 0.99 is a ~8 degree tolerance: generous enough for reprojected/bilinear normals on
                    // curved or grazing surfaces, tight enough to reject turned or different geometry.
                    if (abs(hst.a - camDist) <= tol && dot(normalize(pn), n) >= 0.99) {
                        accumulated = lerp(hst.r, aoNow, saturate(history.y));
                    }
                }
            }
        }
        AoHistoryOut[id] = float4(accumulated, octEnc.x, octEnc.y, camDist);
    }

    if (reflPass && gb.w > 0.5) {
        // The drawn normal, turned toward the camera: the mirror ray stays on the visible side.
        float3 n = normalize(gb.xyz);
        if (dot(n, eye.xyz - pos) < 0.0) {
            n = -n;
        }
        const float3 v = normalize(eye.xyz - pos);
        float3 dir = normalize(reflect(-v, n));
        float3 origin = pos + n * sunDirection.w;
        const float3 sky = extra.x > 0.5 ? SkyCube.SampleLevel(linearWrap, dir, 0).rgb : ambient.rgb;
        float3 colour = sky;
        float tMin = 1e-3;
        // T19: separate budgets. Cut-out pass-throughs (leaves, lace, mask holes) get up to maxRetrace
        // per reflected ray and mirror bounces are counted on their own, so a mirror seen through a
        // few cut-out layers does not eat the bounce budget (or the other way round). Running out of
        // cut-out passes falls back to the sky along the ray's current direction.
        int cutPasses = 0;
        int bounces = 0;
        for (int step = 0; step < 64; ++step) {
            RayDesc ray;
            ray.Origin = origin;
            ray.Direction = dir;
            ray.TMin = tMin;
            ray.TMax = 10000.0;
            GiPayload p = { float4(0.0, 0.0, 0.0, 0.0), float4(0.0, 0.0, 0.0, 0.0), 0u };
            // M8-A feature mask: reflection rays trace instances with the reflection bit (0x02).
            TraceRay(SceneBVH, RAY_FLAG_NONE, 0x02, 0, 0, 0, ray, p);
            if (p.normalT.w <= 0.0) {
                colour = extra.x > 0.5 ? SkyCube.SampleLevel(linearWrap, dir, 0).rgb : ambient.rgb;
                break;
            }
            if (p.opaque == 0u) {
                // A cut-out texel or a wall-mask hole: keep going past it.
                if (++cutPasses >= maxRetrace) {
                    colour = extra.x > 0.5 ? SkyCube.SampleLevel(linearWrap, dir, 0).rgb : ambient.rgb;
                    break;
                }
                tMin = p.normalT.w + 2e-3;
                continue;
            }
            if (p.opaque == 2u) {
                // A mirror glass: reflect again from its world normal, in this same loop.
                if (++bounces > 3) {
                    colour = ambient.rgb;
                    break;
                }
                const float3 hitPos = origin + dir * p.normalT.w;
                float3 mirrorN = normalize(p.normalT.xyz);
                // T20 audit fix: the vertex normal may face along the incoming ray; orient it toward
                // the incoming side first so reflect() and the origin offset stay on the side the
                // ray arrived from (otherwise the bounced ray starts behind the glass).
                if (dot(dir, mirrorN) > 0.0) {
                    mirrorN = -mirrorN;
                }
                dir = normalize(reflect(dir, mirrorN));
                origin = hitPos + mirrorN * sunDirection.w;
                tMin = 1e-3;
                continue;
            }
            // The hit's colour from the frame just rendered, when the hit is the visible surface at
            // its pixel (projected into the view and checked against the depth buffer).
            bool seen = false;
            const float hitT = p.normalT.w;
            const float3 hitPos = origin + dir * hitT;
            const float4 clip = mul(viewProjection, float4(hitPos, 1.0));
            if (clip.w > 1e-4) {
                const float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 1.0 - (clip.y / clip.w * 0.5 + 0.5));
                if (uv.x >= 0.0 && uv.x < 1.0 && uv.y >= 0.0 && uv.y < 1.0) {
                    const int2 px = int2(uv * screen.xy);
                    const float centre = SceneDistance(px);
                    if (centre > 0.0) {
                        // T19: the hit is the visible surface when its distance from the eye matches
                        // the depth buffer at that pixel: within a small margin directly, or else
                        // within the distance range of the pixel's 3x3 neighbourhood (a slanted surface
                        // seen at a grazing angle spans a long stretch of distances inside one pixel).
                        // The old test compared raw reversed-Z depth values with a fixed 0.002, a
                        // distance-dependent share of the range, so near depth steps pixels flipped
                        // between the rendered colour and the flat fallback.
                        const float hitDist = length(hitPos - eye.xyz);
                        const float slack = max(0.02, centre * 0.004);
                        bool visible = abs(hitDist - centre) <= slack;
                        if (!visible) {
                            float lo = centre, hi = centre;
                            [unroll] for (int k = 0; k < 4; ++k) {
                                const int2 o = int2(k == 0 ? 1 : (k == 1 ? -1 : 0), k == 2 ? 1 : (k == 3 ? -1 : 0));
                                const float dn = SceneDistance(px + o);
                                if (dn > 0.0) {
                                    lo = min(lo, dn);
                                    hi = max(hi, dn);
                                }
                            }
                            visible = hitDist >= lo - slack && hitDist <= hi + slack;
                        }
                        if (visible) {
                            colour = ColourTexture.Load(int3(px, 0)).rgb;
                            seen = true;
                        }
                    }
                }
            }
            if (!seen) {
                colour = p.colour.rgb;
            }
            break;
        }
        ReflOut[id] = float4(colour, 1.0);
    }
}

[shader("miss")]
void Miss(inout GiPayload p) {
    p.normalT = float4(0.0, 0.0, 0.0, 0.0);
    p.opaque = 0u;
    p.colour = float4(0.0, 0.0, 0.0, 0.0);
}

[shader("closesthit")]
void GiHit(inout GiPayload p, in BuiltInTriangleIntersectionAttributes attr) {
    const uint inst = InstanceID();
    const float4 a = Draws[inst * 10 + 0];
    const float4 b = Draws[inst * 10 + 1];
    const float4 c = Draws[inst * 10 + 2];
    const float4 d = Draws[inst * 10 + 3];
    const float4 e = Draws[inst * 10 + 4];
    const float4 f = Draws[inst * 10 + 5];  // T20: PBR albedo multiplier rgb, metallic
    const float4 g = Draws[inst * 10 + 6];  // T20: emission coefficient rgb, roughness
    // M8-A: rows h/i carry the shared MaterialGpu record (not read yet; reserved for M8-D ray-hit evaluation).
    const float4 h = Draws[inst * 10 + 7];
    const float4 i = Draws[inst * 10 + 8];
    const float4 jrow = Draws[inst * 10 + 9];  // M8-B: first deformed skinned vertex slot (-1: static)
    const uint flags = (uint)c.z;
    if ((flags & 8u) != 0u) {
        // T16: the terrain grid (its vertices are the terrain pass's layout, not MeshPack's): always
        // opaque, an up normal, and its ground colour from row e for the flat fallback.
        p.normalT = float4(0.0, 0.0, 1.0, RayTCurrent());
        p.opaque = 1u;
        const float facing = abs(dot(float3(0.0, 0.0, 1.0), normalize(sunDirection.xyz)));
        p.colour = float4(e.rgb * (ambient.rgb + sunColor.rgb * facing), 1.0);
        return;
    }
    if ((flags & (32u | 64u)) != 0u) {
        // T19: the neighborhood's raster-only passes as opaque stand-in hits â€” the lot imposters' mesh
        // (32) and the road quads (64). A hit that is the visible surface at its pixel takes this
        // frame's rendered colour through the screen-space copy in the ray generator, so only
        // off-screen or occluded hits reach this flat fallback: the row's colour (a wall tone for the
        // imposters, asphalt grey for the roads) in the ambient light plus a mid sun term.
        if (params.z > 0.5) {
            // T20 fix: reflection rays see the stand-ins, AO rays pass through them. Imposters are
            // alpha-masked cards (their transparent parts are holes in the raster pass, not solid
            // boxes) and roads lie on ground the terrain already blocks; treating them as solid for
            // AO turned real trees and fences in front of them into flickering near-black patches.
            p.normalT = float4(0.0, 0.0, 0.0, RayTCurrent());
            p.opaque = 0u;
            p.colour = float4(0.0, 0.0, 0.0, 0.0);
            return;
        }
        p.normalT = float4(0.0, 0.0, 1.0, RayTCurrent());
        p.opaque = 1u;
        p.colour = float4(e.rgb * (ambient.rgb + sunColor.rgb * 0.6), 1.0);
        return;
    }
    const uint tri = PrimitiveIndex();
    const uint base = (uint)a.y + tri * 3;
    const uint i0 = (uint)a.x + Indices[base + 0];
    const uint i1 = (uint)a.x + Indices[base + 1];
    const uint i2 = (uint)a.x + Indices[base + 2];
    const float2 uv0 = float2(Vertices[i0 * 17 + 6], Vertices[i0 * 17 + 7]);
    const float2 uv1 = float2(Vertices[i1 * 17 + 6], Vertices[i1 * 17 + 7]);
    const float2 uv2 = float2(Vertices[i2 * 17 + 6], Vertices[i2 * 17 + 7]);
    const float alpha0 = Vertices[i0 * 17 + 8];
    const float alpha1 = Vertices[i1 * 17 + 8];
    const float alpha2 = Vertices[i2 * 17 + 8];
    const float w0 = 1.0 - attr.barycentrics.x - attr.barycentrics.y;
    const float w1 = attr.barycentrics.x;
    const float w2 = attr.barycentrics.y;
    const float2 uvIn = uv0 * w0 + uv1 * w1 + uv2 * w2;
    const float alphaIn = alpha0 * w0 + alpha1 * w1 + alpha2 * w2;
    // As sun_caster.frag.hlsl: the texture coordinates times the tile, turned, plus the offset.
    const float2 uv = uvIn * a.zw + uvIn.yx * d.xy + b.xy;
    bool opaque = true;
    const int maskSlice = (int)(c.y + 0.5) - 1;
    if ((flags & 2u) != 0u && maskSlice >= 0) {
        const float2 maskUv = float2((flags & 4u) != 0u ? 1.0 - uv.x : uv.x, uv.y);
        opaque = CutoutTextures.SampleLevel(linearClamp, float3(maskUv, (float)maskSlice), 0).a >= 0.5;
    }
    const float least = b.z;  // the least alpha drawn: Material::alphaReference for masked materials
    const int slice = (int)(c.x + 0.5) - 1;
    const bool textured = (flags & 1u) != 0u && slice >= 0;
    float3 texRgb = float3(1.0, 1.0, 1.0);
    if (textured) {
        const float4 texel = CutoutTextures.SampleLevel(linearWrap, float3(uv, (float)slice), 0);
        texRgb = texel.rgb;
        if (opaque && least > 0.0) {
            // See-through hair's dither is not ported: the cut applies to every texel of a masked caster.
            opaque = b.w * alphaIn * texel.a >= least;
        }
    } else if (opaque && least > 0.0) {
        opaque = b.w * alphaIn >= least;
    }
    // M8-D: sample the hit's real base texture from the ray-hit table at full resolution. The
    // cut-out array above stays the mask test (it may be a resampled copy); this is the colour.
    if (h.x >= 0.0) {
        const uint bi = (uint)(h.x + 0.5);
        if (bi < 4096u) {
            texRgb = GiTextures[NonUniformResourceIndex(bi)].SampleLevel(linearWrap, uv, 0).rgb;
        }
    }
    p.normalT = float4(0.0, 0.0, 0.0, RayTCurrent());
    if (!opaque) {
        p.opaque = 0u;
        p.colour = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    // The hit's world normal (vertex normals through the instance's rotation).
    float3 nObj;
    if (jrow.x >= 0.0) {
        // M8-B: posed skinned geometry. The indices are primitive-local; read the deformed normals
        // written by deformSkinnedPrimitive from the shared skinned ray buffer (slot + local vertex).
        const uint slot = (uint)jrow.x;
        const uint l0 = Indices[base + 0];
        const uint l1 = Indices[base + 1];
        const uint l2 = Indices[base + 2];
        const float3 sk0 = float3(SkinnedVertices[(slot + l0) * 6 + 3], SkinnedVertices[(slot + l0) * 6 + 4], SkinnedVertices[(slot + l0) * 6 + 5]);
        const float3 sk1 = float3(SkinnedVertices[(slot + l1) * 6 + 3], SkinnedVertices[(slot + l1) * 6 + 4], SkinnedVertices[(slot + l1) * 6 + 5]);
        const float3 sk2 = float3(SkinnedVertices[(slot + l2) * 6 + 3], SkinnedVertices[(slot + l2) * 6 + 4], SkinnedVertices[(slot + l2) * 6 + 5]);
        nObj = sk0 * w0 + sk1 * w1 + sk2 * w2;
    } else {
        const float3 n0 = float3(Vertices[i0 * 17 + 3], Vertices[i0 * 17 + 4], Vertices[i0 * 17 + 5]);
        const float3 n1 = float3(Vertices[i1 * 17 + 3], Vertices[i1 * 17 + 4], Vertices[i1 * 17 + 5]);
        const float3 n2 = float3(Vertices[i2 * 17 + 3], Vertices[i2 * 17 + 4], Vertices[i2 * 17 + 5]);
        nObj = n0 * w0 + n1 * w1 + n2 * w2;
    }
    const float3 nWorld = normalize(mul(ObjectToWorld3x4(), float4(nObj, 0.0)).xyz);
    if ((flags & 16u) != 0u) {
        // A mirror glass: the ray generator reflects again from this normal (bounces stay in its loop).
        p.normalT = float4(nWorld, RayTCurrent());
        p.opaque = 2u;
        p.colour = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    // M8-D: ray-hit material evaluation for an off-screen or occluded hit. The shared material
    // record (rows e..i) supplies colour, albedo multiplier, metallic, emission, roughness and IOR;
    // the base map comes from the full-resolution ray-hit texture table and the normal map perturbs
    // the interpolated world normal through the vertex tangent frame.
    float3 shadingN = nWorld;
    if (h.y >= 0.0) {
        const uint ni = (uint)(h.y + 0.5);
        if (ni < 4096u) {
            const float3 nm = GiTextures[NonUniformResourceIndex(ni)].SampleLevel(linearWrap, uv, 0).xyz * 2.0 - 1.0;
            const float3 t0 = float3(Vertices[i0 * 17 + 14], Vertices[i0 * 17 + 15], Vertices[i0 * 17 + 16]);
            const float3 t1 = float3(Vertices[i1 * 17 + 14], Vertices[i1 * 17 + 15], Vertices[i1 * 17 + 16]);
            const float3 t2 = float3(Vertices[i2 * 17 + 14], Vertices[i2 * 17 + 15], Vertices[i2 * 17 + 16]);
            const float3 tObj = t0 * w0 + t1 * w1 + t2 * w2;
            float3 tWorld = mul(ObjectToWorld3x4(), float4(tObj, 0.0)).xyz;
            tWorld -= nWorld * dot(nWorld, tWorld);
            const float tl = dot(tWorld, tWorld);
            if (tl > 1e-10) {
                tWorld *= rsqrt(tl);
                const float3 bWorld = cross(tWorld, nWorld);
                shadingN = normalize(tWorld * nm.x + bWorld * nm.y + nWorld * nm.z);
            }
        }
    }
    // Two-sided: the shading normal faces the side the ray arrived from.
    if (dot(shadingN, WorldRayDirection()) > 0.0) {
        shadingN = -shadingN;
    }
    const float3 hitPos = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
    float sunSeen = 1.0;
    if (sunExtra.x > 0.5) {
        const float4 clip = mul(viewProjection, float4(hitPos, 1.0));
        if (clip.w > 1e-4) {
            const float2 suv = float2(clip.x / clip.w * 0.5 + 0.5, 1.0 - (clip.y / clip.w * 0.5 + 0.5));
            if (suv.x >= 0.0 && suv.x < 1.0 && suv.y >= 0.0 && suv.y < 1.0) {
                sunSeen = SunMaskTexture.Load(int3(int2(suv * screen.xy), 0));
            }
        }
    }
    const float3 L = normalize(sunDirection.xyz);
    const float facing = saturate(abs(dot(shadingN, L)));  // two-sided, as the fallback light is
    p.opaque = 1u;
    // Faithful defaults are f = (1,1,1,0), g = (material emissive, 0), i.w = 1.5: albedo and emission
    // are the same as before; metallic fades diffuse into F0, roughness/metallic drive the GGX sun
    // lobe, and i.w sets the dielectric F0. Transmission (i.x) remains a hook for M10.
    const float3 baseAlbedo = e.rgb * texRgb * f.rgb;
    const float metal = saturate(f.w);
    const float3 diffuse = baseAlbedo * (1.0 - metal);
    const float3 emitted = max(g.rgb, 0.0) * texRgb;
    float3 lit = diffuse * (ambient.rgb + sunColor.rgb * facing * sunSeen) + emitted;
    const float rough = saturate(g.w);
    if (metal > 0.0 || rough > 0.0) {
        const float3 V = -normalize(WorldRayDirection());
        const float NdotL = saturate(dot(shadingN, L));
        const float NdotV = max(saturate(dot(shadingN, V)), 0.05);
        if (NdotL > 0.0) {
            const float3 H = normalize(L + V);
            const float NdotH = saturate(dot(shadingN, H));
            const float VdotH = saturate(dot(V, H));
            const float a = max(rough * rough, 0.002);
            const float a2 = a * a;
            const float dd = NdotH * NdotH * (a2 - 1.0) + 1.0;
            const float D = a2 / max(3.14159265 * dd * dd, 1e-7);
            const float k = a * 0.5;
            const float G = (NdotL / (NdotL * (1.0 - k) + k)) * (NdotV / (NdotV * (1.0 - k) + k));
            const float f0d = (i.w - 1.0) / (i.w + 1.0);
            const float3 F0 = lerp(float3(f0d * f0d, f0d * f0d, f0d * f0d), baseAlbedo, metal);
            const float3 F = F0 + (1.0 - F0) * pow(1.0 - VdotH, 5.0);
            lit += D * G * F / max(4.0 * NdotL * NdotV, 1e-4) * NdotL * sunColor.rgb * sunSeen;
        }
    }
    p.colour = float4(lit, 1.0);
}
