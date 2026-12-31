// Milestone 5: hybrid ray-traced hard shadows (diagnostic). Compiled with lib_6_3.
//
// Primary camera rays hit the scene (ClosestHit, hit group record 0). For every primary hit the
// ray generator then casts a visibility ray toward the sun direction (rayContribution = 1 -> hit
// group record 1, AnyHit only):
//   * instances with InstanceMask bit 0 are NOT casters (ground receiver, glass/blend panel): the
//     shadow ray mask 0x01 skips them, so transparent surfaces never cast opaque shadows;
//   * instances flagged alpha-masked (instance rows row3.y == 1) test a procedural checker alpha
//     at the hit UVs in the any-hit shader: alpha below 0.5 -> IgnoreHit (ray passes through).
// First opaquely accepted hit ends the search and marks the pixel occluded.
//
// Outputs per pixel:
//   OutF = float4(primaryT, worldNormal.xyz)         (zero on miss)
//   OutU = uint4(geom, primitive, instance, hit)     (hit is 1u when hit)
//   OutV = uint4(occluded, 0, 0, 0)                  (sun visibility: 1 = shadowed)

struct Payload {
    float4 a;  // t, normal.xyz
    float4 b;  // primary: asfloat(geom), asfloat(prim), asfloat(inst), asfloat(hitFlag=1u); shadow: b.w = asfloat(1u) when occluded
};

RaytracingAccelerationStructure SceneBVH : register(t0, space0);
StructuredBuffer<float> Vertices : register(t1, space0);
StructuredBuffer<uint> Indices : register(t2, space0);
StructuredBuffer<uint4> Geoms : register(t3, space0);         // firstVertex, vertices, firstIndex, count
StructuredBuffer<float4> InstanceRows : register(t4, space0); // 4 rows: 3 transform rows, row3 = (geomSlot, alphaMasked, 0, 0)
StructuredBuffer<uint> AlphaBytes : register(t5, space0);    // real game alpha texture bytes (alpha-tested caster)
RWStructuredBuffer<float4> OutF : register(u0, space0);
RWStructuredBuffer<uint4> OutU : register(u1, space0);
RWStructuredBuffer<uint4> OutV : register(u2, space0);

cbuffer Frame : register(b0) {
    float4 eye;
    float4 rightScaled;
    float4 upScaled;
    float4 forward;
    float4 sunDir;  // xyz: unit vector toward the sun
    float4 params;  // x = sun-disc samples, y = tan(half angle)
    float4 fence;   // x = texW, y = texH, z = alphaReference, w = mode (1 = real texture, 0 = procedural checker)
};

[shader("raygeneration")]
void RayGen() {
    const uint2 id = DispatchRaysIndex().xy;
    const uint2 dims = DispatchRaysDimensions().xy;
    const float nx = ((float)id.x + 0.5) / (float)dims.x * 2.0 - 1.0;
    const float ny = 1.0 - ((float)id.y + 0.5) / (float)dims.y * 2.0;
    const float3 dir = normalize(forward.xyz + rightScaled.xyz * nx + upScaled.xyz * ny);

    RayDesc ray;
    ray.Origin = eye.xyz;
    ray.Direction = dir;
    ray.TMin = 0.001;
    ray.TMax = 1000.0;

    Payload p;
    p.a = float4(0.0, 0.0, 0.0, 0.0);
    p.b = float4(0.0, 0.0, 0.0, 0.0);
    TraceRay(SceneBVH, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, p);

    const uint idx = id.y * dims.x + id.x;
    OutF[idx] = p.a;
    OutU[idx] = uint4(asuint(p.b.x), asuint(p.b.y), asuint(p.b.z), asuint(p.b.w));

    // Sun-disc sampling for soft shadows: params.x = sample count (>=1), params.y = tan(half angle).
    // Each sample traces the shadow ray with the stackless alpha retrace loop; the output is the
    // number of occluded samples (0 = fully lit, N = fully shadowed, in between = penumbra).
    const uint sampleCount = max(1u, (uint)params.x);
    const float tanAngle = params.y;
    uint occCount = 0, shadowInst = 0, shadowPrim = 0, shadowCell = 0;
    if (asuint(p.b.w) != 0u) {
        const float3 hitPos = ray.Origin + dir * p.a.x;
        const float3 n = p.a.yzw;
        const float3 toSun = normalize(sunDir.xyz);
        const float side = dot(n, toSun) >= 0.0 ? 1.0 : -1.0;
        const float3 shadowOrigin = hitPos + n * (1e-3 * side);
        const float3 ref = abs(toSun.z) < 0.99 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
        const float3 t1 = normalize(cross(toSun, ref));
        const float3 t2 = cross(toSun, t1);
        for (uint k = 0u; k < sampleCount; ++k) {
            float3 sampleDir = toSun;
            if (sampleCount > 1u) {
                const float r = sqrt(((float)k + 0.5) / (float)sampleCount);
                const float phi = (float)k * 2.39996323;
                sampleDir = normalize(toSun + (t1 * cos(phi) + t2 * sin(phi)) * (tanAngle * r));
            }
            float tMin = 1e-4;
            for (int iter = 0; iter < 8; ++iter) {
                RayDesc shadow;
                shadow.Origin = shadowOrigin;
                shadow.Direction = sampleDir;
                shadow.TMin = tMin;
                shadow.TMax = 1000.0;
                Payload s;
                s.a = float4(0.0, 0.0, 0.0, 0.0);
                s.b = float4(0.0, 0.0, 0.0, 0.0);
                TraceRay(SceneBVH, RAY_FLAG_NONE, 0x01, 1, 0, 1, shadow, s);
                if (asuint(s.b.w) == 0u) {
                    break;  // this sample sees the sun
                }
                const uint inst = asuint(s.b.x);
                shadowInst = inst;
                shadowPrim = asuint(s.a.x);
                shadowCell = asuint(s.b.z);
                if (asuint(s.b.z) == 0u) {
                    tMin = s.a.x + 1e-3;  // alpha test failed (transparent texel / checker cell): continue past it
                    continue;
                }
                ++occCount;  // opaque caster or opaque alpha cell blocks this sample
                break;
            }
        }
    }
    const uint occluded = occCount;
    OutV[idx] = uint4(occluded, shadowInst, shadowPrim, shadowCell);  // x = occluded sample count
}

[shader("miss")]
void MissPrimary(inout Payload p) {
    p.a = float4(0.0, 0.0, 0.0, 0.0);
    p.b = float4(0.0, 0.0, 0.0, 0.0);
}

[shader("miss")]
void MissShadow(inout Payload p) {
    p.b = float4(0.0, 0.0, 0.0, 0.0);
}

[shader("closesthit")]
void ClosestHit(inout Payload p, in BuiltInTriangleIntersectionAttributes attr) {
    const uint tri = PrimitiveIndex();
    const uint inst = InstanceIndex();
    const uint geom = (uint)InstanceRows[inst * 4 + 3].x;
    const uint4 g = Geoms[geom];
    const uint base = g.z + tri * 3;
    const uint i0 = g.x + Indices[base + 0];
    const uint i1 = g.x + Indices[base + 1];
    const uint i2 = g.x + Indices[base + 2];
    const float3 v0 = float3(Vertices[i0 * 17 + 0], Vertices[i0 * 17 + 1], Vertices[i0 * 17 + 2]);
    const float3 v1 = float3(Vertices[i1 * 17 + 0], Vertices[i1 * 17 + 1], Vertices[i1 * 17 + 2]);
    const float3 v2 = float3(Vertices[i2 * 17 + 0], Vertices[i2 * 17 + 1], Vertices[i2 * 17 + 2]);
    const float3 nObj = normalize(cross(v1 - v0, v2 - v0));
    const float4 r0 = InstanceRows[inst * 4 + 0];
    const float4 r1 = InstanceRows[inst * 4 + 1];
    const float4 r2 = InstanceRows[inst * 4 + 2];
    const float3 nWorld = normalize(float3(dot(r0.xyz, nObj), dot(r1.xyz, nObj), dot(r2.xyz, nObj)));
    p.a = float4(RayTCurrent(), nWorld);
    p.b = float4(asfloat(geom), asfloat(tri), asfloat(inst), asfloat(1u));
}

// Alpha test of the masked caster: real game texture alpha (wrap, nearest texel) compared with
// Material::alphaReference, or the procedural 8-cells-per-metre checker when no texture was loaded.
bool alphaOpaque(float2 uv) {
    if (fence.w > 0.5) {
        const float u = uv.x - floor(uv.x);
        const float v = uv.y - floor(uv.y);
        const int tx = min((int)fence.x - 1, (int)floor(u * fence.x));
        const int ty = min((int)fence.y - 1, (int)floor(v * fence.y));
        const uint a = AlphaBytes[ty * (uint)fence.x + tx];
        return ((float)a / 255.0) >= fence.z;
    }
    const int s = (int)floor(uv.x * 8.0) + (int)floor(uv.y * 8.0);
    return (s & 1) == 0;
}

[shader("closesthit")]
void ShadowClosestHit(inout Payload p, in BuiltInTriangleIntersectionAttributes attr) {
    // Nearest accepted (opaque / alpha-passing) caster hit: the sun is blocked.
    const uint tri = PrimitiveIndex();
    const uint inst = InstanceIndex();
    const uint geom = (uint)InstanceRows[inst * 4 + 3].x;
    const uint4 g = Geoms[geom];
    const uint base = g.z + tri * 3;
    const uint i0 = g.x + Indices[base + 0];
    const uint i1 = g.x + Indices[base + 1];
    const uint i2 = g.x + Indices[base + 2];
    const float2 uv0 = float2(Vertices[i0 * 17 + 8], Vertices[i0 * 17 + 9]);
    const float2 uv1 = float2(Vertices[i1 * 17 + 8], Vertices[i1 * 17 + 9]);
    const float2 uv2 = float2(Vertices[i2 * 17 + 8], Vertices[i2 * 17 + 9]);
    const float2 uv = uv0 * (1.0 - attr.barycentrics.x - attr.barycentrics.y) + uv1 * attr.barycentrics.x +
                      uv2 * attr.barycentrics.y;
    const uint masked = (uint)InstanceRows[inst * 4 + 3].y;
    const uint opaque = (masked != 1u) || alphaOpaque(uv) ? 1u : 0u;
    p.a = float4(RayTCurrent(), uv.x, uv.y, 0.0);
    p.b = float4(asfloat(inst), asfloat(tri), asfloat(opaque), asfloat(1u));
}
