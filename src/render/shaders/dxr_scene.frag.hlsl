// M5.7/M5.8 native D3D12 raster: scene pixel shader (ps_6_0, entry main).
// A port of the parts of scene.frag.hlsl the opaque/layered pass needs: the base texture through
// shownUv, the material colour, vertex colour and alpha, alpha cutoff (alpha-tested cutouts),
// alpha replicate, texture use, the light-map path for floors and walls, unlit, the vertex-lit
// (object) path with the per-pixel normal-mapped lights, the sky-and-sun fallback, per-vertex
// specular and emissive â€” the ray-traced sun visibility from the frame's sun mask (M5.8), applied
// as scene.frag.hlsl applies the sun map's: removing the sun's share where it is blocked â€” a wall's
// door and window mask: a hole where the mask's alpha is below half (M5.8 follow-up) â€” and (M6) the
// ray-traced ambient occlusion (multiplying the diffuse light). The ray-traced reflection is added
// afterwards by dxr_composite.frag (scaled by the surface's reflection scale), so a mirror glass is
// drawn black here and shows its reflection alone.
// Not ported yet: lamp and Sim projected shadows, environment cube *textures*, ground bounce,
// caustics, skirt lamps, cel shading, snow, underwater haze, highlight, skin light, the light-map
// fade-from texture and the simLighting branch (see docs/native-raster-m57.md).
Texture2D<float4> baseTexture : register(t0, space0);
SamplerState baseSampler : register(s0, space0);
Texture2D<float4> lightMapTexture : register(t1, space0);
SamplerState lightMapSampler : register(s1, space0);
Texture2D<float4> normalTexture : register(t2, space0);
SamplerState normalSampler : register(s2, space0);
Texture2D<float> sunMaskTexture : register(t3, space0);  // M5.8: sun visibility per pixel (1 lit, 0 shadowed)
Texture2D<float4> maskTexture : register(t4, space0);    // a wall's door or window mask (white when none)
Texture2D<float4> aoTexture : register(t5, space0);      // M6/P0.2: temporally accumulated ambient visibility in .r (1 = open)

cbuffer Material : register(b1) {
    float4 color;          // the material's diffuse, alpha in w
    float4 sunDirection;   // xyz: toward the sun (the view's), w: the scene::Material::TextureUse
    float4 lightMap;       // x: gain (0: none), y: 1 to leave the material's colour out, z: 1 for the lot's terrain multiply
    float4 uvTile;         // the texture coordinates times xy plus zw
    float4 emissive;       // rgb: added to the light before the texture, w: 1 when on
    float4 extra;          // x: cameraUp.w, y: cameraForward.w (turning textures), z: 1 when textured, w: alpha cutoff
    float4 pixelLightColors[3];  // the colours of the lights lit per pixel; w: 1 when the light is the sun
    float4 extra2;         // x: 1 when unlit, y: alpha replicate, z: how many lights are lit per pixel, w: 1 with a normal map
    float4 sunSplit;       // rgb: the sun's light in the light map, w: 1 here, 2 a neighbor's ground, 3 a thing in a room
    float4 sunWorld;       // xyz: toward the sun (Shadows::toSun), w: 1 when ray-traced sun shadows are drawn this frame
    float4 wallMask;       // x: 1 when a wall mask cuts it, y: 1 when the mask runs the other way along u
    float4 envCube;        // rgb: the environment cube's colour scale, w: 1 when the material reflects it
    float4 gi;             // x: AO strength (0: off), y: reflections drawn, z: 1 for a mirror glass
    float4 specular;       // T17: rgb the material's specular coefficient, w its power (0 when none)
    float4 aoInfo;         // xy: 1 / (the full target's width and height), z: 1 when the AO buffer is half size (bilinear upsample)
    // T14â€“T19 water constants (not read by the scene shader; declared so the fields below sit at their offset).
    float4 waterMode;
    float4 waterLight;
    float4 waterMoon;
    float4 waterView;
    float4 waterModel[4];    // the instance's placement, four rows (only water shaders read it)
    // T20 (M7): optional PBR metadata (docs/materials-m7.md). Identity when no sidecar names the
    // material: albedo (1,1,1), metallic 0, emission scale 1 â€” the faithful default look.
    float4 pbr0;           // rgb: albedo multiplier on the diffuse colour and texture; w: roughness (reflection path only)
    float4 pbr1;           // x: metallic 0..1 (diffuse fades out); y: dielectric IOR (reflection path only); z: emission scale
    float4 pbr2;           // x: opacity multiplier on the alpha (cut-out test); y: cutoff override (applied by the renderer to extra.w); z: unused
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

// The texture coordinates as the material shows them: scaled, optionally turned, and offset.
float2 shownUv(float2 uv) {
    return uv * uvTile.xy + uv.yx * float2(extra.x, extra.y) + uvTile.zw;
}

// The light of the lights lit per pixel, as scene.frag.hlsl's normalMappedLight: the normal from the
// normal map (normalized, straight out without one) against each light's tangent-space vector,
// clamped, times the light's colour. The sun's light (pixelLightColors w = 1) is scaled by how much
// of the sun reaches this pixel (M5.8).
float3 normalMappedLight(PSInput input, float2 uv, float sunSeen, bool sunOn) {
    const float3 n = extra2.w > 0.5 ? normalize(normalTexture.Sample(normalSampler, uv).xyz * 2 - 1) : float3(0, 0, 1);
    const float sunPerLight = sunOn ? sunSeen : 1.0;
    float3 sum = saturate(dot(n, input.lightVector0)) * pixelLightColors[0].rgb * (pixelLightColors[0].w > 0.5 ? sunPerLight : 1.0);
    if (extra2.z > 1.5) {
        sum += saturate(dot(n, input.lightVector1)) * pixelLightColors[1].rgb * (pixelLightColors[1].w > 0.5 ? sunPerLight : 1.0);
    }
    if (extra2.z > 2.5) {
        sum += saturate(dot(n, input.lightVector2)) * pixelLightColors[2].rgb * (pixelLightColors[2].w > 0.5 ? sunPerLight : 1.0);
    }
    return sum;
}

float4 main(PSInput input) : SV_Target {
    const float2 uv = shownUv(input.uv);
    // As the game's walls (scene.frag.hlsl): a hole where the mask's alpha is below half. The mask is
    // sampled with s1, the clamped anisotropic sampler, as scene.frag.hlsl samples it with its
    // clamped mask sampler.
    if (wallMask.x > 0.5) {
        const float2 maskUv = float2(wallMask.y > 0.5 ? 1 - uv.x : uv.x, uv.y);
        if (maskTexture.Sample(lightMapSampler, maskUv).a < 0.5) {
            discard;
        }
    }
    // M5.8: how much of the sun reaches the surface this pixel shows (from the ray-traced sun mask).
    const bool sunOn = sunWorld.w > 0.5;
    const float sunSeen = sunOn ? sunMaskTexture.Load(int3(int2(input.position.xy), 0)) : 1.0;
    // M6: the ray-traced ambient visibility (denoised by dxr_ao_blur, darkening the diffuse light by
    // visibility^strength, as the game's Ambient Occlusion option darkens corners). At half size the
    // AO buffer is upsampled with the clamped bilinear sampler (s1).
    const int2 pixel = int2(input.position.xy);
    float aoVis = 1.0;
    if (gi.x > 0.0) {
        aoVis = aoInfo.z > 0.5 ? aoTexture.SampleLevel(lightMapSampler, (float2(pixel) + 0.5) * aoInfo.xy, 0).r
                               : aoTexture.Load(int3(pixel, 0)).r;
    }
    const float ao = gi.x > 0.0 ? max(pow(aoVis, gi.x), 0.05) : 1.0;
    float4 texel = extra.z > 0.5 ? baseTexture.Sample(baseSampler, uv) : float4(1, 1, 1, 1);
    if (extra2.y > 0.5) {
        texel.rgb = texel.aaa;  // alphaReplicate
    }
    // scene::Material::TextureUse: 1 white, 2 white by facing, 3 fades along u.
    if (sunDirection.w > 2.5) {
        texel.rgb *= saturate(1 - uv.x);
    } else if (sunDirection.w > 0.5) {
        texel.rgb = float3(1, 1, 1);
    }
    float4 albedo = color * texel;
    albedo.rgb *= input.vcolor;
    // T20 (M7): optional PBR albedo multiplier (1,1,1 by default) and the diffuse share a metallic
    // material keeps (1 - metallic; 1 by default), applied to the lit paths below.
    albedo.rgb *= pbr0.rgb;
    const float pbrDiffuse = 1.0 - saturate(pbr1.x);
    albedo.a *= input.alpha * pbr2.x;  // T20: opacity multiplier (1 by default)
    if (albedo.a < extra.w) {
        discard;
    }
    // A mirror glass shows the ray-traced reflection added over it by dxr_composite.frag alone.
    if (gi.z > 0.5) {
        return float4(0, 0, 0, albedo.a);
    }
    // A lot's floor or wall: its texture (floors times the material's diffuse, walls alone) times
    // the light map times the material's gain, and no other light. The sun's share of the light map
    // is replaced by what the sun rays see (as scene.frag.hlsl does with its sun map).
    if (lightMap.x > 0) {
        const float3 base = lightMap.y > 0.5 && extra.z > 0.5 ? texel.rgb : albedo.rgb;
        const float4 map = lightMapTexture.Sample(lightMapSampler, input.lightUv);
        float3 lit = map.rgb;
        if (sunOn && sunSplit.w > 0.5) {
            const float3 facingNormal = input.front ? input.normal : -input.normal;
            const float facing = saturate(dot(normalize(facingNormal), sunWorld.xyz));
            const float held = sunSplit.w > 1.5 ? map.a * map.a * facing : map.a;
            const float missing = sunSplit.w < 1.5 ? max(facing - held, 0) : 0;
            lit = max(lit - sunSplit.rgb * (held * (1 - sunSeen) - missing * sunSeen), 0);
        }
        float3 rgb;
        if (lightMap.z > 0.5) {
            rgb = base * saturate(lit * lightMap.x);
        } else {
            rgb = saturate(base * lit * lightMap.x);
        }
        return float4(rgb * ao * pbrDiffuse, albedo.a);
    }
    if (extra2.x > 0.5) {
        return albedo;
    }
    float3 rgb;
    if (input.light.w > 1.5) {
        // A family thumbnail: the texture times the light, which already holds the diffuse.
        rgb = (extra.z > 0.5 ? texel.rgb : color.rgb) * input.light.rgb;
        return float4(rgb, albedo.a);
    }
    if (sunOn && sunSplit.w > 2.5) {
        // A thing in a room whose lights hold no sun: the sun added as it comes in, where it reaches.
        const float3 facingNormal = input.front ? input.normal : -input.normal;
        const float facing = saturate(dot(normalize(facingNormal), sunWorld.xyz));
        if (facing > 0 && input.light.w > 0.5) {
            input.light.rgb += sunSplit.rgb * (facing * sunSeen);
        }
    } else if (sunOn && sunSplit.w > 0.5) {
        // Take the sun's share of the vertex light away where the rays don't see the sun.
        input.light.rgb = max(input.light.rgb - input.sunShare.rgb * (1 - sunSeen), 0);
    }
    if (input.light.w > 0.5) {
        const float3 pixel = extra2.z > 0.5 ? normalMappedLight(input, uv, sunSeen, sunOn) : float3(0, 0, 0);
        rgb = albedo.rgb * (input.light.rgb + pixel);
    } else {
        float3 n = normalize(input.normal);
        if (!input.front) {
            n = -n;  // two-sided surfaces light their back as a front
        }
        const float sky = lerp(0.45, 0.85, saturate(n.z * 0.5 + 0.5));
        const float sun = saturate(dot(n, sunDirection.xyz)) * 0.75;
        rgb = albedo.rgb * (sky + sun);
    }
    rgb *= ao * pbrDiffuse;
    rgb += input.specular * (sunOn ? lerp(sunSeen, 1, input.sunShare.w) : 1.0);
    if (emissive.w > 0.5) {
        rgb += emissive.rgb * pbr1.z * (extra.z > 0.5 ? baseTexture.Sample(baseSampler, uv).rgb : float3(1, 1, 1)) * input.vcolor;
    }
    return float4(rgb, albedo.a);
}
