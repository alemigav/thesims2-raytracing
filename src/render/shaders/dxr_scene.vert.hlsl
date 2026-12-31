// M5.6 native D3D12 raster: scene vertex shader (vs_6_0, entry main).
// Reads MeshPack's per-vertex layout (position, normal, texture coordinates, alpha, light-map
// coordinates, colour, tangent) through the input layout and applies the instance's placement and
// the frame's view-projection, both row-major matrices applied to column vectors as FramePlan
// builds them.
cbuffer Draw : register(b0) {
    row_major float4x4 viewProjection;
    row_major float4x4 model;
    float4 color;               // the material's colour, alpha in w
    float4 ambient;             // rgb: the surface's ambient light
    float4 sunDirection;        // xyz: toward the sun
    float4 lightDirections[8];  // toward each light
    float4 lightColors[8];      // each light's colour
    float4 eye;                 // xyz: the camera's position
    float4 flags;               // x: 1 when unlit, y: 1 when the vertex colours are used
};

struct VSInput {
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 uv : TEXCOORD0;
    float alpha : TEXCOORD1;
    float3 vcolor : COLOR0;
};

struct VSOutput {
    float4 position : SV_Position;
    float3 normal : NORMAL;
    float2 uv : TEXCOORD0;
    float3 vcolor : COLOR0;
    float alpha : TEXCOORD1;
    float3 world : TEXCOORD2;
};

VSOutput main(VSInput i) {
    VSOutput o;
    const float4 world = mul(model, float4(i.position, 1.0));
    o.world = world.xyz;
    o.position = mul(viewProjection, world);
    o.normal = mul((float3x3)model, i.normal);
    o.uv = i.uv;
    o.vcolor = i.vcolor;
    o.alpha = i.alpha;
    return o;
}
