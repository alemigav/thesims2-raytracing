// M5.8 native D3D12: ray-traced sun shadows (lib_6_3).
// One ray per pixel (or per golden-angle sun-disc sample): from the world position the frame's depth
// buffer holds at that pixel, toward the sun, against the per-frame TLAS of the scene's sun casters.
// The closest-hit shader returns the hit distance and whether the surface is opaque at that point
// (opaque material, or an alpha-tested texel that passes, or a wall mask hole that is closed); the
// ray generator does the stackless retrace past transparent hits (closest-hit only, as verified in
// docs/hard-shadows-m5.md because any-hit shaders have no effect on this runtime/driver).
// Output: SunMask[pixel] = fraction of samples that saw the sun (1 = lit, 0 = shadowed).
// P0.3: the visibility is accumulated over frames through a ping-pong RGBA16F history (r visibility,
// gb octahedral oriented normal where the G-buffer has one, a camera distance), with the golden-angle
// sun-disc pattern rotated every frame, so soft penumbrae integrate many more disc samples than the
// eight traced per frame; SunMask holds the accumulated value.
//
// Vertex stream: MeshPack's 17 floats per vertex: position 0..2, normal 3..5, uv 6..7, alpha 8,
// light-map uv 9..10, colour 11..13, tangent 14..16.
// Draw table per caster (7 float4 rows since T20, written by the renderer; rows e..g are for the GI
// pass only, the sun pass reads a..d):
//   a = (firstVertex, firstIndex, uvTile.x, uvTile.y)
//   b = (uvTile.z, uvTile.w, alphaRef, material colour alpha; alphaRef and alpha carry the T20 PBR opacity/cutoff overrides)
//   c = (cut-out slice + 1, wall-mask slice + 1, flags, hair flag)   flags: 1 texture, 2 wall mask, 4 mask mirrored
//   d = (turn u, turn v, 0, 0)
//   e = (material colour rgb, 0)

RaytracingAccelerationStructure SceneBVH : register(t0, space0);
StructuredBuffer<float> Vertices : register(t1, space0);
StructuredBuffer<uint> Indices : register(t2, space0);
Texture2D<float> DepthTexture : register(t3, space0);
Texture2DArray<float4> CutoutTextures : register(t4, space0);
StructuredBuffer<float4> Draws : register(t5, space0);
Texture2D<float4> GbufferTexture : register(t6, space0);   // P0.3: xyz oriented world normal, w reflection flag (valid when history.w > 0.5)
RWTexture2D<unorm float> SunMask : register(u0, space0);
Texture2D<float4> SunHistory : register(t10, space0);       // P0.3: previous frame's accumulated visibility (r) and camera distance (a)
RWTexture2D<float4> SunHistoryOut : register(u1, space0);   // P0.3: this frame's accumulated visibility history
SamplerState cutoutSampler : register(s0);  // linear, wrap (a material's base texture)
SamplerState maskSampler : register(s1);    // linear, clamp (a wall's mask; also the sun history)

cbuffer Sun : register(b0) {
    row_major float4x4 inverseViewProjection;  // clip space back to the world
    float4 eye;                                 // xyz: the camera's position
    float4 sunDirection;                        // xyz: unit vector toward the sun, w: origin bias in world units
    float4 params;                              // x: sun-disc samples, y: tan(half angle)
    row_major float4x4 prevViewProjection;      // P0.3: previous sun frame's view-projection (reprojection into its history)
    float4 history;                             // P0.3: x 1 when the previous history is valid, y weight of the new sample, z sun frame index, w 1 when the G-buffer is bound
};

struct Payload {
    float t;      // hit distance, 0 on a miss
    uint opaque;  // 1 when the hit blocks the sun, 0 when the ray passes through a cut-out
};

[shader("raygeneration")]
void RayGen() {
    const uint2 id = DispatchRaysIndex().xy;
    const uint2 dims = DispatchRaysDimensions().xy;
    const float depth = DepthTexture.Load(int3(id, 0));
    if (depth <= 0.0) {
        SunMask[id] = 1.0;                                 // the sky is lit
        SunHistoryOut[id] = float4(1.0, 0.0, 0.0, -1.0);   // invalid history marker
        return;
    }
    const float nx = ((float)id.x + 0.5) / (float)dims.x * 2.0 - 1.0;
    const float ny = 1.0 - ((float)id.y + 0.5) / (float)dims.y * 2.0;
    const float4 world = mul(inverseViewProjection, float4(nx, ny, depth, 1.0));
    const float3 pos = world.xyz / world.w;
    const float3 toSun = normalize(sunDirection.xyz);
    const float3 origin = pos + toSun * sunDirection.w;
    const uint sampleCount = max(1u, (uint)params.x);
    const float tanAngle = params.y;
    const float3 refAxis = abs(toSun.z) < 0.99 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
    const float3 t1 = normalize(cross(toSun, refAxis));
    const float3 t2 = cross(toSun, t1);
    uint blocked = 0u;
    for (uint k = 0u; k < sampleCount; ++k) {
        float3 dir = toSun;
        if (sampleCount > 1u) {
            const float r = sqrt(((float)k + 0.5) / (float)sampleCount);
            // P0.3: the golden-angle disc pattern is rotated by the sun frame index, so successive
            // frames sample different points of the sun's disc and their history averages a much
            // finer penumbra than the 8 samples traced per frame (no static banding).
            const float phi = ((float)k + history.z) * 2.39996323;
            dir = normalize(toSun + (t1 * cos(phi) + t2 * sin(phi)) * (tanAngle * r));
        }
        float tMin = 1e-4;
        for (int iter = 0; iter < 8; ++iter) {
            RayDesc ray;
            ray.Origin = origin;
            ray.Direction = dir;
            ray.TMin = tMin;
            ray.TMax = 100000.0;
            Payload p;
            p.t = 0.0;
            p.opaque = 0u;
            // P0.3 decoupling: mask 0x04 selects the sun-caster instances of the shared TLAS (M8-A feature bits: 0x01 AO, 0x02 reflections, 0x04 sun, 0x08 GI; the
            // GI scene's instances carry bit 0x01 and are invisible to sun rays).
            TraceRay(SceneBVH, RAY_FLAG_NONE, 0x04, 0, 0, 0, ray, p);
            if (p.t <= 0.0) {
                break;  // this sample sees the sun
            }
            if (p.opaque != 0u) {
                ++blocked;
                break;
            }
            tMin = p.t + 1e-3;  // cut-out texel or wall-mask hole: keep going past it
        }
    }
    const float lit = 1.0 - (float)blocked / (float)sampleCount;
    // P0.3: temporal accumulation of the sun visibility. Reproject this pixel's world position into
    // the previous sun frame; accept the history only when it lies on screen and its camera distance
    // agrees with this surface (disocclusion / camera-cut rejection). The light direction/reset is
    // handled by the renderer through history.x.
    const float camDist = length(pos - eye.xyz);
    // P0.3: the oriented surface normal from the G-buffer, stored octahedrally (g, b) with the history
    // so stale visibility is rejected where the geometry turned or different geometry moved in front.
    // Pixels without a G-buffer normal (raster-only passes, or no G-buffer this frame) store g = -1.
    float3 sn = float3(0.0, 0.0, 0.0);
    if (history.w > 0.5) {
        const float4 gb = GbufferTexture.Load(int3(id, 0));
        if (dot(gb.xyz, gb.xyz) > 1e-12) {
            sn = normalize(gb.xyz);
            if (dot(sn, eye.xyz - pos) < 0.0) {
                sn = -sn;
            }
        }
    }
    const bool hasNormal = dot(sn, sn) > 0.5;
    float2 octEnc = float2(-1.0, 0.0);
    if (hasNormal) {
        const float invL1 = 1.0 / (abs(sn.x) + abs(sn.y) + abs(sn.z));
        const float3 o = sn * invL1;
        octEnc = (o.z >= 0.0 ? o.xy : (1.0 - abs(o.yx)) * float2(o.x >= 0.0 ? 1.0 : -1.0, o.y >= 0.0 ? 1.0 : -1.0)) * 0.5 + 0.5;
    }
    float accumulated = lit;
    if (history.x > 0.5) {
        const float4 pc = mul(prevViewProjection, float4(pos, 1.0));
        if (pc.w > 1e-4) {
            const float2 puv = float2(pc.x / pc.w * 0.5 + 0.5, 1.0 - (pc.y / pc.w * 0.5 + 0.5));
            if (puv.x > 0.0 && puv.x < 1.0 && puv.y > 0.0 && puv.y < 1.0) {
                const float4 hst = SunHistory.SampleLevel(maskSampler, puv, 0);
                const float tol = max(0.05, camDist * 0.02);
                bool normalOk = !hasNormal;  // no current normal: nothing to compare
                if (hasNormal) {
                    if (hst.g < 0.0) {
                        normalOk = false;  // the previous frame had no normal here: do not trust it
                    } else {
                        const float2 e = hst.gb * 2.0 - 1.0;
                        float3 pn = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
                        if (pn.z < 0.0) {
                            pn.xy = (1.0 - abs(pn.yx)) * float2(pn.x >= 0.0 ? 1.0 : -1.0, pn.y >= 0.0 ? 1.0 : -1.0);
                        }
                        normalOk = dot(normalize(pn), sn) >= 0.99;  // ~8 degree tolerance
                    }
                }
                if (abs(hst.a - camDist) <= tol && normalOk) {
                    accumulated = lerp(hst.r, lit, saturate(history.y));
                }
            }
        }
    }
    SunMask[id] = accumulated;
    SunHistoryOut[id] = float4(accumulated, octEnc.x, octEnc.y, camDist);
}

[shader("miss")]
void Miss(inout Payload p) {
    p.t = 0.0;
    p.opaque = 0u;
}

[shader("closesthit")]
void ShadowHit(inout Payload p, in BuiltInTriangleIntersectionAttributes attr) {
    const uint inst = InstanceID();
    const float4 a = Draws[inst * 10 + 0];
    const float4 b = Draws[inst * 10 + 1];
    const float4 c = Draws[inst * 10 + 2];
    const float4 d = Draws[inst * 10 + 3];
    const uint hitFlags = (uint)c.z;
    if ((hitFlags & 8u) != 0u) {
        // T16: the terrain grid: always opaque, no cut-outs (its vertices are not MeshPack's).
        p.t = RayTCurrent();
        p.opaque = 1u;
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
    const uint flags = hitFlags;
    bool opaque = true;
    const int maskSlice = (int)(c.y + 0.5) - 1;
    if ((flags & 2u) != 0u && maskSlice >= 0) {
        const float2 maskUv = float2((flags & 4u) != 0u ? 1.0 - uv.x : uv.x, uv.y);
        opaque = CutoutTextures.SampleLevel(maskSampler, float3(maskUv, (float)maskSlice), 0).a >= 0.5;
    }
    const float least = b.z;  // the least alpha drawn: Material::alphaReference for masked materials
    if (opaque && least > 0.0) {
        const int slice = (int)(c.x + 0.5) - 1;
        const float texAlpha = (flags & 1u) != 0u && slice >= 0
                                   ? CutoutTextures.SampleLevel(cutoutSampler, float3(uv, (float)slice), 0).a
                                   : 1.0;
        // See-through hair's dither is not ported: the cut applies to every texel of a masked caster.
        opaque = b.w * alphaIn * texAlpha >= least;
    }
    p.t = RayTCurrent();
    p.opaque = opaque ? 1u : 0u;
}
