// M6/M5.7 follow-up (T14): the water G-buffer shader (ps_6_0, entry main). Drawn over the pond
// and pool water surfaces into the two G-buffer targets right after the opaque geometry pre-pass
// (depth test on, depth write off), so the shared GI reflection pass traces one mirror ray per
// water pixel with the water's normal and the composite adds that reflection over the water base
// colour scaled by the water's own reflection weight.
//   Target0: xyz the unit world-space water normal (flat up for ponds; waves and ripples for pools),
//            w 1 when the pixel reflects.
//   Target1: rgb the reflection's colour scale: pond (1 - 0.3) * vertex alpha * texture light;
//            pool the view-angle alpha (plus murk); ice ponds do not reflect (scale 0, flag 0).
Texture2D<float4> ripple0 : register(t0, space0);    // pond ripple 0
SamplerState baseSampler : register(s0, space0);
Texture2D<float4> ripple1 : register(t2, space0);    // pond ripple 1; pool: the bump map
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
    float4 waterMode;
    float4 waterLight;
    float4 waterMoon;
    float4 waterView;
    float4 waterModel[4];
};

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

struct PSOut {
    float4 normal : SV_Target0;
    float4 reflect : SV_Target1;
};

PSOut main(PSInput input) {
    const float3x3 m3 = float3x3(waterModel[0].xyz, waterModel[1].xyz, waterModel[2].xyz);
    const float3 translation = float3(waterModel[0][3], waterModel[1][3], waterModel[2][3]);
    const float time = waterView.w;
    const uint mode = (uint)(waterMode.x + 0.5);
    PSOut o;
    o.normal = float4(0, 0, 1, 0);
    o.reflect = float4(0, 0, 0, 0);

    if (mode == 1) {
        // Pond: flat water; the reflection is the sky or scene reflected off the surface normal.
        const float3 up = normalize(mul(m3, float3(0.0, 0.0, 1.0)));
        const bool ice = waterMode.y > 0.5;
        const float a = saturate(input.alpha);
        const float kRipple = 0.3;
        const float weight = ice ? 0.0 : (1 - kRipple) * a;
        o.normal = float4(up, ice ? 0.0 : 1.0);
        o.reflect = float4(weight * waterLight.rgb, 0.0);
        return o;
    }

    if (mode == 2) {
        // Pool: the wave normal plus the bump map's ripple, and the view-angle alpha.
        const float kRepeatX = 5.0, kRepeatY = 6.0, kWaveHeight = 0.01, kWaveSpeed = 3.0;
        const float3 localPos = mul(transpose(m3), input.world - translation);
        const float4 at = float4(localPos.xy, localPos.z - 2.75, time);
        const float phaseY = dot(at, float4(0, kRepeatY, kWaveHeight, kWaveSpeed));
        const float lift = sin(dot(at, float4(kRepeatX, 0, kWaveHeight, kWaveSpeed))) * kWaveHeight + sin(phaseY) * kWaveHeight;
        const float3 localLift = localPos + float3(0, 0, lift);
        const float murk = color.a;
        const float3 baseNormalLocal = normalize(mul(transpose(m3), normalize(input.normal)));
        const float2 tilt = murk > 0 ? float2(0, 0) : float2(-kRepeatX * kWaveHeight, -kRepeatY * kWaveHeight);
        const float3 sum = ripple1.Sample(normalSampler, localLift.xy * 0.05 + fmod(time, 100.0) * 0.005 * 2).xyz +
                           ripple1.Sample(normalSampler, localLift.xy * 0.1 + fmod(time, 100.0) * 0.005 * 4).xyz +
                           ripple1.Sample(normalSampler, localLift.xy * 0.35 + fmod(time, 100.0) * 0.005 * 2).xyz +
                           ripple1.Sample(normalSampler, localLift.xy * 0.6 + fmod(time, 100.0) * 0.005).xyz;
        const float3 ripple = normalize(2 * sum - 4) * float3(0.1, 0.1, 1);
        const float3 nLocal = normalize(baseNormalLocal + float3(cos(phaseY) * tilt, 0) + float3(ripple.xy, 0) * 0.5);
        const float3 nWorld = normalize(mul(m3, nLocal));
        const float3 toEyeLocal = normalize(mul(transpose(m3), normalize(waterView.xyz - input.world)));
        const float facing = 1 - max(dot(toEyeLocal, ripple), 0);
        float alpha = max(0.2 + 0.8 * pow(facing, 5), 0);
        alpha = lerp(alpha, 1, murk * 1.2);
        o.normal = float4(nWorld, 1.0);
        // T20 fix: the reflection weight is a scalar for all three colour channels (it used to be
        // written to the red channel alone, so the composite added only the red part of the traced
        // pool reflection — the red/mauve wavy cast over pools).
        const float reflectWeight = alpha * (1 - murk);
        o.reflect = float4(reflectWeight, reflectWeight, reflectWeight, 0.0);
        return o;
    }

    if (mode == 3) {
        // Neighborhood water sheet (T19): flat up; the reflection is scaled by tint * strength.
        const float3 up = normalize(mul(m3, float3(0.0, 0.0, 1.0)));
        o.normal = float4(up, 1.0);
        o.reflect = float4(waterLight.rgb * waterLight.w, 0.0);
        return o;
    }

    if (mode == 4) {
        // Pool-style sea (T19, sea.vert / sea.frag): the wave-tilted normal plus half the bump
        // ripple for the reflection, and the reflection's weight = mirror scale * the water's alpha
        // (tangent-frame facing against the ripple, the mesh's uv.x depth see-through plus the
        // scale's opacity, times the vertex fade).
        const float kRx = 5.0, kRy = 6.0, kH = 0.001, kSp = 3.0;
        const float4 at = float4(mul(transpose(m3), input.world - translation), time);
        const float lift = sin(dot(at, float4(kRx, 0.0, kH, kSp))) * kH;
        const float phaseY = dot(at, float4(0.0, kRy, kH, kSp));
        const float3 local = float3(at.xy, at.z + lift + sin(phaseY) * kH);
        const float3 localNormal = normalize(mul(transpose(m3), normalize(input.normal)));
        const float3 nWave = normalize(localNormal + float3(cos(phaseY) * -float2(kRx * kH, kRy * kH), 0.0));
        const float3 toEyeLocal = normalize(mul(transpose(m3), normalize(waterView.xyz - input.world)));
        const float2 slide = fmod(time, 100.0) * 0.005;
        const float2 base = local.xy * 0.05;
        const float3 sum = ripple1.Sample(normalSampler, base * 0.01 + slide * 2.0).xyz + ripple1.Sample(normalSampler, base + slide * 2.5).xyz +
                           ripple1.Sample(normalSampler, base - slide * 2.3).xyz + ripple1.Sample(normalSampler, base * 0.1 + slide * 1.5).xyz;
        const float3 ripple = normalize(2.0 * sum - 4.0);
        const float3 binormal = normalize(cross(nWave, float3(1.0, 0.0, 0.0)));
        const float3 tangent = normalize(cross(binormal, nWave));
        const float3 eyeTS = float3(dot(tangent, toEyeLocal), dot(binormal, toEyeLocal), dot(nWave, toEyeLocal));
        const float facing = 1.0 - max(dot(normalize(eyeTS), ripple), 0.0);
        const float reflAlpha = max(0.1 + 0.9 * pow(facing, 0.5), 0.0) * 0.5;
        const float alpha = saturate(reflAlpha + input.uv.x + waterMoon.w) * saturate(input.alpha);
        const float3 nLocal = normalize(nWave + float3(ripple.xy, 0.0) * 0.5);
        o.normal = float4(normalize(mul(m3, nLocal)), 1.0);
        o.reflect = float4(waterMoon.rgb * alpha, 0.0);
        return o;
    }

    return o;
}
