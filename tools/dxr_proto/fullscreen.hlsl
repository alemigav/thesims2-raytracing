// Diagnostic pattern for the native D3D12 presentation prototype (Milestone 2).
// Compiled to DXIL with vs_6_0 / ps_6_0. The pattern is an analytic function of the pixel
// position and the target size, so it is deterministic and size-independent; the host verifier
// evaluates the same formula to check the presented back buffer.

cbuffer Target : register(b0) {
    float2 targetSize;  // pixels
};

struct VSOut {
    float4 pos : SV_Position;
};

VSOut VSMain(uint id : SV_VertexID) {
    // One oversized triangle covering the viewport: (-1,-1), (3,-1), (-1,3).
    float2 p = float2(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0);
    VSOut o;
    o.pos = float4(p, 0.0, 1.0);
    return o;
}

float4 PSMain(VSOut i) : SV_Target {
    float2 uv = i.pos.xy / targetSize;  // 0..1, origin at the top-left pixel corner
    float3 c = float3(uv.x, uv.y, 0.25);  // R and G gradients, constant blue
    float d = length(uv - float2(0.5, 0.5));
    if (d < 0.05) {
        c = float3(0.0, 0.8, 0.0);  // exact green disc, bytes (0, 204, 0)
    }
    if (abs(uv.x - 0.5) < 0.003 || abs(uv.y - 0.5) < 0.003) {
        c = float3(1.0, 1.0, 1.0);  // white crosshair through the centre
    }
    return float4(c, 1.0);
}
