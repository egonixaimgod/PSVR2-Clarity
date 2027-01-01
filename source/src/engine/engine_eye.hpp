// Neural Rendering VR - GPL-3.0-or-later
// The engine's per-eye state (engine.cpp, engine_fg.cpp).
#pragma once
#include "engine.hpp"
#include <algorithm>
#include <cmath>
#include "../common/failed.hpp"

namespace nvr {

// The sharp area's centre in an eye's image (0..1): the lens' axis and the user's offset, or where the eye looks. gaze_u / gaze_v
// keep the followed point between calls (-1: none). Fixations jitter by a fraction of a degree; following that moved the
// region a few pixels every frame, and DLSS 5 resampled its history each time (shimmer). The centre stays put within a small
// dead zone and jumps on a real eye movement, which is fast anyway.
inline void FoveaCentre(const Settings& s, const EyeInput& in, float& gaze_u, float& gaze_v, float& cu, float& cv) {
    cu = cv = 0.5f;
    if (in.has_center) { // the game renders with a camera of its own: where the lens' axis is in it
        cu = in.center_u;
        cv = in.center_v;
    } else if (in.has_pose && FovUsable(in.fov)) { // optical centre of an asymmetric frustum
        cu = -in.fov.left / (in.fov.right - in.fov.left);
        cv = in.fov.up / (in.fov.up - in.fov.down);
    }
    cu += s.offset_x;
    cv += s.offset_y;
    if (s.center == CenterMode::EyeTracking && in.has_gaze) {
        constexpr float kDeadZone = 0.025f; // of the eye's width / height
        if (gaze_u < 0.f || std::fabs(in.gaze_u - gaze_u) > kDeadZone || std::fabs(in.gaze_v - gaze_v) > kDeadZone) {
            gaze_u = in.gaze_u;
            gaze_v = in.gaze_v;
        }
        cu = gaze_u;
        cv = gaze_v;
    } else {
        gaze_u = gaze_v = -1.f; // the next gaze starts fresh
    }
    cu = std::clamp(cu, 0.f, 1.f);
    cv = std::clamp(cv, 0.f, 1.f);
}

// ---------------------------------------------------------------------------
// per-eye state
// ---------------------------------------------------------------------------
struct FeatureKey {
    uint32_t ww = 0, wh = 0, preset = 0, style = 0, flags = 0;
    float intensity = 0, tone = 0, structure = 0, skin = 0;
    bool auto_mask = false, ui = false;
    // Only creation-time inputs: size, preset hint and create flags. Style,
    // intensity, tone, structure, mask and UI correction are evaluate-time
    // parameters (set every frame), so moving a slider never recreates the
    // feature or drops its temporal history.
    bool operator==(const FeatureKey& o) const {
        return ww == o.ww && wh == o.wh && preset == o.preset && flags == o.flags;
    }
};

struct Engine::Eye {
    uint64_t key = 0;
    uint32_t w = 0, h = 0, ww = 0, wh = 0;
    // DLSS 5's textures and features are made for cw x ch (the NR resolution
    // you set); ww x wh is what runs this frame (lower while automatic
    // performance lowers it) - changing it rebuilds nothing (RenoDX's
    // "capacity" / "active")
    uint32_t cw = 0, ch = 0;
    PixelFormat fmt = PixelFormat::Unknown;
    ID3D12Resource *in = nullptr, *out = nullptr, *color = nullptr, *motion = nullptr, *depth = nullptr,
                   *nrout = nullptr;
    HANDLE hin = nullptr, hout = nullptr, hfence = nullptr;
    bool d3d11_route = false;            // in/out were created by D3D11 (opened here)
    IUnknown *in11 = nullptr, *out11 = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t value = 0;
    uint64_t generation = 0;
    int desc_base = -1;

    // one DLSS-NR feature per model pass, each with its own temporal history,
    // plus one (slot kPeriph) for the low-resolution pass outside the fovea
    static constexpr int kMaxPasses = 3;
    static constexpr int kPeriph = 3;
    static constexpr int kSlots = 4;
    ngx::Params params[kSlots];
    ngx::Handle* feature[kSlots] = {};
    FeatureKey fkey[kSlots];
    Failed feature_failed[kSlots];
    std::shared_ptr<Engine::NrJob> job[kSlots]; // a model being made for this slot (on a thread of its own)
    bool need_reset[kSlots] = {true, true, true, true};
    // outer pass (whole eye at low resolution, under the fovea)
    uint32_t pw = 0, ph = 0;
    ID3D12Resource *pcolor = nullptr, *pmotion = nullptr, *pdepth = nullptr, *pnrout = nullptr;
    bool periph = false;                 // this frame: run the outer pass
    bool native = false;                 // this frame: NR at exactly the region's pixels (1:1, no resampling)
    ID3D12Resource* pass_out[2] = {};    // ping-pong intermediates between passes (RGBA16F, working size)
    // Formats the GPU cannot write from compute (often B8G8R8A8): the shaders
    // write `stage` (RGBA16F) and a pixel-shader pass stores it into `out`.
    bool rt_out = false;
    ID3D12Resource* stage = nullptr;
    ID3D12Resource* mid = nullptr;       // composite result before post-processing (region size)
    ID3D12Resource *dh1 = nullptr, *dh2 = nullptr, *dq = nullptr; // Dehaze: blurred luma at 1/2, 1/2, 1/4
    // post effects (engine_fx.cpp): fx = ping-pong partner of mid; SMAA edges / weights;
    // Light Bloom's downsample (bd) and upsample (bu) chains
    static constexpr int kBloomLevels = 5;
    ID3D12Resource *fx = nullptr, *sm_edges = nullptr, *sm_blend = nullptr;
    ID3D12Resource *bd[kBloomLevels] = {}, *bu[kBloomLevels - 1] = {};
    uint32_t bw[kBloomLevels] = {}, bh[kBloomLevels] = {};
    uint32_t fx_bits = 0, fx_w = 0, fx_h = 0;
    uint64_t fx_gen = 0;                 // eye generation the effect descriptors were written for
    // scene turn (engine_fg.cpp): small luma of the last two DLSS 5 frames, candidate costs,
    // the coarse / final turn, a readback of it (the CPU's view, a frame or two late)
    ID3D12Resource *st_lum[2] = {}, *st_cost = nullptr, *st_res[2] = {}, *st_rb = nullptr;
    float* st_rb_map = nullptr;
    uint32_t st_w = 0, st_h = 0;
    int st_cur = 0;
    bool st_have_prev = false;
    float st_seen = 0;                   // the last turn the CPU saw (radians)
    // (4.6.3) ...its yaw and pitch (current -> previous frame, as SmTurn takes them) and how many game frames
    // that turn spanned (DLSS 5's last two runs): on the frames in between, DLSS 5's last change is moved by
    // the scene's own turn too
    float st_ab[2] = {0, 0};
    int st_gap = 1;
    bool post = false;                   // resources were built for post-processing
    bool nr_enabled = true;              // this frame: DLSS-NR available (else post-processing only)
    float nr_rect[4] = {};               // NR rectangle inside the region, pixels

    // frame being processed (filled by Plan)
    bool foveated = false;
    float mask[4] = {0.5f, 0.5f, 0.5f, 0.5f};
    float rect[4] = {};
    // history for motion vectors
    bool has_prev = false;
    Quat prev_q;
    FovTan prev_fov;
    float prev_rect[4] = {};
    // eye-tracked fovea centre in use (0..1); -1 = none yet
    float gaze_cu = -1.f, gaze_cv = -1.f;
    bool gaze_logged = false; // (4.6.9)
    uint32_t prev_eye_w = 0, prev_eye_h = 0;
    ULONGLONG last_used = 0;
    ULONGLONG nr_used = 0; // DLSS 5 or DLSS was last switched on for it
    // (4.6.6) which view of the game this eye is (0 left, 1 right; -1 not known) and when it was first used: a newer
    // eye of the same view in use since this one's last use means this one was replaced (a live resolution change)
    int view = -1;
    ULONGLONG sized_at = 0; // its textures were last made at (another size, or new)
    ULONGLONG made_at = 0;
    uint32_t src_w = 0, src_h = 0; // the game's eye image size it was made for
    // Detail-keeping NR / DLSS 5 every 2nd or 3rd frame: nrout (and pnrout)
    // hold DLSS 5's change of the last run, made for this pose and rectangle
    bool have_resid = false, have_outer_resid = false;
    int resid_age = 0;                   // frames since that run
    bool staggered = false;              // (4.6.0) the right eye's runs offset by a frame from the left eye's
    Quat resid_q;
    FovTan resid_fov;
    float resid_rect[4] = {};
    uint32_t resid_eye_w = 0, resid_eye_h = 0;
    // (4.6.5) "DLSS 5 runs 1 in 2 / 1 in 3", steady (made when first needed): DLSS 5's input and its change at
    // the run before, the fade from that
    // run to the newest (half resolution), and DLSS 5's look as a rule (shaders.hpp ResidModel, a quarter)
    // and how much of the picture has moved on since the run, on a frame in between (ReuseMask, a quarter)
    ID3D12Resource *color_prev = nullptr, *nrout_prev = nullptr, *nrdelta = nullptr, *nrmodel = nullptr, *nrmask = nullptr;
    bool stab_failed = false;            // no memory for them: as before 4.6.5
    // DLSS Super Resolution (DLAA) on nrout: its input copy, feature and parameters
    ID3D12Resource* sr_in = nullptr;
    ngx::Handle* sr = nullptr;
    ngx::Params sr_p;
    ngx::Handle* osr = nullptr;          // ...and outside the fovea, without DLSS 5
    ngx::Params osr_p;
    uint32_t osr_w = 0, osr_h = 0;
    int osr_preset = -1;
    Failed osr_failed;
    uint32_t sr_w = 0, sr_h = 0;
    int sr_preset = -1;
    Failed sr_failed;
    bool sr_reset = true;
    uint32_t sr_ow = 0, sr_oh = 0;       // its output size (Quality: the region's)
    ID3D12Resource* sr_src_made = nullptr; // sr_in its shader view was made for
    // DLSS Quality: DLSS 5 runs on these (lcw x lch made for, lw x lh this frame); DLSS SR / RR scales lo_out up
    // into nrout, and everything after that is as at 100 % (0: not in use)
    uint32_t lcw = 0, lch = 0, lw = 0, lh = 0;
    ID3D12Resource *lo_color = nullptr, *lo_motion = nullptr, *lo_depth = nullptr, *lo_out = nullptr;
    bool lo() const { return lcw != 0; }
    // RTX Video Super Resolution: its input (vw x vh) and output (vk / kVsUnit times that: the NR rectangle, or a few pixels
    // more), and the picture with its result in it - read in `in`'s place by everything after it
    uint32_t vw = 0, vh = 0, vk = 0;
    ID3D12Resource *vs_in = nullptr, *vs_out = nullptr, *vs_tile = nullptr, *src2 = nullptr;
    // From about 2700 pixels on the network cuts the picture up by itself, and puts the pieces together on whole pixels:
    // up to 3/4 of a pixel beside their place (measured). So it gets pieces of its own here, 32 pixels over each other,
    // and a scale of k / kVsUnit: each one lands exactly
    static constexpr uint32_t kVsUnit = 16; // vk: the enlargement in sixteenths
    struct VsTile { uint32_t n, core, size; };
    static VsTile Tiles(uint32_t v) {
        const uint32_t n = std::max(1u, (v + 2559) / 2560);
        const uint32_t core = n == 1 ? v : ((v + n - 1) / n + 31) & ~31u;
        return {n, core, n == 1 ? v : std::min(v, core + 64)};
    }
    ID3D12Resource* pic() const { return src2 ? src2 : in; }
    DXGI_FORMAT pic_fmt() const { return src2 ? src2->GetDesc().Format : ToDxgi(fmt); }
    uint32_t ncw() const { return lcw ? lcw : cw; } // DLSS 5's own size
    uint32_t nch() const { return lch ? lch : ch; }
    // DLSS Ray Reconstruction: its feature and the guides made for it
    ngx::Handle* rr = nullptr;
    ngx::Params rr_p;
    uint32_t rr_w = 0, rr_h = 0, rr_ow = 0, rr_oh = 0;
    int rr_preset = -1;
    Failed rr_failed;
    bool rr_reset = true, rr_const = false;
    ID3D12Resource *rr_color = nullptr, *rr_alb = nullptr, *rr_nrm = nullptr, *rr_spec = nullptr;
    bool stab_delta = false;             // nrdelta holds the fade for the newest run
    uint32_t resid_act[2] = {};          // DLSS 5's resolution at that run (automatic performance moves it)
    // its last finished result, for an image sent again (EyeInput::repeat): out still holds it
    bool last_ok = false;
    uint64_t last_gen = 0;
    uint32_t last_x = 0, last_y = 0, last_w = 0, last_h = 0;
    Quat last_q;
    FovTan last_fov;
    int repeats = 0;
    int64_t chain_frame = -1; // out holds this game frame's finished picture for frame generation (EyeInput::chain)
};


} // namespace nvr
