// Neural Rendering VR - GPL-3.0-or-later
// "Eye width": what to answer a game that asks SteamVR for the eye image size, so that the images it hands over come
// out at the wanted width. Some games multiply the answer by a render scale of their own (DeoVR: 1.5 while it starts,
// then its setting, for example 1.7; half of it while its image does not need more). That scale is measured from the
// images the game submits, and divided out. No Windows or engine code here: tests/eye_size_test.cpp.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace nvr {
struct EyeSizer {
    uint32_t told = 0;      // the last width answered (0: the game has not asked since we are here)
    uint32_t width = 0;     // the last width submitted
    uint32_t width_of = 0;  // the answer those images were made from (0: SteamVR's own, before we were here)

    void Submitted(uint32_t w) {
        if (!w || w == width) return;
        width = w;
        width_of = told;
    }
    // The game's own scale, 1 .. 3. Below 1 it is one of the halved phases: the full one is twice that. (A setting
    // that really is below 1 then gives a smaller image than wanted, never a larger one.)
    float Scale(uint32_t steamvr) const {
        const uint32_t of = width_of ? width_of : steamvr;
        if (!width || !of) return 1.f;
        float r = (float)width / (float)of;
        if (r < 0.97f) r *= 2.f;
        if (r < 1.03f) return 1.f;
        return std::min(r, 3.f);
    }
    // `steamvr`: SteamVR's recommended size, `wanted`: the width to end up with. false: leave SteamVR's answer.
    bool Answer(uint32_t steamvr_w, uint32_t steamvr_h, uint32_t wanted, uint32_t* w, uint32_t* h) {
        if (!steamvr_w || !steamvr_h || wanted < 512) { told = steamvr_w; return false; }
        const uint32_t nw = (uint32_t)(std::min<uint32_t>(wanted, 16384) / Scale(steamvr_w)) & ~3u;
        const uint32_t nh = (uint32_t)std::lround((double)steamvr_h * nw / steamvr_w) & ~3u;
        if (nw < 256 || nh < 256 || nh > 16384) { told = steamvr_w; return false; }
        *w = nw; *h = nh;
        told = nw;
        return true;
    }
};

// The same for an OpenXR app (xrEnumerateViewConfigurationViews), which may ask on every frame and makes its swapchains
// anew when the answer changes. Its own scale is taken once, from the first swapchain that has the shape of the answer
// (or of two eyes side by side), and kept - an answer that followed every size could make it start over for ever.
struct XrEyeSizer {
    uint32_t told_w = 0, told_h = 0; // the last answer
    float scale = 1.f;
    bool measured = false;

    bool Answer(uint32_t w, uint32_t h, uint32_t max_w, uint32_t max_h, uint32_t wanted, uint32_t* nw, uint32_t* nh) {
        if (!w || !h || wanted < 512) { told_w = told_h = 0; return false; }
        double aw = std::min<uint32_t>(wanted, 16384) / (double)scale, ah = aw * h / w;
        const double fit = std::min({1., max_w ? max_w / aw : 1., max_h ? max_h / ah : 1.});
        const uint32_t rw = (uint32_t)(aw * fit + 0.01) & ~3u, rh = (uint32_t)std::lround(ah * fit) & ~3u;
        if (rw < 256 || rh < 256) { told_w = told_h = 0; return false; }
        *nw = told_w = rw; *nh = told_h = rh;
        return true;
    }
    // A colour swapchain of the app's; true: its scale is known from now on (and is not 1)
    bool Created(uint32_t w, uint32_t h) {
        if (measured || !told_w || !told_h || !w || !h) return false;
        const float shape = ((float)w / h) / ((float)told_w / told_h);
        const float eye_w = std::fabs(shape - 1.f) < 0.03f ? (float)w : std::fabs(shape - 2.f) < 0.06f ? w * 0.5f : 0.f;
        const float r = eye_w / told_w;
        if (r < 0.4f || r > 3.f) return false; // (a menu, a video surface)
        measured = true;
        if (std::fabs(r - 1.f) < 0.03f) return false;
        scale = r;
        return true;
    }
};
} // namespace nvr
