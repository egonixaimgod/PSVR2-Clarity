// Neural Rendering VR - GPL-3.0-or-later
// Edge fill: the size of its own image. The fill only shows as a rim around the
// game's picture and is soft by nature (stretched, mirrored or repeated edges), so
// it is made at about a third of the game's pixel density and never larger than
// 1536 pixels a side: wide margins made a 4096x4096 image per eye (16 MP, twice,
// every game frame), and with frame generation on top the GPU ran out of memory.
#pragma once
#include <algorithm>
#include <cstdint>

namespace nvr {

// w, h: the game's eye image; sx, sy: how much wider / taller the fill's view is
// (its tangent span over the game's)
inline void FillImageSize(float w, float h, float sx, float sy, uint32_t& ow, uint32_t& oh) {
    constexpr float kDensity = 0.30f, kMax = 1344.f, kMin = 64.f; // (4.6.3: was 0.34 / 1536 - a quarter fewer pixels made and copied every frame)
    float fw = kDensity * w * std::max(1.f, sx), fh = kDensity * h * std::max(1.f, sy);
    const float big = std::max(fw, fh);
    if (big > kMax) { fw *= kMax / big; fh *= kMax / big; } // the aspect kept
    ow = (uint32_t)std::clamp(fw, kMin, kMax);
    oh = (uint32_t)std::clamp(fh, kMin, kMax);
}

// (4.6.3) How often the whole eye image is captured for the fill (the rim is captured every game frame). Edge
// stretch is made of the rim alone - the whole image only keeps its blurred far reach roughly current; mirror
// and rim repeat show the picture's inside further out.
inline int FillWholeEvery(int mode) { return mode == 1 ? 12 : 3; }

} // namespace nvr
