
// ---- SMAA 1: edges (SMAA's colour edge detection on perceptual values, with
// its local contrast adaptation). FxIn0 = colour. Writes every pixel.
float3 FxP(int2 p) {
    p = clamp(p, int2(0, 0), int2(FxSize.xy) - 1);
    return FxToP(FxIn0.Load(int3(p, 0)).rgb);
}
float FxDelta(float3 a, float3 b) { float3 t = abs(a - b); return max(max(t.r, t.g), t.b); }

[numthreads(8, 8, 1)]
void SmaaEdges(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= FxSize.xy)) return;
    int2 p = int2(id.xy);
    float3 C = FxP(p);
    float4 delta;
    delta.x = FxDelta(C, FxP(p + int2(-1, 0)));
    delta.y = FxDelta(C, FxP(p + int2(0, -1)));
    float2 edges = step(float2(SMAA_THRESHOLD, SMAA_THRESHOLD), delta.xy);
    if (dot(edges, float2(1.0, 1.0)) != 0.0) {
        delta.z = FxDelta(C, FxP(p + int2(1, 0)));
        delta.w = FxDelta(C, FxP(p + int2(0, 1)));
        float2 maxDelta = max(delta.xy, delta.zw);
        delta.z = FxDelta(C, FxP(p + int2(-2, 0)));
        delta.w = FxDelta(C, FxP(p + int2(0, -2)));
        maxDelta = max(maxDelta.xy, delta.zw);
        float finalDelta = max(maxDelta.x, maxDelta.y);
        edges.xy *= step(finalDelta, SMAA_LOCAL_CONTRAST_ADAPTATION_FACTOR * delta.xy);
    }
    FxOut[id.xy] = float4(edges, 0.0, 0.0);
}

// ---- SMAA 2: blending weights. FxIn0 = edges, FxIn1 = area LUT, FxIn2 = search LUT.
[numthreads(8, 8, 1)]
void SmaaWeights(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= FxSize.xy)) return;
    float2 texcoord = (float2(id.xy) + 0.5) * FxMetrics.xy;
    float2 pixcoord;
    float4 offset[3];
    SMAABlendingWeightCalculationVS(texcoord, pixcoord, offset);
    float4 w = 0.0;
    float2 e = FxIn0.Load(int3(id.xy, 0)).rg;
    [branch] if (dot(e, float2(1.0, 1.0)) > 0.0)
        w = SMAABlendingWeightCalculationPS(texcoord, pixcoord, offset, FxIn0, FxIn1, FxIn2, float4(0.0, 0.0, 0.0, 0.0));
    FxOut[id.xy] = w;
}

// ---- SMAA 3: neighbourhood blending. FxIn0 = colour, FxIn1 = weights.
[numthreads(8, 8, 1)]
void SmaaBlend(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= FxSize.xy)) return;
    float2 texcoord = (float2(id.xy) + 0.5) * FxMetrics.xy;
    float4 offset;
    SMAANeighborhoodBlendingVS(texcoord, offset);
    float4 c = SMAANeighborhoodBlendingPS(texcoord, offset, FxIn0, FxIn1);
    const float4 orig = FxIn0.Load(int3(id.xy, 0));
    c = lerp(orig, c, saturate(FxP1.x)); // FxP1.x: how much of SMAA's result (the app's slider)
    c.a = orig.a;
    FxOut[id.xy] = c;
}

// ---- Advanced Sharpen ----------------------------------------------------------
// PSVR2 Clarity's own local-contrast sharpener: the luma high-pass of the
// 3x3 neighbourhood is scaled by how flat the neighbourhood is (its RMS
// contrast), so fine texture detail is lifted strongly while object outlines
// (high local contrast) are barely touched and get no halos; the boost is
// soft-limited and applied to luma only (no colour fringes).
// FxIn0 = colour. FxP0: x strength (0..1), y edge protection (0..1).
[numthreads(8, 8, 1)]
void AdvSharpen(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= FxSize.xy)) return;
    int2 p = int2(id.xy);
    float4 center = FxIn0.Load(int3(p, 0));
    float3 c = FxToP(center.rgb);
    float l[9];
    float sum = 0.0;
    [unroll] for (int j = 0; j < 9; ++j) {
        int2 o = int2(j % 3 - 1, j / 3 - 1);
        l[j] = j == 4 ? FxLuma(c) : FxLuma(FxP(p + o));
        sum += l[j];
    }
    float mean = sum / 9.0;
    float var = 0.0;
    [unroll] for (int k = 0; k < 9; ++k) var += (l[k] - mean) * (l[k] - mean);
    float rms = sqrt(var / 9.0);
    // 1-2-1 blur, the centre minus it = the finest detail
    float blur = (4.0 * l[4] + 2.0 * (l[1] + l[3] + l[5] + l[7]) + (l[0] + l[2] + l[6] + l[8])) / 16.0;
    float hp = l[4] - blur;
    float gain = FxP0.x * 0.7 / (rms * 8.0 + 0.12);              // flat areas: more, contrasty: less
    float guard = lerp(1.0, saturate(1.0 - (rms - 0.06) * 8.0), FxP0.y); // outlines: almost none
    float d = hp * gain * guard;
    d = sign(d) * (1.0 - exp(-abs(d) * 8.0)) / 8.0;              // soft limit: at most +-1/8
    c = saturate(c + d);
    FxOut[id.xy] = float4(FxFromP(c, center.rgb), center.a);
}

// ---- Light Bloom -----------------------------------------------------------------
// PSVR2 Clarity's own bloom: a mip chain of the image in linear light
// (13-tap downsampling, 3x3 tent upsampling, as in Jimenez, "Next Generation
// Post Processing in Call of Duty: Advanced Warfare", SIGGRAPH 2014), added
// back with a screen blend so bright parts glow without washing out or clipping.

// FxIn0 = the level above (or the colour for the first level). Output FxSize.xy,
// input FxSize.zw. FxMode.y & 1: first level (colour in, threshold + Karis average).
// FxP0: x threshold (0..1), y soft knee.
float3 FxDownTap(float2 uv) {
    float3 c = FxIn0.SampleLevel(FxLin, uv, 0).rgb;
    if (FxMode.y & 1u) {
        c = FxToL(c);
        float br = max(c.r, max(c.g, c.b));
        float knee = max(FxP0.x * FxP0.y, 1e-4);
        float soft = clamp(br - FxP0.x + knee, 0.0, 2.0 * knee);
        soft = soft * soft / (4.0 * knee + 1e-5);
        float contrib = max(soft, br - FxP0.x) / max(br, 1e-4);
        c *= saturate(contrib);
    }
    return c;
}
float FxKaris(float3 c) { return 1.0 / (1.0 + FxLuma(c)); }

[numthreads(8, 8, 1)]
void BloomDown(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= FxSize.xy)) return;
    float2 t = 1.0 / float2(FxSize.zw);
    float2 uv = (float2(id.xy) + 0.5) / float2(FxSize.xy);
    float3 a = FxDownTap(uv + t * float2(-2, -2)), b = FxDownTap(uv + t * float2(0, -2)), c = FxDownTap(uv + t * float2(2, -2));
    float3 d = FxDownTap(uv + t * float2(-2, 0)), e = FxDownTap(uv), f = FxDownTap(uv + t * float2(2, 0));
    float3 g = FxDownTap(uv + t * float2(-2, 2)), h = FxDownTap(uv + t * float2(0, 2)), i = FxDownTap(uv + t * float2(2, 2));
    float3 j = FxDownTap(uv + t * float2(-1, -1)), k = FxDownTap(uv + t * float2(1, -1));
    float3 l = FxDownTap(uv + t * float2(-1, 1)), m = FxDownTap(uv + t * float2(1, 1));
    float3 r;
    if (FxMode.y & 1u) { // Karis average of the 5 boxes: no flicker from single bright pixels
        float3 b0 = (j + k + l + m) * 0.25, b1 = (a + b + d + e) * 0.25, b2 = (b + c + e + f) * 0.25;
        float3 b3 = (d + e + g + h) * 0.25, b4 = (e + f + h + i) * 0.25;
        float w0 = FxKaris(b0) * 0.5, w1 = FxKaris(b1) * 0.125, w2 = FxKaris(b2) * 0.125, w3 = FxKaris(b3) * 0.125, w4 = FxKaris(b4) * 0.125;
        r = (b0 * w0 + b1 * w1 + b2 * w2 + b3 * w3 + b4 * w4) / max(w0 + w1 + w2 + w3 + w4, 1e-5);
    } else {
        r = e * 0.125 + (a + c + g + i) * 0.03125 + (b + d + f + h) * 0.0625 + (j + k + l + m) * 0.125;
    }
    FxOut[id.xy] = float4(r, 1.0);
}

// FxIn0 = the smaller level (upsampled), FxIn1 = this level's downsample.
// FxP0.x: weight of the wider level (radius).
[numthreads(8, 8, 1)]
void BloomUp(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= FxSize.xy)) return;
    float2 t = 1.0 / float2(FxSize.zw);
    float2 uv = (float2(id.xy) + 0.5) / float2(FxSize.xy);
    float3 s = FxIn0.SampleLevel(FxLin, uv, 0).rgb * 4.0;
    s += (FxIn0.SampleLevel(FxLin, uv + t * float2(-1, 0), 0).rgb + FxIn0.SampleLevel(FxLin, uv + t * float2(1, 0), 0).rgb +
          FxIn0.SampleLevel(FxLin, uv + t * float2(0, -1), 0).rgb + FxIn0.SampleLevel(FxLin, uv + t * float2(0, 1), 0).rgb) * 2.0;
    s += FxIn0.SampleLevel(FxLin, uv + t * float2(-1, -1), 0).rgb + FxIn0.SampleLevel(FxLin, uv + t * float2(1, -1), 0).rgb +
         FxIn0.SampleLevel(FxLin, uv + t * float2(-1, 1), 0).rgb + FxIn0.SampleLevel(FxLin, uv + t * float2(1, 1), 0).rgb;
    float3 own = FxIn1.Load(int3(id.xy, 0)).rgb;
    FxOut[id.xy] = float4(own + s / 16.0 * FxP0.x, 1.0);
}

// FxIn0 = colour, FxIn1 = bloom (first level, half size). FxP0: x intensity, y normaliser.
[numthreads(8, 8, 1)]
void BloomComp(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= FxSize.xy)) return;
    float4 center = FxIn0.Load(int3(id.xy, 0));
    float2 uv = (float2(id.xy) + 0.5) / float2(FxSize.xy);
    float3 bloom = FxIn1.SampleLevel(FxLin, uv, 0).rgb * FxP0.y;
    float3 c = FxToL(center.rgb);
    float3 add = bloom * FxP0.x;
    float3 o = c + add * saturate(1.0 - c);                        // screen blend in linear light: no clipping
    if (FxMode.x == 0) o = max(c, 0.0) + add * saturate(1.0 - c);   // HDR storage: keep values above 1
    FxOut[id.xy] = float4(FxMode.x != 0 ? FxEnc(o) : o, center.a);
}
