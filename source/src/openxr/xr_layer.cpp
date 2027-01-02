// Neural Rendering VR - GPL-3.0-or-later
//
// OpenXR implicit API layer: XR_APILAYER_PSVR2CLARITY_dlss5
//
// Works with every OpenXR runtime (SteamVR, Oculus/Meta, Pimax, Varjo, WMR,
// Virtual Desktop, ALVR...) and with D3D11, D3D12 and Vulkan apps. Only the
// images handed to the VR runtime are touched; the desktop is never affected.
//
// Frame flow: xrReleaseSwapchainImage is where the app hands an image back,
// with its rendering already queued. PSVR2 Clarity enqueues its own work on the
// same device/queue before passing the call down, so the runtime (which
// synchronises on release) sees the processed image. Which part of which
// swapchain belongs to which eye is learned from the projection layers of the
// previous xrEndFrame.
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_VULKAN
#define XR_USE_GRAPHICS_API_OPENGL
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <condition_variable>
#include <atomic>
#include <string>
#include <vector>
#include <thread>
#include <memory>

#include "../common/pvr_gaze.hpp"
#include "../bridge/bridge.hpp"
#include "../common/log.hpp"
#include "../common/runtime_state.hpp"
#include "../common/edition.hpp"
#include "../common/version.hpp"
#include "../common/ofxr_compat.hpp"
#include "../common/vrmath.hpp"
#include "../common/fg_pacer.hpp"
#include "../common/fps_meter.hpp"
#include "../common/fg_mods.hpp"
#include "../common/fill_adapt.hpp"
#include "../common/fill_size.hpp"
#include "../common/fg_aer.hpp"
#include "../common/eye_size.hpp"
#include "../bridge/game_vrs.hpp"
#include "../common/leftover.hpp"
#ifdef _WIN64
#include "../engine/engine.hpp"
#endif

using namespace nvr;

#define LAYER_NAME "XR_APILAYER_" APP_ID_UPPER "_dlss5"

namespace nvr { bool g_ofxr_skipped = false; } // OFXR-Bridge refused the instance and was taken out of the chain
// Camera (VR panel): the app's world-fixed reference spaces (LOCAL, STAGE, LOCAL_FLOOR...)
// whose poses are moved by the camera offset
static std::mutex g_cam_mx;
static std::set<XrSpace> g_cam_spaces;
static std::set<XrSpace> g_view_spaces; // the head (VIEW reference spaces)
// When the game last located its eyes in a world space (xrLocateViews): it renders
// from those - the Camera then moves the eyes only, not the head pose its game logic
// reads (games and mods that follow the head with the player's body, or hold it inside
// a range, otherwise pull a moved camera back after a few steps).
static std::atomic<ULONGLONG> g_cam_views_world{0};
namespace {

enum class Gfx { None, D3D11, D3D12, Vulkan, OpenGL };

struct Next {
    PFN_xrGetInstanceProcAddr GetInstanceProcAddr = nullptr;
    PFN_xrDestroyInstance DestroyInstance = nullptr;
    PFN_xrGetInstanceProperties GetInstanceProperties = nullptr;
    PFN_xrGetSystemProperties GetSystemProperties = nullptr;
    PFN_xrCreateSession CreateSession = nullptr;
    PFN_xrDestroySession DestroySession = nullptr;
    PFN_xrCreateSwapchain CreateSwapchain = nullptr;
    PFN_xrDestroySwapchain DestroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages EnumerateSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage AcquireSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage ReleaseSwapchainImage = nullptr;
    PFN_xrWaitFrame WaitFrame = nullptr;
    PFN_xrBeginFrame BeginFrame = nullptr;
    PFN_xrEndFrame EndFrame = nullptr;
    PFN_xrEndSession EndSession = nullptr;
    PFN_xrLocateViews LocateViews = nullptr;
    PFN_xrSuggestInteractionProfileBindings SuggestInteractionProfileBindings = nullptr;
    PFN_xrAttachSessionActionSets AttachSessionActionSets = nullptr;
    PFN_xrSyncActions SyncActions = nullptr;
    PFN_xrStringToPath StringToPath = nullptr;
    PFN_xrCreateActionSet CreateActionSet = nullptr;
    PFN_xrCreateAction CreateAction = nullptr;
    PFN_xrCreateActionSpace CreateActionSpace = nullptr;
    PFN_xrCreateReferenceSpace CreateReferenceSpace = nullptr;
    PFN_xrLocateSpace LocateSpace = nullptr;
    PFN_xrEnumerateViewConfigurationViews EnumerateViewConfigurationViews = nullptr;
    PFN_xrGetActionStatePose GetActionStatePose = nullptr;
    PFN_xrCreateEyeTrackerFB CreateEyeTrackerFB = nullptr;   // (4.6.9) XR_FB_eye_tracking_social (Quest Pro over Link)
    PFN_xrDestroyEyeTrackerFB DestroyEyeTrackerFB = nullptr;
    PFN_xrGetEyeGazesFB GetEyeGazesFB = nullptr;
    PFN_xrDestroySpace DestroySpace = nullptr;
    PFN_xrDestroyActionSet DestroyActionSet = nullptr;
    PFN_xrGetVulkanDeviceExtensionsKHR GetVulkanDeviceExtensionsKHR = nullptr;
    PFN_xrCreateVulkanDeviceKHR CreateVulkanDeviceKHR = nullptr;
    PFN_xrWaitSwapchainImage WaitSwapchainImage = nullptr;
    PFN_xrEnumerateDisplayRefreshRatesFB EnumerateDisplayRefreshRatesFB = nullptr;
    PFN_xrRequestDisplayRefreshRateFB RequestDisplayRefreshRateFB = nullptr;
    PFN_xrGetDisplayRefreshRateFB GetDisplayRefreshRateFB = nullptr;
};

// A game frame kept for the presenter: its xrEndFrame's layers, copied (the game's
// structures are gone once its xrEndFrame returns)
// Layer-level extension structures that are plain data and must stay with a layer we copy or
// rebuild (presenter frames, edge fill): XR_KHR_composition_layer_color_scale_bias - games and
// mods fade the picture in and out with it (a fade, a pause dim, a teleport blink); before,
// frame generation's presenter and edge fill dropped it, so the made / filled frames flashed at
// full brightness in the middle of a fade (as CheekyFoveatedDLSS 0.7.0 found for its presenter)
// - and the FB layer settings / alpha blend. Others are left out (unknown size).
size_t LayerExtSize(XrStructureType t) {
    switch (t) {
    case XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR: return sizeof(XrCompositionLayerColorScaleBiasKHR);
    case XR_TYPE_COMPOSITION_LAYER_ALPHA_BLEND_FB: return sizeof(XrCompositionLayerAlphaBlendFB);
    case XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB: return sizeof(XrCompositionLayerSettingsFB);
    default: return 0;
    }
}
const void* CopyLayerChain(const void* next, std::vector<std::vector<uint8_t>>& store) {
    const void* head = nullptr;
    XrBaseOutStructure* tail = nullptr;
    int guard = 0;
    for (auto* e = (const XrBaseInStructure*)next; e && guard < 16; e = e->next, ++guard) {
        const size_t sz = LayerExtSize(e->type);
        if (!sz) continue;
        bool dup = false; // (one of each type)
        for (auto* c = (const XrBaseInStructure*)head; c; c = c->next) dup |= c->type == e->type;
        if (dup) continue;
        store.emplace_back((const uint8_t*)e, (const uint8_t*)e + sz);
        auto* c = (XrBaseOutStructure*)store.back().data();
        c->next = nullptr;
        if (tail) tail->next = c; else head = c;
        tail = c;
    }
    return head;
}

void GuardFailed(const char* fn, const char* what); // (see the entry points)
// The game's call has reached the runtime (and what it answered): an error inside PSVR2 Clarity after
// that must not call the runtime a second time - a second xrCreateSession fails (the game would
// start flat), a second acquire / end frame / attach breaks the game. Set at each entry point's
// own forwarding (Fwd), reset when the game's call comes in.
thread_local bool t_fwd = false;
thread_local XrResult t_fwd_r = XR_SUCCESS;
inline XrResult Fwd(XrResult r) { t_fwd = true; t_fwd_r = r; return r; }
// Game threads: g.work, however long our own work under it takes - every frame gets what is set in the window. Only a
// deadlock (ten seconds: a runtime that waits for this very thread) lets one frame go on without it.
bool WorkFor(std::unique_lock<std::timed_mutex>& l, const char* where) {
    if (l.try_lock_for(std::chrono::seconds(10))) return true;
    NVR_LOG_ONCE("openxr: %s waited 10 s for frame generation's presenter - this frame goes on without " APP_NAME "'s work", where);
    return false;
}
constexpr XrDuration kImageWait = 10000000000; // (10 s: a slow card's image is waited for, however slow)
thread_local bool t_presenter = false;
thread_local double t_runtime_ms = 0; // (the runtime's own xrEndFrame time within this call)
// Tests (NVR_TEST_THROW=<entry point>): an error inside PSVR2 Clarity right after the
// runtime's answer - the entry point's guard must hand the game that answer, not call again
void TestThrow(const char* where) {
    static const std::string want = [] {
        char b[64] = {};
        return GetEnvironmentVariableA("NVR_TEST_THROW", b, sizeof b) ? std::string(b) : std::string();
    }();
    if (!want.empty() && want == where) throw std::runtime_error(std::string("test error after the runtime's ") + where);
}

// tests (NVR_TRACE_CALLS): every entry point's enter / leave in the log, with the thread
struct CallTrace {
    const char* fn;
    bool on;
    explicit CallTrace(const char* f) : fn(f), on(Enabled()) { if (on) Log("trace: > %s [%lu]", fn, GetCurrentThreadId()); }
    ~CallTrace() { if (on) Log("trace: < %s [%lu]", fn, GetCurrentThreadId()); }
    static bool Enabled() {
        static const bool e = GetEnvironmentVariableW(L"NVR_TRACE_CALLS", nullptr, 0) > 0;
        return e;
    }
};

struct FgFrameRec {
    XrFrameEndInfo fe{XR_TYPE_FRAME_END_INFO};
    std::vector<std::vector<uint8_t>> blobs;                       // the layers' own structures
    std::vector<std::vector<uint8_t>> ext;                         // their colour scale / bias (CopyLayerChain)
    std::vector<std::vector<XrCompositionLayerProjectionView>> views;
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    int scene = -1;              // the scene's index in `layers` (-1: none - shown as it is)
    int64_t frame[2] = {-1, -1}; // each eye's captured frame (the engine's history)
    float k = 1.f;               // 3D Strength's eye distance factor at the time
    XrTime t = 0;                // when the game began it (variable frame generation's timeline)
    std::atomic<bool> ready{false}; // the GPU is done with its captured images
    int64_t asked = 0;           // (the presenter: first asked then; `seen`: it counts it as finished)
    bool seen = false;
};
// Frame generation's presenter (OpenXR, D3D11 / D3D12): a thread of ours owns the
// runtime's frame loop and gives the headset a frame every refresh - made between the
// game's last two frames, or the game's own (copied from the generator's history, so a
// newer image the game released meanwhile cannot take its place) - while the game runs
// at its own pace on frames of its own (its xrWaitFrame / xrBeginFrame / xrEndFrame are
// answered by us). In the game's own loop (the older way) every game frame had to be
// drawn within one headset frame before the made one could be shown: frame generation
// halved the frame rate instead of raising it. (OFXR-Bridge's continuous presenter
// showed the way.)
struct FgPresenter {
    std::thread th;
    bool running = false;
    std::atomic<bool> stop{false};
    std::atomic<bool> exited{false};  // (4.7.5) its thread is out of its loop
    bool abandoned = false;           // (4.7.5) it did not come out in time: left alone (its session is never freed)
    std::mutex mx;
    std::condition_variable cv;
    bool have_fs = false;
    XrFrameState fs{XR_TYPE_FRAME_STATE}; // the runtime's latest frame (the presenter's wait)
    XrResult fail = XR_SUCCESS;
    std::deque<std::shared_ptr<FgFrameRec>> queue;
    uint64_t pushed = 0, popped = 0, consumed = 0; // game frames: handed over / taken / their made frames done
    XrTime last_virtual = 0;
    bool game_frame_open = false; // the game is inside a frame of its own (between its wait and end)
    // the game's own frame begun while the presenter ran and not ended yet; and one such frame left
    // open when the presenter stopped (an Unreal / UEVR loop waits for frame N+1 before it ends
    // frame N): its xrEndFrame is ours to finish - the runtime never began it
    bool game_begun = false;
    bool orphan_end = false;
    int m = 2;
    uint64_t made = 0, real = 0, held = 0;
    bool logged = false;
    int failures = 0;       // stopped by an error of its own (not a lost session): twice and it stays off
    bool disabled = false;  // for this session: the game's own frames (with frame generation in its loop)
    // how far the game may run ahead (automatic): 1 = it starts its next frame only when the
    // presenter has taken the last one (its head pose is the newest it can be when shown); 2 = one
    // frame may wait (more room for an uneven game) - only after the presenter ran out of game frames
    int depth = 1;
    std::deque<ULONGLONG> late; // (repeated frames in the last 2 s)
    // Variable frame generation (Adaptive): the game runs at its own full rate, each headset frame
    // is made for the moment it is shown. Timeline: display times, the runtime's frame waits as
    // the clock (X(now) = fs.predictedDisplayTime + time since that wait returned).
    bool variable = false;
    int64_t fs_qpc = 0;          // (100 ns) when the presenter's last wait returned
    XrTime open_t = 0;           // the game's frame now open: when it began
    double gap_ns = 0, gap_hi = 0; // the game's frame interval: average, and its recent highs
    double lag_hi = 0;           // from a game frame's start to the headset frame it is first in hand for (recent highs)
    double need_hi = 0;          // from a game frame's start until the one after it is in hand (recent highs)
    double gaps[16] = {}, lags[16] = {}, needs[16] = {}; // the last ones ("recent highs": the second largest - one hitch does not count)
    int gap_n = 0, lag_n = 0, need_n = 0;
    double delay = 0;            // how far behind the headset the shown moment is (moved gently towards VariableDelay)
    std::shared_ptr<FgFrameRec> newest; // the frame handed over last
    double made_late = 0;        // headset frames from asking for a made frame until the GPU has it, past the first (smoothed)
    double mades[16] = {}, made_hi = 0; // (the same, unsmoothed: the last ones and their recent high)
    int made_n = 0;
    int made_ago = -1;           // headset frames since the last one was asked for (-1: it is there)
    double gpu_bound = 0;        // how many of the game's last frames had to wait for the GPU (0 .. 1)
    XrTime last_open = 0;        // when the game's last frame began
    double hold = 0;             // ns the game's next frame is held back at its start: what it would only wait at its end
    INT gpu_priority = 0;        // the game's D3D11 device before the presenter raised it
    bool gpu_raised = false;
    int capture_waiting = 0;     // the game wants its newest image in the generator's history
    ULONGLONG depth_until = 0, depth_back_ms = 20000, depth_tried_at = 0, started_at = 0;
};

// Frame generation state of a session (see the frame generation section).
struct FgOut {
    XrSwapchain sc = XR_NULL_HANDLE;
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    std::vector<uint64_t> images;
    bool failed = false;
    ULONGLONG used_at = 0; // (4.6.5) an image of it was last written then (FgSweepOuts)
};
// (4.7.3) The presenter's own copies of the game's other layers (UI quads, a mod's dummy projection layer): the
// presenter shows the game's frames from its own thread while the game already draws the next ones - with these it
// hands the runtime only swapchains of PSVR2 Clarity's own, never one the game is writing to at that moment (what
// OFXR-Bridge's private swapchains do; UEVR keeps its swapchain images acquired for most of the frame).
struct FgMirrorKey {
    XrSwapchain sc; int32_t x, y, w, h; uint32_t slice;
    bool operator<(const FgMirrorKey& o) const { return std::tie(sc, x, y, w, h, slice) < std::tie(o.sc, o.x, o.y, o.w, o.h, o.slice); }
};
struct FgMirror { FgOut out; int64_t seen = -1; bool ok = false; };
// a Direct3D 12 copy on the game's queue (four lists in turn: one is used again once the GPU is done with it)
struct FgCopier12 {
    ID3D12Device* dev = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t value = 0;
    struct Slot { ID3D12CommandAllocator* alloc = nullptr; ID3D12GraphicsCommandList* list = nullptr; uint64_t at = 0; } slot[4];
    bool failed = false;
};
// (4.6.3) Frame generation in the game's loop, "a frame ahead" (see FgEndFrame): what one game frame leaves for
// the next one to show - its in-between frames and itself, in swapchains of their own
struct FgAhead {
    FgOut made[3][2], real[2];
    XrCompositionLayerProjectionView views[4][2]{}; // [made 0..n-1, then the game frame itself]
    int n = 0;          // made frames held (the multiplier - 1)
    int64_t frame = -1; // the game frame they belong to
    bool ok = false;
    bool aer = false;   // made in AER mode (every one of them with both eyes at one moment)
    bool logged_aer = false;
    bool off = false;   // the runtime gave no swapchains for it: the direct way this session
    bool logged = false;
};
struct FgState {
    FgAhead ahead;
    std::mutex mx;
    std::condition_variable cv;
    bool inner_busy = false;        // xrEndFrame is submitting generated frames
    bool app_wait_active = false;   // the app is inside xrWaitFrame (another thread)
    bool own_wait_active = false;   // the layer is inside xrWaitFrame for the app's xrBeginFrame
    bool waited_unbegun = false;    // a runtime frame was waited for and not begun yet
    XrFrameState waited_fs{XR_TYPE_FRAME_STATE}; // its real times
    int waited_m = 1;               // the multiplier promised to the app with it
    XrTime begun_time = 0;          // real display time of the frame the app has begun
    bool begun_render = true;
    int begun_m = 1;
    XrDuration period = 0;          // the headset's own frame period (its refresh rate; see HeadsetPeriod)
    XrDuration raw_period = 0;      // the period the runtime reported last (doubles while its own smoothing runs)
    float refresh_hz = 0;           // XR_FB_display_refresh_rate's answer (0: none)
    ULONGLONG refresh_asked = 0;
    FgOut out[2];
    // the scene as last submitted (frame A of the next pair)
    bool have_prev = false;
    XrPosef prev_pose[2]{};
    XrFovf prev_fov[2]{};
    int64_t captured_frame[2] = {-1, -1};
    // alternate-eye rendering (Luke Ross' R.E.A.L. VR AER, some UEVR / REFramework
    // settings): one eye is new per frame - frame generation stands aside then
    int aer_hits = 0;
    bool aer = false;
    ULONGLONG aer_seen = 0;          // the last time it rendered one eye per frame (the presenter waits 5 s after)
    // the views' poses of the last frame: a mod that copies both eyes into one swapchain
    // every frame still sends the stale eye with that eye's old pose
    XrPosef aer_pose[2]{};
    bool aer_pose_ok = false;
    int aer_stale_last = -1;
    bool aer_copied = false; // the stale eye comes as a copy (both images released every frame)
    // Each eye's own last two captures (game frame number, pose): a made frame is made per
    // eye between that eye's two, at the same moment for both eyes. Both eyes new every
    // frame: one frame apart, as always; alternate-eye rendering: two apart, one frame out
    // of step - and the made frames bring both eyes to the same moment.
    int64_t cap_frame[2][2] = {{-1, -1}, {-1, -1}}; // [view][0 newest, 1 the one before]
    XrPosef cap_pose[2][2]{};
    AerPhase phase; // AER mode (per game): which eye of a pair is the older one
    int logged_older = -2;
    AerEvidence evidence;
    bool aer_auto = false; // (4.6.3) AER mode on by itself: the eyes seen half a frame apart in the poses
    // multiplier (fg_pacer.hpp)
    FgPacer pacer;
    FgPresenter pres;
    int64_t wait_return_qpc = 0, last_end_qpc = 0;
    // status
    uint64_t generated = 0, submitted = 0;
    // (4.7.1) a summary every 30 s in the game's loop: what frame generation gives the headset (your FF7 / UEVR log had
    // none - whether it delivered could not be told)
    int64_t stat_qpc = 0;
    uint64_t stat_gen = 0, stat_sub = 0, stat_game = 0;
    ULONGLONG fps_t0 = 0;
    uint64_t fps_n0 = 0;
    float out_fps = 0;
    bool logged_on = false, logged_aside = false, logged_skip = false;
    bool refresh_done = false;
};

// Edge fill: a background projection layer under the game's, wider than it, made from the
// game's newest frame (edge stretch / mirror / rim repeat) - where the runtime turns an older
// frame with the head (low fps), its black edges show this instead.
struct FillState {
    FgOut out[2];
    // the last fill layer's views (the game frame it was made for): generated frames show it
    // as it is - it is world-locked by its pose, the runtime places it
    XrCompositionLayerProjectionView last[2]{};
    bool have_last = false;
    int64_t captured[2] = {-1, -1}; // the app frame each view's fill history holds
    int64_t whole[2] = {-1, -1};    // ...and the frame of its last whole capture (the rim only in between, 4.6.3)
    bool logged = false;
    // (4.6.0) not needed this session for now: the VR mod fills the edge itself (a projection layer wider than
    // its scene) - only one edge fill at a time, the mod's
    int skip_votes = 0;          // + a frame that says so, - one that does not (hysteresis)
    bool skip = false;
    int skip_why = 0;            // 1 the mod's own fill
};

struct Session {
    FgState fg;
    FillState fill;
    std::map<FgMirrorKey, FgMirror> mirrors; // (4.7.3, under g.work)
    FgCopier12 copier12;
    bool mirror_logged = false;
    int no_projection_frames = 0; // frames in a row without a projection layer (flat / menu mode)
    ULONGLONG pose_switched_at = 0; // when the eye-pose way last changed (CheckPoses)
    XrSession handle = XR_NULL_HANDLE;
    Gfx gfx = Gfx::None;
    ID3D11Device* d3d11 = nullptr;
    ID3D12CommandQueue* d3d12 = nullptr;
    VkEye vk;                         // device/queue part
    XrViewConfigurationType view_config = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    XrTime display_time = 0;
    // views located by the app this frame
    std::vector<XrView> views;
    bool views_valid = false;
    // Eye poses per frame: which located views belong to the image being
    // released. Games that run their game thread a frame ahead (Unreal,
    // NieR / Alan Wake VR, XRBridge32 games) locate frame N+1's views before
    // they release frame N's image; motion vectors from those are one frame
    // off, now and then - the image "drags" against head motion.
    struct Located { XrTime time = 0; uint64_t seq = 0; bool valid = false; std::vector<XrView> views; };
    Located located[8];
    uint64_t located_seq = 0;
    std::deque<XrTime> waited;   // xrWaitFrame display times not yet begun
    XrTime begun_time = 0;       // display time of the frame being rendered (its xrBeginFrame)
    // checked against what the app submits in xrEndFrame: the way that picked
    // the submitted pose more often is used (0 = the begun frame's, 1..3 = the
    // newest located views minus 0..2)
    int pose_way = 0;
    uint64_t picked_seq[4] = {}; // what each way picked for this frame (0 = nothing)
    bool picked = false;
    float pose_score[4] = {};
    int pose_frames = 0, pose_none = 0;
    uint64_t used_seq = 0;            // the located views this frame's images were processed with
    // The camera each eye was really rendered with, learned from xrEndFrame.
    // Many VR mods do not render with the runtime's eye: NieR:Automata VR
    // turns each eye's camera to the middle of what it sees (symmetric
    // frustum), fholger's mods (Alan Wake VR, ...) and OpenComposite games
    // submit cameras of their own (parallel projection on canted displays,
    // their own pose timing). DLSS 5's motion vectors and the fixed fovea
    // used the runtime's eye instead: motion wrong by the difference, and the
    // fovea off the lens' centre - its edge in the middle of the view.
    struct Rendered {
        bool valid = false;
        Quat off;                     // located eye -> rendered camera (smoothed)
        XrFovf fov{};
        ULONGLONG at = 0;
        int own = 0;                  // frames in a row rendered with a camera of its own
        bool logged = false;
    };
    Rendered rendered[4];
    float boost = 1.f;                // 3D Strength factor given to the app's last xrLocateViews
    // gaze
    bool gaze_supported = false;
    XrActionSet gaze_set = XR_NULL_HANDLE;
    XrAction gaze_action = XR_NULL_HANDLE;
    XrSpace gaze_space = XR_NULL_HANDLE;
    XrSpace view_space = XR_NULL_HANDLE;
    bool attached = false;
    bool gaze_valid = false;
    XrTime gaze_time = 0;
    ULONGLONG gaze_last_ok = 0;
    XrEyeTrackerFB fb_eye = XR_NULL_HANDLE; // (4.6.9) Meta's social eye tracker (Quest Pro over Link)
    bool fb_eye_tried = false;
    int gaze_src = -1;                      // (4.6.9) where the gaze came from last: 0 runtime (EXT), 1 Meta (FB), 2 shared feed
    float gaze_uv[4][2] = {};
    bool gaze_eye_ok[4] = {};
};

struct Use {
    uint32_t view = 0;
    XrRect2Di rect{};
    uint32_t array_index = 0;
    uint32_t view_count = 2;
    bool quad = false; // virtual screen (quad layer): no head-motion vectors
};

struct Swapchain {
    XrSwapchain handle = XR_NULL_HANDLE;
    Session* session = nullptr;
    XrSwapchainCreateInfo info{};
    std::vector<uint64_t> images; // texture pointers or VkImage handles
    std::deque<uint32_t> acquired;
    // released by the game, passed on to the runtime at its xrEndFrame (image index, frame number):
    // then the pose the game submits with the image is known - DLSS 5's motion comes from exactly
    // the camera the image was rendered with (see FlushHeld)
    std::deque<std::pair<uint32_t, int64_t>> held;
    std::vector<Use> uses;
    bool color = false;
    int64_t release_no = 0;       // (4.7.3) counts its releases (the presenter's copies: copied again when it changed)
    int64_t last_release = -1000; // frame number (EndFrame count) of the last release
    int last_image = -1;          // the image index of that release (frames made ahead copy the game's frame from it)
    int64_t uses_frame = -1000;   // frame number of the last frame that showed it (its eye layout)
};

struct Layer {
    std::timed_mutex work; // GPU submit of a release (see EyeBatch); taken before mutex. (4.7.5: timed - game threads wait for it a bounded time)
    std::mutex mutex; // the layer's state
    bool passthrough = false; // another copy of this layer sits below: that one does the work
    bool own_calls_ok = true; // the core functions our own calls need are there (frame generation's swapchains, poses)
    XrInstance instance = XR_NULL_HANDLE;
    Next next;
    bool gaze_ext = false;
    bool fb_eye_ext = false; // (4.6.9) XR_FB_eye_tracking_social enabled (ours or the app's)
    std::string runtime_name;
    std::map<XrSession, Session*> sessions;
    std::map<XrSwapchain, Swapchain*> swapchains;
    XrPath gaze_profile = XR_NULL_PATH;
    XrPath gaze_binding = XR_NULL_PATH;
    bool gaze_paths_done = false;
    std::vector<XrActionSuggestedBinding> app_gaze_bindings; // the app's own eye-gaze suggestions
    int64_t frame_no = 0; // xrEndFrame count
};

Layer g;

const char* GfxName(Gfx x) {
    switch (x) {
    case Gfx::D3D11: return "D3D11";
    case Gfx::D3D12: return "D3D12";
    case Gfx::Vulkan: return "Vulkan";
    case Gfx::OpenGL: return "OpenGL";
    default: return "unsupported";
    }
}

Session* FindSession(XrSession s) {
    auto it = g.sessions.find(s);
    return it == g.sessions.end() ? nullptr : it->second;
}

template <class T>
const T* FindInChain(const void* next, XrStructureType type) {
    for (auto* b = reinterpret_cast<const XrBaseInStructure*>(next); b; b = b->next)
        if (b->type == type) return reinterpret_cast<const T*>(b);
    return nullptr;
}

FovTan ToTan(const XrFovf& f) { return {std::tan(f.angleLeft), std::tan(f.angleRight), std::tan(f.angleUp), std::tan(f.angleDown)}; }
Quat ToQuat(const XrQuaternionf& q) { return Normalize(Quat{q.x, q.y, q.z, q.w}); }

// ---------------------------------------------------------------------------
// eye gaze (XR_EXT_eye_gaze_interaction)
// ---------------------------------------------------------------------------
// The paths are made when first needed, not inside xrCreateInstance: a
// runtime (Pimax OpenXR 0.1) crashed in xrStringToPath called that early.
void EnsureGazePaths() {
    if (g.gaze_paths_done || !g.gaze_ext || !g.next.StringToPath || !g.instance) return;
    g.gaze_paths_done = true;
    g.next.StringToPath(g.instance, "/interaction_profiles/ext/eye_gaze_interaction", &g.gaze_profile);
    g.next.StringToPath(g.instance, "/user/eyes_ext/input/gaze_ext/pose", &g.gaze_binding);
}

void SetupGaze(Session& s, XrSystemId system) {
    if (!g.gaze_ext || !g.next.CreateActionSet) return;
    EnsureGazePaths();
    XrSystemEyeGazeInteractionPropertiesEXT eg{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES, &eg};
    if (XR_FAILED(g.next.GetSystemProperties(g.instance, system, &sp))) return;
    // (4.6.9) Some runtimes say "no" and give the gaze all the same (HTC's SteamVR driver is known for it; SteamVR's
    // answer depends on the driver's flag): with the extension there the action is made anyway - without a gaze it
    // only never gives a pose, and the Meta / shared sources below take over.
    if (!eg.supportsEyeGazeInteraction) Log("openxr: the runtime says it has no eye gaze - trying its eye gaze action anyway");
    XrActionSetCreateInfo asci{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(asci.actionSetName, "clarity_gaze");
    strcpy(asci.localizedActionSetName, APP_NAME " eye gaze");
    if (XR_FAILED(g.next.CreateActionSet(g.instance, &asci, &s.gaze_set))) return;
    XrActionCreateInfo aci{XR_TYPE_ACTION_CREATE_INFO};
    aci.actionType = XR_ACTION_TYPE_POSE_INPUT;
    strcpy(aci.actionName, "gaze");
    strcpy(aci.localizedActionName, "Gaze");
    if (XR_FAILED(g.next.CreateAction(s.gaze_set, &aci, &s.gaze_action))) return;
    std::vector<XrActionSuggestedBinding> b = g.app_gaze_bindings;
    b.push_back({s.gaze_action, g.gaze_binding});
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    sb.interactionProfile = g.gaze_profile;
    sb.countSuggestedBindings = (uint32_t)b.size();
    sb.suggestedBindings = b.data();
    XrResult r = g.next.SuggestInteractionProfileBindings(g.instance, &sb);
    s.gaze_supported = XR_SUCCEEDED(r);
    Log("openxr: eye gaze action %s (0x%X)", s.gaze_supported ? "ready" : "binding failed", (unsigned)r);
}

void UpdateGaze(Session& s, const Settings& st) {
    if (st.center != CenterMode::EyeTracking || !s.display_time) {
        s.gaze_valid = false;
        return;
    }
    // The runtime's eye gaze when it has one; otherwise the agent's shared feed
    // (Pimax's eye tracker), so eye-tracked foveation also works on runtimes
    // without XR_EXT_eye_gaze_interaction.
    const bool xr = s.gaze_supported && s.attached;
    // (4.6.9) Meta's social eye tracker: made once per session where the runtime offers it
    if (g.fb_eye_ext && !s.fb_eye_tried && g.next.CreateEyeTrackerFB) {
        s.fb_eye_tried = true;
        XrEyeTrackerCreateInfoFB ci{XR_TYPE_EYE_TRACKER_CREATE_INFO_FB};
        const XrResult r = g.next.CreateEyeTrackerFB(s.handle, &ci, &s.fb_eye);
        if (XR_FAILED(r)) s.fb_eye = XR_NULL_HANDLE;
        Log("openxr: Meta eye tracker (XR_FB_eye_tracking_social) %s (0x%X)", s.fb_eye ? "ready" : "not available", (unsigned)r);
    }
    const bool fb = s.fb_eye != XR_NULL_HANDLE && g.next.GetEyeGazesFB;
    if (!xr && !fb && !SharedGazeAvailable()) {
        s.gaze_valid = false;
        return;
    }
    if (s.gaze_time == s.display_time) return; // once per frame
    s.gaze_time = s.display_time;
    if (!s.view_space) {
        XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        rs.poseInReferenceSpace.orientation.w = 1;
        g.next.CreateReferenceSpace(s.handle, &rs, &s.view_space);
    }
    if (xr && !s.gaze_space) {
        XrActionSpaceCreateInfo as{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        as.action = s.gaze_action;
        as.poseInActionSpace.orientation.w = 1;
        g.next.CreateActionSpace(s.handle, &as, &s.gaze_space);
    }
    if (!s.view_space) return;

    bool ok = false;
    Vec3 dir;
    bool have_dir = false;
    int src = -1;
    if (xr && s.gaze_space) {
        XrActionStatePose ps{XR_TYPE_ACTION_STATE_POSE};
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = s.gaze_action;
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        if (XR_SUCCEEDED(g.next.GetActionStatePose(s.handle, &gi, &ps)) && ps.isActive &&
            XR_SUCCEEDED(g.next.LocateSpace(s.gaze_space, s.view_space, s.display_time, &loc)) &&
            (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
            (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT)) {
            dir = Rotate(ToQuat(loc.pose.orientation), Vec3{0, 0, -1}); // in VIEW space
            have_dir = true;
            src = 0;
        }
    }
    // (4.6.9) each source that gives nothing hands over to the next: the runtime's eye gaze, Meta's eye tracker, the
    // shared feed (Pimax's client, PSVR2 Toolkit) - before, a runtime that offered the extension but never gave a
    // pose (no eye tracker, no consent, a driver without it) left the fovea in the lens centre for good
    if (!have_dir && fb) {
        XrEyeGazesInfoFB gi{XR_TYPE_EYE_GAZES_INFO_FB};
        gi.baseSpace = s.view_space;
        gi.time = s.display_time;
        XrEyeGazesFB eg{XR_TYPE_EYE_GAZES_FB};
        if (XR_SUCCEEDED(g.next.GetEyeGazesFB(s.fb_eye, &gi, &eg))) {
            Vec3 sum{0, 0, 0};
            int n = 0;
            for (int e = 0; e < 2; ++e)
                if (eg.gaze[e].isValid) {
                    const Vec3 d = Rotate(ToQuat(eg.gaze[e].gazePose.orientation), Vec3{0, 0, -1});
                    sum = Vec3{sum.x + d.x, sum.y + d.y, sum.z + d.z};
                    ++n;
                }
            const float len = std::sqrt(sum.x * sum.x + sum.y * sum.y + sum.z * sum.z);
            if (n && len > 1e-4f) { dir = Vec3{sum.x / len, sum.y / len, sum.z / len}; have_dir = true; src = 1; }
        }
    }
    if (!have_dir && SharedGaze(0.f, dir)) { have_dir = true; src = 2; } // held below, the same way for all sources

    if (have_dir) {
        // eye poses relative to the head, to account for canted displays
        XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
        li.viewConfigurationType = s.view_config;
        li.displayTime = s.display_time;
        li.space = s.view_space;
        XrViewState vs{XR_TYPE_VIEW_STATE};
        XrView views[4];
        for (auto& v : views) v = XrView{XR_TYPE_VIEW};
        uint32_t n = 0;
        if (XR_SUCCEEDED(g.next.LocateViews(s.handle, &li, &vs, 4, &n, views))) {
            for (uint32_t i = 0; i < n && i < 4; ++i) {
                float u, v;
                s.gaze_eye_ok[i] = GazeToEyeUV(dir, ToQuat(views[i].pose.orientation), ToTan(views[i].fov), u, v);
                if (s.gaze_eye_ok[i]) { s.gaze_uv[i][0] = u; s.gaze_uv[i][1] = v; }
            }
            ok = true;
        }
    }
    if (ok && src != s.gaze_src) {
        s.gaze_src = src;
        static const char* const kSrc[3] = {"the runtime (XR_EXT_eye_gaze_interaction)", "Meta's eye tracker (XR_FB_eye_tracking_social)",
                                            "the shared feed (Pimax's client / PSVR2 Toolkit)"};
        Log("openxr: eye-tracked fovea from %s - view 0 at %.2f, %.2f", kSrc[src], s.gaze_eye_ok[0] ? s.gaze_uv[0][0] : -1.f,
            s.gaze_eye_ok[0] ? s.gaze_uv[0][1] : -1.f);
    }
    ULONGLONG now = GetTickCount64();
    if (ok) {
        s.gaze_last_ok = now;
        s.gaze_valid = true;
    } else {
        // hold the last gaze through blinks, then fall back to the fixed centre
        s.gaze_valid = s.gaze_last_ok && (now - s.gaze_last_ok) <= (ULONGLONG)st.gaze_hold_ms;
    }
}

// ---------------------------------------------------------------------------
// processing
// ---------------------------------------------------------------------------
// this thread is inside RunEyeBatch (see Hook_xrReleaseSwapchainImage)
thread_local bool t_in_batch = false;

// One release's eyes. Built under g.mutex (it reads the layout, poses and gaze
// the other hooks write), submitted to the GPU after g.mutex is released, under
// g.work only: xrWaitFrame / xrLocateViews / xrSyncActions / xrEndFrame of
// other threads (UE game thread vs render thread; XRBridge32's host serves each
// game thread on its own thread) no longer wait for the DLSS 5 submit.
struct EyeBatch {
    Session* s = nullptr;
    Gfx gfx = Gfx::None;
    uint64_t image = 0;
    XrSwapchainCreateInfo info{};
    int n = 0;
    EyeInput in[8];
    Viewport vp[8];
    Use use[8];
    uint32_t d3d12_state = 0, vk_layout = 0;
    bool done_any = false;
    bool done[8] = {};      // per eye: processed / captured
};

// The located views for the image being released (see Session::located).
const Session::Located* PickViews(Session& s) {
    const Session::Located* newest = nullptr;
    for (const auto& e : s.located)
        if (e.seq && (!newest || e.seq > newest->seq)) newest = &e;
    if (!newest) return nullptr;
    auto by_seq = [&](uint64_t seq) -> const Session::Located* {
        for (const auto& e : s.located) if (e.seq == seq && seq) return &e;
        return nullptr;
    };
    const Session::Located* begun = nullptr;
    for (const auto& e : s.located)
        if (e.seq && e.time == s.begun_time && (!begun || e.seq > begun->seq)) begun = &e;
    const Session::Located* way[4] = {begun, newest, by_seq(newest->seq - 1), by_seq(newest->seq - 2)};
    if (!s.picked) { // the first release of a frame: remember what each way gives, for xrEndFrame's check
        s.picked = true;
        for (int i = 0; i < 4; ++i) s.picked_seq[i] = way[i] ? way[i]->seq : 0;
    }
    const Session::Located* use = way[std::clamp(s.pose_way, 0, 3)];
    if (!use) use = begun ? begun : newest;
    if (s.used_seq == 0) s.used_seq = use->seq; // reset per frame (xrBeginFrame)
    return use;
}

// xrEndFrame: the camera the app says each eye was rendered with, relative to
// the located eye the image was processed with
void LearnRendered(Session& s, const XrCompositionLayerProjection& p) {
    const Session::Located* used = nullptr;
    for (const auto& e : s.located) if (s.used_seq && e.seq == s.used_seq) used = &e;
    s.used_seq = 0;
    if (!used) return;
    const ULONGLONG now = GetTickCount64();
    const uint32_t n = std::min<uint32_t>({p.viewCount, (uint32_t)used->views.size(), 4u});
    for (uint32_t i = 0; i < n; ++i) {
        Session::Rendered& r = s.rendered[i];
        const XrFovf& f = p.views[i].fov;
        if (!(f.angleRight > f.angleLeft && f.angleUp > f.angleDown)) continue;
        // only an eye whose image was released (and processed) in this frame:
        // apps that draw one eye per frame (NieR:Automata VR's alternating
        // mode) show the other eye's older image with its older pose
        auto sc = g.swapchains.find(p.views[i].subImage.swapchain);
        if (sc == g.swapchains.end() || sc->second->last_release != g.frame_no) continue;
        // a located pose (of any recent call): the app renders with the
        // runtime's eye - which call's, the pose choice above settles
        const XrQuaternionf sq = p.views[i].pose.orientation;
        bool located_pose_used = false;
        for (const auto& e : s.located)
            if (e.seq && i < e.views.size()) {
                const XrQuaternionf lq = e.views[i].pose.orientation;
                located_pose_used |= std::fabs(lq.x - sq.x) + std::fabs(lq.y - sq.y) + std::fabs(lq.z - sq.z) + std::fabs(lq.w - sq.w) < 1e-4f;
            }
        // The orientation part: only when the app renders with poses of its
        // own (else it is the located pose of another moment, handled by the
        // pose choice above, and this stays identity). Smoothed, so a pose
        // timing difference while the head turns does not leak in - what
        // stays is the constant turn of the camera.
        Quat off;
        if (!located_pose_used)
            off = Normalize(Mul(Conj(ToQuat(used->views[i].pose.orientation)), ToQuat(p.views[i].pose.orientation)));
        if (off.w < 0) off = Quat{-off.x, -off.y, -off.z, -off.w};
        if (!r.valid) r.off = off;
        else {
            const float a = 0.1f;
            Quat m{r.off.x + (off.x - r.off.x) * a, r.off.y + (off.y - r.off.y) * a, r.off.z + (off.z - r.off.z) * a,
                   r.off.w + (off.w - r.off.w) * a};
            r.off = Normalize(m);
        }
        r.fov = f;
        r.valid = true;
        r.at = now;
        const XrFovf& lf = used->views[i].fov;
        const float turn = 2.f * std::acos(std::min(1.f, std::fabs(r.off.w))) * 57.2958f;
        const bool own_fov = std::fabs(lf.angleLeft - f.angleLeft) + std::fabs(lf.angleRight - f.angleRight) +
                             std::fabs(lf.angleUp - f.angleUp) + std::fabs(lf.angleDown - f.angleDown) > 1e-3f;
        r.own = (own_fov || !located_pose_used) ? r.own + 1 : 0;
        if (!r.logged && r.own >= 45 && (own_fov || turn > 0.5f)) { // settled
            r.logged = true;
            Log("openxr: eye %u is rendered with a camera of its own (turned %.1f deg, fov L%.1f R%.1f U%.1f D%.1f vs the runtime's "
                "L%.1f R%.1f U%.1f D%.1f) - DLSS 5's motion and the fovea follow that camera",
                i, turn, f.angleLeft * 57.2958f, f.angleRight * 57.2958f, f.angleUp * 57.2958f, f.angleDown * 57.2958f,
                lf.angleLeft * 57.2958f, lf.angleRight * 57.2958f, lf.angleUp * 57.2958f, lf.angleDown * 57.2958f);
        }
    }
}

// xrEndFrame: which way's pick is the pose the app says it rendered with
bool DeferReleases(); // (below)
void CheckPoses(Session& s, const XrCompositionLayerProjection& p) {
    if (!s.picked || p.viewCount < 1 || !p.views) return;
    s.picked = false;
    const XrQuaternionf q = p.views[0].pose.orientation;
    auto same = [&](uint64_t seq) {
        for (const auto& e : s.located)
            if (seq && e.seq == seq && !e.views.empty()) {
                const XrQuaternionf o = e.views[0].pose.orientation;
                return std::fabs(o.x - q.x) + std::fabs(o.y - q.y) + std::fabs(o.z - q.z) + std::fabs(o.w - q.w) < 1e-4f;
            }
        return false;
    };
    bool ok[4];
    int n_ok = 0;
    for (int i = 0; i < 4; ++i) n_ok += ok[i] = same(s.picked_seq[i]);
    ++s.pose_frames;
    static int dbg = GetEnvironmentVariableW(L"NVR_TEST_POSES", nullptr, 0) ? 100 : 0;
    if (dbg > 0) { --dbg; Log("openxr: pose check %d%d%d%d picked %llu/%llu/%llu/%llu", ok[0], ok[1], ok[2], ok[3],
                               (unsigned long long)s.picked_seq[0], (unsigned long long)s.picked_seq[1],
                               (unsigned long long)s.picked_seq[2], (unsigned long long)s.picked_seq[3]); }
    LearnRendered(s, p);
    if (n_ok == 0) ++s.pose_none;          // the app renders with poses of its own: nothing to learn
    else if (n_ok < 4)                     // the ways disagree: this frame tells which is right
        for (int i = 0; i < 4; ++i) s.pose_score[i] = s.pose_score[i] * 0.95f + (ok[i] ? 1.f : 0.f); // recent frames count most (max 20)
    int best = s.pose_way;
    for (int i = 0; i < 4; ++i) if (s.pose_score[i] > 8.f && s.pose_score[i] > s.pose_score[best] + 5.f) best = i;
    // An app that alternates between two ways (MGS4 PCVR: one call back, then two) made this
    // flip every second or two; each flip is a frame of wrong motion for DLSS 5. Once a way
    // was chosen, another needs a clear lead held for 4 s.
    {
        const ULONGLONG now = GetTickCount64();
        if (best != s.pose_way && s.pose_switched_at && (s.pose_score[best] < s.pose_score[s.pose_way] + 9.f || now - s.pose_switched_at < 4000))
            best = s.pose_way;
        if (best != s.pose_way) s.pose_switched_at = now;
        else if (!s.pose_switched_at && s.pose_frames > 60) s.pose_switched_at = now;
    }
    static const char* kWay[4] = {"the frame being rendered (xrBeginFrame)", "the newest located views",
                                  "the located views one call back", "the located views two calls back"};
    if (best != s.pose_way) {
        // (with releases held for xrEndFrame - the default - DLSS 5 takes each image's submitted camera and
        // this pick is only a fallback: an alternate-eye app flipping it (XRBridge32's same-tick AER) changes
        // nothing, so it is logged once, not every few seconds)
        if (!DeferReleases()) Log("openxr: eye poses for DLSS 5's motion: the app renders with %s, not %s - switched (scores %.0f/%.0f/%.0f/%.0f)",
                                  kWay[best], kWay[s.pose_way], s.pose_score[0], s.pose_score[1], s.pose_score[2], s.pose_score[3]);
        else NVR_LOG_ONCE("openxr: eye poses: the app renders with %s now (its pose source changes) - only a fallback: DLSS 5 takes "
                          "each image's submitted camera", kWay[best]);
        s.pose_way = best;
    }
    if (s.pose_frames == 600)
        Log("openxr: eye poses: %s (%d of 600 frames rendered with poses the app did not locate; scores %.0f/%.0f/%.0f/%.0f)",
            kWay[s.pose_way], s.pose_none, s.pose_score[0], s.pose_score[1], s.pose_score[2], s.pose_score[3]);
}

// The views the game submitted with the images being processed (FlushHeld), by view index:
// their poses and fields of view are exactly the cameras the images were rendered with.
thread_local const XrCompositionLayerProjectionView* t_submitted = nullptr;
thread_local uint32_t t_submitted_n = 0;

bool BuildEyeBatch(Swapchain& sc, uint32_t index, EyeBatch& b) {
    Session* s = sc.session;
    if (!s || s->gfx == Gfx::None || index >= sc.images.size() || sc.uses.empty()) return false;
    Runtime& rt = Runtime::Get();
    const Settings& st = rt.Current();
    UpdateGaze(*s, st);
    b.s = s;
    b.gfx = s->gfx;
    b.image = sc.images[index];
    b.info = sc.info;
    b.d3d12_state = (uint32_t)st.d3d12_state_openxr;
    b.vk_layout = (uint32_t)st.vk_layout_openxr;
    const bool quad = sc.uses.front().view_count >= 4 && st.quad_views;
    const Session::Located* lv = PickViews(*s);
    const std::vector<XrView>& views = lv ? lv->views : s->views;
    const bool views_valid = lv ? lv->valid : s->views_valid;
    for (const Use& u : sc.uses) {
        if (b.n >= 8) break;
        if (quad ? u.view < 2 : u.view >= 2) continue;
        EyeInput& in = b.in[b.n];
        in = EyeInput{};
        // one engine eye per swapchain, view AND layout: an app that shows the
        // same swapchain as a virtual screen and as the 3D view (witcher3-vr)
        // must not rebuild DLSS-NR features on every switch
        in.key = ((uint64_t)sc.handle * 8 + u.view) ^ ((uint64_t)(u.rect.extent.width / 16) << 40) ^
                 ((uint64_t)(u.rect.extent.height / 16) << 52) ^ (u.quad ? (1ull << 63) : 0);
        in.eye = (int)u.view;
        in.full = quad;
        bool srgb = false;
        if (s->gfx == Gfx::Vulkan) in.format = FromVk((int)sc.info.format, &srgb);
        else if (s->gfx == Gfx::OpenGL) srgb = sc.info.format == 0x8C43 /* GL_SRGB8_ALPHA8 */; // format: from GL
        else in.format = FromDxgi((DXGI_FORMAT)sc.info.format, &srgb);
        in.encoded = srgb; // OpenXR treats non-sRGB UNORM swapchains as linear
        if (!u.quad && t_submitted && u.view < t_submitted_n &&
            t_submitted[u.view].fov.angleRight > t_submitted[u.view].fov.angleLeft) {
            // exactly the camera of this image (it was submitted with it)
            in.has_pose = true;
            in.orientation = ToQuat(t_submitted[u.view].pose.orientation);
            in.fov = ToTan(t_submitted[u.view].fov);
            if (views_valid && u.view < views.size()) { // the lens' axis in that camera's image (the fixed fovea goes there)
                const Quat off = Normalize(Mul(Conj(ToQuat(views[u.view].pose.orientation)), in.orientation));
                const Vec3 d = Rotate(Conj(off), Vec3{0, 0, -1});
                const FovTan lf = ToTan(views[u.view].fov);
                const float axis_u = (0.f - lf.left) / std::max(1e-4f, lf.right - lf.left), cu0 = (0.f - in.fov.left) / std::max(1e-4f, in.fov.right - in.fov.left);
                if (d.z < -1e-3f && (std::fabs(axis_u - cu0) > 0.01f || 2.f * std::acos(std::min(1.f, std::fabs(off.w))) > 0.01f)) {
                    const float tx = d.x / -d.z, ty = d.y / -d.z;
                    in.center_u = std::clamp((tx - in.fov.left) / (in.fov.right - in.fov.left), 0.f, 1.f);
                    in.center_v = std::clamp((in.fov.up - ty) / (in.fov.up - in.fov.down), 0.f, 1.f);
                    in.has_center = 1;
                }
            }
        } else if (!u.quad && views_valid && u.view < views.size()) {
            in.has_pose = true;
            in.orientation = ToQuat(views[u.view].pose.orientation);
            in.fov = ToTan(views[u.view].fov);
            const Session::Rendered* rc = u.view < 4 ? &s->rendered[u.view] : nullptr;
            if (rc && rc->valid && GetTickCount64() - rc->at < 2000 && !st.ignore_app_camera) {
                // the camera the app renders this eye with (see Session::Rendered)
                in.orientation = Normalize(Mul(in.orientation, rc->off));
                in.fov = ToTan(rc->fov);
                // the lens' axis (the located eye's forward) in that camera's image
                const Vec3 d = Rotate(Conj(rc->off), Vec3{0, 0, -1});
                if (d.z < -1e-3f && in.fov.right > in.fov.left && in.fov.up > in.fov.down) {
                    const float tx = d.x / -d.z, ty = d.y / -d.z;
                    in.center_u = std::clamp((tx - in.fov.left) / (in.fov.right - in.fov.left), 0.f, 1.f);
                    in.center_v = std::clamp((in.fov.up - ty) / (in.fov.up - in.fov.down), 0.f, 1.f);
                    in.has_center = 1;
                }
            }
        }
        if (!u.quad && s->gaze_valid && u.view < 4 && s->gaze_eye_ok[u.view]) {
            in.has_gaze = true;
            in.gaze_u = s->gaze_uv[u.view][0];
            in.gaze_v = s->gaze_uv[u.view][1];
            if (u.view < 2) VrsSetGaze((int)u.view, true, in.gaze_u, in.gaze_v); // game render foveation follows it too
            // the gaze is in the runtime's eye: into the app's own camera too
            if (in.has_center && views_valid && u.view < views.size()) {
                const FovTan lf = ToTan(views[u.view].fov);
                const Vec3 g{lf.left + (lf.right - lf.left) * in.gaze_u, lf.up + (lf.down - lf.up) * in.gaze_v, -1.f};
                const Vec3 d = Rotate(Conj(s->rendered[u.view].off), g);
                if (d.z < -1e-3f) {
                    in.gaze_u = std::clamp((d.x / -d.z - in.fov.left) / (in.fov.right - in.fov.left), 0.f, 1.f);
                    in.gaze_v = std::clamp((in.fov.up - d.y / -d.z) / (in.fov.up - in.fov.down), 0.f, 1.f);
                }
            }
        }
        b.vp[b.n] = Viewport{(uint32_t)std::max(0, u.rect.offset.x), (uint32_t)std::max(0, u.rect.offset.y),
                             (uint32_t)u.rect.extent.width, (uint32_t)u.rect.extent.height};
        b.use[b.n] = u;
        ++b.n;
    }
    return b.n > 0;
}

// Two eyes drawn over each other in one image (Judgment VR: both eyes' rectangles share most
// of one wide image): processed one by one, DLSS 5's result for the shared part was written
// twice with each eye's own motion - it flickered between the two, and the game's own
// changes to that layout (its UI scale) fought with it. They are processed as one image.
void MergeOverlappingEyes(EyeBatch& b) {
    for (int i = 0; i < b.n; ++i)
        for (int j = i + 1; j < b.n; ++j) {
            if (b.use[i].array_index != b.use[j].array_index || b.use[i].quad || b.use[j].quad) continue;
            const Viewport &a = b.vp[i], &c = b.vp[j];
            const uint32_t x0 = std::max(a.x, c.x), y0 = std::max(a.y, c.y);
            const uint32_t x1 = std::min(a.x + a.w, c.x + c.w), y1 = std::min(a.y + a.h, c.y + c.h);
            if (x1 <= x0 || y1 <= y0) continue; // (side by side: separate eyes)
            NVR_LOG_ONCE("openxr: the two eyes' rectangles overlap in one image (%ux%u at %u,%u and %ux%u at %u,%u) - processed as one",
                         a.w, a.h, a.x, a.y, c.w, c.h, c.x, c.y);
            const uint32_t ux = std::min(a.x, c.x), uy = std::min(a.y, c.y);
            const uint32_t ux1 = std::max(a.x + a.w, c.x + c.w), uy1 = std::max(a.y + a.h, c.y + c.h);
            b.vp[i] = Viewport{ux, uy, ux1 - ux, uy1 - uy};
            b.use[i].rect = XrRect2Di{{(int32_t)ux, (int32_t)uy}, {(int32_t)(ux1 - ux), (int32_t)(uy1 - uy)}};
            b.in[i].key ^= 0x5A5A000000000000ull; // (its own engine eye: another size)
            for (int k = j; k + 1 < b.n; ++k) { b.in[k] = b.in[k + 1]; b.vp[k] = b.vp[k + 1]; b.use[k] = b.use[k + 1]; }
            --b.n;
            --j;
        }
}

void RunEyeBatch(EyeBatch& b, bool quiet = false) {
    Session* s = b.s;
    bool done[8] = {};
    switch (b.gfx) {
    case Gfx::D3D11: {
        D3D11EyeJob jobs[8];
        for (int i = 0; i < b.n; ++i) jobs[i] = D3D11EyeJob{b.use[i].array_index, b.vp[i], &b.in[i], false};
        ProcessEyesD3D11(s->d3d11, (ID3D11Texture2D*)(uintptr_t)b.image, jobs, b.n); // the eyes together
        for (int i = 0; i < b.n; ++i) done[i] = jobs[i].done;
        break;
    }
    case Gfx::D3D12: {
        D3D12EyeJob jobs[8];
        for (int i = 0; i < b.n; ++i) jobs[i] = D3D12EyeJob{b.use[i].array_index, b.vp[i], &b.in[i], false};
        ProcessEyesD3D12(s->d3d12, (ID3D12Resource*)(uintptr_t)b.image, jobs, b.n, (D3D12_RESOURCE_STATES)b.d3d12_state); // the eyes together
        for (int i = 0; i < b.n; ++i) done[i] = jobs[i].done;
        break;
    }
    case Gfx::OpenGL:
        for (int i = 0; i < b.n; ++i) {
            Viewport rect_gl = b.vp[i]; // OpenXR imageRect for GL counts rows from the bottom
            done[i] = ProcessEyeGL((uint32_t)b.image, b.info.arraySize > 1 ? 0x8C1A /* 2D_ARRAY */ : 0x0DE1 /* 2D */,
                                   b.use[i].array_index, b.info.format, 0.f, 1.f, &rect_gl, b.in[i]);
        }
        break;
    case Gfx::Vulkan:
        for (int i = 0; i < b.n; ++i) {
            VkEye e = s->vk;
            e.image = (VkImage)b.image;
            e.array_layer = b.use[i].array_index;
            e.format = (int)b.info.format;
            e.layout = (VkImageLayout)b.vk_layout;
            done[i] = ProcessEyeVulkan(e, b.vp[i], b.in[i]);
        }
        break;
    default: break;
    }
    for (int i = 0; i < b.n; ++i) { b.done_any |= done[i]; b.done[i] = done[i]; }
    static const bool log_uses = GetEnvironmentVariableW(L"NVR_TEST_LOG_USES", nullptr, 0) > 0;
    if (log_uses) { // (tests: every new eye layout, processed or not)
        static std::mutex m;
        static std::set<std::string> seen;
        for (int i = 0; i < b.n; ++i) {
            const Use& u = b.use[i];
            char k[160];
            snprintf(k, sizeof k, "openxr: eye layout: view %u of swapchain %ux%u x%u rect %dx%d slice %u%s", u.view, b.info.width, b.info.height,
                     b.info.arraySize, u.rect.extent.width, u.rect.extent.height, u.array_index, u.quad ? " (quad screen)" : "");
            std::lock_guard<std::mutex> l(m);
            if (seen.insert(k).second) Log("%s", k);
        }
    }
    if (quiet) return;
    static std::atomic<int> reported{0}; // first outcomes, for the log
    for (int i = 0; i < b.n; ++i) {
        const Use& u = b.use[i];
        int r = reported.load();
        if (r < 4 && (done[i] || r == 0) && reported.compare_exchange_strong(r, r + 1))
            Log("openxr: %s eye %u of swapchain %ux%u x%u (fmt %lld) rect %d,%d %dx%d slice %u%s", done[i] ? "processed" : "NOT processed",
                u.view, b.info.width, b.info.height, b.info.arraySize, (long long)b.info.format, u.rect.offset.x,
                u.rect.offset.y, u.rect.extent.width, u.rect.extent.height, u.array_index, u.quad ? " (quad screen)" : "");
    }
}

// ---------------------------------------------------------------------------
// frame generation
// ---------------------------------------------------------------------------
// The game renders at a half / third / quarter of the headset's rate; after
// each of its frames, the frames in between are made by the engine and
// submitted as frames of their own, in the game's own frame loop and on its
// own thread (every graphics API works the same way: the game's device and
// queue are only used where the game uses them). The game is told its frame
// will be shown (m - 1) frames later, so it predicts its poses for the
// moment the frame is really seen; the runtime's reprojection corrects the
// rest, so head tracking keeps the headset's rate.
//
// Frame calls: xrWaitFrame may come from another thread than xrBeginFrame /
// xrEndFrame (Unreal: game thread / RHI thread). While the extra frames are
// submitted, a new xrWaitFrame of the game waits; one that was already
// waited for is taken for an extra frame, and the game's next xrBeginFrame
// then waits for a frame of its own first.

constexpr uint32_t kFillViewBase = 8; // the engine's fill views (engine_fg.cpp kFillView)
constexpr int64_t kFillEvery = 3;      // edge fill: captured and remade every 3rd game frame (its layer keeps its own pose)
uint64_t FgKey(const Session& s, uint32_t view, int what) {
    return 0xF6F60000ull ^ ((uint64_t)(uintptr_t)s.handle << 20) ^ ((uint64_t)view << 4) ^ (uint64_t)what;
}

// Real time in 100 ns units: the kernel's interrupt time, not QueryPerformanceCounter - a
// speed hack (Cheat Engine) changes the game's own clocks, and frame generation's pacing
// must keep to the headset's real time at any game speed.
int64_t Qpc() { return (int64_t)Real100ns(); }
double QpcMs(int64_t d) { return d / 10000.0; }

// xrEndFrame to the runtime, counted for the VR panel's FPS counter (a frame with layers)
// (4.7.2) Swapchains destroyed lately - the game's and PSVR2 Clarity's own (a resize, the 20 s sweep, a session's end).
// A layer that still names one (a made frame kept to show again, a frame record waiting with the presenter, edge
// fill's last layer) is left out of the frame: a runtime handed a destroyed swapchain refuses the frame at best and
// reads freed memory at worst. A handle value the runtime gives out again is alive again.
std::mutex g_dead_mx;
XrSwapchain g_dead[64] = {};
std::atomic<uint32_t> g_dead_n{0};
void SwapchainDied(XrSwapchain sc) {
    if (!sc) return;
    std::lock_guard<std::mutex> l(g_dead_mx);
    g_dead[g_dead_n.fetch_add(1) & 63] = sc;
}
void SwapchainBorn(XrSwapchain sc) {
    if (!g_dead_n.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> l(g_dead_mx);
    for (XrSwapchain& x : g_dead) if (x == sc) x = XR_NULL_HANDLE;
}
bool SwapchainDead(XrSwapchain sc) { // (under g_dead_mx)
    for (XrSwapchain x : g_dead) if (x == sc && sc) return true;
    return false;
}
bool LayerNamesDead(const XrCompositionLayerBaseHeader* h) { // (under g_dead_mx)
    if (!h) return false;
    switch (h->type) {
    case XR_TYPE_COMPOSITION_LAYER_PROJECTION: {
        auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(h);
        for (uint32_t v = 0; p->views && v < p->viewCount; ++v) {
            if (SwapchainDead(p->views[v].subImage.swapchain)) return true;
            for (auto* b = static_cast<const XrBaseInStructure*>(p->views[v].next); b; b = b->next)
                if (b->type == XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR &&
                    SwapchainDead(reinterpret_cast<const XrCompositionLayerDepthInfoKHR*>(b)->subImage.swapchain))
                    return true;
        }
        return false;
    }
    case XR_TYPE_COMPOSITION_LAYER_QUAD: return SwapchainDead(reinterpret_cast<const XrCompositionLayerQuad*>(h)->subImage.swapchain);
    case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR: return SwapchainDead(reinterpret_cast<const XrCompositionLayerCylinderKHR*>(h)->subImage.swapchain);
    case XR_TYPE_COMPOSITION_LAYER_EQUIRECT_KHR: return SwapchainDead(reinterpret_cast<const XrCompositionLayerEquirectKHR*>(h)->subImage.swapchain);
    case XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR: return SwapchainDead(reinterpret_cast<const XrCompositionLayerEquirect2KHR*>(h)->subImage.swapchain);
    case XR_TYPE_COMPOSITION_LAYER_CUBE_KHR: return SwapchainDead(reinterpret_cast<const XrCompositionLayerCubeKHR*>(h)->swapchain);
    default: return false;
    }
}
// (4.7.4) 4.7.2 - 4.7.3 ran the presenter's xrEndFrame under the game's Direct3D 11 device lock. That froze every
// Direct3D 11 game with the presenter (FF7 Remake / UEVR, The Witcher 3, Batman: black screen, freeze or crash at
// start): the runtime holds a lock of its own in its calls and uses the game's context under it - the game's thread
// in xrReleaseSwapchainImage held the runtime's lock and waited for the device, the presenter held the device and
// waited for the runtime's lock. The device's lock is never held across a call into the runtime.

XrResult RuntimeEndFrame(XrSession session, const XrFrameEndInfo* fe, bool generated) {
    const int64_t q0 = Qpc();
    std::vector<const XrCompositionLayerBaseHeader*> alive;
    XrFrameEndInfo trimmed;
    if (fe && fe->layerCount && fe->layers && g_dead_n.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> l(g_dead_mx);
        bool any = false;
        for (uint32_t i = 0; i < fe->layerCount && !any; ++i) any = LayerNamesDead(fe->layers[i]);
        if (any) {
            for (uint32_t i = 0; i < fe->layerCount; ++i)
                if (!LayerNamesDead(fe->layers[i])) alive.push_back(fe->layers[i]);
            trimmed = *fe;
            trimmed.layers = alive.data();
            trimmed.layerCount = (uint32_t)alive.size();
            fe = &trimmed;
            static std::atomic<int> told{0};
            if (told.fetch_add(1) < 5) Log("openxr: a layer named a swapchain that was destroyed meanwhile - left out of this frame (%u layers go on)", trimmed.layerCount);
        }
    }
    XrResult r;
    {
        
        r = Fwd(g.next.EndFrame(session, fe)); // (any frame of this xrEndFrame: the game's frame was ended)
    }
    t_runtime_ms += QpcMs(Qpc() - q0);
    TestThrow("xrEndFrame");
    if (XR_SUCCEEDED(r) && fe && fe->layerCount) NoteFrameOut(generated);
    return r;
}

Quat SlerpQ(Quat a, Quat b, float t) {
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0) { b = Quat{-b.x, -b.y, -b.z, -b.w}; d = -d; }
    if (d > 0.9995f) return Normalize(Quat{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t});
    const float th = std::acos(std::min(1.f, d)), sn = std::sin(th);
    const float wa = std::sin((1 - t) * th) / sn, wb = std::sin(t * th) / sn;
    return Normalize(Quat{a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb});
}

// Is frame generation on for this session (and nobody else doing it)?
// Tests (NVR_TEST_FG_PRESENTER): the presenter's decisions without a working GPU
// bridge (Wine shares no textures): made frames count as made
bool FgTestPresenter() {
    static const bool t = GetEnvironmentVariableW(L"NVR_TEST_FG_PRESENTER", nullptr, 0) != 0;
    return t;
}

// The headset's own frame period. A runtime's reported period doubles while it shows the
// game at half rate (Pimax Smart Smoothing, SteamVR Motion Smoothing, ASW, SSW) - taken as
// it was, frame generation had the game at a half of that (a quarter of the headset) and
// its frames shown twice each: half the frame rate and smearing. The refresh rate from
// XR_FB_display_refresh_rate when the runtime has it, else the shortest period seen lately
// (it drifts up slowly, for a changed refresh rate).
void HeadsetPeriod(Session& s, XrSession session, XrDuration reported) {
    FgState& f = s.fg;
    f.raw_period = reported;
    { // (for the log: the headset's rate, and every change of it)
        static std::atomic<int> told{0};
        const int hz10 = reported > 2000000 && reported < 100000000 ? (int)(1e10 / (double)reported + 0.5) : 0;
        if (hz10 && std::abs(hz10 - told.load()) > 15) { told = hz10; Log("openxr: the headset's frame period is %.2f ms (%.1f Hz)", reported / 1e6, hz10 / 10.0); }
    }
    const ULONGLONG now = GetTickCount64();
    if (g.next.GetDisplayRefreshRateFB && now - f.refresh_asked > 2000) {
        f.refresh_asked = now;
        float hz = 0;
        if (XR_SUCCEEDED(g.next.GetDisplayRefreshRateFB(session, &hz)) && hz >= 30.f && hz <= 500.f) {
            if (std::fabs(hz - f.refresh_hz) > 0.5f) Log("framegen: the headset runs at %.0f Hz (XR_FB_display_refresh_rate)", hz);
            f.refresh_hz = hz;
        }
    }
    if (f.refresh_hz > 0) { f.period = (XrDuration)(1e9 / f.refresh_hz); return; }
    if (reported < 2000000 || reported > 100000000) return;
    if (!f.period || reported < f.period) f.period = reported;
    else if (reported > f.period) f.period += std::max<XrDuration>(1, (reported - f.period) / 20000);
}

bool FgEnabled(Session& s, const Settings& st) {
    // (switched off - frame generation and edge fill both - and on again by the user: tried again)
    if (!st.fg_on && st.fill_mode == 0) {
        if (s.fg.pres.disabled && !s.fg.pres.running) { s.fg.pres.disabled = false; s.fg.pres.failures = 0; }
    }
    if (!kFrameGen || !st.fg_on || !st.openxr || s.gfx == Gfx::None || g.passthrough || !g.own_calls_ok) return false;
    static const bool anticheat = !AntiCheatInProcess().empty();
    if (anticheat) return false;
    if (s.view_config != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return false;
    // OFXR-Bridge's frame generation in the same game: one generator only
    static ULONGLONG next_check = 0;
    static bool ofxr_fg = false;
    const ULONGLONG now = GetTickCount64();
    if (now >= next_check) { next_check = now + 3000; ofxr_fg = !g_ofxr_skipped && OfxrFrameGenOn(); }
    if (ofxr_fg) {
        if (!s.fg.logged_aside) {
            s.fg.logged_aside = true;
            Log("framegen: OFXR-Bridge's frame generation is on in this game - " APP_NAME "'s stands aside "
                "(switch one of them off; DLSS 5 keeps running)");
        }
        return false;
    }
    return true;
}

int FgMode(const Settings& st) { return FgModeFor(st); }

int FgMultiplier(Session& s, const Settings& st) {
    FgPacer& p = s.fg.pacer;
    const int mode = FgMode(st);
    p.cap = FgCapFor(st);
    if (p.last_base != FgPacer::Base(mode) || p.last_cap != p.cap || (mode != 3 && !st.fg_fill))
        p.Update(mode, st.fg_fill, 0, 0, s.fg.period / 1e6, "framegen");
    return std::clamp(p.m, 1, FgPacer::kMax);
}

PixelFormat FormatOf(const Session& s, int64_t format, bool& srgb) {
    srgb = false;
    if (s.gfx == Gfx::Vulkan) return FromVk((int)format, &srgb);
    if (s.gfx == Gfx::OpenGL) { srgb = format == 0x8C43; return PixelFormat::Unknown; }
    return FromDxgi((DXGI_FORMAT)format, &srgb);
}

// Our own swapchain for one view's generated frames (same size and format as the game's view).
bool OwnSwapchain(Session& s, FgOut& o, const XrSwapchainCreateInfo& app, uint32_t w, uint32_t h, const char* what);
bool FgEnsureOut(Session& s, uint32_t v, const XrSwapchainCreateInfo& app, uint32_t w, uint32_t h) {
    return OwnSwapchain(s, s.fg.out[v], app, w, h, "generated frames");
}
bool OwnSwapchain(Session& s, FgOut& o, const XrSwapchainCreateInfo& app, uint32_t w, uint32_t h, const char* what) {
    if (o.sc && o.info.width == w && o.info.height == h && o.info.format == app.format) return true;
    if (o.failed && o.info.width == w && o.info.height == h && o.info.format == app.format) return false;
    if (o.sc) { SwapchainDied(o.sc); g.next.DestroySwapchain(o.sc); o.sc = XR_NULL_HANDLE; o.images.clear(); }
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                    XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT;
    ci.format = app.format;
    ci.sampleCount = 1;
    ci.width = w; ci.height = h;
    ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
    o.info = ci;
    XrResult r = g.next.CreateSwapchain(s.handle, &ci, &o.sc);
    if (XR_FAILED(r)) { // runtimes without transfer usage for this API
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        r = g.next.CreateSwapchain(s.handle, &ci, &o.sc);
    }
    if (XR_FAILED(r)) {
        o.failed = true;
        o.sc = XR_NULL_HANDLE;
        Log("openxr: the runtime refused a swapchain for %s (%ux%u, 0x%X) - off", what, w, h, (unsigned)r);
        return false;
    }
    o.failed = false;
    SwapchainBorn(o.sc);
    uint32_t n = 0;
    g.next.EnumerateSwapchainImages(o.sc, 0, &n, nullptr);
    o.images.clear();
    auto take = [&](auto* arr, XrStructureType type, auto get) {
        std::vector<std::remove_pointer_t<decltype(arr)>> v(n);
        for (auto& e : v) { e.type = type; e.next = nullptr; }
        if (XR_SUCCEEDED(g.next.EnumerateSwapchainImages(o.sc, n, &n, (XrSwapchainImageBaseHeader*)v.data())))
            for (uint32_t i = 0; i < n; ++i) o.images.push_back(get(v[i]));
    };
    switch (s.gfx) {
    case Gfx::D3D11: take((XrSwapchainImageD3D11KHR*)nullptr, XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR, [](auto& e) { return (uint64_t)(uintptr_t)e.texture; }); break;
    case Gfx::D3D12: take((XrSwapchainImageD3D12KHR*)nullptr, XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR, [](auto& e) { return (uint64_t)(uintptr_t)e.texture; }); break;
    case Gfx::Vulkan: take((XrSwapchainImageVulkanKHR*)nullptr, XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR, [](auto& e) { return (uint64_t)e.image; }); break;
    case Gfx::OpenGL: take((XrSwapchainImageOpenGLKHR*)nullptr, XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR, [](auto& e) { return (uint64_t)e.image; }); break;
    default: break;
    }
    if (o.images.empty()) {
        SwapchainDied(o.sc);
        g.next.DestroySwapchain(o.sc);
        o.sc = XR_NULL_HANDLE;
        o.failed = true;
        return false;
    }
    Log("openxr: own swapchain for %s: %ux%u, %u images", what, w, h, (unsigned)o.images.size());
    return true;
}

// One generated image of view v into our swapchain. True if it was made.
// Where the eyes look at the moment a made frame is shown (the runtime's own prediction for
// that display time). A made frame drawn for that camera (its content still the moment t
// between the game's two frames) leaves the runtime nothing to turn: drawn for the game's
// older poses, the runtime turned it by all of the head's motion since - with the trailing
// edge empty, and its own reprojection's smear on top. Far from the interpolated camera (a
// teleport, a recentre): not used.
bool DisplayOrientation(XrSession session, XrSpace space, XrTime when, const Quat ref[2], Quat out[2]) {
    static const bool off = !Runtime::Get().Current().fg_display_pose;
    if (off || !g.next.LocateViews || !space || when <= 0) return false;
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = when;
    li.space = space;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t n = 0;
    if (XR_FAILED(g.next.LocateViews(session, &li, &vs, 2, &n, views)) || n < 2 || !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) return false;
    for (int v = 0; v < 2; ++v) {
        out[v] = Normalize(ToQuat(views[v].pose.orientation));
        const Quat d = Normalize(Mul(Conj(ref[v]), out[v]));
        if (2.f * std::acos(std::min(1.f, std::fabs(d.w))) > 0.5f) return false; // (~30 degrees: not the same view)
    }
    return true;
}

// How the right eye's view is turned against the left eye's (canted displays; none: the identity), from the
// runtime's own views.
bool EyeCant(XrSession session, XrSpace space, XrTime when, Quat& cant) {
    if (!g.next.LocateViews || !space || when <= 0) return false;
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = when;
    li.space = space;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t n = 0;
    if (XR_FAILED(g.next.LocateViews(session, &li, &vs, 2, &n, views)) || n < 2 || !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) return false;
    cant = Normalize(Mul(Conj(Normalize(ToQuat(views[0].pose.orientation))), Normalize(ToQuat(views[1].pose.orientation))));
    return 2.f * std::acos(std::min(1.f, std::fabs(cant.w))) < 0.7f; // (two views of one head)
}

enum class FgMake { Now, Ask, Fetch, Hold }; // (Hold: the image is written but not released yet: not shown)
bool FgMakeImage(Session& s, uint32_t v, float t, const Quat& q, const XrFovf& fov, int64_t copy_frame = -1, int64_t pair_frame = -1,
                 FgOut* target = nullptr, int of = 0, FgMake how = FgMake::Now) {
    FgOut& o = target ? *target : s.fg.out[v];
    o.used_at = GetTickCount64();
    uint32_t idx = 0;
    const bool ask = how == FgMake::Ask; // (made on the GPU, stays in the engine until it is fetched)
    if (o.images.empty()) return false;
    if (!ask && (XR_FAILED(g.next.AcquireSwapchainImage(o.sc, nullptr, &idx)) || idx >= o.images.size())) return false;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = kImageWait;
    bool ok = ask || !g.next.WaitSwapchainImage || XR_SUCCEEDED(g.next.WaitSwapchainImage(o.sc, &wi));
    if (ok) {
        const Settings& st = Runtime::Get().Current();
        EyeBatch b;
        b.s = &s;
        b.gfx = s.gfx;
        b.image = o.images[idx];
        b.info = o.info;
        b.d3d12_state = (uint32_t)st.d3d12_state_openxr;
        b.vk_layout = (uint32_t)st.vk_layout_openxr;
        b.n = 1;
        EyeInput& in = b.in[0];
        in = EyeInput{};
        in.key = FgKey(s, v, 1);
        in.eye = (int)v;
        bool srgb = false;
        in.format = FormatOf(s, o.info.format, srgb);
        in.encoded = srgb;
        in.full = true;
        in.has_pose = true;
        in.orientation = q;
        in.fov = ToTan(fov);
        in.fg_op = 2;
        in.fg_view = v;
        in.fg_t = t;
        in.fg_of = (uint32_t)of;
        if (copy_frame >= 0) { in.fill = 8; in.fg_frame = (uint32_t)copy_frame; } // that captured frame itself
        else if (pair_frame >= 0) { in.fill = 16; in.fg_frame = (uint32_t)pair_frame; } // between this captured frame and the one before
        if (ask) in.fill |= 128;
        else if (how == FgMake::Fetch) in.fill |= 256;
        b.vp[0] = Viewport{0, 0, o.info.width, o.info.height};
        b.use[0] = Use{v, XrRect2Di{{0, 0}, {(int32_t)o.info.width, (int32_t)o.info.height}}, 0, 2};
        t_in_batch = true;
        RunEyeBatch(b, true);
        t_in_batch = false;
        ok = b.done_any;
    }
    if (!ask && !(ok && how == FgMake::Hold)) g.next.ReleaseSwapchainImage(o.sc, nullptr);
    return ok;
}

// (4.6.3) View v's image as the game last released it, straight into the next image of a swapchain of ours
// (Direct3D 11: one copy on the game's own device - no pass through the engine and its shared images). False
// when it cannot be done that way (another graphics API, MSAA, another size or format): the engine makes the copy.
bool FgCopyGameImage(Session& s, const XrCompositionLayerProjectionView& cur, FgOut& o) {
    if (s.gfx != Gfx::D3D11 || !s.d3d11 || !o.sc) return false;
    o.used_at = GetTickCount64();
    uint64_t src_ptr = 0;
    XrSwapchainCreateInfo si{};
    {
        std::lock_guard<std::mutex> l(g.mutex);
        auto it = g.swapchains.find(cur.subImage.swapchain);
        if (it == g.swapchains.end()) return false;
        const Swapchain& sc = *it->second;
        if (sc.last_image < 0 || (size_t)sc.last_image >= sc.images.size()) return false;
        src_ptr = sc.images[sc.last_image];
        si = sc.info;
    }
    const XrRect2Di& r = cur.subImage.imageRect;
    if (!src_ptr || si.sampleCount != 1 || si.format != o.info.format || r.extent.width != (int32_t)o.info.width ||
        r.extent.height != (int32_t)o.info.height || r.offset.x < 0 || r.offset.y < 0 || r.offset.x + r.extent.width > (int32_t)si.width ||
        r.offset.y + r.extent.height > (int32_t)si.height || cur.subImage.imageArrayIndex >= si.arraySize)
        return false;
    uint32_t idx = 0;
    if (XR_FAILED(g.next.AcquireSwapchainImage(o.sc, nullptr, &idx)) || idx >= o.images.size()) return false;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = kImageWait;
    bool ok = !g.next.WaitSwapchainImage || XR_SUCCEEDED(g.next.WaitSwapchainImage(o.sc, &wi));
    if (ok) {
        ID3D11DeviceContext* ctx = nullptr;
        s.d3d11->GetImmediateContext(&ctx);
        ok = ctx != nullptr;
        if (ctx) {
            const D3D11_BOX box{(UINT)r.offset.x, (UINT)r.offset.y, 0, (UINT)(r.offset.x + r.extent.width), (UINT)(r.offset.y + r.extent.height), 1};
            ctx->CopySubresourceRegion((ID3D11Texture2D*)(uintptr_t)o.images[idx], 0, 0, 0, 0, (ID3D11Texture2D*)(uintptr_t)src_ptr,
                                       D3D11CalcSubresource(0, cur.subImage.imageArrayIndex, std::max(1u, si.mipCount)), &box);
            ctx->Release();
        }
    }
    g.next.ReleaseSwapchainImage(o.sc, nullptr);
    return ok;
}

// ---- (4.7.3) the presenter's own copies of the game's other layers ----
void Copier12Free(FgCopier12& c) {
    if (c.fence && c.value) { // (the GPU may still run the last list)
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ev && SUCCEEDED(c.fence->SetEventOnCompletion(c.value, ev))) WaitForSingleObject(ev, 500);
        if (ev) CloseHandle(ev);
    }
    for (auto& sl : c.slot) { if (sl.list) sl.list->Release(); if (sl.alloc) sl.alloc->Release(); sl = {}; }
    if (c.fence) c.fence->Release();
    if (c.dev) c.dev->Release();
    c = FgCopier12{};
}
// `rect` of the game's image `src` (slice `slice`) into `dst`, on the game's queue; both in the state the runtime's
// images rest in
bool Copy12(Session& s, ID3D12Resource* src, uint32_t slice, const XrRect2Di& r, ID3D12Resource* dst) {
    FgCopier12& c = s.copier12;
    if (c.failed || !s.d3d12 || !src || !dst) return false;
    if (!c.dev) {
        if (FAILED(s.d3d12->GetDevice(IID_PPV_ARGS(&c.dev))) || FAILED(c.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&c.fence)))) { c.failed = true; return false; }
        for (auto& sl : c.slot) {
            if (FAILED(c.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&sl.alloc))) ||
                FAILED(c.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, sl.alloc, nullptr, IID_PPV_ARGS(&sl.list)))) { c.failed = true; return false; }
            sl.list->Close();
        }
    }
    const uint64_t done = c.fence->GetCompletedValue();
    FgCopier12::Slot* sl = nullptr;
    for (auto& x : c.slot) if (x.at <= done) { sl = &x; break; }
    if (!sl) { // (the GPU is behind: its oldest copy is waited for)
        sl = &c.slot[0];
        for (auto& x : c.slot) if (x.at < sl->at) sl = &x;
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool ok = ev && SUCCEEDED(c.fence->SetEventOnCompletion(sl->at, ev)) && WaitForSingleObject(ev, 10000) == WAIT_OBJECT_0;
        if (ev) CloseHandle(ev);
        if (!ok) return false;
    }
    if (FAILED(sl->alloc->Reset()) || FAILED(sl->list->Reset(sl->alloc, nullptr))) return false;
    const D3D12_RESOURCE_STATES rest = (D3D12_RESOURCE_STATES)Runtime::Get().Current().d3d12_state_openxr;
    const D3D12_RESOURCE_DESC sd = src->GetDesc();
    const UINT sub = slice * std::max<UINT>(1, sd.MipLevels);
    D3D12_RESOURCE_BARRIER b[2] = {};
    for (auto& x : b) { x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; x.Transition.StateBefore = rest; }
    b[0].Transition.pResource = src; b[0].Transition.Subresource = sub; b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.pResource = dst; b[1].Transition.Subresource = 0; b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    int nb = 0;
    D3D12_RESOURCE_BARRIER bb[2];
    for (auto& x : b) if (x.Transition.StateBefore != x.Transition.StateAfter) bb[nb++] = x;
    if (nb) sl->list->ResourceBarrier(nb, bb);
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = src; from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; from.SubresourceIndex = sub;
    to.pResource = dst; to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; to.SubresourceIndex = 0;
    const D3D12_BOX box{(UINT)r.offset.x, (UINT)r.offset.y, 0, (UINT)(r.offset.x + r.extent.width), (UINT)(r.offset.y + r.extent.height), 1};
    sl->list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    for (int i = 0; i < nb; ++i) std::swap(bb[i].Transition.StateBefore, bb[i].Transition.StateAfter);
    if (nb) sl->list->ResourceBarrier(nb, bb);
    if (FAILED(sl->list->Close())) return false;
    ID3D12CommandList* lists[] = {sl->list};
    s.d3d12->ExecuteCommandLists(1, lists);
    sl->at = ++c.value;
    s.d3d12->Signal(c.fence, c.value);
    return true;
}
// One sub-image of a layer: copied into a swapchain of ours (when the game released a new image) and the layer
// pointed at that. False: left as the game sent it.
bool MirrorSubImage(Session& s, XrSwapchainSubImage& sub) {
    XrSwapchainCreateInfo si{};
    uint64_t src = 0;
    int64_t rel = 0;
    {
        std::lock_guard<std::mutex> l(g.mutex);
        auto it = g.swapchains.find(sub.swapchain);
        if (it == g.swapchains.end()) return false;
        const Swapchain& sc = *it->second;
        if (sc.last_image < 0 || (size_t)sc.last_image >= sc.images.size()) return false;
        si = sc.info; src = sc.images[sc.last_image]; rel = sc.release_no;
    }
    const XrRect2Di r = sub.imageRect;
    if (!src || si.sampleCount != 1 || si.faceCount != 1 || r.extent.width < 1 || r.extent.height < 1 || r.offset.x < 0 || r.offset.y < 0 ||
        r.offset.x + r.extent.width > (int32_t)si.width || r.offset.y + r.extent.height > (int32_t)si.height || sub.imageArrayIndex >= si.arraySize)
        return false;
    const FgMirrorKey key{sub.swapchain, r.offset.x, r.offset.y, r.extent.width, r.extent.height, sub.imageArrayIndex};
    auto it = s.mirrors.find(key);
    if (it == s.mirrors.end()) {
        if (s.mirrors.size() >= 16) return false;
        it = s.mirrors.emplace(key, FgMirror{}).first;
    }
    FgMirror& m = it->second;
    if (!OwnSwapchain(s, m.out, si, (uint32_t)r.extent.width, (uint32_t)r.extent.height, "the game's other layers (the presenter's own copy)")) return false;
    if (m.seen != rel || !m.ok) {
        bool copied = false;
        if (s.gfx == Gfx::D3D11) {
            XrCompositionLayerProjectionView v{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            v.subImage = sub;
            copied = FgCopyGameImage(s, v, m.out);
        } else if (s.gfx == Gfx::D3D12) {
            uint32_t idx = 0;
            if (XR_SUCCEEDED(g.next.AcquireSwapchainImage(m.out.sc, nullptr, &idx)) && idx < m.out.images.size()) {
                XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                wi.timeout = kImageWait;
                if (!g.next.WaitSwapchainImage || XR_SUCCEEDED(g.next.WaitSwapchainImage(m.out.sc, &wi)))
                    copied = Copy12(s, (ID3D12Resource*)(uintptr_t)src, sub.imageArrayIndex, r, (ID3D12Resource*)(uintptr_t)m.out.images[idx]);
                g.next.ReleaseSwapchainImage(m.out.sc, nullptr);
                // (released without a copy: its image is not shown - m.ok stays as it was, the layer keeps the game's)
            }
        }
        if (copied) { m.seen = rel; m.ok = true; }
        else if (s.gfx == Gfx::D3D12 && m.ok) m.ok = false; // (an image of ours without content is the newest now)
    }
    m.out.used_at = GetTickCount64();
    if (!m.ok) return false;
    sub.swapchain = m.out.sc;
    sub.imageRect = XrRect2Di{{0, 0}, {r.extent.width, r.extent.height}};
    sub.imageArrayIndex = 0;
    return true;
}
// A frame record on its way to the presenter: every layer but the scene gets our own copies (under g.work)
void MirrorLayers(Session& s, FgFrameRec& rec) {
    if (s.gfx != Gfx::D3D11 && s.gfx != Gfx::D3D12) return;
    int n = 0, kept = 0;
    size_t proj = 0; // (rec.views holds one entry per projection layer, in order)
    for (size_t i = 0; i < rec.layers.size(); ++i) {
        auto* h = const_cast<XrCompositionLayerBaseHeader*>(rec.layers[i]);
        if (h->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            const size_t pi = proj++;
            if ((int)i == rec.scene || pi >= rec.views.size()) continue; // (the scene is shown from the generator's own images)
            for (auto& v : rec.views[pi]) (MirrorSubImage(s, v.subImage) ? n : kept)++;
        } else if (h->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            (MirrorSubImage(s, reinterpret_cast<XrCompositionLayerQuad*>(h)->subImage) ? n : kept)++;
        } else if (h->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
            (MirrorSubImage(s, reinterpret_cast<XrCompositionLayerCylinderKHR*>(h)->subImage) ? n : kept)++;
        } else if (h->type == XR_TYPE_COMPOSITION_LAYER_EQUIRECT_KHR) {
            (MirrorSubImage(s, reinterpret_cast<XrCompositionLayerEquirectKHR*>(h)->subImage) ? n : kept)++;
        } else if (h->type == XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR) {
            (MirrorSubImage(s, reinterpret_cast<XrCompositionLayerEquirect2KHR*>(h)->subImage) ? n : kept)++;
        }
    }
    if (!s.mirror_logged && (n || kept)) {
        s.mirror_logged = true;
        Log("framegen: presenter - the game's other layers are shown from copies of our own (%d this frame, %d left as the game sent them)", n, kept);
    }
}
// the copies of a swapchain the game destroys / all of a session's / those not used for 20 s (under g.work)
void MirrorsDrop(Session& s, XrSwapchain game, bool stale_only) {
    const ULONGLONG now = GetTickCount64();
    for (auto it = s.mirrors.begin(); it != s.mirrors.end();) {
        const bool go = stale_only ? (it->second.out.used_at && now - it->second.out.used_at > 20000) : (!game || it->first.sc == game);
        if (!go) { ++it; continue; }
        if (it->second.out.sc) { SwapchainDied(it->second.out.sc); g.next.DestroySwapchain(it->second.out.sc); }
        it = s.mirrors.erase(it);
    }
}
// The presenter's own copies: with UEVR (its images are in use by the game most of the time); with every game when
// [framegen] presenter_copies=1; never with 0
bool MirrorWanted(const Settings& st) { return st.fg_presenter_copies == 1 || (st.fg_presenter_copies != 0 && UevrInProcess()); }

// Depth boost (a convergence shift): the runtime is
// told each eye's projection shifted by `a` in tangent space (left eye right, right eye left):
// it shows the images shifted the other way - the zero-parallax plane moves, the world's size
// does not. 0 when off (or with an anti-cheat).
float DepthShiftTan() {
    static const bool anticheat = !AntiCheatInProcess().empty();
    const Settings& st = Runtime::Get().Current();
    if (anticheat || !st.openxr) return 0.f;
    return st.depth_boost ? std::clamp(st.depth_shift, 0.f, 1.f) * 0.05f : 0.f; // 3D Strength
}
bool SubmitFix(float k) { return std::fabs(k - 1.f) > 1e-4f || std::fabs(DepthShiftTan()) > 1e-6f; }
void ShiftFov(XrFovf& f, float a) {
    f.angleLeft = std::atan(std::tan(f.angleLeft) + a);
    f.angleRight = std::atan(std::tan(f.angleRight) + a);
}

// Camera: the offset (metres) for poses in `space` (a world-fixed reference space), or false
bool CamOffset(XrSpace space, float o[3]) {
    static const bool anticheat = !AntiCheatInProcess().empty();
    if (anticheat || !Runtime::Get().CameraOffset(Api::OpenXR, o)) return false;
    std::lock_guard<std::mutex> l(g_cam_mx);
    return g_cam_spaces.count(space) != 0;
}
bool CamActive() {
    float o[3];
    static const bool anticheat = !AntiCheatInProcess().empty();
    return !anticheat && Runtime::Get().CameraOffset(Api::OpenXR, o);
}

// 3D Strength / World Scale: the runtime gets the real eye distance back (and Depth boost's shift)
void Narrow(float k, XrCompositionLayerProjectionView* v, uint32_t n) {
    const float a = DepthShiftTan();
    if (std::fabs(a) > 1e-6f)
        for (uint32_t i = 0; i + 1 < n; i += 2) { ShiftFov(v[i].fov, a); ShiftFov(v[i + 1].fov, -a); }
    if (std::fabs(k - 1.f) <= 1e-4f) return;
    for (uint32_t i = 0; i + 1 < n; i += 2) {
        XrVector3f& a = v[i].pose.position;
        XrVector3f& b = v[i + 1].pose.position;
        const XrVector3f c{(a.x + b.x) / 2, (a.y + b.y) / 2, (a.z + b.z) / 2};
        a = XrVector3f{c.x + (a.x - c.x) / k, c.y + (a.y - c.y) / k, c.z + (a.z - c.z) / k};
        b = XrVector3f{c.x + (b.x - c.x) / k, c.y + (b.y - c.y) / k, c.z + (b.z - c.z) / k};
    }
}

// ---- Edge fill ----------------------------------------------------------------
bool FillActive() {
    static const bool anticheat = !AntiCheatInProcess().empty();
    const Settings& st = Runtime::Get().Current();
    return !anticheat && st.openxr && st.fill_mode > 0;
}
uint64_t FillKey(const Session& s, uint32_t view, int what) { return FgKey(s, kFillViewBase + view, what) ^ 0xF111000000000000ull; }
// the scene's view `fov` widened by `deg` on every side (held inside +-72 degrees: towards 90 the
// image's tangent span grows without bound - a 4096x4096 fill image per eye for the same rim)
XrFovf FillFov(const XrFovf& f, float deg) {
    const float m = deg * 3.14159265f / 180.f, lim = 72.f * 3.14159265f / 180.f;
    XrFovf o;
    o.angleLeft = std::max(f.angleLeft - m, -lim);
    o.angleRight = std::min(f.angleRight + m, lim);
    o.angleUp = std::min(f.angleUp + m, lim);
    o.angleDown = std::max(f.angleDown - m, -lim);
    return o;
}
// One view's fill image into our swapchain: the newest captured frame through `wide`.
// (cap_fov: the game's own field of view for the newest captured frame, when that frame is this very one - its
// camera goes to the engine with this request)
bool FillMakeImage(Session& s, uint32_t v, const XrPosef& pose, const XrFovf& wide, int mode, const XrFovf* cap_fov = nullptr) {
    FgOut& o = s.fill.out[v];
    uint32_t idx = 0;
    if (XR_FAILED(g.next.AcquireSwapchainImage(o.sc, nullptr, &idx)) || idx >= o.images.size()) return false;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = kImageWait;
    bool ok = !g.next.WaitSwapchainImage || XR_SUCCEEDED(g.next.WaitSwapchainImage(o.sc, &wi));
    if (ok) {
        const Settings& st = Runtime::Get().Current();
        EyeBatch b;
        b.s = &s;
        b.gfx = s.gfx;
        b.image = o.images[idx];
        b.info = o.info;
        b.d3d12_state = (uint32_t)st.d3d12_state_openxr;
        b.vk_layout = (uint32_t)st.vk_layout_openxr;
        b.n = 1;
        EyeInput& in = b.in[0];
        in = EyeInput{};
        in.key = FillKey(s, v, 1);
        in.eye = (int)v;
        bool srgb = false;
        in.format = FormatOf(s, o.info.format, srgb);
        in.encoded = srgb;
        in.full = true;
        in.has_pose = true;
        in.orientation = ToQuat(pose.orientation);
        in.fov = ToTan(wide);
        in.fg_op = 2;
        in.fg_view = kFillViewBase + v;
        in.fill = (uint32_t)std::clamp(mode, 1, 3);
        if (cap_fov) {
            const FovTan ct = ToTan(*cap_fov);
            in.has_center = kFillCam;
            in.gaze_u = ct.left; in.gaze_v = ct.right; in.center_u = ct.up; in.center_v = ct.down;
        }
        b.vp[0] = Viewport{0, 0, o.info.width, o.info.height};
        b.use[0] = Use{v, XrRect2Di{{0, 0}, {(int32_t)o.info.width, (int32_t)o.info.height}}, 0, 2};
        const bool was = t_in_batch;
        t_in_batch = true;
        RunEyeBatch(b, true);
        t_in_batch = was;
        ok = b.done_any;
    }
    g.next.ReleaseSwapchainImage(o.sc, nullptr);
    return ok;
}
// edge fill's layer: the scene's colour scale / bias with it (a ring of stores: the layer is
// passed to the runtime within the frame it is made for)
const void* FillChain(const void* next) {
    static thread_local std::vector<std::vector<uint8_t>> ring[8];
    static thread_local int pos = 0;
    auto& st = ring[pos++ & 7];
    st.clear();
    return CopyLayerChain(next, st);
}
// The fill layer for `scene` (as it is submitted: `views`), or false. `real`: the game's own
// frame (its fill history gets the poses it was submitted with).

// (4.6.0) Edge fill stands aside, checked once per game frame (xrEndFrame): a VR mod with an edge fill of its own
// puts a projection layer beside its scene whose field of view is wider - only one fill should show, the mod's.
// (A game whose image covers the whole view still gets ours: the runtime turning an older frame with the head
// at a low frame rate uncovers a black edge all the same.)
void FillUpdateNeeded(Session& s, const XrFrameEndInfo* fe, const XrCompositionLayerProjection* scene) {
    if (!fe || !scene || scene->viewCount != 2 || !scene->views) return;
    int why = 0;
    const float tol = 0.5f * 3.14159265f / 180.f;
    auto wider = [&](const XrFovf& a, const XrFovf& b) { // a reaches past b on some side
        return a.angleLeft < b.angleLeft - tol || a.angleRight > b.angleRight + tol || a.angleUp > b.angleUp + tol || a.angleDown < b.angleDown - tol;
    };
    for (uint32_t i = 0; i < fe->layerCount && !why; ++i) {
        const XrCompositionLayerBaseHeader* h = fe->layers[i];
        if (!h || h->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION || h == reinterpret_cast<const XrCompositionLayerBaseHeader*>(scene)) continue;
        auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(h);
        if (p->viewCount == 2 && p->views && (wider(p->views[0].fov, scene->views[0].fov) || wider(p->views[1].fov, scene->views[1].fov))) why = 1;
    }
    s.fill.skip_votes = std::clamp(s.fill.skip_votes + (why ? 1 : -1), 0, 90);
    const bool was = s.fill.skip;
    if (!s.fill.skip && s.fill.skip_votes >= 30) { s.fill.skip = true; s.fill.skip_why = why; }
    else if (s.fill.skip && s.fill.skip_votes == 0) s.fill.skip = false;
    if (s.fill.skip != was)
        Log("openxr: edge fill %s", s.fill.skip ? "stands aside - the VR mod fills the edge itself (one edge fill only: the mod's)"
                                                : "back on - the VR mod's own edge fill is gone");
}

bool FillLayer(XrSession session, const XrCompositionLayerProjection& scene, const XrCompositionLayerProjectionView* views, bool real,
               XrCompositionLayerProjection& layer, XrCompositionLayerProjectionView out[2], int64_t frame = -2) {
    // (stereo only: a quad-view session's projection layers must carry all four views)
    if (scene.viewCount != 2 || !views || (scene.layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT)) return false;
    Session* s = nullptr;
    XrSwapchainCreateInfo app{};
    bool game_image = false;
    {
        std::lock_guard<std::mutex> l(g.mutex);
        s = FindSession(session);
        if (!s || s->fill.skip) return false;
        auto it = g.swapchains.find(views[0].subImage.swapchain);
        game_image = it != g.swapchains.end() && it->second->color;
        if (game_image) app = it->second->info;
    }
    // a generated frame (our own image) or the game's image again: the fill made for the
    // game's newest frame, unchanged (no GPU work)
    if (!game_image || !real) {
        if (!s->fill.have_last) return false;
        out[0] = s->fill.last[0];
        out[1] = s->fill.last[1];
        layer = scene;
        layer.next = FillChain(scene.next);
        layer.layerFlags = 0;
        layer.viewCount = 2;
        layer.views = out;
        return true;
    }
    if (s->fill.captured[0] < 0 || s->fill.captured[1] < 0) { // nothing captured yet
        NVR_LOG_ONCE("openxr: edge fill waits for the game's first captured frame");
        return false;
    }
    {   // (4.6.0) between captures: the last fill, with the pose it was made for (the runtime turns it)
        const int64_t now = frame >= -1 ? frame : (int64_t)g.frame_no - 1;
        if (s->fill.have_last && s->fill.captured[0] != now && s->fill.captured[1] != now) {
            out[0] = s->fill.last[0];
            out[1] = s->fill.last[1];
            layer = scene;
            layer.next = FillChain(scene.next);
            layer.layerFlags = 0;
            layer.viewCount = 2;
            layer.views = out;
            return true;
        }
    }
    EngineApi* eng = LastEngine();
    if (!eng && !FgTestPresenter()) return false;
    const Settings& st = Runtime::Get().Current();
    for (uint32_t v = 0; v < 2; ++v) {
        // the fill history: the pose and fov its frame is shown with - only for an eye captured in
        // this very frame (alternate-eye mods: the other eye's history is an older frame, rendered
        // with its own older pose; given this frame's pose it was turned wrong - the fill jumped)
        // (4.6.3: with the request that makes the fill - FillMakeImage's cap_fov - not in a request of its own)
        const bool this_frame = real && eng && s->fill.captured[v] == (frame >= -1 ? frame : (int64_t)g.frame_no - 1);
        static FillAdapt adapt;
        if (v == 0) adapt.Note(ToQuat(views[0].pose.orientation));
        const XrFovf wide = FillFov(views[v].fov, adapt.Margin(st.fill_margin));
        auto span = [](float a, float b) { return std::tan(b) - std::tan(a); };
        const float sx = span(wide.angleLeft, wide.angleRight) / std::max(1e-4f, span(views[v].fov.angleLeft, views[v].fov.angleRight));
        const float sy = span(wide.angleDown, wide.angleUp) / std::max(1e-4f, span(views[v].fov.angleDown, views[v].fov.angleUp));
        uint32_t w, h;
        FillImageSize((float)views[v].subImage.imageRect.extent.width, (float)views[v].subImage.imageRect.extent.height, sx, sy, w, h);
        {   // (4.6.0) a chain within 12 % of the size wanted is kept: the game's field of view moving by a pixel
            // (836 / 838 / 839 lines in Assassin's Creed II and The Witcher 2) made a new swapchain and engine
            // resources every few seconds - a hitch each time. The fill is a soft extension: a few % is invisible.
            const FgOut& cur = s->fill.out[v];
            // (and the adaptive reach widening on a fast turn draws into the same chain - a little softer - not a new one)
            if (cur.sc && cur.info.format == app.format && w <= cur.info.width * 1.7f && w >= cur.info.width * 0.88f &&
                h <= cur.info.height * 1.7f && h >= cur.info.height * 0.88f) {
                w = cur.info.width;
                h = cur.info.height;
            }
        }
        if (!OwnSwapchain(*s, s->fill.out[v], app, w, h, "edge fill")) return false;
        if (!FillMakeImage(*s, v, views[v].pose, wide, st.fill_mode, this_frame ? &views[v].fov : nullptr) && !FgTestPresenter()) return false;
        out[v] = views[v];
        out[v].next = nullptr;
        out[v].fov = wide;
        out[v].subImage.swapchain = s->fill.out[v].sc;
        out[v].subImage.imageRect = XrRect2Di{{0, 0}, {(int32_t)s->fill.out[v].info.width, (int32_t)s->fill.out[v].info.height}};
        out[v].subImage.imageArrayIndex = 0;
    }
    s->fill.last[0] = out[0];
    s->fill.last[1] = out[1];
    s->fill.have_last = true;
    layer = scene;
    layer.next = FillChain(scene.next);
    layer.layerFlags = 0;
    layer.viewCount = 2;
    layer.views = out;
    if (!s->fill.logged) {
        s->fill.logged = true;
        Log("openxr: edge fill on (%s, %.0f deg on each side) - a layer under the game's", st.fill_mode == 1 ? "edge stretch" :
            st.fill_mode == 2 ? "mirror" : "rim repeat", st.fill_margin);
    }
    return true;
}
// (4.6.3) The scene's views without their outermost half percent, for a frame that carries edge fill's layer
// (the fill's shader begins the fill at the same line, engine fg_shaders.hpp kInset). Many games leave a dark
// or coloured line at their image's edge (lens masks, the other eye's pixels at a shared image's seam, the
// upscaler's border): against black it never showed - with the fill around it, it was a line between the
// picture and the fill. Only numbers change (image rectangle and field of view together: every pixel stays
// where it was); the game's image is not touched and nothing is drawn. A depth image in the view's chain is
// cut the same way (when it is as large as the colour's rectangle).
void FillCropViews(XrCompositionLayerProjectionView* v, uint32_t n, std::vector<std::vector<uint8_t>>& stores) {
    constexpr float kInset = 0.005f;
    for (uint32_t i = 0; i < n; ++i) {
        XrRect2Di& r = v[i].subImage.imageRect;
        const int32_t w = r.extent.width, h = r.extent.height;
        const int32_t dx = (int32_t)std::lround(w * kInset), dy = (int32_t)std::lround(h * kInset);
        if (w < 64 || h < 64 || dx < 1 || dy < 1) continue;
        XrFovf& f = v[i].fov;
        const float tl = std::tan(f.angleLeft), tr = std::tan(f.angleRight), tu = std::tan(f.angleUp), td = std::tan(f.angleDown);
        const float kx = (tr - tl) * dx / w, ky = (tu - td) * dy / h;
        f.angleLeft = std::atan(tl + kx); f.angleRight = std::atan(tr - kx);
        f.angleUp = std::atan(tu - ky); f.angleDown = std::atan(td + ky);
        r.offset.x += dx; r.offset.y += dy; r.extent.width -= 2 * dx; r.extent.height -= 2 * dy;
        // (the depth image first in the view's chain - where games put it: a copy of that one structure, the
        // rest of the chain as it is; deeper in the chain it stays as it is - a 0.5 % wider depth rectangle)
        auto* b = static_cast<const XrBaseInStructure*>(v[i].next);
        if (b && b->type == XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR) {
            stores.emplace_back((const uint8_t*)b, (const uint8_t*)b + sizeof(XrCompositionLayerDepthInfoKHR));
            auto* dc = reinterpret_cast<XrCompositionLayerDepthInfoKHR*>(stores.back().data());
            XrRect2Di& d = dc->subImage.imageRect;
            if (d.extent.width == w && d.extent.height == h) {
                d.offset.x += dx; d.offset.y += dy; d.extent.width -= 2 * dx; d.extent.height -= 2 * dy;
                v[i].next = dc;
            }
        }
    }
}
// The game's scene among `fe`'s layers: the first projection layer of two views
const XrCompositionLayerProjection* FillScene(const XrFrameEndInfo* fe) {
    for (uint32_t i = 0; fe && i < fe->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* h = fe->layers[i];
        if (h && h->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(h);
            if (p->viewCount == 2 && p->views) return p;
        }
    }
    return nullptr;
}

std::atomic<int> g_refused_run{0}; // (frames in a row the runtime refused as PSVR2 Clarity changed them)
// Submits `fe`'s layers at `time` with the scene's views replaced (gen != null:
// a generated frame) and every eye pair narrowed back by k.
XrResult FgSubmit(XrSession session, const XrFrameEndInfo* fe, XrTime time, const XrCompositionLayerProjection* scene,
                  const XrCompositionLayerProjectionView* gen, float k, int counted_as_made = -1) {
    std::vector<const XrCompositionLayerBaseHeader*> layers(fe->layers, fe->layers + fe->layerCount);
    std::vector<XrCompositionLayerProjection> projs;
    std::vector<std::vector<XrCompositionLayerProjectionView>> views;
    projs.reserve(fe->layerCount);
    views.reserve(fe->layerCount);
    const XrCompositionLayerProjection* fill_scene = FillActive() ? (scene ? scene : FillScene(fe)) : nullptr;
    int fill_at = -1; // where the scene sits in `layers` (the fill layer goes under it)
    for (auto& h : layers) {
        if (!h || h->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(h);
        if (!p->views || !p->viewCount) continue;
        if (p == fill_scene) fill_at = (int)(&h - layers.data());
        const bool is_scene = p == scene && gen;
        if (!is_scene && !SubmitFix(k) && !CamActive() && !(FillActive() && p == fill_scene)) continue;
        projs.push_back(*p);
        views.emplace_back(is_scene ? gen : p->views, (is_scene ? gen : p->views) + p->viewCount);
        Narrow(k, views.back().data(), p->viewCount);
        float o[3];
        if (CamOffset(p->space, o)) // Camera: the runtime gets the real poses back
            for (auto& v : views.back()) { v.pose.position.x -= o[0]; v.pose.position.y -= o[1]; v.pose.position.z -= o[2]; }
        projs.back().views = views.back().data();
        h = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projs.back());
    }
    // Camera: quads and cylinders placed in a moved space go back to the real one too
    std::vector<XrCompositionLayerQuad> quads;
    std::vector<XrCompositionLayerCylinderKHR> cyls;
    quads.reserve(fe->layerCount);
    cyls.reserve(fe->layerCount);
    if (CamActive())
        for (auto& h : layers) {
            float o[3];
            if (!h) continue;
            if (h->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                auto* q = reinterpret_cast<const XrCompositionLayerQuad*>(h);
                if (!CamOffset(q->space, o)) continue;
                quads.push_back(*q);
                quads.back().pose.position.x -= o[0]; quads.back().pose.position.y -= o[1]; quads.back().pose.position.z -= o[2];
                h = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quads.back());
            } else if (h->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
                auto* c = reinterpret_cast<const XrCompositionLayerCylinderKHR*>(h);
                if (!CamOffset(c->space, o)) continue;
                cyls.push_back(*c);
                cyls.back().pose.position.x -= o[0]; cyls.back().pose.position.y -= o[1]; cyls.back().pose.position.z -= o[2];
                h = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&cyls.back());
            }
        }
    // Edge fill: under the scene, as the scene is submitted now (views moved / shifted back)
    XrCompositionLayerProjection fill_layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView fill_views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    std::vector<std::vector<uint8_t>> crop_stores;
    if (fill_scene && fill_at >= 0 && layers.size() < 15) {
        auto* sub = reinterpret_cast<const XrCompositionLayerProjection*>(layers[fill_at]);
        const bool made = FillLayer(session, *sub, sub->views, true, fill_layer, fill_views); // (made for the game's images only)
        if (made) {
            // (the scene is one of `projs` here: FillActive() copies it above - its views are ours to change)
            for (size_t i = 0; i < projs.size(); ++i)
                if (reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projs[i]) == layers[fill_at])
                    FillCropViews(views[i].data(), (uint32_t)views[i].size(), crop_stores);
            layers.insert(layers.begin() + fill_at, reinterpret_cast<const XrCompositionLayerBaseHeader*>(&fill_layer));
        }
    }
    XrFrameEndInfo copy = *fe;
    copy.displayTime = time;
    copy.layers = layers.data();
    copy.layerCount = (uint32_t)layers.size();
    const XrResult r = RuntimeEndFrame(session, &copy, counted_as_made >= 0 ? counted_as_made != 0 : gen != nullptr);
    // The runtime refused the frame as we changed it (edge fill's layer, moved poses, a made image):
    // the game's own frame instead - something of ours must never fail the game's xrEndFrame.
    // (Not for a lost session or a frame out of order: those are the game's to hear.)
    if (XR_FAILED(r) && r != XR_ERROR_SESSION_LOST && r != XR_ERROR_INSTANCE_LOST && r != XR_ERROR_SESSION_NOT_RUNNING &&
        r != XR_ERROR_CALL_ORDER_INVALID && r != XR_ERROR_HANDLE_INVALID) {
        static std::atomic<int> told{0};
        if (told.fetch_add(1) < 5) Log("openxr: the runtime refused the frame as " APP_NAME " changed it (0x%X) - the game's own frame instead", (unsigned)r);
        XrFrameEndInfo own = *fe;
        own.displayTime = time;
        const XrResult r2 = RuntimeEndFrame(session, &own, false);
        if (t_presenter) return XR_SUCCEEDED(r2) ? r2 : r; // (the presenter stops on it and the game's loop takes over)
        if (XR_SUCCEEDED(r2)) { g_refused_run = 0; return r2; }
        // (4.7.2) The refused xrEndFrame ended the runtime's frame (PimaxXR, Virtual Desktop and others do: the
        // second try comes back "call order invalid"). The frame is gone - but it was ours that was refused, not
        // the game's: the game hears success, as for a frame the runtime dropped. A game or mod that got the error
        // could stop (UEVR does not expect xrEndFrame to fail). Thirty in a row: something else - the game hears it.
        if (r2 == XR_ERROR_CALL_ORDER_INVALID && g_refused_run.fetch_add(1) < 30) {
            static std::atomic<int> told2{0};
            if (told2.fetch_add(1) < 5) Log("openxr: that refusal ended the runtime's frame - this one frame is dropped, the game goes on");
            return XR_SUCCESS;
        }
        return r;
    }
    if (XR_SUCCEEDED(r)) g_refused_run = 0;
    return r;
}

// A runtime frame for an extra image: the one the game already waited for
// (taken; its next xrBeginFrame waits for its own), else a new one.
// Called with inner_busy set, without f.mx held.
bool FgNextSlot(Session& s, XrSession session, XrFrameState& fs) {
    FgState& f = s.fg;
    {
        std::unique_lock<std::mutex> lk(f.mx);
        const auto wait_ms = std::chrono::milliseconds(std::max<int64_t>(50, f.period * 3 / 1000000));
        if (!f.cv.wait_for(lk, wait_ms, [&] { return !f.app_wait_active; })) return false;
        if (f.waited_unbegun) {
            f.waited_unbegun = false;
            fs = f.waited_fs;
            return true;
        }
    }
    fs = XrFrameState{XR_TYPE_FRAME_STATE};
    
    return XR_SUCCEEDED(g.next.WaitFrame(session, nullptr, &fs));
}

// (4.6.5) Frame generation's own swapchains that nothing has been written to for 20 s are given back: the ones
// of a higher multiplier after the game got lighter (4x needs eight, 2x four), the direct way's two while frames
// are made a frame ahead, and the other way round. Each is three or more eye-sized images of video memory -
// with a 3000 x 3000 eye about 100 MB a swapchain - that stayed for the rest of the session before. (OFXR-Bridge
// 0.4.0 cut its 3x / 4x output buffers for the same reason.) Called from the game's xrEndFrame, where they are
// made too.
void FgSweepOuts(FgState& f, int64_t frame_no) {
    if ((frame_no & 127) != 0) return;
    const ULONGLONG now = GetTickCount64();
    int freed = 0;
    auto sweep = [&](FgOut& o) {
        if (!o.sc || !o.used_at || now - o.used_at < 20000) return;
        SwapchainDied(o.sc);
        g.next.DestroySwapchain(o.sc);
        o.sc = XR_NULL_HANDLE;
        o.images.clear();
        o.used_at = 0;
        ++freed;
    };
    if (!f.pres.running) // (the presenter thread writes these)
        for (auto& o : f.out) sweep(o);
    for (auto& o : f.ahead.real) sweep(o);
    for (auto& row : f.ahead.made)
        for (auto& o : row) sweep(o);
    if (freed) Log("framegen: %d of its swapchains not used for 20 s given back to the runtime (video memory)", freed);
}

// xrEndFrame with frame generation. `m` = frames per game frame.
XrResult FgEndFrame(Session& s, XrSession session, const XrFrameEndInfo* fe, const XrCompositionLayerProjection* scene, int m,
                    float k, int latency) {
    FgState& f = s.fg;
    const XrTime t_app = f.begun_time ? f.begun_time : fe->displayTime;
    const uint32_t nv = std::min<uint32_t>(scene->viewCount, 2);
    // views whose image was captured this frame (both eyes, or alternate-eye games one)
    XrCompositionLayerProjectionView cur[2] = {scene->views[0], scene->views[nv > 1 ? 1 : 0]};
    // engine: the poses the game submitted for the captured frames
    EngineApi* eng = LastEngine();
    for (uint32_t v = 0; v < nv && eng; ++v) {
        if (f.captured_frame[v] < 0) continue;
        EyeInput in;
        in.fg_op = 3;
        in.fg_view = v;
        in.fg_frame = (uint32_t)f.captured_frame[v];
        in.has_pose = true;
        in.orientation = ToQuat(cur[v].pose.orientation);
        in.fov = ToTan(cur[v].fov);
        EyePlan dummy;
        eng->Plan(in, dummy);
    }
    // per eye: its two frames and where the made frame lies between them
    const int64_t n = (int64_t)g.frame_no - 1; // this frame
    bool have_pair = true;
    for (uint32_t v = 0; v < nv; ++v) {
        const int64_t last = f.cap_frame[v][0], prev = f.cap_frame[v][1];
        have_pair = have_pair && prev >= 0 && last > prev && last - prev <= 3 && n - last <= 2;
    }
    // AER mode (per game): every frame shown has both eyes at one moment (fg_aer.hpp)
    const Settings& fst = Runtime::Get().Current();
    // (4.6.3) the eyes' order is looked for in every game: seen half a frame apart, AER mode comes on by itself;
    // the per-game setting turns it on where the mod's poses cannot tell (fg_aer.hpp AerChoose)
    double ofs[2] = {0, 0};
    AerChoice aer_c;
    if (nv == 2) {
        const float ql[4] = {cur[0].pose.orientation.x, cur[0].pose.orientation.y, cur[0].pose.orientation.z, cur[0].pose.orientation.w};
        const float qr[4] = {cur[1].pose.orientation.x, cur[1].pose.orientation.y, cur[1].pose.orientation.z, cur[1].pose.orientation.w};
        f.phase.Track(f.aer);
        if (!f.aer) f.phase.Update(ql, qr);
        aer_c = AerChoose(f.phase, f.aer, fst.fg_aer == 1, fst.fg_aer_swap != 0);
        if (aer_c.why != f.logged_older) {
            f.logged_older = aer_c.why;
            if (aer_c.why || fst.fg_aer == 1) Log("framegen: AER mode - %s", AerWhy(aer_c.why, fst.fg_aer == 1));
        }
        AerOffsets(aer_c.shift, f.aer, aer_c.older, ofs);
        char line[320];
        f.evidence.Note((int)(f.cap_frame[0][0] == n) + (int)(f.cap_frame[1][0] == n));
        if (f.evidence.Line(f.phase, line, sizeof line)) Log("framegen: %s", line);
    }
    const bool aer_mode = aer_c.mode;
    f.aer_auto = aer_c.mode && fst.fg_aer != 1; // (on by itself: the presenter thread stands aside as with the setting)
    // T: the moment of a made frame in game frames (this frame = n); per eye t between its two
    auto eye_t = [&](uint32_t v, float T) {
        const float last = (float)(f.cap_frame[v][0] + ofs[v]), prev = (float)(f.cap_frame[v][1] + ofs[v]), span = last - prev;
        return std::clamp((T - prev) / span, 0.f, 1.f + 1.f / span); // at most one game frame past its newest
    };
    static const bool no_ahead = GetEnvironmentVariableW(L"NVR_TEST_FG_NO_AHEAD", nullptr, 0) > 0;
    // (4.6.5: in AER mode too, from 2x - as OFXR-Bridge 0.4.0's "AER 4X" delivers each frame finished)
    const bool ahead_wanted = have_pair && m >= 2 && m <= 4 && nv == 2 && latency != 1 && !no_ahead && !f.ahead.off && !f.pres.running;
    FgSweepOuts(f, n);
    bool ok_scene = true;
    for (uint32_t v = 0; v < nv; ++v) {
        XrSwapchainCreateInfo app_info{};
        bool known = false;
        {
            std::lock_guard<std::mutex> l(g.mutex);
            auto it = g.swapchains.find(cur[v].subImage.swapchain);
            if (it != g.swapchains.end()) { app_info = it->second->info; known = true; }
        }
        // (frames made a frame ahead have swapchains of their own: none of these then)
        if (!known || (!ahead_wanted && !FgEnsureOut(s, v, app_info, (uint32_t)cur[v].subImage.imageRect.extent.width,
                                                     (uint32_t)cur[v].subImage.imageRect.extent.height)))
            ok_scene = false;
    }
    auto generated_views = [&](float T, XrCompositionLayerProjectionView* out, bool keep_newest = false, XrTime when = 0) -> bool {
        bool made = true;
        // the camera at the moment it is shown (both eyes, or neither)
        Quat disp[2];
        bool have_disp = false;
        if (nv == 2 && when > 0) {
            Quat ref[2];
            for (uint32_t v = 0; v < 2; ++v)
                ref[v] = SlerpQ(ToQuat(f.cap_pose[v][1].orientation), ToQuat(f.cap_pose[v][0].orientation), eye_t(v, T));
            have_disp = DisplayOrientation(session, scene->space, when, ref, disp);
        }
        for (uint32_t v = 0; v < nv; ++v) {
            const float t = eye_t(v, T);
            out[v] = cur[v];
            if (keep_newest && std::fabs(t - 1.f) < 1e-3f) continue; // this eye's newest frame: the game's own view
            out[v].next = nullptr; // no depth for a made frame
            const XrPosef& A = f.cap_pose[v][1];
            const XrPosef& B = f.cap_pose[v][0];
            const Quat qa = ToQuat(A.orientation), qb = ToQuat(B.orientation);
            const Quat q = have_disp ? disp[v] : SlerpQ(qa, qb, t);
            out[v].pose.orientation = XrQuaternionf{q.x, q.y, q.z, q.w};
            const XrVector3f& pa = A.position;
            const XrVector3f& pb = B.position;
            out[v].pose.position = XrVector3f{pa.x + (pb.x - pa.x) * t, pa.y + (pb.y - pa.y) * t, pa.z + (pb.z - pa.z) * t};
            out[v].subImage.swapchain = f.out[v].sc;
            out[v].subImage.imageRect = XrRect2Di{{0, 0}, {(int32_t)f.out[v].info.width, (int32_t)f.out[v].info.height}};
            out[v].subImage.imageArrayIndex = 0;
            made = (FgMakeImage(s, v, t, q, cur[v].fov) || FgTestPresenter()) && made;
        }
        return made;
    };
    // (4.6.3) A frame ahead - "Smooth" frame generation in the game's loop (UEVR, Luke Ross' mods; not AER mode,
    // not low latency). Before, the frame between the last two game frames was made from the game's newest
    // frame at its very xrEndFrame, while the GPU was still drawing that frame: it and the game's frame went to
    // the runtime with their GPU work outstanding, a headset frame apart. Whenever the game's frame takes the
    // GPU longer than one headset frame (every game that needs frame generation) both were ready at the same
    // refresh: the runtime showed the newest, the made frame never appeared or came late - no smoother, and a
    // faint second image. Now game frame N makes its in-between frames and a copy of itself into swapchains of
    // their own and leaves them for game frame N + 1 to show, finished by then; it shows what frame N - 1
    // left. One game frame more delay (as OFXR-Bridge's buffered delivery pays); "Low latency" keeps the
    // direct way.
    FgAhead& ah = f.ahead;
    if (ahead_wanted && ok_scene) {
        if (!ah.logged) { ah.logged = true; Log("framegen: frames are made one game frame ahead and shown finished, in order (the game's loop)"); }
        // (4.6.5) AER mode from 2x up: its frames were made at the game's xrEndFrame from the eye image the GPU was
        // still drawing and sent a headset frame apart - the first of them was never finished in time, so of
        // "two frames per game frame" one was shown and the other dropped or late (judder, and no smoother than
        // 1x). They are made a game frame ahead now like the others: every frame shown has both eyes at one
        // moment and is finished when its turn comes.
        if (aer_mode && !ah.logged_aer) { ah.logged_aer = true; Log("framegen: AER mode - its frames too are made one game frame ahead (%dx)", m); }
        double aer_last[2] = {f.cap_frame[0][0] + ofs[0], f.cap_frame[1][0] + ofs[1]};
        const float aer_t1 = aer_mode ? (float)(AerEnd(aer_last, false) - (double)(n - 1)) : 1.f; // (the last of this cycle's frames, as below)
        // Both eyes' cameras at one moment T. The eyes' own frames are half a game frame apart in AER mode, so each
        // eye's camera between its own two frames is a little off the other's wherever the head's turn is not
        // even: there both get the mean of the two (the right eye's with the displays' cant, from the runtime),
        // and at the moment one eye's newest frame was drawn, that eye's own camera decides.
        Quat cant{0, 0, 0, 1};
        const bool have_cant = aer_mode && EyeCant(session, scene->space, t_app, cant);
        auto moment = [&](float T, Quat out[2]) {
            float t[2];
            for (uint32_t v = 0; v < 2; ++v) {
                t[v] = eye_t(v, T);
                out[v] = SlerpQ(ToQuat(f.cap_pose[v][1].orientation), ToQuat(f.cap_pose[v][0].orientation), t[v]);
            }
            if (!have_cant) return;
            if (std::fabs(t[0] - 1.f) < 1e-3f) { out[1] = Normalize(Mul(out[0], cant)); return; }
            if (std::fabs(t[1] - 1.f) < 1e-3f) { out[0] = Normalize(Mul(out[1], Conj(cant))); return; }
            Quat h = Mul(out[1], Conj(cant)); // (the left eye's camera as the right eye's frames have it)
            if (out[0].x * h.x + out[0].y * h.y + out[0].z * h.z + out[0].w * h.w < 0) h = Quat{-h.x, -h.y, -h.z, -h.w};
            out[0] = Normalize(Quat{out[0].x + h.x, out[0].y + h.y, out[0].z + h.z, out[0].w + h.w});
            out[1] = Normalize(Mul(out[0], cant));
        };
        XrResult result = XR_SUCCESS;
        bool shown = false;
        // 1. show what the last game frame left (each swapchain's last released image)
        if (ah.ok && ah.frame == n - 1 && ah.n == m - 1 && ah.aer == aer_mode) {
            shown = true;
            for (int j = 0; j < m; ++j) {
                XrTime when = t_app;
                bool render = f.begun_render;
                if (j > 0) {
                    XrFrameState fs{XR_TYPE_FRAME_STATE};
                    if (!FgNextSlot(s, session, fs)) {
                        if (!f.logged_skip) { f.logged_skip = true; Log("framegen: no runtime frame for an extra image (the game's frame calls overlap) - skipped"); }
                        break;
                    }
                    XrResult nvr_b;
                    { nvr_b = g.next.BeginFrame(session, nullptr); }
                    if (XR_FAILED(nvr_b)) break;
                    when = fs.predictedDisplayTime;
                    render = fs.shouldRender;
                }
                XrResult r;
                if (!render) {
                    XrFrameEndInfo empty = *fe;
                    empty.layerCount = 0;
                    empty.displayTime = when;
                    r = g.next.EndFrame(session, &empty);
                } else {
                    XrCompositionLayerProjectionView av[2] = {ah.views[j][0], ah.views[j][1]};
                    const bool counted = j < m - 1 || ah.aer; // (AER mode: the last one too is a made frame)
                    r = FgSubmit(session, fe, when, scene, av, k, counted ? 1 : 0);
                    if (counted) ++f.generated;
                }
                if (j == 0) result = r;
                ++f.submitted;
                if (XR_FAILED(r)) break;
            }
        }
        // 2. what this game frame leaves for the next one: written after the frames above were handed over
        ah.ok = false;
        ah.frame = n;
        bool ok = true;
        for (uint32_t v = 0; v < 2 && ok; ++v) {
            XrSwapchainCreateInfo app_info{};
            {
                std::lock_guard<std::mutex> l(g.mutex);
                auto it = g.swapchains.find(cur[v].subImage.swapchain);
                ok = it != g.swapchains.end();
                if (ok) app_info = it->second->info;
            }
            const uint32_t w = (uint32_t)cur[v].subImage.imageRect.extent.width, h = (uint32_t)cur[v].subImage.imageRect.extent.height;
            ok = ok && OwnSwapchain(s, ah.real[v], app_info, w, h, "frames made ahead");
            for (int i = 0; i < m - 1 && ok; ++i) ok = OwnSwapchain(s, ah.made[i][v], app_info, w, h, "frames made ahead");
        }
        if (!ok) {
            ah.off = true;
            Log("framegen: the runtime gave no further swapchains - frames are made the direct way (not a frame ahead)");
        }
        auto ours = [&](XrCompositionLayerProjectionView& o, const FgOut& sc) {
            o.next = nullptr; // (no depth for an image of ours)
            o.subImage.swapchain = sc.sc;
            o.subImage.imageRect = XrRect2Di{{0, 0}, {(int32_t)sc.info.width, (int32_t)sc.info.height}};
            o.subImage.imageArrayIndex = 0;
        };
        for (int i = 1; i < m && ok; ++i) {
            const float T = (float)(n - 1) + (aer_mode ? aer_t1 - (float)(m - i) / m : (float)i / m);
            Quat qm[2];
            moment(T, qm);
            for (uint32_t v = 0; v < 2 && ok; ++v) {
                const float t = eye_t(v, T);
                XrCompositionLayerProjectionView& o = ah.views[i - 1][v];
                o = cur[v];
                const XrPosef& A = f.cap_pose[v][1];
                const XrPosef& B = f.cap_pose[v][0];
                const Quat q = qm[v];
                o.pose.orientation = XrQuaternionf{q.x, q.y, q.z, q.w};
                o.pose.position = XrVector3f{A.position.x + (B.position.x - A.position.x) * t, A.position.y + (B.position.y - A.position.y) * t,
                                             A.position.z + (B.position.z - A.position.z) * t};
                ours(o, ah.made[i - 1][v]);
                ok = FgMakeImage(s, v, t, q, cur[v].fov, -1, -1, &ah.made[i - 1][v]) || FgTestPresenter();
            }
        }
        Quat ql[2];
        moment((float)(n - 1) + aer_t1, ql);
        for (uint32_t v = 0; v < 2 && ok; ++v) { // the game frame itself, as it is (its own pose)
            XrCompositionLayerProjectionView& o = ah.views[m - 1][v];
            o = cur[v];
            ours(o, ah.real[v]);
            // (AER mode: the cycle's last frame - the eye whose newest image is of that very moment as it is,
            // the other eye made for it)
            const float t = aer_mode ? eye_t(v, (float)(n - 1) + aer_t1) : 1.f;
            if (aer_mode && std::fabs(t - 1.f) >= 1e-3f) {
                const XrPosef& A = f.cap_pose[v][1];
                const XrPosef& B = f.cap_pose[v][0];
                const Quat q = ql[v];
                o.pose.orientation = XrQuaternionf{q.x, q.y, q.z, q.w};
                o.pose.position = XrVector3f{A.position.x + (B.position.x - A.position.x) * t, A.position.y + (B.position.y - A.position.y) * t,
                                             A.position.z + (B.position.z - A.position.z) * t};
                ok = FgMakeImage(s, v, t, q, cur[v].fov, -1, -1, &ah.real[v]) || FgTestPresenter();
                continue;
            }
            // (Direct3D 11: copied on the game's device from the image it released last - that is the eye's newest
            // captured frame; else through the engine, pixel for pixel)
            ok = FgCopyGameImage(s, cur[v], ah.real[v]) ||
                 FgMakeImage(s, v, 1.f, ToQuat(cur[v].pose.orientation), cur[v].fov, f.cap_frame[v][0], -1, &ah.real[v]) || FgTestPresenter();
        }
        if (ok) { ah.ok = true; ah.n = m - 1; ah.aer = aer_mode; }
        else if (!ah.off) NVR_LOG_ONCE("framegen: a frame could not be made ahead (the engine busy) - the game's own frames are shown until it can");
        if (!shown) { // nothing left by the last game frame (the first one, a hitch): the game's own frame
            result = FgSubmit(session, fe, t_app, nullptr, nullptr, k);
            ++f.submitted;
        } else if (FillActive()) {
            // edge fill for the frames shown next time: made now, from this game frame's own views (shown, they
            // find it finished - and it belongs to the very frame they show)
            XrCompositionLayerProjectionView sv[2] = {scene->views[0], scene->views[1]};
            Narrow(k, sv, 2);
            float co[3];
            if (CamOffset(scene->space, co))
                for (auto& v : sv) { v.pose.position.x -= co[0]; v.pose.position.y -= co[1]; v.pose.position.z -= co[2]; }
            XrCompositionLayerProjection fl{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
            XrCompositionLayerProjectionView fv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
            FillLayer(session, *scene, sv, true, fl, fv, n);
        }
        for (uint32_t v = 0; v < nv; ++v) {
            f.prev_pose[v] = cur[v].pose;
            f.prev_fov[v] = cur[v].fov;
        }
        f.have_prev = true;
        const ULONGLONG now = GetTickCount64();
        if (!f.fps_t0) { f.fps_t0 = now; f.fps_n0 = f.submitted; }
        if (now - f.fps_t0 >= 1000) {
            f.out_fps = (float)(f.submitted - f.fps_n0) * 1000.f / (float)(now - f.fps_t0);
            f.fps_t0 = now;
            f.fps_n0 = f.submitted;
        }
        return result;
    }
    // the frames of this cycle, in display order: (t, generated)
    std::vector<std::pair<float, bool>> order;
    float aer_end = 0.f;
    if (aer_mode && ok_scene && have_pair) {
        double last[2] = {f.cap_frame[0][0] + ofs[0], f.cap_frame[1][0] + ofs[1]};
        aer_end = (float)(AerEnd(last, latency == 1) - (double)(n - 1)); // in the t units below: T = n - 1 + t
        for (int i = 0; i < std::max(m, 1); ++i) order.push_back({aer_end - (float)(std::max(m, 1) - 1 - i) / std::max(m, 1), true});
    } else if (!ok_scene || !have_pair || m < 2) order.push_back({1.f, false});
    else if (latency == 1) {
        order.push_back({1.f, false});
        for (int i = 1; i < m; ++i) order.push_back({1.f + (float)i / m, true});
    } else {
        for (int i = 1; i < m; ++i) order.push_back({(float)i / m, true});
        order.push_back({1.f, false});
    }
    XrResult result = XR_SUCCESS;
    XrCompositionLayerProjectionView gv[2];
    for (size_t j = 0; j < order.size(); ++j) {
        const auto [t, gen] = order[j];
        XrTime when = t_app;
        bool render = f.begun_render;
        if (j > 0) {
            XrFrameState fs{XR_TYPE_FRAME_STATE};
            if (!FgNextSlot(s, session, fs)) {
                if (!f.logged_skip) { f.logged_skip = true; Log("framegen: no runtime frame for an extra image (the game's frame calls overlap) - skipped"); }
                break;
            }
            XrResult nvr_b;
            { nvr_b = g.next.BeginFrame(session, nullptr); }
            if (XR_FAILED(nvr_b)) break;
            when = fs.predictedDisplayTime;
            render = fs.shouldRender;
        }
        XrResult r;
        if (!render) {
            XrFrameEndInfo empty = *fe;
            empty.layerCount = 0;
            empty.displayTime = when;
            r = g.next.EndFrame(session, &empty);
        } else if (gen && generated_views((float)(n - 1) + t, gv, aer_mode && j + 1 == order.size(), when)) {
            r = FgSubmit(session, fe, when, scene, gv, k);
            ++f.generated;
        } else {
            r = FgSubmit(session, fe, when, nullptr, nullptr, k); // the game's own frame
        }
        if (j == 0) result = r;
        ++f.submitted;
        if (XR_FAILED(r)) break;
    }
    // this frame is frame A of the next pair
    for (uint32_t v = 0; v < nv; ++v) {
        f.prev_pose[v] = cur[v].pose;
        f.prev_fov[v] = cur[v].fov;
    }
    f.have_prev = true;
    const ULONGLONG now = GetTickCount64();
    if (!f.fps_t0) { f.fps_t0 = now; f.fps_n0 = f.submitted; }
    if (now - f.fps_t0 >= 1000) {
        f.out_fps = (float)(f.submitted - f.fps_n0) * 1000.f / (float)(now - f.fps_t0);
        f.fps_t0 = now;
        f.fps_n0 = f.submitted;
    }
    return result;
}

// ---------------------------------------------------------------------------
// frame generation's presenter (see FgPresenter)
// ---------------------------------------------------------------------------
bool PresenterWanted(Session& s, const Settings& st) {
    if (!st.fg_presenter || (s.gfx != Gfx::D3D11 && s.gfx != Gfx::D3D12)) return false;
    if (s.fg.pres.abandoned) return false; // (its thread never came back: the session's own object is still in its hands)
    // (4.6.0) UEVR: it shares the game's device and its frame with its own threads - the presenter thread calling
    // xrEndFrame beside it was refused and then crashed FF7 Remake. Frame generation runs in the game's loop there.
    // (4.7.3) On beside UEVR again ([framegen] presenter_uevr=0: the game's loop): the presenter paces the headset's
    // frames beside the game as OFXR-Bridge's delivery thread does. What stopped FF7 Remake in 4.6.0 is dealt with:
    // the game's other layers go to the runtime as copies of our own (MirrorLayers), its xrEndFrame runs under the
    // Direct3D 11 device's lock (4.7.4: taken back - it deadlocked), a frame the runtime refuses turns the presenter off for
    // the session without the game hearing of it. (4.7.5) A stop or freeze in its first 45 s, or the hang watchdog, turns it
    // off for that game from then on (crash_guard.hpp).
    if (UevrInProcess() && !st.fg_uevr_presenter) return false;
    if (s.fg.pres.disabled) return false; // (it failed twice in this session: frame generation in the game's loop)
    if (!FgEnabled(s, st) || st.fg_aer == 1 || s.fg.aer || s.fg.aer_auto) return false; // (alternate-eye games: in the game's loop)
    // (an alternate-eye game seen within the last 5 s: not yet - a game that looks like one only now and then
    // must not start and stop the presenter every second, 4.5.4)
    if (s.fg.aer_seen && GetTickCount64() - s.fg.aer_seen < 5000) return false;
    if (RealVrInProcess()) return false; // (Luke Ross' mods pace their own frames)
    return true;
}

std::shared_ptr<FgFrameRec> CopyFrame(const XrFrameEndInfo* fe, const XrCompositionLayerProjection* scene, float k) {
    auto r = std::make_shared<FgFrameRec>();
    r->fe = *fe;
    r->fe.next = nullptr;
    r->k = k;
    r->blobs.reserve(fe->layerCount);
    r->views.reserve(fe->layerCount);
    for (uint32_t i = 0; i < fe->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* h = fe->layers[i];
        if (!h) continue;
        size_t sz = 0;
        switch (h->type) {
        case XR_TYPE_COMPOSITION_LAYER_PROJECTION: sz = sizeof(XrCompositionLayerProjection); break;
        case XR_TYPE_COMPOSITION_LAYER_QUAD: sz = sizeof(XrCompositionLayerQuad); break;
        case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR: sz = sizeof(XrCompositionLayerCylinderKHR); break;
        case XR_TYPE_COMPOSITION_LAYER_EQUIRECT_KHR: sz = sizeof(XrCompositionLayerEquirectKHR); break;
        case XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR: sz = sizeof(XrCompositionLayerEquirect2KHR); break;
        case XR_TYPE_COMPOSITION_LAYER_CUBE_KHR: sz = sizeof(XrCompositionLayerCubeKHR); break;
        default: NVR_LOG_ONCE("framegen: a layer of type %d is left out while frame generation's presenter runs", (int)h->type); continue;
        }
        r->blobs.emplace_back((const uint8_t*)h, (const uint8_t*)h + sz);
        auto* c = (XrCompositionLayerBaseHeader*)r->blobs.back().data();
        c->next = CopyLayerChain(h->next, r->ext); // (colour scale / bias kept: fades)
        if (h->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            auto* src = (const XrCompositionLayerProjection*)h;
            r->views.emplace_back(src->views, src->views + src->viewCount);
            for (auto& v : r->views.back()) v.next = nullptr; // (depth is not passed on: the runtime's own copy of it is gone by then)
            ((XrCompositionLayerProjection*)c)->views = r->views.back().data();
            if (src == scene) r->scene = (int)r->blobs.size() - 1;
        }
    }
    for (auto& b : r->blobs) r->layers.push_back((const XrCompositionLayerBaseHeader*)b.data());
    r->fe.layers = r->layers.data();
    r->fe.layerCount = (uint32_t)r->layers.size();
    return r;
}

// The second largest of the last (up to 16) values
double RecentHigh(const double* v, int n) {
    n = std::min(n, 16);
    double a = 0, b = 0;
    for (int i = 0; i < n; ++i) {
        if (v[i] > a) { b = a; a = v[i]; }
        else if (v[i] > b) b = v[i];
    }
    return n > 1 ? b : a;
}
// a game at the headset's rate needs no made frames (and no delay)
bool VariableKeepsUp(const FgPresenter& P, XrDuration Pd) { return P.gap_ns > 0 && P.gap_ns < (double)Pd * 1.04; }
// Variable frame generation: how far behind the headset's moment the shown moment lies. The pair around it must be in hand:
// when a game frame arrives (the first headset frame the GPU is done with it), the moment shown is just reaching the frame
// before it - so the time from one frame's start until the next is in hand: its lag and one game frame interval. (With the
// lag alone the moment was past the pair as soon as the pair came: most made frames were never shown.) Low latency: a frame
// carried on ahead of the newest instead, at most half an interval.
double VariableDelay(const FgPresenter& P, XrDuration Pd, bool low_latency, int cap = 0) {
    const double gap = std::max(P.gap_hi, (double)Pd);
    const double lag = P.lag_hi > 0 ? P.lag_hi : (double)Pd + gap; // (before any is measured: an estimate)
    if (VariableKeepsUp(P, Pd)) return lag;
    if (low_latency) return std::max((double)Pd * 0.5, lag - 0.5 * gap);
    // (and the first made frame of a pair must be asked for in time: sooner than its older frame is shown, if need be)
    const double sooner = cap >= 2 && P.made_n >= 4 ? std::clamp((P.made_late + 2.0) * (double)Pd - gap / cap, 0.0, 0.5 * gap) : 0.0;
    return (P.need_hi > 0 ? P.need_hi : lag + gap) + sooner;
}
// How long the GPU works on one made frame (both eyes), about
double MadeNs(const FgPresenter& P) { return std::clamp((P.made_late + 1.0) * 8e6, 0.0, 30e6); }
// Is the GPU done with the last made frame (both eyes)?
bool FgMadeReady() {
    EngineApi* eng = LastEngine();
    if (!eng) return true;
    for (uint32_t v = 0; v < 2; ++v) {
        EyeInput in;
        in.fg_op = 4;
        in.fg_view = v;
        in.fill = 64;
        EyePlan none;
        if (!eng->Plan(in, none)) return false;
    }
    return true;
}
// Is the GPU done with this game frame's captured images?
bool FgRecReady(FgFrameRec& r) {
    if (r.ready.load(std::memory_order_acquire)) return true;
    EngineApi* eng = LastEngine();
    if (!eng) return true;
    for (uint32_t v = 0; v < 2; ++v) {
        if (r.frame[v] < 0) continue;
        EyeInput in;
        in.fg_op = 4;
        in.fg_view = v;
        in.fg_frame = (uint32_t)r.frame[v];
        EyePlan none;
        if (!eng->Plan(in, none)) return false;
    }
    r.ready.store(true, std::memory_order_release);
    return true;
}
// about half a millisecond (Sleep(1) can be 15 of them)
void ShortWait() {
    static thread_local HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    LARGE_INTEGER due;
    due.QuadPart = -5000;
    if (t && SetWaitableTimer(t, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(t, 20);
    else Sleep(1);
}

// The presenter had no new game frame in time (repeated frames, 3 within 2 s): the game may run one frame
// ahead for a while (more room, a little more latency); then the lowest latency is tried again -
// after a longer while each time it ran short again right away (20 s, 40 s ... 5 min)
void PresenterRanShort(FgPresenter& P) {
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> l(P.mx);
    if (P.depth >= 2) return;
    // one late frame is a hiccup (a switch, a loading spike); three within 2 s: the game needs the room
    P.late.push_back(now);
    while (!P.late.empty() && now - P.late.front() > 2000) P.late.pop_front();
    if (P.late.size() < 3) return;
    P.late.clear();
    if (P.depth_tried_at && now - P.depth_tried_at < 3000) P.depth_back_ms = std::min<ULONGLONG>(P.depth_back_ms * 2, 300000);
    else if (now - P.depth_tried_at > 600000) P.depth_back_ms = 20000;
    P.depth = 2;
    P.depth_until = now + P.depth_back_ms;
    static int told = 0;
    if (told < 6) { ++told; Log("framegen: presenter - a game frame came late; the game may run one frame ahead for %llu s", (unsigned long long)(P.depth_back_ms / 1000)); }
}
void PresenterDepthTick(FgPresenter& P) { // (under P.mx)
    if (P.depth >= 2 && GetTickCount64() >= P.depth_until) {
        P.depth = 1;
        P.depth_tried_at = GetTickCount64();
    }
}
void PresenterLoopBody(Session* s, XrSession session, XrFrameState first, bool have_first);
void PresenterLoop(Session* s, XrSession session, XrFrameState first, bool have_first) {
    try {
        PresenterLoopBody(s, session, first, have_first);
    } catch (...) { // (never out of the thread: that would end the game)
        GuardFailed("frame generation's presenter", "an error inside it");
        FgPresenter& P = s->fg.pres;
        std::lock_guard<std::mutex> l(P.mx);
        P.fail = XR_ERROR_RUNTIME_FAILURE;
        P.cv.notify_all();
    }
}
void PresenterLoopBody(Session* s, XrSession session, XrFrameState first, bool have_first) {
    FgPresenter& P = s->fg.pres;
    FgState& f = s->fg;
    struct WdOn { // (says when this thread is through)
        FgPresenter& P;
        explicit WdOn(FgPresenter& p) : P(p) {}
        ~WdOn() {
            std::lock_guard<std::mutex> l(P.mx);
            P.exited = true;
            P.cv.notify_all();
        }
    } wd_on(P);
    t_presenter = true;
    std::shared_ptr<FgFrameRec> prev, cur;
    int steps = 0, step = 0;
    bool cur_ahead = false; // (low latency, decided per game frame)
    bool var_pair = false, var_real_shown = false; // (variable: a pair to make frames from; its newer frame shown)
    bool var_prev_shown = false;                   // (...its older frame shown)
    int var_n = 1;                                 // (...the next picture of the pair: 1 .. cap - 1 made, cap its newer frame)
    // (...a made frame asked for ahead of its moment and kept in the engine until then: how long the GPU takes for it no
    // longer shows in the picture's rhythm, and the game's own device never waits for it)
    struct Asked { bool has = false, ready = false; int n = 0; int64_t from = -1, pair = -1; XrCompositionLayerProjectionView gv[2]; } asked;
    // (...a game frame's picture in our swapchains, not released yet: it goes before a made frame asked for sooner than it is shown)
    struct Held { bool has = false; int64_t frame = -1; XrSwapchain sc[2] = {}; XrCompositionLayerProjectionView gv[2]; } held;
    auto let_go = [&] {
        if (!held.has) return;
        held.has = false;
        for (int v = 0; v < 2; ++v)
            if (f.out[v].sc == held.sc[v]) g.next.ReleaseSwapchainImage(held.sc[v], nullptr); // (not when made anew meanwhile)
    };
    XrTime var_seen_t = 0;                         // (...the last finished game frame's start)
    ULONGLONG var_log_at = 0;
    uint64_t var_log_made = 0, var_log_real = 0, var_log_held = 0;
    auto span_ok = [](const std::shared_ptr<FgFrameRec>& a, const std::shared_ptr<FgFrameRec>& b) { return a && b && a->t > b->t && a->t - b->t < 1500000000; };
    bool held_run = false;  // (the last frame shown was a repeat)
    int held_queued = 0;    // (repeats in a row while a newer game frame waits)
    bool consumed_cur = true;
    XrCompositionLayerProjectionView last[2];
    bool have_last = false;
    auto done_with_pair = [&] {
        if (consumed_cur) return;
        consumed_cur = true;
        std::lock_guard<std::mutex> l(P.mx);
        ++P.consumed;
        P.cv.notify_all();
    };
    struct LetGo { // (nothing of ours stays acquired when this thread is through)
        decltype(let_go)& f;
        ~LetGo() { f(); }
    } let_go_at_end{let_go};
    while (!P.stop) {
        XrFrameState fs{XR_TYPE_FRAME_STATE};
        XrResult r = XR_SUCCESS;
        if (have_first) { fs = first; have_first = false; } // the runtime frame already waited for when it started
        else {
            CallTrace trace_("presenter: runtime xrWaitFrame");
            // (a runtime may hold xrWaitFrame long: not counted)
            r = g.next.WaitFrame(session, nullptr, &fs);
        }
        if (XR_SUCCEEDED(r)) { r = g.next.BeginFrame(session, nullptr); }
        if (XR_FAILED(r)) {
            Log("framegen: presenter - the runtime's frame calls failed (0x%X); the game gets it", (unsigned)r);
            std::lock_guard<std::mutex> l(P.mx);
            P.fail = r;
            P.cv.notify_all();
            break;
        }
        if (fs.predictedDisplayPeriod > 0) HeadsetPeriod(*s, session, fs.predictedDisplayPeriod);
        const Settings& st = Runtime::Get().Current();
        const int m = std::clamp(FgMultiplier(*s, st), 2, 4);
        // Adaptive: variable frame generation - the game at its own full rate, never held to the
        // headset's rate / 2 or / 3 (a 70 fps game on a 90 Hz headset stays at 70, 20 frames a
        // second are made between); 2x / 3x / 4x: the game at that fraction of the refresh rate
        const bool variable = FgMode(st) == 3;
        const XrDuration var_Pd = s->fg.period > 0 ? s->fg.period : (fs.predictedDisplayPeriod > 0 ? fs.predictedDisplayPeriod : 11111111);
        const bool var_low = st.fg_latency == 1;
        if (variable) { // the game frames the GPU has finished since the last headset frame
            std::deque<std::shared_ptr<FgFrameRec>> waiting;
            {
                std::lock_guard<std::mutex> l(P.mx);
                waiting = P.queue;
            }
            for (auto& rec : waiting) {
                if (rec->seen) continue;
                const int64_t q = Qpc();
                if (!rec->asked) rec->asked = q;
                if (!FgRecReady(*rec) && q - rec->asked < 20000000) break; // (2 s without an answer: the engine is gone - shown as it is)
                rec->seen = true;
                std::lock_guard<std::mutex> l(P.mx);
                const double gap = (double)(rec->t - var_seen_t), lag = (double)(fs.predictedDisplayTime - rec->t);
                if (var_seen_t > 0 && gap > 0 && gap < 1.5e9) {
                    P.gap_ns = P.gap_ns <= 0 ? gap : P.gap_ns * 0.9 + gap * 0.1;
                    P.gaps[P.gap_n++ & 15] = gap;
                    P.gap_hi = RecentHigh(P.gaps, P.gap_n);
                    if (lag > 0 && lag < 1.5e9) {
                        P.needs[P.need_n++ & 15] = lag + gap;
                        P.need_hi = RecentHigh(P.needs, P.need_n);
                    }
                }
                if (rec->t > 0 && lag > 0 && lag < 1.5e9) {
                    P.lags[P.lag_n++ & 15] = lag;
                    P.lag_hi = RecentHigh(P.lags, P.lag_n);
                }
                var_seen_t = rec->t;
            }
        }
        std::shared_ptr<FgFrameRec> next;
        {
            std::lock_guard<std::mutex> l(P.mx);
            P.fs = fs;
            P.fs_qpc = Qpc();
            P.have_fs = true;
            P.m = m;
            P.variable = variable;
            bool take = !P.queue.empty() && (!cur || step >= steps);
            if (variable) {
                // the shown moment follows the headset's clock at a steady distance; that distance changes gently (the
                // picture runs a little slower or faster for a moment), all at once only when it is far off
                const double want = VariableDelay(P, var_Pd, var_low, std::clamp(FgCapFor(st), 2, FgPacer::kMax)), off = want - P.delay;
                if (P.delay <= 0 || std::fabs(off) > std::max(1.5 * P.gap_hi, 4.0 * (double)var_Pd)) P.delay = want;
                else P.delay += std::clamp(off, -0.04 * (double)var_Pd, 0.15 * (double)var_Pd);
                // the next pair once this one's time is over: the moment has reached its newer frame
                const bool here = !P.queue.empty() && P.queue.front()->seen;
                take = here && (!cur || cur->scene < 0 || !var_pair || var_low || VariableKeepsUp(P, var_Pd) ||
                                (double)fs.predictedDisplayTime - P.delay >= (double)cur->t - 0.5 * (double)var_Pd);
                // (a made frame of this pair that is a little late is shown first)
                if (take && cur && var_pair && asked.has && asked.pair == cur->frame[0] && P.capture_waiting == 0 &&
                    (double)fs.predictedDisplayTime - P.delay < (double)cur->t + 0.9 * (double)var_Pd)
                    take = false;
                else if (here && !take && (P.capture_waiting > 0 || (P.queue.size() > 1 && P.queue[1]->seen))) {
                    // one more is finished already, or the game needs the place: no reason to stay this far behind
                    take = true;
                    P.delay = std::min(P.delay, std::max(0.0, (double)(fs.predictedDisplayTime - cur->t)));
                }
            }
            if (take) {
                next = P.queue.front();
                P.queue.pop_front();
                ++P.popped;
            }
            P.cv.notify_all();
        }
        std::shared_ptr<FgFrameRec> after; // the game frame after the pair, when it is there already
        if (variable) {
            std::lock_guard<std::mutex> l(P.mx);
            if (!P.queue.empty() && P.queue.front()->seen) after = P.queue.front();
        }
        bool fresh = false;
        if (next) {
            done_with_pair(); // (a pair given up for a newer frame)
            prev = cur;
            cur = next;
            step = 0;
            fresh = true;
            const bool pair = prev && prev->scene >= 0 && cur->scene >= 0 && cur->frame[0] >= 0 && cur->frame[1] >= 0 && prev->frame[0] >= 0 &&
                              prev->frame[1] >= 0 && cur->frame[0] != prev->frame[0] && cur->frame[1] != prev->frame[1];
            steps = pair ? m : 1;
            cur_ahead = st.fg_latency == 1;
            consumed_cur = false;
            var_prev_shown = var_real_shown;
            var_pair = pair && span_ok(cur, prev);
            var_real_shown = false;
            var_n = 1;
            if (steps == 1) done_with_pair(); // nothing made from the frame before: its history may go
        }
        XrResult er = XR_SUCCESS;
        {
            if (CallTrace::Enabled()) Log("trace: presenter wants g.work");
            std::unique_lock<std::timed_mutex> work(g.work); // the swapchains stay alive meanwhile
            CallTrace trace_("presenter: frame");
            const float k = cur ? cur->k : 1.f;
            const XrTime when = fs.predictedDisplayTime;
            if (!fs.shouldRender || !cur) {
                XrFrameEndInfo e{XR_TYPE_FRAME_END_INFO};
                e.displayTime = when;
                e.environmentBlendMode = cur ? cur->fe.environmentBlendMode : XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                
                er = g.next.EndFrame(session, &e);
                if (cur && step < steps) { ++step; if (step >= (cur_ahead ? steps : steps - 1)) done_with_pair(); } // (low latency: both frames until its last made one)
            } else if (cur->scene < 0) {
                er = FgSubmit(session, &cur->fe, when, nullptr, nullptr, k, fresh ? 0 : 1); // (menus, flat screens: as they are)
                step = steps;
                have_last = false;
            } else {
                const auto* scene = (const XrCompositionLayerProjection*)cur->layers[cur->scene];
                bool ok = true;
                for (uint32_t v = 0; v < 2; ++v) {
                    XrSwapchainCreateInfo app{};
                    bool known = false;
                    {
                        std::lock_guard<std::mutex> l(g.mutex);
                        auto it = g.swapchains.find(scene->views[v].subImage.swapchain);
                        if (it != g.swapchains.end()) { app = it->second->info; known = true; }
                    }
                    ok = ok && known &&
                         FgEnsureOut(*s, v, app, (uint32_t)scene->views[v].subImage.imageRect.extent.width,
                                     (uint32_t)scene->views[v].subImage.imageRect.extent.height);
                }
                if (fresh && !ok) NVR_LOG_ONCE("framegen: presenter - no swapchain of our own for the scene (frames %lld / %lld)", (long long)cur->frame[0], (long long)cur->frame[1]);
                // no swapchain of our own this time: no made frames - the game's own frame now, and the
                // cycle ends (before, a cycle caught here before its last step never ended: the newest
                // frame again and again while the game waited)
                if (!ok && step < steps) {
                    if (cur_ahead && steps > 1 && step > 0) { step = steps; done_with_pair(); }
                    else if (!cur_ahead || steps <= 1) step = steps - 1;
                }
                if (fresh && steps == 1) NVR_LOG_ONCE("framegen: presenter - a game frame without a pair (frames %lld %lld, before %lld %lld)",
                                                     (long long)cur->frame[0], (long long)cur->frame[1], prev ? (long long)prev->frame[0] : -9ll, prev ? (long long)prev->frame[1] : -9ll);
                if (fresh && FillActive()) { // edge fill: made once per game frame, from its own views as the runtime gets them
                    XrCompositionLayerProjectionView sv[2] = {scene->views[0], scene->views[1]};
                    Narrow(k, sv, 2); // (3D Strength's eye distance and shift back)
                    float o[3];
                    if (CamOffset(scene->space, o)) // (Camera: the real poses)
                        for (auto& v : sv) { v.pose.position.x -= o[0]; v.pose.position.y -= o[1]; v.pose.position.z -= o[2]; }
                    XrCompositionLayerProjection fl{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
                    XrCompositionLayerProjectionView fv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
                    FillLayer(session, *scene, sv, true, fl, fv, cur->frame[0]);
                }
                auto ours = [&](uint32_t v, XrCompositionLayerProjectionView& o) {
                    o = scene->views[v];
                    o.next = nullptr;
                    o.subImage.swapchain = f.out[v].sc;
                    o.subImage.imageRect = XrRect2Di{{0, 0}, {(int32_t)f.out[v].info.width, (int32_t)f.out[v].info.height}};
                    o.subImage.imageArrayIndex = 0;
                };
                XrCompositionLayerProjectionView gv[2];
                bool shown = false;
                // Low latency ([framegen] latency=1): the game's frame is shown as soon as it comes, the
                // made ones after it, carried on along the motion of the last two (made ahead of the
                // newest, as in the game's loop) - the game's frames reach the eye (m - 1) / m of a game
                // frame sooner than with frames made between the last two
                const bool ahead = !variable && cur_ahead && steps > 1;
                if (variable) {
                    // Every game frame gives `cap` pictures (2x: 2, 3x: 3, 4x: 4): the made ones, evenly between the last two
                    // game frames, and the game's own. Each is shown at the headset frame nearest to its moment, once; where
                    // the headset has more frames than that the last one is shown again (the runtime turns it with the head),
                    // where it has fewer the nearest picture is taken.
                    const XrDuration Pd = var_Pd;
                    double gap_ns, delay;
                    {
                        std::lock_guard<std::mutex> l(P.mx);
                        gap_ns = P.gap_ns;
                        delay = P.delay;
                    }
                    const int cap = std::clamp(FgCapFor(st), 2, FgPacer::kMax);
                    const bool can_make = ok && var_pair && !VariableKeepsUp(P, Pd) && prev && prev->scene >= 0;
                    // A made frame is on the GPU for a while (a game frame's copy is not): it is asked for that much sooner, so
                    // that the pictures reach the eye evenly.
                    if (P.made_ago >= 0) {
                        ++P.made_ago;
                        if (P.made_ago > 30 || FgMadeReady()) {
                            if (P.made_ago <= 30) {
                                P.made_late += ((P.made_ago - 1) - P.made_late) * 0.1;
                                P.mades[P.made_n++ & 15] = P.made_ago;
                                P.made_hi = RecentHigh(P.mades, P.made_n);
                                if (asked.has) asked.ready = true;
                            } else asked.has = false;
                            P.made_ago = -1;
                        }
                    }
                    if (asked.has && asked.pair != cur->frame[0] && asked.from != cur->frame[0]) asked.has = false; // (its pair is over)
                    bool ahead_of_time = false; // (made frames are asked for before their moment: there is time enough for that)
                    double at_now = 0, span_now = 0;
                    int show = -1; // 0: the pair's older frame, 1 .. cap - 1: made, cap: its newer frame, -1: the last one again
                    float t = 1.f;
                    if (!can_make) {
                        if (!var_real_shown) show = cap;
                    } else {
                        const double span = (double)(cur->t - prev->t), at = ((double)when - delay - (double)prev->t) / span;
                        const double near_ = std::min(0.5 / cap, 0.5 * (double)Pd / span); // (half a headset frame, in intervals)
                        if (var_low) { // (carried on past the newest, at most half an interval)
                            if (at >= 1.0 - near_ && !var_real_shown) show = cap;
                            else if (at < 1.0 - near_ || at > 1.0 + near_) { show = 1; t = (float)std::clamp(at, 0.02, 1.5); }
                        } else if (at >= -near_) {
                            int n = std::min(cap, (int)std::floor((at + near_) * cap + 1e-6));
                            ahead_of_time = P.made_n >= 4 && (P.made_late + 1.0) * (double)Pd * (cap == 2 ? 1 : cap) <= span * 1.05;
                            at_now = at;
                            span_now = span;
                            if (ahead_of_time || asked.has) {
                                if (n == 0) { if (!var_prev_shown) show = 0; }
                                else if (asked.has && asked.ready && asked.pair == cur->frame[0] && n >= asked.n && !var_real_shown) show = asked.n;
                                else if (n == cap && !var_real_shown) show = cap;
                            } else {
                            if (n < cap && (n > 0 || var_prev_shown)) {
                                const double sooner = std::min(P.made_late * (double)Pd / span, 0.9 / cap);
                                n = std::max(n, std::min(cap - 1, (int)std::floor((at + sooner + near_) * cap + 1e-6)));
                            }
                            if (n == 0) { if (!var_prev_shown) show = 0; }
                            else if (n == cap) { if (!var_real_shown) show = cap; }
                            else if (n >= var_n) { show = n; t = (float)n / (float)cap; }
                            }
                        }
                    }
                    // a made frame's cameras: between the pair's, turned to where the head is at `then`
                    auto between = [&](const FgFrameRec& ra, const FgFrameRec& rb, float tt, XrTime then, XrCompositionLayerProjectionView* o, Quat* q) {
                        const auto* pscene = (const XrCompositionLayerProjection*)ra.layers[ra.scene];
                        const auto* scene = (const XrCompositionLayerProjection*)rb.layers[rb.scene];
                        Quat disp[2], ref[2];
                        for (uint32_t v = 0; v < 2; ++v)
                            ref[v] = SlerpQ(ToQuat(pscene->views[v].pose.orientation), ToQuat(scene->views[v].pose.orientation), tt);
                        const bool have_disp = DisplayOrientation(session, scene->space, then, ref, disp); // (the head when it is shown)
                        for (uint32_t v = 0; v < 2; ++v) {
                            ours(v, o[v]);
                            const XrPosef& A = pscene->views[v].pose;
                            const XrPosef& B = scene->views[v].pose;
                            q[v] = have_disp ? disp[v] : ref[v];
                            o[v].pose.orientation = XrQuaternionf{q[v].x, q[v].y, q[v].z, q[v].w};
                            o[v].pose.position = XrVector3f{A.position.x + (B.position.x - A.position.x) * tt, A.position.y + (B.position.y - A.position.y) * tt,
                                                            A.position.z + (B.position.z - A.position.z) * tt};
                        }
                    };
                    if (show == 0 || show == cap) { // a game frame itself, from the generator's history
                        if (show && asked.pair == cur->frame[0]) asked.has = false;
                        const std::shared_ptr<FgFrameRec>& rec = show ? cur : prev;
                        const auto* rs = (const XrCompositionLayerProjection*)rec->layers[rec->scene];
                        bool made = ok && rec->frame[0] >= 0 && rec->frame[1] >= 0;
                        const bool kept = held.has && made && held.frame == rec->frame[0] && f.out[0].sc == held.sc[0] && f.out[1].sc == held.sc[1];
                        if (kept) for (int v = 0; v < 2; ++v) gv[v] = held.gv[v];
                        let_go();
                        for (uint32_t v = 0; v < 2 && made && !kept; ++v) {
                            ours(v, gv[v]);
                            gv[v].pose = rs->views[v].pose;
                            gv[v].fov = rs->views[v].fov;
                            made = FgMakeImage(*s, v, 1.f, ToQuat(gv[v].pose.orientation), gv[v].fov, rec->frame[v]) || FgTestPresenter();
                        }
                        if (show) var_real_shown = true;
                        var_prev_shown = true;
                        if (made || show) {
                            er = made ? FgSubmit(session, &cur->fe, when, scene, gv, k, 0) : FgSubmit(session, &cur->fe, when, nullptr, nullptr, k, 0);
                            if (made) for (int v = 0; v < 2; ++v) last[v] = gv[v];
                            have_last = made;
                            ++P.real;
                            shown = true;
                        }
                    } else if (show > 0) { // made, between the game's last two
                        bool made = true;
                        const bool fetch = asked.has && asked.ready && asked.n == show;
                        Quat q[2];
                        if (fetch) for (int v = 0; v < 2; ++v) gv[v] = asked.gv[v];
                        else between(*prev, *cur, t, when, gv, q);
                        let_go();
                        for (uint32_t v = 0; v < 2; ++v)
                            made = (FgMakeImage(*s, v, t, fetch ? ToQuat(gv[v].pose.orientation) : q[v], gv[v].fov, -1, cur->frame[v], nullptr, var_low ? 0 : cap,
                                                fetch ? FgMake::Fetch : FgMake::Now) || FgTestPresenter()) && made; // (this pair, by name)
                        asked.has = false;
                        var_prev_shown = true;
                        if (!var_low) var_n = show + 1;
                        if (made) {
                            er = FgSubmit(session, &cur->fe, when, scene, gv, k, 1);
                            for (int v = 0; v < 2; ++v) last[v] = gv[v];
                            have_last = true;
                            { ++P.made; NoteFrameMade(); }
                            ++f.generated;
                            shown = true;
                            if (!fetch) P.made_ago = 0;
                        }
                    }
                    // The next made frame, in time: of this pair, or - the last one of this pair is shown and the game frame after
                    // it is there - the first of the next pair, sooner than the frame between them is shown (that one is
                    // written first, and kept back until its moment)
                    if (ahead_of_time && can_make && !asked.has && P.made_ago < 0 && var_prev_shown && !var_real_shown) {
                        auto ask = [&](const FgFrameRec& ra, const FgFrameRec& rb, int n, double until) {
                            Quat q[2];
                            asked.n = n;
                            asked.from = ra.frame[0];
                            asked.pair = rb.frame[0];
                            asked.ready = false;
                            asked.has = true;
                            between(ra, rb, (float)n / (float)cap, when + (XrTime)(std::max(0.0, std::round(until / (double)Pd)) * (double)Pd), asked.gv, q);
                            for (uint32_t v = 0; v < 2; ++v)
                                asked.has = FgMakeImage(*s, v, (float)n / (float)cap, q[v], asked.gv[v].fov, -1, rb.frame[v], nullptr, cap, FgMake::Ask) && asked.has;
                            if (asked.has) P.made_ago = 0;
                        };
                        const double room = (P.made_late + 2.0) * (double)Pd;
                        if (var_n < cap) {
                            const double until = ((double)var_n / cap - at_now) * span_now; // ns until its moment
                            if (until <= room) {
                                ask(*prev, *cur, var_n, until);
                                if (!asked.has) ++var_n;
                            }
                        } else if (!held.has && after && after->scene >= 0 && after->frame[0] >= 0 && after->frame[1] >= 0 && span_ok(after, cur) &&
                                   after->frame[0] != cur->frame[0] && after->frame[1] != cur->frame[1]) {
                            const double until = (1.0 - at_now) * span_now + (double)(after->t - cur->t) / cap;
                            if (until <= room) {
                                held.has = true;
                                held.frame = cur->frame[0];
                                int n = 0;
                                for (uint32_t v = 0; v < 2 && held.has; ++v) {
                                    held.sc[v] = f.out[v].sc;
                                    ours(v, held.gv[v]);
                                    held.gv[v].pose = scene->views[v].pose;
                                    held.gv[v].fov = scene->views[v].fov;
                                    held.has = FgMakeImage(*s, v, 1.f, ToQuat(held.gv[v].pose.orientation), held.gv[v].fov, cur->frame[v], -1, nullptr, 0, FgMake::Hold);
                                    if (held.has) ++n;
                                }
                                if (!held.has && n) g.next.ReleaseSwapchainImage(held.sc[0], nullptr);
                                if (held.has) ask(*cur, *after, 1, until);
                            }
                        }
                    }
                    step = steps; // (the fixed-multiplier steps below: not used)
                    // every 5 s in the log: what the headset got
                    const ULONGLONG nowt = GetTickCount64();
                    if (!var_log_at) { var_log_at = nowt; var_log_made = P.made; var_log_real = P.real; var_log_held = P.held; }
                    else if (nowt - var_log_at >= 5000) {
                        const double secs = (nowt - var_log_at) / 1000.0;
                        Log("framegen: variable - %.0f made, %.0f game, %.0f repeated frames/s (the game's interval %.1f ms, its lag %.1f ms, delay %.1f ms)",
                            (P.made - var_log_made) / secs, (P.real - var_log_real) / secs, (P.held - var_log_held + (shown ? 0 : 1)) / secs,
                            gap_ns / 1e6, P.lag_hi / 1e6, delay / 1e6);
                        var_log_at = nowt; var_log_made = P.made; var_log_real = P.real; var_log_held = P.held;
                    }
                }
                if (ahead && step == 0) { // the game's frame first
                    bool made = ok;
                    for (uint32_t v = 0; v < 2 && made; ++v) {
                        ours(v, gv[v]);
                        made = FgMakeImage(*s, v, 1.f, ToQuat(gv[v].pose.orientation), gv[v].fov, cur->frame[v]) || FgTestPresenter();
                    }
                    er = made ? FgSubmit(session, &cur->fe, when, scene, gv, k, 0) : FgSubmit(session, &cur->fe, when, nullptr, nullptr, k, 0);
                    if (made) for (int v = 0; v < 2; ++v) last[v] = gv[v];
                    have_last = made;
                    step = made ? 1 : steps; // (not from the history: nothing to carry on from)
                    if (!made) done_with_pair();
                    ++P.real;
                    shown = true;
                } else if (ahead && ok && step < steps) { // a made frame after it
                    const auto* pscene = (const XrCompositionLayerProjection*)prev->layers[prev->scene];
                    const float t = 1.f + (float)step / (float)steps;
                    Quat disp[2], ref[2];
                    for (uint32_t v = 0; v < 2; ++v)
                        ref[v] = SlerpQ(ToQuat(pscene->views[v].pose.orientation), ToQuat(scene->views[v].pose.orientation), t);
                    const bool have_disp = DisplayOrientation(session, scene->space, when, ref, disp);
                    bool made = true;
                    for (uint32_t v = 0; v < 2; ++v) {
                        ours(v, gv[v]);
                        const XrPosef& A = pscene->views[v].pose;
                        const XrPosef& B = scene->views[v].pose;
                        const Quat q = have_disp ? disp[v] : ref[v];
                        gv[v].pose.orientation = XrQuaternionf{q.x, q.y, q.z, q.w};
                        gv[v].pose.position = XrVector3f{A.position.x + (B.position.x - A.position.x) * t, A.position.y + (B.position.y - A.position.y) * t,
                                                         A.position.z + (B.position.z - A.position.z) * t};
                        made = (FgMakeImage(*s, v, t, q, gv[v].fov) || FgTestPresenter()) && made;
                    }
                    ++step;
                    if (step >= steps) done_with_pair();
                    if (made) {
                        er = FgSubmit(session, &cur->fe, when, scene, gv, k, 1);
                        for (int v = 0; v < 2; ++v) last[v] = gv[v];
                        have_last = true;
                        { ++P.made; NoteFrameMade(); }
                        ++f.generated;
                        shown = true;
                    } else {
                        step = steps;
                        done_with_pair();
                    }
                }
                if (!variable && !ahead && ok && step < steps - 1) { // a made frame between the last two
                    const auto* pscene = (const XrCompositionLayerProjection*)prev->layers[prev->scene];
                    const float t = (float)(step + 1) / (float)steps;
                    bool made = true;
                    Quat disp[2], ref[2];
                    for (uint32_t v = 0; v < 2; ++v)
                        ref[v] = SlerpQ(ToQuat(pscene->views[v].pose.orientation), ToQuat(scene->views[v].pose.orientation), t);
                    const bool have_disp = DisplayOrientation(session, scene->space, when, ref, disp); // (the camera when it is shown)
                    for (uint32_t v = 0; v < 2; ++v) {
                        ours(v, gv[v]);
                        const XrPosef& A = pscene->views[v].pose;
                        const XrPosef& B = scene->views[v].pose;
                        const Quat q = have_disp ? disp[v] : ref[v];
                        gv[v].pose.orientation = XrQuaternionf{q.x, q.y, q.z, q.w};
                        gv[v].pose.position = XrVector3f{A.position.x + (B.position.x - A.position.x) * t, A.position.y + (B.position.y - A.position.y) * t,
                                                         A.position.z + (B.position.z - A.position.z) * t};
                        made = (FgMakeImage(*s, v, t, q, gv[v].fov) || FgTestPresenter()) && made;
                    }
                    ++step;
                    if (step >= steps - 1) done_with_pair();
                    if (made) {
                        er = FgSubmit(session, &cur->fe, when, scene, gv, k, 1);
                        for (int v = 0; v < 2; ++v) last[v] = gv[v];
                        have_last = true;
                        { ++P.made; NoteFrameMade(); }
                        ++f.generated;
                        shown = true;
                    } else {
                        step = steps - 1; // not made: the game's frame itself
                    }
                }
                if (!variable && !ahead && !shown && step == steps - 1) { // the game's frame (from the generator's history: exactly that frame)
                    bool made = ok;
                    for (uint32_t v = 0; v < 2 && made; ++v) {
                        ours(v, gv[v]);
                        made = FgMakeImage(*s, v, 1.f, ToQuat(gv[v].pose.orientation), gv[v].fov, cur->frame[v]) || FgTestPresenter();
                    }
                    step = steps;
                    done_with_pair();
                    if (made) {
                        er = FgSubmit(session, &cur->fe, when, scene, gv, k, 0);
                        for (int v = 0; v < 2; ++v) last[v] = gv[v];
                        have_last = true;
                    } else { // the game's own layers (its newest image)
                        er = FgSubmit(session, &cur->fe, when, nullptr, nullptr, k, 0);
                        have_last = false;
                    }
                    ++P.real;
                    shown = true;
                }
                if (held.has && (!variable || (held.frame != cur->frame[0] && !(prev && held.frame == prev->frame[0])))) let_go(); // (not needed any more)
                if (shown) held_run = false;
                if (shown) held_queued = 0;
                // (4.7.2) the frame kept to show again names our swapchains: gone when they were made anew (a resize)
                if (have_last && (last[0].subImage.swapchain != f.out[0].sc || last[1].subImage.swapchain != f.out[1].sc)) have_last = false;
                if (!shown) { // no newer game frame yet: the last one again (the runtime turns it with the head)
                    er = have_last ? FgSubmit(session, &cur->fe, when, scene, last, k, 1) : FgSubmit(session, &cur->fe, when, nullptr, nullptr, k, 1);
                    ++P.held;
                    // (not while it starts: the first game frames have no pair yet)
                    // (a run of repeats - one long stall - is one late frame)
                    if (!held_run && prev && GetTickCount64() - P.started_at > 2000) PresenterRanShort(P);
                    held_run = true;
                    // watchdog: repeats while a newer game frame waits can only be a cycle that does not
                    // end - it is ended, the newer frame is taken next (the game must never wait on it)
                    bool waiting;
                    {
                        std::lock_guard<std::mutex> l(P.mx);
                        waiting = !P.queue.empty();
                    }
                    if (waiting && step < steps && ++held_queued > 2 * steps + 2) {
                        NVR_LOG_ONCE("framegen: presenter - a cycle did not end (step %d of %d); the newer game frame is taken", step, steps);
                        step = steps;
                        done_with_pair();
                        held_queued = 0;
                    }
                }
            }
            ++f.submitted;
        }
        if (XR_FAILED(er)) {
            NVR_LOG_ONCE("framegen: presenter - xrEndFrame failed (0x%X)", (unsigned)er);
            // (4.6.0: the runtime refusing our frame's layers - UEVR's in FF7 Remake: 0xFFFFFFE9 - stops the presenter
            // too: it would keep giving the runtime frames it refuses while the game's own wait for it)
            if (er == XR_ERROR_SESSION_LOST || er == XR_ERROR_SESSION_NOT_RUNNING || er == XR_ERROR_INSTANCE_LOST ||
                er == XR_ERROR_LAYER_INVALID || er == XR_ERROR_VALIDATION_FAILURE || er == XR_ERROR_SWAPCHAIN_RECT_INVALID ||
                er == XR_ERROR_LAYER_LIMIT_EXCEEDED) {
                std::lock_guard<std::mutex> l(P.mx);
                P.fail = er;
                P.cv.notify_all();
                break;
            }
        }
    }
    done_with_pair();
    std::lock_guard<std::mutex> l(P.mx);
    P.cv.notify_all();
}

void StartPresenter(Session& s, XrSession session) {
    FgPresenter& P = s.fg.pres;
    if (P.running) return;
    // D3D11: the presenter uses the game's device from its own thread - D3D11's lock on
    if (s.gfx == Gfx::D3D11 && s.d3d11) {
        ID3D11DeviceContext* ctx = nullptr;
        s.d3d11->GetImmediateContext(&ctx);
        ID3D11Multithread* mt = nullptr;
        if (ctx && SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&mt))) && mt) {
            if (!mt->GetMultithreadProtected()) {
                mt->SetMultithreadProtected(TRUE);
                Log("framegen: D3D11 multithread protection turned on (the presenter thread uses the game's device too)");
            }
            mt->Release();
        }
        if (ctx) ctx->Release();
    }
    XrFrameState first{XR_TYPE_FRAME_STATE};
    bool have_first = false;
    {
        std::lock_guard<std::mutex> lk(s.fg.mx);
        if (s.fg.waited_unbegun) { first = s.fg.waited_fs; have_first = true; s.fg.waited_unbegun = false; }
    }
    {
        std::lock_guard<std::mutex> l(P.mx);
        P.stop = false;
        P.fail = XR_SUCCESS;
        P.have_fs = false;
        P.queue.clear();
        P.pushed = P.popped = P.consumed = 0;
        P.game_frame_open = false;
        P.game_begun = false;
        P.orphan_end = false;
        P.made = P.real = P.held = 0;
        P.depth = 1;
        P.depth_tried_at = 0;
        P.started_at = GetTickCount64();
        P.gap_ns = P.gap_hi = P.lag_hi = P.need_hi = P.delay = 0;
        P.gap_n = P.lag_n = P.need_n = 0;
        P.hold = P.made_late = P.gpu_bound = P.made_hi = 0;
        P.made_n = 0;
        P.last_open = 0;
        P.made_ago = -1;
        P.newest.reset();
    }
    P.running = true;
    P.exited = false;
    // the made frames reach the headset's image through the game's device: ahead of DLSS 5's long work on the GPU
    if (s.gfx == Gfx::D3D11 && s.d3d11 && !P.gpu_raised) {
        IDXGIDevice* dx = nullptr;
        if (SUCCEEDED(s.d3d11->QueryInterface(IID_PPV_ARGS(&dx)))) {
            P.gpu_raised = SUCCEEDED(dx->GetGPUThreadPriority(&P.gpu_priority)) && P.gpu_priority < 7 && SUCCEEDED(dx->SetGPUThreadPriority(7));
            dx->Release();
        }
    }
    Log("framegen: presenter on (a frame for the headset every refresh, the game in its own loop)");
    try {
        P.th = std::thread(PresenterLoop, &s, session, first, have_first);
    } catch (...) {
        P.running = false;
        P.disabled = true;
        Log("framegen: presenter - no thread could be started; frame generation runs in the game's loop");
        return;
    }
    const Settings& st = Runtime::Get().Current();
    Log("framegen: on - %s, %s, the presenter gives the headset every frame (%.0f Hz) while the game runs at its own pace",
        st.fg_method == 2 ? "DLSS Gen" : "FidelityFX-style optical flow", st.fg_latency == 1 ? "extrapolation" : "interpolation",
        s.fg.period > 0 ? 1e9 / s.fg.period : 0.0);
}

void StopPresenter(Session& s) {
    FgPresenter& P = s.fg.pres;
    if (!P.running) return;
    P.stop = true;
    // (4.7.5) out within 1.5 s, or left alone: never a game thread waiting for it without end (a presenter stuck in the
    // runtime froze the game here). From inside our own submit (a mod's GPU hook, g.work held): never waited for.
    bool out = false;
    {
        std::unique_lock<std::mutex> l(P.mx);
        P.cv.notify_all();
        if (!t_in_batch) out = P.cv.wait_for(l, std::chrono::seconds(10), [&] { return P.exited.load(); });
        else out = P.exited.load();
    }
    if (P.th.joinable()) {
        if (out) P.th.join();
        else {
            P.th.detach();
            P.abandoned = true;
            Log("framegen: the presenter thread did not stop within 10 s - left alone; frame generation goes on in the game's loop");
        }
    }
    P.running = false;
    if (P.gpu_raised && s.d3d11) {
        IDXGIDevice* dx = nullptr;
        if (SUCCEEDED(s.d3d11->QueryInterface(IID_PPV_ARGS(&dx)))) { dx->SetGPUThreadPriority(P.gpu_priority); dx->Release(); }
        P.gpu_raised = false;
    }
    std::lock_guard<std::mutex> l(P.mx);
    P.queue.clear();
    P.game_frame_open = false;
    P.orphan_end = P.game_begun; // (its xrEndFrame comes after this: finished by the layer, see xrEndFrame)
    P.game_begun = false;
    P.cv.notify_all();
    Log("framegen: presenter off (%llu made, %llu game, %llu repeated frames shown)", (unsigned long long)P.made, (unsigned long long)P.real,
        (unsigned long long)P.held);
}

// The game's xrWaitFrame while the presenter runs: a frame of its own, as soon as the
// presenter has taken its last one; the moment it will be seen (its own frame comes
// after the made ones in between).
XrResult PresenterWait(Session& s, XrFrameState* fs) {
    CallTrace trace_("PresenterWait");
    FgPresenter& P = s.fg.pres;
    XrTime t = 0;
    {
        std::unique_lock<std::mutex> lk(P.mx);
        for (int i = 0; i < 100; ++i) // (10 s: a game this slow is slow, not stuck)
            // (one of its frames may wait to be shown meanwhile: the game draws the next one already -
            // its image goes into the generator's history only when that is free, see the release)
            if (P.cv.wait_for(lk, std::chrono::milliseconds(100), [&] {
                    PresenterDepthTick(P);
                    // (variable: the game starts its next frame at once - its own full rate)
                    return P.stop || XR_FAILED(P.fail) ||
                           (P.have_fs && P.queue.size() < (size_t)(P.variable ? 2 : P.depth));
                }))
                break;
        if (XR_FAILED(P.fail)) return P.fail;
        if (!P.have_fs) return XR_ERROR_RUNTIME_FAILURE;
        const XrDuration Pd = s.fg.period > 0 ? s.fg.period : (P.fs.predictedDisplayPeriod > 0 ? P.fs.predictedDisplayPeriod : 11111111);
        if (P.variable) { // its own pace: the moment it begins, seen one frame interval and a headset frame later
            double wait_ns = P.hold; // (measured at its releases, see there)
            // Where the GPU sets the pace: made frames take it for a while, two of them in one game frame and none in the next,
            // and the game's frames would come unevenly by that much. One that would begin early for that reason begins at the
            // average pace (the GPU has work meanwhile). A game slower than the GPU is never held back.
            if (P.gpu_bound > 0.7 && P.gap_n >= 8 && P.last_open) {
                double avg = 0;
                for (int i = 1; i <= 8; ++i) avg += P.gaps[(P.gap_n - i) & 15] / 8;
                const double begun = (double)(P.fs.predictedDisplayTime + (XrTime)(Qpc() - P.fs_qpc) * 100 - P.last_open);
                wait_ns += std::clamp(avg * 0.985 - (begun + wait_ns), 0.0, MadeNs(P) * 1.5);
            }
            if (wait_ns > 5e5) {
                const uint64_t until = Qpc() + (uint64_t)(wait_ns / 100);
                lk.unlock();
                while (Qpc() < (int64_t)until && !P.stop) ShortWait();
                lk.lock();
            }
            const XrTime now_x = P.fs.predictedDisplayTime + (XrTime)(Qpc() - P.fs_qpc) * 100;
            P.open_t = P.last_open = now_x;
            t = now_x + (XrTime)(P.delay > 0 ? P.delay : VariableDelay(P, Pd, Runtime::Get().Current().fg_latency == 1));
            if (t <= P.last_virtual) t = P.last_virtual + 1;
            P.last_virtual = t;
            if (fs) {
                fs->predictedDisplayTime = t;
                fs->predictedDisplayPeriod = P.gap_ns > Pd ? (XrDuration)P.gap_ns : Pd;
                fs->shouldRender = P.fs.shouldRender;
            }
            P.game_frame_open = true;
        } else {
        // when its frame will be seen: after the cycle running now (and any frame waiting), then
        // after the made frames before it - or first in its cycle (low latency)
        const int before = Runtime::Get().Current().fg_latency == 1 ? 0 : P.m - 1;
        t = P.fs.predictedDisplayTime + (XrTime)(P.m + before + (int)P.queue.size() * P.m) * Pd;
        if (t <= P.last_virtual) t = P.last_virtual + Pd;
        P.last_virtual = t;
        if (fs) {
            fs->predictedDisplayTime = t;
            fs->predictedDisplayPeriod = Pd * P.m;
            fs->shouldRender = P.fs.shouldRender;
        }
        P.game_frame_open = true;
        }
    }
    std::lock_guard<std::mutex> l(g.mutex);
    s.display_time = t;
    s.waited.push_back(t);
    while (s.waited.size() > 4) s.waited.pop_front();
    return XR_SUCCESS;
}

// ---------------------------------------------------------------------------
// hooked functions
// ---------------------------------------------------------------------------
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* fn);

static XrResult Impl_xrDestroyInstance(XrInstance instance) {
    XrResult r = Fwd(g.next.DestroyInstance(instance));
    std::lock_guard<std::mutex> l(g.mutex);
    if (instance == g.instance) g.instance = XR_NULL_HANDLE;
    return r;
}

static XrResult Impl_xrCreateSession(XrInstance instance, const XrSessionCreateInfo* ci, XrSession* out) {
    XrResult r = Fwd(g.next.CreateSession(instance, ci, out));
    if (XR_FAILED(r)) return r;
    TestThrow("xrCreateSession");
    std::lock_guard<std::mutex> l(g.mutex);
    auto* s = new Session();
    s->handle = *out;
    if (auto* b = FindInChain<XrGraphicsBindingD3D11KHR>(ci->next, XR_TYPE_GRAPHICS_BINDING_D3D11_KHR)) {
        s->gfx = Gfx::D3D11;
        s->d3d11 = b->device;
    } else if (auto* b12 = FindInChain<XrGraphicsBindingD3D12KHR>(ci->next, XR_TYPE_GRAPHICS_BINDING_D3D12_KHR)) {
        s->gfx = Gfx::D3D12;
        s->d3d12 = b12->queue;
    } else if (auto* bv = FindInChain<XrGraphicsBindingVulkanKHR>(ci->next, XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR)) {
        s->gfx = Gfx::Vulkan;
        s->vk.instance = bv->instance;
        s->vk.physical = bv->physicalDevice;
        s->vk.device = bv->device;
        s->vk.queue_family = bv->queueFamilyIndex;
        VkRememberDevice(bv->device, bv->physicalDevice);
        HMODULE vk = GetModuleHandleW(L"vulkan-1.dll");
        auto gdpa = vk ? (PFN_vkGetDeviceProcAddr)GetProcAddress(vk, "vkGetDeviceProcAddr") : nullptr;
        auto gdq = gdpa ? (PFN_vkGetDeviceQueue)gdpa(bv->device, "vkGetDeviceQueue") : nullptr;
        if (gdq) gdq(bv->device, bv->queueFamilyIndex, bv->queueIndex, &s->vk.queue);
        if (!s->vk.queue) s->gfx = Gfx::None;
    } else if (FindInChain<XrGraphicsBindingOpenGLWin32KHR>(ci->next, XR_TYPE_GRAPHICS_BINDING_OPENGL_WIN32_KHR)) {
        s->gfx = Gfx::OpenGL; // the app's GL context is current when it releases images
    }
    g.sessions[*out] = s;
    MarkOpenXrProcess(); // the OpenVR / LibOVR hook stands aside in this process
    // game render foveation: attach to the game's device now (as OpenXR Toolkit does), so
    // the render targets the game makes from here on are known (D3D12)
    if (s->gfx == Gfx::D3D12 && s->d3d12 && AntiCheatInProcess().empty()) {
        ID3D12Device* d = nullptr;
        if (SUCCEEDED(s->d3d12->GetDevice(IID_PPV_ARGS(&d))) && d) { VrsWatchD3D12(d); d->Release(); }
    }
    if (Runtime::Get().Current().vrs && AntiCheatInProcess().empty()) {
        if (s->gfx == Gfx::D3D11) VrsAttachD3D11(s->d3d11);
        else if (s->gfx == Gfx::D3D12 && s->d3d12) {
            ID3D12Device* d = nullptr;
            if (SUCCEEDED(s->d3d12->GetDevice(IID_PPV_ARGS(&d))) && d) { VrsAttachD3D12(d); d->Release(); }
        }
    }
    if (s->gfx != Gfx::None) {
        const std::wstring ac = AntiCheatInProcess();
        if (!ac.empty()) {
            Log("openxr: anti-cheat module %ls in this game - " APP_NAME " stays inactive here", ac.c_str());
            s->gfx = Gfx::None; // frames pass through untouched
        }
    }
    Log("openxr: session created, graphics %s", GfxName(s->gfx));
    if (g.next.GetSystemProperties) {
        XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
        if (XR_SUCCEEDED(g.next.GetSystemProperties(g.instance, ci->systemId, &sp)))
            Log("openxr: headset '%s' (vendor 0x%X), pictures up to %ux%u", sp.systemName, sp.vendorId,
                sp.graphicsProperties.maxSwapchainImageWidth, sp.graphicsProperties.maxSwapchainImageHeight);
    }
    Runtime::Get().Status().Open("OpenXR");
    if (s->gfx == Gfx::None) Runtime::Get().Status().SetMessage("!Ennek a játéknak a grafikus rendszerét (OpenGL) nem ismerem, ezért nem nyúlok a képhez.");
    if (Runtime::Get().Current().center == CenterMode::EyeTracking) SetupGaze(*s, ci->systemId);
    // Frame generation: the headset at its highest refresh rate (when asked and the runtime can)
    if (g.next.EnumerateDisplayRefreshRatesFB && g.next.RequestDisplayRefreshRateFB && kFrameGen && Runtime::Get().Current().fg_max_refresh) {
        uint32_t n = 0;
        if (XR_SUCCEEDED(g.next.EnumerateDisplayRefreshRatesFB(*out, 0, &n, nullptr)) && n) {
            std::vector<float> rates(n);
            if (XR_SUCCEEDED(g.next.EnumerateDisplayRefreshRatesFB(*out, n, &n, rates.data())) && n) {
                const float hz = *std::max_element(rates.begin(), rates.end());
                const XrResult rr = g.next.RequestDisplayRefreshRateFB(*out, hz);
                Log("framegen: headset refresh rate %.0f Hz requested (%s)", hz, XR_SUCCEEDED(rr) ? "ok" : "refused");
            }
        }
    }
    return r;
}

void FlushHeld(Session* s, XrSwapchain only, const XrCompositionLayerProjection* scene);
void FlushHeldSwapchain(XrSwapchain sc);
static XrResult Impl_xrEndSession(XrSession session) {
    Session* s = nullptr;
    {
        std::lock_guard<std::mutex> l(g.mutex);
        s = FindSession(session);
    }
    if (s) StopPresenter(*s); // the runtime's frame loop goes back to the game first
    if (s) FlushHeld(s, XR_NULL_HANDLE, nullptr);
    return Fwd(g.next.EndSession(session));
}

static XrResult Impl_xrDestroySession(XrSession session) {
    TestThrow("xrDestroySession"); // (tests: before the runtime's destroy - the guard must still destroy it, once)
    {
        Session* ps = nullptr;
        {
            std::lock_guard<std::mutex> l(g.mutex);
            ps = FindSession(session);
        }
        if (ps) StopPresenter(*ps);
        if (ps) FlushHeld(ps, XR_NULL_HANDLE, nullptr);
    }
    {
        std::unique_lock<std::timed_mutex> w(g.work, std::defer_lock);
        // from inside our own submit (a mod's GPU hook): already held. (4.7.5) Otherwise 10 s at most: a presenter left
        // alone may hold it for good - the session's own objects are then left as they are (never freed under it)
        if (!t_in_batch && !w.try_lock_for(std::chrono::seconds(10))) Log("openxr: a destroy went on without g.work (frame generation's presenter is stuck)");
        std::lock_guard<std::mutex> l(g.mutex);
        Session* s = FindSession(session);
        if (s && (s->fg.pres.abandoned || (!w.owns_lock() && !t_in_batch))) {
            // (4.7.5) a presenter thread left alone may still use it: the session object stays (a small leak, never a
            // use after free); the runtime frees its swapchains with the session
            g.sessions.erase(session);
            s = nullptr;
        }
        if (s) {
            for (FgOut& o : s->fg.out)
                if (o.sc) { SwapchainDied(o.sc); g.next.DestroySwapchain(o.sc); o.sc = XR_NULL_HANDLE; }
            for (int e = 0; e < 2; ++e) {
                FgAhead& a = s->fg.ahead;
                if (a.real[e].sc) { SwapchainDied(a.real[e].sc); g.next.DestroySwapchain(a.real[e].sc); a.real[e].sc = XR_NULL_HANDLE; }
                for (int i = 0; i < 3; ++i)
                    if (a.made[i][e].sc) { SwapchainDied(a.made[i][e].sc); g.next.DestroySwapchain(a.made[i][e].sc); a.made[i][e].sc = XR_NULL_HANDLE; }
                a.ok = false;
            }
            for (FgOut& o : s->fill.out)
                if (o.sc) { SwapchainDied(o.sc); g.next.DestroySwapchain(o.sc); o.sc = XR_NULL_HANDLE; }
            MirrorsDrop(*s, XR_NULL_HANDLE, false);
            Copier12Free(s->copier12);
            if (s->gaze_space) g.next.DestroySpace(s->gaze_space);
            if (s->fb_eye && g.next.DestroyEyeTrackerFB) g.next.DestroyEyeTrackerFB(s->fb_eye);
            if (s->view_space) g.next.DestroySpace(s->view_space);
            for (auto it = g.swapchains.begin(); it != g.swapchains.end();) {
                if (it->second->session == s) { delete it->second; it = g.swapchains.erase(it); }
                else ++it;
            }
            if (s->gfx == Gfx::D3D11) ForgetD3D11Device(s->d3d11);
            if (s->gfx == Gfx::D3D12) ForgetD3D12Queue(s->d3d12);
            if (s->gfx == Gfx::Vulkan) ForgetVkDevice(s->vk.device);
            g.sessions.erase(session);
            delete s;
        }
    }
    return Fwd(g.next.DestroySession(session));
}

// "Eye width" of a game, as in SteamVR's own API (openvr_hook.cpp): PLAY'A VR and other OpenXR apps
static std::mutex g_eye_size_mutex;
static XrEyeSizer g_eye_size;

static XrResult Impl_xrEnumerateViewConfigurationViews(XrInstance instance, XrSystemId system, XrViewConfigurationType type, uint32_t cap,
                                                       uint32_t* count, XrViewConfigurationView* views) {
    const XrResult r = Fwd(g.next.EnumerateViewConfigurationViews(instance, system, type, cap, count, views));
    if (XR_FAILED(r) || !views || !count || type != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO || cap < 2 || *count != 2) return r;
    const Settings& s = Runtime::Get().Current();
    const uint32_t ow = views[0].recommendedImageRectWidth, oh = views[0].recommendedImageRectHeight;
    uint32_t nw = 0, nh = 0;
    float scale = 1.f;
    {
        std::lock_guard<std::mutex> l(g_eye_size_mutex);
        if (!g_eye_size.Answer(ow, oh, views[0].maxImageRectWidth, views[0].maxImageRectHeight, s.openxr ? (uint32_t)std::max(0, s.eye_width) : 0u, &nw, &nh)) return r;
        scale = g_eye_size.scale;
    }
    for (int e = 0; e < 2; ++e) { views[e].recommendedImageRectWidth = nw; views[e].recommendedImageRectHeight = nh; }
    static std::atomic<uint64_t> told{0};
    const uint64_t k = (uint64_t)ow << 48 | (uint64_t)oh << 32 | (uint64_t)nw << 16 | nh;
    if (told.exchange(k) != k) Log("openxr: the app asked for the eye image size - %ux%u instead of the runtime's %ux%u (Eye width %d, the app's own scale %.2f, the runtime takes up to %ux%u)",
                                   nw, nh, ow, oh, s.eye_width, scale, views[0].maxImageRectWidth, views[0].maxImageRectHeight);
    return r;
}

static XrResult Impl_xrCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* ci, XrSwapchain* out) {
    XrResult r = Fwd(g.next.CreateSwapchain(session, ci, out));
    if (XR_FAILED(r)) return r;
    if (ci->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) {
        std::lock_guard<std::mutex> l(g_eye_size_mutex);
        if (g_eye_size.Created(ci->width, ci->height))
            Log("openxr: the app makes its images %ux%u where %ux%u was the answer - its own scale %.2f, divided out from its next question on", ci->width,
                ci->height, g_eye_size.told_w, g_eye_size.told_h, g_eye_size.scale);
    }
    SwapchainBorn(*out);
    TestThrow("xrCreateSwapchain");
    std::lock_guard<std::mutex> l(g.mutex);
    auto* sc = new Swapchain();
    sc->handle = *out;
    sc->session = FindSession(session);
    sc->info = *ci;
    sc->info.next = nullptr;
    sc->color = (ci->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) && ci->sampleCount <= 1 &&
                ci->faceCount == 1 && !(ci->createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT);
    g.swapchains[*out] = sc;
    return r;
}

static XrResult Impl_xrDestroySwapchain(XrSwapchain swapchain) {
    if (!t_in_batch) FlushHeldSwapchain(swapchain);
    {
        std::unique_lock<std::timed_mutex> w(g.work, std::defer_lock);
        // from inside our own submit (a mod's GPU hook): already held. (4.7.5) Otherwise 10 s at most: a presenter left
        // alone may hold it for good - the session's own objects are then left as they are (never freed under it)
        if (!t_in_batch && !w.try_lock_for(std::chrono::seconds(10))) Log("openxr: a destroy went on without g.work (frame generation's presenter is stuck)");
        std::lock_guard<std::mutex> l(g.mutex);
        auto it = g.swapchains.find(swapchain);
        Session* owner = it != g.swapchains.end() ? it->second->session : nullptr;
        if (it != g.swapchains.end()) { delete it->second; g.swapchains.erase(it); }
        if (owner) MirrorsDrop(*owner, swapchain, false);
        SwapchainDied(swapchain); // (under g.work: no frame of the presenter's is on its way with it)
    }
    return Fwd(g.next.DestroySwapchain(swapchain));
}

static XrResult Impl_xrEnumerateSwapchainImages(XrSwapchain swapchain, uint32_t cap, uint32_t* count,
                                                              XrSwapchainImageBaseHeader* images) {
    XrResult r = Fwd(g.next.EnumerateSwapchainImages(swapchain, cap, count, images));
    if (XR_FAILED(r) || !images || cap == 0) return r;
    std::lock_guard<std::mutex> l(g.mutex);
    auto it = g.swapchains.find(swapchain);
    if (it == g.swapchains.end()) return r;
    Swapchain& sc = *it->second;
    sc.images.clear();
    for (uint32_t i = 0; i < *count && i < cap; ++i) {
        switch (images->type) {
        case XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR:
            sc.images.push_back((uint64_t)(uintptr_t)reinterpret_cast<XrSwapchainImageD3D11KHR*>(images)[i].texture);
            break;
        case XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR:
            sc.images.push_back((uint64_t)(uintptr_t)reinterpret_cast<XrSwapchainImageD3D12KHR*>(images)[i].texture);
            break;
        case XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR:
            sc.images.push_back((uint64_t)reinterpret_cast<XrSwapchainImageVulkanKHR*>(images)[i].image);
            break;
        case XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR:
            sc.images.push_back((uint64_t)reinterpret_cast<XrSwapchainImageOpenGLKHR*>(images)[i].image);
            break;
        default: break;
        }
    }
    return r;
}

void FlushHeldSwapchain(XrSwapchain sc);
static XrResult Impl_xrAcquireSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* ai,
                                                           uint32_t* index) {
    if (!t_in_batch) FlushHeldSwapchain(swapchain); // (acquired again before its frame ended: its last image goes on first)
    XrResult r = Fwd(g.next.AcquireSwapchainImage(swapchain, ai, index));
    if (XR_SUCCEEDED(r)) {
        std::lock_guard<std::mutex> l(g.mutex);
        auto it = g.swapchains.find(swapchain);
        if (it != g.swapchains.end()) it->second->acquired.push_back(*index);
    }
    return r;
}

// One released image: DLSS 5 / post-processing, frame generation's capture and edge fill's
// capture, then the release goes to the runtime. `frame`: the frame it belongs to.
XrResult ProcessReleased(XrSwapchain swapchain, uint32_t index, int64_t frame, const XrSwapchainImageReleaseInfo* ri) {
    bool& in_batch = t_in_batch;
    // Frame generation's presenter: a new frame into the generator's history only once the
    // made frames of the last pair are done (the history holds two frames)
    Session* ps = nullptr;
    bool var_presenter = false;
    {
        {
            std::lock_guard<std::mutex> l(g.mutex);
            auto it = g.swapchains.find(swapchain);
            if (it != g.swapchains.end() && it->second->color && it->second->session && it->second->session->fg.pres.running) ps = it->second->session;
        }
        if (ps) {
            CallTrace trace_("release: presenter handshake");
            FgPresenter& P = ps->fg.pres;
            std::unique_lock<std::mutex> lk(P.mx);
            if (P.variable) {
                // the GPU is done with the frame before: this one's picture can go to the engine without the game's device
                // (and the frames shown through it meanwhile) waiting for DLSS 5. The history's turn comes after DLSS 5, below.
                var_presenter = true;
                const std::shared_ptr<FgFrameRec> before = P.newest;
                lk.unlock();
                const ULONGLONG until = GetTickCount64() + 2000;
                const uint64_t w0 = Qpc();
                while (before && !P.stop && !FgRecReady(*before) && GetTickCount64() < until) ShortWait();
                const double idle = (double)(Qpc() - w0) * 100;
                lk.lock();
                // the time it stood here goes to the start of its next frames instead (nearly all): as many frames, but each
                // begins later - closer to the moment it is seen (4 ms and a made frame's time on the GPU stay, so that the GPU always has work)
                const double room = 4e6 + MadeNs(P);
                P.gpu_bound += ((idle > 1e6 ? 1.0 : 0.0) - P.gpu_bound) * 0.2;
                if (before) P.hold = std::clamp(P.hold + (idle < room ? idle - room : (idle - room) * 0.25), 0.0, std::max(0.0, P.gap_ns * 0.9));
                lk.unlock();
            } else {
                ++P.capture_waiting;
                P.cv.notify_all();
                P.cv.wait_for(lk, std::chrono::milliseconds(250), [&] { return P.stop || XR_FAILED(P.fail) || P.consumed >= P.pushed; });
                --P.capture_waiting;
            }
        }
    }
    // g.work keeps the session / swapchain alive while the batch is submitted
    // (the destroy hooks take it first); g.mutex is held only to build it
    if (CallTrace::Enabled()) Log("trace: release wants g.work [%lu]", GetCurrentThreadId());
    std::unique_lock<std::timed_mutex> work(g.work, std::defer_lock);
    if (t_in_batch || !WorkFor(work, "xrReleaseSwapchainImage")) {
        
        return g.next.ReleaseSwapchainImage(swapchain, ri);
    }
    if (CallTrace::Enabled()) Log("trace: release has g.work [%lu]", GetCurrentThreadId());
    EyeBatch batch, capture, fillcap;
    bool run = false, run_capture = false, run_fill = false;
    {
        std::lock_guard<std::mutex> l(g.mutex);
        auto it = g.swapchains.find(swapchain);
        if (it != g.swapchains.end()) {
            Swapchain& sc = *it->second;
            Runtime& rt = Runtime::Get();
            sc.last_image = (int)index;
            ++sc.release_no;
            rt.Tick();
            // Frame generation: the finished eye images (after DLSS 5, which
            // runs first below) go into the generator's history
            if (sc.color && sc.session && !sc.uses.empty() && !sc.uses.front().quad && sc.uses.front().view_count == 2 &&
                FgEnabled(*sc.session, rt.Current()) && BuildEyeBatch(sc, index, capture)) {
                // alternate-eye rendering through copies of both eyes: the eye that was new
                // last frame comes again as a copy - not into the history (it would push out
                // that eye's frame before and leave it two copies of one moment)
                const FgState& fs = sc.session->fg;
                const int stale = fs.aer && fs.aer_copied && fs.aer_stale_last >= 0 ? 1 - fs.aer_stale_last : -1;
                if (stale >= 0) {
                    int k = 0;
                    for (int i = 0; i < capture.n; ++i)
                        if ((int)capture.use[i].view != stale) {
                            if (k != i) { capture.in[k] = capture.in[i]; capture.vp[k] = capture.vp[i]; capture.use[k] = capture.use[i]; }
                            ++k;
                        }
                    capture.n = k;
                }
                for (int i = 0; i < capture.n; ++i) {
                    EyeInput& in = capture.in[i];
                    const uint32_t v = capture.use[i].view;
                    const uint64_t eye_key = in.key;
                    in.key = FgKey(*sc.session, v, 0);
                    in.full = true; // (the gaze goes along: where the sharp area of the made frames is)
                    in.fg_op = 1;
                    in.fg_view = v;
                    in.fg_frame = (uint32_t)frame;
                    if (sc.session->fg.pres.running && sc.session->fg.pres.variable) {
                        in.fill = 16; // (three frames kept: see the presenter)
                        in.chain = eye_key; // (DLSS 5's result straight from the engine, when it is kept there)
                    }
                    if (v < 2) sc.session->fg.captured_frame[v] = frame;
                }
                run_capture = capture.n > 0;
            }
            // Edge fill: the finished eye images go into the fill's own history (the newest frame) - every
            // kFillEvery-th game frame (4.6.0): the fill is a soft extension at the edge of view, and its layer
            // carries the pose it was made with, so the runtime turns it with the head in between like any layer.
            // Captured and remade every frame, it cost the most of edge fill's frame rate (The Witcher 2: two
            // 4352x2668 eyes copied and ingested every frame for a 1536x824 rim).
            // (4.6.3) Every game frame again - but between the whole captures only the image's rim (four side
            // strips, about a seventh of the pixels: EyePlan::rim_in): the rim is what the fill is made of, and a
            // fill two frames older than the picture did not meet it in motion (a seam that came and went 24
            // times a second in stick turns and while walking).
            if (sc.color && sc.session && FillActive() && !sc.session->fill.skip && !sc.uses.empty() && !sc.uses.front().quad &&
                sc.uses.front().view_count == 2 && BuildEyeBatch(sc, index, fillcap)) {
                FillState& fl = sc.session->fill;
                for (int i = 0; i < fillcap.n; ++i) {
                    EyeInput& in = fillcap.in[i];
                    const uint32_t v = fillcap.use[i].view;
                    in.key = FillKey(*sc.session, v, 0);
                    in.full = true;
                    in.has_gaze = false;
                    in.fg_op = 1;
                    in.fg_view = kFillViewBase + v;
                    in.fg_frame = (uint32_t)frame;
                    if (v < 2) {
                        const bool whole = fl.whole[v] < 0 || frame - fl.whole[v] >= FillWholeEvery(rt.Current().fill_mode) || frame < fl.whole[v];
                        if (whole) fl.whole[v] = frame;
                        else in.fill = 32; // the rim only (the engine grants it when it holds a whole capture)
                    }
                }
                run_fill = fillcap.n > 0;
            }
            if (sc.color && rt.Active(Api::OpenXR)) {
                if (sc.uses.empty())
                    NVR_LOG_ONCE("openxr: swapchain %ux%u released but not shown in a projection/quad layer yet (fmt %lld)",
                                 sc.info.width, sc.info.height, (long long)sc.info.format);
                run = BuildEyeBatch(sc, index, batch);
                if (run) MergeOverlappingEyes(batch);
                if (run && run_capture && var_presenter)
                    for (int i = 0; i < batch.n; ++i)
                        if (batch.use[i].view < 2 && !batch.use[i].quad) {
                            batch.in[i].chain = 1; // (the presenter shows it: it need not go back to the game)
                            batch.in[i].fg_view = batch.use[i].view;
                            batch.in[i].fg_frame = (uint32_t)frame;
                        }
                // An alternate-eye game that sends both eyes every frame (XRBridge32's host, vrframework
                // mods): the other eye is a copy of its last image, and while the game is slower than the
                // headset the whole pair is sent again unchanged. Those images are marked: the engine gives
                // their last result back when the camera is exactly the same (4.5.4 - DLSS 5 ran up to six
                // times per game frame there). A frame whose two poses are both as last time is a repeat.
                if (run && sc.session && sc.session->fg.aer && sc.session->fg.aer_copied) {
                    const FgState& fs = sc.session->fg;
                    const bool pair_again = t_submitted && t_submitted_n == 2 && fs.aer_pose_ok &&
                                            memcmp(&t_submitted[0].pose, &fs.aer_pose[0], sizeof(XrPosef)) == 0 &&
                                            memcmp(&t_submitted[1].pose, &fs.aer_pose[1], sizeof(XrPosef)) == 0;
                    const int stale = fs.aer_stale_last >= 0 ? 1 - fs.aer_stale_last : -1;
                    for (int i = 0; i < batch.n; ++i)
                        if (pair_again || (int)batch.use[i].view == stale) batch.in[i].repeat = 1;
                }
            } else if (!sc.color) {
                NVR_LOG_ONCE("openxr: swapchain %ux%u skipped (usage 0x%llX, samples %u, faces %u, flags 0x%llX)",
                             sc.info.width, sc.info.height, (unsigned long long)sc.info.usageFlags, sc.info.sampleCount,
                             sc.info.faceCount, (unsigned long long)sc.info.createFlags);
            } else {
                NVR_LOG_ONCE("openxr: frames are released but processing is off or another path owns them (the reason is logged above)");
            }
        } else if (it == g.swapchains.end()) {
            NVR_LOG_ONCE("openxr: a swapchain this layer never saw created is released (a layer above made it) - passed on");
        }
    }
    if (run || run_capture || run_fill) {
        in_batch = true;
        if (run) RunEyeBatch(batch);
        if (run_capture && var_presenter) {
            // at most one frame handed over is still waiting for its moment: the one this picture replaces in the history (four
            // are kept) is no longer shown. The presenter needs g.work to get there.
            work.unlock();
            {
                FgPresenter& P = ps->fg.pres;
                std::unique_lock<std::mutex> lk(P.mx);
                ++P.capture_waiting; // (it takes the next one at once then: the game is not held up)
                P.cv.wait_for(lk, std::chrono::seconds(1), [&] { return P.stop || XR_FAILED(P.fail) || P.popped + 1 >= P.pushed; });
                --P.capture_waiting;
            }
            if (!work.try_lock_for(std::chrono::seconds(10))) run_capture = false;
            else {
                std::lock_guard<std::mutex> l(g.mutex);
                if (!g.swapchains.count(swapchain)) run_capture = run_fill = false; // (destroyed meanwhile)
            }
        }
        if (run_capture) RunEyeBatch(capture, true);
        if (run_fill) {
            RunEyeBatch(fillcap, true);
            // the fill history holds this frame only where it really went in: a failed capture
            // (the engine busy, out of memory) must not be shown with this frame's pose
            std::lock_guard<std::mutex> l(g.mutex);
            for (int i = 0; i < fillcap.n; ++i) {
                const uint32_t v = fillcap.use[i].view;
                if (v < 2 && (fillcap.done[i] || FgTestPresenter()) && fillcap.s) fillcap.s->fill.captured[v] = (int64_t)fillcap.in[i].fg_frame;
            }
        }
        in_batch = false;
    }
    if (work.owns_lock()) work.unlock();
    
    return g.next.ReleaseSwapchainImage(swapchain, ri);
}


// Releases are held until the game's xrEndFrame (DLSS 5 then gets the exact camera of each image,
// from the views it is submitted with). Games that render with poses of their own (Shadow of the
// Tomb Raider VR, Dishonored VR: 300-400 of 600 frames with poses never located) or a frame ahead
// (NieR:Automata VR, XRBridge32 games) had DLSS 5's motion from a guessed pose: the processed
// fovea dragged behind the head turn against the unprocessed rest of the view.
bool DeferReleases() {
    static const bool off = GetEnvironmentVariableW(L"NVR_NO_DEFER", nullptr, 0) != 0;
    return !off && Runtime::Get().Current().xr_defer_release;
}

// The held releases of `sc` (or of every swapchain of `s`), processed and passed on.
// `scene`: the projection layer the game submits now (its views' cameras), or null.
void FlushHeld(Session* s, XrSwapchain only, const XrCompositionLayerProjection* scene) {
    struct Item { XrSwapchain sc; uint32_t index; int64_t frame; bool in_scene; };
    std::vector<Item> items;
    {
        std::lock_guard<std::mutex> l(g.mutex);
        for (auto& [h, sc] : g.swapchains) {
            if ((only && h != only) || (!only && sc->session != s) || sc->held.empty()) continue;
            bool in_scene = false;
            if (scene)
                for (uint32_t v = 0; v < scene->viewCount; ++v) in_scene |= scene->views[v].subImage.swapchain == h;
            for (auto& e : sc->held) items.push_back(Item{h, e.first, e.second, in_scene});
            sc->held.clear();
        }
    }
    for (const Item& it : items) {
        t_submitted = it.in_scene ? scene->views : nullptr;
        t_submitted_n = it.in_scene ? scene->viewCount : 0;
        const XrResult r = ProcessReleased(it.sc, it.index, it.frame, nullptr);
        t_submitted = nullptr;
        t_submitted_n = 0;
        if (XR_FAILED(r)) NVR_LOG_ONCE("openxr: a held release was refused by the runtime (0x%X)", (unsigned)r);
    }
}
void FlushHeldSwapchain(XrSwapchain sc) {
    bool any = false;
    {
        std::lock_guard<std::mutex> l(g.mutex);
        auto it = g.swapchains.find(sc);
        any = it != g.swapchains.end() && !it->second->held.empty();
    }
    if (any) FlushHeld(nullptr, sc, nullptr);
}

static XrResult Impl_xrReleaseSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* ri) {
    // A mod that hooks the GPU submit (ExecuteCommandLists / Present) and does
    // its VR frame from there can call back into OpenXR while our copies are
    // submitted on this thread: pass that call straight on (taking g.work a
    // second time on the same thread would hang the game)
    if (t_in_batch) {
        NVR_LOG_ONCE("openxr: xrReleaseSwapchainImage called again from inside our own submit (a mod's GPU hook) - passed on");
        
        return Fwd(g.next.ReleaseSwapchainImage(swapchain, ri));
    }
    uint32_t index = 0;
    int64_t frame = 0;
    bool known = false, hold = false;
    {
        std::lock_guard<std::mutex> l(g.mutex);
        auto it = g.swapchains.find(swapchain);
        if (it != g.swapchains.end() && !it->second->acquired.empty()) {
            Swapchain& sc = *it->second;
            index = sc.acquired.front();
            sc.acquired.pop_front();
            sc.last_release = g.frame_no;
            frame = g.frame_no;
            known = true;
            hold = sc.color && sc.session && (!ri || !ri->next) && DeferReleases();
            if (hold) {
                // which located views each pose way gives now, as an immediate release
                // would have seen them (xrEndFrame's pose check compares against them)
                PickViews(*sc.session);
                sc.held.emplace_back(index, frame);
                NVR_LOG_ONCE("openxr: releases are processed at xrEndFrame, with the cameras the images are submitted with");
            }
        } else if (it == g.swapchains.end()) {
            NVR_LOG_ONCE("openxr: a swapchain this layer never saw created is released (a layer above made it) - passed on");
        }
    }
    if (hold) return Fwd(XR_SUCCESS); // (held: answered - processed and passed on at xrEndFrame)
    if (!known) { return Fwd(g.next.ReleaseSwapchainImage(swapchain, ri)); }
    return Fwd(ProcessReleased(swapchain, index, frame, ri));
}

static XrResult Impl_xrBeginFrame(XrSession session, const XrFrameBeginInfo* bi) {
    Session* s = nullptr;
    {
        std::lock_guard<std::mutex> l(g.mutex);
        s = FindSession(session);
    }
    if (s && s->fg.pres.running) { // the presenter owns the runtime's frames: the game's begin is ours to answer
        {
            // (no call-order error for the game, ever: an Unreal / UEVR loop has waited for this frame
            // before it ended the last one - games quit on such an error)
            std::lock_guard<std::mutex> l(s->fg.pres.mx);
            s->fg.pres.game_begun = true;
        }
        std::lock_guard<std::mutex> l(g.mutex);
        if (!s->waited.empty()) { s->begun_time = s->waited.back(); s->waited.clear(); }
        else s->begun_time = s->display_time;
        s->picked = false;
        s->used_seq = 0;
        s->fg.begun_time = 0;
        s->fg.begun_render = true;
        return Fwd(XR_SUCCESS);
    }
    if (s) {
        // The runtime frame the game waited for may have gone to an extra
        // frame of frame generation: then a frame of its own first.
        FgState& f = s->fg;
        std::unique_lock<std::mutex> lk(f.mx);
        // (4.7.0, GitHub issue #2) The game's own waited frame, not taken: begun at once. Before, this waited for
        // any xrWaitFrame of the game still running - but in Unreal (two threads) that is already the NEXT frame's
        // wait, which the runtime holds until this very xrBeginFrame: 200 ms lost each such frame (5-8 fps; the
        // image shaking "on FPS drops", when the render thread falls behind), with everything in the app off.
        // Only frame generation's own frame in progress (it may take the slot) and, when the slot is gone, the
        // game's wait in flight (it brings a new one) are waited for.
        if (f.inner_busy) f.cv.wait_for(lk, std::chrono::milliseconds(200), [&] { return !f.inner_busy; });
        if (!f.waited_unbegun && f.app_wait_active) f.cv.wait_for(lk, std::chrono::milliseconds(200), [&] { return f.waited_unbegun || !f.app_wait_active; });
        if (!f.waited_unbegun && !f.app_wait_active) {
            f.own_wait_active = true;
            lk.unlock();
            XrFrameState fs{XR_TYPE_FRAME_STATE};
            XrResult wr;
            { wr = g.next.WaitFrame(session, nullptr, &fs); }
            lk.lock();
            f.own_wait_active = false;
            if (XR_SUCCEEDED(wr)) {
                f.waited_fs = fs;
                f.waited_unbegun = true;
            }
            f.cv.notify_all();
        }
        f.begun_time = f.waited_unbegun ? f.waited_fs.predictedDisplayTime : 0;
        f.begun_render = f.waited_unbegun ? (bool)f.waited_fs.shouldRender : true;
        f.begun_m = f.waited_m;
        f.waited_unbegun = false;
    }
    XrResult r;
    {
        
        r = Fwd(g.next.BeginFrame(session, bi));
    }
    if (XR_SUCCEEDED(r)) {
        std::lock_guard<std::mutex> l(g.mutex);
        if (Session* ss = FindSession(session)) {
            // xrBeginFrame belongs to the last xrWaitFrame (a second xrWaitFrame
            // waits for this xrBeginFrame, so only one can be open)
            if (!ss->waited.empty()) { ss->begun_time = ss->waited.back(); ss->waited.clear(); }
            else ss->begun_time = ss->display_time;
            ss->picked = false;
            ss->used_seq = 0;
        }
    }
    return r;
}

static XrResult Impl_xrWaitFrame(XrSession session, const XrFrameWaitInfo* wi, XrFrameState* fs) {
    Session* s = nullptr;
    {
        std::lock_guard<std::mutex> l(g.mutex);
        s = FindSession(session);
    }
    if (s) { // frame generation's presenter: on / off between two game frames; while on, the game's frames are its own
        const Settings& pst = Runtime::Get().Current();
        const bool want = PresenterWanted(*s, pst);
        if (want && !s->fg.pres.running) StartPresenter(*s, session);
        else if (!want && s->fg.pres.running) StopPresenter(*s);
        if (s->fg.pres.running) {
            const XrResult pr = PresenterWait(*s, fs);
            if (XR_SUCCEEDED(pr)) return Fwd(pr);
            StopPresenter(*s);
            // a lost / stopped session: the game must hear it. Anything else (the presenter's own
            // trouble): not the game's - this frame is an ordinary one, and after a second time the
            // presenter stays off for this session (frame generation goes on in the game's loop)
            if (pr == XR_ERROR_SESSION_LOST || pr == XR_ERROR_INSTANCE_LOST || pr == XR_SESSION_LOSS_PENDING) return pr;
            const bool refused = pr == XR_ERROR_LAYER_INVALID || pr == XR_ERROR_VALIDATION_FAILURE || pr == XR_ERROR_SWAPCHAIN_RECT_INVALID ||
                                 pr == XR_ERROR_LAYER_LIMIT_EXCEEDED;
            if (refused || ++s->fg.pres.failures >= 2) {
                s->fg.pres.disabled = true;
                Log("framegen: presenter stopped twice by errors (0x%X) - off for this session, frame generation in the game's loop", (unsigned)pr);
            } else {
                Log("framegen: presenter stopped by an error (0x%X) - this frame is an ordinary one, the presenter starts again", (unsigned)pr);
            }
        }
    }
    if (s) { // frame generation's extra frames go first (see the frame generation section)
        std::unique_lock<std::mutex> lk(s->fg.mx);
        // (bounded: frame generation's own frame stuck must never hang the game's loop - after 2 s the
        // game's wait goes on; only our own runtime wait still running is waited for, as two may never overlap)
        if (!s->fg.cv.wait_for(lk, std::chrono::milliseconds(2000), [&] { return !s->fg.inner_busy && !s->fg.own_wait_active; })) {
            NVR_LOG_ONCE("framegen: its own frame took over 2 s - the game's frame goes on");
            s->fg.cv.wait_for(lk, std::chrono::milliseconds(3000), [&] { return !s->fg.own_wait_active; });
        }
        s->fg.app_wait_active = true;
    }
    XrResult r = Fwd(g.next.WaitFrame(session, wi, fs));
    if (!s) return r;
    const Settings& st = Runtime::Get().Current();
    int m = 1;
    {
        std::lock_guard<std::mutex> lk(s->fg.mx);
        FgState& f = s->fg;
        f.app_wait_active = false;
        if (XR_SUCCEEDED(r) && fs) {
            f.waited_unbegun = true;
            f.waited_fs = *fs;
            if (fs->predictedDisplayPeriod > 0) HeadsetPeriod(*s, session, fs->predictedDisplayPeriod);
            m = FgEnabled(*s, st) && fs->shouldRender ? FgMultiplier(*s, st) : 1;
            f.waited_m = m;
            f.wait_return_qpc = Qpc();
            // the game's frame is seen (m - 1) frames later (interpolation): it
            // predicts its poses for then; the runtime's reprojection does the rest
            if (m > 1 && st.fg_latency == 0 && f.period > 0) fs->predictedDisplayTime += (XrTime)(m - 1) * f.period;
            if (m > 1 && f.period > 0) fs->predictedDisplayPeriod = f.period * m;
            if (m > 1 && !f.logged_on) {
                f.logged_on = true;
                Log("framegen: on - %s, %s, %s, the game at 1/%d of the headset's %.0f Hz", st.fg_method == 2 ? "DLSS Gen (NVIDIA DLSS Frame Generation)" : "FidelityFX-style optical flow",
                    st.fg_latency == 1 ? "extrapolation" : "interpolation", FgMode(st) == 3 ? "adaptive" : (std::to_string(m) + "x").c_str(), m,
                    f.period > 0 ? 1e9 / f.period : 0.0);
            }
        }
        f.cv.notify_all();
    }
    if (XR_SUCCEEDED(r) && fs) {
        std::lock_guard<std::mutex> l(g.mutex);
        s->display_time = fs->predictedDisplayTime;
        s->waited.push_back(fs->predictedDisplayTime);
        while (s->waited.size() > 4) s->waited.pop_front();
    }
    return r;
}

// ---- Camera: world-fixed reference spaces and locating in them ----
static XrResult Impl_xrCreateReferenceSpace(XrSession session, const XrReferenceSpaceCreateInfo* ci, XrSpace* space) {
    const XrResult r = Fwd(g.next.CreateReferenceSpace(session, ci, space));
    if (XR_SUCCEEDED(r) && ci && space) {
        std::lock_guard<std::mutex> l(g_cam_mx);
        if (ci->referenceSpaceType != XR_REFERENCE_SPACE_TYPE_VIEW) g_cam_spaces.insert(*space);
        else g_view_spaces.insert(*space);
    }
    return r;
}
static XrResult Impl_xrDestroySpace(XrSpace space) {
    {
        std::lock_guard<std::mutex> l(g_cam_mx);
        g_cam_spaces.erase(space);
        g_view_spaces.erase(space);
    }
    return Fwd(g.next.DestroySpace(space));
}
// rotate v by quaternion q
static XrVector3f QRot(const XrQuaternionf& q, const XrVector3f& v) {
    const XrVector3f u{q.x, q.y, q.z};
    const float s = q.w;
    const float d = u.x * v.x + u.y * v.y + u.z * v.z, uu = u.x * u.x + u.y * u.y + u.z * u.z;
    const XrVector3f c{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    return XrVector3f{2 * d * u.x + (s * s - uu) * v.x + 2 * s * c.x, 2 * d * u.y + (s * s - uu) * v.y + 2 * s * c.y,
                      2 * d * u.z + (s * s - uu) * v.z + 2 * s * c.z};
}
static XrResult Impl_xrLocateSpace(XrSpace space, XrSpace base, XrTime time, XrSpaceLocation* loc) {
    const XrResult r = Fwd(g.next.LocateSpace(space, base, time, loc));
    if (XR_FAILED(r) || !loc || !(loc->locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) return r;
    float ob[3], os[3];
    const bool mb = CamOffset(base, ob), ms = CamOffset(space, os);
    // the head itself while the game renders from its located eyes: the real pose (see g_cam_views_world)
    if ((mb && !ms) || (ms && !mb)) {
        const XrSpace head = mb ? space : base;
        bool is_head;
        {
            std::lock_guard<std::mutex> l(g_cam_mx);
            is_head = g_view_spaces.count(head) != 0;
        }
        if (is_head && GetTickCount64() - g_cam_views_world.load() < 3000) return r;
    }
    if (mb && !ms) { // a hand / the head in the moved world: shifted with it
        loc->pose.position.x += ob[0]; loc->pose.position.y += ob[1]; loc->pose.position.z += ob[2];
    } else if (ms && !mb) { // the moved world seen from the head: its origin moved the other way
        // (the space's origin is at -o in its real self; in `base` that is pose * (-o))
        const XrVector3f d = QRot(loc->pose.orientation, XrVector3f{-os[0], -os[1], -os[2]});
        loc->pose.position.x += d.x; loc->pose.position.y += d.y; loc->pose.position.z += d.z;
    }
    return r;
}

static XrResult Impl_xrLocateViews(XrSession session, const XrViewLocateInfo* li, XrViewState* vs,
                                                 uint32_t cap, uint32_t* count, XrView* views) {
    XrResult r = Fwd(g.next.LocateViews(session, li, vs, cap, count, views));
    const bool primary = li && (li->viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO ||
                                li->viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO ||
                                li->viewConfigurationType == (XrViewConfigurationType)1000037000 /* stereo with foveated inset */);
    if (XR_SUCCEEDED(r) && views && cap && primary) { // secondary views (e.g. MSFT first-person observer) ignored
        std::lock_guard<std::mutex> l(g.mutex);
        if (Session* s = FindSession(session)) {
            s->view_config = li->viewConfigurationType;
            s->views.assign(views, views + std::min(*count, cap)); // the real eye poses (motion vectors)
            s->views_valid = vs && (vs->viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
            Session::Located& e = s->located[s->located_seq % 8];
            e.seq = ++s->located_seq;
            e.time = li->displayTime;
            e.valid = s->views_valid;
            e.views = s->views;
            // 3D Strength: the app renders each eye pair from a wider eye
            // distance (around the pair's middle); xrEndFrame gives the runtime
            // the real poses back, so its reprojection does not undo it
            static const bool anticheat = !AntiCheatInProcess().empty();
            const float k = anticheat ? 1.f : Runtime::Get().StereoScale(Api::OpenXR);
            s->boost = k;
            const bool pos_valid = vs && (vs->viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT);
            const uint32_t n = std::min(*count, cap);
            if (std::fabs(k - 1.f) > 1e-4f && pos_valid)
                for (uint32_t i = 0; i + 1 < n; i += 2) {
                    XrVector3f& a = views[i].pose.position;
                    XrVector3f& b = views[i + 1].pose.position;
                    const XrVector3f c{(a.x + b.x) / 2, (a.y + b.y) / 2, (a.z + b.z) / 2};
                    a = XrVector3f{c.x + (a.x - c.x) * k, c.y + (a.y - c.y) * k, c.z + (a.z - c.z) * k};
                    b = XrVector3f{c.x + (b.x - c.x) * k, c.y + (b.y - c.y) * k, c.z + (b.z - c.z) * k};
                }
            else
                s->boost = 1.f;
            static float logged = 0.f;
            if (s->boost != logged) {
                logged = s->boost;
                Log("openxr: 3D Strength / World Scale %s (eye distance x%.2f)", std::fabs(s->boost - 1.f) > 1e-4f ? "on" : "off", s->boost);
            }
        }
    }
    // Camera: the game's centre moved - the app gets its eyes shifted by the offset
    if (XR_SUCCEEDED(r) && views && li && cap) {
        float o[3];
        if (CamOffset(li->space, o)) {
            g_cam_views_world = GetTickCount64();
            for (uint32_t i = 0; i < std::min(*count, cap); ++i) {
                views[i].pose.position.x += o[0]; views[i].pose.position.y += o[1]; views[i].pose.position.z += o[2];
            }
        }
    }
    return r;
}

static XrResult Impl_xrEndFrame(XrSession session, const XrFrameEndInfo* fe) {
    // the game's own work ends here (frame generation's pacing): the processing of its
    // images that follows (held releases) is ours, not the game's
    const int64_t end_entry = Qpc();
    const XrCompositionLayerProjection* fg_scene = nullptr;
    {
        std::lock_guard<std::mutex> l(g.mutex);
        Session* s = FindSession(session);
        if (s && fe) {
            static int described = 0; // the first frames' layer stack, for troubleshooting
            if (described < 3 && fe->layerCount) {
                ++described;
                char list[256] = {};
                size_t len = 0;
                for (uint32_t i = 0; i < fe->layerCount && i < 12 && len + 24 < sizeof list; ++i) {
                    const XrCompositionLayerBaseHeader* h = fe->layers[i];
                    const int t = h ? (int)h->type : 0;
                    len += snprintf(list + len, sizeof list - len, "%s%s", i ? ", " : "",
                                    t == XR_TYPE_COMPOSITION_LAYER_PROJECTION ? "projection" :
                                    t == XR_TYPE_COMPOSITION_LAYER_QUAD ? "quad" : "other");
                }
                Log("openxr: frame with %u layer(s): %s", fe->layerCount, list);
            }
            std::map<Swapchain*, std::vector<Use>> uses;
            // Pick the scene among the projection layers. Not simply the
            // first: UEVR puts a dummy projection layer first when Virtual
            // Desktop runs, and some apps add hand / overlay projection layers
            // with alpha. The scene is drawn into this frame (its swapchains
            // were released lately), opaque, and the largest.
            const XrCompositionLayerProjection* scene = nullptr;
            int64_t best = -1;
            int projections = 0;
            for (uint32_t i = 0; i < fe->layerCount; ++i) {
                const XrCompositionLayerBaseHeader* h = fe->layers[i];
                if (!h || h->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
                ++projections;
                auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(h);
                bool live = false;
                int64_t area = 0;
                for (uint32_t v = 0; v < p->viewCount; ++v) {
                    const XrSwapchainSubImage& si = p->views[v].subImage;
                    auto it = g.swapchains.find(si.swapchain);
                    if (it == g.swapchains.end()) continue;
                    live |= it->second->last_release >= g.frame_no - 2;
                    area += (int64_t)si.imageRect.extent.width * si.imageRect.extent.height;
                }
                const bool alpha = (p->layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) != 0;
                const int64_t score = (live ? (1ll << 62) : 0) + (alpha ? 0 : (1ll << 61)) + std::min<int64_t>(area, (1ll << 60));
                if (score > best) { best = score; scene = p; }
            }
            if (projections > 1 && scene && scene->viewCount) {
                auto it = g.swapchains.find(scene->views[0].subImage.swapchain);
                if (it != g.swapchains.end())
                    NVR_LOG_ONCE("openxr: %d projection layers per frame - scene = the live, opaque, largest one (swapchain %ux%u)",
                                 projections, it->second->info.width, it->second->info.height);
            }
            if (scene) {
                fg_scene = scene;
                CheckPoses(*s, *scene);
                // game render foveation: what the game's eye render targets look like, and its device
                if (scene->viewCount == 2 && Runtime::Get().Current().vrs) {
                    for (uint32_t v = 0; v < 2; ++v)
                        VrsSetEye((int)v, (uint32_t)scene->views[v].subImage.imageRect.extent.width,
                                  (uint32_t)scene->views[v].subImage.imageRect.extent.height, ToTan(scene->views[v].fov));
                    if (s->gfx == Gfx::D3D11) VrsAttachD3D11(s->d3d11);
                    else if (s->gfx == Gfx::D3D12 && s->d3d12) {
                        ID3D12Device* d = nullptr;
                        if (SUCCEEDED(s->d3d12->GetDevice(IID_PPV_ARGS(&d))) && d) { VrsAttachD3D12(d); d->Release(); }
                    }
                }
                for (uint32_t v = 0; v < scene->viewCount; ++v) {
                    const XrSwapchainSubImage& si = scene->views[v].subImage;
                    auto it = g.swapchains.find(si.swapchain);
                    if (it == g.swapchains.end()) continue;
                    uses[it->second].push_back(Use{v, si.imageRect, si.imageArrayIndex, scene->viewCount});
                }
            }
            // No projection layer: flat-to-VR mods show the game on quad
            // "virtual screens" (menus, cutscenes, theatre modes).
            // Only after a run of such frames: a game that sends a few quad-only
            // frames between its stereo frames (HUD or loading frames) would
            // otherwise have its HUD processed on and off - flicker.
            if (uses.empty()) ++s->no_projection_frames;
            else s->no_projection_frames = 0;
            if (uses.empty() && s->no_projection_frames >= 45 && Runtime::Get().Current().xr_quad_screens) {
                for (uint32_t i = 0; i < fe->layerCount; ++i) {
                    const XrCompositionLayerBaseHeader* h = fe->layers[i];
                    if (!h || h->type != XR_TYPE_COMPOSITION_LAYER_QUAD) continue;
                    auto* q = reinterpret_cast<const XrCompositionLayerQuad*>(h);
                    const XrSwapchainSubImage& si = q->subImage;
                    if (si.imageRect.extent.width < 320 || si.imageRect.extent.height < 240) continue; // HUD / UI bits
                    auto it = g.swapchains.find(si.swapchain);
                    if (it == g.swapchains.end()) continue;
                    const uint32_t view = q->eyeVisibility == XR_EYE_VISIBILITY_RIGHT ? 1 : 0;
                    bool dup = false;
                    for (auto& u : uses[it->second]) dup |= u.view == view && u.array_index == si.imageArrayIndex;
                    if (dup) continue;
                    uses[it->second].push_back(Use{view, si.imageRect, si.imageArrayIndex, 2, true});
                }
                if (!uses.empty()) NVR_LOG_ONCE("openxr: frames without a projection layer - processing the quad virtual screen(s)");
            }
            // The swapchains of this frame get its eye layout. One that is not
            // in this frame keeps its own for a while: the layout is learned at
            // EndFrame but used at the next release, so clearing it on a single
            // frame without it (a menu or loading frame in between, alternate-eye
            // frames) left the next stereo frame without DLSS 5 - a flash.
            // A quad virtual screen stops at once when the stereo view returns.
            for (auto& [h, sc] : g.swapchains) {
                if (sc->session != s || uses.count(sc) || sc->uses.empty()) continue;
                const bool quad_screen = sc->uses.front().quad;
                if ((quad_screen && s->no_projection_frames == 0) || g.frame_no - sc->uses_frame > 90) sc->uses.clear();
            }
            for (auto& [sc, list] : uses) {
                sc->uses = std::move(list);
                sc->uses_frame = g.frame_no;
            }
            ++g.frame_no;
            Runtime& rt = Runtime::Get();
            rt.Tick();
            rt.FrameDone(Api::OpenXR, GfxName(s->gfx), g.runtime_name.c_str(), s->gaze_valid);
        }
    }
    // The images released for this frame: processed now, with the cameras they are submitted with
    {
        Session* hs = nullptr;
        {
            std::lock_guard<std::mutex> l(g.mutex);
            hs = FindSession(session);
        }
        if (hs && !t_in_batch) FlushHeld(hs, XR_NULL_HANDLE, fg_scene);
    }
    // 3D Strength: the runtime gets the real eye poses (the app rendered from
    // the widened ones): each projection layer's eye pair is narrowed back
    float k = 1.f;
    Session* fs_session = nullptr;
    {
        std::lock_guard<std::mutex> l(g.mutex);
        if (Session* s = FindSession(session)) { k = s->boost; fs_session = s; }
    }
    // ---- frame generation ----
    XrTime real_time = fe ? fe->displayTime : 0;
    if (fs_session && fe) {
        Session& s = *fs_session;
        FgState& f = s.fg;
        const Settings& st = Runtime::Get().Current();
        bool on = FgEnabled(s, st);
        if (fg_scene && fg_scene->viewCount == 2) {
            int caps = (f.captured_frame[0] >= 0) + (f.captured_frame[1] >= 0);
            // one view with exactly last frame's pose while the other moved on, the stale
            // one alternating between the eyes: alternate-eye rendering too
            const XrPosef p0 = fg_scene->views[0].pose, p1 = fg_scene->views[1].pose;
            int dec = 2;
            bool repeat = false;
            if (f.aer_pose_ok) {
                const bool same0 = memcmp(&p0, &f.aer_pose[0], sizeof p0) == 0, same1 = memcmp(&p1, &f.aer_pose[1], sizeof p1) == 0;
                // neither eye's pose changed: the same pair again - an app that repeats its last frame while
                // the game is slower than the headset (XRBridge32's host does, with same-tick AER and a heavy
                // load). That says nothing about how the game renders: before 4.5.4 it counted as "both eyes
                // new", and an alternate-eye game was taken for a normal one and back every second - the
                // presenter restarted each time (and the history switch it brought could crash).
                repeat = same0 && same1;
                if (same0 != same1) {
                    const int stale = same0 ? 0 : 1;
                    if (caps == 2 && stale != f.aer_stale_last && f.aer_stale_last >= 0) { caps = 1; f.aer_copied = true; }
                    f.aer_stale_last = stale;
                } else if (!same0) { // both moved: a normal stereo frame - clearly both eyes new
                    f.aer_stale_last = -1;
                    dec = 4;
                }
            }
            f.aer_pose[0] = p0; f.aer_pose[1] = p1; f.aer_pose_ok = true;
            if (repeat) {
            } else if (caps == 1) f.aer_hits = std::min(f.aer_hits + 1, 24);
            else if (caps == 2) f.aer_hits = std::max(f.aer_hits - dec, 0);
            const bool aer = f.aer ? f.aer_hits > 0 : f.aer_hits >= 6;
            if (aer) f.aer_seen = GetTickCount64();
            if (aer != f.aer) {
                f.aer = aer;
                if (!aer) f.aer_copied = false;
                Log(aer ? "framegen: the game renders one eye per frame (alternate-eye rendering) - each eye is made from its own "
                          "frames, both at the same moment"
                        : "framegen: both eyes are rendered every frame again");
            }
            // each eye's own history (what went into the generator this frame)
            for (uint32_t v = 0; v < 2; ++v) {
                if (f.captured_frame[v] < 0 || f.captured_frame[v] == f.cap_frame[v][0]) continue;
                f.cap_frame[v][1] = f.cap_frame[v][0];
                f.cap_pose[v][1] = f.cap_pose[v][0];
                f.cap_frame[v][0] = f.captured_frame[v];
                f.cap_pose[v][0] = fg_scene->views[v].pose;
            }
        }
        if (!on) for (auto& c : f.cap_frame) c[0] = c[1] = -1; // (off: a fresh start when it comes back)
        const int64_t now = Qpc();
        if (on && f.wait_return_qpc && !f.pres.running) {
            f.pacer.cap = FgCapFor(st);
            f.pacer.Update(FgMode(st), st.fg_fill, QpcMs(std::max<int64_t>(0, end_entry - f.wait_return_qpc)), f.last_end_qpc ? QpcMs(now - f.last_end_qpc) : 0.0,
                           (f.raw_period ? f.raw_period : f.period) / 1e6, "framegen", true /* the runtime's own display period */);
        }
        f.last_end_qpc = now;
        if (on && !f.pres.running) {
            ++f.stat_game;
            if (!f.stat_qpc) { f.stat_qpc = now; f.stat_gen = f.generated; f.stat_sub = f.submitted; f.stat_game = 0; }
            else if (QpcMs(now - f.stat_qpc) >= 30000.0) {
                const double sec = QpcMs(now - f.stat_qpc) / 1000.0;
                const double period_ms = (f.raw_period ? f.raw_period : f.period) / 1e6;
                Log("framegen (the game's loop): game %.1f fps, %.1f frames/s to the headset (%.1f made) of its %.0f Hz; multiplier %d%s",
                    f.stat_game / sec, (double)(f.submitted - f.stat_sub) / sec, (double)(f.generated - f.stat_gen) / sec,
                    period_ms > 0 ? 1000.0 / period_ms : 0.0, f.pacer.m,
                    period_ms > 0 && (double)(f.submitted - f.stat_sub) / sec < 0.8 * 1000.0 / period_ms
                        ? " - below the headset's rate: the GPU is likely full (DLSS 5's cost, the eye size, the flow's preset)" : "");
                f.stat_qpc = now; f.stat_gen = f.generated; f.stat_sub = f.submitted; f.stat_game = 0;
            }
        } else f.stat_qpc = 0;
        if (!f.pres.running && f.pres.orphan_end) {
            // the frame the game began while the presenter ran, ended after it stopped: the runtime
            // never began it (its images are released and processed above) - finished here
            f.pres.orphan_end = false;
            return Fwd(XR_SUCCESS);
        }
        if (f.pres.running) { // the presenter shows it: the game's frame is copied and handed over
            {
                std::lock_guard<std::mutex> l(f.pres.mx);
                f.pres.game_begun = false; // (a frame the runtime began before the presenter started: shown by it too)
            }
            const XrCompositionLayerProjection* sc = fg_scene && fg_scene->viewCount == 2 ? fg_scene : nullptr;
            if (sc)
                if (EngineApi* eng = LastEngine()) // the engine's history gets the poses the game submitted
                    for (uint32_t v = 0; v < 2; ++v) {
                        if (f.captured_frame[v] < 0) continue;
                        EyeInput in;
                        in.fg_op = 3;
                        in.fg_view = v;
                        in.fg_frame = (uint32_t)f.captured_frame[v];
                        in.has_pose = true;
                        in.orientation = ToQuat(sc->views[v].pose.orientation);
                        in.fov = ToTan(sc->views[v].fov);
                        EyePlan dummy;
                        eng->Plan(in, dummy);
                    }
            auto rec = CopyFrame(fe, sc, k);
            if (MirrorWanted(st)) { // (4.7.3) the game's other layers: our own copies
                std::unique_lock<std::timed_mutex> work(g.work, std::defer_lock);
                if (t_in_batch || WorkFor(work, "xrEndFrame (the presenter's copies)")) MirrorLayers(s, *rec); // (else: as the game sent them)
                if ((g.frame_no & 255) == 0) MirrorsDrop(s, XR_NULL_HANDLE, true);
            }
            for (int v = 0; v < 2; ++v) rec->frame[v] = f.captured_frame[v] >= 0 ? f.captured_frame[v] : f.cap_frame[v][0];
            f.captured_frame[0] = f.captured_frame[1] = -1;
            {
                std::lock_guard<std::mutex> l(f.pres.mx);
                while (f.pres.queue.size() >= 3) { // (a game far ahead of the headset: its oldest waiting frame is dropped)
                    f.pres.queue.pop_front();
                    ++f.pres.popped;
                    ++f.pres.consumed;
                }
                rec->t = f.pres.open_t;
                f.pres.queue.push_back(rec);
                f.pres.newest = rec;
                ++f.pres.pushed;
                f.pres.game_frame_open = false;
                f.pres.cv.notify_all();
            }
            return Fwd(XR_SUCCESS);
        }
        if (f.begun_time) real_time = f.begun_time; // the game may have been told a later time (see xrWaitFrame)
        if (on && (f.begun_m > 1 || st.fg_aer == 1 || f.aer_auto) && fg_scene && fg_scene->viewCount == 2 && f.begun_render) {
            {
                std::lock_guard<std::mutex> lk(f.mx);
                f.inner_busy = true;
            }
            XrResult r;
            {
                std::unique_lock<std::timed_mutex> work(g.work, std::defer_lock); // the swapchains stay alive meanwhile
                if (t_in_batch || WorkFor(work, "xrEndFrame (frame generation)"))
                    r = FgEndFrame(s, session, fe, fg_scene, f.begun_m, k, std::clamp(st.fg_latency, 0, 1));
                else { // (4.7.5: the game's frame as it is - never a wait without end)
                    XrFrameEndInfo copy = *fe;
                    copy.displayTime = real_time;
                    r = RuntimeEndFrame(session, &copy, false);
                }
            }
            {
                std::lock_guard<std::mutex> lk(f.mx);
                f.inner_busy = false;
                f.captured_frame[0] = f.captured_frame[1] = -1;
            }
            f.cv.notify_all();
            return r;
        }
        // no frame made: this frame is still frame A of the next pair
        if (fg_scene && fg_scene->viewCount >= 2) {
            for (uint32_t v = 0; v < 2; ++v) { f.prev_pose[v] = fg_scene->views[v].pose; f.prev_fov[v] = fg_scene->views[v].fov; }
            f.have_prev = true;
            // the engine's history gets the poses the game submitted
            if (EngineApi* eng = LastEngine())
                for (uint32_t v = 0; v < 2; ++v) {
                    if (f.captured_frame[v] < 0) continue;
                    EyeInput in;
                    in.fg_op = 3;
                    in.fg_view = v;
                    in.fg_frame = (uint32_t)f.captured_frame[v];
                    in.has_pose = true;
                    in.orientation = ToQuat(fg_scene->views[v].pose.orientation);
                    in.fov = ToTan(fg_scene->views[v].fov);
                    EyePlan dummy;
                    eng->Plan(in, dummy);
                }
        }
        f.captured_frame[0] = f.captured_frame[1] = -1;
        if (!on) f.have_prev = f.have_prev && fg_scene;
    }
    if (fe && fe->layerCount && CamActive() && !FillActive()) return FgSubmit(session, fe, real_time, nullptr, nullptr, k); // (Camera: layers moved back)
    if (fe && fe->layerCount && FillActive()) { // (once per game frame: does the mod fill the edge itself?)
        const XrCompositionLayerProjection* fsc = fg_scene && fg_scene->viewCount == 2 ? fg_scene : FillScene(fe);
        std::lock_guard<std::mutex> l(g.mutex);
        if (Session* fs = FindSession(session)) FillUpdateNeeded(*fs, fe, fsc);
    }
    if (fe && fe->layerCount && FillActive() && (fg_scene || FillScene(fe))) { // edge fill (and Camera, 3D Strength, World Scale)
        std::unique_lock<std::timed_mutex> work(g.work, std::defer_lock);
        // the fill's own image is made under it, as frame generation's. (4.7.5) Bounded: else the game's frame as it is
        if (!t_in_batch && !WorkFor(work, "xrEndFrame (edge fill)")) {
            XrFrameEndInfo copy = *fe;
            copy.displayTime = real_time;
            return RuntimeEndFrame(session, &copy, false);
        }
        // (the scene as picked above: UEVR puts a dummy projection layer first)
        return FgSubmit(session, fe, real_time, fg_scene && fg_scene->viewCount == 2 ? fg_scene : nullptr, nullptr, k);
    }
    if (fe && real_time != fe->displayTime && !SubmitFix(k)) {
        XrFrameEndInfo copy = *fe;
        copy.displayTime = real_time;
        return RuntimeEndFrame(session, &copy, false);
    }
    if (SubmitFix(k) && fe && fe->layerCount) {
        std::vector<const XrCompositionLayerBaseHeader*> layers(fe->layers, fe->layers + fe->layerCount);
        std::vector<XrCompositionLayerProjection> projs;
        std::vector<std::vector<XrCompositionLayerProjectionView>> views;
        projs.reserve(fe->layerCount);
        views.reserve(fe->layerCount);
        for (auto& h : layers) {
            if (!h || h->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
            auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(h);
            if (p->viewCount < 2 || !p->views) continue;
            projs.push_back(*p);
            views.emplace_back(p->views, p->views + p->viewCount);
            auto& v = views.back();
            Narrow(k, v.data(), p->viewCount); // real eye distance back, Depth boost's shift
            projs.back().views = v.data();
            h = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projs.back());
        }
        XrFrameEndInfo copy = *fe;
        copy.layers = layers.data();
        copy.displayTime = real_time;
        return RuntimeEndFrame(session, &copy, false);
    }
    return RuntimeEndFrame(session, fe, false);
}

static XrResult Impl_xrSuggestInteractionProfileBindings(XrInstance instance,
                                                                       const XrInteractionProfileSuggestedBinding* sb) {
    // The app's own eye-gaze suggestions replace ours: merge ours back in.
    std::lock_guard<std::mutex> l(g.mutex);
    if (sb) EnsureGazePaths();
    if (sb && g.gaze_profile != XR_NULL_PATH && sb->interactionProfile == g.gaze_profile) {
        g.app_gaze_bindings.assign(sb->suggestedBindings, sb->suggestedBindings + sb->countSuggestedBindings);
        for (auto& [h, s] : g.sessions) {
            if (!s->gaze_action) continue;
            std::vector<XrActionSuggestedBinding> b(sb->suggestedBindings, sb->suggestedBindings + sb->countSuggestedBindings);
            b.push_back({s->gaze_action, g.gaze_binding});
            XrInteractionProfileSuggestedBinding copy = *sb;
            copy.countSuggestedBindings = (uint32_t)b.size();
            copy.suggestedBindings = b.data();
            return Fwd(g.next.SuggestInteractionProfileBindings(instance, &copy));
        }
    }
    return Fwd(g.next.SuggestInteractionProfileBindings(instance, sb));
}

static XrResult Impl_xrAttachSessionActionSets(XrSession session, const XrSessionActionSetsAttachInfo* ai) {
    std::lock_guard<std::mutex> l(g.mutex);
    Session* s = FindSession(session);
    if (s && s->gaze_set && ai) {
        std::vector<XrActionSet> sets(ai->actionSets, ai->actionSets + ai->countActionSets);
        sets.push_back(s->gaze_set);
        XrSessionActionSetsAttachInfo copy = *ai;
        copy.countActionSets = (uint32_t)sets.size();
        copy.actionSets = sets.data();
        XrResult r = Fwd(g.next.AttachSessionActionSets(session, &copy));
        if (XR_SUCCEEDED(r)) { s->attached = true; return r; }
        Log("openxr: attaching the gaze action set failed (0x%X); continuing without it", (unsigned)r);
        s->gaze_supported = false;
    }
    return Fwd(g.next.AttachSessionActionSets(session, ai));
}

static XrResult Impl_xrSyncActions(XrSession session, const XrActionsSyncInfo* si) {
    XrActionSet gaze_set = XR_NULL_HANDLE;
    {
        // the runtime call itself runs unlocked: input sync on the game thread
        // must not wait for the render thread's work
        std::lock_guard<std::mutex> l(g.mutex);
        Session* s = FindSession(session);
        if (s && s->attached) gaze_set = s->gaze_set;
    }
    if (gaze_set && si) {
        std::vector<XrActiveActionSet> sets(si->activeActionSets, si->activeActionSets + si->countActiveActionSets);
        sets.push_back({gaze_set, XR_NULL_PATH});
        XrActionsSyncInfo copy = *si;
        copy.countActiveActionSets = (uint32_t)sets.size();
        copy.activeActionSets = sets.data();
        return Fwd(g.next.SyncActions(session, &copy));
    }
    return Fwd(g.next.SyncActions(session, si));
}

// Vulkan: make sure the app's VkDevice has what the bridge needs.
static XrResult Impl_xrGetVulkanDeviceExtensionsKHR(XrInstance instance, XrSystemId system, uint32_t cap,
                                                                  uint32_t* count, char* buffer) {
    uint32_t n = 0;
    XrResult r = g.next.GetVulkanDeviceExtensionsKHR(instance, system, 0, &n, nullptr);
    if (XR_FAILED(r)) return r;
    std::string s(n, '\0');
    r = g.next.GetVulkanDeviceExtensionsKHR(instance, system, n, &n, s.data());
    if (XR_FAILED(r)) return r;
    s.resize(strlen(s.c_str()));
    std::vector<std::string> have;
    for (size_t p = 0; p < s.size();) {
        size_t q = s.find(' ', p);
        if (q == std::string::npos) q = s.size();
        if (q > p) have.push_back(s.substr(p, q - p));
        p = q + 1;
    }
    for (uint32_t i = 0; i < kVkRequiredDeviceExtensionCount; ++i) {
        const char* e = kVkRequiredDeviceExtensions[i];
        if (std::find(have.begin(), have.end(), e) != have.end()) continue;
        if (!s.empty()) s += ' ';
        s += e;
    }
    const uint32_t needed = (uint32_t)s.size() + 1;
    *count = needed;
    if (cap == 0) return XR_SUCCESS;
    if (cap < needed) return XR_ERROR_SIZE_INSUFFICIENT;
    memcpy(buffer, s.c_str(), needed);
    return XR_SUCCESS;
}

static XrResult Impl_xrCreateVulkanDeviceKHR(XrInstance instance, const XrVulkanDeviceCreateInfoKHR* ci,
                                                           VkDevice* device, VkResult* vk_result) {
    if (!ci || !ci->vulkanCreateInfo) return Fwd(g.next.CreateVulkanDeviceKHR(instance, ci, device, vk_result));
    VkDeviceCreateInfo dci = *ci->vulkanCreateInfo;
    std::vector<const char*> ext(dci.ppEnabledExtensionNames, dci.ppEnabledExtensionNames + dci.enabledExtensionCount);
    for (uint32_t i = 0; i < kVkRequiredDeviceExtensionCount; ++i) {
        bool have = false;
        for (const char* e : ext) have |= strcmp(e, kVkRequiredDeviceExtensions[i]) == 0;
        if (!have) ext.push_back(kVkRequiredDeviceExtensions[i]);
    }
    dci.enabledExtensionCount = (uint32_t)ext.size();
    dci.ppEnabledExtensionNames = ext.data();
    XrVulkanDeviceCreateInfoKHR copy = *ci;
    copy.vulkanCreateInfo = &dci;
    XrResult r = Fwd(g.next.CreateVulkanDeviceKHR(instance, &copy, device, vk_result));
    if (XR_SUCCEEDED(r) && vk_result && *vk_result == VK_SUCCESS) {
        VkRememberDevice(*device, ci->vulkanPhysicalDevice);
        return r;
    }
    Log("openxr: Vulkan device with interop extensions failed (%d); retrying unchanged", vk_result ? (int)*vk_result : 0);
    return Fwd(g.next.CreateVulkanDeviceKHR(instance, ci, device, vk_result));
}

// ---- every entry point: an error inside the layer (out of memory, a thread that can't start)
// never reaches the game or the runtime as a C++ exception (that would end the game); the call
// goes to the runtime as if the layer weren't there, and it is logged
void GuardFailed(const char* fn, const char* what) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1) < 20) Log("layer: %s stopped by an error inside " APP_NAME " (%s) - passed on to the runtime as it is", fn, what);
}
// frame generation's presenter runs this session's runtime frames (the game's begin / end are its own)
bool PresenterOwns(XrSession session) {
    std::lock_guard<std::mutex> l(g.mutex);
    Session* s = FindSession(session);
    return s && s->fg.pres.running;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrDestroyInstance(XrInstance instance) {
    CallTrace trace_("xrDestroyInstance");
    t_fwd = false;
    try {
        return Impl_xrDestroyInstance(instance);
    } catch (const std::exception& e) {
        GuardFailed("xrDestroyInstance", e.what());
    } catch (...) {
        GuardFailed("xrDestroyInstance", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime destroyed it already: never twice)
    return g.next.DestroyInstance ? g.next.DestroyInstance(instance) : XR_SUCCESS; // (not yet: destroyed once - a session left alive would fail the game's next one)
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrCreateSession(XrInstance instance, const XrSessionCreateInfo* ci, XrSession* out) {
    CallTrace trace_("xrCreateSession");
    t_fwd = false;
    try {
        return Impl_xrCreateSession(instance, ci, out);
    } catch (const std::exception& e) {
        GuardFailed("xrCreateSession", e.what());
    } catch (...) {
        GuardFailed("xrCreateSession", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.CreateSession ? g.next.CreateSession(instance, ci, out) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrEndSession(XrSession session) {
    CallTrace trace_("xrEndSession");
    t_fwd = false;
    try {
        return Impl_xrEndSession(session);
    } catch (const std::exception& e) {
        GuardFailed("xrEndSession", e.what());
    } catch (...) {
        GuardFailed("xrEndSession", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.EndSession ? g.next.EndSession(session) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrDestroySession(XrSession session) {
    CallTrace trace_("xrDestroySession");
    t_fwd = false;
    try {
        return Impl_xrDestroySession(session);
    } catch (const std::exception& e) {
        GuardFailed("xrDestroySession", e.what());
    } catch (...) {
        GuardFailed("xrDestroySession", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime destroyed it already: never twice)
    return g.next.DestroySession ? g.next.DestroySession(session) : XR_SUCCESS; // (not yet: destroyed once - a session left alive would fail the game's next one)
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* ci, XrSwapchain* out) {
    CallTrace trace_("xrCreateSwapchain");
    t_fwd = false;
    try {
        return Impl_xrCreateSwapchain(session, ci, out);
    } catch (const std::exception& e) {
        GuardFailed("xrCreateSwapchain", e.what());
    } catch (...) {
        GuardFailed("xrCreateSwapchain", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.CreateSwapchain ? g.next.CreateSwapchain(session, ci, out) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrDestroySwapchain(XrSwapchain swapchain) {
    CallTrace trace_("xrDestroySwapchain");
    t_fwd = false;
    try {
        return Impl_xrDestroySwapchain(swapchain);
    } catch (const std::exception& e) {
        GuardFailed("xrDestroySwapchain", e.what());
    } catch (...) {
        GuardFailed("xrDestroySwapchain", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime destroyed it already: never twice)
    return g.next.DestroySwapchain ? g.next.DestroySwapchain(swapchain) : XR_SUCCESS; // (not yet: destroyed once - a session left alive would fail the game's next one)
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrEnumerateSwapchainImages(XrSwapchain swapchain, uint32_t cap, uint32_t* count,
                                                              XrSwapchainImageBaseHeader* images) {
    CallTrace trace_("xrEnumerateSwapchainImages");
    t_fwd = false;
    try {
        return Impl_xrEnumerateSwapchainImages(swapchain, cap, count, images);
    } catch (const std::exception& e) {
        GuardFailed("xrEnumerateSwapchainImages", e.what());
    } catch (...) {
        GuardFailed("xrEnumerateSwapchainImages", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.EnumerateSwapchainImages ? g.next.EnumerateSwapchainImages(swapchain, cap, count, images) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrAcquireSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* ai,
                                                           uint32_t* index) {
    CallTrace trace_("xrAcquireSwapchainImage");
    t_fwd = false;
    try {
        return Impl_xrAcquireSwapchainImage(swapchain, ai, index);
    } catch (const std::exception& e) {
        GuardFailed("xrAcquireSwapchainImage", e.what());
    } catch (...) {
        GuardFailed("xrAcquireSwapchainImage", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.AcquireSwapchainImage ? g.next.AcquireSwapchainImage(swapchain, ai, index) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrReleaseSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* ri) {
    CallTrace trace_("xrReleaseSwapchainImage");
    t_fwd = false;
    try {
        return Impl_xrReleaseSwapchainImage(swapchain, ri);
    } catch (const std::exception& e) {
        GuardFailed("xrReleaseSwapchainImage", e.what());
    } catch (...) {
        GuardFailed("xrReleaseSwapchainImage", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.ReleaseSwapchainImage ? g.next.ReleaseSwapchainImage(swapchain, ri) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrBeginFrame(XrSession session, const XrFrameBeginInfo* bi) {
    CallTrace trace_("xrBeginFrame");
    t_fwd = false;
    try {
        return Impl_xrBeginFrame(session, bi);
    } catch (const std::exception& e) {
        GuardFailed("xrBeginFrame", e.what());
    } catch (...) {
        GuardFailed("xrBeginFrame", "unknown error");
    }
    if (PresenterOwns(session)) return XR_SUCCESS; // (frame generation's presenter has the runtime's frames)
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.BeginFrame ? g.next.BeginFrame(session, bi) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrWaitFrame(XrSession session, const XrFrameWaitInfo* wi, XrFrameState* fs) {
    CallTrace trace_("xrWaitFrame");
    t_fwd = false;
    try {
        return Impl_xrWaitFrame(session, wi, fs);
    } catch (const std::exception& e) {
        GuardFailed("xrWaitFrame", e.what());
    } catch (...) {
        GuardFailed("xrWaitFrame", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.WaitFrame ? g.next.WaitFrame(session, wi, fs) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrCreateReferenceSpace(XrSession session, const XrReferenceSpaceCreateInfo* ci, XrSpace* space) {
    CallTrace trace_("xrCreateReferenceSpace");
    t_fwd = false;
    try {
        return Impl_xrCreateReferenceSpace(session, ci, space);
    } catch (const std::exception& e) {
        GuardFailed("xrCreateReferenceSpace", e.what());
    } catch (...) {
        GuardFailed("xrCreateReferenceSpace", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.CreateReferenceSpace ? g.next.CreateReferenceSpace(session, ci, space) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrDestroySpace(XrSpace space) {
    CallTrace trace_("xrDestroySpace");
    t_fwd = false;
    try {
        return Impl_xrDestroySpace(space);
    } catch (const std::exception& e) {
        GuardFailed("xrDestroySpace", e.what());
    } catch (...) {
        GuardFailed("xrDestroySpace", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime destroyed it already: never twice)
    return g.next.DestroySpace ? g.next.DestroySpace(space) : XR_SUCCESS; // (not yet: destroyed once - a session left alive would fail the game's next one)
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrEnumerateViewConfigurationViews(XrInstance instance, XrSystemId system, XrViewConfigurationType type,
                                                                      uint32_t cap, uint32_t* count, XrViewConfigurationView* views) {
    CallTrace trace_("xrEnumerateViewConfigurationViews");
    t_fwd = false;
    try {
        return Impl_xrEnumerateViewConfigurationViews(instance, system, type, cap, count, views);
    } catch (const std::exception& e) {
        GuardFailed("xrEnumerateViewConfigurationViews", e.what());
    } catch (...) {
        GuardFailed("xrEnumerateViewConfigurationViews", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.EnumerateViewConfigurationViews ? g.next.EnumerateViewConfigurationViews(instance, system, type, cap, count, views) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrLocateSpace(XrSpace space, XrSpace base, XrTime time, XrSpaceLocation* loc) {
    CallTrace trace_("xrLocateSpace");
    t_fwd = false;
    try {
        return Impl_xrLocateSpace(space, base, time, loc);
    } catch (const std::exception& e) {
        GuardFailed("xrLocateSpace", e.what());
    } catch (...) {
        GuardFailed("xrLocateSpace", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.LocateSpace ? g.next.LocateSpace(space, base, time, loc) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrLocateViews(XrSession session, const XrViewLocateInfo* li, XrViewState* vs,
                                                 uint32_t cap, uint32_t* count, XrView* views) {
    CallTrace trace_("xrLocateViews");
    t_fwd = false;
    try {
        return Impl_xrLocateViews(session, li, vs, cap, count, views);
    } catch (const std::exception& e) {
        GuardFailed("xrLocateViews", e.what());
    } catch (...) {
        GuardFailed("xrLocateViews", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.LocateViews ? g.next.LocateViews(session, li, vs, cap, count, views) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrEndFrame(XrSession session, const XrFrameEndInfo* fe) {
    CallTrace trace_("xrEndFrame");
    t_fwd = false;
    try {
        t_runtime_ms = 0;
        return Impl_xrEndFrame(session, fe);
    } catch (const std::exception& e) {
        GuardFailed("xrEndFrame", e.what());
    } catch (...) {
        GuardFailed("xrEndFrame", "unknown error");
    }
    if (PresenterOwns(session)) return XR_SUCCESS; // (frame generation's presenter has the runtime's frames)
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.EndFrame ? g.next.EndFrame(session, fe) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrSuggestInteractionProfileBindings(XrInstance instance,
                                                                       const XrInteractionProfileSuggestedBinding* sb) {
    CallTrace trace_("xrSuggestInteractionProfileBindings");
    t_fwd = false;
    try {
        return Impl_xrSuggestInteractionProfileBindings(instance, sb);
    } catch (const std::exception& e) {
        GuardFailed("xrSuggestInteractionProfileBindings", e.what());
    } catch (...) {
        GuardFailed("xrSuggestInteractionProfileBindings", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.SuggestInteractionProfileBindings ? g.next.SuggestInteractionProfileBindings(instance, sb) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrAttachSessionActionSets(XrSession session, const XrSessionActionSetsAttachInfo* ai) {
    CallTrace trace_("xrAttachSessionActionSets");
    t_fwd = false;
    try {
        return Impl_xrAttachSessionActionSets(session, ai);
    } catch (const std::exception& e) {
        GuardFailed("xrAttachSessionActionSets", e.what());
    } catch (...) {
        GuardFailed("xrAttachSessionActionSets", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.AttachSessionActionSets ? g.next.AttachSessionActionSets(session, ai) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrSyncActions(XrSession session, const XrActionsSyncInfo* si) {
    CallTrace trace_("xrSyncActions");
    t_fwd = false;
    try {
        return Impl_xrSyncActions(session, si);
    } catch (const std::exception& e) {
        GuardFailed("xrSyncActions", e.what());
    } catch (...) {
        GuardFailed("xrSyncActions", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.SyncActions ? g.next.SyncActions(session, si) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrGetVulkanDeviceExtensionsKHR(XrInstance instance, XrSystemId system, uint32_t cap,
                                                                  uint32_t* count, char* buffer) {
    CallTrace trace_("xrGetVulkanDeviceExtensionsKHR");
    t_fwd = false;
    try {
        return Impl_xrGetVulkanDeviceExtensionsKHR(instance, system, cap, count, buffer);
    } catch (const std::exception& e) {
        GuardFailed("xrGetVulkanDeviceExtensionsKHR", e.what());
    } catch (...) {
        GuardFailed("xrGetVulkanDeviceExtensionsKHR", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.GetVulkanDeviceExtensionsKHR ? g.next.GetVulkanDeviceExtensionsKHR(instance, system, cap, count, buffer) : XR_ERROR_RUNTIME_FAILURE;
}
XRAPI_ATTR XrResult XRAPI_CALL Hook_xrCreateVulkanDeviceKHR(XrInstance instance, const XrVulkanDeviceCreateInfoKHR* ci,
                                                           VkDevice* device, VkResult* vk_result) {
    CallTrace trace_("xrCreateVulkanDeviceKHR");
    t_fwd = false;
    try {
        return Impl_xrCreateVulkanDeviceKHR(instance, ci, device, vk_result);
    } catch (const std::exception& e) {
        GuardFailed("xrCreateVulkanDeviceKHR", e.what());
    } catch (...) {
        GuardFailed("xrCreateVulkanDeviceKHR", "unknown error");
    }
    if (t_fwd) return t_fwd_r; // (the runtime has answered this call already: never twice)
    return g.next.CreateVulkanDeviceKHR ? g.next.CreateVulkanDeviceKHR(instance, ci, device, vk_result) : XR_ERROR_RUNTIME_FAILURE;
}

struct HookEntry { const char* name; PFN_xrVoidFunction hook; PFN_xrVoidFunction* next; };

HookEntry* Hooks() {
    static HookEntry table[] = {
        {"xrDestroyInstance", (PFN_xrVoidFunction)&Hook_xrDestroyInstance, (PFN_xrVoidFunction*)&g.next.DestroyInstance},
        {"xrCreateSession", (PFN_xrVoidFunction)&Hook_xrCreateSession, (PFN_xrVoidFunction*)&g.next.CreateSession},
        {"xrDestroySession", (PFN_xrVoidFunction)&Hook_xrDestroySession, (PFN_xrVoidFunction*)&g.next.DestroySession},
        {"xrEndSession", (PFN_xrVoidFunction)&Hook_xrEndSession, (PFN_xrVoidFunction*)&g.next.EndSession},
        {"xrCreateSwapchain", (PFN_xrVoidFunction)&Hook_xrCreateSwapchain, (PFN_xrVoidFunction*)&g.next.CreateSwapchain},
        {"xrDestroySwapchain", (PFN_xrVoidFunction)&Hook_xrDestroySwapchain, (PFN_xrVoidFunction*)&g.next.DestroySwapchain},
        {"xrEnumerateSwapchainImages", (PFN_xrVoidFunction)&Hook_xrEnumerateSwapchainImages, (PFN_xrVoidFunction*)&g.next.EnumerateSwapchainImages},
        {"xrAcquireSwapchainImage", (PFN_xrVoidFunction)&Hook_xrAcquireSwapchainImage, (PFN_xrVoidFunction*)&g.next.AcquireSwapchainImage},
        {"xrReleaseSwapchainImage", (PFN_xrVoidFunction)&Hook_xrReleaseSwapchainImage, (PFN_xrVoidFunction*)&g.next.ReleaseSwapchainImage},
        {"xrWaitFrame", (PFN_xrVoidFunction)&Hook_xrWaitFrame, (PFN_xrVoidFunction*)&g.next.WaitFrame},
        {"xrBeginFrame", (PFN_xrVoidFunction)&Hook_xrBeginFrame, (PFN_xrVoidFunction*)&g.next.BeginFrame},
        {"xrEndFrame", (PFN_xrVoidFunction)&Hook_xrEndFrame, (PFN_xrVoidFunction*)&g.next.EndFrame},
        {"xrLocateViews", (PFN_xrVoidFunction)&Hook_xrLocateViews, (PFN_xrVoidFunction*)&g.next.LocateViews},
        {"xrCreateReferenceSpace", (PFN_xrVoidFunction)&Hook_xrCreateReferenceSpace, (PFN_xrVoidFunction*)&g.next.CreateReferenceSpace},
        {"xrDestroySpace", (PFN_xrVoidFunction)&Hook_xrDestroySpace, (PFN_xrVoidFunction*)&g.next.DestroySpace},
        {"xrEnumerateViewConfigurationViews", (PFN_xrVoidFunction)&Hook_xrEnumerateViewConfigurationViews, (PFN_xrVoidFunction*)&g.next.EnumerateViewConfigurationViews},
        {"xrLocateSpace", (PFN_xrVoidFunction)&Hook_xrLocateSpace, (PFN_xrVoidFunction*)&g.next.LocateSpace},
        {"xrSuggestInteractionProfileBindings", (PFN_xrVoidFunction)&Hook_xrSuggestInteractionProfileBindings, (PFN_xrVoidFunction*)&g.next.SuggestInteractionProfileBindings},
        {"xrAttachSessionActionSets", (PFN_xrVoidFunction)&Hook_xrAttachSessionActionSets, (PFN_xrVoidFunction*)&g.next.AttachSessionActionSets},
        {"xrSyncActions", (PFN_xrVoidFunction)&Hook_xrSyncActions, (PFN_xrVoidFunction*)&g.next.SyncActions},
        {"xrGetVulkanDeviceExtensionsKHR", (PFN_xrVoidFunction)&Hook_xrGetVulkanDeviceExtensionsKHR, (PFN_xrVoidFunction*)&g.next.GetVulkanDeviceExtensionsKHR},
        {"xrCreateVulkanDeviceKHR", (PFN_xrVoidFunction)&Hook_xrCreateVulkanDeviceKHR, (PFN_xrVoidFunction*)&g.next.CreateVulkanDeviceKHR},
        {nullptr, nullptr, nullptr},
    };
    return table;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* fn) {
    if (!g.next.GetInstanceProcAddr) return XR_ERROR_HANDLE_INVALID;
    if (strcmp(name, "xrGetInstanceProcAddr") == 0) {
        *fn = (PFN_xrVoidFunction)&Hook_xrGetInstanceProcAddr;
        return XR_SUCCESS;
    }
    XrResult r = g.next.GetInstanceProcAddr(instance, name, fn);
    if (XR_FAILED(r) || !*fn || g.passthrough) return r;
    for (HookEntry* h = Hooks(); h->name; ++h) {
        if (strcmp(name, h->name) == 0) {
            *h->next = *fn;
            *fn = h->hook;
            break;
        }
    }
    return r;
}

template <class T>
void Resolve(XrInstance inst, const char* name, T& out) {
    PFN_xrVoidFunction f = nullptr;
    if (XR_SUCCEEDED(g.next.GetInstanceProcAddr(inst, name, &f))) out = (T)f;
}

bool g_disable64_was_set = false, g_host_before_create = false;
// An xrbridge_host.exe started by this process is running
// XRBridge32's 64-bit host started from this process (the newest); 0 if none
DWORD XrBridgeHost() {
    DWORD pid = 0;
    const DWORD me = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{sizeof pe};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (pe.th32ParentProcessID == me && _wcsicmp(pe.szExeFile, L"xrbridge_host.exe") == 0) pid = pe.th32ProcessID;
    CloseHandle(snap);
    return pid;
}

// XRBridge32's host is already running (the new XRBridge32 starts it for the
// first OpenXR call, before any instance) and inherited a mod's switch-off of
// our 64-bit layer: the 64-bit engine host removes it there, before the host
// creates its OpenXR instance (the OpenXR loader reads it only then). True if
// the 64-bit layer will load in the host.
bool SwitchOnLayerInXrBridgeHost(DWORD host) {
    const std::wstring exe = FindEngineHost();
    if (exe.empty()) { Log("openxr: " APP_ID "_Engine.exe not found - cannot switch the layer on in XRBridge32's host"); return false; }
    std::wstring cmd = L"\"" + exe + L"\" --clear-xr-switch-off " + std::to_wstring(host);
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        Log("openxr: starting the engine host to switch the layer on failed (%lu)", GetLastError());
        return false;
    }
    DWORD code = 1;
    const bool done = WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0;
    if (done) GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return done && code == 0;
}

// PSVR2 Clarity's 64-bit OpenXR layer is registered and enabled (read
// from a 32-bit process: the 64-bit registry view)
bool Layer64Registered() {
    for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        HKEY k;
        if (RegOpenKeyExW(root, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS)
            continue;
        bool found = false;
        wchar_t name[1024];
        for (DWORD i = 0;; ++i) {
            DWORD nl = 1024, type = 0, v = 1, vl = sizeof v;
            if (RegEnumValueW(k, i, name, &nl, nullptr, &type, (BYTE*)&v, &vl) != ERROR_SUCCESS) break;
            const wchar_t* f = wcsrchr(name, L'\\');
            f = f ? f + 1 : name;
            if (type == REG_DWORD && v == 0 && _wcsicmp(f, APP_ID_W L"_XR.json") == 0) {
                if (GetFileAttributesW(name) != INVALID_FILE_ATTRIBUTES) found = true;
            }
        }
        RegCloseKey(k);
        if (found) return true;
    }
    return false;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrCreateApiLayerInstance(const XrInstanceCreateInfo* info,
                                                            const XrApiLayerCreateInfo* layer_info, XrInstance* instance) {
    // Only while the PSVR2 Clarity window is open: a game started without it runs as if this layer were not
    // there (no log, no hook, no hotkey)
    if (layer_info && layer_info->nextInfo && !AppOpen(true)) {
        DropLeftoverLayers((const void*)&Hook_xrCreateApiLayerInstance);
        {
            std::lock_guard<std::mutex> l(g.mutex);
            g.next = Next{};
            g.next.GetInstanceProcAddr = layer_info->nextInfo->nextGetInstanceProcAddr;
            g.passthrough = true;
        }
        XrApiLayerCreateInfo down = *layer_info;
        down.nextInfo = layer_info->nextInfo->next;
        return layer_info->nextInfo->nextCreateApiLayerInstance(info, &down, instance);
    }
    DWORD host_with_switch_off = 0;
    if (sizeof(void*) == 4) {
        // see the XRBridge32 case below: before the runtime starts its host
        for (const wchar_t* v : {L"DISABLE_XR_APILAYER_" APP_ID_UPPER_W L"_64", L"DISABLE_XR_APILAYER_" APP_ID_UPPER_W})
            if (GetEnvironmentVariableW(v, nullptr, 0)) {
                if (!g_disable64_was_set) host_with_switch_off = XrBridgeHost();
                g_disable64_was_set = true;
                SetEnvironmentVariableW(v, nullptr);
            }
    }
    LogInit("openxr");
    if (host_with_switch_off) {
        Settings cfg;
        LoadSettings(cfg);
        const ULONGLONG t0 = GetTickCount64();
        const bool on = !cfg.keep_layer_switch_off && SwitchOnLayerInXrBridgeHost(host_with_switch_off);
        g_host_before_create = !on;
        Log("openxr: XRBridge32's host (pid %lu) had inherited a mod's switch-off of the 64-bit layer - %s (%llu ms)",
            host_with_switch_off, on ? "switched back on there, DLSS 5 runs in the host"
                                     : cfg.keep_layer_switch_off ? "left off ([advanced] keep_layer_switch_off=1)" : "could not switch it on",
            (unsigned long long)(GetTickCount64() - t0));
    }
    InstallCrashLog();
    {   // tests (NVR_TEST_CRASH=create): a crash inside PSVR2 Clarity while the game starts VR
        char b[16] = {};
        if (GetEnvironmentVariableA("NVR_TEST_CRASH", b, sizeof b) && strcmp(b, "create") == 0) {
            Log("openxr: test - crashing on purpose (NVR_TEST_CRASH=create)");
            *(volatile int*)(uintptr_t)8 = 1;
        }
    }
    Runtime& rt = Runtime::Get();
    rt.OnlyWithApp();
    const Settings& st = rt.Reload();
    if (!layer_info || !layer_info->nextInfo) return XR_ERROR_INITIALIZATION_FAILED;
    if (!info) { // (the runtime's to answer)
        XrApiLayerCreateInfo down = *layer_info;
        down.nextInfo = layer_info->nextInfo->next;
        return layer_info->nextInfo->nextCreateApiLayerInstance(info, &down, instance);
    }
    Log(APP_NAME " OpenXR layer: app '%.128s' engine '%.128s'", info->applicationInfo.applicationName,
        info->applicationInfo.engineName);
    {
        // a new instance (this DLL stays loaded, see xrNegotiateLoaderApiLayerInterface): nothing of
        // the last one is kept - its function pointers lead into layers / a runtime the loader may
        // have unloaded since, and its chain may have been different (another layer, stood aside)
        std::lock_guard<std::mutex> l(g.mutex);
        g.next = Next{};
        g.passthrough = false;
        g.own_calls_ok = true;
        g.gaze_ext = false;
        g.fb_eye_ext = false;
        g.gaze_paths_done = false;
        g.gaze_profile = g.gaze_binding = XR_NULL_PATH;
        g.app_gaze_bindings.clear();
        g.runtime_name.clear();
        g_ofxr_skipped = false;
    }
    g.next.GetInstanceProcAddr = layer_info->nextInfo->nextGetInstanceProcAddr;
    PFN_xrCreateApiLayerInstance next_create = layer_info->nextInfo->nextCreateApiLayerInstance;
    XrApiLayerCreateInfo chain = *layer_info;
    chain.nextInfo = layer_info->nextInfo->next;

    // Layer order. PSVR2 Clarity should sit above frame-generation layers
    // such as OFXR-Bridge (closer to the app), so they interpolate the
    // processed frames and their generated frames are not processed again.
    {
        std::string below;
        bool ofxr_below = false;
        for (const XrApiLayerNextInfo* n = layer_info->nextInfo->next; n; n = n->next) {
            if (!below.empty()) below += ", ";
            below += n->layerName;
            ofxr_below |= strstr(n->layerName, "OFXR") || strstr(n->layerName, "XRFrameBridge");
        }
        Log("openxr: layers below " APP_NAME ": %s", below.empty() ? "(none)" : below.c_str());
        if (!kFrameGen)
            Log("openxr: " APP_NAME " %s, %s: frame generation is not part of it (OFXR-Bridge %s)", NVR_VERSION, kEditionNameA,
                ofxr_below ? "below - it makes the extra frames from the DLSS 5 image" : "not below this layer in this game");
        // Two installs registered (an old folder, or the old NeuralVR name): the
        // copy nearest the runtime processes, this one only passes calls on -
        // otherwise every frame would get DLSS 5 twice
        for (const XrApiLayerNextInfo* n = layer_info->nextInfo->next; n; n = n->next)
            if (strstr(n->layerName, APP_ID_UPPER) || strstr(n->layerName, "NEURALVR")) {
                Log("openxr: another copy of " APP_NAME "'s layer is registered (%s) - this one stands aside. "
                    "Reinstall layers in the app to clean up old registrations.", n->layerName);
                g.passthrough = true;
                SetEnvironmentVariableW(L"NVR_XR_STOOD_ASIDE", L"1"); // tells the copy below it does the work
                const XrResult r = next_create(info, &chain, instance);
                // only for that copy: a process started later (XRBridge32's host,
                // a mod's helper) must not inherit it and skip its own check
                SetEnvironmentVariableW(L"NVR_XR_STOOD_ASIDE", nullptr);
                return r;
            }
        // ...and a copy above from an older version (it has no such check, so it
        // processes the frames): this one stands aside instead
        if (!GetEnvironmentVariableW(L"NVR_XR_STOOD_ASIDE", nullptr, 0)) {
            HMODULE self = nullptr, mods[1024];
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)&Hook_xrCreateApiLayerInstance, &self);
            DWORD bytes = 0;
            if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &bytes))
                for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < 1024; ++i) {
                    if (mods[i] == self) continue;
                    wchar_t path[MAX_PATH] = {};
                    GetModuleFileNameW(mods[i], path, MAX_PATH);
                    const wchar_t* nm = wcsrchr(path, L'\\');
                    nm = nm ? nm + 1 : path;
                    if (_wcsnicmp(nm, APP_ID_W L"_XR", sizeof(APP_ID "_XR") - 1) == 0 || _wcsnicmp(nm, L"NeuralVR_XR", 11) == 0) {
                        Log("openxr: an older copy of this layer is loaded too (%ls) - this one stands aside. "
                            "Reinstall layers in the app to clean up old registrations.", path);
                        g.passthrough = true;
                        return next_create(info, &chain, instance);
                    }
                }
        }
        const bool ofxr_loaded = GetModuleHandleW(L"XR_APILAYER_XRFrameBridge_diagnostic.dll") ||
                                 GetModuleHandleW(L"XR_APILAYER_OFXRBridge.dll");
        if (ofxr_loaded && !ofxr_below)
            Log("openxr: OFXR-Bridge sits ABOVE " APP_NAME " - DLSS 5 then gets OFXR's output (its generated frames too). "
                "The agent puts the layers back in order (OFXR below) for the next start of the game.");
        else if (ofxr_below)
            Log("openxr: OFXR-Bridge below - it generates frames from the DLSS 5 output (good order). "
                "OFXR 0.3+ has its own optional DLSS 5 (Neural Rendering) step: keep it off there, "
                "or each frame gets DLSS 5 twice (double GPU cost)");
    }

    // Extensions we add (eye gaze for eye-tracked foveation, XR_FB_display_refresh_rate for frame
    // generation) - only those the runtime has. The runtime is asked DIRECTLY: the last entry of the
    // chain leads to the loader's terminator, which goes to the runtime. Never through the layers
    // below us: before their own xrCreateApiLayerInstance has run, many of them (OpenXRFreePIE, and
    // other layers made from the common template) have no pointer to forward to yet, and calling one
    // jumps to address 0 - the game dies at start (4.4.7: UEVR, XRBridge32 games with OpenXRFreePIE).
    std::vector<const char*> ext(info->enabledExtensionNames, info->enabledExtensionNames + info->enabledExtensionCount);
    bool added_gaze = false, added_refresh = false, added_fb_eye = false;
    bool app_has_gaze = false, app_has_refresh = false, app_has_fb_eye = false;
    for (const char* e : ext) {
        app_has_gaze |= strcmp(e, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0;
        app_has_fb_eye |= strcmp(e, XR_FB_EYE_TRACKING_SOCIAL_EXTENSION_NAME) == 0;
        app_has_refresh |= strcmp(e, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME) == 0;
    }
    {
        PFN_xrGetInstanceProcAddr runtime_gipa = nullptr;
        for (const XrApiLayerNextInfo* n = layer_info->nextInfo; n; n = n->next)
            if (n->structType == XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO && n->nextGetInstanceProcAddr && !n->next)
                runtime_gipa = n->nextGetInstanceProcAddr; // (the last entry's: the loader's terminator)
        PFN_xrEnumerateInstanceExtensionProperties enum_ext = nullptr;
        if (runtime_gipa)
            if (XR_FAILED(runtime_gipa(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", (PFN_xrVoidFunction*)&enum_ext))) enum_ext = nullptr;
        uint32_t n = 0;
        if (enum_ext && XR_SUCCEEDED(enum_ext(nullptr, 0, &n, nullptr)) && n && n < 4096) {
            std::vector<XrExtensionProperties> props(n, {XR_TYPE_EXTENSION_PROPERTIES});
            if (XR_SUCCEEDED(enum_ext(nullptr, n, &n, props.data())))
                for (uint32_t k = 0; k < n && k < props.size(); ++k) {
                    const char* nm = props[k].extensionName;
                    if (st.center == CenterMode::EyeTracking && !app_has_gaze && !added_gaze && strcmp(nm, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0) {
                        ext.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
                        added_gaze = true;
                    }
                    // (4.6.9) Meta's eye tracker: Quest Pro over Link has no XR_EXT_eye_gaze_interaction
                    if (st.center == CenterMode::EyeTracking && !app_has_fb_eye && !added_fb_eye && strcmp(nm, XR_FB_EYE_TRACKING_SOCIAL_EXTENSION_NAME) == 0) {
                        ext.push_back(XR_FB_EYE_TRACKING_SOCIAL_EXTENSION_NAME);
                        added_fb_eye = true;
                    }
                    if (!added_refresh && strcmp(nm, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME) == 0) {
                        if (!app_has_refresh) ext.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
                        added_refresh = true;
                    }
                }
        }
    }
    XrInstanceCreateInfo ci = *info;
    ci.enabledExtensionCount = (uint32_t)ext.size();
    ci.enabledExtensionNames = ext.data();
    const bool ofxr_here = !OfxrLayerModule().empty();
    if (ofxr_here) Log("openxr: creating the instance through the layers below (OFXR-Bridge %s)...",
                       OfxrFrameGenOn() ? "frame generation on" : "frame generation off");
    XrResult r = next_create(&ci, &chain, instance);
    if (ofxr_here) Log("openxr: instance through OFXR-Bridge: %s (0x%X)", XR_SUCCEEDED(r) ? "ok" : "FAILED", (unsigned)r);
    if (XR_FAILED(r) && (added_gaze || added_refresh || added_fb_eye)) {
        Log("openxr: instance with added extensions failed (0x%X); retrying without", (unsigned)r);
        added_gaze = added_refresh = added_fb_eye = false;
        r = next_create(info, &chain, instance);
    }
    if (XR_FAILED(r) && ofxr_here) {
        // OFXR-Bridge refused the instance (logs: re2 -6, Alan Wake via XRBridge32 -13):
        // the game would not start at all. Start it without OFXR - the chain below
        // with OFXR's entry taken out - so the game runs (DLSS 5 and our frame
        // generation work); OFXR's own log says why it refused.
        std::vector<XrApiLayerNextInfo> nodes;
        for (const XrApiLayerNextInfo* n = layer_info->nextInfo; n; n = n->next) nodes.push_back(*n);
        size_t k = 0;
        for (size_t i = 1; i < nodes.size(); ++i)
            if (strstr(nodes[i].layerName, "OFXR") || strstr(nodes[i].layerName, "XRFrameBridge")) { k = i; break; }
        if (k > 0) {
            // the entry above OFXR calls what OFXR would have called
            nodes[k - 1].nextGetInstanceProcAddr = nodes[k].nextGetInstanceProcAddr;
            nodes[k - 1].nextCreateApiLayerInstance = nodes[k].nextCreateApiLayerInstance;
            nodes.erase(nodes.begin() + (long)k);
            for (size_t i = 0; i + 1 < nodes.size(); ++i) nodes[i].next = &nodes[i + 1];
            nodes.back().next = nullptr;
            XrApiLayerCreateInfo chain2 = *layer_info;
            chain2.nextInfo = nodes.size() > 1 ? &nodes[1] : nullptr;
            const PFN_xrGetInstanceProcAddr gipa2 = nodes[0].nextGetInstanceProcAddr;
            const XrResult r2 = nodes[0].nextCreateApiLayerInstance(info, &chain2, instance);
            Log("openxr: OFXR-Bridge refused the instance (0x%X) - starting the game without OFXR: %s (0x%X). "
                "OFXR's flight log says why (tray: Open folder - RuntimeLayer - ofxr-bridge-flight-*.log); enable OFXR in its tray before the game, "
                "and keep ReShade out of 32-bit OFXR games", (unsigned)r, XR_SUCCEEDED(r2) ? "ok" : "FAILED", (unsigned)r2);
            if (XR_SUCCEEDED(r2)) {
                g.next.GetInstanceProcAddr = gipa2;
                g_ofxr_skipped = true;
                added_gaze = added_refresh = added_fb_eye = false;
                r = r2;
            }
        }
    }
    if (XR_FAILED(r)) {
        Log("openxr: the layers below / the runtime refused the instance (0x%X) - the game gets that result", (unsigned)r);
        return r;
    }

    std::lock_guard<std::mutex> l(g.mutex);
    g.instance = *instance;
    g.gaze_ext = added_gaze || app_has_gaze;
    g.fb_eye_ext = added_fb_eye || app_has_fb_eye;
    if (g.fb_eye_ext) {
        Resolve(*instance, "xrCreateEyeTrackerFB", g.next.CreateEyeTrackerFB);
        Resolve(*instance, "xrDestroyEyeTrackerFB", g.next.DestroyEyeTrackerFB);
        Resolve(*instance, "xrGetEyeGazesFB", g.next.GetEyeGazesFB);
    }
    Resolve(*instance, "xrGetInstanceProperties", g.next.GetInstanceProperties);
    Resolve(*instance, "xrGetSystemProperties", g.next.GetSystemProperties);
    Resolve(*instance, "xrStringToPath", g.next.StringToPath);
    Resolve(*instance, "xrCreateActionSet", g.next.CreateActionSet);
    Resolve(*instance, "xrCreateAction", g.next.CreateAction);
    Resolve(*instance, "xrCreateActionSpace", g.next.CreateActionSpace);
    Resolve(*instance, "xrCreateReferenceSpace", g.next.CreateReferenceSpace);
    Resolve(*instance, "xrLocateSpace", g.next.LocateSpace);
    Resolve(*instance, "xrGetActionStatePose", g.next.GetActionStatePose);
    Resolve(*instance, "xrDestroySpace", g.next.DestroySpace);
    Resolve(*instance, "xrDestroyActionSet", g.next.DestroyActionSet);
    // functions we wrap are resolved lazily in Hook_xrGetInstanceProcAddr, but
    // the gaze path calls a few of them directly:
    Resolve(*instance, "xrSuggestInteractionProfileBindings", g.next.SuggestInteractionProfileBindings);
    Resolve(*instance, "xrLocateViews", g.next.LocateViews);
    Resolve(*instance, "xrAttachSessionActionSets", g.next.AttachSessionActionSets);
    Resolve(*instance, "xrSyncActions", g.next.SyncActions);
    Resolve(*instance, "xrDestroyInstance", g.next.DestroyInstance);
    Resolve(*instance, "xrWaitSwapchainImage", g.next.WaitSwapchainImage);
    // frame generation's own swapchains (the app may never ask for these through us)
    if (!g.next.CreateSwapchain) Resolve(*instance, "xrCreateSwapchain", g.next.CreateSwapchain);
    if (!g.next.DestroySwapchain) Resolve(*instance, "xrDestroySwapchain", g.next.DestroySwapchain);
    if (!g.next.EnumerateSwapchainImages) Resolve(*instance, "xrEnumerateSwapchainImages", g.next.EnumerateSwapchainImages);
    if (!g.next.AcquireSwapchainImage) Resolve(*instance, "xrAcquireSwapchainImage", g.next.AcquireSwapchainImage);
    if (!g.next.ReleaseSwapchainImage) Resolve(*instance, "xrReleaseSwapchainImage", g.next.ReleaseSwapchainImage);
    if (added_refresh) {
        Resolve(*instance, "xrEnumerateDisplayRefreshRatesFB", g.next.EnumerateDisplayRefreshRatesFB);
        Resolve(*instance, "xrRequestDisplayRefreshRateFB", g.next.RequestDisplayRefreshRateFB);
        Resolve(*instance, "xrGetDisplayRefreshRateFB", g.next.GetDisplayRefreshRateFB);
    }

    if (g.next.GetInstanceProperties) {
        XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
        if (XR_SUCCEEDED(g.next.GetInstanceProperties(*instance, &ip))) {
            g.runtime_name = ip.runtimeName;
            Log("openxr: runtime '%s' %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion),
                XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));
            // XRBridge32 (a 32-bit runtime that forwards to a 64-bit host
            // process): the host is a 64-bit OpenXR app, and this layer's 64-bit
            // copy runs there with DLSS 5 in the same process. Working here as
            // well would run DLSS 5 twice per frame and add a round trip
            // through the engine host - so this copy stands aside.
            if (sizeof(void*) == 4 && _strnicmp(ip.runtimeName, "XRBridge32", 10) == 0) {
                // A VR mod may switch our 64-bit layer off for this process by its
                // disable_environment variable (Dishonored VR does that to every
                // layer it judges unloadable here). XRBridge32's 64-bit host is
                // started from this process and inherits it: DLSS 5 would then run
                // nowhere. Clear it for hosts started from now on; a host that is
                // already running has it, so this copy does the work then.
                const bool host_disabled = g_disable64_was_set && g_host_before_create;
                if (g_disable64_was_set)
                    Log("openxr: a mod had switched " APP_NAME "'s 64-bit layer off for this game (environment) - "
                        "cleared for XRBridge32's host");
                if (host_disabled) {
                    Log("openxr: XRBridge32's host was started with " APP_NAME "'s 64-bit layer switched off - "
                        "DLSS 5 runs here in the game instead");
                } else if (Layer64Registered()) {
                    Log("openxr: XRBridge32 - DLSS 5 runs in its 64-bit host (xrbridge_host.exe), where it costs least; "
                        "this 32-bit copy only passes calls on");
                    g.passthrough = true;
                } else {
                    Log("openxr: XRBridge32, but the 64-bit layer is not registered - DLSS 5 runs here (slower). "
                        "Reinstall layers in the app.");
                }
            }
        }
    }
    // A layer below that leaves out a core function (or the runtime): our own calls would jump to
    // address 0. Eye gaze needs all of its functions; everything else (DLSS 5, frame generation's
    // own swapchains, poses) needs the core ones - without them this layer only passes calls on.
    if (g.gaze_ext && !(g.next.StringToPath && g.next.CreateActionSet && g.next.CreateAction && g.next.CreateActionSpace &&
                        g.next.GetActionStatePose && g.next.SuggestInteractionProfileBindings && g.next.AttachSessionActionSets &&
                        g.next.SyncActions && g.next.GetSystemProperties && g.next.LocateSpace && g.next.CreateReferenceSpace &&
                        g.next.DestroySpace && g.next.DestroyActionSet)) {
        Log("openxr: the layers below / the runtime lack an eye gaze function - eye gaze off");
        g.gaze_ext = false;
    }
    g.own_calls_ok = g.next.CreateSwapchain && g.next.DestroySwapchain && g.next.EnumerateSwapchainImages && g.next.AcquireSwapchainImage &&
                     g.next.ReleaseSwapchainImage && g.next.WaitSwapchainImage && g.next.LocateViews && g.next.LocateSpace &&
                     g.next.CreateReferenceSpace && g.next.DestroySpace;
    if (!g.own_calls_ok && !g.passthrough)
        Log("openxr: the layers below / the runtime lack a core OpenXR function - frame generation (its own swapchains and frames) off in this game");
    g.gaze_paths_done = false; // made when first needed (EnsureGazePaths)
    g.gaze_profile = g.gaze_binding = XR_NULL_PATH;
    Log("openxr: instance ready (eye gaze ext: %s)", g.gaze_ext ? "yes" : "no");
    return r;
}

} // namespace

extern "C" __declspec(dllexport) XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(
    const XrNegotiateLoaderInfo* loader, const char* layer_name, XrNegotiateApiLayerRequest* request) {
    if (!loader || !request || loader->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST)
        return XR_ERROR_INITIALIZATION_FAILED;
    if (layer_name && strcmp(layer_name, LAYER_NAME) != 0) return XR_ERROR_INITIALIZATION_FAILED;
    // Stay loaded until the process ends. The loader unloads a layer with the last instance, but our
    // threads (engine, presenter, hotkeys, settings), the crash log's exception handler and the hook's
    // pointers into this DLL outlive it: the next exception or call anywhere in the game would jump
    // into freed memory. Games and mods that make an instance, destroy it and make another (UEVR,
    // runtime probes) crashed so. Pinned, a second instance reuses this copy.
    {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           (LPCWSTR)&xrNegotiateLoaderApiLayerInterface, &self);
    }
    if (loader->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION ||
        loader->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION)
        return XR_ERROR_INITIALIZATION_FAILED;
    XrVersion api = XR_API_VERSION_1_0;
    if (api > loader->maxApiVersion) api = loader->maxApiVersion;
    if (api < loader->minApiVersion) api = loader->minApiVersion;
    request->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    request->layerApiVersion = api;
    request->getInstanceProcAddr = &Hook_xrGetInstanceProcAddr;
    request->createApiLayerInstance = &Hook_xrCreateApiLayerInstance;
    return XR_SUCCESS;
}

// Used by PSVR2Clarity.exe's "Self-test" button: runs DLSS-NR once on the GPU,
// no headset needed. Returns 1 on success; `report` receives a text summary.
#ifdef _WIN64
extern "C" __declspec(dllexport) int Nvr_SelfTest(wchar_t* report, int capacity) {
    LogInit("selftest");
    bool ok = false;
    std::string r = Engine::SelfTest(&ok);
    std::wstring w = Utf8ToWide(r);
    if (report && capacity > 0) {
        wcsncpy(report, w.c_str(), capacity - 1);
        report[capacity - 1] = 0;
    }
    return ok ? 1 : 0;
}
// Tests: frame generation's pipelines made before a game's frames are counted (no log of its own)
extern "C" __declspec(dllexport) int Nvr_FgPrepare(int wait_ms) { return Engine::FgPrepare(wait_ms) ? 1 : 0; }
// Frame generation on synthetic frames (tests, and a check for users)
extern "C" __declspec(dllexport) int Nvr_FgSelfTest(wchar_t* report, int capacity) {
    LogInit("selftest");
    bool ok = false;
    std::string r = Engine::FgSelfTest(&ok);
    std::wstring w = Utf8ToWide(r);
    if (report && capacity > 0) {
        wcsncpy(report, w.c_str(), capacity - 1);
        report[capacity - 1] = 0;
    }
    return ok ? 1 : 0;
}
// tests: both eyes in one DLSS 5 run against two runs (the engine's own eye textures)
extern "C" __declspec(dllexport) int Nvr_PairTest(int mode, int frames, wchar_t* report, int capacity) {
    LogInit("pairtest");
    bool ok = false;
    std::wstring w = Utf8ToWide(Engine::PairSelfTest(mode, frames, &ok));
    if (report && capacity > 0) {
        wcsncpy(report, w.c_str(), capacity - 1);
        report[capacity - 1] = 0;
    }
    return ok ? 1 : 0;
}
#endif

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(module);
    if (reason == DLL_PROCESS_DETACH && reserved) LogProcessExiting(); // (4.7.1: the process ends - log.hpp)
    return TRUE;
}
