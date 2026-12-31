// M5.6 native D3D12 raster: scene pixel shader (ps_6_0, entry main).
// A texture-less flat pass that proves transforms, depth and the FramePlan draw lists in-game: the
// material's colour (times the vertex colour when the primitive has its own) lit by the draw's
// ambient light and its directional lights. Textures, light maps, normal maps, shadows and the
// blended/effect passes come later; see docs/native-raster-m56.md.
cbuffer Draw : register(b0) {
    row_major float4x4 viewProjection;
    row_major float4x4 model;
    float4 color;
    float4 ambient;
    float4 sunDirection;
    float4 lightDirections[8];
    float4 lightColors[8];
    float4 eye;
    float4 flags;
};

struct VSOutput {
    float4 position : SV_Position;
    float3 normal : NORMAL;
    float2 uv : TEXCOORD0;
    float3 vcolor : COLOR0;
    float alpha : TEXCOORD1;
    float3 world : TEXCOORD2;
};

float4 main(VSOutput i) : SV_Target {
    float3 base = color.rgb;
    if (flags.y > 0.5) {
        base *= i.vcolor;
    }
    if (flags.x > 0.5) {
        return float4(saturate(base), 1.0);
    }
    float3 n = normalize(i.normal);
    const float3 viewDir = normalize(eye.xyz - i.world);
    if (dot(n, viewDir) < 0.0) {
        n = -n;  // two-sided shading for the flat pass
    }
    float3 light = max(ambient.rgb, 0.0);
    for (int k = 0; k < 8; ++k) {
        const float3 L = lightDirections[k].xyz;
        const float3 C = lightColors[k].rgb;
        if (dot(L, L) > 1e-8) {
            light += C * saturate(dot(n, normalize(L)));
        }
    }
    return float4(saturate(base * light), 1.0);
}
