// PSVR2 Clarity - GPL-3.0-or-later
// Post effects that run between DLSS 5's composite and the Post pass:
// SMAA (anti-aliasing), Advanced Sharpen, Light Bloom. Compute shaders,
// compiled at run time (cs_5_0). The root signature is the engine's: 60 root
// constants at b0, a table of 3 SRVs (t0..t2), a table of 3 UAVs (u0..u2),
// one static linear clamp sampler (s0).

cbuffer FxC : register(b0) {
    uint4  FxSize;     // output w,h ; input w,h
    float4 FxMetrics;  // 1/w, 1/h, w, h of the eye image (SMAA_RT_METRICS)
    uint4  FxMode;     // x: stored values are perceptual (sRGB/gamma) ; y: pass flags
    float4 FxP0;       // per pass (see each pass)
    float4 FxP1;
};

Texture2D<float4>   FxIn0 : register(t0);
Texture2D<float4>   FxIn1 : register(t1);
Texture2D<float4>   FxIn2 : register(t2);
RWTexture2D<float4> FxOut : register(u0);
SamplerState        FxLin : register(s0);

float FxEnc1(float v) { v = saturate(v); return v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055; }
float FxDec1(float v) { v = saturate(v); return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4); }
float3 FxEnc(float3 c) { return float3(FxEnc1(c.r), FxEnc1(c.g), FxEnc1(c.b)); }
float3 FxDec(float3 c) { return float3(FxDec1(c.r), FxDec1(c.g), FxDec1(c.b)); }
// stored value <-> perceptual (gamma) / linear light
float3 FxToP(float3 c) { return FxMode.x != 0 ? saturate(c) : FxEnc(c); }
float3 FxToL(float3 c) { return FxMode.x != 0 ? FxDec(c) : max(c, 0.0); }
float3 FxFromP(float3 p, float3 orig) { return FxMode.x != 0 ? saturate(p) : FxDec(p) + max(orig - 1.0, 0.0); }
float3 FxFromL(float3 l) { return FxMode.x != 0 ? FxEnc(l) : l; }
float FxLuma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }

// ---- the SMAA reference implementation, ported to compute shaders --------------
// mad() as an expression: the same result, and HLSL compilers without the
// intrinsic (vkd3d-shader) accept it too; the GPU compiler fuses it anyway
#define mad(a, b, c) ((a) * (b) + (c))
#define SMAA_CUSTOM_SL 1
#define SMAA_RT_METRICS FxMetrics
#define SMAA_THRESHOLD FxP0.x
#define SMAA_MAX_SEARCH_STEPS ((int)FxP0.y)
#define SMAA_MAX_SEARCH_STEPS_DIAG ((int)FxP0.z)
#define SMAA_CORNER_ROUNDING FxP0.w
#define SMAATexture2D(tex) Texture2D tex
#define SMAATexturePass2D(tex) tex
#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(FxLin, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(FxLin, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(FxLin, coord, 0, offset)
#define SMAASample(tex, coord) tex.SampleLevel(FxLin, coord, 0)
#define SMAASamplePoint(tex, coord) tex.SampleLevel(FxLin, coord, 0)
#define SMAASampleOffset(tex, coord, offset) tex.SampleLevel(FxLin, coord, 0, offset)
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
