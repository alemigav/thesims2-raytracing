// Native D3D12 raster shader for the Milestone 3 mesh ingestion test.
// Compiled with vs_6_0 / ps_6_0. The vertex shader applies the row-major view-projection matrix
// that NeoTS2's FrameView::make produced (column vectors, clip = M * float4(pos, 1)); the pixel
// shader outputs the per-primitive tint set through root constants.

cbuffer Matrix : register(b0) {
    float4 row0;
    float4 row1;
    float4 row2;
    float4 row3;
};

cbuffer Tint : register(b1) {
    float4 tint;
};

struct VSIn {
    float3 pos : POSITION;
    float3 nrm : NORMAL;
};

struct VSOut {
    float4 pos : SV_Position;
};

VSOut VSMain(VSIn i) {
    const float4 p = float4(i.pos, 1.0);
    VSOut o;
    o.pos = float4(dot(row0, p), dot(row1, p), dot(row2, p), dot(row3, p));
    return o;
}

float4 PSMain(VSOut i) : SV_Target {
    return tint;
}
