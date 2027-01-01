// Native D3D12 skinned scene vertex shader (vs_6_0, entry main).
// dxr_scene.vert.hlsl for skinned (Sim) geometry: the base vertex comes from the MeshPack 17-float
// stream and a second per-vertex stream carries the four joints and weights, the morph vertex index
// and the eye coordinates. Morphs move position and normal first, then up to four weighted joint
// matrices pose the vertex, as skinned.vert.hlsl does; the lighting outputs are the same as
// dxr_scene.vert's so dxr_scene.frag is shared. Joint matrices and morph weights are the renderer's
// joint table (ByteAddressBuffer): 3x4 rows from jointBase, morph weights from morphRow.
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
    float4 cel;                         // cel shading
    float4 celLight;
    float4 celHalf;                     // w: the material's depth offset
    float4 swing;                       // x: scene::Swing's kind plus 1 (0: none)
    uint jointBase;                     // first joint row (in matrices) of this instance in `joints`
    uint morphRow;                      // row of this instance's morph weights, 0xFFFFFFFF: none
    uint2 padding;
    float4 eyes;                        // a face's eye direction (x, y) and the left and right eye's stretch
};

ByteAddressBuffer joints : register(t6, space0);
ByteAddressBuffer morphs : register(t7, space0);

#include "object_light.hlsli"

struct VSInput {
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 uv : TEXCOORD0;
    float alpha : TEXCOORD1;
    float2 lightUv : TEXCOORD2;
    float3 vcolor : COLOR0;
    float3 tangent : TANGENT;
    uint4 joint : JOINTS0;      // 255: none
    float4 weight : WEIGHTS0;
    uint morphVertex : MORPHVER;  // first row in `morphs`, 0xFFFFFFFF: none
    float2 eyeUv : EYEUV;         // u: 1 on an eye, v: its stretch, below 1 the right eye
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
    float3 lightVector0 : TEXCOORD9;
    float3 lightVector1 : TEXCOORD10;
    float3 lightVector2 : TEXCOORD11;
    float4 sunShare : TEXCOORD12;
};

float4 loadRow(ByteAddressBuffer buffer, uint row) {
    return asfloat(buffer.Load4(row * 16));
}

float3x4 jointMatrix(uint j) {
    const uint row = (jointBase + j) * 3;
    return float3x4(loadRow(joints, row), loadRow(joints, row + 1), loadRow(joints, row + 2));
}

// As skinned.vert.hlsl's eyeShift: moves a face vertex's texture coordinates to its eyes' gaze.
float2 eyeShift(float2 eyeUv) {
    const float s = eyeUv.y - 1.0;
    const float right = s < 0.0 ? 1.0 : 0.0;
    const float x = eyes.x + (1.0 - right) * abs(s) * eyes.z + right * abs(s) * eyes.w;
    return float2(x, -eyes.y) * eyeUv.x;
}

VSOutput main(VSInput input) {
    float3 ownPlace = float3(input.position.xy, input.normal.z);
    if (input.morphVertex != 0xFFFFFFFF && morphRow != 0xFFFFFFFF) {
        const uint row = input.morphVertex * 16;
        [unroll] for (int s = 0; s < 8; ++s) {
            const float4 move = loadRow(morphs, row + s);
            const uint morph = (uint)move.w;
            const float weight = asfloat(joints.Load(16 * morphRow + 4 * morph));
            input.position += weight * move.xyz;
            input.normal += weight * loadRow(morphs, row + 8 + s).xyz;
        }
    }
    float3 position = float3(0.0, 0.0, 0.0);
    float3 normal = float3(0.0, 0.0, 0.0);
    float3 tangent = float3(0.0, 0.0, 0.0);
    [unroll] for (int k = 0; k < 4; ++k) {
        if (input.joint[k] != 255 && input.weight[k] > 0.0) {
            const float3x4 m = jointMatrix(input.joint[k]);
            position += input.weight[k] * mul(m, float4(input.position, 1.0));
            normal += input.weight[k] * mul((float3x3)m, input.normal);
            tangent += input.weight[k] * mul((float3x3)m, input.tangent);
        }
    }
    VSOutput output;
    const float4 world = mul(model, float4(position, 1.0));
    output.position = mul(viewProjection, world);
    if (cel.x > 1.5) {
        output.position.z -= cel.y * output.position.w;
    }
    output.position.z += celHalf.w * output.position.w;
    output.normal = mul((float3x3)model, normalize(normal));
    output.uv = input.uv + eyeShift(input.eyeUv);
    output.world = world.xyz;
    output.alpha = input.alpha;
    output.lightUv = float2(0.0, 0.0);
    output.vcolor = input.vcolor;
    output.light = gameLight(output.normal, world.xyz);
    output.skirtSun = ownPlace;
    output.reflection = reflectedView(output.normal, world.xyz);
    const float4 shine = gameSpecular(output.normal, output.reflection, world.xyz, output.light.w);
    output.specular = cel.x > 0.5 ? celShadeLight(output.normal, world.xyz) : shine.rgb;
    output.sunShare = float4(sunShareLight(output.normal, world.xyz), shine.w);
    const float3 n = normalize(output.normal);
    const float3 t = mul((float3x3)model, tangent);
    const float3 b = cross(t, n);
    output.lightVector0 = tangentLight(0, n, t, b, world.xyz);
    output.lightVector1 = tangentLight(1, n, t, b, world.xyz);
    output.lightVector2 = tangentLight(2, n, t, b, world.xyz);
    return output;
}
