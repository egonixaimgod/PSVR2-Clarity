// Neural Rendering VR - GPL-3.0-or-later
// (4.6.0) Edge fill's reach, adaptive: how far past the game's picture the runtime can turn an old frame is the
// head's turn during the time a frame is shown again (a slow game, a DLSS 5 or frame generation frame waiting).
// The setting ("How far") is the least; when the head turns faster than that covers, the fill reaches further
// (up to 45 degrees) so no black edge shows, and comes back down a few seconds after.
#pragma once
#include <windows.h>
#include <algorithm>
#include <cmath>
#include "vrmath.hpp"

namespace nvr {

struct FillAdapt {
    Quat last{0, 0, 0, 1};
    ULONGLONG last_t = 0, interval_t = 0;
    float speed = 0;      // head turn, degrees per second (a peak hold that decays)
    float frame_ms = 14;  // time between the game's frames (EMA)
    // a game frame with the head's orientation (call once per game frame)
    void Note(const Quat& q) {
        const ULONGLONG now = GetTickCount64();
        if (last_t && now > last_t && now - last_t < 500) {
            const float dt = (float)(now - last_t) / 1000.f;
            const float d = std::fabs(last.x * q.x + last.y * q.y + last.z * q.z + last.w * q.w);
            const float deg = 2.f * std::acos(std::min(1.f, d)) * 57.2958f;
            const float v = deg / dt;
            speed = v > speed ? v : speed * std::pow(0.5f, dt / 1.5f) + v * 0.02f; // up at once, half-life 1.5 s down
            frame_ms = frame_ms * 0.9f + (float)(now - last_t) * 0.1f;
        }
        last = q;
        last_t = now;
    }
    // the reach to use, degrees on each side
    float Margin(float setting) const {
        const float shown_s = std::clamp(frame_ms * 2.f + 25.f, 20.f, 250.f) / 1000.f; // a frame shown twice, plus latency
        const float need = speed * shown_s * 1.25f + 3.f;
        return std::clamp(std::max(setting, need), 5.f, 45.f);
    }
};

} // namespace nvr
