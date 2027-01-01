// Neural Rendering VR - GPL-3.0-or-later
//
// Frame generation's AER mode (per game, for alternate-eye mods: Luke Ross
// R.E.A.L. VR, vrframework AER). Those mods render the two eyes at different
// moments: either both eyes new in every submission but half a game frame apart
// ("paired": L at 0, R at 0.5), or one eye new per submission (the other a copy).
// Shown as they come, the eyes are out of step and generated frames in between
// flash back and forth against them. In AER mode every frame shown has both
// eyes at one moment: the eye rendered at that moment as it is, the other made
// between its own two frames (as OFXR-Bridge's AER framegen: A=(L0,R1),
// B=(L2,R3) -> (L1,R1), (L2,R2)).
//
// AerPhase finds which eye of a pair is the older one from the render poses the
// mod submits: the rotation between the two eyes changes with the head's turn
// when they were rendered at different moments (regression of that change on
// the turn per frame: +0.5 = the right eye is half a frame newer). When the mod
// gives both eyes one pose, the per-game "swap" setting decides.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace nvr {

struct AerPhase {
    // quaternions x, y, z, w
    static void Mul(const float a[4], const float b[4], float o[4]) {
        o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
        o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
        o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
        o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
    }
    static void Conj(const float a[4], float o[4]) { o[0] = -a[0]; o[1] = -a[1]; o[2] = -a[2]; o[3] = a[3]; }
    static void Norm(float q[4]) {
        const float l = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        if (l > 1e-8f) for (int i = 0; i < 4; ++i) q[i] /= l;
    }
    // rotation vector (axis * angle) of a unit quaternion
    static void Log3(const float q_in[4], float v[3]) {
        float q[4] = {q_in[0], q_in[1], q_in[2], q_in[3]};
        if (q[3] < 0) for (float& x : q) x = -x;
        const float s = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]);
        const float k = s > 1e-7f ? 2.f * std::atan2(s, q[3]) / s : 2.f;
        v[0] = q[0] * k; v[1] = q[1] * k; v[2] = q[2] * k;
    }

    bool have = false;
    float prev_l[4] = {0, 0, 0, 1};
    float mean_r[4] = {0, 0, 0, 1}; // the eyes' fixed relative rotation (canted displays)
    int frames = 0;
    double num = 0, den = 0;
    float s = 0;                    // + : the right eye newer, - : the left eye newer (in frames)
    // the decision, held: once one eye has been seen to be the older one for a while it
    // stays so (a measurement near the threshold made the eyes swap roles back and forth -
    // every made frame then had the eyes from other moments: flashes)
    int locked = -1, run_eye = -1, run = 0;
    // (4.6.3) all the turning seen so far (not decayed): how much the poses could have told by now
    double den_total = 0;
    bool auto_on = false;
    int auto_run = 0, auto_gone = 0;
    // both eyes measured at one moment (a synchronized / "stereoscopic 3D" mode, or the mod's
    // own frame interpolation filling the stale eye): AER mode then shifts nothing - with the
    // AER toggle on, such a game would otherwise get one eye moved half a frame (ghosting)
    bool synced = false;
    int sync_run = 0;

    void Reset() { *this = AerPhase{}; }
    // The mod changed how it renders (one new eye per frame <-> both eyes new): what was learned
    // about the eyes belongs to the old way - start again (a held decision took ~3 s to turn)
    int stale_seen = -1;
    void Track(bool stale) {
        const int v = stale ? 1 : 0;
        if (stale_seen >= 0 && v != stale_seen) Reset();
        stale_seen = v;
    }

    void Update(const float ql[4], const float qr[4]) {
        float cl[4], r[4];
        Conj(ql, cl);
        Mul(cl, qr, r);
        if (r[3] < 0) for (float& x : r) x = -x;
        if (frames == 0) for (int i = 0; i < 4; ++i) mean_r[i] = r[i];
        else {
            const float d = r[0] * mean_r[0] + r[1] * mean_r[1] + r[2] * mean_r[2] + r[3] * mean_r[3];
            for (int i = 0; i < 4; ++i) mean_r[i] = mean_r[i] * 0.98f + (d < 0 ? -r[i] : r[i]) * 0.02f;
            Norm(mean_r);
        }
        ++frames;
        if (have && frames > 30) {
            float cp[4], d[4], w[3], cm[4], dev[4], dv[3];
            Conj(prev_l, cp);
            Mul(cp, ql, d); // this frame's turn, in the left eye's frame
            Log3(d, w);
            Conj(mean_r, cm);
            Mul(r, cm, dev); // the eyes' relative rotation minus its usual value
            Log3(dev, dv);
            const float ww = w[0] * w[0] + w[1] * w[1] + w[2] * w[2];
            // (4.6.3) turning: from 0.03 degrees per frame (before: 0.23 - a turn of 17 degrees a second at 72 Hz.
            // Looking around the VR panel or playing with a steady head never reached it: "which eye is older not
            // seen yet" for a whole session). The eyes' poses come from one tracker: where they are a half frame
            // apart, the change between them follows the head's turn exactly - a small steady motion is enough.
            if (ww > 0.0005f * 0.0005f && ww < 0.2f * 0.2f) {
                num = num * 0.995 + (dv[0] * w[0] + dv[1] * w[1] + dv[2] * w[2]);
                den = den * 0.995 + ww;
                den_total += ww;
            }
        }
        for (int i = 0; i < 4; ++i) prev_l[i] = ql[i];
        have = true;
        if (den > 1e-6) s = (float)(num / den);
        const int raw = Raw();
        if (raw >= 0 && raw == run_eye) ++run;
        else { run_eye = raw; run = raw >= 0 ? 1 : 0; }
        if (raw >= 0 && raw != locked && run >= (locked < 0 ? 20 : 240)) locked = raw; // the opposite: only when it lasts (~3 s)
        // (4.6.3) AER mode on by itself (the per-game setting off): on after a second of the eyes seen half a frame
        // apart, off after half a second of the poses no longer showing it - not back and forth at the threshold
        const bool half_now = locked >= 0 && raw == locked && std::fabs(s) > 0.35f && std::fabs(s) < 0.7f;
        if (half_now) { auto_run = std::min(auto_run + 1, 1000); auto_gone = 0; }
        else { auto_run = 0; if (raw < 0 || raw != locked) ++auto_gone; }
        if (!auto_on && auto_run >= 72) auto_on = true;
        if (auto_on && auto_gone >= 36) auto_on = false;
    }
    // (4.6.3: "both eyes at one moment, seen in the poses" is gone. Poses that never differ with the turn say
    // only that the mod gives both eyes one head pose - a paired alternate-eye mod does that as much as a
    // synchronized one, on a headset with canted displays too. See AerChoose.)
    // The poses could have told by now (plenty of turning seen) and did not
    bool NoTell() const { return den_total > 0.004 && locked < 0; }
    // the eyes are about half a frame apart (0.35 - 0.7), steadily: what an alternate-eye mod's pairs look like
    bool Half() const { return auto_on && locked >= 0; }
    int Raw() const {
        if (den < 0.00004) return -1; // (about half a second of an ordinary small head motion)
        if (s > 0.2f) return 0;
        if (s < -0.2f) return 1;
        return -1;
    }
    // 0: the left eye is the older one, 1: the right, -1: not known (one pose for both / no turns yet)
    int Older() const { return locked; }
};

// Per-eye time offsets (in game frames) for AER mode: paired submissions put the
// newer eye half a frame after the older one; one-new-eye-per-frame games
// (`stale`, the stale-eye detection) are already a frame apart.
inline void AerOffsets(bool aer_mode, bool stale, int older, double ofs[2]) {
    ofs[0] = ofs[1] = 0.0;
    if (!aer_mode || stale) return;
    ofs[older == 1 ? 0 : 1] = 0.5;
}

// (4.6.3) What AER mode does with this game right now.
//   toggle: the per-game setting "this game is AER" ; swap: its "swap eyes" ; stale: one eye new per frame
//   (seen by the stale-eye detection - handled on its own, no half-frame shift).
// - The poses show the eyes half a frame apart: that order - with the setting on, and without it too (automatic).
// - The setting on and the poses do not tell (one head pose for both eyes): as OFXR-Bridge's AER framegen, the
//   left eye is taken as the older one of each pair; "swap eyes" turns it round. (4.6.2 waited for the poses to
//   tell - with such a mod they never do, and AER mode did nothing at all.)
struct AerChoice {
    bool mode = false;  // AER handling on (every frame shown: both eyes at one moment)
    bool shift = false; // the newer eye is half a frame after the older one
    int older = 0;
    int why = 0;        // 0 off, 1 / 2 seen in the poses (left / right older), 3 / 4 taken (left / right older), 6 one eye per frame
};
inline AerChoice AerChoose(const AerPhase& p, bool stale, bool toggle, bool swap) {
    AerChoice c;
    if (stale) { c.mode = toggle; c.why = toggle ? 6 : 0; return c; }
    const int seen = p.Older();
    if (seen >= 0 && (toggle || p.Half())) { c.mode = c.shift = true; c.older = seen; c.why = 1 + seen; return c; }
    if (!toggle) return c;
    c.mode = c.shift = true;
    c.older = swap ? 1 : 0;
    c.why = swap ? 4 : 3;
    return c;
}
inline const char* AerWhy(int why, bool toggle) {
    switch (why) {
    case 1: return toggle ? "the left eye is rendered half a frame before the right (seen in the poses)"
                          : "the game renders its eyes half a frame apart, the left one first (seen in the poses) - AER mode on by itself";
    case 2: return toggle ? "the right eye is rendered half a frame before the left (seen in the poses)"
                          : "the game renders its eyes half a frame apart, the right one first (seen in the poses) - AER mode on by itself";
    case 3: return "the left eye is taken as the older one of each pair (the mod's poses do not tell; 'Swap eyes' turns it round). "
                   "For the mod's plain alternate-eye rendering only (Luke Ross: 'Legacy AER') - with 'AER V2' or the mod's own "
                   "reconstruction / interpolation both eyes already show one moment: turn 'AER mode' off there";
    case 4: return "the right eye is taken as the older one of each pair ('Swap eyes' is on)";
    case 6: return "one new eye per frame (the stale-eye copy is left out)";
    default: return "off";
    }
}

// (4.6.3) What the game sends, for the log (once, after 600 game frames with frame generation on): it tells
// an alternate-eye mod's plain mode from its reconstructing one, and whether the poses can show the eyes' order.
struct AerEvidence {
    int frames = 0, both_new = 0, one_new = 0;
    bool told = false;
    void Note(int eyes_new) {
        if (told) return;
        ++frames;
        both_new += eyes_new >= 2;
        one_new += eyes_new == 1;
    }
    // true once: `out` holds the line
    bool Line(const AerPhase& p, char* out, size_t n) {
        if (told || frames < 600) return false;
        told = true;
        snprintf(out, n, "what the game sends (600 frames): both eye images new in %d %%, one in %d %%; the eyes' poses %s (phase %+.2f frame, "
                         "turning seen %.4f)",
                 both_new * 100 / frames, one_new * 100 / frames,
                 p.locked >= 0 ? (p.locked == 0 ? "show the left eye rendered first" : "show the right eye rendered first")
                               : p.NoTell() ? "are one head pose for both eyes - they do not tell when each eye was rendered"
                                            : "have not told yet (too little head motion)",
                 (double)p.s, p.den_total);
        return true;
    }
};

// The moment of the last frame shown for this submission: smooth = the older of
// the eyes' newest frames (every eye between or at its real frames), low latency
// = the newer one (the other eye made a little ahead).
inline double AerEnd(const double last[2], bool low_latency) {
    return low_latency ? std::max(last[0], last[1]) : std::min(last[0], last[1]);
}

} // namespace nvr
