// Neural Rendering VR - GPL-3.0-or-later
// Compute shaders, compiled at run time with d3dcompiler_47 (cs_5_0).
#pragma once

namespace nvr {

// Must match struct Constants in engine.cpp (60 DWORDs of root constants).
inline constexpr char kEngineHlsl[] = R"HLSL(
cbuffer C : register(b0) {
    uint4  Sizes;     // region w,h ; working w,h
    uint4  Mode;      // x: stored values are perceptual (sRGB/gamma) ; y: flags ; z: post flags
    float4 Params;    // blend, feather, roundness, flat depth
    float4 Mask;      // fovea centre u,v ; radius u,v (UV of the NR rectangle)
    float4 CurTan;    // left, right, up, down (signed tangents)
    float4 PrevTan;
    float4 CurRect;   // NR rectangle x,y,w,h in eye pixels (this frame)
    float4 PrevRect;  // NR rectangle x,y,w,h in eye pixels (previous frame)
    float4 EyeSizes;  // eye w,h (this frame) ; eye w,h (previous frame)
    float4 Rot0;      // rows of the current-eye -> previous-eye rotation
    float4 Rot1;
    float4 Rot2;
    float4 NrRect;    // NR rectangle inside the region, pixels: x,y,w,h
    float4 Grade;     // sharpen, contrast, saturation, tone (-1 cold .. +1 warm)
    float4 Grade2;    // fxaa, detail sharpening, upscaler detail restore, upscaler filter (0 nearest 1 bilinear 2 bicubic 3 Lanczos)
};

// flags
#define F_MOTION   1u
#define F_FOVEATED 2u
#define F_BORDER   4u
#define F_NR_OK    8u
#define F_NATIVE   16u   // NR texture holds the NR rectangle's pixels 1:1 (padded), no resampling
#define F_UPSCALE  32u   // NR upscaler: NR output through the chosen filter + native detail put back
#define F_OUTER    64u   // low-resolution NR of the whole eye is available (outside the fovea)
#define F_RESID    128u  // NrOut / OuterNr hold DLSS 5's change (residual, stored as r * 0.5 + 0.5), added to the full-resolution original
#define F_REUSE    256u  // no DLSS 5 this frame: the last residual, moved by the head turn since then (Rot*, PrevTan, PrevRect)
#define F_OREUSE   512u  // the outer pass did not run either: its last change, moved the same way
#define F_RCONF    1024u // (4.6.0) reused change: OuterNr = DLSS 5's last input - where the image changed since, less of the change
#define F_STAB     2048u // (4.6.5) "DLSS 5 runs 1 in 2 / 1 in 3", steady: NrOut.a = where DLSS 5 has a history and how much of the
                         // change's fine detail holds, Was = DLSS 5's last input, XDelta = the fade from the run before (Grade.x of it)

Texture2D<float4>   SrcIn   : register(t0);
Texture2D<float4>   NrOut   : register(t1);
Texture2D<float4>   OuterNr : register(t2);
Texture2D<float4>   Was     : register(t3);  // (the composite's second table; with F_STAB: ReuseMask's measure)
Texture2D<float4>   XDelta  : register(t4);
Texture2D<float4>   Model   : register(t5);
RWTexture2D<float4> UColor  : register(u0);
RWTexture2D<float2> UMotion : register(u1);
RWTexture2D<float>  UDepth  : register(u2);
SamplerState        Lin     : register(s0);

float Enc1(float v) { v = saturate(v); return v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055; }
float Dec1(float v) { v = saturate(v); return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4); }
float3 Enc(float3 c) { return float3(Enc1(c.r), Enc1(c.g), Enc1(c.b)); }
float3 Dec(float3 c) { return float3(Dec1(c.r), Dec1(c.g), Dec1(c.b)); }
float Luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float3 Perc(float3 c) { return Mode.x != 0 ? saturate(c) : Enc(c); }

// NR rectangle -> working colour (perceptual), flat depth and head-rotation motion.
[numthreads(8, 8, 1)]
void Prepare(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Sizes.zw)) return;
    float3 c;
    float2 uv;                                                      // UV in the NR rectangle
    if ((Mode.y & F_NATIVE) != 0) {
        // 1:1: the pixel itself (the padding past the rectangle repeats its edge)
        int2 px = int2(NrRect.xy) + min(int2(id.xy), int2(NrRect.zw) - 1);
        c = SrcIn.Load(int3(px, 0)).rgb;
        uv = (float2(id.xy) + 0.5) / NrRect.zw;
    } else {
        uv = (float2(id.xy) + 0.5) / float2(Sizes.zw);
        float2 src = (NrRect.xy + uv * NrRect.zw) / float2(Sizes.xy); // UV in the region texture
        // Area downsample: one bilinear tap averages 2x2 pixels, so below 50 %
        // (outer DLSS 5, low NR resolutions) a single tap skips pixels and the
        // network gets a shimmering, aliased image - DLSS 5 then "sees" detail
        // that flickers from frame to frame. Four bilinear taps spread over the
        // NR pixel's footprint average all of it (exact 2x2 box at 50 %).
        const float2 ratio = NrRect.zw / float2(Sizes.zw); // region pixels per NR pixel
        if (max(ratio.x, ratio.y) > 2.05) {
            const float2 o = 0.25 * ratio / float2(Sizes.xy);
            c = 0.25 * (SrcIn.SampleLevel(Lin, src + float2(-o.x, -o.y), 0).rgb + SrcIn.SampleLevel(Lin, src + float2(o.x, -o.y), 0).rgb +
                        SrcIn.SampleLevel(Lin, src + float2(-o.x, o.y), 0).rgb + SrcIn.SampleLevel(Lin, src + float2(o.x, o.y), 0).rgb);
        } else {
            c = SrcIn.SampleLevel(Lin, src, 0).rgb;
        }
    }
    UColor[id.xy] = float4(Mode.x != 0 ? saturate(c) : Enc(c), 1.0);
    UDepth[id.xy] = Params.w;

    float2 mv = 0;
    if ((Mode.y & F_MOTION) != 0) {
        float2 eyePx = CurRect.xy + uv * CurRect.zw;
        float2 e = eyePx / EyeSizes.xy;
        float3 d = float3(lerp(CurTan.x, CurTan.y, e.x), lerp(CurTan.z, CurTan.w, e.y), -1.0);
        float3 p = float3(dot(Rot0.xyz, d), dot(Rot1.xyz, d), dot(Rot2.xyz, d));
        if (p.z < -1e-4) {
            float2 t = p.xy / -p.z;
            float2 puv = float2((t.x - PrevTan.x) / (PrevTan.y - PrevTan.x),
                                (t.y - PrevTan.z) / (PrevTan.w - PrevTan.z));
            float2 prevPx = puv * EyeSizes.zw;
            float2 prc = (prevPx - PrevRect.xy) / PrevRect.zw;
            mv = prc - uv; // current -> previous, NR-rectangle UV units
            if ((Mode.y & F_NATIVE) != 0) mv *= NrRect.zw / float2(Sizes.zw); // -> NR texture UV (padded)
        }
    }
    UMotion[id.xy] = mv;
}

// ---- detail-keeping NR (residual) -------------------------------------------
// What DLSS 5 changed at the NR resolution: its output minus its input,
// stored as r * 0.5 + 0.5 so the usual filters (which clamp to 0..1) can
// upscale it. UColor = DLSS 5's output (u0), SrcIn = its input (t0).
[numthreads(8, 8, 1)]
void Residual(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Sizes.zw)) return;
    float3 n = UColor[id.xy].rgb;
    float3 c = SrcIn.Load(int3(id.xy, 0)).rgb;
    UColor[id.xy] = float4(saturate((n - c) * 0.5 + 0.5), 1.0);
}
// Where DLSS 5 has a history: 0 for a pixel that came into the NR region since its last run (from outside
// it, or from its outermost band - the network clamps its history there), 1 well inside. luv = UV in the
// NR rectangle.
float HistW(float2 luv) {
    float2 eyePx = CurRect.xy + luv * CurRect.zw;
    float2 e = eyePx / EyeSizes.xy;
    float3 dd = float3(lerp(CurTan.x, CurTan.y, e.x), lerp(CurTan.z, CurTan.w, e.y), -1.0);
    float3 pp = float3(dot(Rot0.xyz, dd), dot(Rot1.xyz, dd), dot(Rot2.xyz, dd));
    float hw = 0;
    if (pp.z < -1e-4) {
        float2 t = pp.xy / -pp.z;
        float2 puv = float2((t.x - PrevTan.x) / (PrevTan.y - PrevTan.x), (t.y - PrevTan.z) / (PrevTan.w - PrevTan.z));
        float2 prc = (puv * EyeSizes.zw - PrevRect.xy) / PrevRect.zw;       // in the last frame's NR region
        float2 edge = min(prc, 1.0 - prc) * PrevRect.zw;                    // pixels from its edge
        const float ramp = max(16.0, 0.03 * min(PrevRect.z, PrevRect.w));
        hw = saturate((min(edge.x, edge.y) - 4.0) / ramp);
    }
    return hw;
}
float Max3(float3 v) { return max(v.r, max(v.g, v.b)); }
// (4.6.5) "DLSS 5 runs 1 in 2 / 1 in 3", steady. DLSS 5's change as above, and with it what every frame until
// the next run needs to show the same thing as this one:
//   rgb     the change; where the picture holds still half of the run before's change stays in it: a network's
//           look is never quite the same twice, and held for two or three frames each those differences were
//           a flicker of the whole picture;
//   a       where DLSS 5 has no history yet (HistW): that band showed the game's image on the frames DLSS 5 ran
//           and its full change on the frames in between - an edge of the picture flashing on every 2nd frame.
// SrcIn = DLSS 5's input (t0), NrOut = its input at the run before (t1), OuterNr = its motion, this run -> the
// run before (t2), Was = its change at the run before (t3), UColor = its output (u0). Mode.z & 1: the run before
// is there to compare with; Mode.w = game frames since it.
[numthreads(8, 8, 1)]
void ResidualT(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Sizes.zw)) return;
    float3 n = UColor[id.xy].rgb;
    float3 c = SrcIn.Load(int3(id.xy, 0)).rgb;
    float3 r = saturate((n - c) * 0.5 + 0.5);
    const float2 act = (Mode.y & F_NATIVE) != 0 ? NrRect.zw : float2(Sizes.zw);
    float hw = 1.0, soft = 0.0;
    if ((Mode.y & F_MOTION) != 0) hw = HistW((float2(id.xy) + 0.5) / act);
    [branch] if ((Mode.z & 1u) != 0 && hw >= 1.0) {
        float2 csz;
        NrOut.GetDimensions(csz.x, csz.y);
        const float2 mv = OuterNr.Load(int3(id.xy, 0)).xy * float2(Sizes.zw);
        const float2 pp = float2(id.xy) + 0.5 + mv;
        soft = 1.0;
        [branch] if (all(pp >= 0.5) && all(pp <= act - 0.5)) {
            soft = smoothstep(0.05, 0.18, Max3(abs(c - NrOut.SampleLevel(Lin, pp / csz, 0).rgb)));
            // (half of the run before stays in the change only while the picture holds still: moved along
            // with a picture in motion it would lose a little of its detail at every run)
            const float3 dd = Was.SampleLevel(Lin, pp / csz, 0).rgb - r;
            const float still = 1.0 - smoothstep(0.75, 2.5, length(mv) / float(max(Mode.w, 1u)));
            r += 0.5 * dd * still * (1.0 - soft) * (1.0 - smoothstep(0.04, 0.12, Max3(abs(dd))));
        }
    }
    UColor[id.xy] = float4(r, hw);
}
// The fade from the run before to this one, at half of DLSS 5's resolution: the last change (moved to where
// its pixels are now) minus this run's. The frames until the next run add less and less of it, so DLSS 5's
// look goes from one run to the next in even steps on every frame instead of one jump on every 2nd / 3rd.
// Only where the two are close: a large difference is the picture having changed, not the network.
// SrcIn = this run's change (t0), NrOut = the change of the run before (t1), OuterNr = motion (t2);
// Sizes.xy = this pass' output size, Sizes.zw = DLSS 5's resolution.
[numthreads(8, 8, 1)]
void ResidDelta(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Sizes.xy)) return;
    float2 csz;
    SrcIn.GetDimensions(csz.x, csz.y);
    const float2 act = (Mode.y & F_NATIVE) != 0 ? NrRect.zw : float2(Sizes.zw);
    const float2 p = min((float2(id.xy) + 0.5) * 2.0, act - 0.5);
    const float4 rn = SrcIn.SampleLevel(Lin, p / csz, 0);
    const float2 pp = p + OuterNr.SampleLevel(Lin, p / csz, 0).xy * float2(Sizes.zw);
    float3 d = 0;
    if (all(pp >= 0.5) && all(pp <= act - 0.5) && rn.a >= 1.0) {
        d = NrOut.SampleLevel(Lin, pp / csz, 0).rgb - rn.rgb;
        d *= 1.0 - smoothstep(0.04, 0.12, Max3(abs(d)));
    }
    UColor[id.xy] = float4(d, 1.0);
}
// What DLSS 5 did to the picture, as a rule the frames in between can apply to their own image: around every
// 4x4 pixels of DLSS 5's resolution the straight line that best turns its input into its output, for red, green
// and blue each (output = a * input + b, fitted over 8x8 pixels). Brighter, warmer, more contrast, crisper
// texture - all of that is in a and b, and none of it depends on where things stood when DLSS 5 ran. So where a
// frame in between cannot use DLSS 5's change itself (the picture moved on), it still gets DLSS 5's look, made
// from its own pixels: nothing soft on one frame and sharp on the next, no tint from what stood there before.
// With a, how much the picture around there has moved on since DLSS 5's run before (0 none, 1 all of it): what
// is in motion gets the look from the rule on every frame - the frame DLSS 5 ran on included - instead of DLSS
// 5's own detail on one frame and not on the next. Measured over the whole 8x8 pixels, not pixel by pixel: one
// pixel of a fine texture "fits" by chance wherever it is put, and a decision made per pixel was a grain that
// changed with every frame.
// SrcIn = DLSS 5's input (t0), NrOut = its change (t1), OuterNr = its motion (t2), Was = its input at the run
// before (t3), UColor = a over b (u0); Sizes.xy = the size of each, Sizes.zw = DLSS 5's resolution; Mode.z & 1:
// the run before is there to compare with.
[numthreads(8, 8, 1)]
void ResidModel(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Sizes.xy)) return;
    const float2 act = (Mode.y & F_NATIVE) != 0 ? NrRect.zw : float2(Sizes.zw);
    const int2 hi = int2(act) - 1;
    const int2 o = int2(id.xy) * 4 - 2;
    float2 csz;
    Was.GetDimensions(csz.x, csz.y);
    const bool cmp = (Mode.z & 1u) != 0;
    float3 sc = 0, sn = 0, scc = 0, scn = 0, sd = 0;
    for (int j = 0; j < 8; j += 2) {
        for (int i = (j >> 1) & 1; i < 8; i += 2) { // (16 of the 64 pixels, every other row shifted by one)
            const int3 q = int3(clamp(o + int2(i, j), int2(0, 0), hi), 0);
            const float3 c = SrcIn.Load(q).rgb;
            const float3 n = saturate(c + NrOut.Load(q).rgb * 2.0 - 1.0);
            sc += c; sn += n; scc += c * c; scn += c * n;
            [branch] if (cmp) {
                const float2 pp = float2(q.xy) + 0.5 + OuterNr.Load(q).xy * float2(Sizes.zw);
                float3 d = 1.0;
                if (all(pp >= 0.5) && all(pp <= act - 0.5)) d = abs(c - Was.SampleLevel(Lin, pp / csz, 0).rgb);
                sd += d;
            }
        }
    }
    sc /= 16.0; sn /= 16.0; scc /= 16.0; scn /= 16.0;
    // (where the picture is flat there is no line to fit: a = 1, the change is b alone)
    const float3 a = clamp((scn - sc * sn + 1e-3) / (max(scc - sc * sc, 0.0) + 1e-3), 0.0, 4.0);
    UColor[id.xy] = float4(a, smoothstep(0.02, 0.07, Max3(sd / 16.0)));
    UColor[id.xy + uint2(0, Sizes.y)] = float4(sn - a * sc, 1.0);
}
// An eye pixel of this frame -> where it was in the eye image the residual
// was made for (head rotation since then); x < -1e8 when behind the camera
float2 WarpEyePx(float2 eyePx) {
    float2 e = eyePx / EyeSizes.xy;
    float3 d = float3(lerp(CurTan.x, CurTan.y, e.x), lerp(CurTan.z, CurTan.w, e.y), -1.0);
    float3 p = float3(dot(Rot0.xyz, d), dot(Rot1.xyz, d), dot(Rot2.xyz, d));
    if (p.z > -1e-4) return float2(-1e9, -1e9);
    float2 t = p.xy / -p.z;
    float2 puv = float2((t.x - PrevTan.x) / (PrevTan.y - PrevTan.x), (t.y - PrevTan.z) / (PrevTan.w - PrevTan.z));
    return puv * EyeSizes.zw;
}
// (4.6.9) WarpEyePx with the head's turn alone: on a frame in between Rot0..2 carry the scene's own turn (a stick
// turn) since the run too - its yaw and pitch in Rot0.w and Rot1.w (the composite only) are taken back out. DLSS 5's
// history band follows the head's turn, as on the frame it runs on.
float2 WarpEyePxHead(float2 eyePx) {
    float2 e = eyePx / EyeSizes.xy;
    float3 d = float3(lerp(CurTan.x, CurTan.y, e.x), lerp(CurTan.z, CurTan.w, e.y), -1.0);
    [branch] if (Rot0.w != 0.0 || Rot1.w != 0.0) {
        const float ca = cos(Rot0.w), sa = sin(Rot0.w), cb = cos(Rot1.w), sb = sin(Rot1.w);
        d = float3(ca * d.x - sa * d.z, sa * sb * d.x + cb * d.y + ca * sb * d.z, sa * cb * d.x - sb * d.y + ca * cb * d.z);
    }
    float3 p = float3(dot(Rot0.xyz, d), dot(Rot1.xyz, d), dot(Rot2.xyz, d));
    if (p.z > -1e-4) return float2(-1e9, -1e9);
    float2 t = p.xy / -p.z;
    float2 puv = float2((t.x - PrevTan.x) / (PrevTan.y - PrevTan.x), (t.y - PrevTan.z) / (PrevTan.w - PrevTan.z));
    return puv * EyeSizes.zw;
}
// The same measure on a frame in between: how much the picture around there has moved on since DLSS 5's run,
// against DLSS 5's input of that run moved with the head. SrcIn = this frame's eye region (t0), NrOut = DLSS 5's
// last input (t1), UDepth = the measure (u2), an eighth of DLSS 5's resolution (4.6.6; a quarter before - this
// pass runs on every frame in between, and a quarter of the work says the same); Sizes.xy = the region,
// Sizes.zw = DLSS 5's resolution, Params.xy = this pass' output size.
[numthreads(8, 8, 1)]
void ReuseMask(uint3 id : SV_DispatchThreadID) {
    if (any(float2(id.xy) >= Params.xy)) return;
    const float2 act = (Mode.y & F_NATIVE) != 0 ? NrRect.zw : float2(Sizes.zw);
    float2 csz;
    NrOut.GetDimensions(csz.x, csz.y);
    const float2 texel = 1.0 / float2(Sizes.xy);
    const float o = (Mode.y & F_NATIVE) != 0 ? 0.0 : 0.25 * max(NrRect.z / max(float(Sizes.z), 1.0), 1.0);
    float3 sd = 0;
    for (int j = 0; j < 4; ++j) {
        for (int i = 0; i < 4; ++i) {
            const float2 luv = clamp((float2(id.xy) * 8.0 - 2.0 + float2(i, j) * 3.0 + ((i ^ j) & 1 ? 1.0 : 2.0)) / act, 0.0, 1.0);
            const float2 ruv = (WarpEyePx(CurRect.xy + luv * CurRect.zw) - PrevRect.xy) / PrevRect.zw;
            float3 d = 1.0;
            [branch] if (all(ruv >= 0.0) && all(ruv <= 1.0)) {
                const float2 uv0 = (NrRect.xy + luv * NrRect.zw) * texel;
                float3 now;
                [branch] if (o <= 0.0) now = Perc(SrcIn.SampleLevel(Lin, uv0, 0).rgb);
                else
                    now = 0.25 * (Perc(SrcIn.SampleLevel(Lin, uv0 + float2(-o, -o) * texel, 0).rgb) + Perc(SrcIn.SampleLevel(Lin, uv0 + float2( o, -o) * texel, 0).rgb) +
                                  Perc(SrcIn.SampleLevel(Lin, uv0 + float2(-o,  o) * texel, 0).rgb) + Perc(SrcIn.SampleLevel(Lin, uv0 + float2( o,  o) * texel, 0).rgb));
                d = abs(now - NrOut.SampleLevel(Lin, clamp(ruv * act, 0.5, act - 0.5) / csz, 0).rgb);
            }
            sd += d;
        }
    }
    UDepth[id.xy] = smoothstep(0.02, 0.07, Max3(sd / 16.0));
}

// ---- NR upscaler -----------------------------------------------------------
// Catmull-Rom bicubic from 9 bilinear taps: sharper than bilinear, no ringing worth noting.
// The NR texture is made for the NR resolution you set ("capacity") while the
// automatic performance may run DLSS 5 on less of it this frame ("active"):
// the upscalers read only the active part, uv 0..1 over it. 0 = whole texture.
static float2 g_act = float2(0, 0);
float2 ActiveOf(float2 size) { return g_act.x > 0 ? min(g_act, size) : size; }
float3 Bicubic(Texture2D<float4> t, float2 uv) {
    float2 size;
    t.GetDimensions(size.x, size.y);
    const float2 act = ActiveOf(size);
    float2 sp = uv * act;
    float2 t1 = floor(sp - 0.5) + 0.5;
    float2 f = sp - t1;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    const float2 lo = 0.5, hi = act - 0.5; // taps stay inside the active part
    float2 p0 = clamp(t1 - 1.0, lo, hi) / size, p3 = clamp(t1 + 2.0, lo, hi) / size, p12 = clamp(t1 + w2 / w12, lo, hi) / size;
    float3 r = 0;
    r += t.SampleLevel(Lin, float2(p0.x, p0.y), 0).rgb * w0.x * w0.y;
    r += t.SampleLevel(Lin, float2(p12.x, p0.y), 0).rgb * w12.x * w0.y;
    r += t.SampleLevel(Lin, float2(p3.x, p0.y), 0).rgb * w3.x * w0.y;
    r += t.SampleLevel(Lin, float2(p0.x, p12.y), 0).rgb * w0.x * w12.y;
    r += t.SampleLevel(Lin, float2(p12.x, p12.y), 0).rgb * w12.x * w12.y;
    r += t.SampleLevel(Lin, float2(p3.x, p12.y), 0).rgb * w3.x * w12.y;
    r += t.SampleLevel(Lin, float2(p0.x, p3.y), 0).rgb * w0.x * w3.y;
    r += t.SampleLevel(Lin, float2(p12.x, p3.y), 0).rgb * w12.x * w3.y;
    r += t.SampleLevel(Lin, float2(p3.x, p3.y), 0).rgb * w3.x * w3.y;
    return saturate(r);
}
// Lanczos (a = 2, 4x4 texels): the sharpest of the four. Kept inside the
// range of the 2x2 texels around the point, so edges get no ringing.
float LanczosW(float x) {
    x = abs(x);
    if (x < 1e-4) return 1.0;
    if (x >= 2.0) return 0.0;
    float px = 3.14159265 * x;
    return 2.0 * sin(px) * sin(px * 0.5) / (px * px);
}
float3 Lanczos(Texture2D<float4> t, float2 uv) {
    float2 size;
    t.GetDimensions(size.x, size.y);
    const float2 act = ActiveOf(size);
    float2 sp = uv * act - 0.5;
    int2 b = int2(floor(sp));
    float2 f = sp - float2(b);
    int2 last = int2(act) - 1;
    float3 sum = 0, lo = 1e9, hi = -1e9;
    float wsum = 0;
    [unroll] for (int j = -1; j <= 2; ++j) {
        float wy = LanczosW(float(j) - f.y);
        [unroll] for (int i = -1; i <= 2; ++i) {
            float wx = LanczosW(float(i) - f.x);
            float3 c = t.Load(int3(clamp(b + int2(i, j), int2(0, 0), last), 0)).rgb;
            sum += c * wx * wy;
            wsum += wx * wy;
            if (i >= 0 && i <= 1 && j >= 0 && j <= 1) { lo = min(lo, c); hi = max(hi, c); }
        }
    }
    return saturate(clamp(sum / max(wsum, 1e-4), lo, hi));
}
float3 Nearest(Texture2D<float4> t, float2 uv) {
    float2 size;
    t.GetDimensions(size.x, size.y);
    const float2 act = ActiveOf(size);
    int2 p = clamp(int2(floor(uv * act)), int2(0, 0), int2(act) - 1);
    return saturate(t.Load(int3(p, 0)).rgb);
}
float3 Bilinear(Texture2D<float4> t, float2 uv) {
    float2 size;
    t.GetDimensions(size.x, size.y);
    const float2 act = ActiveOf(size);
    return saturate(t.SampleLevel(Lin, clamp(uv * act, 0.5, act - 0.5) / size, 0).rgb);
}
// The NR upscaler's filter (Grade2.w)
float3 Upscale(Texture2D<float4> t, float2 uv) {
    uint f = (uint)(Grade2.w + 0.5);
    if (f == 0) return Nearest(t, uv);
    if (f == 1) return Bilinear(t, uv);
    if (f == 3) return Lanczos(t, uv);
    return Bicubic(t, uv);
}
// At 100 % NR resolution the DLSS 5 image is 1:1 with the eye, so there is
// nothing to scale: the filter then shapes the 1:1 image instead -
// Nearest the raw pixels, Bilinear a light softening, Bicubic a light and
// Lanczos a stronger sharpening (kept near the 3x3 neighbourhood: no halos).
float3 NativeFilter(Texture2D<float4> t, int2 p) {
    uint f = (uint)(Grade2.w + 0.5);
    float2 size;
    t.GetDimensions(size.x, size.y);
    int2 last = int2(size) - 1;
    float3 c = saturate(t.Load(int3(clamp(p, int2(0, 0), last), 0)).rgb);
    if (f == 0) return c;
    float3 tent = 0, lo = c, hi = c;
    [unroll] for (int j = -1; j <= 1; ++j)
        [unroll] for (int i = -1; i <= 1; ++i) {
            float3 n = saturate(t.Load(int3(clamp(p + int2(i, j), int2(0, 0), last), 0)).rgb);
            float w = (i == 0 ? 2.0 : 1.0) * (j == 0 ? 2.0 : 1.0);
            tent += n * w;
            lo = min(lo, n); hi = max(hi, n);
        }
    tent /= 16.0;
    if (f == 1) return lerp(c, tent, 0.6);
    float k = f == 3 ? 1.0 : 0.45;
    float m = f == 3 ? 0.05 : 0.025; // a little beyond the neighbours: crisper edges, still no visible halo
    return saturate(clamp(c + k * (c - tent), lo - m, hi + m));
}
// "Upscaler detail": sharpens the DLSS 5 layer itself (not the game's image): the NR
// texture minus its blur at one NR texel, read around uv (the active part's UV), limited
// so edges get no halos. Added to the upscaled NR layer (or to DLSS 5's change, when the
// game's detail is kept).
float3 NrDetail(Texture2D<float4> t, float2 uv) {
    float2 size;
    t.GetDimensions(size.x, size.y);
    const float2 act = ActiveOf(size);
    const float2 sp = uv * act, lo = 0.5, hi = act - 0.5;
    const float o = 0.75;
    float3 c = t.SampleLevel(Lin, clamp(sp, lo, hi) / size, 0).rgb;
    float3 blur = 0.25 * (t.SampleLevel(Lin, clamp(sp + float2(-o, -o), lo, hi) / size, 0).rgb +
                          t.SampleLevel(Lin, clamp(sp + float2( o, -o), lo, hi) / size, 0).rgb +
                          t.SampleLevel(Lin, clamp(sp + float2(-o,  o), lo, hi) / size, 0).rgb +
                          t.SampleLevel(Lin, clamp(sp + float2( o,  o), lo, hi) / size, 0).rgb);
    return clamp(c - blur, -0.1, 0.1);
}
// Native fine detail of the region image that a network running at `ratio`
// (region pixels per NR pixel) cannot reproduce: image minus its blur at that
// scale, perceptual, limited so edges get no halos.
float3 NativeDetail(uint2 px, float ratio) {
    float2 texel = 1.0 / float2(Sizes.xy);
    float2 uv = (float2(px) + 0.5) * texel;
    float o = 0.5 * max(ratio, 1.0);
    float3 blur = 0.25 * (Perc(SrcIn.SampleLevel(Lin, uv + float2(-o, -o) * texel, 0).rgb) +
                          Perc(SrcIn.SampleLevel(Lin, uv + float2( o, -o) * texel, 0).rgb) +
                          Perc(SrcIn.SampleLevel(Lin, uv + float2(-o,  o) * texel, 0).rgb) +
                          Perc(SrcIn.SampleLevel(Lin, uv + float2( o,  o) * texel, 0).rgb));
    float3 d = Perc(SrcIn.Load(int3(px, 0)).rgb) - blur;
    return clamp(d, -0.08, 0.08);
}

// ---- DLSS Quality ------------------------------------------------------------
// DLSS 5 ran on a smaller picture. Mode.z & 1: DLSS SR / RR has scaled its result up (UColor) - what the small
// picture could not hold of the game's own detail goes back on top; without it (still loading, no memory) the small
// result is scaled up here. Mode.z & 2: DLAA (SrcIn = DLSS 5's result before it, nothing scaled).
// Grade.y: how far DLSS may go from DLSS 5's own change here. With DLSS 5 on every 2nd..4th frame the change is kept
// and moved for the frames in between: the edges DLSS draws anew would travel along as dark and light spots. SrcIn = the picture at the region's size (t0), NrOut = DLSS 5's small input (t1),
// OuterNr = its small output (t2), UColor = the result (u0); Sizes.xy = u0's size, Sizes.zw = DLSS 5's, Grade.x =
// how much of the detail.
[numthreads(8, 8, 1)]
void LoUp(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Sizes.xy)) return;
    if ((Mode.z & 2u) != 0) {
        const float3 own = SrcIn.Load(int3(id.xy, 0)).rgb;
        UColor[id.xy] = float4(saturate(own + clamp(UColor[id.xy].rgb - own, -Grade.y, Grade.y)), 1.0);
        return;
    }
    const float2 uv = min((float2(id.xy) + 0.5) / NrRect.zw, 1.0);
    g_act = float2(Sizes.zw);
    const float3 up = Bicubic(OuterNr, uv);
    const float3 detail = SrcIn.Load(int3(id.xy, 0)).rgb - Bicubic(NrOut, uv);
    float3 o = (Mode.z & 1u) != 0 ? UColor[id.xy].rgb : up;
    o += detail * Grade.x;
    if (Grade.y < 1.0) { const float3 own = up + detail; o = own + clamp(o - own, -Grade.y, Grade.y); }
    UColor[id.xy] = float4(saturate(o), 1.0);
}
// ---- DLSS Ray Reconstruction's inputs, made from the finished picture ----------
// It wants linear light, and as "albedo" the surfaces' own colour without the noise: the picture itself, with
// what differs from pixel to pixel by little (noise, compression) averaged out and edges kept.
[numthreads(8, 8, 1)]
void RrIn(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Sizes.zw)) return;
    UColor[id.xy] = float4(Dec(SrcIn.Load(int3(id.xy, 0)).rgb), 1.0);
}
[numthreads(8, 8, 1)]
void RrAlbedo(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Sizes.zw)) return;
    const int2 hi = int2(Sizes.zw) - 1;
    const float3 c = SrcIn.Load(int3(id.xy, 0)).rgb;
    float3 sum = c;
    float ws = 1.0;
    [unroll] for (int j = -2; j <= 2; ++j)
        [unroll] for (int i = -2; i <= 2; ++i) {
            if (i == 0 && j == 0) continue;
            const float3 q = SrcIn.Load(int3(clamp(int2(id.xy) + int2(i, j), int2(0, 0), hi), 0)).rgb;
            const float3 d = q - c;
            const float wq = exp(-dot(d, d) * 400.0) * exp(-0.25 * float(i * i + j * j));
            sum += q * wq; ws += wq;
        }
    UColor[id.xy] = float4(clamp(Dec(sum / ws), 0.01, 1.0), 1.0);
}
[numthreads(8, 8, 1)]
void RrConst(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Sizes.zw)) return;
    UColor[id.xy] = Params;
}
[numthreads(8, 8, 1)]
void RrOut(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Sizes.xy)) return;
    UColor[id.xy] = float4(Enc(UColor[id.xy].rgb), 1.0);
}

// ---- RTX Video Super Resolution ----------------------------------------------
// The network's input: the NR rectangle at the size the video really has there (Sizes.zw; 1:1 when that is not smaller).
// A bicubic filter as wide as the pixel is large, so nothing the video holds is lost and nothing flickers. Params.x: how
// many of the picture's pixels one of these covers.
float Cubic(float x) { x = abs(x); return x < 1.0 ? (1.5 * x - 2.5) * x * x + 1.0 : x < 2.0 ? ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0 : 0.0; }
[numthreads(8, 8, 1)]
void VsrIn(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Sizes.zw)) return;
    const int2 lo = int2(NrRect.xy), hi = lo + int2(NrRect.zw) - 1;
    const float r = Params.x;
    if (r < 1.001) { UColor[id.xy] = float4(Perc(SrcIn.Load(int3(min(lo + int2(id.xy), hi), 0)).rgb), 1.0); return; }
    const float2 c = (float2(id.xy) + 0.5) * r;            // this pixel's centre in the rectangle
    const int2 a = int2(floor(c - 2.0 * r)), b = int2(ceil(c + 2.0 * r));
    float4 sum = 0;
    for (int y = a.y; y < b.y; ++y) {
        const float wy = Cubic((y + 0.5 - c.y) / r);
        if (wy == 0.0) continue;
        for (int x = a.x; x < b.x; ++x) {
            const float w = wy * Cubic((x + 0.5 - c.x) / r);
            if (w != 0.0) sum += w * float4(Perc(SrcIn.Load(int3(clamp(lo + int2(x, y), lo, hi), 0)).rgb), 1.0);
        }
    }
    UColor[id.xy] = float4(saturate(sum.rgb / sum.a), 1.0);
}
// The game's picture with the network's result (NrOut) in the NR rectangle: what everything after it takes for the
// game's own. Mode.y: the network ran. Mask: how wide it fades out at the rectangle's left, top, right, bottom edge.
[numthreads(8, 8, 1)]
void VsrOut(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Sizes.xy)) return;
    float4 o = SrcIn.Load(int3(id.xy, 0));
    const int2 p = int2(id.xy) - int2(NrRect.xy), s = int2(NrRect.zw);
    if (Mode.y != 0 && all(p >= 0) && all(p < s)) {
        const float3 v = NrOut.Load(int3(p, 0)).rgb;
        const float3 n = (Mode.x != 0 ? v : Dec(v)) + max(o.rgb - 1.0, 0.0); // (a brighter than white pixel keeps its light)
        const float4 e = float4(p + 0.5, float2(s) - p - 0.5) / max(Mask, 1e-3); // (0: no fade there)
        o.rgb = lerp(o.rgb, n, smoothstep(0.0, 1.0, saturate(min(min(e.x, e.y), min(e.z, e.w)))));
    }
    UColor[id.xy] = o;
}

// NR output -> region, feathered fovea blend, optional outline. With the
// outer pass, the low-resolution NR of the whole eye fills everything outside
// the fovea, so the processed look never ends at a visible edge.
[numthreads(8, 8, 1)]
void Composite(uint3 gid : SV_DispatchThreadID) {
    // (4.6.3) Mode.zw: where the part of the region this pass writes begins - with a fovea and post-processing
    // only the box around DLSS 5's rectangle is composited (Post reads the eye itself outside it)
    const uint3 id = uint3(gid.xy + Mode.zw, 0);
    if (any(id.xy >= Sizes.xy)) return;
    float4 orig = SrcIn.Load(int3(id.xy, 0));
    float2 luv = (float2(id.xy) + 0.5 - NrRect.xy) / NrRect.zw;     // UV in the NR rectangle
    bool inside = all(luv >= 0.0) && all(luv <= 1.0);
    float w = 0;
    float dist = 2;
    if ((Mode.y & F_FOVEATED) != 0) {
        float2 q = (luv - Mask.xy) / max(Mask.zw, 1e-4);
        float2 a = abs(q);
        dist = lerp(max(a.x, a.y), length(q), saturate(Params.z));
    }
    if ((Mode.y & F_NR_OK) != 0 && inside) {
        w = Params.x;
        if ((Mode.y & F_FOVEATED) != 0) {
            float f = max(Params.y, 1e-3);
            w *= 1.0 - smoothstep(1.0 - f, 1.0, dist);
        }
    }
    const bool up = (Mode.y & F_UPSCALE) != 0;
    // base: the original, or (outer pass) the low-resolution NR of the whole eye
    const bool resid = (Mode.y & F_RESID) != 0, reuse = (Mode.y & F_REUSE) != 0;
    // Where DLSS 5 has no history: a pixel that came into the NR region since the last frame
    // (from outside it, or from its outermost band - the network clamps its history there).
    // On a fast head turn (games at 45 fps through XRBridge32 or OpenComposite turn far per
    // frame) that band reached past the guard into the fovea and smeared there: the fovea
    // "dragged" against the rest of the view. Those pixels show the game's own image until
    // the network has a history for them (a frame or two later).
    // (4.6.5: with "DLSS 5 runs 1 in 2 / 1 in 3" that band comes with DLSS 5's change - NrOut.a, below - so the
    // frames in between show the same band as the frame DLSS 5 ran on)
    const bool stab = (Mode.y & F_STAB) != 0;
    if (w > 0 && !reuse && !stab && (Mode.y & F_MOTION) != 0) w *= HistW(luv);
    float3 base = orig.rgb;
    if ((Mode.y & F_OUTER) != 0) {
        float2 euv = (float2(id.xy) + 0.5) / float2(Sizes.xy);
        // reused with the inner pass (every 2nd / 3rd frame): its last change, moved by the head turn since then
        if ((Mode.y & F_OREUSE) != 0) euv = WarpEyePx(float2(id.xy) + 0.5) / EyeSizes.zw;
        // bilinear: the periphery's own low resolution needs no sharp filter (the upscaler's filter and
        // its detail restore ran over the whole eye here before - most of the outer pass' cost)
        float3 o = saturate(OuterNr.SampleLevel(Lin, euv, 0).rgb);
        if (resid) o = all(euv >= 0.0) && all(euv <= 1.0) ? saturate(Perc(orig.rgb) + (o * 2.0 - 1.0)) : Perc(orig.rgb);
        else o = saturate(o);
        float3 lin = Mode.x != 0 ? o : Dec(o) + max(orig.rgb - 1.0, 0.0);
        base = lerp(orig.rgb, lin, Params.x);
    }
    float3 result = base;
    float rconf = 1.0; // a reused change: how much of its fine detail still fits this frame's image
    float2 ruv = luv; // where in the residual this pixel is (moved with the head when reused)
    g_act = (Mode.y & F_NATIVE) != 0 ? NrRect.zw : float2(Sizes.zw); // native: NR ran on NrRect's pixels; otherwise on the active Sizes.zw
    float2 nsz;
    NrOut.GetDimensions(nsz.x, nsz.y);
    float hw_cur = 1.0;  // (4.6.9) where DLSS 5 would have a history after one frame (as HistW with a run on every frame)
    bool came_in = false; // (4.6.9) came into view since DLSS 5's run
    // (4.6.9) "1 in 2 / 3 / 4" in a turn: DLSS 5's history misses all that came into view since its run before - two,
    // three or four frames of the turn, a band at the leading edge two to four times as wide as with DLSS 5 on every
    // frame; and on the frames in between all that came into view since the run showed the game's image too, the run's
    // own band moving inward with the picture. A strip along the leading edge without DLSS 5's look, pulsing in step
    // with DLSS 5. Now the band is the one DLSS 5 on every frame would leave - where the pixel was one frame ago
    // (Grade.y: 1 / frames since the run, or on the frame it runs on 1 / frames since the run before) against the
    // region's edge - and beyond it what has no change of DLSS 5's gets its look from the rule (ResidModel).
    [branch] if (w > 0 && stab && Grade.y > 0.0) {
        const float2 epx = CurRect.xy + luv * CurRect.zw, wpx = WarpEyePxHead(epx);
        const float2 p1 = epx + (wpx * EyeSizes.xy / max(EyeSizes.zw, 1.0) - epx) * Grade.y;
        const float2 prc = (p1 - CurRect.xy) / CurRect.zw;
        const float2 edge = min(prc, 1.0 - prc) * CurRect.zw;
        const float ramp = max(16.0, 0.03 * min(CurRect.z, CurRect.w));
        hw_cur = wpx.x < -1e8 ? 0.0 : saturate((min(edge.x, edge.y) - 4.0) / ramp);
    }
    if (w > 0 && reuse) {
        ruv = (WarpEyePx(CurRect.xy + luv * CurRect.zw) - PrevRect.xy) / PrevRect.zw;
        came_in = any(ruv < 0.0) || any(ruv > 1.0);
        if (came_in) w = stab && Grade.y > 0.0 ? w * hw_cur : 0.0; // came into view since: original (4.6.9: or the rule)
        // (4.6.0) "DLSS 5 runs 1 in 2 / 1 in 3": the change is only right where the image is still what DLSS 5
        // saw. Its last input (at its resolution, moved with the head like the change) against this frame's
        // image averaged over the same footprint: where something moved or came out from behind something,
        // most of the reused change is left out - no doubled edges or trails flickering on every 2nd frame.
        // (4.6.5: with F_STAB that is measured around the pixel, not at it - ReuseMask, below)
        if (w > 0 && !stab && (Mode.y & F_RCONF) != 0) {
            float2 csz;
            Was.GetDimensions(csz.x, csz.y);
            const float2 act = g_act;
            const float3 was = Was.SampleLevel(Lin, clamp(ruv * act, 0.5, act - 0.5) / csz, 0).rgb;
            const float2 texel = 1.0 / float2(Sizes.xy);
            const float2 uv0 = (float2(id.xy) + 0.5) * texel;
            const float o = (Mode.y & F_NATIVE) != 0 ? 0.0 : 0.25 * max(NrRect.z / max(float(Sizes.z), 1.0), 1.0);
            // (this frame's image over the footprint of one of DLSS 5's pixels: four readings - one where DLSS 5
            // runs at the image's own resolution, 4.6.3)
            float3 now;
            [branch] if (o <= 0.0) now = Perc(SrcIn.SampleLevel(Lin, uv0, 0).rgb);
            else
                now = 0.25 * (Perc(SrcIn.SampleLevel(Lin, uv0 + float2(-o, -o) * texel, 0).rgb) + Perc(SrcIn.SampleLevel(Lin, uv0 + float2( o, -o) * texel, 0).rgb) +
                              Perc(SrcIn.SampleLevel(Lin, uv0 + float2(-o,  o) * texel, 0).rgb) + Perc(SrcIn.SampleLevel(Lin, uv0 + float2( o,  o) * texel, 0).rgb));
            float d0 = Max3(abs(now - was));
            // (4.6.3) Where the image is no longer what DLSS 5 saw:
            // 1. the change is looked for nearby first - what moved a few pixels (walking, something passing,
            //    the game's camera drifting) takes its change along with it (two rings of 8, 2.5 and 6 pixels of
            //    DLSS 5's resolution), and
            // 2. what still does not match gets the change *blurred* (below) - DLSS 5's light and tone stay, only
            //    its fine detail waits for the next run.
            if (d0 > 0.04) {
                float2 best = 0;
                for (int k = 0; k < 16; ++k) {
                    const float a = 0.785398 * float(k & 7) + (k < 8 ? 0.0 : 0.392699);
                    const float2 off = float2(cos(a), sin(a)) * (k < 8 ? 2.5 : 6.0);
                    const float3 wc = Was.SampleLevel(Lin, clamp(ruv * act + off, 0.5, act - 0.5) / csz, 0).rgb;
                    const float3 dc = abs(now - wc);
                    const float d = max(dc.r, max(dc.g, dc.b)) + 0.004 * (k < 8 ? 1.0 : 2.0); // (the nearer one when equal)
                    if (d < d0) { d0 = d; best = off; }
                }
                ruv += best / act;
            }
            rconf = 1.0 - smoothstep(0.05, 0.18, d0);
        }
    }
    float3 xfade = 0; // (4.6.5) what is left of the run before (see ResidDelta)
    float4 ma = float4(1.0, 1.0, 1.0, 0.0); // (4.6.5) DLSS 5's look as a rule (ResidModel): a, and how much of the picture there moves
    float2 mp = 0, mwh = 1, msz = 1;
    float mrow = 1;
    float4 nr1 = 0;
    if (w > 0 && resid && stab) {
        const float2 np = clamp(ruv * g_act, 0.5, g_act - 0.5);
        nr1 = NrOut.SampleLevel(Lin, np / nsz, 0); // (.a: where DLSS 5 has a history - ResidualT; .rgb: the change, read once)
        // (4.6.9, above) DLSS 5's band where one frame's turn leaves none: its look from the rule there; where nothing
        // moved the two bands are the same and this is DLSS 5's band as before
        if (Grade.y > 0.0) { if (!came_in) w *= max(nr1.a, hw_cur); }
        else w *= nr1.a;
        Model.GetDimensions(msz.x, msz.y);
        mwh = ceil(g_act * 0.25);
        mp = clamp(ruv * g_act * 0.25, 0.5, mwh - 0.5);
        mrow = ceil(float(Sizes.w) * 0.25); // (b lies under a: the height ResidModel ran with - DLSS 5's texture, padded at 1:1)
        ma = Model.SampleLevel(Lin, mp / msz, 0);
        rconf = 1.0 - ma.a;
        [branch] if (reuse) {
            // (what has moved on since DLSS 5's run - ReuseMask, in Was' place)
            float2 ksz;
            Was.GetDimensions(ksz.x, ksz.y);
            rconf = min(rconf, 1.0 - Was.SampleLevel(Lin, clamp(luv * g_act * 0.125, 0.5, ceil(g_act * 0.125) - 0.5) / ksz, 0).x);
        }
        if (Grade.y > 0.0) rconf = came_in ? 0.0 : min(rconf, nr1.a + 1.0 - hw_cur);
        [branch] if (Grade.x > 0.0) {
            float2 dsz;
            XDelta.GetDimensions(dsz.x, dsz.y);
            xfade = XDelta.SampleLevel(Lin, clamp(np * 0.5, 0.5, max(floor(g_act * 0.5) - 0.5, 0.5)) / dsz, 0).rgb * (2.0 * Grade.x * rconf);
        }
    }
    if (w > 0 && resid) {
        // DLSS 5's change, upscaled, on the full-resolution original: the
        // game's own detail stays at any NR resolution
        float3 r;
        [branch] if (up) r = Upscale(NrOut, ruv) * 2.0 - 1.0;
        else if (stab) r = saturate(nr1.rgb) * 2.0 - 1.0; // (the same reading as Bilinear's)
        else r = Bilinear(NrOut, ruv) * 2.0 - 1.0;
        if (up && Grade2.z > 0) r += rconf * Grade2.z * 1.5 * NrDetail(NrOut, ruv) * 2.0; // DLSS 5's change sharpened (stored x0.5)
        [branch] if (rconf < 0.98) {
            float3 rs;
            [branch] if (stab) {
                // (4.6.5) where DLSS 5's change itself does not fit: its look made from this frame's own pixels
                // (ResidModel) - on the frame DLSS 5 ran on as on the ones in between
                const float3 mb = Model.SampleLevel(Lin, (mp + float2(0.0, mrow)) / msz, 0).rgb;
                const float3 po = Perc(orig.rgb);
                rs = saturate(ma.rgb * po + mb) - po;
            } else {
                // the change without its fine detail: its light and tone stay - nothing doubled where the image
                // moved on (a disc of about 5 pixels of DLSS 5's resolution)
                float3 rb = Bilinear(NrOut, ruv);
                for (int k = 0; k < 8; ++k) {
                    const float a = 0.785398 * float(k);
                    rb += Bilinear(NrOut, ruv + float2(cos(a), sin(a)) * (k & 1 ? 5.0 : 2.5) / g_act);
                }
                rs = rb / 9.0 * 2.0 - 1.0;
            }
            r = lerp(rs, r, rconf);
        }
        float3 nr = saturate(Perc(orig.rgb) + r + xfade);
        if (Mode.x != 0) result = lerp(base, nr, w);
        else result = lerp(base, Dec(nr) + max(orig.rgb - 1.0, 0.0), w);
    } else if (w > 0) {
        float3 nr;
        if ((Mode.y & F_NATIVE) != 0) {
            const int2 np = int2(id.xy) - int2(NrRect.xy);
            nr = up ? NativeFilter(NrOut, np) : saturate(NrOut.Load(int3(np, 0)).rgb); // exact pixel (+ the chosen filter)
        } else {
            g_act = float2(Sizes.zw); // the active part of the texture holds the rectangle
            nr = up ? Upscale(NrOut, luv) : Bilinear(NrOut, luv);
        }
        if (up && Grade2.z > 0 && (Mode.y & F_NATIVE) == 0) // the DLSS 5 layer sharpened where it is upscaled (its own
            nr = saturate(nr + Grade2.z * 1.5 * NrDetail(NrOut, luv)); // texels; not the game's image; 1:1 = nothing to restore)
        if (Mode.x != 0) result = lerp(base, nr, w);
        else result = lerp(base, Dec(nr) + max(orig.rgb - 1.0, 0.0), w);
    }
    if ((Mode.y & F_BORDER) != 0 && (Mode.y & F_FOVEATED) != 0 && inside) {
        float px = 1.0 / max(1.0, min(Mask.z * NrRect.z, Mask.w * NrRect.w));
        if (abs(dist - 1.0) < 2.0 * px) result = Mode.x != 0 ? float3(0.0, 0.9, 1.0) : float3(0.0, 0.79, 1.0);
    }
    UColor[id.xy] = float4(result, orig.a);
}

// ---- post-processing over the whole eye (source: composited image) ---------
float3 ToP(float3 c) { return Mode.x != 0 ? saturate(c) : Enc(c); }   // to perceptual
float3 Tap(float2 uv) { return ToP(SrcIn.SampleLevel(Lin, uv, 0).rgb); }
// (4.6.3) Post with a fovea: the composited image holds only the box around DLSS 5's rectangle (Rot2: x0, y0,
// x1, y1 in region pixels, one pixel inside what the composite wrote; none when x1 <= x0) - outside it Post reads
// the eye image itself (OuterNr). One whole-eye pass less than compositing everything first.
bool InBox(int2 p) { return Rot2.z <= Rot2.x || (p.x >= Rot2.x && p.y >= Rot2.y && p.x < Rot2.z && p.y < Rot2.w); }
float4 PLoad(int2 p) {
    float4 a;
    [branch] if (InBox(p)) a = SrcIn.Load(int3(p, 0));
    else a = OuterNr.Load(int3(p, 0));
    return a;
}
float3 PTap(float2 uv) {
    float3 a;
    [branch] if (InBox(int2(uv * float2(Sizes.xy)))) a = SrcIn.SampleLevel(Lin, uv, 0).rgb;
    else a = OuterNr.SampleLevel(Lin, uv, 0).rgb;
    return ToP(a);
}

// ---- Dehaze: Clarity 1.5 by Ioxa (ReShade), its defaults ---------------------
// A large blur of the luma, inverted and hard-light blended back on the luma,
// mid-tones only (blend-if 50..205), dark halos 0.4, light 0. Clarity blurs in four
// passes, two of them at half and full resolution (29 taps a pixel there); the blur
// is wide and smooth, so here it all runs at 1/4 resolution - the luma reduced once
// (4 taps), one vertical and one horizontal pass of the same kernel widened by
// sqrt 2 (two passes of it in Clarity), and Post reads it with one tap: about 1/30
// of the GPU work for the same look.
static const float kDhOff[15] = { 0.0, 1.4953705027, 3.4891992113, 5.4830312105, 7.4768683759, 9.4707125766, 11.4645656736,
    13.4584295168, 15.4523059431, 17.4461967743, 19.4401038149, 21.43402885, 23.4279736431, 25.4219399344, 27.4159294386 };
static const float kDhW[15] = { 0.0443266667, 0.0872994708, 0.0820892038, 0.0734818355, 0.0626171681, 0.0507956191, 0.0392263968,
    0.0288369812, 0.0201808877, 0.0134446557, 0.0085266392, 0.0051478359, 0.0029586248, 0.0016187257, 0.0008430913 };
static const float3 kDhLuma = float3(0.32786885, 0.655737705, 0.0163934436);
#define DH_OFFSET 2.8284271 // Clarity's 2 x sqrt 2 (its two blur passes a direction in one)
// Sizes.xy = full-resolution region, Sizes.zw = this pass' output size
[numthreads(8, 8, 1)]
void DehazeH1(uint3 id : SV_DispatchThreadID) {      // composited image (SrcIn) -> 1/4, its luma (4x4 average)
    uint2 od = Sizes.zw; // this pass' output size
    if (any(id.xy >= od)) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(od);
    float2 px = 1.0 / float2(Sizes.xy);
    float3 c = Tap(uv + float2(-1, -1) * px) + Tap(uv + float2(1, -1) * px) + Tap(uv + float2(-1, 1) * px) + Tap(uv + float2(1, 1) * px);
    UDepth[id.xy] = dot(c * 0.25, kDhLuma);
}
[numthreads(8, 8, 1)]
void DehazeV(uint3 id : SV_DispatchThreadID) {       // 1/4 -> 1/4, vertical
    uint2 od = Sizes.zw; // this pass' output size
    if (any(id.xy >= od)) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(od);
    float py = DH_OFFSET / float(Sizes.y);
    float c = SrcIn.SampleLevel(Lin, uv, 0).r * kDhW[0];
    [loop] for (int i = 1; i < 15; ++i)
        c += (SrcIn.SampleLevel(Lin, uv + float2(0, kDhOff[i] * py), 0).r + SrcIn.SampleLevel(Lin, uv - float2(0, kDhOff[i] * py), 0).r) * kDhW[i];
    UDepth[id.xy] = c;
}
[numthreads(8, 8, 1)]
void DehazeH2(uint3 id : SV_DispatchThreadID) {      // 1/4 -> 1/4, horizontal
    uint2 od = Sizes.zw; // this pass' output size
    if (any(id.xy >= od)) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(od);
    float px = DH_OFFSET / float(Sizes.x);
    float c = SrcIn.SampleLevel(Lin, uv, 0).r * kDhW[0];
    [loop] for (int i = 1; i < 15; ++i)
        c += (SrcIn.SampleLevel(Lin, uv + float2(kDhOff[i] * px, 0), 0).r + SrcIn.SampleLevel(Lin, uv - float2(kDhOff[i] * px, 0), 0).r) * kDhW[i];
    UDepth[id.xy] = c;
}
// ClarityFinal: the blurred luma (NrOut = the 1/4 texture, one tap), then the blend
float3 Dehaze(float3 orig, float2 uv, float strength) {
    float color = NrOut.SampleLevel(Lin, uv, 0).r;
    float luma = max(dot(orig, kDhLuma), 1e-5);
    float3 chroma = orig / luma;
    float sharp = 1.0 - color;
    sharp = (luma + sharp) * 0.5;
    float sharpMin = lerp(0.0, 1.0, smoothstep(0.0, 1.0, sharp));
    float sharpMax = sharpMin;
    sharpMin = lerp(sharp, sharpMin, 0.4);   // dark halos 0.4
    sharpMax = lerp(sharp, sharpMax, 0.0);   // light halos 0
    sharp = lerp(sharpMin, sharpMax, step(0.5, sharp));
    // hard light
    sharp = lerp(2 * luma * sharp, 1.0 - 2 * (1.0 - luma) * (1.0 - sharp), step(0.50, sharp));
    // blend-if: mid-tones (50 .. 205 of 255)
    float bd = (50.0 / 255.0) + 0.0001, bl = (205.0 / 255.0) - 0.0001;
    float mix = dot(orig, 0.333333);
    float mask = smoothstep(bd - bd * 0.2, bd + bd * 0.2, mix);
    mask = lerp(mask, 0.0, smoothstep(bl - bl * 0.2, bl + bl * 0.2, mix));
    sharp = lerp(luma, sharp, mask);
    return saturate(lerp(luma, sharp, strength) * chroma);
}

[numthreads(8, 8, 1)]
void Post(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Sizes.xy)) return;
    float2 texel = 1.0 / float2(Sizes.xy);
    float2 uv = (float2(id.xy) + 0.5) * texel;
    float4 center = PLoad(int2(id.xy));
    float3 c = ToP(center.rgb);

    // The 3x3 neighbourhood, read once for FXAA, sharpening, detail and Advanced Sharpen (they used to
    // read up to 16 taps between them, and Advanced Sharpen a full pass of its own; exact texel loads,
    // the edge repeated)
    // (4.6.3: only the taps the chosen effects use - Sharpen alone reads the four direct neighbours, FXAA alone
    // the four diagonal ones; Detail and Advanced Sharpen all eight. Sharpen alone - the commonest setting -
    // read eight before.)
    float3 t00 = c, t10 = c, t20 = c, t01 = c, t21 = c, t02 = c, t12 = c, t22 = c;
    const bool all8 = Grade2.y > 0 || Rot1.x > 0;
    const int2 mx2 = int2(Sizes.xy) - 1;
    const int2 p = int2(id.xy);
    if (all8 || Grade.x > 0) {
        t10 = ToP(PLoad(clamp(p + int2(0, -1), 0, mx2)).rgb); t01 = ToP(PLoad(clamp(p + int2(-1, 0), 0, mx2)).rgb);
        t21 = ToP(PLoad(clamp(p + int2(1, 0), 0, mx2)).rgb);  t12 = ToP(PLoad(clamp(p + int2(0, 1), 0, mx2)).rgb);
    }
    if (all8 || Grade2.x > 0) {
        t00 = ToP(PLoad(clamp(p + int2(-1, -1), 0, mx2)).rgb); t20 = ToP(PLoad(clamp(p + int2(1, -1), 0, mx2)).rgb);
        t02 = ToP(PLoad(clamp(p + int2(-1, 1), 0, mx2)).rgb);  t22 = ToP(PLoad(clamp(p + int2(1, 1), 0, mx2)).rgb);
    }
    // Advanced Sharpen (4.6.0: folded into this pass when it is the only post effect - the same filter as
    // fx_passes.hlsl's AdvSharpen, on the image before Dehaze as there). Rot1.x strength, Rot1.y outline guard.
    if (Rot1.x > 0) {
        float l[9] = {Luma(t00), Luma(t10), Luma(t20), Luma(t01), Luma(c), Luma(t21), Luma(t02), Luma(t12), Luma(t22)};
        float mean = (l[0] + l[1] + l[2] + l[3] + l[4] + l[5] + l[6] + l[7] + l[8]) / 9.0;
        float var = 0.0;
        [unroll] for (int k = 0; k < 9; ++k) var += (l[k] - mean) * (l[k] - mean);
        float rms = sqrt(var / 9.0);
        float blur = (4.0 * l[4] + 2.0 * (l[1] + l[3] + l[5] + l[7]) + (l[0] + l[2] + l[6] + l[8])) / 16.0;
        float gain = Rot1.x * 0.7 / (rms * 8.0 + 0.12);
        float guard = lerp(1.0, saturate(1.0 - (rms - 0.06) * 8.0), Rot1.y);
        float d = (l[4] - blur) * gain * guard;
        d = sign(d) * (1.0 - exp(-abs(d) * 8.0)) / 8.0;
        c = saturate(c + d);
    }
    if (Rot0.w > 0) c = Dehaze(c, uv, Rot0.w); // Rot0.w: dehaze strength (Post does not use the rotation)
    // FXAA (edge-directed blend, FXAA-PC style)
    if (Grade2.x > 0) {
        float lNW = Luma(t00), lNE = Luma(t20), lSW = Luma(t02), lSE = Luma(t22);
        float lM = Luma(c);
        float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));
        float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
        if (lMax - lMin > max(0.0312, lMax * 0.125)) {
            float2 dir = float2(-((lNW + lNE) - (lSW + lSE)), (lNW + lSW) - (lNE + lSE));
            float reduce = max((lNW + lNE + lSW + lSE) * 0.03125, 1.0 / 128.0);
            float rcpMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
            dir = clamp(dir * rcpMin, -8.0, 8.0) * texel;
            float3 a = 0.5 * (PTap(uv + dir * (1.0 / 3.0 - 0.5)) + PTap(uv + dir * (2.0 / 3.0 - 0.5)));
            float3 b = a * 0.5 + 0.25 * (PTap(uv - dir * 0.5) + PTap(uv + dir * 0.5));
            float lB = Luma(b);
            float3 aa = (lB < lMin || lB > lMax) ? a : b;
            c = lerp(c, aa, Grade2.x);
        }
    }
    // contrast-adaptive sharpening (CAS-style)
    if (Grade.x > 0) {
        float3 n = t10, s = t12, e = t21, w = t01;
        float3 mn = min(c, min(min(n, s), min(e, w)));
        float3 mx = max(c, max(max(n, s), max(e, w)));
        float3 amp = sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 1e-4)));
        float3 wt = -amp / lerp(8.0, 5.0, Grade.x);
        c = saturate((c + wt * (n + s + e + w)) / (1.0 + 4.0 * wt));
    }
    // detail sharpening: lifts fine texture detail (1-pixel frequencies) on
    // luma only, so it adds no colour noise; the boost is limited per pixel so
    // edges don't get halos (that is what the contrast-adaptive pass is for)
    if (Grade2.y > 0) {
        float l00 = Luma(t00), l10 = Luma(t10), l20 = Luma(t20), l01 = Luma(t01);
        float l21 = Luma(t21), l02 = Luma(t02), l12 = Luma(t12), l22 = Luma(t22);
        float lc = Luma(c);
        float blur = (4.0 * lc + 2.0 * (l10 + l01 + l21 + l12) + (l00 + l20 + l02 + l22)) / 16.0;
        float d = clamp(lc - blur, -0.05, 0.05);   // small details only: big edges are capped
        c = saturate(c + Grade2.y * 2.0 * d);
    }
    // contrast, saturation, colour tone
    c = (c - 0.5) * (1.0 + Grade.y) + 0.5;
    float l = Luma(c);
    c = lerp(l.xxx, c, Grade.z);
    c *= float3(1.0 + 0.10 * Grade.w, 1.0 + 0.015 * Grade.w, 1.0 - 0.10 * Grade.w); // warm (+) / cold (-)
    c = saturate(c);
    float3 outc = Mode.x != 0 ? c : Dec(c) + max(center.rgb - 1.0, 0.0);
    UColor[id.xy] = float4(outc, center.a);
}

)HLSL";

// Store pass (vs_5_0 / ps_5_0): copies the RGBA16F stage texture into a
// render target whose format compute shaders cannot write (e.g. B8G8R8A8).
inline constexpr char kStoreHlsl[] = R"HLSL(
Texture2D<float4> Stage : register(t0);
float4 StoreVS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 StorePS(float4 pos : SV_Position) : SV_Target {
    return Stage.Load(int3(pos.xy, 0));
}
)HLSL";

} // namespace nvr
