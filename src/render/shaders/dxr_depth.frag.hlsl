// M5.8 native D3D12: the depth pre-pass pixel shader (ps_6_0, entry main).
// The pre-pass draws the opaque list into the depth buffer before the sun shadow rays read the
// depth. Alpha-tested cut-outs must discard their transparent texels here exactly as the scene
// shader does, or a near leaf card's gaps would write depth and hide what stands behind it.
// Nothing is written to a render target (the PSO has none); the shader only discards.
Texture2D<float4> baseTexture : register(t0, space0);
SamplerState baseSampler : register(s0, space0);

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
};

// The same input signature as the scene pixel shader (so the stage registers line up with what
// dxr_scene.vert.hlsl writes), of which only uv and alpha are read.
struct PSInput {
    float4 position : SV_Position;
    float3 normal : NORMAL;
    float2 uv : TEXCOORD0;
    float3 world : TEXCOORD1;
    float alpha : TEXCOORD2;
};

void main(PSInput input) {
    if (extra.w <= 0.0) {
        return;  // no alpha test
    }
    const float2 uv = input.uv * uvTile.xy + input.uv.yx * float2(extra.x, extra.y) + uvTile.zw;
    const float texelAlpha = extra.z > 0.5 ? baseTexture.Sample(baseSampler, uv).a : 1.0;
    if (color.w * input.alpha * texelAlpha < extra.w) {
        discard;
    }
}
