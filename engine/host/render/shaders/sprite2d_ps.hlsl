// BVN 2D sprite pixel shader：纹理 * 顶点色 * ColorTransform(mul) + ColorTransform(add)
Texture2D tex : register(t0);
Texture2D maskTex : register(t1);
Texture2D backdrop : register(t2);
SamplerState samp : register(s0);
SamplerState maskSampler : register(s1);
cbuffer CT : register(b1) {
    float4 ctMul; float4 ctAdd; float4 maskU; float3 maskV; float blendMode;
    float4 rows[4]; float4 bias; uint hasMatrix; uint pixelArt;
#ifdef BVN_PROJECTIVE
    float4 maskW;
#endif
};
struct PSIn {
    float4 pos : SV_POSITION;
    float2 uv : TEXCOORD0;
    nointerpolation float4 col : COLOR0;
    nointerpolation float4 offset : COLOR1;
    nointerpolation float4 edge : TEXCOORD2;
};
float quadCoverage(float2 uv, float4 edge) {
    float2 p = uv - edge.zw;
    float2 coverage = saturate(min(p, 1-p) / max(edge.xy, 1e-7) + 0.5);
    return coverage.x * coverage.y;
}
float4 spriteColor(float2 uv, PSIn i) {
    float4 t = tex.Sample(samp, uv);
    // ColorTransform and ColorMatrixFilter operate on straight RGBA.
    t.rgb = t.a > 0 ? t.rgb / t.a : 0;
    // The vertex stage already folded the object's transform into
    // its tint. Apply the resulting offset in straight color space.
    float4 c = saturate(t * i.col + i.offset);
    if (i.edge.x > 0) c.a *= quadCoverage(i.uv, i.edge);
    return c;
}

float2 pixelUV(float2 uv) {
    // Interpolate only where a screen pixel straddles a source texel.
    // Integer zoom remains sharp. Fractional pan and zoom move smoothly.
    uint w, h;
    tex.GetDimensions(w, h);
    float2 size = float2(w, h);
    float2 p = uv * size, edge = floor(p + 0.5);
    float2 footprint = clamp(fwidth(p), 0.0001, 1);
    uv = (edge + clamp((p - edge) / footprint, -0.5, 0.5)) / size;
    return uv;
}

float4 matrixColor(float4 c) {
    return saturate(float4(dot(rows[0], c), dot(rows[1], c), dot(rows[2], c), dot(rows[3], c)) + bias);
}

float maskCoverage(float2 pos, bool projected, bool isVector) {
    float3 p = float3(pos, 1);
    float2 maskUV = float2(dot(maskU.xyz, p), dot(maskV.xyz, p));
#ifdef BVN_PROJECTIVE
    if (projected) {
        float divisor = dot(maskW.xyz, p);
        if (divisor <= 0) { discard; return 0; }
        maskUV /= divisor;
    }
#endif
    float coverage = 1;
    if (isVector && !projected && (maskU.y != 0 || maskV.x != 0)) {
        float2 du = float2(maskU.x, maskV.x), dv = float2(maskU.y, maskV.y);
        coverage = quadCoverage(maskUV, float4(sqrt(du*du + dv*dv), (du+dv)*0.125));
        maskUV = saturate(maskUV);
    }
    if (any(maskUV < 0) || any(maskUV > 1)) { discard; return 0; }
    if (isVector) {
        // Reconstruct the vector boundary on the device's quarter-pixel
        // grid instead of magnifying a one-texel blur into the mask gap.
        if (maskU.y == 0 && maskV.x == 0) {
            uint w, h;
            maskTex.GetDimensions(w, h);
            float2 size = float2(w, h);
            float2 footprint = max(abs(float2(maskU.x, maskV.y)) * size, 0.0001);
            float2 q = maskUV * size, edge = round(q);
            float2 delta = round(4 * (q - edge) / footprint) * 0.25;
            maskUV = (edge + clamp(delta, -0.5, 0.5)) / size;
        }
        return coverage * maskTex.SampleLevel(maskSampler, maskUV, 0).a;
    }
    return maskTex.SampleLevel(samp, maskUV, 0).a;
}

float4 backdropColor(float4 c, float2 pos) {
    float4 dst = backdrop.Load(int3(pos, 0));
    float3 d = dst.rgb;
    // Isolated groups start transparent. The destination contains
    // premultiplied RGB. Only the covered fraction participates in
    // Lighten/Darken. The output merger adds dst * (1 - src.a).
    if (blendMode == 22 || blendMode == 23) {
        float3 delta = d - c.rgb * dst.a;
        c.rgb += blendMode == 22 ? max(delta, 0) : min(delta, 0);
        return c;
    }
    if (blendMode == 4) c.rgb = max(0, d - c.rgb);
    else if (blendMode == 5) c.rgb = 1 - d;
    else if (blendMode == 6) c.rgb = max(d, c.rgb);
    else if (blendMode == 7) c.rgb = min(d, c.rgb);
    else if (blendMode == 8) c.rgb = abs(d - c.rgb);
    else {
        float3 control = blendMode == 9 ? d : c.rgb;
        c.rgb = lerp(2 * d * c.rgb, 1 - 2 * (1 - d) * (1 - c.rgb), step(0.5, control));
    }
    return c;
}

// The CPU knows these combinations before submitting a batch. Keep shared
// operations in one place so specializations agree at translucent edges.
float4 sprite(PSIn i) : SV_TARGET {
    return spriteColor(i.uv, i);
}
float4 pixelSprite(PSIn i) : SV_TARGET {
    return spriteColor(pixelUV(i.uv), i);
}
float4 matrixSprite(PSIn i) : SV_TARGET {
    return matrixColor(spriteColor(i.uv, i));
}
float4 maskedSprite(PSIn i) : SV_TARGET {
    float4 c = spriteColor(i.uv, i);
    c.a *= maskCoverage(i.pos.xy, false, false);
    return c;
}
float4 vectorSprite(PSIn i) : SV_TARGET {
    float4 c = spriteColor(i.uv, i);
    c.a *= maskCoverage(i.pos.xy, false, true);
    return c;
}
float4 pixelMaskedSprite(PSIn i) : SV_TARGET {
    float4 c = spriteColor(pixelUV(i.uv), i);
    c.a *= maskCoverage(i.pos.xy, false, false);
    return c;
}
float4 pixelVectorSprite(PSIn i) : SV_TARGET {
    float4 c = spriteColor(pixelUV(i.uv), i);
    c.a *= maskCoverage(i.pos.xy, false, true);
    return c;
}
float4 pixelMatrixSprite(PSIn i) : SV_TARGET {
    return matrixColor(spriteColor(pixelUV(i.uv), i));
}
float4 blendSprite(PSIn i) : SV_TARGET {
    float4 c = spriteColor(i.uv, i);
    c.rgb *= c.a;
    return c;
}
float4 backdropSprite(PSIn i) : SV_TARGET {
    return backdropColor(spriteColor(i.uv, i), i.pos.xy);
}

// General path for projected masks and mixed features. Also the reference
// for comparing all optimized shader variants with identical render state.
float4 main(PSIn i) : SV_TARGET {
    [branch] if (!pixelArt && !hasMatrix && maskU.w <= 0 && blendMode < 2)
        return spriteColor(i.uv, i);
    float2 uv = i.uv;
    if (pixelArt) uv = pixelUV(uv);
    float4 c = spriteColor(uv, i);
    if (hasMatrix) c = matrixColor(c);
    if (maskU.w > 0) c.a *= maskCoverage(i.pos.xy, true, maskU.w > 1.5);
    if (blendMode >= 4) return backdropColor(c, i.pos.xy);
    if (blendMode >= 2) c.rgb *= c.a;
    return c;
}
