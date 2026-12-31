// Diagnostic ray-query shader library (Milestone 4). Compiled with lib_6_3.
//
// Primary camera rays cast into a TLAS built from real MeshPack geometry. For every pixel the
// shader writes two records:
//   OutF: float4(RayTCurrent(), worldNormal.xyz)      (zero when miss)
//   OutU: uint4(geomIndex, primitiveIndex, instanceIndex, hitFlag)
// The closest-hit shader reconstructs the triangle from the MeshPack vertex/index buffers and the
// per-geometry table, takes the geometric normal in object space and rotates it with the instance
// transform (pure rotation, no scale: normal_final = rows . normal).

struct Payload {
    float4 a;  // t, normal.xyz
    float4 b;  // asfloat(geom), asfloat(prim), asfloat(inst), hit
};

RaytracingAccelerationStructure SceneBVH : register(t0, space0);
StructuredBuffer<float> Vertices : register(t1, space0);        // MeshData::vertices (17 floats per vertex)
StructuredBuffer<uint> Indices : register(t2, space0);          // MeshData::indices (u32)
StructuredBuffer<uint4> Geoms : register(t3, space0);           // per BLAS geometry: firstVertex, vertices, firstIndex, count
StructuredBuffer<float4> InstanceRows : register(t4, space0);   // 4 rows per TLAS instance: 3 transform rows (xyz + translation), row3.x = base geometry index
RWStructuredBuffer<float4> OutF : register(u0, space0);
RWStructuredBuffer<uint4> OutU : register(u1, space0);

cbuffer Cam : register(b0) {
    float4 eye;
    float4 rightScaled;  // right * tan(fovY/2) * aspect
    float4 upScaled;     // up * tan(fovY/2)
    float4 forward;
};

[shader("raygeneration")]
void RayGen() {
    const uint2 id = DispatchRaysIndex().xy;
    const uint2 dims = DispatchRaysDimensions().xy;
    const float nx = ((float)id.x + 0.5) / (float)dims.x * 2.0 - 1.0;
    const float ny = 1.0 - ((float)id.y + 0.5) / (float)dims.y * 2.0;

    RayDesc ray;
    ray.Origin = eye.xyz;
    ray.Direction = normalize(forward.xyz + rightScaled.xyz * nx + upScaled.xyz * ny);
    ray.TMin = 0.001;
    ray.TMax = 1000.0;

    Payload p;
    p.a = float4(0.0, 0.0, 0.0, 0.0);
    p.b = float4(0.0, 0.0, 0.0, 0.0);
    TraceRay(SceneBVH, RAY_FLAG_NONE, 0xFF, 0, 1, 0, ray, p);

    const uint idx = id.y * dims.x + id.x;
    OutF[idx] = p.a;
    OutU[idx] = uint4(asuint(p.b.x), asuint(p.b.y), asuint(p.b.z), asuint(p.b.w));
}

[shader("miss")]
void Miss(inout Payload p) {
    p.a = float4(0.0, 0.0, 0.0, 0.0);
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
    p.a = float4(RayTCurrent(), nWorld.x, nWorld.y, nWorld.z);
    p.b = float4(asfloat(geom), asfloat(tri), asfloat(inst), 1.0);
}
