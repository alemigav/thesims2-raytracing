// M5.7/M5.8 native D3D12 raster: scene vertex shader (vs_6_0, entry main).
// A port of scene.vert.hlsl + object_light.hlsli to the native cbuffer set: MeshPack's 17-float
// vertex in (position, normal, uv, alpha, light uv, colour, tangent), the game's per-vertex object
// lighting (gameLight), the per-pixel light vectors in tangent space, reflected view, specular and
// the sun's share of the vertex light (M5.8) out.
// Skinning, morphs, eyes, cel shading, swing and the snow fields are not ported yet (see
// docs/native-raster-m57.md).
cbuffer Frame : register(b0) {
    row_major float4x4 viewProjection;  // applied to column vectors
    row_major float4x4 model;           // the instance's placement
    float4 ambient;                     // w: 1 when lit as the game lights objects, 3 as its lot skirt
    float4 lightDirections[8];          // toward each light, w: a point light's range squared (0: directional)
    float4 lightColors[8];              // w: 1 when the light adds highlights
    float4 lightPositions[8];           // a point light's position, w: its falloff (1 for the sun)
    float4 lightCones[8];               // a spot light's cone edge and soft width, z: 1 for a spot, w: see towardLight
    float4 thumbnail;                   // rgb: diffuse for a family thumbnail, w: its scale
    float4 pixelLights;                 // per-pixel lights (whole numbers)
    float4 eye;                         // xyz: the camera's position
    float4 specular;                    // rgb: the material's specular scale, w: its power (0: none)
    float4 cel;                         // cel shading (unused here)
    float4 celLight;
    float4 celHalf;                     // w: the material's depth offset
    float4 swing;                       // x: scene::Swing's kind plus 1 (0: none)
};

#include "object_light.hlsli"

struct VSInput {
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 uv : TEXCOORD0;
    float alpha : TEXCOORD1;
    float2 lightUv : TEXCOORD2;
    float3 vcolor : COLOR0;
    float3 tangent : TANGENT;
};

struct VSOutput {
    float4 position : SV_Position;
    float3 normal : NORMAL;
    float2 uv : TEXCOORD0;
    float3 world : TEXCOORD1;
    float alpha : TEXCOORD2;
    float4 light : TEXCOORD3;
    float2 lightUv : TEXCOORD4;
    float3 vcolor : TEXCOORD5;
    float3 reflection : TEXCOORD6;
    float3 specular : TEXCOORD7;
    float3 skirtSun : TEXCOORD8;
    float3 lightVector0 : TEXCOORD9;   // toward each per-pixel light, in the vertex's tangent space
    float3 lightVector1 : TEXCOORD10;
    float3 lightVector2 : TEXCOORD11;
    float4 sunShare : TEXCOORD12;      // rgb: the sun's part of `light`, w: the lamps' share of `specular`
};

VSOutput main(VSInput input) {
    VSOutput output;
    const float4 world = mul(model, float4(input.position, 1.0));
    output.position = mul(viewProjection, world);
    // cel.x > 1.5 (a cel outline) pushes the vertex out along its normal and back in depth.
    if (cel.x > 1.5) {
        output.position.z -= cel.y * output.position.w;
    }
    output.position.z += celHalf.w * output.position.w;
    output.normal = mul((float3x3)model, input.normal);
    output.uv = input.uv;
    output.world = world.xyz;
    output.alpha = input.alpha;
    output.lightUv = input.lightUv;
    output.vcolor = input.vcolor;
    output.light = gameLight(output.normal, world.xyz);
    output.skirtSun = ambient.w > 2.5 ? skirtSunLight(output.normal, world.xyz) : float3(input.position.xy, input.normal.z);
    output.reflection = reflectedView(output.normal, world.xyz);
    const float4 shine = gameSpecular(output.normal, output.reflection, world.xyz, output.light.w);
    output.specular = cel.x > 0.5 ? celShadeLight(output.normal, world.xyz) : shine.rgb;
    output.sunShare = float4(sunShareLight(output.normal, world.xyz), shine.w);
    // As scene.vert.hlsl's pixelLightVectors: each light lit per pixel, in the tangent space of the
    // (unnormalized) tangent and its binormal, times how much of the light gets there.
    const float3 n = normalize(output.normal);
    const float3 t = mul((float3x3)model, input.tangent);
    const float3 b = cross(t, n);
    output.lightVector0 = tangentLight(0, n, t, b, world.xyz);
    output.lightVector1 = tangentLight(1, n, t, b, world.xyz);
    output.lightVector2 = tangentLight(2, n, t, b, world.xyz);
    return output;
}
