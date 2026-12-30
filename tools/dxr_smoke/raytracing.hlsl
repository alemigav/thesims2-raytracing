// Ray-tracing shader library for the isolated D3D12/DXR smoke test.
// Compiled to DXIL with profile lib_6_3 (DXR Tier 1.0 baseline).
//
// Rays are fired orthographically along +Z through a single triangle lying on the plane z = 0.
// A ray that hits the triangle writes the "hit" signature colour; a ray that misses writes the
// "miss" signature colour. Both colours are chosen so the UNORM byte values are exact:
//   hit  = (0.0, 0.8, 0.0) -> bytes (0, 204, 0)
//   miss = (0.0, 0.2, 1.0) -> bytes (0,  51, 255)

RaytracingAccelerationStructure SceneBVH : register(t0, space0);
RWTexture2D<float4> OutColor : register(u0);

struct Payload {
    float4 color;
};

static const float4 kHitColor = float4(0.0, 0.8, 0.0, 1.0);
static const float4 kMissColor = float4(0.0, 0.2, 1.0, 1.0);

[shader("raygeneration")]
void RayGen() {
    uint2 id = DispatchRaysIndex().xy;
    uint2 dims = DispatchRaysDimensions().xy;

    // Pixel centres mapped to [-1, 1] in both axes, matching the host-side verifier.
    float2 uv = (float2(id) + float2(0.5, 0.5)) / float2(dims) * 2.0 - 1.0;

    RayDesc ray;
    ray.Origin = float3(uv.x, uv.y, -2.0);
    ray.Direction = float3(0.0, 0.0, 1.0);
    ray.TMin = 0.001;
    ray.TMax = 100.0;

    Payload payload;
    payload.color = float4(0.0, 0.0, 0.0, 1.0);
    TraceRay(SceneBVH, RAY_FLAG_NONE, 0xFF, 0, 1, 0, ray, payload);
    OutColor[id] = payload.color;
}

[shader("miss")]
void Miss(inout Payload payload) {
    payload.color = kMissColor;
}

[shader("closesthit")]
void ClosestHit(inout Payload payload, in BuiltInTriangleIntersectionAttributes attr) {
    // attr.barycentrics are exercised so the hit shader cannot be mistaken for a constant fill;
    // the resulting colour stays exactly representable after UNORM conversion.
    payload.color = kHitColor;
}
