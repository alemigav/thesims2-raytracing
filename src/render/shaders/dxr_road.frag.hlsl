// A neighborhood road, as the game's road material draws it: the road texture (its alpha blending
// it over the terrain), times the terrain's light map at the same spot.

#include "sdl_gpu.hlsli"

#ifdef GL2
COMBINED Texture2D<float4> roads : register(t0, space2);  // OpenGL 2 has no texture arrays: one road texture per draw
#else
COMBINED Texture2DArray<float4> roads : register(t0, space2);
#endif
COMBINED SamplerState roadSampler : register(s0, space2);
COMBINED Texture2D<float4> lightMap : register(t1, space2);
COMBINED SamplerState lightSampler : register(s1, space2);

// P0.3 native receiver: roads sample the frame's ambient visibility (t5) and ray sun mask (t6).
Texture2D<float4> aoTexture : register(t5, space2);
Texture2D<float> sunTexture : register(t6, space2);
cbuffer Visibility : register(b1, space3) {
    float4 visibility;   // x: AO strength (0 off), y: AO buffer is half size, z: 1 when the sun mask holds ray visibility, w: unused
};

cbuffer Road : register(b0, space3) {
    float lightMapSize;  // world units the light map covers
};

struct Input {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    float textureLayer : TEXCOORD1;
    float2 ground : TEXCOORD2;
};

float4 main(Input input) : SV_Target {
#ifdef GL2
    float4 color = roads.Sample(roadSampler, input.uv);
#else
    float4 color = roads.Sample(roadSampler, float3(input.uv, round(input.textureLayer)));
#endif
    color.rgb *= lightMap.Sample(lightSampler, input.ground / lightMapSize).rgb;
    // P0.3 native receiver visibility: ambient occlusion and, when traced, sun visibility.
    if (visibility.x > 0.0) {
        const int2 ap = int2(input.position.xy);
        const int2 aoPixel = visibility.y > 0.5 ? (ap >> 1) : ap;
        const float aoVis = aoTexture.Load(int3(aoPixel, 0)).r;
        color.rgb *= max(pow(aoVis, visibility.x), 0.05);
    }
    if (visibility.z > 0.5) {
        color.rgb *= lerp(0.45, 1.0, sunTexture.Load(int3(int2(input.position.xy), 0)));
    }
    return color;
}
