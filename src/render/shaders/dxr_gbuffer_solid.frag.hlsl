// M6 native D3D12: the geometry pre-pass pixel shader for surfaces without holes (ps_6_0, entry
// main): dxr_gbuffer.frag without its texture reads and discards. The scene's opaque list is mostly
// solid walls, floors and objects whose materials carry neither a wall mask nor an alpha test, so the
// pre-pass binds this and skips both texture samples per pixel.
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
    const float length2 = dot(input.normal, input.normal);
    const float3 n = length2 > 1e-12 ? input.normal * rsqrt(length2) : float3(0.0, 0.0, 1.0);
    const bool mirror = gi.z > 0.5;
    const bool cube = envCube.w > 0.5;
    // T17: a glossy specular material (no environment cube, not a mirror) reflects the traced scene,
    // at a weight from its specular coefficient and highlight tightness (power 8 and up).
    const float specMax = max(specular.r, max(specular.g, specular.b));
    const float specSmooth = saturate((specular.w - 2.0) / 22.0);
    const bool spec = specular.w >= 8.0 && specMax > 0.0 && extra.w <= 0.0;  // T18 lean: no cut-out foliage rays
    const float3 specWeight = saturate(specular.rgb * (specSmooth * 0.8));
    PSOut o;
    o.normal = float4(n, mirror || cube || spec ? 1.0 : 0.0);
    o.reflect = float4(mirror ? float3(1.0, 1.0, 1.0) : cube ? envCube.rgb : specWeight, 0.0);
    return o;
}
