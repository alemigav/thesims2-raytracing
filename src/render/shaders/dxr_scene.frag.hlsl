// M5.7 native D3D12 raster: scene pixel shader (ps_6_0, entry main).
// A port of the parts of scene.frag.hlsl the opaque/layered pass needs: the base texture through
// shownUv, the material colour, vertex colour and alpha, alpha cutoff (alpha-tested cutouts),
// alpha replicate, texture use, the light-map path for floors and walls, unlit, the vertex-lit
// (object) path with the per-pixel normal-mapped lights, the sky-and-sun fallback, per-vertex
// specular and emissive.
// Not ported yet: sun shadows (sunSplit/sunSeen), lamp and Sim projected shadows, environment
// cubes, ground bounce, caustics, skirt lamps, masks, cel shading, snow, underwater haze, highlight,
// skin light, the light-map fade-from texture and the simLighting branch (see docs/native-raster-m57.md).
Texture2D<float4> baseTexture : register(t0, space0);
SamplerState baseSampler : register(s0, space0);
Texture2D<float4> lightMapTexture : register(t1, space0);
SamplerState lightMapSampler : register(s1, space0);
Texture2D<float4> normalTexture : register(t2, space0);
SamplerState normalSampler : register(s2, space0);

cbuffer Material : register(b1) {
    float4 color;          // the material's diffuse, alpha in w
    float4 sunDirection;   // xyz: toward the sun, w: the scene::Material::TextureUse
    float4 lightMap;       // x: gain (0: none), y: 1 to leave the material's colour out, z: 1 for the lot's terrain multiply
    float4 uvTile;         // the texture coordinates times xy plus zw
    float4 emissive;       // rgb: added to the light before the texture, w: 1 when on
    float4 extra;          // x: cameraUp.w, y: cameraForward.w (turning textures), z: 1 when textured, w: alpha cutoff
    float4 pixelLightColors[3];  // the colours of the lights lit per pixel; w: 1 when the light is the sun
    float4 extra2;         // x: 1 when unlit, y: alpha replicate, z: how many lights are lit per pixel, w: 1 with a normal map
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
    bool front : SV_IsFrontFace;
};

// The texture coordinates as the material shows them: scaled, optionally turned, and offset.
float2 shownUv(float2 uv) {
    return uv * uvTile.xy + uv.yx * float2(extra.x, extra.y) + uvTile.zw;
}

// The light of the lights lit per pixel, as scene.frag.hlsl's normalMappedLight: the normal from the
// normal map (normalized, straight out without one) against each light's tangent-space vector,
// clamped, times the light's colour. Sun shadows are not drawn natively yet, so the sun always reaches.
float3 normalMappedLight(PSInput input, float2 uv) {
    const float3 n = extra2.w > 0.5 ? normalize(normalTexture.Sample(normalSampler, uv).xyz * 2 - 1) : float3(0, 0, 1);
    float3 sum = saturate(dot(n, input.lightVector0)) * pixelLightColors[0].rgb;
    if (extra2.z > 1.5) {
        sum += saturate(dot(n, input.lightVector1)) * pixelLightColors[1].rgb;
    }
    if (extra2.z > 2.5) {
        sum += saturate(dot(n, input.lightVector2)) * pixelLightColors[2].rgb;
    }
    return sum;
}

float4 main(PSInput input) : SV_Target {
    const float2 uv = shownUv(input.uv);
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
    albedo.a *= input.alpha;
    if (albedo.a < extra.w) {
        discard;
    }
    // A lot's floor or wall: its texture (floors times the material's diffuse, walls alone) times
    // the light map times the material's gain, and no other light.
    if (lightMap.x > 0) {
        const float3 base = lightMap.y > 0.5 && extra.z > 0.5 ? texel.rgb : albedo.rgb;
        const float4 map = lightMapTexture.Sample(lightMapSampler, input.lightUv);
        float3 rgb;
        if (lightMap.z > 0.5) {
            rgb = base * saturate(map.rgb * lightMap.x);
        } else {
            rgb = saturate(base * map.rgb * lightMap.x);
        }
        return float4(rgb, albedo.a);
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
    if (input.light.w > 0.5) {
        const float3 pixel = extra2.z > 0.5 ? normalMappedLight(input, uv) : float3(0, 0, 0);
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
    rgb += input.specular;
    if (emissive.w > 0.5) {
        rgb += emissive.rgb * (extra.z > 0.5 ? baseTexture.Sample(baseSampler, uv).rgb : float3(1, 1, 1)) * input.vcolor;
    }
    return float4(rgb, albedo.a);
}
