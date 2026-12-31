// M6 native D3D12: ray-traced ambient occlusion and reflections (lib_6_3).
// Dispatched twice per frame:
//  - before the scene draws (params.z > 0.5, extra.y == 0): ambient occlusion. One ray generator
//    per pixel reads the frame's depth and the geometry pre-pass's G-buffer (world normal), casts
//    params.x cosine-weighted hemisphere rays within params.y world units, and writes
//    AoOut[pixel] = fraction of rays that saw the sky (1 = open). Any closest hit blocks except a
//    transparent cut-out texel or wall-mask hole, which the ray passes through (stackless retrace,
//    closest-hit only: no any-hit shaders anywhere).
//  - after the scene draws (extra.y > 0.5, params.z == 0): reflections. One mirror ray per pixel the
//    G-buffer marked reflective; transparent cut-out texels and wall-mask holes are retraced past;
//    the opaque hit's pixel in the frame's rendered colour (ColourTexture, the screen copy taken
//    before the pass) is used when the hit lies on the visible surface there, else the hit is shaded
//    flat (material colour times the sun facing it and an ambient light); a miss samples the sky
//    cube. Writes ReflOut[pixel] = rgb radiance (the composite pass scales it by the surface's
//    reflection scale: the material's env-cube colour, or 1 for a mirror).
//
// Vertex stream: MeshPack's 17 floats per vertex (see dxr_sun.hlsl).
// Draw table per ray instance (5 float4 rows, written by the renderer):
//   a = (firstVertex, firstIndex, uvTile.x, uvTile.y)
//   b = (uvTile.z, uvTile.w, alphaRef, material colour alpha)
//   c = (cut-out slice + 1, wall-mask slice + 1, flags, hair flag)   flags: 1 texture, 2 wall mask, 4 mask mirrored
//   d = (turn u, turn v, 0, 0)
//   e = (material colour rgb, 0)

RaytracingAccelerationStructure SceneBVH : register(t0, space0);
StructuredBuffer<float> Vertices : register(t1, space0);
StructuredBuffer<uint> Indices : register(t2, space0);
Texture2D<float> DepthTexture : register(t3, space0);
Texture2DArray<float4> CutoutTextures : register(t4, space0);
StructuredBuffer<float4> Draws : register(t5, space0);
Texture2D<float4> GbufferTexture : register(t6, space0);  // xyz: world normal, w: 1 when reflective
TextureCube<float4> SkyCube : register(t7, space0);
Texture2D<float4> ColourTexture : register(t8, space0);   // the frame's rendered colour copy (reflection pass)
RWTexture2D<unorm float> AoOut : register(u0, space0);
RWTexture2D<float4> ReflOut : register(u1, space0);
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
};

struct GiPayload {
    float4 colour;  // rgb: the shaded colour of the last opaque hit
    float t;        // hit distance, 0 on a miss
    uint opaque;    // 1 when the hit reads as opaque, 0 when the ray passes through a cut-out
};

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
    }
    if (reflPass) {
        ReflOut[id] = float4(0.0, 0.0, 0.0, 1.0);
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
    // The drawn normal, turned toward the camera: the hemisphere and the mirror ray stay on the
    // visible side of the surface whatever its winding or stored normal direction.
    float3 n = normalize(gb.xyz);
    if (dot(n, eye.xyz - pos) < 0.0) {
        n = -n;
    }
    const int maxRetrace = max(1, (int)params.w);

    if (params.z > 0.5) {
        const uint sampleCount = max(1u, (uint)params.x);
        const float3 refAxis = abs(n.z) < 0.99 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
        const float3 t1 = normalize(cross(n, refAxis));
        const float3 t2 = cross(n, t1);
        // Interleaved gradient noise turns the sample pattern per pixel, so the error reads as fine
        // grain rather than as bands of the ray pattern (there is no denoise pass yet).
        const float rnd = frac(52.9829189 * frac(dot(float2(id), float2(0.06711056, 0.00583715))));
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
                GiPayload p = { float4(0.0, 0.0, 0.0, 0.0), 0.0, 0u };
                TraceRay(SceneBVH, RAY_FLAG_NONE, 0x01, 0, 0, 0, ray, p);
                if (p.t <= 0.0) {
                    break;  // nothing more along this sample
                }
                if (p.opaque != 0u) {
                    blocked = true;
                    break;
                }
                tMin = p.t + 1e-3;  // a cut-out texel or a wall-mask hole: keep going past it
            }
            if (!blocked) {
                ++open;
            }
        }
        AoOut[id] = (float)open / (float)sampleCount;
    }

    if (extra.y > 0.5 && gb.w > 0.5) {
        const float3 v = normalize(eye.xyz - pos);
        const float3 dir = normalize(reflect(-v, n));
        const float3 origin = pos + n * sunDirection.w;
        const float3 sky = extra.x > 0.5 ? SkyCube.SampleLevel(linearWrap, dir, 0).rgb : ambient.rgb;
        float3 colour = sky;
        float tMin = 1e-3;
        for (int iter = 0; iter < maxRetrace; ++iter) {
            RayDesc ray;
            ray.Origin = origin;
            ray.Direction = dir;
            ray.TMin = tMin;
            ray.TMax = 10000.0;
            GiPayload p = { float4(0.0, 0.0, 0.0, 0.0), 0.0, 0u };
            TraceRay(SceneBVH, RAY_FLAG_NONE, 0x01, 0, 0, 0, ray, p);
            if (p.t <= 0.0) {
                colour = sky;
                break;
            }
            if (p.opaque != 0u) {
                // The hit's colour from the frame just rendered, when the hit is the visible surface at
                // its pixel (projected into the view and checked against the depth buffer).
                bool seen = false;
                const float3 hitPos = origin + dir * p.t;
                const float4 clip = mul(viewProjection, float4(hitPos, 1.0));
                if (clip.w > 1e-4) {
                    const float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 1.0 - (clip.y / clip.w * 0.5 + 0.5));
                    if (uv.x >= 0.0 && uv.x < 1.0 && uv.y >= 0.0 && uv.y < 1.0) {
                        const int2 px = int2(uv * screen.xy);
                        const float hitDepth = clip.z / clip.w;
                        const float sceneDepth = DepthTexture.Load(int3(px, 0));
                        // Reversed-Z: the buffer holds the nearest surface, so the hit is visible when
                        // nothing nearer stands over it.
                        if (sceneDepth <= hitDepth + 0.002) {
                            colour = ColourTexture.Load(int3(px, 0)).rgb;
                            seen = true;
                        }
                    }
                }
                if (!seen) {
                    colour = p.colour.rgb;
                }
                break;
            }
            tMin = p.t + 2e-3;  // a cut-out texel or a wall-mask hole: keep going past it
        }
        ReflOut[id] = float4(colour, 1.0);
    }
}

[shader("miss")]
void Miss(inout GiPayload p) {
    p.t = 0.0;
    p.opaque = 0u;
    p.colour = float4(0.0, 0.0, 0.0, 0.0);
}

[shader("closesthit")]
void GiHit(inout GiPayload p, in BuiltInTriangleIntersectionAttributes attr) {
    const uint inst = InstanceID();
    const float4 a = Draws[inst * 5 + 0];
    const float4 b = Draws[inst * 5 + 1];
    const float4 c = Draws[inst * 5 + 2];
    const float4 d = Draws[inst * 5 + 3];
    const float4 e = Draws[inst * 5 + 4];
    if (((uint)c.z & 8u) != 0u) {
        // T16: the terrain grid (its vertices are the terrain pass's layout, not MeshPack's): always
        // opaque, an up normal, and its ground colour from row e for the flat fallback.
        p.t = RayTCurrent();
        p.opaque = 1u;
        const float facing = abs(dot(float3(0.0, 0.0, 1.0), normalize(sunDirection.xyz)));
        p.colour = float4(e.rgb * (ambient.rgb + sunColor.rgb * facing), 1.0);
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
    const uint flags = (uint)c.z;
    bool opaque = true;
    const int maskSlice = (int)(c.y + 0.5) - 1;
    if ((flags & 2u) != 0u && maskSlice >= 0) {
        const float2 maskUv = float2((flags & 4u) != 0u ? 1.0 - uv.x : uv.x, uv.y);
        opaque = CutoutTextures.SampleLevel(linearClamp, float3(maskUv, (float)maskSlice), 0).a >= 0.5;
    }
    const float least = b.z;  // the least alpha drawn: Material::alphaReference for masked materials
    if (opaque && least > 0.0) {
        const int slice = (int)(c.x + 0.5) - 1;
        const float texAlpha =
            (flags & 1u) != 0u && slice >= 0 ? CutoutTextures.SampleLevel(linearWrap, float3(uv, (float)slice), 0).a : 1.0;
        opaque = b.w * alphaIn * texAlpha >= least;
    }
    p.t = RayTCurrent();
    p.opaque = opaque ? 1u : 0u;
    if (!opaque) {
        p.colour = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    // Flat shading fallback: the surface's material colour times the sun (when it faces it) and the
    // ambient light. Its vertex normal goes to the world by the instance's rotation.
    const float3 n0 = float3(Vertices[i0 * 17 + 3], Vertices[i0 * 17 + 4], Vertices[i0 * 17 + 5]);
    const float3 n1 = float3(Vertices[i1 * 17 + 3], Vertices[i1 * 17 + 4], Vertices[i1 * 17 + 5]);
    const float3 n2 = float3(Vertices[i2 * 17 + 3], Vertices[i2 * 17 + 4], Vertices[i2 * 17 + 5]);
    const float3 nObj = n0 * w0 + n1 * w1 + n2 * w2;
    const float3 nWorld = normalize(mul(ObjectToWorld3x4(), float4(nObj, 0.0)).xyz);
    const float facing = abs(dot(nWorld, normalize(sunDirection.xyz)));  // two-sided, as the fallback light is
    p.colour = float4(e.rgb * (ambient.rgb + sunColor.rgb * facing), 1.0);
}
