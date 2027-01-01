// Neural Rendering VR - GPL-3.0-or-later
// Frame generation's multiplier, shared by the OpenXR, OpenVR and LibOVR
// presenters: how many headset frames each game frame covers.
//
// A VR game's frames always last a whole number of headset frames (the
// runtime's vsync), so the game runs at refresh / m and m-1 frames are
// generated in between: the game's frame rate is brought up to the headset's
// refresh rate (90 Hz: a 50 fps game runs at 45 with 2x, a 38 fps game at 30
// with 3x, a 22 fps game at 18 with 5x ...).
//  - Adaptive: m follows the game - up within a few frames when it can't keep
//    up (the headset would get fewer frames than its refresh), down one step
//    at a time when it has had plenty of time (each step down is checked too).
//  - 2x / 3x / 4x: that multiplier; with "Always reach the headset's refresh
//    rate" (default) it is a minimum and is raised the same way when the game
//    falls behind.
// Every raise is checked: if the headset does not get more frames per second
// with it (the game's own CPU work per frame is longer than a headset frame,
// so more generated frames can't fit), it is undone and not tried again for
// 10 s - no spiral to 6x that helps nothing.
// The game's own work per frame decides (as VectorXR's pacing does): m covers it
// with a margin, never much more - a higher m only holds the game back (each game
// frame lasts m headset frames) and makes frames from fewer, further-apart ones
// (more smear). Late frames alone raise m only when most frames are late (a game
// limited by its GPU work, which its CPU time doesn't show) and by at most two steps
// above what its work needs.
// The runtime's own smoothing (Pimax Smart Smoothing, SteamVR Motion Smoothing,
// Meta ASW, Virtual Desktop SSW) halves the frame rate it asks for: the headset's
// frame period doubles. Two frame generators on top of each other smear and
// judder, so frame generation pauses (1x) while that lasts, and the log says so.
#pragma once
#include "fps_meter.hpp"
#ifndef NVR_PACER_NOW
#define NVR_PACER_NOW() RealMs()
#endif
#include <windows.h>
#include <algorithm>
#include <cmath>
#include "log.hpp"

namespace nvr {

struct FgPacer {
    static constexpr int kMax = 6;      // 15 fps -> 90 Hz
    int m = 2;
    double busy_ema = 0, cycle_ema = 0, period_ms = 0;
    int window = 0, misses = 0, recent = 0; // recent: misses in the last 8 frames (bits)
    ULONGLONG changed_at = 0, hold_until = 0;
    int last_base = -1;
    // checking the last raise
    int probe_from = 0, probe_frames = 0;
    double probe_rate = 0, probe_cycle = 0;
    bool cpu_note = false;
    // the last step down: undone (and no step down for 15 s) when the game then misses frames
    int down_from = 0;
    ULONGLONG down_at = 0, down_hold = 0;
    double down_hold_busy = 0;      // the game's work when that hold began
    int down_fails = 0;             // step downs undone in a row: the hold grows 4 s, 8 s, 16 s (back to 4 s after one that holds)
    int frames = 0;                     // since the start / the last mode change (first frames are slow: ignored)
    // the headset's own frame period (the shortest seen lately) and the runtime halving it
    double nominal = 0;
    int halving_frames = 0;
    bool halving = false;
    // adaptive at most this multiplier ("only when needed": 2x / 3x / 4x as the most)
    int cap = kMax, last_cap = kMax;
    // (4.6.0) flip-flopping: 3x -> 4x -> 3x -> 4x every second or two (your Cyberpunk log, a game whose own work per
    // frame swings with the scene and the engine host's answers) - each change is a visible step in smoothness.
    // Two direction changes within 8 s hold the multiplier where it is for 20 s.
    int last_dir = 0, flaps = 0;
    ULONGLONG last_change = 0;
    bool flap_note = false;

    static int Base(int mode) { return mode == 0 ? 2 : mode == 1 ? 3 : mode == 2 ? 4 : 1; }

    // mode: 0 2x, 1 3x, 2 4x, 3 adaptive. Returns the multiplier for the next frame.
    // busy_ms: the game's own CPU work for its last frame (from its frame wait to its submit),
    // cycle_ms: time between its last two submits, period: the headset's frame period (ms).
    // runtime_period: `period` is the runtime's own display period (OpenXR's predictedDisplayPeriod),
    // not one measured from the waits (those stretch when the game is slow): only then can the
    // runtime's half rate be told apart.
    int Update(int mode, bool fill, double busy_ms, double cycle_ms, double period, const char* who, bool runtime_period = false) {
        const int base = Base(std::clamp(mode, 0, 3));
        const bool adaptive = mode == 3;
        if (period > 1.0 && period < 50.0) period_ms = period;
        const double P = period_ms > 1.0 ? period_ms : 11.1;
        // the panel's own period: the shortest seen, drifting up slowly (a refresh rate change)
        if (period_ms > 1.0) nominal = nominal <= 0 || period_ms < nominal ? period_ms : nominal + (period_ms - nominal) * 0.0005;
        const ULONGLONG now = NVR_PACER_NOW(); // (real time: a speed hack changes the game's own clocks)
        const int top = adaptive ? std::clamp(cap, 1, kMax) : kMax;
        if (base != last_base || cap != last_cap) { // the user changed the mode: start from it
            last_base = base;
            last_cap = cap;
            m = adaptive ? std::min(std::max(m, 2), top) : base;
            window = misses = recent = probe_from = down_from = 0;
            hold_until = down_hold = 0;
            changed_at = now;
            frames = 0;
        }
        // the runtime halving the frame rate (its own smoothing): pause until it stops
        {
            const bool half = runtime_period && nominal > 1.0 && P > nominal * 1.8;
            halving_frames = half ? std::min(halving_frames + 1, 200) : std::max(halving_frames - 4, 0);
            const bool now_halving = halving ? halving_frames > 0 : halving_frames >= 45;
            if (now_halving != halving) {
                halving = now_halving;
                if (halving)
                    Log("%s: the runtime shows frames at half rate (%.0f Hz of %.0f Hz) - its own smoothing is on (Pimax Smart Smoothing, "
                        "SteamVR Motion Smoothing, Meta ASW or Virtual Desktop SSW): turn it off for frame generation; until then "
                        "frame generation pauses (two of them on top of each other smear)",
                        who, 1000.0 / P, 1000.0 / nominal);
                else
                    Log("%s: the runtime shows frames at the full rate again - frame generation resumes", who);
                m = halving ? 1 : std::max(adaptive ? 1 : base, 2);
                window = misses = recent = probe_from = down_from = 0;
                changed_at = now;
            }
            if (halving) return m = 1;
        }
        if (!adaptive && !fill) { m = base; return m; }
        if (cycle_ms > 0 && ++frames < 30) return m; // start-up: shaders, first allocations
        if (busy_ms > 0 && busy_ms < 500) busy_ema = busy_ema <= 0 ? busy_ms : busy_ema * 0.85 + busy_ms * 0.15;
        if (cycle_ms > 0 && cycle_ms < 1000) cycle_ema = cycle_ema <= 0 ? cycle_ms : cycle_ema * 0.85 + cycle_ms * 0.15;
        const int floor_m = adaptive ? 1 : base;
        const int old = m;
        // the game got much lighter since a step down was undone (a menu, a lighter scene): that
        // hold was for a heavier game - stepping down may be tried again at once
        if (down_hold && now < down_hold && busy_ema > 0 && busy_ema < down_hold_busy * 0.6) down_hold = 0;
        // a raise being checked: did the headset get more frames per second?
        if (probe_from && cycle_ms > 0) {
            probe_cycle += cycle_ms;
            if (++probe_frames >= 24) {
                const double rate = m * 1000.0 * probe_frames / probe_cycle;
                if (rate < probe_rate * 1.12) { // worth it: clearly more frames (each step costs the game frame rate)
                    if (!cpu_note) {
                        cpu_note = true;
                        Log("%s: frame generation: %dx brought too few extra frames to the headset (%.0f/s, %dx: %.0f/s) - the game's own "
                            "work per frame (%.1f ms) is longer than a headset frame (%.1f ms), so it stays at %dx",
                            who, m, rate, probe_from, probe_rate, busy_ema, P, std::max(floor_m, probe_from));
                    }
                    m = std::max(floor_m, probe_from);
                    hold_until = now + 10000;
                    changed_at = now;
                    window = misses = recent = 0;
                }
                probe_from = 0;
            }
            if (m != old) return m;
        }
        const bool miss = cycle_ms > m * P * 1.25;
        recent = ((recent << 1) | (miss ? 1 : 0)) & 0xFF;
        ++window;
        if (miss) ++misses;
        int bits = 0;
        for (int v = recent; v; v >>= 1) bits += v & 1;
        // how many headset frames the game needs: from its frame time (CPU and GPU, the
        // cycle it really takes when it can't keep up) and its own CPU work
        // what the game's own work needs (its CPU time; the GPU's shows as late frames)
        const int need_work = std::clamp((int)std::ceil((busy_ema * 1.1 + 0.5) / P), 1, kMax);
        const double game_ms = std::max(busy_ema, bits >= 6 ? cycle_ema - (m - 1) * P : 0.0);
        const int need = std::clamp(std::min((int)std::ceil((game_ms * 1.08 + 0.4) / P), need_work + 2), 1, kMax);
        if (down_from && bits >= 4 && now - down_at < 3000) {
            m = down_from;                                                  // the step down was too far
            down_from = 0;
            // (not 15 s at once: a game that got lighter - a menu, a lighter scene - stood held at a
            // high multiplier, its own frame rate a half or a third of what it could do, after one
            // unlucky late frame; repeated failures still back off to 16 s)
            down_hold = now + (4000ull << std::min(down_fails, 2));
            ++down_fails;
            down_hold_busy = busy_ema;
            probe_from = 0;
        } else if (m < std::min(top, need_work + 2) && !probe_from && now >= hold_until && now - changed_at >= 250 &&
                   (bits >= 6 || (window >= 8 && need > m))) {
            const double rate = cycle_ema > 0 ? m * 1000.0 / cycle_ema : 0;
            m = std::clamp(m + 1, floor_m, top);                            // up: one step at once (then checked)
            probe_from = old; probe_frames = 0; probe_rate = rate; probe_cycle = 0;
            down_from = 0;
        } else if (m > floor_m && now >= down_hold && window >= 20 && now - changed_at >= 1200 &&
                   (((double)misses / window < 0.05 && busy_ema < (m - 1) * P * 0.75) || m > need_work + 2)) {
            down_from = m;                                                  // down: slowly, one step (then checked)
            down_at = now;
            m = std::max(floor_m, m - 1);
        }
        if (down_from && now - down_at >= 3000) { down_from = 0; down_fails = 0; } // (the step down held)
        if (m < floor_m) m = floor_m;
        if (m > top) m = top;
        if (m != old) {
            const int dir = m > old ? 1 : -1;
            if (last_dir && dir != last_dir && now - last_change < 8000) ++flaps;
            else if (now - last_change >= 20000) flaps = 0;
            last_dir = dir;
            last_change = now;
            if (flaps >= 2) {
                // keep the higher of the two (fewer late frames - the smoother one), and hold it
                m = std::max(m, old);
                hold_until = down_hold = now + 20000;
                down_from = probe_from = 0;
                flaps = 0;
                if (!flap_note) {
                    flap_note = true;
                    Log("%s: frame generation kept changing between %dx and %dx - held at %dx for 20 s at a time (steady pacing)", who,
                        std::min(old, m), std::max(old, m), m);
                }
            }
            changed_at = now;
            window = misses = recent = 0;
            Log("%s: frame generation %dx -> %dx (game %.1f ms of work, %.1f ms per frame; headset %.1f ms = %.0f Hz)", who, old, m,
                busy_ema, cycle_ema, P, 1000.0 / P);
        } else if (window >= 90 && now - changed_at >= 4000) {
            window = misses = 0;
        }
        return m;
    }
};

} // namespace nvr
