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
    // The rest of the shared DxrMaterial layout after specular: the water constants (not read here)
    // and the T20 (M7) optional PBR metadata, declared in full so the PBR fields land at their offset.
    float4 aoInfo;
    float4 waterMode;
    float4 waterLight;
    float4 waterMoon;
    float4 waterView;
    float4 waterModel[4];    // the instance's placement, four rows (only water shaders read it)
    float4 pbr0;           // T20: rgb albedo multiplier, w roughness (0 = faithful default: no jitter)
    float4 pbr1;           // T20: x metallic, y dielectric IOR, z emission scale (scene shader), w unused
    float4 pbr2;           // T20: x opacity multiplier (blended draws only; not read here), y cutoff override, z unused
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
    // T20 (M7): optional PBR metadata. Defaults are identity â€” albedo (1,1,1), roughness 0 (no
    // jitter), metallic 0, IOR 1.5 (F0 0.04) â€” so the weight and normal are exactly the faithful
    // ones. Metallic moves the reflection weight to the albedo (F0); IOR scales the dielectric F0
    // relative to 0.04; roughness widens the reflected cone by alpha = roughness^2.
    const float3 pbrAlbedo = pbr0.rgb;
    const float pbrRough = pbr0.w;
    const float pbrMetal = saturate(pbr1.x);
    const float f0d = (pbr1.y - 1.0) / (pbr1.y + 1.0);
    const float f0Scale = (f0d * f0d) / 0.04;
    const float3 specWeight = saturate(saturate(specular.rgb * (specSmooth * 0.8)) * f0Scale * (1.0 - pbrMetal) + pbrAlbedo * pbrMetal);
    const float3 cubeWeight = saturate(envCube.rgb * f0Scale * (1.0 - pbrMetal) + pbrAlbedo * pbrMetal);
    PSOut o;
    float3 nOut = n;
    if (pbrRough > 0.0 && (mirror || cube || spec)) {
        // Rough reflection: jitter the stored normal inside a disk of slope roughness^2, hashed per
        // pixel (one ray per pixel; the grain is M8's to denoise).
        const uint2 px = (uint2)input.position.xy;
        const float h1 = frac(52.9829189 * frac(dot(float2(px), float2(0.06711056, 0.00583715))));
        const float h2 = frac(h1 * 61.7 + 0.371);
        const float rad = sqrt(h1);
        const float ang = 6.2831853 * h2;
        const float3 axis = abs(n.z) < 0.99 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
        const float3 t1 = normalize(cross(n, axis));
        const float3 t2 = cross(n, t1);
        const float alpha = pbrRough * pbrRough;
        nOut = normalize(n + (t1 * (rad * cos(ang)) + t2 * (rad * sin(ang))) * alpha);
    }
    o.normal = float4(nOut, mirror || cube || spec ? 1.0 : 0.0);
    o.reflect = float4(mirror ? float3(1.0, 1.0, 1.0) : cube ? cubeWeight : specWeight, 0.0);
    return o;
}
