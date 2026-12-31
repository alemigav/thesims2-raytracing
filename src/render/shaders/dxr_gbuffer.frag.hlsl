// M6 native D3D12: the geometry pre-pass pixel shader (ps_6_0, entry main).
// Drawn over the opaque list into the depth buffer and two screen-sized G-buffer targets before the
// ray passes read them:
//   Target0: xyz the unit world-space vertex normal (as drawn; the ray generator turns it toward the
//            camera, so winding and inward normals don't flip the hemisphere), w 1 when the pixel
//            reflects (an environment-cube material or a mirror), 0 otherwise.
//   Target1: rgb the reflection's colour scale: the material's env-cube colour, or white for a
//            mirror (which the scene shader draws black and the composite fills with its reflection).
// Discards the same wall-mask holes and alpha-tested texels as the scene shader, so the pre-pass and
// the scene pass agree on what is where.
Texture2D<float4> baseTexture : register(t0, space0);
SamplerState baseSampler : register(s0, space0);
Texture2D<float4> maskTexture : register(t4, space0);
SamplerState maskSampler : register(s1, space0);  // the clamped anisotropic sampler

cbuffer Material : register(b1) {
    float4 color;          // the material's diffuse, alpha in w
    float4 sunDirection;   // xyz: toward the sun, w: TextureUse
    float4 lightMap;       // x: gain, y: leave colour out, z: terrain
    float4 uvTile;         // the texture coordinates times xy plus zw
    float4 emissive;       // rgb: added light, w: 1 when on
    float4 extra;          // x: cameraUp.w, y: cameraForward.w, z: 1 when textured, w: alpha cutoff
    float4 pixelLightColors[3];
    float4 extra2;         // x: unlit, y: alpha replicate, z: pixel lights, w: normal mapped
    float4 sunSplit;
    float4 sunWorld;
    float4 wallMask;       // x: 1 when a wall mask cuts it, y: 1 when the mask runs the other way along u
    float4 envCube;        // rgb: the environment cube's colour scale, w: 1 when the material reflects it
    float4 gi;             // x: AO strength, y: reflections drawn, z: 1 for a mirror glass, w: unused
    float4 specular;       // T17: rgb the material's specular coefficient, w its power (0 when none)
};

// The same input signature as the scene pixel shader (so the stage registers line up with what
// dxr_scene.vert.hlsl writes).
struct PSInput {
    float4 position : SV_Position;
    float3 normal : NORMAL;
    float2 uv : TEXCOORD0;
    float3 world : TEXCOORD1;
    float alpha : TEXCOORD2;
};

struct PSOut {
    float4 normal : SV_Target0;
    float4 reflect : SV_Target1;
};

PSOut main(PSInput input) {
    const float2 uv = input.uv * uvTile.xy + input.uv.yx * float2(extra.x, extra.y) + uvTile.zw;
    if (wallMask.x > 0.5) {
        const float2 maskUv = float2(wallMask.y > 0.5 ? 1 - uv.x : uv.x, uv.y);
        if (maskTexture.Sample(maskSampler, maskUv).a < 0.5) {
            discard;
        }
    }
    if (extra.w > 0.0) {
        const float texelAlpha = extra.z > 0.5 ? baseTexture.Sample(baseSampler, uv).a : 1.0;
        if (color.w * input.alpha * texelAlpha < extra.w) {
            discard;
        }
    }
    const float length2 = dot(input.normal, input.normal);
    const float3 n = length2 > 1e-12 ? input.normal * rsqrt(length2) : float3(0.0, 0.0, 1.0);
    const bool mirror = gi.z > 0.5;
    const bool cube = envCube.w > 0.5;
    // T17: a glossy specular material (no environment cube, not a mirror) reflects the traced scene.
    // Its weight comes from the specular coefficient and how tight the highlight is: materials with
    // a power of 8 or more (the lot's semi-gloss and gloss range; the rest are matte) reflect at a
    // restrained Fresnel-less weight, kept well below a mirror's so the raster highlight still leads.
    const float specMax = max(specular.r, max(specular.g, specular.b));
    const float specSmooth = saturate((specular.w - 2.0) / 22.0);
    // Alpha-tested (cut-out) surfaces such as foliage stay out: their leaves are matte in nature and
    // they would add a ray per leaf pixel for little visible gain (T18 lean).
    const bool spec = specular.w >= 8.0 && specMax > 0.0 && extra.w <= 0.0;
    const float3 specWeight = saturate(specular.rgb * (specSmooth * 0.8));
    PSOut o;
    o.normal = float4(n, mirror || cube || spec ? 1.0 : 0.0);
    o.reflect = float4(mirror ? float3(1.0, 1.0, 1.0) : cube ? envCube.rgb : specWeight, 0.0);
    return o;
}
