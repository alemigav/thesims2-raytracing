// M5.5 in-game native D3D12 renderer: diagnostic pattern pixel shader (ps_6_0, entry main).
// R/G gradients, constant blue, exact green disc and white crosshair (bytes (0,204,0) / white).
cbuffer Target : register(b0) {
    float2 targetSize;
};

struct VSOut {
    float4 pos : SV_Position;
};

float4 main(VSOut i) : SV_Target {
    float2 uv = i.pos.xy / targetSize;
    float3 c = float3(uv.x, uv.y, 0.25);
    float d = length(uv - float2(0.5, 0.5));
    if (d < 0.05) {
        c = float3(0.0, 0.8, 0.0);
    }
    if (abs(uv.x - 0.5) < 0.003 || abs(uv.y - 0.5) < 0.003) {
        c = float3(1.0, 1.0, 1.0);
    }
    return float4(c, 1.0);
}
