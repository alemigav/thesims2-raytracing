// M6 follow-up: the reflection composite vertex shader (vs_6_0, entry main) — an oversized
// triangle covering the viewport; the pixel shader reads its pixel coordinate from SV_Position.
struct VSOut {
    float4 position : SV_Position;
};

VSOut main(uint id : SV_VertexID) {
    const float2 p = float2(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0);
    VSOut o;
    o.position = float4(p, 0.0, 1.0);
    return o;
}
