// Neural Rendering VR - GPL-3.0-or-later
//
// What the bridges see of the DLSS-NR engine. In 64-bit processes this is the
// in-process D3D12 Engine; in 32-bit processes (DLSS-NR is 64-bit only) it is
// RemoteEngine, which forwards every call to PSVR2Clarity_Engine.exe, a 64-bit
// process that owns the engine. Shared textures and fences are NT handles, so
// they work across processes exactly as they do across devices.
#pragma once
#include <string>
#include <windows.h>
#include <dxgi.h>
#include <cstdint>
#include "../common/settings.hpp"
#include "../common/status.hpp"
#include "../common/vrmath.hpp"

namespace nvr {

enum class PixelFormat : int { Unknown = 0, RGBA8, BGRA8, RGB10A2, RGBA16F, RG11B10F, BGRX8 };

DXGI_FORMAT ToDxgi(PixelFormat f);              // canonical (UNORM / FLOAT) format
PixelFormat FromDxgi(DXGI_FORMAT f, bool* srgb);
PixelFormat FromVk(int vk_format, bool* srgb);
const char* FormatName(PixelFormat f);

struct EyeInput {
    uint64_t key = 0;          // unique per (source, view)
    int eye = 0;               // 0 left, 1 right (2/3: quad-view inner)
    uint32_t eye_w = 0, eye_h = 0;
    PixelFormat format = PixelFormat::Unknown;
    bool encoded = true;       // stored values are perceptual (sRGB / gamma)
    bool full = false;         // process the whole view, no fovea
    bool has_pose = false;
    bool d3d11_route = false;  // consumer is D3D11: share textures created by D3D11 (opened by D3D12)
    Quat orientation;          // eye orientation in a stable space
    FovTan fov;
    bool has_gaze = false;
    bool nr_off = false;       // DLSS 5 is off in this process (hotkey): post-processing only
    float gaze_u = 0.5f, gaze_v = 0.5f;
    // Where the lens' optical axis lands in this image (0..1), when the game
    // renders with a camera of its own (other orientation / field of view
    // than the runtime's eye): the fixed fovea goes there. 16 bytes, so the
    // layout is the same in 32- and 64-bit processes.
    float center_u = 0.5f, center_v = 0.5f;
    // (4.6.3) has_center == kFillCam on an edge fill generate (fg_op 2, fill 1..3): gaze_u, gaze_v, center_u,
    // center_v carry the field of view (left, right, up, down tangents) the newest captured frame is shown
    // with, and `orientation` is its pose too - what fg_op 3 told the engine in a request of its own before
    // (one request less per eye and frame through the engine host).
    uint32_t has_center = 0;
    uint32_t fill = 0;         // generate (fg_op 2) for edge fill: 1 edge stretch, 2 mirror, 3 rim repeat - from the newest capture, any wider fov
    // Frame generation (OpenXR): 0 = DLSS 5 / post-processing as usual;
    // 1 = capture: the whole eye goes into the frame generator's history
    //     (nothing is written back); 2 = generate: the engine writes a frame
    //     made between the last two captures into the image (nothing is read);
    //     3 = the pose the app submitted with captured frame fg_frame (no GPU
    //     work; Plan returns false); 4 = is the GPU done with captured frame
    //     fg_frame (Plan returns that, nothing runs).
    // fg_view = which view (eye) of the scene; fg_t = where between the two
    // frames (0..1, > 1 = beyond the newest); fg_frame = app frame number.
    uint32_t fg_op = 0, fg_view = 0;
    float fg_t = 0.f;
    uint32_t fg_frame = 0;
    // Both eyes in one DLSS 5 run ([nr] stereo_atlas): the bridge marks the left eye 1 and the
    // right eye 2 when both are submitted back to back with nothing waited on in between (one
    // image holding both eyes); it calls FlushPair() after them. 0 = an eye on its own.
    uint32_t pair = 0;
    // The same image as this eye's last one, sent again (4.5.4): an alternate-eye game's other eye
    // copied every frame, or a whole pair sent again while the game is slower than the headset
    // (XRBridge32's host). Its finished result from last time may be given back as it is - when the
    // engine finds the eye's pose, field of view and region exactly as at its last run (never more
    // than 3 times in a row).
    uint32_t repeat = 0;
    // Frame generation's presenter shows the frames, the game's own picture is not needed: on DLSS 5's eye (fg_op 0) not 0 =
    // its result may stay in the engine (EyePlan::skip_out); on a capture that eye's key = the picture is taken from there.
    // So the game's device never waits for DLSS 5, and neither do the frames shown through it meanwhile.
    uint64_t chain = 0;
    uint32_t fg_of = 0;        // generate: the frame wanted is number fg_t * fg_of of fg_of (2x: 1 of 2; 4x: 1..3 of 4); 0 = any moment
    uint32_t reserved = 0;
};

struct EyePlan {
    bool run = false;
    uint32_t x = 0, y = 0, w = 0, h = 0; // region inside the eye viewport
    HANDLE tex_in = nullptr, tex_out = nullptr, fence = nullptr; // NT handles, engine-owned
    uint64_t generation = 0;             // changes whenever the handles change
    uint64_t wait_value = 0;
    uint64_t done_value = 0;
    void* engine_eye = nullptr;
    bool skip_in = false;  // the bridge copies nothing in (frame generation writes the whole image)
    bool skip_out = false; // the bridge waits for the engine but copies nothing back (frame generation capture)
    // (4.6.3) Edge fill's capture between its whole captures: the bridge copies only the region's outer
    // strips in (kRimStrip of the width / height along each side; the rest of the shared image keeps
    // what it held). Asked for with EyeInput::fill bit 32 on a capture (fg_op 1); granted by the engine
    // when the eye's history already holds a whole capture. A bridge that cannot copy strips copies the
    // whole region - correct too.
    bool rim_in = false;
};
constexpr uint32_t kFillCam = 0xF11u;
// The depth of those strips, of the region's width / height (the engine's ingest takes a little less)
constexpr float kRimStrip = 0.04f;
inline uint32_t RimStripPx(uint32_t extent) { return (uint32_t)(extent * kRimStrip) + 8u; }

class EngineApi {
public:
    virtual ~EngineApi() = default;
    virtual void Configure(const Settings& s) = 0;
    // Decide whether/what to process for one eye and reserve fence values.
    virtual bool Plan(const EyeInput& in, EyePlan& out) = 0;
    // After the bridge has submitted Signal(fence, wait_value). Returns false
    // if nothing will be signalled; the bridge must then skip the copy back.
    virtual bool Submit(const EyeInput& in, const EyePlan& plan) = 0;
    virtual void FillStatus(StatusSlot* slot) const = 0;
    // The GPU device of this engine was lost (a hang / reset): AcquireEngine gives a new one
    virtual bool Lost() const { return false; }
    // After a batch with eyes marked `pair`: whatever the engine still holds back goes to the GPU
    virtual void FlushPair() {}
};

// `e`, or the engine that replaces it after its GPU device was lost (none yet: `e`)
EngineApi* RenewEngine(EngineApi* e, LUID luid);

// The engine for the GPU with this LUID (nullptr if it cannot run).
EngineApi* AcquireEngine(LUID luid);
// The engine in a separate PSVR2Clarity_Engine.exe (32-bit games; 64-bit games
// that already run NVIDIA's NGX / Streamline, see [advanced] engine_host).
EngineApi* AcquireRemoteEngine(LUID luid);
// PSVR2Clarity_Engine.exe (64-bit) of this install; empty if not found
std::wstring FindEngineHost();
// LUID of the first NVIDIA adapter (fallback when an API cannot tell us).
bool DefaultAdapterLuid(LUID& out);

} // namespace nvr
