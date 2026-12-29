// The input assembler advances this record once per sprite. VertexID
// selects a corner of the indexed quad in TL, TR, BR, BL order.
struct VSIn {
    float4 top : POSITION0;
    float4 bottom : POSITION1;
    float4 uv : TEXCOORD0;
    float4 col : COLOR0;
    float4 offset : COLOR1;
    float4 depth : TEXCOORD1;
    uint corner : SV_VertexID;
};
struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv : TEXCOORD0;
    nointerpolation float4 col : COLOR0;
    nointerpolation float4 offset : COLOR1;
};
cbuffer CB : register(b0) { float4 xf; };
// Common prefix of SpriteConstants. A raw draw may also have a batch
// transform. Resolve it once per vertex instead of for every pixel.
cbuffer CT : register(b1) { float4 ctMul; float4 ctAdd; };
VSOut main(VSIn i) {
    VSOut o;
    bool lower = i.corner >= 2;
    bool right = (i.corner == 1 || i.corner == 2);
    float4 row = lower ? i.bottom : i.top;
    float2 p = (i.corner & 1) ? row.zw : row.xy;
    float nx = (p.x * xf.x) - 1.0 + xf.z;
    float ny = 1.0 - (p.y * xf.y) - xf.w;
    float w = i.depth[i.corner];
    o.pos = float4(nx * w, ny * w, 0, w);
    o.uv = float2(right ? i.uv.z : i.uv.x, lower ? i.uv.w : i.uv.y);
    o.col = i.col * ctMul;
    o.offset = i.offset + ctAdd;
    return o;
}
