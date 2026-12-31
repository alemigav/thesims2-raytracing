// M6 native D3D12: the geometry pre-pass pixel shader (ps_6_0, entry main).
// Drawn over the opaque list into the depth buffer and the screen-sized G-buffer before the ray
// passes read them: xyz the unit world-space vertex normal (as drawn; the ray generator turns it
// toward the camera, so winding and inward normals don't flip the hemisphere), w 1 when the
// material reflects an environment cube (so the ray generator traces a reflection for it), 0
// otherwise. Discards the same wall-mask holes and alpha-tested texels as the scene shader, so the
// pre-pass and the scene pass agree on what is where.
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

float4 main(PSInput input) : SV_Target {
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
    return float4(n, envCube.w);
}
