// Neural Rendering VR - GPL-3.0-or-later
// Frame generation compute shaders (cs_5_0, compiled at run time).
//
// Method (studied from AMD FidelityFX's frame interpolation and OFXR-Bridge's
// frame synthesis, written anew for VR): the head's rotation between two
// frames is known exactly from the eye poses, so it is taken out first - the
// newer frame is turned into the older frame's camera. What is left (objects
// moving, the head's translation, parallax) is measured as optical flow by a
// coarse-to-fine block search on luma, in both directions (wide at the coarsest
// level: stick turns move the whole world far). A frame between them is made for
// an in-between camera (slerp of the two poses); each pixel takes the motion under
// which both frames agree, and the older frame is blended in only as far as it
// agrees with the newest - elsewhere the newest frame alone (as VectorXR and
// OFXR-Bridge do): no double images. Reads are sharp (Catmull-Rom).
// A head-locked candidate (HUD, cockpit) is searched too, so screen-fixed
// parts stay still. The frame is assembled at full resolution.
#pragma once

namespace nvr {

// Must match struct FgConstants in engine_fg.cpp (60 DWORDs).
inline constexpr char kFgHlsl[] = R"HLSL(
cbuffer C : register(b0) {
    uint4  Size;      // eye w,h ; dispatch w,h
    uint4  Mode;      // x: stored values are perceptual ; y: level ; z: flags ; w: candidates / count
    float4 TanA;      // left, right, up, down of frame A (older)
    float4 TanB;      // of frame B (newer)
    float4 TanT;      // of the frame being made
    float4 MBA0;      // rows: A-camera direction -> B-camera direction
    float4 MBA1;
    float4 MBA2;
    float4 MTA0;      // T-camera direction -> A-camera direction
    float4 MTA1;
    float4 MTA2;
    float4 MAB0;      // B-camera direction -> A-camera direction
    float4 MAB1;
    float4 MAB2;
    float4 Params;    // t ; flow grid w ; flow grid h ; occlusion sharpness
};

#define FL_LINEAR_SRC 1u   // ingest: the source holds linear values
#define FL_HUD        2u   // flow: try the head-locked motion too; generate: and per pixel, the screen-fixed read
#define FL_EXTRA      8u   // generate: beyond the newest frame (low latency)
#define FL_FIRST      16u  // flow: coarsest level (no predictor)
#define FL_NOMOTION   32u  // generate: no flow (first pair / scene cut): rotation only
#define FL_FINAL      128u // flow: the last (finest) level searched
#define FL_COPY_A     64u  // generate: t = 0 - the older frame itself, turned to this camera (AER mode)
#define FL_BIDIR      2048u // FgOfxr: keep the flow only where the forward flow leads back (OFXR's "bidirectional", NVIDIA)
#define FL_FASTPATCH  4096u // FgOfxr: OFXR's fast_stationary_patch (its NVIDIA Fast routes)
#define FL_GAIN       16384u // FgOfxr: compare with A brought to B's brightness (a fade; NVIDIA's flow, which does not see it)
#define FL_CUT        8192u // FgOfxr: scene cut / first pair - the newest frame (OFXR: scene_changed)
#define FL_DGCUT      32768u // generate, DLSS Gen's frame: T1 = the newest frame, MAB / TanB = this camera -> its camera (see CutSeen)
#define FL_XSPLAT     512u // generate (extrapolation): T4 = what arrives at each coarse cell s frames on (FgXGather)

Texture2D<float4> T0 : register(t0);
Texture2D<float4> T1 : register(t1);
Texture2D<float4> T2 : register(t2);
Texture2D<float4> T3 : register(t3);
Texture2D<float4> T4 : register(t4);
Texture2D<float4> T5 : register(t5);
Texture2D<float4> T6 : register(t6);
RWTexture2D<float4> U0 : register(u0);
RWTexture2D<float4> U1 : register(u1);
SamplerState Lin : register(s0);

float Enc1(float v) { v = saturate(v); return v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055; }
float LumaP(float3 c) {
    if ((Mode.x) == 0) {
        // HDR (linear floating-point eye images): values above 1 were clipped, so every bright
        // area - sky, lamps, highlights - was one flat colour to the motion search. Brights are
        // rolled off smoothly instead, with one scale for the three channels (hue kept; as
        // CheekyFoveatedDLSS 0.7 does for its optical flow input): unchanged below 0.5 linear
        c = max(c, 0.0);
        const float m = max(max(c.r, c.g), c.b);
        if (m > 0.5) c *= (0.5 + 0.5 * (1.0 - exp(-(m - 0.5) * 2.0))) / m;
        c = float3(Enc1(c.r), Enc1(c.g), Enc1(c.b));
    }
    return dot(saturate(c), float3(0.299, 0.587, 0.114));
}
float3 Dir(float2 uv, float4 tan) { return float3(lerp(tan.x, tan.y, uv.x), lerp(tan.z, tan.w, uv.y), -1.0); }
float3 Rot(float4 r0, float4 r1, float4 r2, float3 d) { return float3(dot(r0.xyz, d), dot(r1.xyz, d), dot(r2.xyz, d)); }
// direction -> uv in a camera; returns false behind it
bool Proj(float3 d, float4 tan, out float2 uv) {
    uv = 0;
    if (d.z > -1e-4) return false;
    float2 t = d.xy / -d.z;
    uv = float2((t.x - tan.x) / (tan.y - tan.x), (t.y - tan.z) / (tan.w - tan.z));
    return true;
}
bool Inside(float2 uv) { return all(uv >= 0.0) && all(uv <= 1.0); }

// ---- ingest: the shared eye image -> history (RGBA16F) ----------------------
// Values that are not numbers (NaN / infinity: some HDR games write a few, and one is
// enough to spread through a network's whole output - DLSS Gen) never reach the
// history: such a channel becomes 0 (bit test - a compiler may fold x != x away)
float4 Finite(float4 v) {
    const uint4 b = asuint(v) & 0x7F800000u;
    return float4(b.x == 0x7F800000u ? 0.0 : v.x, b.y == 0x7F800000u ? 0.0 : v.y, b.z == 0x7F800000u ? 0.0 : v.z,
                  b.w == 0x7F800000u ? 1.0 : v.w);
}
[numthreads(8, 8, 1)]
void FgIngest(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.xy)) return;
    if ((Mode.z & 256u) != 0) { // reduced resolution (edge fill): a k x k average, k = the ratio (2 to 4)
        uint sw, sh;
        T0.GetDimensions(sw, sh);
        const int k = clamp((int)round(float(sw) / float(max(Size.x, 1u))), 1, 4);
        const int2 p = int2(id.xy) * k;
        if ((Mode.z & 1024u) != 0) { // (4.6.3) a rim capture: only the strips along the sides are new in T0 (EyePlan::rim_in)
            const float2 uvp = (float2(id.xy) + 0.5) / float2(Size.xy);
            if (min(min(uvp.x, 1.0 - uvp.x), min(uvp.y, 1.0 - uvp.y)) > 0.032) return;
        }
        float4 c = 0;
        for (int j = 0; j < k; ++j)
            for (int i = 0; i < k; ++i) c += Finite(T0.Load(int3(min(p + int2(i, j), int2(sw, sh) - 1), 0)));
        U0[id.xy] = c / float(k * k);
        return;
    }
    U0[id.xy] = Finite(T0.Load(int3(id.xy, 0)));
}

// ---- luma of A and of B turned into A's camera, at the flow resolution -------
// T0 = A, T1 = B ; U0 = luma A, U1 = luma B' (-1 = B does not see this point)
float BoxLuma(Texture2D<float4> t, float2 uv, float2 foot) {
    float3 c = t.SampleLevel(Lin, uv + float2(-0.25, -0.25) * foot, 0).rgb + t.SampleLevel(Lin, uv + float2(0.25, -0.25) * foot, 0).rgb +
               t.SampleLevel(Lin, uv + float2(-0.25, 0.25) * foot, 0).rgb + t.SampleLevel(Lin, uv + float2(0.25, 0.25) * foot, 0).rgb;
    return LumaP(c * 0.25);
}
[numthreads(8, 8, 1)]
void FgLuma(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.zw)) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(Size.zw);
    float2 foot = 1.0 / float2(Size.zw);               // one flow pixel, in uv
    U0[id.xy] = BoxLuma(T0, uv, foot).xxxx;
    float2 ub;
    float lb = -1.0;
    if (Proj(Rot(MBA0, MBA1, MBA2, Dir(uv, TanA)), TanB, ub) && Inside(ub)) lb = BoxLuma(T1, ub, foot);
    U1[id.xy] = lb.xxxx;
}

// ---- pyramid: 2x2 average (invalid samples left out) --------------------------
[numthreads(8, 8, 1)]
void FgDown(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.zw)) return;
    int2 p = int2(id.xy) * 2;
    float a = 0, b = 0, nb = 0;
    [unroll] for (int j = 0; j < 2; ++j)
        [unroll] for (int i = 0; i < 2; ++i) {
            a += T0.Load(int3(p + int2(i, j), 0)).r;
            float v = T1.Load(int3(p + int2(i, j), 0)).r;
            if (v >= 0) { b += v; nb += 1; }
        }
    U0[id.xy] = (a * 0.25).xxxx;
    U1[id.xy] = (nb > 0 ? b / nb : -1.0).xxxx;
}

// ---- optical flow at one level: both directions in one pass -------------------
// T0 = luma A, T1 = luma B' (this level) ; T2 = flow of the coarser level
// (rg: A -> B', ba: B' -> A, in coarser-level pixels) ; U0 = flow (this level).
// Block matching (5x5 SAD) around the best of several predictors, then a
// parabola through the neighbours for the sub-pixel part.
#define R_SEARCH 2
// The whole view's motion: the vector median of the coarsest level's flow at nine
// places spread over the view (a stick turn or a vehicle moves most of the image as
// one). In the coarsest level's pixels (rg A->B', ba B'->A).
float4 GlobalMotion(Texture2D<float4> coarse) {
    uint w, h;
    coarse.GetDimensions(w, h);
    float4 v[9];
    [unroll] for (int j = 0; j < 3; ++j)
        [unroll] for (int i = 0; i < 3; ++i)
            v[j * 3 + i] = coarse.Load(int3(int2(float2(w, h) * (float2(i, j) * 0.33 + 0.17)), 0));
    float bf = 1e9, bg = 1e9;
    float4 r = v[4];
    [unroll] for (int a = 0; a < 9; ++a) {
        float sf = 0, sg = 0;
        [unroll] for (int b = 0; b < 9; ++b) { sf += length(v[a].rg - v[b].rg); sg += length(v[a].ba - v[b].ba); }
        if (sf < bf) { bf = sf; r.rg = v[a].rg; }
        if (sg < bg) { bg = sg; r.ba = v[a].ba; }
    }
    return r;
}
// The world's turn (a stick turn, a turning vehicle): the whole view's median motion
// `g` (uv, at the middle of the view) taken as a yaw and pitch of the camera, and the
// motion that turn gives the point `uv` - larger at the edges than in the middle and
// bent there, as a turn moves a picture (one translation fits only its middle).
float2 TurnMotion(float2 uv, float2 g, float4 tan) {
    // the rotation that carries the middle ray onto where it moved (Rodrigues), applied here
    const float3 a = normalize(Dir(float2(0.5, 0.5), tan)), b = normalize(Dir(float2(0.5, 0.5) + g, tan));
    const float3 c = cross(a, b);
    const float s = length(c), co = dot(a, b);
    if (s < 1e-6) return g;
    const float3 k = c / s;
    const float3 v = Dir(uv, tan);
    const float3 d = v * co + cross(k, v) * s + k * dot(k, v) * (1.0 - co);
    float2 o;
    if (!Proj(d, tan, o)) return g;
    return o - uv;
}
// The world's turn measured from a flow field: each of nine samples spread over the view
// gives the turn its own motion implies at its own place (as the middle ray's motion), and
// the vector median of those is taken. Returns the middle ray's motion (uv): rg A->B', ba B'->A.
float2 ImpliedMiddle(float2 uv, float2 m, float4 tan) {
    const float3 a = normalize(Dir(uv, tan)), b = normalize(Dir(uv + m, tan));
    const float3 c = cross(a, b);
    const float s = length(c), co = dot(a, b);
    if (s < 1e-6) return m;
    const float3 k = c / s;
    const float3 v = Dir(float2(0.5, 0.5), tan);
    const float3 d = v * co + cross(k, v) * s + k * dot(k, v) * (1.0 - co);
    float2 o;
    if (!Proj(d, tan, o)) return m;
    return o - float2(0.5, 0.5);
}
float4 GlobalTurn(Texture2D<float4> flow, float4 tan) {
    uint w, h;
    flow.GetDimensions(w, h);
    float4 v[9];
    [unroll] for (int j = 0; j < 3; ++j)
        [unroll] for (int i = 0; i < 3; ++i) {
            const float2 uv = float2(i, j) * 0.33 + 0.17;
            const float4 f = flow.Load(int3(int2(float2(w, h) * uv), 0)) / float4(w, h, w, h);
            v[j * 3 + i] = float4(ImpliedMiddle(uv, f.rg, tan), ImpliedMiddle(uv, f.ba, tan));
        }
    float bf = 1e9, bg = 1e9;
    float4 r = v[4];
    [unroll] for (int a = 0; a < 9; ++a) {
        float sf = 0, sg = 0;
        [unroll] for (int b = 0; b < 9; ++b) { sf += length(v[a].rg - v[b].rg); sg += length(v[a].ba - v[b].ba); }
        if (sf < bf) { bf = sf; r.rg = v[a].rg; }
        if (sg < bg) { bg = sg; r.ba = v[a].ba; }
    }
    // then the mean of the samples that agree with it (finer than any one sample)
    float4 acc = 0;
    float2 n = 0;
    const float2 tol = max(float2(length(r.rg), length(r.ba)) * 0.15, 0.004);
    [unroll] for (int c = 0; c < 9; ++c) {
        if (length(v[c].rg - r.rg) < tol.x) { acc.rg += v[c].rg; n.x += 1; }
        if (length(v[c].ba - r.ba) < tol.y) { acc.ba += v[c].ba; n.y += 1; }
    }
    return float4(acc.rg / max(n.x, 1), acc.ba / max(n.y, 1));
}
// (4.6.6) The whole view's turn is one value for a pair of frames - and was worked out again at every pixel of
// every made frame and of every level of the motion search (9 readings, some 200 square roots and a pile of
// trigonometry each time). FgTurn works it out once into a 1x1 texture (`one`); with none bound, as before.
float4 TurnOf(Texture2D<float4> one, Texture2D<float4> flow, float4 tan) {
    uint ow, oh;
    one.GetDimensions(ow, oh);
    float4 r;
    [branch] if (ow == 1u && oh == 1u) r = one.Load(int3(0, 0, 0));
    else r = GlobalTurn(flow, tan);
    return r;
}
// atan2 (polynomial, within 1e-5 rad: shader compilers without inverse trig too)
float Atan2(float y, float x) {
    const float ax = abs(x), ay = abs(y);
    const float a = min(ax, ay) / max(max(ax, ay), 1e-12);
    const float s = a * a;
    float r = ((-0.0464964749 * s + 0.15931422) * s - 0.327622764) * s * a + a;
    if (ay > ax) r = 1.57079637 - r;
    if (x < 0) r = 3.14159274 - r;
    if (y < 0) r = -r;
    return r;
}
// The ray of `uv` turned by `f` of the turn that carries the middle ray by `g` (uv), and
// where it lands (uv). False when it leaves the front of the camera.
bool TurnPoint(float2 uv, float2 g, float f, float4 tan, out float2 o) {
    o = uv;
    const float3 a = normalize(Dir(float2(0.5, 0.5), tan)), b = normalize(Dir(float2(0.5, 0.5) + g, tan));
    const float3 c = cross(a, b);
    const float s = length(c);
    if (s < 1e-6) return true;
    const float3 k = c / s;
    const float ang = Atan2(s, dot(a, b)) * f;
    const float co = cos(ang), si = sin(ang);
    const float3 v = Dir(uv, tan);
    return Proj(v * co + cross(k, v) * si + k * dot(k, v) * (1.0 - co), tan, o);
}
float LumAt(Texture2D<float4> t, int2 p) {
    p = clamp(p, int2(0, 0), int2(Size.zw) - 1);
    return t.Load(int3(p, 0)).r;
}
// The 5x5 match cost. In a fade, a flash or a pause menu's dim (FgGain found the whole
// picture's brightness changed alike, `lg` in luma) the reference patch is brought to the
// target's brightness first - plain SAD otherwise found the "match" wherever the brightness
// happened to fit (garbage vectors). Without such a change (lg = 1) it is plain SAD.
float Sad(Texture2D<float4> ref, Texture2D<float4> tgt, int2 p, int2 c, float centre[25], float lg) {
    float s = 0;
    [unroll] for (int j = -2; j <= 2; ++j)
        [unroll] for (int i = -2; i <= 2; ++i) {
            float v = LumAt(tgt, p + c + int2(i, j));
            float r = centre[(j + 2) * 5 + i + 2];
            s += (v < 0 || r < 0) ? 0.5 : abs(r * lg - v);
        }
    return s;
}
float2 Search(Texture2D<float4> ref, Texture2D<float4> tgt, int2 p, float2 preds[7], int np, float2 pred0, int radius, float lg) {
    float centre[25];
    [unroll] for (int j = -2; j <= 2; ++j)
        [unroll] for (int i = -2; i <= 2; ++i) centre[(j + 2) * 5 + i + 2] = LumAt(ref, p + int2(i, j));
    // best predictor (a small penalty for straying from the coarse estimate)
    // (4.6.6: a predictor that names a vector an earlier one named already is not measured again - in a still
    // or evenly moving part of the picture all seven name the same one; and the patch costs the steps below
    // need again - no motion, and the best vector's four neighbours - are kept from here instead of read again)
    int2 best = int2(round(pred0));
    float bc = 1e9;
    float z0 = 0;                                       // the cost of "no motion", once some candidate was it
    bool hz = false;
    [loop] for (int k = 0; k < np; ++k) {
        const int2 c = int2(round(preds[k]));
        bool dup = false;
        [unroll] for (int e = 0; e < 6; ++e)
            if (e < k && all(int2(round(preds[e])) == c)) dup = true;
        [branch] if (!dup) {
            const float raw = Sad(ref, tgt, p, c, centre, lg);
            const float cost = raw + 0.03 * length(float2(c) - pred0);
            if (all(c == int2(0, 0))) { z0 = raw; hz = true; }
            if (cost < bc) { bc = cost; best = c; }
        }
    }
    // local search around it (at the coarsest level a wide one: a stick turn or a fast
    // vehicle moves the whole world by a large part of the image in one game frame)
    int2 b2 = best;
    float nl = 0, nr = 0, nu = 0, nd = 0;               // the best predictor's four neighbours (patch costs)
    [loop] for (int y = -radius; y <= radius; ++y)
        [loop] for (int x = -radius; x <= radius; ++x) {
            if (x == 0 && y == 0) continue;
            const int2 c = best + int2(x, y);
            const float raw = Sad(ref, tgt, p, c, centre, lg);
            const float cost = raw + 0.03 * length(float2(c) - pred0);
            if (all(c == int2(0, 0))) { z0 = raw; hz = true; }
            if (y == 0 && x == -1) nl = raw;
            if (y == 0 && x == 1) nr = raw;
            if (x == 0 && y == -1) nu = raw;
            if (x == 0 && y == 1) nd = raw;
            if (cost < bc) { bc = cost; b2 = c; }
        }
    const bool kept = all(b2 == best);                  // (the local search found nothing better: its neighbours are known)
    // the zero-motion test at the last level searched (studied from NeuralScreen's motion
    // field, written anew): with the head's turn taken out, a still world is "no
    // motion"; block matching otherwise carries a moving object's vector onto the
    // still background around it (a halo in the frame in between) and answers small
    // vectors on still pixels by itself. A vector is kept only where it explains the
    // 5x5 patch better than no motion by a grey level a pixel - or explains 40 % of a
    // real change (soft shading moves by less than a level a pixel)
    bool zeroed = false;
    if ((Mode.z & FL_FINAL) != 0 && any(b2 != int2(0, 0))) {
        float z = z0;
        [branch] if (!hz) z = Sad(ref, tgt, p, int2(0, 0), centre, lg);
        const float gain = z - bc;
        if (!(gain >= 25.0 / 255.0 || (z > 12.5 / 255.0 && gain >= 0.4 * z))) { b2 = int2(0, 0); bc = z; zeroed = true; }
    }
    // sub-pixel: parabola through the neighbours
    float c0 = bc;
    float xl = nl, xr = nr, yu = nu, yd = nd;
    [branch] if (!kept || zeroed) {
        xl = Sad(ref, tgt, p, b2 + int2(-1, 0), centre, lg); xr = Sad(ref, tgt, p, b2 + int2(1, 0), centre, lg);
        yu = Sad(ref, tgt, p, b2 + int2(0, -1), centre, lg); yd = Sad(ref, tgt, p, b2 + int2(0, 1), centre, lg);
    }
    float dx = (xl - xr) / max(2.0 * (xl + xr - 2.0 * c0), 1e-4);
    float dy = (yu - yd) / max(2.0 * (yu + yd - 2.0 * c0), 1e-4);
    return float2(b2) + clamp(float2(dx, dy), -0.5, 0.5);
}
[numthreads(8, 8, 1)]
void FgFlow(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.zw)) return;
    int2 p = int2(id.xy);
    float2 uv = (float2(p) + 0.5) / float2(Size.zw);
    float4 up = 0;
    float4 nb[4] = {float4(0, 0, 0, 0), float4(0, 0, 0, 0), float4(0, 0, 0, 0), float4(0, 0, 0, 0)};
    if ((Mode.z & FL_FIRST) == 0) {
        // the coarser level's estimate: the vector median of its 3x3 around
        // this pixel (a lone mismatch there does not spread to this level)
        uint cw, ch;
        T2.GetDimensions(cw, ch);
        int2 cp = clamp(int2(uv * float2(cw, ch)), int2(0, 0), int2(cw, ch) - 1);
        float4 v[9];
        [unroll] for (int j = -1; j <= 1; ++j)
            [unroll] for (int i = -1; i <= 1; ++i)
                v[(j + 1) * 3 + i + 1] = T2.Load(int3(clamp(cp + int2(i, j), int2(0, 0), int2(cw, ch) - 1), 0));
        float bf = 1e9, bg = 1e9;
        [unroll] for (int a = 0; a < 9; ++a) {
            float sf = 0, sg = 0;
            [unroll] for (int b = 0; b < 9; ++b) { sf += length(v[a].rg - v[b].rg); sg += length(v[a].ba - v[b].ba); }
            if (sf < bf) { bf = sf; up.rg = v[a].rg; }
            if (sg < bg) { bg = sg; up.ba = v[a].ba; }
        }
        up *= 2.0;                                      // coarser level pixels -> this level's
        float2 cs = 1.0 / float2(Size.zw);              // this level's pixel in uv
        nb[0] = T2.SampleLevel(Lin, uv + float2(-4, 0) * cs, 0) * 2.0;
        nb[1] = T2.SampleLevel(Lin, uv + float2(4, 0) * cs, 0) * 2.0;
        nb[2] = T2.SampleLevel(Lin, uv + float2(0, -4) * cs, 0) * 2.0;
        nb[3] = T2.SampleLevel(Lin, uv + float2(0, 4) * cs, 0) * 2.0;
    }
    // head-locked motion: where a pixel fixed on the screen goes once B is
    // turned into A's camera (the HUD / cockpit candidate)
    float2 hud = 0;
    if ((Mode.z & FL_HUD) != 0) {
        float2 ua;
        if (Proj(Rot(MAB0, MAB1, MAB2, Dir(uv, TanB)), TanA, ua)) hud = (ua - uv) * float2(Size.zw);
    }
    // the whole view's median motion (a stick turn, a vehicle: most of the image moves as
    // one), from the coarsest level, in this level's pixels
    float4 gm = 0;
    if ((Mode.z & FL_FIRST) == 0) {
        uint cw3, ch3;
        T3.GetDimensions(cw3, ch3);
        const float4 g = TurnOf(T3, T3, TanA);                           // the middle ray's motion, uv (T3: FgTurn's, or the coarsest flow)
        gm.rg = TurnMotion(uv, g.rg, TanA) * float2(Size.zw);           // this level's pixels
        gm.ba = TurnMotion(uv, g.ba, TanA) * float2(Size.zw);
    }
    float2 pf[7] = {up.rg, nb[0].rg, nb[1].rg, nb[2].rg, nb[3].rg, gm.rg, hud};
    float2 pg[7] = {up.ba, nb[0].ba, nb[1].ba, nb[2].ba, nb[3].ba, gm.ba, -hud};
    int np = (Mode.z & FL_HUD) != 0 ? 7 : 6;
    const int radius = (Mode.z & FL_FIRST) != 0 ? 8 : R_SEARCH;
    // the pair's brightness change in luma (FgGain, .w; 1 without one)
    float lg = 1.0;
    {
        uint gw6, gh6;
        T6.GetDimensions(gw6, gh6);
        if (gw6 != 0) { const float w6 = T6.Load(int3(0, 0, 0)).w; if (w6 > 0.05 && w6 < 8.0) lg = w6; }
    }
    float2 f = Search(T0, T1, p, pf, np, up.rg, radius, lg);
    float2 g = Search(T1, T0, p, pg, np, up.ba, radius, 1.0 / lg);
    U0[id.xy] = float4(f, g);
}

// ---- 3x3 vector median of the final flow (removes lone mismatches) -----------
[numthreads(8, 8, 1)]
void FgMedian(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.zw)) return;
    int2 p = int2(id.xy);
    float4 v[9];
    [unroll] for (int j = -1; j <= 1; ++j)
        [unroll] for (int i = -1; i <= 1; ++i)
            v[(j + 1) * 3 + i + 1] = T0.Load(int3(clamp(p + int2(i, j), int2(0, 0), int2(Size.zw) - 1), 0));
    float bf = 1e9, bg = 1e9;
    float2 mf = v[4].rg, mg = v[4].ba;
    [unroll] for (int a = 0; a < 9; ++a) {
        float sf = 0, sg = 0;
        [unroll] for (int b = 0; b < 9; ++b) { sf += length(v[a].rg - v[b].rg); sg += length(v[a].ba - v[b].ba); }
        if (sf < bf) { bf = sf; mf = v[a].rg; }
        if (sg < bg) { bg = sg; mg = v[a].ba; }
    }
    U0[id.xy] = float4(mf, mg);
}

// ---- the frame in between ---------------------------------------------------
// T0 = A, T1 = B (history) ; T2 = flow (rg A->B', ba B'->A, flow-grid pixels) ;
// U0 = output (eye size).
float4 FlowAt(float2 uvA) { return T2.SampleLevel(Lin, uvA, 0) / float4(Params.yz, Params.yz); }
// Sharp reads: Catmull-Rom (five bilinear taps), held inside the four texels around
// the point so it cannot ring - a bilinear read between texels blurs, and a frame
// made of two such reads is visibly softer than the real ones (motion clarity).
float4 SampleSharp(Texture2D<float4> t, float2 uv) {
    float w, h;
    t.GetDimensions(w, h);
    const float2 size = float2(w, h);
    const float2 pos = uv * size - 0.5;
    const float2 c = floor(pos) + 0.5;
    const float2 f = pos - floor(pos);
    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    const float2 w3 = f * f * (-0.5 + 0.5 * f);
    const float2 w12 = w1 + w2;
    const float2 o12 = c + w2 / w12;
    const float2 t0 = (c - 1.0) / size, t3 = (c + 2.0) / size, t12 = o12 / size;
    float4 r = t.SampleLevel(Lin, float2(t12.x, t0.y), 0) * (w12.x * w0.y) +
               t.SampleLevel(Lin, float2(t0.x, t12.y), 0) * (w0.x * w12.y) +
               t.SampleLevel(Lin, float2(t12.x, t12.y), 0) * (w12.x * w12.y) +
               t.SampleLevel(Lin, float2(t3.x, t12.y), 0) * (w3.x * w12.y) +
               t.SampleLevel(Lin, float2(t12.x, t3.y), 0) * (w12.x * w3.y);
    r /= (w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y);
    const float4 a0 = t.Load(int3(clamp(int2(c), int2(0, 0), int2(size) - 1), 0));
    const float4 a1 = t.Load(int3(clamp(int2(c) + int2(1, 0), int2(0, 0), int2(size) - 1), 0));
    const float4 a2 = t.Load(int3(clamp(int2(c) + int2(0, 1), int2(0, 0), int2(size) - 1), 0));
    const float4 a3 = t.Load(int3(clamp(int2(c) + int2(1, 1), int2(0, 0), int2(size) - 1), 0));
    return clamp(r, min(min(a0, a1), min(a2, a3)), max(max(a0, a1), max(a2, a3)));
}
float4 SampleB(float2 uvA, out bool ok) {
    float2 ub;
    ok = Proj(Rot(MBA0, MBA1, MBA2, Dir(uvA, TanA)), TanB, ub) && Inside(ub);
    return T1.SampleLevel(Lin, saturate(ub), 0);
}
float4 SampleBSharp(float2 uvA, out bool ok) {
    float2 ub;
    ok = Proj(Rot(MBA0, MBA1, MBA2, Dir(uvA, TanA)), TanB, ub) && Inside(ub);
    return SampleSharp(T1, saturate(ub));
}
// How well two reads agree (perceptual, largest channel difference): 1 the same, 0 two
// different things. Where the two frames disagree the older one is left out instead of
// blended - a blend of two different things is the double image (ghost) of frame generation.
// The pair's brightness change (FgGain; 1 = none, or no gain bound): A times G has B's
// brightness. Reads taken from one frame alone are brought to the brightness of moment t.
float PairGain() {
    uint gw, gh;
    T6.GetDimensions(gw, gh);
    if (gw == 0) return 1.0;
    const float g = T6.Load(int3(0, 0, 0)).z;
    return g > 0.0 && g < 8.0 ? g : (g == 0.0 && T6.Load(int3(0, 0, 0)).x > 1e-3 ? 0.0 : 1.0);
}
float4 AtT(float4 c, bool fromA, float t, float G) {     // c from A (fromA) or B, at the brightness of moment t
    const float bt = lerp(1.0, G, saturate(t));          // the brightness at t, as a part of A's
    const float k = fromA ? bt : (G > 1e-3 ? bt / G : 1.0);
    return float4(c.rgb * k, c.a);
}
float Agree(float4 a, float4 b) {
    float3 pa = saturate(a.rgb), pb = saturate(b.rgb);
    if (Mode.x == 0) { pa = float3(Enc1(pa.r), Enc1(pa.g), Enc1(pa.b)); pb = float3(Enc1(pb.r), Enc1(pb.g), Enc1(pb.b)); }
    const float3 d = abs(pa - pb);
    return saturate(1.0 - max(max(d.r, d.g), d.b) * 6.0 + 0.24); // full up to 0.04, none from 0.207
}
// A pixel fixed on the screen (a HUD, a cockpit, subtitles): the same place in both images,
// whatever the head and the world did. Per pixel, so thin strokes of a HUD (the flow grid is
// coarser) are not matched to the next stroke over - they stood still, doubled or shifted.
// Returns the cost of that reading (lower = the two frames agree there) and its colours.
float StillCost(float2 uvT, out float4 sa, out float4 sb) {
    sa = SampleSharp(T0, uvT);
    sb = SampleSharp(T1, uvT);
    const float3 d = abs(sa.rgb - sb.rgb);
    return d.r + d.g + d.b;
}
// Edge fill: the newest frame (T0) seen through a wider field of view - outside it (x off
// 0..1) edge stretch (the rim pixel carried outward), mirror (the rim reflected, stretched
// to twice its width) or rim repeat (the bands along the sides repeated outward, faded in from the edge).
// (Mode.w & 16: a ring - inside the image fully transparent, for SteamVR's overlay above the scene)
// Edge fill (the area around the game's picture). The picture's outermost pixels are
// left out (an inset of half a percent): many games leave a dark or coloured line at
// their image's edge (lens masks, the other eye's pixels at a shared texture's seam),
// and stretched outwards it made a visible line between the picture and the fill.
//   1 edge stretch: each edge pixel carried straight out.
//   2 mirror: the picture mirrored at its edges (half speed).
//   3 rim repeat: the band along each side repeated outward the same way round (not
//     mirrored - mirrored, it moved against the game's picture), a little stretched with
//     the distance. The first repeat fades in from the side's own edge colour (no step at the
//     picture's edge); each repeat then blends into the next one near its end (no seam or
//     stripe between repeats); further out it gets softer, with less detail.
static const float kInset = 0.005;
float2 InsetUv(float2 p) { return clamp(p, kInset, 1.0 - kInset); }
// one axis of rim repeat. Inside: unchanged (a = 1, w = 0). Outside: where in the band this
// repeat reads (p0), where the next repeat starts (p1: the band once further in), how far it
// has blended into that next one (w: only near a repeat's end - so one repeat runs into the
// next with no seam and no stripe), the side's edge (e) and how much of the repeat shows over
// the game's own edge colour (a: a soft fade-in over the first repeat only - the seam
// between the real picture and the repeat).
void RimAxis(float u, out float p0, out float p1, out float w, out float e, out float a, out float dist) {
    const float lo = kInset, hi = 1.0 - kInset, band = 0.12, ramp = 0.55;
    p0 = u; p1 = u; w = 0; e = u; a = 1; dist = 0;
    if (u >= lo && u <= hi) return;
    const bool low = u < lo;
    float d = low ? lo - u : u - hi;
    dist = d;
    d = d / (1.0 + 0.9 * d);                         // a little stretched outwards
    const float n = d / band, f = frac(n);           // which repeat, and where in it (0 at its start)
    const float in0 = band * (1.0 - f), in1 = band * (2.0 - f); // the same way round as the picture
    p0 = low ? lo + in0 : hi - in0;
    p1 = low ? lo + in1 : hi - in1;                  // (at f = 1 this is where the next repeat begins)
    w = smoothstep(0.55, 1.0, f);
    e = low ? lo : hi;
    a = n < 1.0 ? smoothstep(0.0, ramp, f) : 1.0;
}
static const float2 kRimIn[6] = {float2(0.45000, 0.00000), float2(0.22500, 0.38971), float2(-0.22500, 0.38971), float2(-0.45000, 0.00000), float2(-0.22500, -0.38971), float2(0.22500, -0.38971)};
static const float2 kRimOut[6] = {float2(0.86603, 0.50000), float2(0.00000, 1.00000), float2(-0.86603, 0.50000), float2(-0.86603, -0.50000), float2(-0.00000, -1.00000), float2(0.86603, -0.50000)};
// (4.6.3) A rim capture (Mode.w & 32): the history's rim is this frame's, its inside the last whole
// capture's - seen through that capture's camera (MAB / TanB). Where a read lands deeper than the rim:
float2 Deep(float2 p) {
    // (no early return and no out parameter: the same result from every HLSL compiler)
    // (4.6.9: the turn into the capture's camera only for a rim capture's inside - it was worked out for every
    // reading of every fill, up to nine a pixel, and thrown away without a rim capture)
    float2 r = p;
    [branch] if ((Mode.w & 32u) != 0 && min(min(p.x, 1.0 - p.x), min(p.y, 1.0 - p.y)) > 0.028) {
        const float3 d = Rot(MAB0, MAB1, MAB2, Dir(p, TanA));
        const float2 t = d.xy / max(-d.z, 1e-4);
        const float2 o = float2((t.x - TanB.x) / (TanB.y - TanB.x), (t.y - TanB.z) / (TanB.w - TanB.z));
        r = d.z < -1e-4 ? o : p;
    }
    return r;
}
// (4.6.3) The fill's blur from two small blurred copies of the picture instead of a disc of 13 readings a pixel:
// T2 = the picture (inside its inset) at a quarter of the history's size, T3 = at a sixteenth (FgFillDown, made
// at each capture: a few thousand pixels). The radius picks between the history, T2 and T3 - one to four readings.
// Without them (Mode.w & 64 not set: no memory for them) the disc as before.
float2 LevelUv(float2 p) { return saturate((InsetUv(p) - kInset) / (1.0 - 2.0 * kInset)); }
float3 RimTap(float2 p, float r) {
    p = Deep(p);
    uint tw, th;
    T0.GetDimensions(tw, th);
    const float px = 1.0 / float(max(1u, min(tw, th)));
    const float rp = r / px; // the radius in pixels of the history
    float3 c = 0;
    [branch] if ((Mode.w & 64u) != 0) {
        const float2 q = LevelUv(p);
        [branch] if (rp < 3.0) {
            c = T0.SampleLevel(Lin, InsetUv(p), 0).rgb;
            const float a = saturate((rp - 0.75) / 2.25);
            [branch] if (a > 0.0) c = lerp(c, T2.SampleLevel(Lin, q, 0).rgb, a);
        } else {
            // (4.6.6) One reading of the smallest copy is the widest blur: the copies are smoothed when they are
            // made now (FgFillDown, Mode.w & 2). Before, the smallest copy was read at four places spread by the
            // radius - which showed whatever stood at the picture's rim as doubled outlines far out (a HUD's
            // strokes as stripes), and the copy's own pixels as a faint grid.
            // (Mode.w & 128: the copies were smoothed - not for a copy so small that one of its pixels is wider
            // than the blur wanted: a fill under about 1000 pixels wide, as in the small self-test - read as before)
            const float a = saturate((rp - 3.0) / 9.0);
            float3 c2;
            [branch] if ((Mode.w & 128u) != 0 || rp < 12.0) c2 = T3.SampleLevel(Lin, q, 0).rgb;
            else { // wider than the smallest copy's own blur: four of its readings around
                const float2 o = r * 0.5 / (1.0 - 2.0 * kInset);
                c2 = 0.25 * (T3.SampleLevel(Lin, saturate(q + float2(o.x, o.y)), 0).rgb + T3.SampleLevel(Lin, saturate(q + float2(-o.x, o.y)), 0).rgb +
                             T3.SampleLevel(Lin, saturate(q + float2(o.x, -o.y)), 0).rgb + T3.SampleLevel(Lin, saturate(q + float2(-o.x, -o.y)), 0).rgb);
            }
            c = c2;
            [branch] if (a < 1.0) c = lerp(T2.SampleLevel(Lin, q, 0).rgb, c2, a);
        }
    } else {
        c = T0.SampleLevel(Lin, InsetUv(p), 0).rgb;
        [branch] if (r >= px * 0.75) {
            c *= 3.0;
            float sum = 15.0;
            for (int i = 0; i < 6; ++i) c += T0.SampleLevel(Lin, InsetUv(p + kRimIn[i] * r), 0).rgb * 2.0;
            [branch] if (r > px * 2.5) {
                for (int j = 0; j < 6; ++j) c += T0.SampleLevel(Lin, InsetUv(p + kRimOut[j] * r), 0).rgb;
                sum += 6.0;
            }
            c /= sum;
        }
    }
    return c;
}
float4 EdgeFill(float2 x) {
    // (4.6.3) "the picture" is the image without its outermost half percent: the fill begins at that
    // inner line, from the very pixels it is made of - no step where the two meet. (Before, the fill
    // began at the image's last pixel: the dark or coloured line many games leave there stayed
    // between the picture and the fill. The runtimes' layers are cut to the same line.)
    const float2 xc = InsetUv(x);
    const float2 o = abs(x - xc);
    const float d = max(o.x, o.y);                     // how far outside the picture (uv)
    const uint mode = Mode.w & 3u;
    float ring_a = 1.0;
    if ((Mode.w & 16u) != 0) { // a ring above the scene (SteamVR's overlay): fades in over the picture's last 0.8 %
        const float inside = min(min(x.x, 1.0 - x.x), min(x.y, 1.0 - x.y)) - kInset;
        if (inside > 0.008) return float4(0, 0, 0, 0);
        ring_a = d > 0.0 ? 1.0 : 1.0 - smoothstep(0.0, 0.008, inside);
    }
    if (d <= 0.0) return float4(T0.SampleLevel(Lin, InsetUv(Deep(xc)), 0).rgb, ring_a); // (under the game's own image)
    // softer the further out, from the edge's own sharp pixels at the seam: a stretched or mirrored
    // edge kept pin-sharp far out showed as streaks and a hard border - blurred with distance it reads as the
    // picture going on out of focus, as the eye expects at the edge of view
    const float soft = d * 0.14;
    if (mode == 2) {
        const float lo = kInset, hi = 1.0 - kInset;
        float2 m = x;
        if (x.x < lo) m.x = lo + (lo - x.x) * 0.5; else if (x.x > hi) m.x = hi - (x.x - hi) * 0.5;
        if (x.y < lo) m.y = lo + (lo - x.y) * 0.5; else if (x.y > hi) m.y = hi - (x.y - hi) * 0.5;
        return float4(RimTap(m, soft), 1);
    }
    if (mode == 3) {
        float x0, x1, wx, ex, ax, dx, y0, y1, wy, ey, ay, dy;
        RimAxis(x.x, x0, x1, wx, ex, ax, dx);
        RimAxis(x.y, y0, y1, wy, ey, ay, dy);
        // softer and with less detail further out, measured from the picture's corner too (the
        // corners, repeated in both directions, looked like a plaid otherwise)
        const float dist = sqrt(dx * dx + dy * dy);
        const float r = dist * 0.10;
        const float k = 1.0 - smoothstep(0.0, 0.5, dist) * 0.55;
        ax *= k;
        ay *= k;
        // per axis three readings: the edge, this repeat, the next one; weighted, the zero ones skipped
        const float wxv[3] = {1.0 - ax, ax * (1.0 - wx), ax * wx};
        const float wyv[3] = {1.0 - ay, ay * (1.0 - wy), ay * wy};
        const float ux[3] = {ex, x0, x1};
        const float uy[3] = {ey, y0, y1};
        float3 c = 0;
        float sum = 0;
        [unroll] for (int j = 0; j < 3; ++j)
            [unroll] for (int i = 0; i < 3; ++i) {
                const float wgt = wxv[i] * wyv[j];
                // ([branch] said outright, 4.6.6: a reading with no weight is not made - along a side at most three
                // of the nine weigh anything - whatever the shader compiler would have chosen by itself)
                [branch] if (wgt > 0.004) { c += RimTap(float2(ux[i], uy[j]), r) * wgt; sum += wgt; }
            }
        return float4(c / max(sum, 1e-4), 1);
    }
    return float4(RimTap(xc, soft), 1);
}
// (4.6.3) A captured frame as it is, pixel for pixel (frames made a game frame ahead keep a copy of the game's
// own frame: same camera, same size - no need to turn it through FgGenerate with nine readings a pixel)
[numthreads(8, 8, 1)]
void FgCopy(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.xy)) return;
    U0[id.xy] = Finite(T0.Load(int3(id.xy, 0)));
}
// (4.6.3) Edge fill's own pass (it ran inside FgGenerate - frame generation's whole shader - before)
[numthreads(8, 8, 1)]
void FgFill(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.xy)) return;
    const float2 uvT = (float2(id.xy) + 0.5) / float2(Size.xy);
    const float3 d = Rot(MTA0, MTA1, MTA2, Dir(uvT, TanT));
    const float2 t = d.xy / max(-d.z, 1e-4);
    const float2 x = float2((t.x - TanA.x) / (TanA.y - TanA.x), (t.y - TanA.z) / (TanA.w - TanA.z)); // this pixel, in the capture's camera
    U0[id.xy] = Finite(EdgeFill(x));
}
// The blurred copies for it: U0 <- T0 at a quarter of its size (16 pixels averaged: four bilinear readings).
// Mode.w & 1: T0 is the history - only the picture inside its inset is taken (the copies cover that).
// Mode.w & 2 (4.6.6): no smaller - T0 smoothed into U0 of the same size.
[numthreads(8, 8, 1)]
void FgFillDown(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.xy)) return;
    uint sw, sh;
    T0.GetDimensions(sw, sh);
    float2 uv = (float2(id.xy) + 0.5) / float2(Size.xy);
    float2 lo = 0.0, hi = 1.0;
    if ((Mode.w & 1u) != 0) { uv = kInset + uv * (1.0 - 2.0 * kInset); lo = kInset; hi = 1.0 - kInset; }
    float2 o = 1.0 / float2(sw, sh);
    if ((Mode.w & 2u) != 0) o *= 0.5; // (4.6.6) T0 of U0's own size: a smoothing (1 2 1 each way) - four readings between its pixels
    float4 c = Finite(T0.SampleLevel(Lin, clamp(uv + float2(-o.x, -o.y), lo, hi), 0)) + Finite(T0.SampleLevel(Lin, clamp(uv + float2(o.x, -o.y), lo, hi), 0)) +
               Finite(T0.SampleLevel(Lin, clamp(uv + float2(-o.x, o.y), lo, hi), 0)) + Finite(T0.SampleLevel(Lin, clamp(uv + float2(o.x, o.y), lo, hi), 0));
    U0[id.xy] = c * 0.25;
}
// (4.6.5) A cut the pictures show - FgCutCheck's word for this pair (T5, 1x1; not bound: none). The head's own
// turn tells a recentre or a teleport that moves the head; a snap turn, a cutscene's camera cut, a fade to a
// loading screen do not move the head at all.
bool CutSeen() {
    uint cw5, ch5;
    T5.GetDimensions(cw5, ch5);
    return cw5 != 0 && T5.Load(int3(0, 0, 0)).x > 0.5;
}
[numthreads(8, 8, 1)]
void FgGenerate(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.xy)) return;
    float2 uvT = (float2(id.xy) + 0.5) / float2(Size.xy);
    float t = Params.x;
    float2 x;                                           // this pixel, in A's camera
    if (!Proj(Rot(MTA0, MTA1, MTA2, Dir(uvT, TanT)), TanA, x)) { U0[id.xy] = T1.SampleLevel(Lin, uvT, 0); return; }
    float4 result;
    bool okB;
    // (4.6.5) DLSS Gen's frame over a cut is made from motion that is not there: the newest frame instead
    // (T1, through MAB / TanB: this camera -> its camera)
    [branch] if ((Mode.z & FL_DGCUT) != 0 && CutSeen()) {
        float2 xb2;
        if (Proj(Rot(MAB0, MAB1, MAB2, Dir(uvT, TanT)), TanB, xb2)) { U0[id.xy] = Finite(SampleSharp(T1, saturate(xb2))); return; }
    }
    // (4.6.8) DLSS Gen's frame: it moves every pixel on a straight line half way along its vector - a head turn
    // moves them on curves (the perspective). Where a point is in that frame is half way between where it is in
    // A and in B (exact for the head's turn at any depth): read there (3x / 4x: a third, a quarter ... of the way, t). MTA / TanA: this camera -> A's; MAB /
    // TanB: -> B's. (Before: read through the half-way camera - the frame bent at the edges in fast turns.)
    [branch] if ((Mode.z & (FL_COPY_A | FL_DGCUT)) == (FL_COPY_A | FL_DGCUT)) {
        float2 xb2;
        if (Proj(Rot(MAB0, MAB1, MAB2, Dir(uvT, TanT)), TanB, xb2)) x = lerp(x, xb2, t);
        float4 dg = Finite(SampleSharp(T0, saturate(x)));
        // a HUD (DLSS Gen is told of none): where A (T4) and B are the same at this place on the screen and
        // DLSS Gen's frame is not, the still picture stays - as frame generation's own HUD read does
        uint aw4, ah4;
        T4.GetDimensions(aw4, ah4);
        [branch] if ((Mode.z & FL_HUD) != 0 && aw4 != 0) {
            const float4 ha = SampleSharp(T4, uvT), hb = SampleSharp(T1, uvT);
            const float3 dab = abs(ha.rgb - hb.rgb), mid = lerp(ha.rgb, hb.rgb, 0.5), ddg = abs(dg.rgb - mid);
            if (dab.r + dab.g + dab.b < 0.05 && ddg.r + ddg.g + ddg.b > 0.08) dg = float4(mid, dg.a);
        }
        U0[id.xy] = dg;
        return;
    }
    if ((Mode.z & FL_COPY_A) != 0) { U0[id.xy] = Finite(Mode.w != 0 ? EdgeFill(x) : SampleSharp(T0, saturate(x))); return; }
    const float G = PairGain();
    if ((Mode.z & FL_NOMOTION) != 0 || CutSeen()) {
        // no flow yet: the newer frame turned to this camera (rotation only)
        float4 b = SampleBSharp(x, okB);
        result = okB ? AtT(b, false, t, G) : AtT(SampleSharp(T0, saturate(x)), true, t, G);
    } else if ((Mode.z & FL_EXTRA) != 0) {
        // beyond B: B moved on by its own motion (B' -> A reversed) - FgExtrap does this properly; this
        // is only its fallback when that pass could not be made
        float s = t - 1.0;
        float2 xb = x;
        [unroll] for (int i = 0; i < 3; ++i) xb = x + s * FlowAt(xb).ba;
        float4 cb = SampleBSharp(xb, okB);
        result = okB ? AtT(cb, false, t, G) : AtT(SampleSharp(T0, saturate(x)), true, t, G);
    } else {
        // The motion through this pixel: the flow at the point it comes from (a few
        // fixed-point steps), and each motion of the 3x3 flow cells around (the grid is
        // coarser than the image: at an object's outline the interpolated vector is a mix
        // of the object's and the background's). The one under which both frames show the
        // same colour wins - outlines stay crisp, and the right surface is carried.
        float2 xa = x;
        [unroll] for (int i = 0; i < 3; ++i) xa = x - t * FlowAt(xa).rg;
        const float2 m0 = FlowAt(xa).rg;                // A -> B' motion, uv
        // Each candidate is the pair of places it reads: in A (pa) and in B' (pb). The one
        // under which both frames show the same colour wins.
        float best = 1e9;
        float2 bpa = x - t * m0, bpb = x + (1.0 - t) * m0;
        float2 fpa = bpa, fpb = bpb;                     // (the world's turn: where nothing can be checked)
        bool have_turn = false, one_frame = false;
        float cost;
        #define TRY(PA, PB, BIAS) { bool okc; const float4 cb_ = SampleB(PB, okc); \
            if (okc && Inside(PA)) { const float3 d_ = abs(T0.SampleLevel(Lin, PA, 0).rgb * G - cb_.rgb); \
                cost = d_.r + d_.g + d_.b + (BIAS); if (cost < best) { best = cost; bpa = PA; bpb = PB; } } }
        // (A brought to B's brightness for the comparison: in a fade every place differs otherwise)
        TRY(bpa, bpb, 0.006)                             // the field's own vector
        if (Size.z > 0) {
            // the world's turn (a stick turn, a turning vehicle): exact - a turn moves content
            // along a curve in the image, faster at the edges, not along a straight line
            const float4 gt = TurnOf(T3, T2, TanA);
            float2 ta, tb;
            if (TurnPoint(x, gt.rg, -t, TanA, ta) && TurnPoint(x, gt.rg, 1.0 - t, TanA, tb)) {
                fpa = ta; fpb = tb; have_turn = true;
                bool okt;
                SampleB(tb, okt);
                // under the world's turn this content is in one frame only (entering or leaving
                // the view): other motions can't be checked against it either - a match of two
                // reads inside both frames there is a coincidence
                one_frame = !okt || !Inside(ta);
                TRY(ta, tb, 0.0)
            }
            TRY(x - t * gt.rg, x + (1.0 - t) * gt.rg, 0.02)  // and as a plain translation
        }
        uint gw = (uint)Params.y, gh = (uint)Params.z;
        int2 gc = clamp(int2(x * Params.yz), int2(0, 0), int2(gw, gh) - 1);
        [unroll] for (int j = -1; j <= 1; ++j)
            [unroll] for (int i = -1; i <= 1; ++i) {
                float4 f = T2.Load(int3(clamp(gc + int2(i, j), int2(0, 0), int2(gw, gh) - 1), 0)) / float4(Params.yz, Params.yz);
                [unroll] for (int k = 0; k < 2; ++k) {
                    const float2 m = k == 0 ? f.rg : -f.ba;
                    TRY(x - t * m, x + (1.0 - t) * m, 0.002 * length(m * Params.yz) + 0.01)
                }
            }
        #undef TRY
        // the screen-fixed reading (HUD): it wins where both frames show the same thing at the same
        // place on the screen better than any motion explains (a small bias against coincidences)
        bool still = false;
        float4 sa = 0, sb = 0;
        // (it wins ties: a periodic HUD - bars, dashes, text - also matches under a motion of one
        // period, as well as standing still; a real match on the screen is near exact)
        if ((Mode.z & FL_HUD) != 0) {
            const float sc = StillCost(uvT, sa, sb);
            still = sc < 0.05 && sc <= best + 0.02 && Agree(float4(sa.rgb * G, sa.a), sb) > 0.9;
        }
        if (have_turn && (one_frame || best >= 1e8)) { bpa = fpa; bpb = fpb; } // the world's turn decides here
        // Where the frames agree under that motion: the motion-compensated blend. Where they
        // don't (something revealed or covered, or a motion not found): the newest frame
        // alone, moved by the motion - sharp and in place, never two images at once. Content
        // only one frame shows (the view's edges in a turn): from that frame, moved.
        const float4 cb = SampleBSharp(bpb, okB);
        const bool inA = Inside(bpa);
        const float4 ca = inA ? SampleSharp(T0, saturate(bpa)) : cb;
        // (with no brightness change - G = 1 - exactly the blend of before; in a fade, the blend
        // where the frames agree once A has B's brightness, and one frame alone at moment t's)
        if (still) result = lerp(AtT(sb, false, t, G), lerp(sb, sa, 1.0 - t), Agree(float4(sa.rgb * G, sa.a), sb));
        else if (okB && inA) result = lerp(AtT(cb, false, t, G), lerp(cb, ca, 1.0 - t), Agree(float4(ca.rgb * G, ca.a), cb));
        else if (okB) result = AtT(cb, false, t, G);
        else if (inA) result = AtT(ca, true, t, G);
        else result = AtT(T1.SampleLevel(Lin, saturate(uvT), 0), false, t, G);
    }
    // never a value that is not a number (a network's output - DLSS Gen - can overflow): the newest frame's pixel there
    {
        const uint4 bits = asuint(result) & 0x7F800000u;
        if (any(bits == 0x7F800000u)) result = Finite(T1.SampleLevel(Lin, saturate(uvT), 0));
    }
    U0[id.xy] = result;
}

// ---- extrapolation: what arrives where ---------------------------------------------
// Everything in B' carried on along its own motion, s frames: for each coarse cell (Mode.x flow
// cells wide), what lands in it - found by looking where it can come from (a scatter written as a
// search: no atomics, which some shader compilers don't have). Where two things land, the one moving
// more against the world wins: the thing in front, covering what moves with the world. A cell nothing
// lands in is something revealed. Without this the generate pass looked only around each pixel for a
// motion that brings something there: it missed large motions (an object crossing a fifth of the view
// per game frame) and mixed an object's and the background's motion at outlines (smear).
// T0 = flow_m (rg A->B', ba B'->A, flow-grid pixels) -> U0 (coarse): xy the motion B'->A (uv),
// z 1 = something lands here, w how much it moves against the world. Size.xy coarse, Size.zw the flow
// grid; Mode.x cell size (flow cells), Mode.y search radius (cells); Params.x = s.
[numthreads(8, 8, 1)]
void FgXGather(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.xy)) return;
    const float2 fgsz = float2(Size.zw);
    const float k = (float)Mode.x, s = Params.x;
    // the world's motion: the one most of nine places across the view agree with
    float2 wv[9];
    for (int j0 = 0; j0 < 3; ++j0)
        for (int i0 = 0; i0 < 3; ++i0)
            wv[j0 * 3 + i0] = T0.Load(int3(int2(fgsz * (float2(i0, j0) * 0.33 + 0.17)), 0)).ba;
    float bs = 1e9;
    float2 g = wv[4];
    for (int a = 0; a < 9; ++a) {
        float sm = 0;
        for (int b = 0; b < 9; ++b) sm += length(wv[a] - wv[b]);
        if (sm < bs) { bs = sm; g = wv[a]; }
    }
    const float2 cpos = (float2(id.xy) + 0.5) * k;     // this cell's centre, flow-grid pixels
    const float2 c0 = cpos + s * g;                      // where the world arriving here comes from
    const int R = (int)Mode.y;
    float bestP = -1.0;
    float2 bestV = g;
    [loop] for (int j = -R; j <= R; ++j)
        [loop] for (int i = -R; i <= R; ++i) {
            const float2 src = c0 + float2(i, j) * k;
            if (any(src < 0.0) || any(src >= fgsz)) continue;
            float2 v = T0.Load(int3(int2(src), 0)).ba;
            // (its motion checked both ways: B' -> A, then A -> B' from there must come back. Where A
            // didn't see this place - it was behind something that moved away - the motion found is
            // no motion at all: it is taken to move with the world, with nothing to say it is in front)
            const float2 back = T0.Load(int3(clamp(int2(src + v), int2(0, 0), int2(Size.zw) - 1), 0)).rg + v;
            const bool rel = length(back) <= max(1.5, 0.25 * length(v));
            if (!rel) v = g;
            const float2 d = abs(src - s * v - cpos);
            if (d.x <= k * 0.75 && d.y <= k * 0.75) {
                const float p = rel ? length(v - g) : 0.0;
                if (p > bestP) { bestP = p; bestV = v; }
            }
        }
    U0[id.xy] = bestP >= 0.0 ? float4(bestV / fgsz, 1, bestP) : float4(g / fgsz, 0, 0);
}

// ---- the frame in between, OFXR-Bridge's way -----------------------------------------
// Ported from OFXR-Bridge by tig3rmast3r and djules75 (GPL-3.0 / LGPL-3.0-or-later,
// https://github.com/tig3rmast3r/OFXR-Bridge, src/d3d12/frame_synthesis.hlsl: synthesize_midpoint,
// its optical-flow route, and fast_stationary_patch), to this engine's bindings:
// - the flow at the pixel, B' -> A (OFXR's backward flow; here already without the head's turn, as
//   OFXR's NVIDIA pack has it), places A's sample at x + r t and B's at x - r (1 - t);
// - against the camera alone (A and B turned to this camera, a still scene under a turning head):
//   whichever explains both frames better is taken - confidence 1 + (camera's error - the flow's) x 8,
//   the flow keeping a tie (OFXR: on recorded game frames this beat the flow's own confidence);
// - bidirectional (FL_BIDIR): the flow kept only where the forward flow leads back (2 to 6 pixels);
// - a neighbourhood the camera explains exactly (the pixel and 2 pixels around, within 1/255) stays
//   as the camera has it: a moving edge cannot drag a still patch along.
// Same bindings as FgGenerate: T0 = A, T1 = B, T2 = flow_m (rg A->B', ba B'->A, flow-grid pixels).
float Sad3(float3 a, float3 b) { const float3 d = abs(a - b); return d.r + d.g + d.b; }
float OfxrErr(float4 a, float4 b) { // OFXR's rgb_error, on the picture as seen (encoded)
    float3 pa = saturate(a.rgb), pb = saturate(b.rgb);
    if (Mode.x == 0) { pa = float3(Enc1(pa.r), Enc1(pa.g), Enc1(pa.b)); pb = float3(Enc1(pb.r), Enc1(pb.g), Enc1(pb.b)); }
    const float3 d = abs(pa - pb);
    return max(d.r, max(d.g, d.b));
}
// (4.6.9) The two frames' blend at moment t in a fade or a flash. A plain blend is right for a change of brightness
// - except where one frame clipped: a flash that brightens the picture 1.5 times leaves B white wherever A was above
// two thirds, and half of that white blended with A was too dark by up to a tenth. There the frame that did not clip,
// brought to moment t's brightness (FgGain: B = A x G), per channel. Without a change (G = 1) the plain blend.
float4 BlendT(float4 a, float4 b, float t, float G) {
    float4 m = lerp(a, b, t);
    [branch] if (G > 0.25 && abs(G - 1.0) > 0.03) {
        const float bt = lerp(1.0, G, t);
        // (a channel at the format's ceiling - 1, within an eight-bit step or two - is a clipped one)
        const float3 cl = G > 1.0 ? b.rgb : a.rgb;
        const float3 k = smoothstep(0.95, 0.99, cl) * step(cl, 1.001);
        const float3 one = G > 1.0 ? a.rgb * bt : b.rgb * (bt / G);
        m.rgb = lerp(m.rgb, one, k);
    }
    return m;
}
// (two entries: FgOfxr, and FgOfxrGain for NVIDIA Optical Flow - whose flow does not see a fade - with A's
// colours brought to B's brightness before the comparisons)
void OfxrBody(uint3 id, const bool useGain) {
    const float2 uvT = (float2(id.xy) + 0.5) / float2(Size.xy);
    const float t = Params.x;
    float2 x;                                           // this pixel, in A's camera
    if (!Proj(Rot(MTA0, MTA1, MTA2, Dir(uvT, TanT)), TanA, x)) { U0[id.xy] = T1.SampleLevel(Lin, uvT, 0); return; }
    float aw, ah;
    T0.GetDimensions(aw, ah);
    const float2 px = 1.0 / float2(aw, ah);             // one history pixel, in uv
    // (PSVR2 Clarity's addition) a fade between the frames: A's colours brought to B's brightness before any of the
    // error comparisons (OFXR compares raw colours - under a fade both its candidates look wrong and the flow,
    // NVIDIA's included, is trusted where it is not)
    float G = 1.0;
    if (useGain) { const float g0 = PairGain(); if (g0 > 0.25 && abs(g0 - 1.0) > 0.03) G = g0; }
    // (OFXR samples bilinearly; the port keeps its sharper Catmull-Rom reads - the same decisions, less blur:
    // bilinear measured softer in every self-test scene)
    bool okB;
    const float4 b0 = SampleBSharp(x, okB);
    const bool okA = Inside(x);
    const float4 a0 = SampleSharp(T0, saturate(x));
    float4 result;
    if (((Mode.z & FL_CUT) != 0 || CutSeen()) && okB) result = b0; // (OFXR: a scene change shows the current frame)
    else if (!okA) result = b0;                         // (only B saw it)
    else if (!okB) result = a0;                         // (only A saw it: the far side of a turn)
    else {
        // The camera alone - and (PSVR2 Clarity's addition) the world's turn: a stick turn moves the whole
        // view, which OFXR's flow route leaves to its game-vector and still-mask passes. Whichever of
        // the two explains both frames better is "the camera" the flow is compared with.
        float4 ca0 = a0, cb0 = b0;
        bool turn_fits = false;                         // (4.6.8) the world's turn explains this pixel well
        [branch] if (Size.z > 0 && (Mode.z & FL_NOMOTION) == 0) {
            const float4 gt = TurnOf(T3, T2, TanA);
            float2 ta, tb;
            bool okt;
            // (4.6.6: with no turn of the world - under a hundredth of a pixel - this is the camera's pair again:
            // its two sharp readings are left out)
            [branch] if (dot(gt.rg, gt.rg) > 1e-11 && TurnPoint(x, gt.rg, -t, TanA, ta) && TurnPoint(x, gt.rg, 1.0 - t, TanA, tb)) {
                const float4 tbc = SampleBSharp(tb, okt);
                const bool ina = Inside(ta);
                const float2 gp = gt.rg / px;
                const bool big = dot(gp, gp) > 4.0;     // (4.6.8) a real turn of the world: over 2 pixels a frame
                if (okt && ina) {
                    const float4 tac = SampleSharp(T0, ta);
                    const float et = OfxrErr(tac * G, tbc);
                    if (et < OfxrErr(a0 * G, b0)) { ca0 = tac; cb0 = tbc; turn_fits = big && et < 0.03; }
                } else if (big && (okt || ina) && OfxrErr(a0 * G, b0) > 0.04) {
                    // (4.6.8) near the edge in a big turn one side has it, the other turned out of its picture: that
                    // side alone (as "only A / only B saw it" above) - not the camera's pair, which the turn made wrong
                    const float4 one = okt ? tbc : SampleSharp(T0, ta);
                    ca0 = one; cb0 = one;
                }
            }
        }
        const float Gt = PairGain(); // (4.6.9: the blends - see BlendT)
        const float4 stable = BlendT(ca0, cb0, t, Gt);
        result = stable;
        bool still = (Mode.z & FL_FASTPATCH) != 0;      // OFXR's fast_stationary_patch (its NVIDIA Fast routes)
        if (OfxrErr(a0, b0) > 1.0 / 255.0) still = false;
        [unroll] for (int k = 0; k < 4 && still; ++k) {
            const float2 o = (k == 0 ? float2(-2, 0) : k == 1 ? float2(2, 0) : k == 2 ? float2(0, -2) : float2(0, 2)) * px;
            bool ok2;
            const float4 bk = SampleB(x + o, ok2);
            if (!ok2 || !Inside(x + o) || OfxrErr(T0.SampleLevel(Lin, x + o, 0), bk) > 1.0 / 255.0) still = false;
        }
        [branch] if (!still && (Mode.z & FL_NOMOTION) == 0) {
            float2 r = FlowAt(x).ba;                    // B' -> A
            // (4.6.9, PSVR2 Clarity's addition) The flow grid is coarser than the picture: at an object's outline the
            // vector read between its cells is a mix of the object's and what lies behind it - the object torn
            // and smeared along its edges, a small fast one garbled whole. Each of the 3x3 cells around offers its
            // own vector too, both ways (B' -> A, and A -> B' reversed): the one under which A and B agree best
            // (A brought to B's brightness; plain reads; a small bias for longer vectors, the pixel's own wins a
            // tie) is the flow here. Only where the cells disagree - where all move alike nothing changes.
            [branch] if (Params.y > 0.0) {
                const int2 gsz = int2(Params.yz);
                const int2 gc = clamp(int2(x * Params.yz), int2(0, 0), gsz - 1);
                float4 cell[5];
                float spread = 0;
                [unroll] for (int j = 0; j < 5; ++j) { // (the cell and its four direct neighbours)
                    const int2 dj = j == 0 ? int2(0, 0) : j == 1 ? int2(-1, 0) : j == 2 ? int2(1, 0) : j == 3 ? int2(0, -1) : int2(0, 1);
                    cell[j] = T2.Load(int3(clamp(gc + dj, int2(0, 0), gsz - 1), 0));
                    const float2 d0 = (cell[j].ba - r * Params.yz), d1 = (-cell[j].rg - r * Params.yz);
                    spread = max(spread, max(dot(d0, d0), dot(d1, d1)));
                }
                const float Gc = Gt > 0.25 && abs(Gt - 1.0) > 0.03 ? Gt : 1.0; // (in a fade: A at B's brightness)
                // (not in a fade to or from near black: there every reading is near the same and the bias decides)
                [branch] if (spread > 0.25 && Gt > 0.5 && Gt < 2.0) { // (half a flow-grid pixel)
                    bool okc;
                    const float4 cbr = SampleB(x - r * (1.0 - t), okc);
                    float best = okc && Inside(x + r * t) ? Sad3(T0.SampleLevel(Lin, x + r * t, 0).rgb * Gc, cbr.rgb) : 1e9;
                    float2 rb = r;
                    [loop] for (int k = 0; k < 10; ++k) {
                        const float4 f = cell[k >> 1];
                        const float2 m = ((k & 1) == 0 ? f.ba : -f.rg) / Params.yz;
                        const float2 dm = (m - r) * Params.yz;
                        if (dot(dm, dm) < 0.25) continue; // (the same as the pixel's own, within half a flow-grid pixel)
                        const float4 cbm = SampleB(x - m * (1.0 - t), okc);
                        if (!okc || !Inside(x + m * t)) continue;
                        const float c = Sad3(T0.SampleLevel(Lin, x + m * t, 0).rgb * Gc, cbm.rgb) + 0.002 * length(m * Params.yz) + 0.02;
                        if (c < best * 0.45) { best = c; rb = m; } // (clearly better: a fine repeating texture gives a wrong one nearly as small a cost)
                    }
                    r = rb;
                }
            }
            const float2 pa = x + r * t, pb = x - r * (1.0 - t);
            bool okb2 = false;
            float4 cb = b0;
            // (4.6.6: where nothing moves on its own - under a twentieth of a pixel - the flow's pair is the
            // camera's pair: not read again. With a turning head and a still world that is most of the picture.)
            const float2 rp = r / px;
            const bool moves = dot(rp, rp) > 0.0025;
            [branch] if (moves) cb = SampleBSharp(pb, okb2);
            [branch] if (moves && okb2 && Inside(pa)) {
                const float4 ca = SampleSharp(T0, pa);
                const float4 flowmid = BlendT(ca, cb, t, Gt);
                // (4.6.8: where the world's turn already explains the pixel, the flow must explain it clearly better
                // - a repeating texture gives a wrong vector an equally small error)
                float conf = saturate((turn_fits ? 0.0 : 1.0) + (OfxrErr(ca0 * G, cb0) - OfxrErr(ca * G, cb)) * 8.0);
                if ((Mode.z & FL_BIDIR) != 0) {
                    const float2 back = (r + FlowAt(x + r).rg) / px; // (A -> B' from where it came: back here?)
                    conf *= 1.0 - smoothstep(2.0, 6.0, length(back));
                }
                result = lerp(stable, flowmid, conf);
            }
        }
    }
    // (PSVR2 Clarity's addition) a pixel fixed on the screen - a HUD, a cockpit - is the same place in both
    // images whatever the head and the world did: kept there (OFXR has its still mask for this)
    [branch] if ((Mode.z & FL_HUD) != 0 && okA && okB) {
        // (4.6.6: one plain reading of each frame first - where the two differ at this place on the screen it
        // is no HUD, and the two sharp readings (nine each) are left out; and A's own sharp reading is a0)
        const float3 q0 = abs(T0.SampleLevel(Lin, uvT, 0).rgb - T1.SampleLevel(Lin, uvT, 0).rgb);
        [branch] if (q0.r + q0.g + q0.b < 0.25) {
            float4 sa, sb;
            const float sc = StillCost(uvT, sa, sb);
            if (sc < 0.05 && OfxrErr(sa, sb) < OfxrErr(a0, result) + 0.02 && Agree(sa, sb) > 0.9) result = BlendT(sa, sb, t, PairGain());
        }
    }
    {
        const uint4 bits = asuint(result) & 0x7F800000u;
        if (any(bits == 0x7F800000u)) result = Finite(T1.SampleLevel(Lin, saturate(uvT), 0));
    }
    U0[id.xy] = result;
}
[numthreads(8, 8, 1)]
void FgOfxr(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.xy)) return;
    OfxrBody(id, false);
}
[numthreads(8, 8, 1)]
void FgOfxrGain(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.xy)) return;
    OfxrBody(id, true);
}

// ---- NVIDIA optical flow's input at OFXR's calculation scale (100 / 75 / 50 % of the eye): luma of
// A, and of B turned into A's camera (OFXR's PackNvidiaFlowInput warps the same way), 8-bit; where B
// does not reach, A's own (no motion there). Size.zw = the engine's input size.
[numthreads(8, 8, 1)]
void FgOfLuma(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.zw)) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(Size.zw);
    float2 foot = 1.0 / float2(Size.zw);
    const float la = BoxLuma(T0, uv, foot);
    float2 ub;
    float lb = la;
    if (Proj(Rot(MBA0, MBA1, MBA2, Dir(uv, TanA)), TanB, ub) && Inside(ub)) lb = BoxLuma(T1, ub, foot);
    U0[id.xy] = float4(saturate(la), 0, 0, 1);
    U1[id.xy] = float4(saturate(lb), 0, 0, 1);
}

// ---- extrapolation (beyond B, s frames on) - its own pass, so the frame in between stays the pass
// it was (one shader with both grew past what some compilers handle). Bindings as FgGenerate, plus
// T4 = FgXGather's result (FL_XSPLAT).
[numthreads(8, 8, 1)]
void FgExtrap(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.xy)) return;
    float2 uvT = (float2(id.xy) + 0.5) / float2(Size.xy);
    float t = Params.x;
    float2 x;                                           // this pixel, in A's camera
    if (!Proj(Rot(MTA0, MTA1, MTA2, Dir(uvT, TanT)), TanA, x)) { U0[id.xy] = T1.SampleLevel(Lin, uvT, 0); return; }
    float4 result;
    bool okB;
    const float G = PairGain();
    [branch] if (CutSeen()) { // (4.6.5: over a cut there is no motion to carry on - the newest frame)
        const float4 bc = SampleBSharp(x, okB);
        U0[id.xy] = Finite(okB ? bc : SampleSharp(T0, saturate(x)));
        return;
    }
        // Extrapolation (beyond B, s frames on): every motion carried on at its own speed. What is at
        // x at moment t was at x + s * v in B' (v: its motion B' -> A, per frame) - if B' really shows
        // that motion there: the flow at that place agrees with v, and A, where that content was a
        // frame before, shows the same colour. Candidates: the flow's own vector (a few fixed-point
        // steps), the 3x3 flow cells around (the grid is coarser than the image: at an outline the
        // interpolated vector is a mix of the object's and the background's - carried on, it smeared
        // and stretched outlines) and the world's turn. Where something is about to be covered, two
        // candidates fit: the one that moves against the world (the occluder) wins. Where B' has
        // nothing that fits (the background coming out behind an object moving on), A - which saw it
        // a frame before - is read along the same motion. A pixel fixed on the screen (HUD) stays.
        const float s = t - 1.0;
        float2 xb = x;
        [unroll] for (int i = 0; i < 3; ++i) xb = x + s * FlowAt(xb).ba;
        float4 gt = float4(0, 0, 0, 0);
        [branch] if (Size.z > 0) gt = TurnOf(T3, T2, TanA);
        const float2 grid = Params.yz;
        float best = 1e9;
        float2 bpb = xb;
        float bestMove = -1;
        // (cost: the colour check plus how far the flow at the read place is from the motion; `fg`:
        // how much the motion differs from the world's - preferred among the ones that fit)
        // (where A didn't see the read place - the flow there fails its check both ways - neither the
        // flow nor A can confirm a motion: only moving with the world is likely there, at a fixed cost)
        #define TRYX(V, BIAS) { const float2 v_ = (V); const float2 pb_ = x + s * v_; bool okc_; \
            const float4 cb_ = SampleB(pb_, okc_); \
            if (okc_) { const float2 pa_ = pb_ + v_; \
                const float2 fv_ = FlowAt(pb_).ba; \
                const float2 bk_ = (FlowAt(pb_ + fv_).rg + fv_) * grid; \
                float c_ = (BIAS); \
                if (length(bk_) > max(1.5, 0.25 * length(fv_ * grid))) c_ += 0.12 + length((v_ - gt.ba) * grid) * 0.02; \
                else { c_ += length((fv_ - v_) * grid) * 0.02; \
                if (Inside(pa_)) { const float3 d_ = abs(min(T0.SampleLevel(Lin, pa_, 0).rgb * G, 1.0) - min(cb_.rgb, 1.0)); c_ += d_.r + d_.g + d_.b; } else c_ += 0.15; } \
                const float mv_ = length((v_ - gt.ba) * grid); \
                if (c_ < best - 0.03 || (c_ < best + 0.03 && c_ < 0.12 && mv_ > bestMove + 0.75)) { best = min(best, c_); bpb = pb_; bestMove = mv_; } } }
        bool revealed = false;
        if ((Mode.z & FL_XSPLAT) != 0) {
            // what lands here (FgXGather, coarse - also from far away): its motion, and the same refined
            // at full resolution where it comes from; the neighbouring cells' too (an outline between cells)
            uint cw, ch;
            T4.GetDimensions(cw, ch);
            const int2 cc = clamp(int2(x * float2(cw, ch)), int2(0, 0), int2(cw, ch) - 1);
            const float4 sp = T4.Load(int3(cc, 0));
            if (sp.z > 0.5) { TRYX(FlowAt(x + s * sp.xy).ba, -0.02) TRYX(sp.xy, -0.01) }
            else revealed = Inside(x);
            [unroll] for (int n = 0; n < 4; ++n) {
                const int2 o = cc + (n == 0 ? int2(1, 0) : n == 1 ? int2(-1, 0) : n == 2 ? int2(0, 1) : int2(0, -1));
                if (any(o < 0) || o.x >= (int)cw || o.y >= (int)ch) continue;
                const float4 sn = T4.Load(int3(o, 0));
                if (sn.z > 0.5) TRYX(FlowAt(x + s * sn.xy).ba, -0.01)
            }
        }
        TRYX(FlowAt(xb).ba, 0.0)
        if (Size.z > 0) {
            float2 tb;
            if (TurnPoint(x, gt.rg, -s, TanA, tb)) TRYX((x - tb) / max(s, 1e-3), 0.0)  // the world's turn (exact on the curve near the read)
            TRYX(gt.ba, 0.01)
        }
        {
            uint gw = (uint)Params.y, gh = (uint)Params.z;
            int2 gc = clamp(int2(xb * Params.yz), int2(0, 0), int2(gw, gh) - 1);
            [unroll] for (int j = -1; j <= 1; ++j)
                [unroll] for (int i = -1; i <= 1; ++i) {
                    const float4 f = T2.Load(int3(clamp(gc + int2(i, j), int2(0, 0), int2(gw, gh) - 1), 0)) / float4(Params.yz, Params.yz);
                    TRYX(f.ba, 0.004)
                }
        }
        // (without the scatter) something moving fast arrives here from further away than the cells
        // around: the motions on two rings around (as far as s frames of a fast motion reach), each
        // refined where it points
        if ((Mode.z & FL_XSPLAT) == 0)
        [unroll] for (int r = 0; r < 2; ++r)
            [unroll] for (int k = 0; k < 8; ++k) {
                const float2 dir = float2(cos(k * 0.7853982), sin(k * 0.7853982));
                const float2 o = x + dir * (r == 0 ? 0.08 : 0.2) * s;
                if (!Inside(o)) continue;
                const float2 v1 = FlowAt(o).ba;
                TRYX(FlowAt(x + s * v1).ba, 0.008)
            }
        #undef TRYX
        // (4.6.9) A big turn of the world (a stick turn, over 2 pixels a frame): where A and B both show this content
        // along that turn - A a frame before B - the turn carries it on, whatever the flow says. On a repeating
        // texture the flow's own vectors fail their check both ways and a chance match of colours won: the far side
        // of a fast stick turn came out as blobs from all over the picture.
        [branch] if (Size.z > 0) {
            float aw2, ah2;
            T0.GetDimensions(aw2, ah2);
            const float2 gp = gt.rg * float2(aw2, ah2);
            float2 tb, ta;
            if (dot(gp, gp) > 4.0 && TurnPoint(x, gt.rg, -s, TanA, tb)) {
                bool okt;
                const float4 cbt = SampleB(tb, okt);
                if (okt) {
                    float ct = 0.06; // (A had not turned this far into view yet: the turn alone, if nothing else fits well)
                    if (TurnPoint(x, gt.rg, -t, TanA, ta) && Inside(ta)) {
                        const float3 d = abs(min(T0.SampleLevel(Lin, ta, 0).rgb * G, 1.0) - min(cbt.rgb, 1.0));
                        ct = d.r + d.g + d.b;
                    }
                    if (ct <= 0.06 && ct < best + 0.06) { best = min(best, ct); bpb = tb; revealed = false; }
                }
            }
        }
        bool still = false;
        float4 sa = 0, sb = 0;
        if ((Mode.z & FL_HUD) != 0) {
            const float sc = StillCost(uvT, sa, sb);
            still = sc < 0.05 && sc <= best + 0.02 && Agree(float4(sa.rgb * G, sa.a), sb) > 0.9;
        }
        // Revealed (nothing lands here): the background coming out moves with the world, and A saw it a
        // frame before - unless A shows something there that itself moves against the world (checked
        // both ways): that is the thing in front, not what comes out behind it. Then B as found.
        bool fromA = false;
        float2 pa = x;
        if (revealed) {
            float2 tp;
            pa = Size.z > 0 && TurnPoint(x, gt.rg, -t, TanA, tp) ? tp : x + t * gt.ba;
            if (Inside(pa)) {
                const float2 fa = FlowAt(pa).rg;
                const bool consistent = length((FlowAt(pa + fa).ba + fa) * grid) <= max(1.5, 0.25 * length(fa * grid));
                fromA = !(consistent && length((fa - gt.rg) * grid) > 2.0);
            }
        }
        // (unconfirmed - no motion checked out here, or something revealed that A can't show: what the
        // headset's own reprojection shows - the newest frame where it was - never something worse)
        if (!fromA && (revealed || best > 0.3)) bpb = x;
        if (still) result = AtT(sb, false, t, G);
        else if (fromA) result = AtT(SampleSharp(T0, saturate(pa)), true, t, G);
        else {
            // (outside B: A where A saw it, else B's edge carried on - as the headset's reprojection does)
            const float4 cb = SampleBSharp(bpb, okB);
            result = okB || !Inside(x) ? AtT(cb, false, t, G) : AtT(SampleSharp(T0, x), true, t, G);
        }
        if ((Mode.z & 1024u) != 0) result = float4(saturate(bestMove / 25.0), revealed ? 1 : 0, saturate(best * 2.0), 1); // (tests: which way)
    {
        const uint4 bits = asuint(result) & 0x7F800000u;
        if (any(bits == 0x7F800000u)) result = Finite(T1.SampleLevel(Lin, saturate(uvT), 0));
    }
    U0[id.xy] = result;
}

// ---- the whole view's turn, once for a pair (4.6.6; see TurnOf) ------------------
// T0 = a flow (the coarsest level's, or the final one); U0 = 1x1
[numthreads(1, 1, 1)]
void FgTurn(uint3 id : SV_DispatchThreadID) {
    U0[uint2(0, 0)] = GlobalTurn(T0, TanA);
}

// ---- a cut the pictures show (4.6.5) -------------------------------------------
// OFXR-Bridge asks FidelityFX's optical flow whether the scene changed and shows the current frame then; here
// the flow just found is put to the test: at 480 places over the view, does A moved by its motion look like B,
// and does B's motion there lead back?
// Where the pair is one scene nearly all of them do. Over a snap turn, a camera cut or a fade to a loading
// screen most do not - the motion was made up, and the frame made from it was a smear of both pictures, one
// frame long, at every snap turn. Then the made frame is the newest frame.
// T0 = A's luma, T1 = B's (turned into A's camera; < 0: nothing there), T2 = the flow (.rg: A -> B, in its own
// pixels), T6 = the pair's gain; U0 = 1x1: 1 a cut. Params.x = the share of places that must fail.
[numthreads(1, 1, 1)]
void FgCutCheck(uint3 id : SV_DispatchThreadID) {
    float lg = 1.0;
    {
        uint gw6, gh6;
        T6.GetDimensions(gw6, gh6);
        if (gw6 != 0) { const float w6 = T6.Load(int3(0, 0, 0)).w; if (w6 > 0.05 && w6 < 8.0) lg = w6; }
    }
    uint fw, fh;
    T2.GetDimensions(fw, fh);
    float n = 0, bad = 0;
    [loop] for (uint k = 0; k < 480u; ++k) {
        const float2 uv = (float2(k % 24u, k / 24u) + 0.5) / float2(24, 20);
        const float la = T0.SampleLevel(Lin, uv, 0).x;
        const float2 f = T2.SampleLevel(Lin, uv, 0).rg;
        const float2 q = uv + f / float2(fw, fh);
        if (any(q < 0.0) || any(q > 1.0)) continue;    // (it left the view)
        const float lb = T1.SampleLevel(Lin, q, 0).x;
        if (lb < 0.0) continue;                         // (B does not show that direction)
        n += 1.0;
        // (a made-up motion still finds *some* place of the same brightness; what it does not have is the way
        // back: B's motion at that place, B -> A in .ba, does not lead to where it came from)
        const float2 back = T2.SampleLevel(Lin, q, 0).ba;
        bad += abs(la * lg - lb) > 0.10 || length(f + back) > max(1.5, 0.2 * length(f)) ? 1.0 : 0.0;
    }
    U0[uint2(0, 0)] = (n >= 60.0 && bad > Params.x * n ? 1.0 : 0.0).xxxx;
}

// ---- brightness of B against A (one value per pair) -----------------------------
// T0 = A, T1 = B ; U0 (1x1) = (mean A, mean B, gain B/A, 0). Over a 16x12 grid of places
// both frames see (B read through A's directions: the head's turn taken out). A gain is
// only used for a real change of the whole picture (a fade, a flash, a pause menu's dim,
// auto exposure): within 6 % it is 1 - content moving in and out shifts the means a little.
// (one thread: 192 reads, a few microseconds - and no group barrier, which some HLSL
// compilers - Wine's - don't have)
[numthreads(1, 1, 1)]
void FgGain(uint3 id : SV_DispatchThreadID) {
    float ta = 0, tb = 0, ua = 0, ub2 = 0, un = 0;
    [loop] for (uint k = 0; k < 192u; ++k) {
        const float2 uv = (float2(k % 16u, k / 16u) + 0.5) / float2(16, 12);
        float2 ub;
        if (!Proj(Rot(MBA0, MBA1, MBA2, Dir(uv, TanA)), TanB, ub) || !Inside(ub)) continue;
        const float3 a = Finite(T0.SampleLevel(Lin, uv, 0)).rgb, b = Finite(T1.SampleLevel(Lin, ub, 0)).rgb;
        const float la = max(dot(a, float3(0.3333, 0.3334, 0.3333)), 0.0), lb = max(dot(b, float3(0.3333, 0.3334, 0.3333)), 0.0);
        ta += la; tb += lb;
        // (4.6.9) a place that clipped in either frame (at the format's ceiling) tells a flash's or a fade's size
        // wrong - B stays white where A x G passed it: measured without those as well
        const float ma = max(a.r, max(a.g, a.b)), mb = max(b.r, max(b.g, b.b));
        if (!(ma >= 0.985 && ma <= 1.001) && !(mb >= 0.985 && mb <= 1.001)) { ua += la; ub2 += lb; un += 1.0; }
    }
    float gain = ta > 1e-3 ? tb / ta : 1.0;
    if (un >= 48.0 && ua > 1e-3) gain = ub2 / ua;
    if (tb <= 1e-3) gain = ta > 1e-3 ? 0.0 : 1.0;      // to black: B is all dark
    if (abs(gain - 1.0) < 0.06) gain = 1.0;
    // a fade changes every place alike; a stick turn or new content entering the view changes
    // the mean too, but each place differently - then nothing is compensated: the gain is used
    // only where most places (60 %) show it within 15 %
    if (gain != 1.0 && gain > 0.0) {
        float n = 0, agree = 0;
        [loop] for (uint k2 = 0; k2 < 192u; ++k2) {
            const float2 uv = (float2(k2 % 16u, k2 / 16u) + 0.5) / float2(16, 12);
            float2 ub;
            if (!Proj(Rot(MBA0, MBA1, MBA2, Dir(uv, TanA)), TanB, ub) || !Inside(ub)) continue;
            const float3 a3 = Finite(T0.SampleLevel(Lin, uv, 0)).rgb, b3 = Finite(T1.SampleLevel(Lin, ub, 0)).rgb;
            const float la = max(dot(a3, float3(0.3333, 0.3334, 0.3333)), 0.0);
            const float lb = max(dot(b3, float3(0.3333, 0.3334, 0.3333)), 0.0);
            if (la < 0.03) continue;                     // (too dark to tell)
            const float ma = max(a3.r, max(a3.g, a3.b)), mb = max(b3.r, max(b3.g, b3.b));
            if (un >= 48.0 && ((ma >= 0.985 && ma <= 1.001) || (mb >= 0.985 && mb <= 1.001))) continue; // (4.6.9: clipped)
            n += 1;
            agree += abs(lb / la - gain) <= 0.15 * gain ? 1.0 : 0.0;
        }
        if (n < 8 || agree < 0.6 * n) gain = 1.0;
    }
    // the same change in the flow's luma (perceptual): .w
    float lgain = 1.0;
    if (gain != 1.0) {
        float pa = 0, pb = 0;
        [loop] for (uint k3 = 0; k3 < 192u; ++k3) {
            const float2 uv = (float2(k3 % 16u, k3 / 16u) + 0.5) / float2(16, 12);
            float2 ub;
            if (!Proj(Rot(MBA0, MBA1, MBA2, Dir(uv, TanA)), TanB, ub) || !Inside(ub)) continue;
            pa += LumaP(Finite(T0.SampleLevel(Lin, uv, 0)).rgb);
            pb += LumaP(Finite(T1.SampleLevel(Lin, ub, 0)).rgb);
        }
        lgain = pa > 1e-3 ? clamp(pb / pa, 0.05, 8.0) : 1.0;
    }
    U0[int2(0, 0)] = float4(ta, tb, clamp(gain, 0.0, 8.0), lgain);
}

// ---- NVIDIA hardware optical flow: its inputs, and the check against ours ----------
// FgOfIn: T0 = luma A, T1 = luma B' (FgLuma, -1 where B does not see) ; U0, U1 = the
// optical flow engine's 8-bit inputs (level 0 of the flow pyramid, Size.zw). Where B
// does not see, A's value (no motion is suggested there).
[numthreads(8, 8, 1)]
void FgOfIn(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.zw)) return;
    const float a = T0.Load(int3(id.xy, 0)).r;
    float b = T1.Load(int3(id.xy, 0)).r;
    if (b < 0) b = max(a, 0.0);
    U0[id.xy] = float4(saturate(a), 0, 0, 1);
    U1[id.xy] = float4(saturate(b), 0, 0, 1);
}
// FgOfCheck: how well each flow explains the pair - not one flow against the other (the shader
// flow is not the truth either), but the picture itself: T0 = the shader flow, T1 = the hardware
// flow (as flow_m: rg A->B', ba B'->A, flow-grid pixels), T2 / T3 = luma A / B' at that grid. Per
// textured place both frames see, the luma difference between where a flow says it went and
// where it came from - for the shader flow, the hardware flow as it is, the other way round,
// twice and half as long, and no motion. U0 (2x1): x=0 (shader, hw, hw reversed, hw x2),
// x=1 (hw x0.5, no motion, samples, 0): sums of mean absolute luma differences.
float LumAt2(Texture2D<float4> t, float2 p, float2 size) {   // bilinear at a pixel position, -1 if not seen
    const float2 uv = (p + 0.5) / size;
    if (any(uv < 0.0) || any(uv > 1.0)) return -1.0;
    return t.SampleLevel(Lin, uv, 0).r;
}
// one place, one direction: S = where it is now, D = the other frame
// gs / gd: each frame's brightness factor (a fade or flash between the frames: both at one level,
// or every motion would look as wrong as any other and the check could pick a wrong one)
void OfCheckAt(Texture2D<float4> S, Texture2D<float4> D, int2 p, float2 sf, float2 of, float2 size, float gs, float gd, inout float e[6], inout float n) {
    const float src0 = S.Load(int3(p, 0)).r;
    if (src0 < 0) return;
    const float src = src0 * gs;
    const int2 mx = int2(size) - 1;
    const float gx = max(abs(S.Load(int3(min(p + int2(2, 0), mx), 0)).r * gs - src), abs(S.Load(int3(min(p + int2(0, 2), mx), 0)).r * gs - src));
    if (gx < 0.03) return;                                              // flat: every motion fits
    float ds = LumAt2(D, float2(p) + sf, size), d0 = LumAt2(D, float2(p), size);
    if (ds < 0 || d0 < 0) return;
    ds *= gd; d0 *= gd;
    float d[6];
    d[0] = abs(ds - src);
    d[5] = abs(d0 - src);
    const float kS[4] = {1.0, -1.0, 2.0, 0.5};
    [unroll] for (int m = 0; m < 4; ++m) {
        const float dv = LumAt2(D, float2(p) + of * kS[m], size);
        d[1 + m] = dv < 0 ? 1.0 : abs(dv * gd - src);                        // (pointing outside: as bad as can be)
    }
    [unroll] for (int q = 0; q < 6; ++q) e[q] += d[q];
    n += 1;
}
[numthreads(1, 1, 1)]
void FgOfCheck(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    T2.GetDimensions(w, h);
    const float2 size = float2(w, h);
    float e[6] = {0, 0, 0, 0, 0, 0};
    float n = 0;
    // the two frames' mean brightness where both are seen: B' brought to A's level for the check
    float ma = 0, mb = 0;
    [loop] for (uint j = 0; j < 768u; ++j) {
        const int2 p = int2((float2(j % 32u, j / 32u) + 0.5) / float2(32, 24) * size);
        const float a = T2.Load(int3(p, 0)).r, b = T3.Load(int3(p, 0)).r;
        if (a >= 0 && b >= 0) { ma += a; mb += b; }
    }
    const float g = mb > 1e-3 && ma > 1e-3 ? clamp(ma / mb, 0.1, 10.0) : 1.0;
    [loop] for (uint k = 0; k < 768u; ++k) {
        const int2 p = int2((float2(k % 32u, k / 32u) + 0.5) / float2(32, 24) * size);
        const float4 sv = T0.Load(int3(p, 0)), ov = T1.Load(int3(p, 0));
        OfCheckAt(T2, T3, p, sv.rg, ov.rg, size, 1.0, g, e, n);   // A here, along the motion into B'
        OfCheckAt(T3, T2, p, sv.ba, ov.ba, size, g, 1.0, e, n);   // B' here, back into A
    }
    U0[int2(0, 0)] = float4(e[0], e[1], e[2], e[3]);
    U0[int2(1, 0)] = float4(e[4], e[5], n, 0);
}

// ---- scene turn: DLSS 5's motion in stick / controller turns -------------------
// DLSS 5's motion vectors come from the head's rotation; a stick turn turns the
// game's camera without the head, so the whole view moves while the vectors say
// it stands still - DLSS 5's history then drags behind (worst inside a foveated
// region, which lags against the untouched rest). The turn left over after the
// head's rotation is measured as a yaw / pitch (coarse grid, then fine) between
// small luma images of the last two frames, and the vectors are made again with it.
// Packing (FgConstants): Size.xy region, Size.zw small luma / working size;
// TanA cur tangents, TanB prev tangents, TanT cur NR rect (eye px);
// MBA = current -> previous rotation; MTA0 prev NR rect, MTA1 eye sizes (cur, prev),
// MTA2 NR rect in the region; MAB1 = grid w, grid h, step (rad); Params.x gate.
float3 SmTurn(float3 d, float2 ab) {
    float cb = cos(ab.y), sb = sin(ab.y), ca = cos(ab.x), sa = sin(ab.x);
    float3 q = float3(d.x, d.y * cb - d.z * sb, d.y * sb + d.z * cb);       // pitch
    return float3(q.x * ca + q.z * sa, q.y, -q.x * sa + q.z * ca);          // yaw
}
// UV in the current NR rect -> UV in the previous NR rect (x < -1e8 behind)
float2 SmPrevUv(float2 uv, float2 ab) {
    float2 e = (TanT.xy + uv * TanT.zw) / MTA1.xy;
    float3 d = float3(lerp(TanA.x, TanA.y, e.x), lerp(TanA.z, TanA.w, e.y), -1.0);
    float3 q = SmTurn(d, ab);
    float3 p = float3(dot(MBA0.xyz, q), dot(MBA1.xyz, q), dot(MBA2.xyz, q));
    if (p.z > -1e-4) return float2(-1e9, -1e9);
    float2 t = p.xy / -p.z;
    float2 puv = float2((t.x - TanB.x) / (TanB.y - TanB.x), (t.y - TanB.z) / (TanB.w - TanB.z));
    return (puv * MTA1.zw - MTA0.xy) / MTA0.zw;
}
// T0 = region colour -> U0 = small luma of the NR rect
[numthreads(8, 8, 1)]
void SmLuma(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.zw)) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(Size.zw);
    float2 src = (MTA2.xy + uv * MTA2.zw) / float2(Size.xy);
    float2 o = 0.25 * MTA2.zw / float2(Size.zw) / float2(Size.xy);
    float3 c = 0.25 * (T0.SampleLevel(Lin, src + float2(-o.x, -o.y), 0).rgb + T0.SampleLevel(Lin, src + float2(o.x, -o.y), 0).rgb +
                       T0.SampleLevel(Lin, src + float2(-o.x, o.y), 0).rgb + T0.SampleLevel(Lin, src + float2(o.x, o.y), 0).rgb);
    float l = dot(saturate(c), float3(0.299, 0.587, 0.114));
    U0[id.xy] = float4(Mode.x != 0 ? l : sqrt(l), 0, 0, 1); // (a perceptual scale either way)
}
// One thread per candidate turn: mean absolute luma difference against the previous frame.
// T0 cur small luma, T1 prev small luma, T2 coarse result (fine pass). U0[k, 0] = cost.
[numthreads(64, 1, 1)]
void SmSearch(uint3 id : SV_DispatchThreadID) {
    const uint gw = (uint)MAB1.x, gh = (uint)MAB1.y;
    if (id.x >= gw * gh) return;
    float2 centre = (Mode.z & 1u) != 0 ? T2.Load(int3(0, 0, 0)).xy : float2(0, 0);
    float2 ab = centre + (float2(id.x % gw, id.x / gw) - float2(gw - 1, gh - 1) * 0.5) * MAB1.z;
    float sum = 0, n = 0;
    [loop] for (int y = 0; y < 28; ++y)
        [loop] for (int x = 0; x < 28; ++x) {
            float2 uv = float2(0.1, 0.1) + float2(x + 0.5, y + 0.5) / 28.0 * 0.8;
            float2 pv = SmPrevUv(uv, ab);
            if (any(pv < 0.0) || any(pv > 1.0)) continue;
            sum += abs(T0.SampleLevel(Lin, uv, 0).r - T1.SampleLevel(Lin, pv, 0).r);
            n += 1;
        }
    U0[int2(id.x, 0)] = float4(n > 784 * 0.45 ? sum / n : 1e6, n, 0, 1);
}
// One thread: the best candidate (parabolic refinement between grid cells). T0 = costs,
// T1 = coarse result (fine pass). U0[0,0] = (yaw, pitch, confidence, cost); (0,0) when
// the turn is not clearly better than none (Params.x: needed relative gain).
[numthreads(1, 1, 1)]
void SmPick(uint3 id : SV_DispatchThreadID) {
    const int gw = (int)MAB1.x, gh = (int)MAB1.y;
    const bool fine = (Mode.z & 1u) != 0;
    float best = 1e9; int bi = 0;
    for (int k = 0; k < gw * gh; ++k) { float v = T0.Load(int3(k, 0, 0)).r; if (v < best) { best = v; bi = k; } }
    const int cx = (gw - 1) / 2, cy = (gh - 1) / 2;
    const float zero = T0.Load(int3(cy * gw + cx, 0, 0)).r; // no turn (coarse) / the coarse choice (fine)
    int bx = bi % gw, by = bi / gw;
    float2 off = 0;
    if (bx > 0 && bx < gw - 1) {
        float l = T0.Load(int3(bi - 1, 0, 0)).r, r = T0.Load(int3(bi + 1, 0, 0)).r, dn = l - 2 * best + r;
        if (dn > 1e-6) off.x = clamp(0.5 * (l - r) / dn, -0.5, 0.5);
    }
    if (by > 0 && by < gh - 1) {
        float u = T0.Load(int3(bi - gw, 0, 0)).r, d = T0.Load(int3(bi + gw, 0, 0)).r, dn = u - 2 * best + d;
        if (dn > 1e-6) off.y = clamp(0.5 * (u - d) / dn, -0.5, 0.5);
    }
    float2 centre = fine ? T1.Load(int3(0, 0, 0)).xy : float2(0, 0);
    float2 ab = centre + (float2(bx, by) + off - float2(cx, cy)) * MAB1.z;
    float conf = fine ? T1.Load(int3(0, 0, 0)).z : saturate((zero - best) / max(zero, 1e-4));
    bool edge = !fine && (bx == 0 || bx == gw - 1 || by == 0 || by == gh - 1); // beyond the search: unreliable
    bool keep = conf >= Params.x && best < 1e5 && !edge && length(ab) > 0.0015;
    if (fine && !(length(centre) > 0.0)) keep = false; // the coarse pass found no turn
    U0[int2(0, 0)] = keep ? float4(ab, conf, best) : float4(0, 0, conf, best);
}
// DLSS 5's motion again, with the scene turn (as Prepare, plus SmTurn). T0 = final result.
// U0 = motion (working size Size.zw). Mode.z & 2: the NR texture is the NR rect 1:1 (padded).
[numthreads(8, 8, 1)]
void SmMotion(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.zw)) return;
    float2 ab = T0.Load(int3(0, 0, 0)).xy;
    if (!(abs(ab.x) + abs(ab.y) > 0.0)) return; // no scene turn: Prepare's vectors stay
    const bool native = (Mode.z & 2u) != 0;
    float2 uv = native ? (float2(id.xy) + 0.5) / MTA2.zw : (float2(id.xy) + 0.5) / float2(Size.zw);
    float2 pv = SmPrevUv(uv, ab);
    float2 mv = pv.x < -1e8 ? float2(0, 0) : pv - uv;
    if (native) mv *= MTA2.zw / float2(Size.zw);
    U0[id.xy] = float4(mv, 0, 0);
}

// ---- DLSS Gen (NVIDIA DLSS Frame Generation) ----------------------------------
// The network gets the newer frame as a display-encoded RGBA8 "backbuffer", motion
// vectors and a flat depth, and makes the frame half way to it from the frame before.
// The motion is this engine's own: the head's turn between the two frames (exact, from
// the poses) plus the measured optical flow on top - the world as the network expects
// it from a game (camera motion included), in uv units (scale 1).
float Dec1(float v) { v = saturate(v); return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4); }
// With foveated rendering the network makes two pictures: the whole eye at the outside's resolution, and the sharp area at
// full resolution. Size.xy = the picture's size. MTA0 = the part of the eye it shows (x, y, w, h in the eye's pixels), in the
// newer frame; MTA1 = in the older one; MTA2 = the eye's size, the flow grid's size.
// T0 = history -> U0 = RGBA8 colour. Mode.y: smaller than the part it shows (averaged in linear light)
[numthreads(8, 8, 1)]
void FgDgIn(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.xy)) return;
    float4 c;
    [branch] if (Mode.y != 0) {
        const float2 k = MTA0.zw / float2(Size.xy), p = MTA0.xy + (float2(id.xy) + 0.5) * k;
        float3 sum = 0;
        [unroll] for (int i = 0; i < 4; ++i) {
            float3 q = T0.SampleLevel(Lin, (p + float2((i & 1) ? 0.25 : -0.25, (i & 2) ? 0.25 : -0.25) * k) / MTA2.xy, 0).rgb;
            if (Mode.x != 0) q = float3(Dec1(q.r), Dec1(q.g), Dec1(q.b));
            sum += q;
        }
        sum *= 0.25;
        c = float4(Enc1(sum.r), Enc1(sum.g), Enc1(sum.b), 1);
    } else {
        c = T0.Load(int3(int2(id.xy) + int2(MTA0.xy), 0));
        if (Mode.x == 0) c.rgb = float3(Enc1(c.r), Enc1(c.g), Enc1(c.b));
    }
    U0[id.xy] = float4(saturate(c.rgb), 1);
}
// T0 = flow (rg A->B', ba B'->A, flow-grid pixels) ; U0 = motion (uv: where this pixel
// of B was in A) ; U1 = depth (flat). Size.zw = the motion grid. The sharp area may move between the
// two frames (the eyes do): to the network that is one more motion.
[numthreads(8, 8, 1)]
void FgDgMv(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.zw)) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(Size.zw), uvB = (MTA0.xy + uv * MTA0.zw) / MTA2.xy;
    float2 uvA = uvB, q;
    if ((Mode.z & FL_NOMOTION) == 0 && Proj(Rot(MAB0, MAB1, MAB2, Dir(uvB, TanB)), TanA, q)) {
        if (Inside(q)) q += T0.SampleLevel(Lin, q, 0).ba / MTA2.zw;
        uvA = q;
    }
    U0[id.xy] = float4((uvA * MTA2.xy - MTA1.xy) / MTA1.zw - uv, 0, 0);
    U1[id.xy] = float4(0.5, 0.5, 0.5, 0.5); // a flat depth half way (no engine depth)
}
// T0 = the network's whole eye (RGBA8, display-encoded), T1 = its "interpolation disabled" word
// (1x1, as bytes), T2 = the newer frame (history) -> U0 = history-like values. Disabled (it saw
// a cut): the newer frame instead (turned to the half-way camera by the frame generator).
// Mode.y & 1: T0 is smaller than the eye; & 2: T3 = the sharp area, T4 = its word. MTA0 = where the sharp picture is
// at this moment (the eye's pixels); MTA1 = the sharp area's centre and radii; Params.x = how far out it fades (1 = its edge).
// T5 = the whole eye's motion, MBA0 / MBA1 = where the sharp picture was in the older / newer frame, Params.y = the moment:
// what was not in both of them (it came in from the side in a quick turn) the network could not follow there - it did
// in the whole eye's picture.
float Within(float2 p, float4 r, float2 eye) {
    const float2 lo = p - r.xy, hi = r.xy + r.zw - p;
    const float edge = 0.02 * eye.x; // (the eye's own border is no border of the cut)
    float d = 1e6;
    if (r.x > 0.5) d = min(d, lo.x);
    if (r.y > 0.5) d = min(d, lo.y);
    if (r.x + r.z < eye.x - 0.5) d = min(d, hi.x);
    if (r.y + r.w < eye.y - 0.5) d = min(d, hi.y);
    return smoothstep(0.0, edge, d);
}
[numthreads(8, 8, 1)]
void FgDgOut(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.xy)) return;
    if (any(T1.Load(int3(0, 0, 0)) > 0.0)) { U0[id.xy] = float4(T2.Load(int3(id.xy, 0)).rgb, 1); return; }
    const float2 px = float2(id.xy) + 0.5;
    float w = 0;
    float3 sharp = 0;
    [branch] if ((Mode.y & 2u) != 0) {
        w = 1.0 - smoothstep(1.0, max(Params.x, 1.001), length((px - MTA1.xy) / MTA1.zw));
        if (any(T4.Load(int3(0, 0, 0)) > 0.0)) w = 0;
        const float2 q = (px - MTA0.xy) / MTA0.zw;
        if (!Inside(q)) w = 0;
        if (w > 0) {
            const float2 m = T5.SampleLevel(Lin, px / MTA2.xy, 0).xy * MTA2.xy; // from the newer frame to the older one
            const float2 seen = m + MBA1.xy - MBA0.xy; // the same motion inside the cut, which may have moved itself
            // (the network spoils about three quarters of the motion more than what really came in)
            w *= Within(px + m * Params.y + 0.75 * seen, MBA0, MTA2.xy) * Within(px - m * (1.0 - Params.y), MBA1, MTA2.xy) * Within(px, MTA0, MTA2.xy);
        }
        if (w > 0) sharp = SampleSharp(T3, q).rgb;
    }
    float3 c = sharp;
    if (w < 1.0) {
        const float3 o = (Mode.y & 1u) != 0 ? SampleSharp(T0, px / float2(Size.xy)).rgb : T0.Load(int3(id.xy, 0)).rgb;
        c = lerp(o, sharp, w);
    }
    c = saturate(c);
    if (Mode.x == 0) c = float3(Dec1(c.r), Dec1(c.g), Dec1(c.b));
    U0[id.xy] = float4(c, 1);
}
)HLSL";

// The hardware flow's vectors (R16G16_SINT, S10.5: 1/32 pixel, one per grid block) to
// frame generation's flow (flow_m: rg A->B', ba B'->A, flow-grid pixels). Its own source:
// it reads integer textures. Must match FgConstants (60 DWORDs).
inline constexpr char kFgOfHlsl[] = R"HLSL(
cbuffer C : register(b0) {
    uint4  Size;      // the optical flow engine's input w,h ; flow_m w,h
    uint4  Mode;      // x: grid ; y,z: its output w,h
    float4 TanA, TanB, TanT, MBA0, MBA1, MBA2, MTA0, MTA1, MTA2, MAB0, MAB1, MAB2;
    float4 Params;    // x: calibration (1 = as documented)
};
Texture2D<int2> F0 : register(t0);   // input A, reference B': A -> B'
Texture2D<int2> F1 : register(t1);   // input B', reference A: B' -> A
RWTexture2D<float4> U0 : register(u0);
float2 Vec(Texture2D<int2> t, float2 gp) {   // bilinear, gp in output-grid texels
    const float2 q = gp - 0.5;
    const int2 i0 = int2(floor(q));
    const float2 f = q - floor(q);
    const int2 mx = int2(Mode.yz) - 1;
    const float2 a = float2(t.Load(int3(clamp(i0, int2(0, 0), mx), 0)));
    const float2 b = float2(t.Load(int3(clamp(i0 + int2(1, 0), int2(0, 0), mx), 0)));
    const float2 c = float2(t.Load(int3(clamp(i0 + int2(0, 1), int2(0, 0), mx), 0)));
    const float2 d = float2(t.Load(int3(clamp(i0 + int2(1, 1), int2(0, 0), mx), 0)));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y) / 32.0;
}
[numthreads(8, 8, 1)]
void FgOfOut(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size.zw)) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(Size.zw);
    const float2 gp = uv * float2(Size.xy) / float(max(Mode.x, 1u));
    const float2 k = float2(Size.zw) / float2(Size.xy) * Params.x;   // input pixels -> flow-grid pixels
    U0[id.xy] = float4(Vec(F0, gp) * k, Vec(F1, gp) * k);
}
)HLSL";

} // namespace nvr
