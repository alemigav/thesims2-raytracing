// M6/M5.7 follow-up (T14): native D3D12 water surface shader (ps_6_0, entry main) for pond water
// (waterOnTerrain) and pool water (PoolWaterSurfaceMaterial). Drawn in the blended pass with the
// scene vertex shader and root signature; the reflection itself comes from ray tracing: the water
// G-buffer shader (dxr_water_gbuffer.frag) marks these pixels reflective with their surface normal
// and reflection scale, and the shared GI reflection pass + dxr_composite add the reflection on top
// of this base colour (path-tracing-compatible split: this shader only draws the non-reflected part).
//
// Pond: premultiplied colour for a ONE / 1-SRC_ALPHA blend — the two sliding ripple images
// multiplied by 0.3 (as pond.frag), see-through by the vertex alpha; the ray-traced reflection
// takes the place of the sky cube's reflection times the texture light (scale (1 - 0.3) * a * light).
// Ice: the frozen pond's two ice pictures added at 5 and 17 tiles, nearly opaque.
// Pool: straight alpha for a SRC_ALPHA / 1-SRC_ALPHA blend — waves and four scrolling bump samples
// (as pool.vert/frag), alpha from how straight the view looks down on the water (plus murk), the
// tint added and the sun's highlight; the reflection replaces the mirror image at alpha weight.
Texture2D<float4> ripple0 : register(t0, space0);    // pond ripple 0; pool: the bump map (t2 below)
SamplerState baseSampler : register(s0, space0);
Texture2D<float4> ripple1 : register(t2, space0);    // pond ripple 1
SamplerState normalSampler : register(s2, space0);

cbuffer Material : register(b1) {
    float4 color;
    float4 sunDirection;
    float4 lightMap;
    float4 uvTile;
    float4 emissive;
    float4 extra;
    float4 pixelLightColors[3];
    float4 extra2;
    float4 sunSplit;
    float4 sunWorld;
    float4 wallMask;
    float4 envCube;
    float4 gi;
    float4 specular;     // T17: rgb specular coefficient, w power (not read here)
    float4 aoInfo;
    float4 waterMode;    // x: 1 pond, 2 pool; y: 1 pond ice; w: 1 when water
    float4 waterLight;   // pond: the outdoors' texture light rgb; pool: the sun's colour rgb
    float4 waterMoon;    // pond: the night colour rgb, w: moonlit factor; pool: xyz toward the sun
    float4 waterView;    // xyz: the camera's position, w: the lot's time in seconds
    float4 waterModel[4];  // the instance's placement (rows; the last row is 0,0,0,1)
};

// The same input signature as the scene pixel shader (the scene vertex shader's output registers).
struct PSInput {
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
    float3 lightVector0 : TEXCOORD9;
    float3 lightVector1 : TEXCOORD10;
    float3 lightVector2 : TEXCOORD11;
    float4 sunShare : TEXCOORD12;
    bool front : SV_IsFrontFace;
};

float brightness(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float4 main(PSInput input) : SV_Target {
    const float3x3 m3 = float3x3(waterModel[0].xyz, waterModel[1].xyz, waterModel[2].xyz);
    const float3 translation = float3(waterModel[0][3], waterModel[1][3], waterModel[2][3]);
    const float time = waterView.w;
    const uint mode = (uint)(waterMode.x + 0.5);

    if (mode == 1) {
        // Pond water (pond.vert / pond.frag): the two ripple pictures slide along u in a sine.
        const float slide = 0.5 + 0.5 * sin(time * 6.2831853 * 0.04);
        float2 r0 = (input.uv + float2(slide, 0)) * 0.25;
        float2 r1 = (input.uv + float2(1 - slide, 0)) * 0.25;
        if (waterMode.y > 0.5) {
            // Frozen pond: the ice pictures lie still on the world at 5 and 17 tiles.
            const float3 fine = ripple0.Sample(baseSampler, input.world.xy / 5.0).rgb;
            const float3 coarse = ripple1.Sample(normalSampler, input.world.xy / 17.0).rgb;
            const float3 tint = float3(0.45, 0.45, 0.5) * waterLight.rgb;
            const float3 ice = saturate((fine + coarse) * tint);
            const float kIce = 0.95;
            return float4(ice * kIce, kIce);
        }
        const float3 ripples = ripple0.Sample(baseSampler, r0).rgb * ripple1.Sample(normalSampler, r1).rgb;
        const float3 rippled = lerp(ripples, brightness(ripples) * waterMoon.rgb, waterMoon.w);
        const float a = saturate(input.alpha);
        const float kRipple = 0.3;
        return float4(kRipple * rippled, 1 - (1 - kRipple) * (1 - a));
    }

    if (mode == 2) {
        // Pool water (pool.vert / pool.frag).
        const float kRepeatX = 5.0, kRepeatY = 6.0, kWaveHeight = 0.01, kWaveSpeed = 3.0;
        const float3 localPos = mul(transpose(m3), input.world - translation);
        const float4 at = float4(localPos.xy, localPos.z - 2.75, time);
        const float phaseX = dot(at, float4(kRepeatX, 0, kWaveHeight, kWaveSpeed));
        const float phaseY = dot(at, float4(0, kRepeatY, kWaveHeight, kWaveSpeed));
        const float lift = sin(phaseX) * kWaveHeight + sin(phaseY) * kWaveHeight;
        const float3 localLift = localPos + float3(0, 0, lift);
        const float murk = color.a;
        const float3 baseNormalLocal = normalize(mul(transpose(m3), normalize(input.normal)));
        const float2 tilt = murk > 0 ? float2(0, 0) : float2(-kRepeatX * kWaveHeight, -kRepeatY * kWaveHeight);
        const float3 nLocal = normalize(baseNormalLocal + float3(cos(phaseY) * tilt, 0));
        const float3 toEyeLocal = normalize(mul(transpose(m3), normalize(waterView.xyz - input.world)));
        const float3 lightLocal = normalize(mul(transpose(m3), normalize(waterMoon.xyz)));
        const float3 half_ = normalize(toEyeLocal + lightLocal);
        const float3 specular = saturate(waterLight.rgb * pow(abs(dot(nLocal, half_)), 50.0) * waterLight.w * waterLight.rgb * 0.5);
        const float3 sum = ripple1.Sample(normalSampler, localLift.xy * 0.05 + fmod(time, 100.0) * 0.005 * 2).xyz +
                           ripple1.Sample(normalSampler, localLift.xy * 0.1 + fmod(time, 100.0) * 0.005 * 4).xyz +
                           ripple1.Sample(normalSampler, localLift.xy * 0.35 + fmod(time, 100.0) * 0.005 * 2).xyz +
                           ripple1.Sample(normalSampler, localLift.xy * 0.6 + fmod(time, 100.0) * 0.005).xyz;
        const float3 ripple = normalize(2 * sum - 4) * float3(0.1, 0.1, 1);
        const float facing = 1 - max(dot(toEyeLocal, ripple), 0);
        float alpha = max(0.2 + 0.8 * pow(facing, 5), 0);
        alpha = lerp(alpha, 1, murk * 1.2);
        const float3 water = color.rgb * 2 * murk + color.rgb * (1 - murk);
        return float4(saturate(water + specular), saturate(alpha));
    }

    if (mode == 3) {
        // Neighborhood water sheet (T19): it has no colour of its own; premultiplied ONE / 1-SRC_ALPHA
        // keeps what is below scaled by (1 - strength) and the composite adds the ray-traced
        // reflection at reflection tint * strength (see dxr_water_gbuffer). waterLight: rgb is that
        // tint, its w the reflection strength.
        return float4(0.0, 0.0, 0.0, saturate(waterLight.w));
    }

    if (mode == 4) {
        // Pool-style sea (T19: lotSkirtSea / neighborhood sea, sea.vert + sea.frag): the sea's own
        // small waves and four scrolling bump samples, the tint added, and see-through by how
        // straight the view looks down on it (from the bump ripple in the tangent frame), the mesh's
        // uv.x (see-through by water depth, as the game's sea vertex data has it) plus the scale's
        // opacity, scaled by the vertex alpha. Straight alpha for the pool base pipeline; the
        // ray-traced reflection replaces the mirror image at weight scale.rgb * alpha (see
        // dxr_water_gbuffer). waterLight.rgb: tint; waterMoon.rgb: mirror scale, its w: opacity add.
        const float kRx = 5.0, kRy = 6.0, kH = 0.001, kSp = 3.0;
        const float4 at = float4(mul(transpose(m3), input.world - translation), time);
        const float lift = sin(dot(at, float4(kRx, 0.0, kH, kSp))) * kH;
        const float phaseY = dot(at, float4(0.0, kRy, kH, kSp));
        const float3 local = float3(at.xy, at.z + lift + sin(phaseY) * kH);
        const float3 localNormal = normalize(mul(transpose(m3), normalize(input.normal)));
        const float3 nLocal = normalize(localNormal + float3(cos(phaseY) * -float2(kRx * kH, kRy * kH), 0.0));
        const float3 toEyeLocal = normalize(mul(transpose(m3), normalize(waterView.xyz - input.world)));
        const float3 binormal = normalize(cross(nLocal, float3(1.0, 0.0, 0.0)));
        const float3 tangent = normalize(cross(binormal, nLocal));
        const float3 eyeTS = float3(dot(tangent, toEyeLocal), dot(binormal, toEyeLocal), dot(nLocal, toEyeLocal));
        const float2 slide = fmod(time, 100.0) * 0.005;
        const float2 base = local.xy * 0.05;
        const float3 sum = ripple1.Sample(normalSampler, base * 0.01 + slide * 2.0).xyz + ripple1.Sample(normalSampler, base + slide * 2.5).xyz +
                           ripple1.Sample(normalSampler, base - slide * 2.3).xyz + ripple1.Sample(normalSampler, base * 0.1 + slide * 1.5).xyz;
        const float3 ripple = normalize(2.0 * sum - 4.0);
        const float facing = 1.0 - max(dot(normalize(eyeTS), ripple), 0.0);
        const float reflAlpha = max(0.1 + 0.9 * pow(facing, 0.5), 0.0) * 0.5;
        const float alpha = saturate(reflAlpha + input.uv.x + waterMoon.w) * saturate(input.alpha);
        return float4(saturate(waterLight.rgb), alpha);
    }

    return float4(0, 0, 0, 1);
}
