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
    nointerpolation float4 edge : TEXCOORD2;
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
    o.uv = float2(right ? i.uv.z : i.uv.x, lower ? i.uv.w : i.uv.y);
    o.edge = 0;
    // A rotated standalone bitmap needs a fringe outside the geometric
    // quad. Do not expand atlas UVs, nine-slice pieces or projected faces.
    float2 u = i.top.zw - i.top.xy, v = i.bottom.zw - i.top.xy;
    float det = u.x * v.y - u.y * v.x;
    if ((u.y != 0 || v.x != 0) && abs(det) > 0.001 &&
        all(i.uv == float4(0,0,1,1)) && all(i.depth == 1) &&
        all(abs(i.top.xy + u + v - i.bottom.xy) < 0.001)) {
        float2 du = float2(v.y, -u.y) / det;
        float2 dv = float2(-v.x, u.x) / det;
        float2 width = sqrt(du*du + dv*dv);
        float2 pad = (o.uv - 0.5) * min(width * 2, 1);
        p += u * pad.x + v * pad.y;
        o.uv += pad;
        o.edge = float4(width, (du+dv) * 0.125);
    }
    float nx = (p.x * xf.x) - 1.0 + xf.z;
    float ny = 1.0 - (p.y * xf.y) - xf.w;
    float w = i.depth[i.corner];
    o.pos = float4(nx * w, ny * w, 0, w);
    o.col = i.col * ctMul;
    o.offset = i.offset + ctAdd;
    return o;
}
