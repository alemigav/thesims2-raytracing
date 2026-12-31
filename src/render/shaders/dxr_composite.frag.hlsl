// M6 follow-up: the reflection composite pixel shader (ps_6_0, entry main), drawn full-screen with
// additive blending over the scene (and under the UI sprites): adds the ray-traced reflection
// colour scaled by the surface's reflection scale where the G-buffer marked the pixel reflective
// (environment-cube materials with their env-cube colour, mirrors with 1). The scene shader leaves
// mirror pixels black, so a mirror shows the reflection alone.
Texture2D<float4> gbuffer : register(t0, space0);        // xyz: world normal, w: 1 when reflective
Texture2D<float4> gbufferScale : register(t1, space0);   // rgb: the reflection's colour scale
Texture2D<float4> reflection : register(t2, space0);     // rgb: ray-traced reflection colour

struct PSInput {
    float4 position : SV_Position;
};

float4 main(PSInput input) : SV_Target {
    const int2 px = int2(input.position.xy);
    if (gbuffer.Load(int3(px, 0)).w < 0.5) {
        discard;
    }
    const float3 scale = gbufferScale.Load(int3(px, 0)).rgb;
    const float3 colour = reflection.Load(int3(px, 0)).rgb;
    return float4(colour * scale, 0.0);
}
