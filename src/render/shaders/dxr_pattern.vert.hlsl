// M5.5 in-game native D3D12 renderer: diagnostic pattern vertex shader (vs_6_0, entry main).
// Same pattern as tools/dxr_proto: an oversized triangle covering the viewport.
cbuffer Target : register(b0) {
    float2 targetSize;
};

struct VSOut {
    float4 pos : SV_Position;
};

VSOut main(uint id : SV_VertexID) {
    float2 p = float2(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0);
    VSOut o;
    o.pos = float4(p, 0.0, 1.0);
    return o;
}
