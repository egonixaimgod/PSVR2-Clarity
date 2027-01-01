#include <cmath>
// Neural Rendering VR - GPL-3.0-or-later
//
// Native OpenVR / SteamVR games. openvr_api.dll!VR_GetGenericInterface is
// detoured; every IVRCompositor the game obtains (C++ interface or C
// "FnTable:" table) gets its WaitGetPoses and Submit slots redirected.
// Submit is where each eye texture is processed, just before SteamVR gets it.
#include "../common/pvr_gaze.hpp"
#include "../common/eye_size.hpp"
#include "../common/fg_mods.hpp"
#include "../common/fill_adapt.hpp"
#include "hook.hpp"
#include "../bridge/bridge.hpp"
#include "../common/log.hpp"
#include "../common/runtime_state.hpp"
#include "../common/edition.hpp"
#include "../common/fg_pacer.hpp"
#include "../common/fps_meter.hpp"
#include "../common/fg_aer.hpp"
#include "../common/fill_size.hpp"
#include "../bridge/game_vrs.hpp"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <psapi.h>
#include <dxgi.h>
#include <d3d10.h>
#include <vector>
#include <mutex>

using namespace nvr;

// 32-bit: MSVC C++ interfaces use __thiscall, OpenVR's C function tables use
// __stdcall (OPENVR_FNTABLE_CALLTYPE). On x64 both are the one x64 convention.
#ifdef _WIN64
#define NVR_THIS
#define NVR_FT
#else
#define NVR_THIS __attribute__((thiscall))
#define NVR_FT __stdcall
#endif

namespace {

// ---- minimal OpenVR ABI (openvr.h, BSD-3-Clause, Valve) --------------------
#pragma pack(push, 8)
struct HmdMatrix34 { float m[3][4]; };
struct HmdVector3 { float v[3]; };
struct TrackedDevicePose {
    HmdMatrix34 mDeviceToAbsoluteTracking;
    HmdVector3 vVelocity;
    HmdVector3 vAngularVelocity;
    int eTrackingResult;
    bool bPoseIsValid;
    bool bDeviceIsConnected;
};
struct Texture { void* handle; int eType; int eColorSpace; };
struct TextureWithPose { Texture tex; HmdMatrix34 pose; };
// (4.6.6) what a game may hang on its texture (EVRSubmitFlags): its depth (Submit_TextureWithDepth), its depth and
// motion (Submit_TextureWithMotion, SDK 2.x). TextureFull is VRTextureWithMotion_t; its start is
// VRTextureWithPoseAndDepth_t and VRTextureWithPose_t. A depth without a pose is VRTextureWithDepth_t.
struct TextureDepthInfo { void* handle; float proj[4][4]; float range[2]; };
struct TextureMotionInfo { void* handle; float delta[4][4]; };
struct TextureWithDepth { Texture tex; TextureDepthInfo depth; };
struct TextureFull { Texture tex; HmdMatrix34 pose; TextureDepthInfo depth; TextureMotionInfo motion; };
struct TextureBounds { float uMin, vMin, uMax, vMax; };
struct D3D12TextureData { ID3D12Resource* resource; ID3D12CommandQueue* queue; uint32_t node_mask; };
struct VulkanTextureData {
    uint64_t image;
    VkDevice device;
    VkPhysicalDevice physical;
    VkInstance instance;
    VkQueue queue;
    uint32_t queue_family;
    uint32_t width, height, format, sample_count;
};
struct VulkanTextureArrayData { VulkanTextureData base; uint32_t array_index, array_size; };
#pragma pack(pop)
static_assert(sizeof(TrackedDevicePose) == 80, "TrackedDevicePose_t");

enum { TexDirectX = 0, TexOpenGL = 1, TexVulkan = 2, TexIOSurface = 3, TexDirectX12 = 4, TexDXGISharedHandle = 5 };
enum { CsAuto = 0, CsGamma = 1, CsLinear = 2 };
enum {
    SubmitLensDistortionAlreadyApplied = 0x01,
    SubmitGlRenderBuffer = 0x02,
    SubmitTextureWithPose = 0x08,
    SubmitTextureWithDepth = 0x10,
    SubmitFrameDiscontinuity = 0x20, // the game says: this frame does not follow from the last (a cut)
    SubmitVulkanTextureWithArrayData = 0x40,
    SubmitGlArrayTexture = 0x80,
    SubmitMotionBit = 0x200,         // Submit_TextureWithMotion = this | pose | depth
};
#ifdef _WIN64
static_assert(sizeof(TextureWithPose) == 64 && sizeof(TextureDepthInfo) == 80 && sizeof(TextureWithDepth) == 96 && sizeof(TextureFull) == 216,
              "OpenVR texture layouts (x64)");
#else
static_assert(sizeof(TextureWithPose) == 60 && sizeof(TextureDepthInfo) == 76 && sizeof(TextureWithDepth) == 88 && sizeof(TextureFull) == 204,
              "OpenVR texture layouts (x86)");
#endif
// The game's texture as its flags say it is, read into the widest layout (what is not there: zero)
inline void ReadTexVr(const Texture* tex, int flags, TextureFull& o) {
    o = TextureFull{};
    o.tex = *tex;
    const uint8_t* p = (const uint8_t*)tex + sizeof(Texture);
    if (flags & SubmitTextureWithPose) { memcpy(&o.pose, p, sizeof o.pose); p += sizeof o.pose; }
    if (flags & SubmitTextureWithDepth) { memcpy(&o.depth, p, sizeof o.depth); p += sizeof o.depth; }
    if ((flags & SubmitMotionBit) && (flags & SubmitTextureWithPose) && (flags & SubmitTextureWithDepth)) memcpy(&o.motion, p, sizeof o.motion);
}
// ...and what to hand to Submit for `flags`: the full layout's start, or - a depth without a pose - `tmp`
inline const Texture* PackTexVr(const TextureFull& f, int flags, TextureWithDepth& tmp) {
    if ((flags & SubmitTextureWithDepth) && !(flags & SubmitTextureWithPose)) { tmp.tex = f.tex; tmp.depth = f.depth; return &tmp.tex; }
    return &f.tex;
}

using GetGenericInterfaceFn = void* (*)(const char*, int*);
GetGenericInterfaceFn g_real_ggi = nullptr;

// C++ interface slots (this in RCX).
using SubmitFn = int (NVR_THIS*)(void* self, int eye, const Texture* tex, const TextureBounds* b, int flags);
using SubmitArrayFn = int (NVR_THIS*)(void* self, int eye, const Texture* tex, uint32_t index, const TextureBounds* b, int flags);
using WaitGetPosesFn = int (NVR_THIS*)(void* self, TrackedDevicePose* r, uint32_t rn, TrackedDevicePose* g, uint32_t gn);
// C function table entries (no this).
using FtSubmitFn = int (NVR_FT*)(int eye, const Texture* tex, const TextureBounds* b, int flags);
using FtSubmitArrayFn = int (NVR_FT*)(int eye, const Texture* tex, uint32_t index, const TextureBounds* b, int flags);
using FtWaitGetPosesFn = int (NVR_FT*)(TrackedDevicePose* r, uint32_t rn, TrackedDevicePose* g, uint32_t gn);
// (4.6.6) explicit timing (Half-Life: Alyx and other Source 2 / Vulkan / D3D12 games): IVRCompositor::SetExplicitTimingMode
// and PostPresentHandoff
using SetTimingFn = void (NVR_THIS*)(void* self, int mode);
using HandoffFn = void (NVR_THIS*)(void* self);
using FtSetTimingFn = void (NVR_FT*)(int mode);
using FtHandoffFn = void (NVR_FT*)();

struct VtableHooks {
    SubmitFn submit = nullptr;
    SubmitArrayFn submit_array = nullptr;
    WaitGetPosesFn wait = nullptr;
    SetTimingFn set_timing = nullptr; // (4.6.6)
    HandoffFn handoff = nullptr;      // (4.6.6, not hooked: called for frames we make)
};
std::mutex g_mutex;
std::map<void**, VtableHooks> g_vtables;
FtSubmitFn g_ft_submit = nullptr;
FtSubmitArrayFn g_ft_submit_array = nullptr;
FtWaitGetPosesFn g_ft_wait = nullptr;
FtSetTimingFn g_ft_set_timing = nullptr;
FtHandoffFn g_ft_handoff = nullptr;
// (4.6.6) The game's timing mode. 2 = Explicit_ApplicationPerformsPostPresentHandoff: the game calls PostPresentHandoff
// after it submits its eyes, and WaitGetPoses no longer does it - so a frame of ours submitted between two of the
// game's needs a handoff of its own, or SteamVR's compositor starts on it only at the game's next one (made frames
// shown late or not at all).
std::atomic<int> g_timing_mode{0};
// (offsets: IVRCompositor_021..027 PostPresentHandoff 7, SetExplicitTimingMode 41; _028 8 / 42; _029 9 / 43;
// 012..020 PostPresentHandoff 7, no explicit timing - from the OpenVR SDK's headers)
int HandoffSlot(int version) { return version >= 12 && version <= 27 ? 7 : version == 28 ? 8 : version == 29 ? 9 : -1; }
int TimingSlot(int version) { return version >= 21 && version <= 27 ? 41 : version == 28 ? 42 : version == 29 ? 43 : -1; }
// a slot that holds code (an implementation with fewer methods than the SDK's - none is known - is left alone)
bool SlotIsCode(void** slot) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(slot, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || !(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)))
        return false;
    void* f = *slot;
    if (!f || !VirtualQuery(f, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return false;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}
void NoteTimingMode(int mode) {
    if (g_timing_mode.exchange(mode) != mode)
        Log("openvr: the game sets SteamVR's timing mode %d (%s)", mode,
            mode == 2 ? "explicit, the game hands each frame over itself: frames made between its frames are handed over too"
                      : mode == 1 ? "explicit, SteamVR hands frames over" : "implicit");
}

// SteamVR client core (vrclient): IVRClientCore::GetGenericInterface, slot 3
using CoreGgiFn = void* (NVR_THIS*)(void* self, const char* version, int* error);
void* g_core = nullptr;
CoreGgiFn g_core_ggi = nullptr;

// frame counter (WaitGetPoses) and what each eye processed last, so a texture
// that is submitted again unchanged is not processed twice: alternate-eye
// renderers (e.g. Luke Ross' R.E.A.L. VR mods) resubmit the stale eye with its
// old pose every frame, and that image already holds PSVR2 Clarity's output.
uint64_t g_frame = 0;
ULONGLONG g_frame_tick = 0; // when WaitGetPoses last ran (the per-frame check needs it)
// alternate-eye rendering seen (a stale eye resubmitted with its old pose, frame after
// frame): frame generation stands aside - interpolating eyes that each move at half the
// rate, out of step, doubles the mismatch between them
uint64_t g_stale_frame = ~0ull, g_aer_counted = ~0ull;
int g_aer_hits = 0;
bool g_aer = false;
void CountAer() { // once per frame, at the right eye
    if (g_aer_counted == g_frame) return;
    g_aer_counted = g_frame;
    if (g_stale_frame == g_frame) g_aer_hits = std::min(g_aer_hits + 1, 24);
    else g_aer_hits = std::max(g_aer_hits - 2, 0);
    const bool aer = g_aer ? g_aer_hits > 0 : g_aer_hits >= 6;
    if (aer != g_aer) {
        g_aer = aer;
        Log(aer ? "openvr: the game renders one eye per frame (alternate-eye rendering) - frame generation makes each eye from its "
                  "own frames, both at the same moment"
                : "openvr: both eyes are rendered every frame again");
    }
}
struct LastEye { uint64_t ident = 0; int slice = -1; uint64_t frame = ~0ull; bool posed = false; HmdMatrix34 pose{}; };
LastEye g_last[2];

// head pose of the frame being rendered
bool g_head_valid = false;
Quat g_head;
HmdMatrix34 g_head_m{};
// IVRSystem_019 for projection / eye-to-head
void* g_system = nullptr;
bool g_system_tried = false;
bool g_eye_valid[2] = {};
FovTan g_eye_fov[2];
Quat g_eye_to_head[2];

Quat QuatFrom34(const HmdMatrix34& m) {
    return FromMatrix(m.m[0][0], m.m[0][1], m.m[0][2], m.m[1][0], m.m[1][1], m.m[1][2], m.m[2][0], m.m[2][1], m.m[2][2]);
}

void EnsureSystem() {
    if (g_system_tried) return;
    g_system_tried = true;
    int err = 0;
    if (g_real_ggi) g_system = g_real_ggi("IVRSystem_019", &err);
    if (!g_system && g_core_ggi && g_core) g_system = g_core_ggi(g_core, "IVRSystem_019", &err);
    if (!g_system) { Log("openvr: IVRSystem_019 unavailable (%d); motion vectors use defaults", err); return; }
    void** vt = *(void***)g_system;
    using ProjRawFn = void (NVR_THIS*)(void*, int, float*, float*, float*, float*);
    using EyeToHeadFn = HmdMatrix34* (NVR_THIS*)(void*, HmdMatrix34*, int);
    for (int eye = 0; eye < 2; ++eye) {
        float l = -1, r = 1, t = -1, b = 1;
        ((ProjRawFn)vt[2])(g_system, eye, &l, &r, &t, &b);
        g_eye_fov[eye] = FovTan{l, r, -t, -b};
        HmdMatrix34 m{};
        ((EyeToHeadFn)vt[4])(g_system, &m, eye);
        g_eye_to_head[eye] = QuatFrom34(m);
        g_eye_valid[eye] = r > l && b > t;
        Log("openvr: eye %d tan l %.3f r %.3f t %.3f b %.3f", eye, l, r, t, b);
    }
}

void OnPoses(TrackedDevicePose* r, uint32_t n) {
    ++g_frame;
    g_frame_tick = GetTickCount64();
    if (r && n > 0 && r[0].bPoseIsValid) {
        g_head = QuatFrom34(r[0].mDeviceToAbsoluteTracking);
        g_head_valid = true;
        g_head_m = r[0].mDeviceToAbsoluteTracking;
    }
}

bool OpenXrOnly() {
    static ULONGLONG checked = 0;
    static bool result = false;
    ULONGLONG now = GetTickCount64();
    if (now - checked > 1000) {
        checked = now;
        // OpenComposite / OpenOVR turn Submit into OpenXR frames, and SteamVR's
        // OpenXR runtime uses vrclient: with an OpenXR session in the process
        // the OpenXR layer processes the frames, so this hook stands aside and
        // nothing is processed twice. (UEVR in OpenVR mode has no OpenXR
        // session; in OpenXR mode it never calls Submit.)
        const bool r = IsOpenXrProcess();
        if (r && !result) Log("openvr: this process runs OpenXR (OpenComposite / SteamVR OpenXR) - left to the OpenXR layer");
        result = r;
    }
    return result;
}

uint64_t Identity(const Texture* tex) {
    if (tex->eType == TexDirectX12) return (uint64_t)(uintptr_t)((const D3D12TextureData*)tex->handle)->resource;
    if (tex->eType == TexVulkan) return ((const VulkanTextureData*)tex->handle)->image;
    return (uint64_t)(uintptr_t)tex->handle;
}

// true = this exact image was already processed (same frame, or the same
// posed image submitted again)
bool AlreadyProcessed(int eye, const Texture* tex, int flags, int array_index) {
    LastEye& l = g_last[eye];
    const uint64_t id = Identity(tex);
    const bool same = id && l.ident == id && l.slice == array_index;
    if (same && l.frame == g_frame && GetTickCount64() - g_frame_tick < 250) return true;
    // Stale eye of an alternate-eye renderer: same image, same old pose, while
    // the other eye has moved on to a newer pose. (A static scene with an
    // unchanging pose submits both eyes with the same pose: still processed.)
    const HmdMatrix34* pose = (flags & SubmitTextureWithPose) ? &reinterpret_cast<const TextureWithPose*>(tex)->pose : nullptr;
    const LastEye& other = g_last[1 - eye];
    if (same && pose && l.posed && memcmp(&l.pose, pose, sizeof l.pose) == 0 && other.posed &&
        memcmp(&other.pose, pose, sizeof *pose) != 0) {
        NVR_LOG_ONCE("openvr: unchanged eye image resubmitted with its old pose (alternate-eye rendering) - kept as is");
        l.frame = g_frame;
        g_stale_frame = g_frame;
        return true;
    }
    l.ident = id;
    l.slice = array_index;
    l.frame = g_frame;
    l.posed = pose != nullptr;
    if (pose) l.pose = *pose;
    return false;
}

// ---- frame generation (OpenVR) -------------------------------------------------
// The game's two Submits are held; at the second one the frames in between
// (made from the last two submitted frames) go to SteamVR first, each after a
// WaitGetPoses of its own, then the game's frame - all on the game's thread,
// with the pose each image was made for (Submit_TextureWithPose), so SteamVR's
// reprojection stays exact. Direct3D 11 / 12 games (OpenGL / Vulkan OpenVR
// games: their frames pass unchanged).
struct FgHeld {
    bool have = false;
    TextureWithPose twp{};      // the game's texture (+ pose)
    TextureDepthInfo depth{};   // (4.6.6) ...and its depth and motion, where the game sends them: they go back to
    TextureMotionInfo motion{}; // SteamVR with the game's own frame (before, SteamVR read them from past our copy)
    D3D12TextureData d12{};
    VulkanTextureData vk{};
    VulkanTextureArrayData vka{}; // (vk again with Submit_VulkanTextureWithArrayData's index and size: what is resubmitted)
    TextureBounds bounds{};
    bool has_bounds = false;
    int flags = 0;
    int index = -1;
};
// The held frame as Submit takes it: the game's texture with all it came with, in a layout its flags name (the
// head's pose is added where the game sent none and `add_pose`). `full` and `td` hold it until Submit returns.
inline const Texture* HeldTexVr(const FgHeld& h, TextureFull& full, TextureWithDepth& td, int& flags, bool add_pose);
struct FgOut {
    void* tex = nullptr; // D3D11 / D3D10 texture, D3D12 resource
    int type = -1;
    bool d3d10 = false;
    ID3D12CommandQueue* queue = nullptr;
    uint32_t w = 0, h = 0;
    int fmt = 0;
    VulkanTextureData vk{};             // Vulkan: our image on the game's device
    VkDeviceMemory vk_mem = VK_NULL_HANDLE;
    HANDLE shared = nullptr;            // Direct3D 9 / 10 shared surfaces: ours
    void* shared_keep = nullptr;
    void* like = nullptr;               // (the game's surface it was made for)
    uint32_t gl = 0;                    // OpenGL: our texture in the game's context
    bool has_bounds = false;            // (OpenGL: the game's v range and orientation)
    TextureBounds bounds{};
};
struct FgOvrState {
    FgHeld held[2];
    FgOut out[2];
    bool captured[2] = {};
    bool have_prev = false;
    HmdMatrix34 prev_head{}, cur_head{};
    bool cur_head_ok = false;
    bool discont = false;       // (4.6.6) Submit_FrameDiscontinuity on this frame: a cut the game names
    // pacing
    double period_ms = 0;       // EMA of SteamVR's frame interval
    int64_t last_wait_qpc = 0, app_wait_qpc = 0;
    FgPacer pacer;
    uint64_t generated = 0;
    bool logged = false;
    // each eye's own last two captures (frame number, the head pose it was rendered for):
    // made frames are made per eye between its own two, at the same moment for both eyes
    // (one frame apart normally; alternate-eye rendering: two apart, out of step)
    int64_t cap_frame[2][2] = {{-1, -1}, {-1, -1}};
    HmdMatrix34 cap_pose[2][2]{};
    AerPhase phase; // AER mode (per game): which eye of a pair is the older one
    int logged_older = -2;
} g_fg;

// Tests (NVR_TEST_FG_PRESENTER): the presenter's decisions without a working GPU
// bridge (Wine shares no textures): captures and made frames count as done
bool FgTestPresenter() {
    static const bool t = GetEnvironmentVariableW(L"NVR_TEST_FG_PRESENTER", nullptr, 0) != 0;
    return t;
}

// real time (100 ns): speed hacks change the game's own clocks, not this one
int64_t Qpc() { return (int64_t)Real100ns(); }
double QpcMs(int64_t d) { return d / 10000.0; }

// Frame generation on for this texture type?
bool FgOn(const Texture* tex) {
    const Settings& st = Runtime::Get().Current();
    if (!kFrameGen || !st.fg_on || !st.openvr || !tex) return false;
    // every texture type a game submits: Direct3D 11 / 10 (TextureType_DirectX), 12, Vulkan,
    // OpenGL and the shared surfaces of Direct3D 9 / 10 games
    if (tex->eType != TexDirectX && tex->eType != TexDirectX12 && tex->eType != TexVulkan && tex->eType != TexOpenGL &&
        tex->eType != TexDXGISharedHandle) {
        NVR_LOG_ONCE("openvr: frame generation: texture type %d is not an eye image type - frames pass unchanged", tex->eType);
        return false;
    }
    return true;
}

int FgMultiplier() {
    const Settings& st = Runtime::Get().Current();
    FgPacer& p = g_fg.pacer;
    p.cap = FgCapFor(st);
    if (p.last_base != FgPacer::Base(FgModeFor(st)) || p.last_cap != p.cap || (FgModeFor(st) != 3 && !st.fg_fill))
        p.Update(FgModeFor(st), st.fg_fill, 0, 0, g_fg.period_ms, "openvr");
    return std::clamp(p.m, 1, FgPacer::kMax);
}

HmdMatrix34 PoseMatrix(const Quat& q, float x, float y, float z) {
    HmdMatrix34 m{};
    const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z, xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    m.m[0][0] = 1 - 2 * (yy + zz); m.m[0][1] = 2 * (xy - wz);     m.m[0][2] = 2 * (xz + wy);     m.m[0][3] = x;
    m.m[1][0] = 2 * (xy + wz);     m.m[1][1] = 1 - 2 * (xx + zz); m.m[1][2] = 2 * (yz - wx);     m.m[1][3] = y;
    m.m[2][0] = 2 * (xz - wy);     m.m[2][1] = 2 * (yz + wx);     m.m[2][2] = 1 - 2 * (xx + yy); m.m[2][3] = z;
    return m;
}

Quat SlerpQ(Quat a, Quat b, float t) {
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0) { b = Quat{-b.x, -b.y, -b.z, -b.w}; d = -d; }
    if (d > 0.9995f) return Normalize(Quat{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t});
    const float th = std::acos(std::min(1.f, d)), sn = std::sin(th);
    const float wa = std::sin((1 - t) * th) / sn, wb = std::sin(t * th) / sn;
    return Normalize(Quat{a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb});
}

// One eye texture through the bridge for its graphics API (DLSS 5 / post, or
// frame generation's capture and generated images, by in.fg_op).
bool RunEye(const Texture* tex, const TextureBounds* bounds, int flags, int array_index, EyeInput& in) {
    bool ok = false;
    const Settings& st = Runtime::Get().Current();
    auto encoded_for = [&](PixelFormat f, bool srgb) {
        if (srgb) return true;
        if (tex->eColorSpace == CsGamma) return true;
        if (tex->eColorSpace == CsLinear) return false;
        return f != PixelFormat::RGBA16F && f != PixelFormat::RG11B10F; // Auto: 8/10-bit = gamma
    };
    // (4.6.0) Bounds the wrong way round (uMin > uMax, vMin > vMax): SteamVR shows the image mirrored that way -
    // games and mods use it to show images stored upside down (and left-right swapped). The copied area is the
    // same either way, so the engine is told the image's tangents the same way round: DLSS 5's motion, frame
    // generation (its made images are shown without bounds: view-oriented) and edge fill's ring read the rows
    // and columns as SteamVR shows them. Before, edge fill came out upside down and mirrored against the game,
    // and frame generation turned the wrong way on such images (judder when looking around).
    if (bounds && tex->eType != TexOpenGL && tex->eType != TexDXGISharedHandle) {
        const bool fu = bounds->uMin > bounds->uMax, fv = bounds->vMin > bounds->vMax;
        if (fu) std::swap(in.fov.left, in.fov.right);
        if (fv) std::swap(in.fov.up, in.fov.down);
        if (fu || fv) NVR_LOG_ONCE("openvr: the game's eye images are shown %s%s%s (texture bounds) - read that way round", fu ? "mirrored" : "",
                                   fu && fv ? " and " : "", fv ? "upside down" : "");
    }
    auto viewport = [&](uint32_t w, uint32_t h) {
        Viewport vp{0, 0, w, h};
        if (bounds) {
            float u0 = std::min(bounds->uMin, bounds->uMax), u1 = std::max(bounds->uMin, bounds->uMax);
            float v0 = std::min(bounds->vMin, bounds->vMax), v1 = std::max(bounds->vMin, bounds->vMax);
            u0 = std::clamp(u0, 0.f, 1.f); u1 = std::clamp(u1, 0.f, 1.f);
            v0 = std::clamp(v0, 0.f, 1.f); v1 = std::clamp(v1, 0.f, 1.f);
            vp.x = (uint32_t)(u0 * w + 0.5f);
            vp.y = (uint32_t)(v0 * h + 0.5f);
            vp.w = (uint32_t)((u1 - u0) * w + 0.5f);
            vp.h = (uint32_t)((v1 - v0) * h + 0.5f);
        }
        return vp;
    };

    switch (tex->eType) {
    case TexOpenGL: {
        // handle = GL texture name; bounds' u range selects the eye (side by side)
        float u0 = bounds ? bounds->uMin : 0.f, u1 = bounds ? bounds->uMax : 1.f;
        in.encoded = tex->eColorSpace != CsLinear; // 8-bit Auto = gamma; GL sRGB textures are detected too
        // Submit_GlArrayTexture: a GL_TEXTURE_2D_ARRAY, layer = the SubmitWithArrayIndex index
        const bool array = (flags & SubmitGlArrayTexture) != 0;
        ok = ProcessEyeGL((uint32_t)(uintptr_t)tex->handle, array ? 0x8C1A /* GL_TEXTURE_2D_ARRAY */ : 0x0DE1 /* GL_TEXTURE_2D */,
                     array && array_index > 0 ? (uint32_t)array_index : 0, 0, u0, u1, nullptr, in);
        break;
    }
    case TexDirectX: {
        // Normally an ID3D11Texture2D. Direct3D 10 games pass an ID3D10Texture2D
        // here (a different interface layout): ask, never assume
        auto* unk = (IUnknown*)tex->handle;
        ID3D11Texture2D* t = nullptr;
        if (FAILED(unk->QueryInterface(IID_PPV_ARGS(&t))) || !t) {
            IDXGIResource* r = nullptr;
            HANDLE sh = nullptr;
            if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&r))) && r) { r->GetSharedHandle(&sh); r->Release(); }
            if (!sh) { NVR_LOG_ONCE("openvr: Direct3D 10 eye texture without a shared handle - not processed"); break; }
            NVR_LOG_ONCE("openvr: Direct3D 10 eye texture - processed through its shared handle");
            float uv[4] = {0.f, 1.f, 0.f, 1.f};
            if (bounds) { uv[0] = bounds->uMin; uv[1] = bounds->uMax; uv[2] = bounds->vMin; uv[3] = bounds->vMax; }
            ok = ProcessEyeSharedHandle(sh, array_index > 0 ? (uint32_t)array_index : 0, uv, tex->eColorSpace, in);
            break;
        }
        t->Release(); // the game holds it; we only needed to know what it is
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        bool srgb = false;
        in.format = FromDxgi(d.Format, &srgb);
        in.encoded = encoded_for(in.format, srgb);
        ID3D11Device* dev = nullptr;
        t->GetDevice(&dev);
        if (dev) {
            ok = ProcessEyeD3D11(dev, t, array_index > 0 ? (uint32_t)array_index : 0, viewport(d.Width, d.Height), in);
            dev->Release();
        }
        break;
    }
    case TexDXGISharedHandle: {
        // Direct3D 9 / 10 games: a shared surface handle, opened on our own D3D11 device
        float uv[4] = {0.f, 1.f, 0.f, 1.f};
        if (bounds) { uv[0] = bounds->uMin; uv[1] = bounds->uMax; uv[2] = bounds->vMin; uv[3] = bounds->vMax; }
        ok = ProcessEyeSharedHandle((HANDLE)tex->handle, array_index > 0 ? (uint32_t)array_index : 0, uv, tex->eColorSpace, in);
        break;
    }
    case TexDirectX12: {
        auto* data = (const D3D12TextureData*)tex->handle;
        if (!data->resource || !data->queue) break;
        D3D12_RESOURCE_DESC d = data->resource->GetDesc();
        bool srgb = false;
        in.format = FromDxgi(d.Format, &srgb);
        in.encoded = encoded_for(in.format, srgb);
        ok = ProcessEyeD3D12(data->queue, data->resource, array_index > 0 ? (uint32_t)array_index : 0,
                        viewport((uint32_t)d.Width, d.Height), (D3D12_RESOURCE_STATES)st.d3d12_state_openvr, in);
        break;
    }
    case TexVulkan: {
        auto* data = (const VulkanTextureData*)tex->handle;
        if (data->sample_count > 1) break;
        uint32_t layer = array_index > 0 ? (uint32_t)array_index : 0;
        if (flags & SubmitVulkanTextureWithArrayData) layer = ((const VulkanTextureArrayData*)data)->array_index;
        VkEye e;
        e.instance = data->instance;
        e.physical = data->physical;
        e.device = data->device;
        e.queue = data->queue;
        e.queue_family = data->queue_family;
        e.image = (VkImage)data->image;
        e.array_layer = layer;
        e.format = (int)data->format;
        e.layout = (VkImageLayout)st.vk_layout_openvr;
        bool srgb = false;
        in.format = FromVk((int)data->format, &srgb);
        in.encoded = encoded_for(in.format, srgb);
        VkRememberDevice(data->device, data->physical);
        ok = ProcessEyeVulkan(e, viewport(data->width, data->height), in);
        break;
    }
    }
    return ok;
}

// ---- Edge fill (SteamVR) ---------------------------------------------------------
// OpenVR's Submit has no layers to put a wider picture under the game's, so here it is a
// stereo overlay ABOVE the scene: a ring (transparent where the game's image is, the fill
// outside it), world-locked at the head pose of the game's newest frame. While that frame
// is fresh the ring lies outside the view; when the runtime turns an older frame with the
// head, the ring covers exactly the black it reveals. One side-by-side texture (left half
// for the left eye), made once per game frame from the newest frame; generated frames
// need nothing (the overlay is world-locked). Not under OpenComposite (the OpenXR layer
// has its own fill there).
std::mutex g_eye_size_mutex; // (asked on the game's thread, submitted on its render thread)
EyeSizer g_eye_size;         // "Eye width": the game's own render scale, measured (eye_size.hpp)
uint32_t g_fill_eye_w = 0; // the game's eye image width (pixels), for the fill's resolution
uint32_t FillEyeWidth(const Texture* tex, const TextureBounds* b) {
    uint32_t w = 0;
    if (tex->eType == TexDirectX) { D3D11_TEXTURE2D_DESC d{}; ((ID3D11Texture2D*)tex->handle)->GetDesc(&d); w = d.Width; }
    else if (tex->eType == TexDirectX12) w = (uint32_t)((const D3D12TextureData*)tex->handle)->resource->GetDesc().Width;
    else return 2000; // (GL / Vulkan / shared handles: a typical headset eye)
    if (b) w = (uint32_t)(w * std::fabs(b->uMax - b->uMin) + 0.5f);
    return w;
}
#if defined(_WIN64)
#define VRFN
#else
#define VRFN __stdcall
#endif
struct VrFill {
    bool tried = false, ok = false;
    void** ov = nullptr;           // FnTable:IVROverlay_028
    uint64_t handle = 0;
    int origin = 1;                // ETrackingUniverseOrigin of the game's poses
    ID3D11Device* dev = nullptr;
    ID3D11Texture2D* tex[2] = {};
    HmdMatrix34 at[2]{};           // the overlay's place for each texture
    float width_m[2] = {};
    bool made[2] = {};
    int cur = 0;
    uint32_t S = 0;                // one eye's square half
    bool shown = false;
    int64_t cap[2] = {-1, -1};     // the game frame each eye's fill history holds
    HmdMatrix34 head[2]{};         // the head pose of that frame
    int last_mode = 0;
} g_vrfill;
constexpr int kOvCreate = 1, kOvDestroy = 3, kOvFlag = 11, kOvSort = 20, kOvWidth = 22, kOvTransformAbs = 33, kOvShow = 43,
              kOvHide = 44, kOvTexture = 60;
constexpr int kOvFlagSbsParallel = 1024;
bool VrFillOn() {
    static const bool anticheat = !AntiCheatInProcess().empty();
    const Settings& st = Runtime::Get().Current();
    return !anticheat && st.openvr && st.fill_mode > 0;
}
void* VrGenericInterface(const char* name) {
    GetGenericInterfaceFn ggi = g_real_ggi;
    if (!ggi) if (HMODULE m = GetModuleHandleW(L"openvr_api.dll")) ggi = (GetGenericInterfaceFn)GetProcAddress(m, "VR_GetGenericInterface");
    int err = 0;
    return ggi ? ggi(name, &err) : nullptr;
}
bool VrFillInit() {
    VrFill& f = g_vrfill;
    if (f.tried) return f.ok;
    f.tried = true;
    f.ov = (void**)VrGenericInterface("FnTable:IVROverlay_028");
    if (!f.ov) { Log("openvr: edge fill: no IVROverlay_028 in this SteamVR - off"); return false; }
    if (void** comp = (void**)VrGenericInterface("FnTable:IVRCompositor_029"))
        f.origin = ((int(VRFN*)())comp[1])(); // GetTrackingSpace: the universe of the game's poses
    char key[64];
    snprintf(key, sizeof key, "psvr2clarity.edgefill.%lu", GetCurrentProcessId());
    const int e = ((int(VRFN*)(const char*, const char*, uint64_t*))f.ov[kOvCreate])(key, APP_NAME " edge fill", &f.handle);
    if (e != 0 || !f.handle) { Log("openvr: edge fill: CreateOverlay failed (%d) - off", e); return false; }
    ((int(VRFN*)(uint64_t, int, bool))f.ov[kOvFlag])(f.handle, kOvFlagSbsParallel, true);
    ((int(VRFN*)(uint64_t, uint32_t))f.ov[kOvSort])(f.handle, 0);
    f.dev = CreateOwnD3D11Device();
    if (!f.dev) { Log("openvr: edge fill: no Direct3D 11 device of our own - off"); return false; }
    f.ok = true;
    Log("openvr: edge fill: a stereo overlay ring above the scene (universe %d)", f.origin);
    return true;
}
void VrFillHide() {
    VrFill& f = g_vrfill;
    if (f.ok && f.shown) { ((int(VRFN*)(uint64_t))f.ov[kOvHide])(f.handle); f.shown = false; }
}
// After both eyes of a game frame were captured: the ring for that frame
void VrFillUpdate() {
    VrFill& f = g_vrfill;
    const Settings& st = Runtime::Get().Current();
    if (!VrFillOn()) { VrFillHide(); return; }
    // (alternate-eye mods: each eye's newest frame; the quad at the newer one's head)
    if (f.cap[0] < 0 || f.cap[1] < 0 || !g_eye_valid[0] || !g_eye_valid[1]) return;
    if (!VrFillInit()) return;
    // the overlay's square: the widest of both eyes' tangents, widened by the margin
    float mt = 0.f;
    for (int e = 0; e < 2; ++e) mt = std::max({mt, std::fabs(g_eye_fov[e].left), std::fabs(g_eye_fov[e].right), std::fabs(g_eye_fov[e].up),
                                              std::fabs(g_eye_fov[e].down)});
    const float lim = 72.f * 3.14159265f / 180.f; // (towards 90 degrees the image grows without bound)
    static FillAdapt adapt;
    adapt.Note(QuatFrom34(f.head[f.cap[1] >= f.cap[0] ? 1 : 0]));
    const float T = std::tan(std::min(std::atan(mt) + adapt.Margin(st.fill_margin) * 3.14159265f / 180.f, lim));
    const float eye_px = 0.5f * (float)std::max<uint32_t>(64, g_fill_eye_w);
    const uint32_t S = (uint32_t)std::clamp(0.34f * eye_px * 2.f * T / std::max(0.2f, g_eye_fov[0].right - g_eye_fov[0].left), 128.f, 1536.f);
    if (S != f.S || !f.tex[0]) {
        for (auto*& t : f.tex) if (t) { t->Release(); t = nullptr; }
        D3D11_TEXTURE2D_DESC d{};
        d.Width = 2 * S; d.Height = S; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        for (auto*& t : f.tex) if (FAILED(f.dev->CreateTexture2D(&d, nullptr, &t))) { VrFillHide(); return; }
        f.S = S;
        f.made[0] = f.made[1] = false;
    }
    // this frame's ring into the texture SteamVR does not show now
    const int w = f.cur;
    bool ok = true;
    const int newer = f.cap[1] >= f.cap[0] ? 1 : 0;
    const Quat head = QuatFrom34(f.head[newer]);
    D3D11EyeJob jobs[2];
    EyeInput ins[2];
    for (int e = 0; e < 2; ++e) {
        EyeInput& in = ins[e];
        in = EyeInput{};
        in.key = 0x0F6F000040ull + (uint64_t)e;
        in.eye = e;
        in.full = true;
        in.format = PixelFormat::RGBA8;
        in.encoded = true;
        in.has_pose = true;
        in.orientation = head;
        in.fov = FovTan{-T, T, T, -T};
        in.fg_op = 2;
        in.fg_view = 8u + (uint32_t)e;
        in.fill = (uint32_t)std::clamp(st.fill_mode, 1, 3) | 16u; // a ring: transparent where the game's image is
        jobs[e] = D3D11EyeJob{0, Viewport{(uint32_t)e * S, 0, S, S}, &ins[e], false};
    }
    ProcessEyesD3D11(f.dev, f.tex[w], jobs, 2);
    ok = jobs[0].done && jobs[1].done;
    if (!ok && !FgTestPresenter()) return;
    // the quad: D metres in front of that frame's head, as wide as the square's tangents
    const float D = 8.f;
    HmdMatrix34 m = f.head[newer];
    for (int r = 0; r < 3; ++r) m.m[r][3] -= m.m[r][2] * D; // the head's -Z (forward), D metres out
    f.at[w] = m;
    f.width_m[w] = 2.f * D * T;
    f.made[w] = true;
    ID3D11DeviceContext* ctx = nullptr;
    f.dev->GetImmediateContext(&ctx);
    if (ctx) { ctx->Flush(); ctx->Release(); }
    // SteamVR shows the texture made one frame ago (done on the GPU by now), with its place
    const int show = f.made[1 - w] ? 1 - w : w;
    Texture t{f.tex[show], TexDirectX, CsGamma};
    ((int(VRFN*)(uint64_t, Texture*))f.ov[kOvTexture])(f.handle, &t);
    ((int(VRFN*)(uint64_t, float))f.ov[kOvWidth])(f.handle, f.width_m[show]);
    ((int(VRFN*)(uint64_t, int, HmdMatrix34*))f.ov[kOvTransformAbs])(f.handle, f.origin, &f.at[show]);
    if (!f.shown) { ((int(VRFN*)(uint64_t))f.ov[kOvShow])(f.handle); f.shown = true; }
    f.cur = 1 - w;
    if (st.fill_mode != f.last_mode) {
        f.last_mode = st.fill_mode;
        Log("openvr: edge fill on (%s, %.0f deg on each side), overlay %ux%u, %.1f m wide", st.fill_mode == 1 ? "edge stretch" :
            st.fill_mode == 2 ? "mirror" : "rim repeat", st.fill_margin, 2 * S, S, f.width_m[w]);
    }
}

void ProcessSubmit(int eye, const Texture* tex, const TextureBounds* bounds, int flags, int array_index) {
    if (!tex || !tex->handle || eye < 0 || eye > 1) return;
    if (eye == 1 && !OpenXrOnly()) NoteFrameOut(false); // the VR panel's FPS counter: one frame per eye pair
    NVR_LOG_ONCE("openvr: first Submit seen (texture type %d, flags 0x%X)", tex->eType, flags);
    if (flags & SubmitLensDistortionAlreadyApplied) return;
    if (flags & SubmitGlRenderBuffer) { // an MSAA renderbuffer: SteamVR resolves it, there is no texture to work on
        NVR_LOG_ONCE("openvr: OpenGL MSAA renderbuffer submitted - not processed (turn MSAA off in the game)");
        return;
    }
    if (OpenXrOnly()) return;
    {   // tests (NVR_TEST_STALL_MS): our work on each frame made that slow - the stall guard must stop it
        static const int stall = [] { char b[16] = {}; return GetEnvironmentVariableA("NVR_TEST_STALL_MS", b, sizeof b) ? atoi(b) : 0; }();
        if (stall > 0) Sleep((DWORD)stall);
    }
    struct AerAtFrameEnd { int e; ~AerAtFrameEnd() { if (e == 1) CountAer(); } } aer_guard{eye};
    Runtime& rt = Runtime::Get();
    const Settings& st = rt.Tick();
    const bool fg = FgOn(tex);
    EnsureSystem();
    if (eye == 0 && (tex->eType == TexDirectX || (tex->eType == TexDirectX12 && ((const D3D12TextureData*)tex->handle)->resource))) {
        const uint32_t ew = FillEyeWidth(tex, bounds);
        std::lock_guard<std::mutex> l(g_eye_size_mutex);
        if (ew != g_eye_size.width) {
            g_eye_size.Submitted(ew);
            static std::atomic<int> lines{0}; // (DeoVR halves its images now and then: not a line for ever)
            if (st.eye_width >= 512 && lines.fetch_add(1) < 40)
                Log("openvr: the game's eye images are %u wide now (Eye width %d, asked for %u)", ew, st.eye_width, g_eye_size.width_of);
        }
    }
    if (st.vrs && g_eye_valid[eye] && (tex->eType == TexDirectX || tex->eType == TexDirectX12)) {
        // game render foveation: the eye render targets' size, and the game's device
        D3D11_TEXTURE2D_DESC d11{};
        uint32_t w = 0, h = 0;
        if (tex->eType == TexDirectX) {
            auto* t = (ID3D11Texture2D*)tex->handle;
            t->GetDesc(&d11);
            w = d11.Width; h = d11.Height;
            ID3D11Device* dev = nullptr;
            t->GetDevice(&dev);
            if (dev) { VrsAttachD3D11(dev); dev->Release(); }
        } else {
            ID3D12Resource* r = ((const D3D12TextureData*)tex->handle)->resource;
            const D3D12_RESOURCE_DESC d = r->GetDesc();
            w = (uint32_t)d.Width; h = d.Height;
            ID3D12Device* dev = nullptr;
            if (SUCCEEDED(r->GetDevice(IID_PPV_ARGS(&dev))) && dev) { VrsAttachD3D12(dev); dev->Release(); }
        }
        if (bounds) {
            w = (uint32_t)(w * std::fabs(bounds->uMax - bounds->uMin) + 0.5f);
            h = (uint32_t)(h * std::fabs(bounds->vMax - bounds->vMin) + 0.5f);
        }
        VrsSetEye(eye, w, h, g_eye_fov[eye]);
    }

    const bool fill = VrFillOn();
    if (!fill && g_vrfill.shown) VrFillHide();
    if (!rt.Active(Api::OpenVR) && !fg && !fill) {
        // (frame generation set but standing aside: keep watching whether the game still
        // renders one eye per frame)
        if (st.fg_on && st.openvr && g_aer) AlreadyProcessed(eye, tex, flags, array_index);
        if (eye == 1) rt.FrameDone(Api::OpenVR, LastGfxApi(), "SteamVR", false);
        return;
    }
    const bool dlss = rt.Active(Api::OpenVR);
    if (tex->eType != TexDirectX && tex->eType != TexDirectX12 && tex->eType != TexVulkan && tex->eType != TexOpenGL &&
        tex->eType != TexDXGISharedHandle) {
        NVR_LOG_ONCE("openvr: texture type %d - not processed", tex->eType);
        return;
    }
    if ((tex->eType == TexDirectX12 && !((const D3D12TextureData*)tex->handle)->resource) ||
        (tex->eType == TexVulkan && !((const VulkanTextureData*)tex->handle)->image))
        return;
    if (AlreadyProcessed(eye, tex, flags, array_index)) {
        if (eye == 1) rt.FrameDone(Api::OpenVR, LastGfxApi(), "SteamVR", false);
        return;
    }
    if (dlss) rt.Claim(Api::OpenVR);
    EnsureSystem();

    EyeInput in;
    in.key = 0x0F5E000000ull + (uint64_t)eye * 16 + (uint64_t)(array_index & 15);
    in.eye = eye;
    Quat head = g_head;
    bool head_ok = g_head_valid;
    if (flags & SubmitTextureWithPose) {
        head = QuatFrom34(reinterpret_cast<const TextureWithPose*>(tex)->pose);
        head_ok = true;
    }
    if (head_ok && g_eye_valid[eye]) {
        in.has_pose = true;
        in.orientation = Normalize(Mul(head, g_eye_to_head[eye]));
        in.fov = g_eye_fov[eye];
    }
    // Eye-tracked fovea: OpenVR has no gaze API, so the gaze comes from the
    // agent's shared feed (Pimax's eye tracker); without one the lens centre is used.
    if (st.center == CenterMode::EyeTracking && g_eye_valid[eye]) {
        Vec3 dir;
        float u, v;
        if (SharedGaze(st.gaze_hold_ms, dir) && GazeToEyeUV(dir, g_eye_to_head[eye], g_eye_fov[eye], u, v)) {
            in.has_gaze = true;
            in.gaze_u = u;
            in.gaze_v = v;
            VrsSetGaze(eye, true, u, v);
            NVR_LOG_ONCE("openvr: eye-tracked fovea from the shared gaze feed");
        }
    }

    if (dlss) RunEye(tex, bounds, flags, array_index, in);
    if (fg && in.has_pose) { // frame generation: the finished image into the history
        EyeInput cap = in;
        cap.key = 0x0F6F000000ull + (uint64_t)eye;
        cap.full = true; // (the gaze goes along: where the sharp area of the made frames is)
        cap.fg_op = 1;
        cap.fg_view = (uint32_t)eye;
        cap.fg_frame = (uint32_t)g_frame;
        // (only a capture that worked counts: made frames come from real history)
        if (RunEye(tex, bounds, flags, array_index, cap) || FgTestPresenter()) g_fg.captured[eye] = true;
        if (g_fg.captured[eye] && g_fg.cap_frame[eye][0] != (int64_t)g_frame) {
            g_fg.cap_frame[eye][1] = g_fg.cap_frame[eye][0];
            g_fg.cap_pose[eye][1] = g_fg.cap_pose[eye][0];
            g_fg.cap_frame[eye][0] = (int64_t)g_frame;
        }
        if (g_fg.captured[eye])
            g_fg.cap_pose[eye][0] = (flags & SubmitTextureWithPose) ? reinterpret_cast<const TextureWithPose*>(tex)->pose : g_head_m;
    }
    // edge fill: the finished image into the fill's own history (the newest frame) - every 3rd frame (4.6.0):
    // the overlay keeps the image and the place it was made for in between
    // (4.6.3) every frame - the whole image every 3rd, the rim only in between (see the OpenXR layer)
    if (fill && in.has_pose) {
        EyeInput cap = in;
        static int64_t whole[2] = {-1, -1};
        if (g_vrfill.cap[eye] < 0 || whole[eye] < 0 || (int64_t)g_frame - whole[eye] >= FillWholeEvery(rt.Current().fill_mode) || (int64_t)g_frame < whole[eye])
            whole[eye] = (int64_t)g_frame;
        else cap.fill = 32;
        cap.key = 0x0F6F000020ull + (uint64_t)eye;
        cap.full = true;
        cap.has_gaze = false;
        cap.fg_op = 1;
        cap.fg_view = 8u + (uint32_t)eye;
        cap.fg_frame = (uint32_t)g_frame;
        if (RunEye(tex, bounds, flags, array_index, cap) || FgTestPresenter()) {
            g_vrfill.cap[eye] = (int64_t)g_frame;
            g_vrfill.head[eye] = (flags & SubmitTextureWithPose) ? reinterpret_cast<const TextureWithPose*>(tex)->pose : g_head_m;
            if (eye == 0) g_fill_eye_w = FillEyeWidth(tex, bounds);
        }
        if (eye == 1) VrFillUpdate();
    }
    if (eye == 1 && dlss) rt.FrameDone(Api::OpenVR, LastGfxApi(), "SteamVR", false);
}

void TimedSubmit(int eye, const Texture* tex, const TextureBounds* bounds, int flags, int array_index) {
    ProcessSubmit(eye, tex, bounds, flags, array_index);
}


// ---- frame generation: presenting ------------------------------------------------
using RealSubmit = std::function<int(int eye, const Texture* tex, const TextureBounds* b, int flags, int index)>;
using RealWait = std::function<int()>;

// OpenGL (opengl32 exports GL 1.1: enough to make and size a texture)
struct Gl11 {
    void(WINAPI* GenTextures)(int, uint32_t*) = nullptr;
    void(WINAPI* DeleteTextures)(int, const uint32_t*) = nullptr;
    void(WINAPI* BindTexture)(uint32_t, uint32_t) = nullptr;
    void(WINAPI* TexImage2D)(uint32_t, int, int, int, int, int, uint32_t, uint32_t, const void*) = nullptr;
    void(WINAPI* TexParameteri)(uint32_t, uint32_t, int) = nullptr;
    void(WINAPI* GetIntegerv)(uint32_t, int*) = nullptr;
    void(WINAPI* GetTexLevelParameteriv)(uint32_t, int, uint32_t, int*) = nullptr;
    bool ok = false;
};
const Gl11& Gl() {
    static Gl11 g = [] {
        Gl11 r;
        HMODULE m = GetModuleHandleW(L"opengl32.dll");
        if (!m) return r;
        r.GenTextures = (decltype(r.GenTextures))GetProcAddress(m, "glGenTextures");
        r.DeleteTextures = (decltype(r.DeleteTextures))GetProcAddress(m, "glDeleteTextures");
        r.BindTexture = (decltype(r.BindTexture))GetProcAddress(m, "glBindTexture");
        r.TexImage2D = (decltype(r.TexImage2D))GetProcAddress(m, "glTexImage2D");
        r.TexParameteri = (decltype(r.TexParameteri))GetProcAddress(m, "glTexParameteri");
        r.GetIntegerv = (decltype(r.GetIntegerv))GetProcAddress(m, "glGetIntegerv");
        r.GetTexLevelParameteriv = (decltype(r.GetTexLevelParameteriv))GetProcAddress(m, "glGetTexLevelParameteriv");
        r.ok = r.GenTextures && r.DeleteTextures && r.BindTexture && r.TexImage2D && r.TexParameteri && r.GetIntegerv && r.GetTexLevelParameteriv;
        return r;
    }();
    return g;
}

// (4.7.2) A Direct3D 12 image of ours let go of (the eye's size changed): released two seconds later. SteamVR's copy of
// it on the game's queue, or our bridge's, may still be on the GPU - a resource released under running commands
// removes the device (the game stops). Direct3D 11 / 10 keep such an object alive themselves.
struct FgOldTex { IUnknown* tex; ULONGLONG at; bool d12; };
std::vector<FgOldTex> g_fg_old;
void FgCollectOld(bool all = false) {
    const ULONGLONG now = GetTickCount64();
    for (size_t i = 0; i < g_fg_old.size();) {
        if (all || now - g_fg_old[i].at >= 2000) { g_fg_old[i].tex->Release(); g_fg_old.erase(g_fg_old.begin() + i); }
        else ++i;
    }
}
void FgFreeOut(FgOut& o) {
    FgCollectOld();
    // (Direct3D 11 / 10 as well now: SteamVR may still know the last ones by their address. The newest few only.)
    if (o.tex && o.type != TexDirectX12) {
        int kept = 0;
        for (size_t i = g_fg_old.size(); i-- > 0;)
            if (!g_fg_old[i].d12 && ++kept >= 4) { g_fg_old[i].tex->Release(); g_fg_old.erase(g_fg_old.begin() + i); }
    }
    if (o.tex) { g_fg_old.push_back({(IUnknown*)o.tex, GetTickCount64(), o.type == TexDirectX12}); o.tex = nullptr; }
    if (o.vk.image) FreeVulkanEyeImage(o.vk.device, (VkImage)o.vk.image, o.vk_mem);
    if (o.shared_keep) FreeSharedEyeTexture(o.shared_keep);
    if (o.gl && Gl().ok) Gl().DeleteTextures(1, &o.gl); // (the game's context is current at Submit)
    o = FgOut{};
}

// Our image for eye `eye`'s made frames: the kind of texture the game submits, the size
// of its eye area.
// Large eyes (over 12 MP: hundreds of MB of images and NVIDIA's network for each size): made frames start once the size has
// stayed the same for 2 s. DeoVR goes through five sizes in its first minute.
bool FgSizeSettled(int eye, uint32_t w, uint32_t h) {
    static struct { uint32_t w = 0, h = 0; ULONGLONG at = 0; } last[2];
    if ((uint64_t)w * h <= 12000000ull) return true;
    auto& l = last[eye & 1];
    const ULONGLONG now = GetTickCount64();
    if (l.w != w || l.h != h) { l.w = w; l.h = h; l.at = now; }
    if (now - l.at >= 2000) return true;
    NVR_LOG_ONCE("openvr: large eye images - frame generation starts once their size has stayed the same for 2 s");
    return false;
}

bool FgEnsureOut(int eye, const FgHeld& h) {
    FgOut& o = g_fg.out[eye];
    const Texture& t = h.twp.tex;
    const float u0 = h.has_bounds ? std::min(h.bounds.uMin, h.bounds.uMax) : 0.f, u1 = h.has_bounds ? std::max(h.bounds.uMin, h.bounds.uMax) : 1.f;
    const float v0 = h.has_bounds ? std::min(h.bounds.vMin, h.bounds.vMax) : 0.f, v1 = h.has_bounds ? std::max(h.bounds.vMin, h.bounds.vMax) : 1.f;
    auto crop = [&](uint32_t W, uint32_t H, uint32_t& w, uint32_t& hh) {
        w = std::max(1u, (uint32_t)((std::clamp(u1, 0.f, 1.f) - std::clamp(u0, 0.f, 1.f)) * W + 0.5f));
        hh = std::max(1u, (uint32_t)((std::clamp(v1, 0.f, 1.f) - std::clamp(v0, 0.f, 1.f)) * H + 0.5f));
    };
    uint32_t w = 0, hh = 0;
    int fmt = 0;
    bool d3d10 = false;
    if (t.eType == TexDirectX) {
        // an ID3D11Texture2D - or, from a Direct3D 10 game, an ID3D10Texture2D: ask, never assume
        ID3D11Texture2D* t11 = nullptr;
        ID3D10Texture2D* t10 = nullptr;
        if (SUCCEEDED(((IUnknown*)t.handle)->QueryInterface(IID_PPV_ARGS(&t11))) && t11) {
            D3D11_TEXTURE2D_DESC d{};
            t11->GetDesc(&d);
            crop(d.Width, d.Height, w, hh);
            fmt = (int)d.Format;
            if (o.tex && o.type == TexDirectX && !o.d3d10 && o.w == w && o.h == hh && o.fmt == fmt) { t11->Release(); return true; }
            FgFreeOut(o);
            if (!FgSizeSettled(eye, w, hh)) { t11->Release(); return false; }
            ID3D11Device* dev = nullptr;
            t11->GetDevice(&dev);
            t11->Release();
            if (!dev) return false;
            D3D11_TEXTURE2D_DESC nd = d;
            nd.Width = w; nd.Height = hh; nd.MipLevels = 1; nd.ArraySize = 1; nd.SampleDesc = {1, 0};
            nd.Usage = D3D11_USAGE_DEFAULT;
            nd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            nd.CPUAccessFlags = 0;
            nd.MiscFlags = 0;
            ID3D11Texture2D* out = nullptr;
            dev->CreateTexture2D(&nd, nullptr, &out);
            dev->Release();
            if (!out) return false;
            o.tex = out;
        } else if (SUCCEEDED(((IUnknown*)t.handle)->QueryInterface(IID_PPV_ARGS(&t10))) && t10) {
            d3d10 = true;
            D3D10_TEXTURE2D_DESC d{};
            t10->GetDesc(&d);
            crop(d.Width, d.Height, w, hh);
            fmt = (int)d.Format;
            if (o.tex && o.type == TexDirectX && o.d3d10 && o.w == w && o.h == hh && o.fmt == fmt) { t10->Release(); return true; }
            FgFreeOut(o);
            ID3D10Device* dev = nullptr;
            t10->GetDevice(&dev);
            t10->Release();
            if (!dev) return false;
            D3D10_TEXTURE2D_DESC nd = d;
            nd.Width = w; nd.Height = hh; nd.MipLevels = 1; nd.ArraySize = 1; nd.SampleDesc = {1, 0};
            nd.Usage = D3D10_USAGE_DEFAULT;
            nd.BindFlags = D3D10_BIND_RENDER_TARGET | D3D10_BIND_SHADER_RESOURCE;
            nd.CPUAccessFlags = 0;
            nd.MiscFlags = D3D10_RESOURCE_MISC_SHARED; // (made through its shared handle, as the game's)
            ID3D10Texture2D* out = nullptr;
            dev->CreateTexture2D(&nd, nullptr, &out);
            dev->Release();
            if (!out) return false;
            o.tex = out;
        } else {
            return false;
        }
    } else if (t.eType == TexDirectX12) {
        const D3D12_RESOURCE_DESC d = h.d12.resource->GetDesc();
        crop((uint32_t)d.Width, d.Height, w, hh);
        fmt = (int)d.Format;
        if (o.tex && o.type == TexDirectX12 && o.w == w && o.h == hh && o.fmt == fmt) return true;
        FgFreeOut(o);
        ID3D12Device* dev = nullptr;
        h.d12.queue->GetDevice(IID_PPV_ARGS(&dev));
        if (!dev) return false;
        D3D12_RESOURCE_DESC nd = d;
        nd.Width = w; nd.Height = hh; nd.MipLevels = 1; nd.DepthOrArraySize = 1; nd.SampleDesc = {1, 0};
        nd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        nd.Alignment = 0;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        ID3D12Resource* out = nullptr;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &nd, (D3D12_RESOURCE_STATES)Runtime::Get().Current().d3d12_state_openvr,
                                     nullptr, IID_PPV_ARGS(&out));
        dev->Release();
        if (!out) return false;
        o.tex = out;
        o.queue = h.d12.queue;
    } else if (t.eType == TexVulkan) {
        if (!h.vk.image || !h.vk.device || !h.vk.queue || h.vk.sample_count > 1) return false;
        crop(h.vk.width, h.vk.height, w, hh);
        fmt = (int)h.vk.format;
        if (o.vk.image && o.type == TexVulkan && o.w == w && o.h == hh && o.fmt == fmt && o.vk.device == h.vk.device) return true;
        FgFreeOut(o);
        VkEye e;
        e.instance = h.vk.instance;
        e.physical = h.vk.physical;
        e.device = h.vk.device;
        e.queue = h.vk.queue;
        e.queue_family = h.vk.queue_family;
        e.format = (int)h.vk.format;
        e.layout = (VkImageLayout)Runtime::Get().Current().vk_layout_openvr;
        VkImage img = VK_NULL_HANDLE;
        if (!MakeVulkanEyeImage(e, w, hh, &img, &o.vk_mem)) {
            NVR_LOG_ONCE("openvr: no Vulkan image for made frames (the Vulkan bridge is not ready for this device) - frames pass unchanged");
            return false;
        }
        o.vk = h.vk;
        o.vk.image = (uint64_t)img;
        o.vk.width = w; o.vk.height = hh;
        o.vk.sample_count = 1;
    } else if (t.eType == TexOpenGL) {
        // OpenVR's OpenGL eye area is the u range over the whole height (as the bridge reads
        // it); the made frame keeps the game's v range and orientation
        const Gl11& gl = Gl();
        if (!gl.ok) return false;
        const uint32_t target = (h.flags & SubmitGlArrayTexture) ? 0x8C1A /* GL_TEXTURE_2D_ARRAY */ : 0x0DE1 /* GL_TEXTURE_2D */;
        int prev = 0;
        gl.GetIntegerv(target == 0x0DE1 ? 0x8069 /* GL_TEXTURE_BINDING_2D */ : 0x8C1D /* GL_TEXTURE_BINDING_2D_ARRAY */, &prev);
        gl.BindTexture(target, (uint32_t)(uintptr_t)t.handle);
        int W = 0, H = 0, ifmt = 0;
        gl.GetTexLevelParameteriv(target, 0, 0x1000 /* GL_TEXTURE_WIDTH */, &W);
        gl.GetTexLevelParameteriv(target, 0, 0x1001 /* GL_TEXTURE_HEIGHT */, &H);
        gl.GetTexLevelParameteriv(target, 0, 0x1003 /* GL_TEXTURE_INTERNAL_FORMAT */, &ifmt);
        gl.BindTexture(target, (uint32_t)prev);
        if (W < 64 || H < 64 || !ifmt) return false;
        w = std::max(1u, (uint32_t)((std::clamp(u1, 0.f, 1.f) - std::clamp(u0, 0.f, 1.f)) * W + 0.5f));
        hh = (uint32_t)H;
        fmt = ifmt;
        if (o.gl && o.type == TexOpenGL && o.w == w && o.h == hh && o.fmt == fmt) return true;
        FgFreeOut(o);
        int prev2 = 0;
        gl.GetIntegerv(0x8069, &prev2);
        gl.GenTextures(1, &o.gl);
        gl.BindTexture(0x0DE1, o.gl);
        gl.TexImage2D(0x0DE1, 0, ifmt, (int)w, (int)hh, 0, 0x1908 /* GL_RGBA */, 0x1401 /* GL_UNSIGNED_BYTE */, nullptr);
        gl.TexParameteri(0x0DE1, 0x2801 /* MIN_FILTER */, 0x2601 /* LINEAR */);
        gl.TexParameteri(0x0DE1, 0x2800 /* MAG_FILTER */, 0x2601);
        gl.BindTexture(0x0DE1, (uint32_t)prev2);
        if (!o.gl) return false;
        o.has_bounds = h.has_bounds;
        const bool uflip = h.has_bounds && h.bounds.uMin > h.bounds.uMax;
        o.bounds = TextureBounds{uflip ? 1.f : 0.f, h.has_bounds ? h.bounds.vMin : 0.f, uflip ? 0.f : 1.f, h.has_bounds ? h.bounds.vMax : 1.f};
    } else if (t.eType == TexDXGISharedHandle) {
        // Direct3D 9 / 10 games' shared surfaces: a shared texture of ours, the same kind
        // (made again only when the game's surface or eye area changes)
        if (o.shared && o.type == TexDXGISharedHandle && o.like == t.handle && o.has_bounds == h.has_bounds &&
            (!h.has_bounds || memcmp(&o.bounds, &h.bounds, sizeof o.bounds) == 0))
            return true;
        FgFreeOut(o);
        const float uv[4] = {h.bounds.uMin, h.bounds.uMax, h.bounds.vMin, h.bounds.vMax};
        if (!MakeSharedEyeTexture((HANDLE)t.handle, h.has_bounds ? uv : nullptr, &o.shared, &o.shared_keep, &w, &hh)) return false;
        o.like = t.handle;
        o.has_bounds = h.has_bounds;
        o.bounds = h.bounds;
    } else {
        return false;
    }
    o.type = t.eType; o.w = w; o.h = hh; o.fmt = fmt; o.d3d10 = d3d10;
    static const char* const kType[] = {"Direct3D 11", "OpenGL", "Vulkan", "?", "Direct3D 12", "shared surface"};
    Log("openvr: frame generation image for eye %d: %ux%u (%s%s)", eye, w, hh, kType[std::clamp(t.eType, 0, 5)], d3d10 ? ", Direct3D 10" : "");
    return true;
}

// Makes eye `e`'s image at t (between that eye's own two frames) and submits it with the
// head pose `head` it is made for.
int FgSubmitGenerated(const RealSubmit& submit, int e, float t, const HmdMatrix34& head) {
    FgOut& o = g_fg.out[e];
    const FgHeld& h = g_fg.held[e];
    EyeInput in;
    in.key = 0x0F6F000010ull + (uint64_t)e;
    in.eye = e;
    in.full = true;
    in.has_pose = g_eye_valid[e];
    in.orientation = Normalize(Mul(QuatFrom34(head), g_eye_to_head[e]));
    in.fov = g_eye_fov[e];
    in.fg_op = 2;
    in.fg_view = (uint32_t)e;
    in.fg_t = t;
    static D3D12TextureData d12[2];
    static VulkanTextureData vk[2];
    TextureWithPose twp{};
    twp.tex.eType = o.type;
    twp.tex.eColorSpace = h.twp.tex.eColorSpace;
    const TextureBounds* bounds = nullptr;
    switch (o.type) {
    case TexDirectX12: d12[e] = D3D12TextureData{(ID3D12Resource*)o.tex, o.queue, h.d12.node_mask}; twp.tex.handle = &d12[e]; break;
    case TexVulkan: vk[e] = o.vk; twp.tex.handle = &vk[e]; break;
    case TexOpenGL: twp.tex.handle = (void*)(uintptr_t)o.gl; bounds = o.has_bounds ? &o.bounds : nullptr; break;
    case TexDXGISharedHandle: twp.tex.handle = o.shared; break;
    default: twp.tex.handle = o.tex; break; // Direct3D 11 / 10
    }
    twp.pose = head;
    if (!RunEye(&twp.tex, bounds, 0, -1, in) && !FgTestPresenter()) {
        // not made (the bridge could not run: no sharing, a device without the extensions...):
        // the game's own image again, with its own pose - never an empty or stale one of ours
        NVR_LOG_ONCE("openvr: a made frame could not be made - the game's own image is shown in its place");
        TextureFull g{};
        TextureWithDepth gtd{};
        int gf = h.flags;
        const Texture* gt = HeldTexVr(h, g, gtd, gf, true);
        return submit(e, gt, h.has_bounds ? &h.bounds : nullptr, gf, h.index);
    }
    return submit(e, &twp.tex, bounds, SubmitTextureWithPose, -1);
}

inline const Texture* HeldTexVr(const FgHeld& h, TextureFull& full, TextureWithDepth& td, int& flags, bool add_pose) {
    full = TextureFull{};
    full.tex = h.twp.tex; full.pose = h.twp.pose; full.depth = h.depth; full.motion = h.motion;
    if (full.tex.eType == TexDirectX12) full.tex.handle = (void*)&h.d12;
    else if (full.tex.eType == TexVulkan) full.tex.handle = (void*)&h.vka;
    if (!(flags & SubmitTextureWithPose) && add_pose) { full.pose = g_fg.cur_head; flags |= SubmitTextureWithPose; }
    return PackTexVr(full, flags, td);
}

// The game's held frame, with the pose it was rendered for
int FgSubmitHeld(const RealSubmit& submit, int e) {
    FgHeld& h = g_fg.held[e];
    if (!h.have) return 0;
    TextureFull twp{};
    TextureWithDepth td{};
    int flags = h.flags;
    const Texture* t = HeldTexVr(h, twp, td, flags, g_fg.cur_head_ok);
    h.have = false;
    return submit(e, t, h.has_bounds ? &h.bounds : nullptr, flags, h.index);
}


// At the game's second Submit: the frames in between, then the game's own.
// Each eye is made from its own last two frames, both eyes at the same moment T (in
// frames; this frame = n): T = n - 1 + i / m, between the game's last frame and this one.
HmdMatrix34 LerpPose(const HmdMatrix34& a, const HmdMatrix34& b, float t) {
    const Quat q = SlerpQ(QuatFrom34(a), QuatFrom34(b), t);
    return PoseMatrix(q, a.m[0][3] + (b.m[0][3] - a.m[0][3]) * t, a.m[1][3] + (b.m[1][3] - a.m[1][3]) * t, a.m[2][3] + (b.m[2][3] - a.m[2][3]) * t);
}

int FgPresent(const RealSubmit& submit, const RealWait& wait) {
    FgOvrState& f = g_fg;
    const int m = FgMultiplier();
    const int64_t now = Qpc();
    static int64_t last_present = 0;
    if (f.app_wait_qpc) {
        const Settings& st = Runtime::Get().Current();
        f.pacer.cap = FgCapFor(st);
        f.pacer.Update(FgModeFor(st), st.fg_fill, QpcMs(now - f.app_wait_qpc), last_present ? QpcMs(now - last_present) : 0.0, f.period_ms,
                       "openvr");
    }
    last_present = now;
    if (!g_fg_old.empty()) FgCollectOld();
    const int64_t n = (int64_t)g_frame;
    bool pairs = true;
    for (int e = 0; e < 2; ++e) {
        const int64_t last = f.cap_frame[e][0], prev = f.cap_frame[e][1];
        pairs = pairs && prev >= 0 && last > prev && last - prev <= 3 && n - last <= 2;
    }
    const bool any_new = f.captured[0] || f.captured[1];
    // AER mode (per game): every frame shown has both eyes at one moment
    const Settings& fst = Runtime::Get().Current();
    // (4.6.3) the eyes' order is looked for in every game: seen half a frame apart, AER mode comes on by itself;
    // the per-game setting turns it on where the mod's poses cannot tell (fg_aer.hpp AerChoose)
    double ofs[2] = {0, 0};
    AerChoice aer_c;
    {
        f.phase.Track(g_aer);
        if (f.captured[0] && f.captured[1]) {
            const Quat a = QuatFrom34(f.cap_pose[0][0]), b = QuatFrom34(f.cap_pose[1][0]);
            const float ql[4] = {a.x, a.y, a.z, a.w}, qr[4] = {b.x, b.y, b.z, b.w};
            f.phase.Update(ql, qr);
        }
        aer_c = AerChoose(f.phase, g_aer, fst.fg_aer == 1, fst.fg_aer_swap != 0);
        if (aer_c.why != f.logged_older) {
            f.logged_older = aer_c.why;
            if (aer_c.why || fst.fg_aer == 1) Log("openvr: frame generation AER mode - %s", AerWhy(aer_c.why, fst.fg_aer == 1));
        }
        AerOffsets(aer_c.shift, g_aer, aer_c.older, ofs);
    }
    const bool aer_mode = aer_c.mode;
    const bool discont = f.discont; // (the game: this frame is a cut - its own frame alone)
    f.discont = false;
    if (discont) NVR_LOG_ONCE("openvr: the game marks cuts (Submit_FrameDiscontinuity) - no frame is made across them");
    const bool can = pairs && any_new && !discont && (m >= 2 || aer_mode) && g_eye_valid[0] && g_eye_valid[1] && FgEnsureOut(0, f.held[0]) && FgEnsureOut(1, f.held[1]);
    int result = 0;
    if (!can) { // why no frame was made (once a second at most)
        static ULONGLONG last = 0;
        const ULONGLONG t = GetTickCount64();
        if (t - last > 1000) {
            last = t;
            Log("openvr: frame generation waiting (%dx, frames of each eye %d/%d, new this frame %d/%d, eyes %d/%d)", m, (int)(f.cap_frame[0][1] >= 0),
                (int)(f.cap_frame[1][1] >= 0), (int)f.captured[0], (int)f.captured[1], (int)g_eye_valid[0], (int)g_eye_valid[1]);
        }
    }
    if (can && aer_mode) {
        if (!f.logged) { f.logged = true; Log("openvr: frame generation on (%dx, AER mode)", m); }
        double last[2], prev[2];
        for (int e = 0; e < 2; ++e) { last[e] = (double)f.cap_frame[e][0] + ofs[e]; prev[e] = (double)f.cap_frame[e][1] + ofs[e]; }
        const double Tend = AerEnd(last, fst.fg_latency == 1);
        for (int i = 0; i < m; ++i) {
            const double T = Tend - (double)(m - 1 - i) / m;
            if (i > 0) wait();
            for (int e = 0; e < 2; ++e) {
                const double span = last[e] - prev[e];
                const float t = (float)std::clamp((T - prev[e]) / span, 0.0, 1.0 + 1.0 / span);
                int r;
                if (i == m - 1 && std::fabs(t - 1.f) < 1e-3f) r = FgSubmitHeld(submit, e); // this eye's newest frame: the game's own
                else r = FgSubmitGenerated(submit, e, t, LerpPose(f.cap_pose[e][1], f.cap_pose[e][0], t));
                if (i == m - 1 && r) result = r;
            }
            if (i < m - 1) { ++f.generated; NoteFrameOut(true); NoteFrameMade(); }
        }
        f.held[0].have = f.held[1].have = false; // (both eyes went out above)
        if (f.cur_head_ok) { f.prev_head = f.cur_head; f.have_prev = true; }
        f.captured[0] = f.captured[1] = false;
        return result;
    }
    if (can) {
        if (!f.logged) { f.logged = true; Log("openvr: frame generation on (%dx)", m); }
        for (int i = 1; i < m; ++i) {
            const float T = (float)(n - 1) + (float)i / m;
            if (i > 1) wait();
            for (int e = 0; e < 2; ++e) {
                const float last = (float)f.cap_frame[e][0], prev = (float)f.cap_frame[e][1], span = last - prev;
                const float t = std::clamp((T - prev) / span, 0.f, 1.f + 1.f / span); // at most one frame past its newest
                FgSubmitGenerated(submit, e, t, LerpPose(f.cap_pose[e][1], f.cap_pose[e][0], t));
            }
            ++f.generated;
            NoteFrameOut(true);
            NoteFrameMade();
        }
        wait();
    }
    result = FgSubmitHeld(submit, 0);
    const int r1 = FgSubmitHeld(submit, 1);
    if (r1) result = r1;
    if (f.cur_head_ok) { f.prev_head = f.cur_head; f.have_prev = true; }
    f.captured[0] = f.captured[1] = false;
    return result;
}

// SteamVR's frame interval (from the waits, ours and the game's)
void OnInnerWait() {
    const int64_t now = Qpc();
    if (g_fg.last_wait_qpc) {
        const double d = QpcMs(now - g_fg.last_wait_qpc);
        if (d > 4 && d < 40) g_fg.period_ms = g_fg.period_ms <= 0 ? d : g_fg.period_ms * 0.95 + d * 0.05;
    }
    g_fg.last_wait_qpc = now;
}

// A held eye whose partner never came (one-eye submits, frame generation
// switched off meanwhile): passed on before the next frame.
void FgFlushHeld(const RealSubmit& submit) {
    for (int e = 0; e < 2; ++e)
        if (g_fg.held[e].have) FgSubmitHeld(submit, e);
}

// Hold a Submit of the game (frame generation). True = held (the caller returns 0).
bool FgHold(int eye, const Texture* tex, const TextureBounds* b, int flags, int index) {
    if (eye < 0 || eye > 1 || !FgOn(tex) || (flags & SubmitLensDistortionAlreadyApplied) || OpenXrOnly()) return false;
    FgHeld& h = g_fg.held[eye];
    h.have = true;
    h.flags = flags;
    h.index = index;
    h.has_bounds = b != nullptr;
    if (b) h.bounds = *b;
    {
        TextureFull full;
        ReadTexVr(tex, flags, full);
        h.twp.tex = full.tex; h.twp.pose = full.pose; h.depth = full.depth; h.motion = full.motion;
    }
    if (tex->eType == TexDirectX12) h.d12 = *(const D3D12TextureData*)tex->handle;
    if (tex->eType == TexVulkan) {
        h.vk = *(const VulkanTextureData*)tex->handle; // (resubmitted from our copy)
        h.vka = VulkanTextureArrayData{h.vk, 0, 0};
        if (flags & SubmitVulkanTextureWithArrayData) { // (4.6.6: with its array index - SteamVR read it from past our copy)
            const VulkanTextureArrayData* a = (const VulkanTextureArrayData*)tex->handle;
            h.vka.array_index = a->array_index; h.vka.array_size = a->array_size;
        }
    }
    // (4.6.6) the game itself says this frame does not follow from the last one (a cut, a teleport, a loading
    // screen): nothing is made between the two
    if (flags & SubmitFrameDiscontinuity) g_fg.discont = true;
    if (eye == 0) {
        g_fg.cur_head = g_head_m;
        g_fg.cur_head_ok = g_head_valid;
        if (flags & SubmitTextureWithPose) { g_fg.cur_head = h.twp.pose; g_fg.cur_head_ok = true; }
    }
    return true;
}

// ---- C++ interface detours ----------------------------------------------------
VtableHooks* HooksFor(void* self) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto it = g_vtables.find(*(void***)self);
    return it == g_vtables.end() ? nullptr : &it->second;
}

// Who called: the game, or the runtime itself (SteamVR's client library and the Oculus runtime call their own
// entry points too). Read once, in the detour the caller entered - there "the return address" is the caller's
// whatever the compiler inlines. (Until 4.6.5 the functions below asked for it themselves: right only while
// the compiler inlined them into their detour, which it stopped doing for one of them as it grew.)
// A call that arrives while one of these detours is still running on the same thread is the runtime's as well, wherever
// it seems to come from: SteamVR hands a texture it has not seen before to its own Submit again, and that one did not
// look like its own. With 3D Strength on it came back with our shifted bounds - an image 3 pixels narrower: every image
// of ours was made again, twice a frame, and with frame generation the made image was freed while SteamVR was still
// reading it (DeoVR: the device lost, or the game stopped in d3d11.dll).
static thread_local bool t_game_call = true;
static thread_local int t_inside = 0;
struct GameCallScope {
    bool prev;
    explicit GameCallScope(void* ret) : prev(t_game_call) {
        const bool g = !hook::FromRuntimeModule(ret);
        if (g && t_inside) NVR_LOG_ONCE("openvr: SteamVR called itself again through another module - left alone");
        t_game_call = g && t_inside == 0;
        ++t_inside;
    }
    ~GameCallScope() { --t_inside; t_game_call = prev; }
};
#define NVR_ENTER() GameCallScope nvr_scope_(__builtin_return_address(0))
#define NVR_GAME_CALL() (t_game_call)

// Depth boost (a convergence shift): SteamVR's compositor shows each eye
// image shifted by sampling it a little to the side (the texture bounds), left eye one way,
// right eye the other - the zero-parallax plane moves. Same direction as the OpenXR layer's.
extern bool g_openvr_is_oc;
// Camera (VR panel): the game's centre moved - every device pose the game gets is shifted by
// the offset (metres, tracking space); a frame submitted with its pose goes back to the real one
bool CamOffsetVr(float o[3]) {
    if (g_openvr_is_oc || OpenXrOnly()) return false; // (OpenComposite: the OpenXR layer does it)
    static const bool anticheat = !AntiCheatInProcess().empty();
    return !anticheat && Runtime::Get().CameraOffset(Api::OpenVR, o);
}
void CamShiftPoses(TrackedDevicePose* p, uint32_t n) {
    float o[3];
    if (!p || !CamOffsetVr(o)) return;
    for (uint32_t i = 0; i < n; ++i)
        if (p[i].bPoseIsValid) for (int k = 0; k < 3; ++k) p[i].mDeviceToAbsoluteTracking.m[k][3] += o[k];
}
// one submit's adjusted inputs (Depth boost's bounds, Camera's real pose)
struct SubmitFixVr { TextureBounds tb; TextureFull twp; };
const Texture* FixSubmitVr(int eye, const Texture* t, const TextureBounds*& b, int flags, SubmitFixVr& f);
const TextureBounds* DepthShiftBounds(int eye, const TextureBounds* b, int flags, TextureBounds& tmp) {
    if (eye < 0 || eye > 1 || (flags & SubmitLensDistortionAlreadyApplied) || g_openvr_is_oc) return b;
    const Settings& st = Runtime::Get().Current();
    const float a = st.openvr && st.depth_boost ? std::clamp(st.depth_shift, 0.f, 1.f) * 0.05f : 0.f; // 3D Strength
    if (std::fabs(a) < 1e-6f) return b;
    static const bool anticheat = !AntiCheatInProcess().empty();
    if (anticheat) return b;
    const FovTan& f = g_eye_fov[eye];
    const float span = f.right - f.left;
    if (!(span > 0.1f)) return b;
    tmp = b ? *b : TextureBounds{0, 0, 1, 1};
    const float du = (eye == 0 ? -a : a) / span * (tmp.uMax - tmp.uMin);
    tmp.uMin += du;
    tmp.uMax += du;
    return &tmp;
}

const Texture* FixSubmitVr(int eye, const Texture* t, const TextureBounds*& b, int flags, SubmitFixVr& f) {
    b = DepthShiftBounds(eye, b, flags, f.tb);
    float o[3];
    if (t && (flags & SubmitTextureWithPose) && CamOffsetVr(o)) {
        ReadTexVr(t, flags, f.twp); // (with its depth and motion, where the game sends them - 4.6.6)
        for (int k = 0; k < 3; ++k) f.twp.pose.m[k][3] -= o[k];
        return &f.twp.tex;
    }
    return t;
}

static int NVR_THIS HookSubmitImpl(void* self, int eye, const Texture* tex, const TextureBounds* b, int flags) {
    VtableHooks* h = HooksFor(self);
    if (NVR_GAME_CALL()) {
        TimedSubmit(eye, tex, b, flags, -1);
        if (h && FgHold(eye, tex, b, flags, -1)) {
            if (eye == 0) return 0;
            return FgPresent([&](int e, const Texture* t, const TextureBounds* bb, int fl, int idx) {
                SubmitFixVr fx;
                t = FixSubmitVr(e, t, bb, fl, fx);
                return idx >= 0 && h->submit_array ? h->submit_array(self, e, t, (uint32_t)idx, bb, fl) : h->submit(self, e, t, bb, fl);
            }, [&] {
                // (a frame of ours was just submitted: handed over, where the game does that itself - see g_timing_mode)
                if (g_timing_mode.load(std::memory_order_relaxed) == 2 && h->handoff) h->handoff(self);
                TrackedDevicePose p[1]; int r = h->wait ? h->wait(self, p, 1, nullptr, 0) : 0; OnInnerWait(); return r; });
        }
    }
    SubmitFixVr fx;
    if (NVR_GAME_CALL()) tex = FixSubmitVr(eye, tex, b, flags, fx);
    return h && h->submit ? h->submit(self, eye, tex, b, flags) : 0;
}
int NVR_THIS HookSubmit(void* self, int eye, const Texture* tex, const TextureBounds* b, int flags) {
    NVR_ENTER();
    try {
        return HookSubmitImpl(self, eye, tex, b, flags);
    } catch (const std::exception& e) {
        hook::GuardFailed("IVRCompositor::Submit", e.what());
    } catch (...) {
        hook::GuardFailed("IVRCompositor::Submit", "unknown error");
    }
    VtableHooks* h = HooksFor(self);
    return h && h->submit ? h->submit(self, eye, tex, b, flags) : 0;
}

static int NVR_THIS HookSubmitArrayImpl(void* self, int eye, const Texture* tex, uint32_t index, const TextureBounds* b, int flags) {
    VtableHooks* h = HooksFor(self);
    if (NVR_GAME_CALL()) {
        TimedSubmit(eye, tex, b, flags, (int)index);
        if (h && h->submit && FgHold(eye, tex, b, flags, (int)index)) {
            if (eye == 0) return 0;
            return FgPresent([&](int e, const Texture* t, const TextureBounds* bb, int fl, int idx) {
                SubmitFixVr fx;
                t = FixSubmitVr(e, t, bb, fl, fx);
                return idx >= 0 && h->submit_array ? h->submit_array(self, e, t, (uint32_t)idx, bb, fl) : h->submit(self, e, t, bb, fl);
            }, [&] {
                // (a frame of ours was just submitted: handed over, where the game does that itself - see g_timing_mode)
                if (g_timing_mode.load(std::memory_order_relaxed) == 2 && h->handoff) h->handoff(self);
                TrackedDevicePose p[1]; int r = h->wait ? h->wait(self, p, 1, nullptr, 0) : 0; OnInnerWait(); return r; });
        }
    }
    SubmitFixVr fx;
    if (NVR_GAME_CALL()) tex = FixSubmitVr(eye, tex, b, flags, fx);
    return h && h->submit_array ? h->submit_array(self, eye, tex, index, b, flags) : 0;
}
int NVR_THIS HookSubmitArray(void* self, int eye, const Texture* tex, uint32_t index, const TextureBounds* b, int flags) {
    NVR_ENTER();
    try {
        return HookSubmitArrayImpl(self, eye, tex, index, b, flags);
    } catch (const std::exception& e) {
        hook::GuardFailed("IVRCompositor::SubmitWithArrayIndex", e.what());
    } catch (...) {
        hook::GuardFailed("IVRCompositor::SubmitWithArrayIndex", "unknown error");
    }
    VtableHooks* h = HooksFor(self);
    return h && h->submit_array ? h->submit_array(self, eye, tex, index, b, flags) : 0;
}

static int NVR_THIS HookWaitGetPosesImpl(void* self, TrackedDevicePose* r, uint32_t rn, TrackedDevicePose* g, uint32_t gn) {
    VtableHooks* h = HooksFor(self);
    const bool game = NVR_GAME_CALL();
    if (game && h) FgFlushHeld([&](int e, const Texture* t, const TextureBounds* bb, int fl, int idx) {
        return idx >= 0 && h->submit_array ? h->submit_array(self, e, t, (uint32_t)idx, bb, fl) : h->submit(self, e, t, bb, fl);
    });
    int e = h && h->wait ? h->wait(self, r, rn, g, gn) : 0;
    if (game) { CamShiftPoses(r, rn); CamShiftPoses(g, gn); OnPoses(r, rn); g_fg.last_wait_qpc = g_fg.app_wait_qpc = Qpc(); }
    return e;
}
int NVR_THIS HookWaitGetPoses(void* self, TrackedDevicePose* r, uint32_t rn, TrackedDevicePose* g, uint32_t gn) {
    NVR_ENTER();
    try {
        return HookWaitGetPosesImpl(self, r, rn, g, gn);
    } catch (const std::exception& e) {
        hook::GuardFailed("IVRCompositor::WaitGetPoses", e.what());
    } catch (...) {
        hook::GuardFailed("IVRCompositor::WaitGetPoses", "unknown error");
    }
    VtableHooks* h = HooksFor(self);
    return h && h->wait ? h->wait(self, r, rn, g, gn) : 0;
}

// ---- C function-table detours ------------------------------------------------------
int FtRealSubmit(int e, const Texture* t, const TextureBounds* bb, int fl, int idx) {
    SubmitFixVr fx;
    t = FixSubmitVr(e, t, bb, fl, fx);
    if (idx >= 0 && g_ft_submit_array) return g_ft_submit_array(e, t, (uint32_t)idx, bb, fl);
    return g_ft_submit ? g_ft_submit(e, t, bb, fl) : 0;
}
int FtRealWait() {
    if (g_timing_mode.load(std::memory_order_relaxed) == 2 && g_ft_handoff) g_ft_handoff(); // (see g_timing_mode)
    TrackedDevicePose p[1]; int r = g_ft_wait ? g_ft_wait(p, 1, nullptr, 0) : 0; OnInnerWait(); return r;
}
static int NVR_FT FtHookSubmitImpl(int eye, const Texture* tex, const TextureBounds* b, int flags) {
    if (NVR_GAME_CALL()) {
        TimedSubmit(eye, tex, b, flags, -1);
        if (g_ft_submit && FgHold(eye, tex, b, flags, -1)) return eye == 0 ? 0 : FgPresent(FtRealSubmit, FtRealWait);
    }
    SubmitFixVr fx;
    if (NVR_GAME_CALL()) tex = FixSubmitVr(eye, tex, b, flags, fx);
    return g_ft_submit ? g_ft_submit(eye, tex, b, flags) : 0;
}
int NVR_FT FtHookSubmit(int eye, const Texture* tex, const TextureBounds* b, int flags) {
    NVR_ENTER();
    try {
        return FtHookSubmitImpl(eye, tex, b, flags);
    } catch (const std::exception& e) {
        hook::GuardFailed("IVRCompositor::Submit (FnTable)", e.what());
    } catch (...) {
        hook::GuardFailed("IVRCompositor::Submit (FnTable)", "unknown error");
    }
    return g_ft_submit ? g_ft_submit(eye, tex, b, flags) : 0;
}
static int NVR_FT FtHookSubmitArrayImpl(int eye, const Texture* tex, uint32_t index, const TextureBounds* b, int flags) {
    if (NVR_GAME_CALL()) {
        TimedSubmit(eye, tex, b, flags, (int)index);
        if (g_ft_submit && FgHold(eye, tex, b, flags, (int)index)) return eye == 0 ? 0 : FgPresent(FtRealSubmit, FtRealWait);
    }
    SubmitFixVr fx;
    if (NVR_GAME_CALL()) tex = FixSubmitVr(eye, tex, b, flags, fx);
    return g_ft_submit_array ? g_ft_submit_array(eye, tex, index, b, flags) : 0;
}
int NVR_FT FtHookSubmitArray(int eye, const Texture* tex, uint32_t index, const TextureBounds* b, int flags) {
    NVR_ENTER();
    try {
        return FtHookSubmitArrayImpl(eye, tex, index, b, flags);
    } catch (const std::exception& e) {
        hook::GuardFailed("IVRCompositor::SubmitWithArrayIndex (FnTable)", e.what());
    } catch (...) {
        hook::GuardFailed("IVRCompositor::SubmitWithArrayIndex (FnTable)", "unknown error");
    }
    return g_ft_submit_array ? g_ft_submit_array(eye, tex, index, b, flags) : 0;
}
static int NVR_FT FtHookWaitGetPosesImpl(TrackedDevicePose* r, uint32_t rn, TrackedDevicePose* g, uint32_t gn) {
    const bool game = NVR_GAME_CALL();
    if (game) FgFlushHeld(FtRealSubmit);
    int e = g_ft_wait ? g_ft_wait(r, rn, g, gn) : 0;
    if (game) { CamShiftPoses(r, rn); CamShiftPoses(g, gn); OnPoses(r, rn); g_fg.last_wait_qpc = g_fg.app_wait_qpc = Qpc(); }
    return e;
}
int NVR_FT FtHookWaitGetPoses(TrackedDevicePose* r, uint32_t rn, TrackedDevicePose* g, uint32_t gn) {
    NVR_ENTER();
    try {
        return FtHookWaitGetPosesImpl(r, rn, g, gn);
    } catch (const std::exception& e) {
        hook::GuardFailed("IVRCompositor::WaitGetPoses (FnTable)", e.what());
    } catch (...) {
        hook::GuardFailed("IVRCompositor::WaitGetPoses (FnTable)", "unknown error");
    }
    return g_ft_wait ? g_ft_wait(r, rn, g, gn) : 0;
}

// IVRCompositor_0xx layout (openvr.h, checked for 012..029): SetTrackingSpace,
// GetTrackingSpace, WaitGetPoses, GetLastPoses, GetLastPoseForTrackedDeviceIndex,
// [GetSubmitTexture (029+)], Submit, [SubmitWithArrayIndex (028+)], ...
void NVR_THIS HookSetTiming(void* self, int mode) {
    NoteTimingMode(mode);
    VtableHooks* h = HooksFor(self);
    if (h && h->set_timing) h->set_timing(self, mode);
}
void NVR_FT FtHookSetTiming(int mode) {
    NoteTimingMode(mode);
    if (g_ft_set_timing) g_ft_set_timing(mode);
}
// 009..011 had Submit at slot 4 with an older signature: not supported.
void PatchCompositor(void* obj, int version, bool fn_table) {
    if (!obj || version < 12) { Log("openvr: compositor version %d not supported", version); return; }
    const int submit_slot = version >= 29 ? 6 : 5;
    const bool has_array = version >= 28;
    const int array_slot = submit_slot + 1;
    if (fn_table) {
        void** table = (void**)obj;
        std::lock_guard<std::mutex> l(g_mutex);
        if (table[submit_slot] == (void*)&FtHookSubmit) return;
        g_ft_wait = (FtWaitGetPosesFn)hook::PatchSlot(&table[2], (void*)&FtHookWaitGetPoses);
        if (HandoffSlot(version) >= 0 && SlotIsCode(&table[HandoffSlot(version)])) g_ft_handoff = (FtHandoffFn)table[HandoffSlot(version)];
        if (TimingSlot(version) >= 0 && SlotIsCode(&table[TimingSlot(version)]))
            g_ft_set_timing = (FtSetTimingFn)hook::PatchSlot(&table[TimingSlot(version)], (void*)&FtHookSetTiming);
        g_ft_submit = (FtSubmitFn)hook::PatchSlot(&table[submit_slot], (void*)&FtHookSubmit);
        if (has_array) g_ft_submit_array = (FtSubmitArrayFn)hook::PatchSlot(&table[array_slot], (void*)&FtHookSubmitArray);
        Log("openvr: FnTable:IVRCompositor_%03d hooked", version);
        return;
    }
    void** vt = *(void***)obj;
    std::lock_guard<std::mutex> l(g_mutex);
    if (g_vtables.count(vt)) return;
    VtableHooks h;
    h.wait = (WaitGetPosesFn)hook::PatchSlot(&vt[2], (void*)&HookWaitGetPoses);
    if (HandoffSlot(version) >= 0 && SlotIsCode(&vt[HandoffSlot(version)])) h.handoff = (HandoffFn)vt[HandoffSlot(version)];
    if (TimingSlot(version) >= 0 && SlotIsCode(&vt[TimingSlot(version)]))
        h.set_timing = (SetTimingFn)hook::PatchSlot(&vt[TimingSlot(version)], (void*)&HookSetTiming);
    h.submit = (SubmitFn)hook::PatchSlot(&vt[submit_slot], (void*)&HookSubmit);
    if (has_array) h.submit_array = (SubmitArrayFn)hook::PatchSlot(&vt[array_slot], (void*)&HookSubmitArray);
    g_vtables[vt] = h;
    Log("openvr: IVRCompositor_%03d hooked (Submit slot %d)", version, submit_slot);
}

// ---- 3D Strength: IVRSystem::GetEyeToHeadTransform (slot 4 in 012..023, 5 in 026) ----
// The game gets a wider eye distance; SteamVR's compositor keeps its own, so
// nothing undoes it. Not in OpenComposite (the OpenXR layer does it there) nor
// in an OpenXR app (SteamVR's OpenXR runtime would pass it on twice).
using EyeToHeadVt = HmdMatrix34* (NVR_THIS*)(void*, HmdMatrix34*, int);
using EyeToHeadFt = HmdMatrix34* (NVR_FT*)(HmdMatrix34*, int);
std::map<void**, EyeToHeadVt> g_e2h_vt;
EyeToHeadFt g_e2h_ft = nullptr;
bool g_openvr_is_oc = false;
std::mutex g_e2h_mutex; // own lock: the hook can run inside any other OpenVR call

void BoostEyeToHead(HmdMatrix34* m) {
    if (!m || g_openvr_is_oc || OpenXrOnly()) return;
    const float k = Runtime::Get().StereoScale(Api::OpenVR);
    if (std::fabs(k - 1.f) > 1e-4f) m->m[0][3] *= k; // the eye's sideways offset from the head
}

HmdMatrix34* NVR_THIS HookEyeToHead(void* self, HmdMatrix34* ret, int eye) {
    EyeToHeadVt real = nullptr;
    const bool game = !hook::FromRuntimeModule(__builtin_return_address(0)); // SteamVR's own calls: untouched
    {
        std::lock_guard<std::mutex> l(g_e2h_mutex);
        auto it = g_e2h_vt.find(*(void***)self);
        if (it != g_e2h_vt.end()) real = it->second;
    }
    if (!real) { if (ret) memset(ret, 0, sizeof *ret); return ret; }
    HmdMatrix34* r = real(self, ret, eye);
    if (game) try { BoostEyeToHead(r); } catch (...) { hook::GuardFailed("GetEyeToHeadTransform", "error"); }
    return r;
}

HmdMatrix34* NVR_FT FtHookEyeToHead(HmdMatrix34* ret, int eye) {
    const bool game = !hook::FromRuntimeModule(__builtin_return_address(0));
    HmdMatrix34* r = g_e2h_ft(ret, eye);
    if (game) BoostEyeToHead(r);
    return r;
}

// ---- "Eye width" of a game: IVRSystem::GetRecommendedRenderTargetSize (slot 0 in every version) ----
// The game is told this width instead of SteamVR's (the height in proportion), so it renders its eye images at it
// - DeoVR: 4096, one eye of an 8K side-by-side video. A game that asks only once, before the hook is in the
// process, keeps the size it has.
using RtSizeVt = void (NVR_THIS*)(void*, uint32_t*, uint32_t*);
using RtSizeFt = void (NVR_FT*)(uint32_t*, uint32_t*);
std::map<void**, RtSizeVt> g_rts_vt;
RtSizeFt g_rts_ft = nullptr;

void WantedEyeSize(uint32_t* w, uint32_t* h) {
    if (!w || !h || !*w || !*h || g_openvr_is_oc || OpenXrOnly()) return;
    const Settings& s = Runtime::Get().Current();
    const uint32_t ow = *w, oh = *h;
    uint32_t nw = ow, nh = oh;
    float scale = 1.f;
    {
        std::lock_guard<std::mutex> l(g_eye_size_mutex);
        scale = g_eye_size.Scale(ow);
        if (!g_eye_size.Answer(ow, oh, s.openvr ? (uint32_t)std::max(0, s.eye_width) : 0u, &nw, &nh)) return;
    }
    *w = nw; *h = nh;
    static std::atomic<uint64_t> told{0};
    const uint64_t k = (uint64_t)ow << 48 | (uint64_t)oh << 32 | (uint64_t)nw << 16 | nh;
    if (told.exchange(k) != k) Log("openvr: the game asked for the eye image size - %ux%u instead of SteamVR's %ux%u (Eye width %d, the game's own scale %.2f)", nw, nh, ow, oh,
                                     s.eye_width, scale);
}

void NVR_THIS HookRtSize(void* self, uint32_t* w, uint32_t* h) {
    RtSizeVt real = nullptr;
    const bool game = !hook::FromRuntimeModule(__builtin_return_address(0));
    {
        std::lock_guard<std::mutex> l(g_e2h_mutex);
        auto it = g_rts_vt.find(*(void***)self);
        if (it != g_rts_vt.end()) real = it->second;
    }
    if (!real) return;
    real(self, w, h);
    if (game) try { WantedEyeSize(w, h); } catch (...) { hook::GuardFailed("GetRecommendedRenderTargetSize", "error"); }
}

void NVR_FT FtHookRtSize(uint32_t* w, uint32_t* h) {
    const bool game = !hook::FromRuntimeModule(__builtin_return_address(0));
    g_rts_ft(w, h);
    if (game) try { WantedEyeSize(w, h); } catch (...) { hook::GuardFailed("GetRecommendedRenderTargetSize", "error"); }
}

void PatchSystem(void* obj, int version, bool fn_table) {
    // (4.6.6) IVRSystem_026 (OpenVR SDK 2.15.6, March 2026) has ComputeDistortionSet before it: slot 5. 024 and 025
    // were never in a published header: left alone.
    const int slot = version >= 12 && version <= 23 ? 4 : version == 26 ? 5 : -1;
    if (!obj || slot < 0 || g_openvr_is_oc) return;
    std::lock_guard<std::mutex> l(g_e2h_mutex);
    if (fn_table) {
        void** table = (void**)obj;
        if (table[slot] == (void*)&FtHookEyeToHead) return;
        g_e2h_ft = (EyeToHeadFt)hook::PatchSlot(&table[slot], (void*)&FtHookEyeToHead);
        if (table[0] != (void*)&FtHookRtSize) g_rts_ft = (RtSizeFt)hook::PatchSlot(&table[0], (void*)&FtHookRtSize);
        return;
    }
    void** vt = *(void***)obj;
    if (g_e2h_vt.count(vt) || vt[slot] == (void*)&HookEyeToHead) return;
    g_e2h_vt[vt] = (EyeToHeadVt)hook::PatchSlot(&vt[slot], (void*)&HookEyeToHead);
    if (vt[0] != (void*)&HookRtSize) g_rts_vt[vt] = (RtSizeVt)hook::PatchSlot(&vt[0], (void*)&HookRtSize);
    Log("openvr: IVRSystem_%03d eye distance hooked (3D Strength)", version);
}

void OnInterface(const char* version, void* p) {
    if (!p || !version) return;
    const char* v = version;
    bool fn_table = strncmp(v, "FnTable:", 8) == 0;
    if (fn_table) v += 8;
    if (strncmp(v, "IVRCompositor_", 14) == 0) PatchCompositor(p, atoi(v + 14), fn_table);
    else if (strncmp(v, "IVRSystem_", 10) == 0) PatchSystem(p, atoi(v + 10), fn_table);
}

// (the runtime's answer goes back as it is: an error of ours while looking at the interface -
// out of memory - must never reach the game as an exception, it would end it)
void OnInterfaceGuarded(const char* version, void* p) {
    try {
        OnInterface(version, p);
    } catch (const std::exception& e) {
        hook::GuardFailed("VR_GetGenericInterface", e.what());
    } catch (...) {
        hook::GuardFailed("VR_GetGenericInterface", "unknown error");
    }
}
void* HookGetGenericInterface(const char* version, int* error) {
    void* p = g_real_ggi(version, error);
    OnInterfaceGuarded(version, p);
    return p;
}

void* NVR_THIS HookCoreGgi(void* self, const char* version, int* error) {
    void* p = g_core_ggi(self, version, error);
    OnInterfaceGuarded(version, p);
    return p;
}

// PSVR2 Clarity may arrive after the game already obtained its
// compositor (the agent injects a moment after openvr_api.dll loads). Then the
// compositor is looked up again, under two rules learned from real crashes:
//   * only through openvr_api.dll's VR_GetGenericInterface, which answers
//     "not initialised" safely. Calling SteamVR's IVRClientCore directly from
//     another thread before VR_Init finished crashed vrclient (Batman Arkham
//     City / Origins, Rise of the Tomb Raider);
//   * only interface versions the game itself contains: OpenComposite (and
//     OpenOVR) stop the game with a "Missing interface" error for versions
//     they don't implement, so blind probing of 012..029 is not safe.
// Games with OpenVR linked in statically (no openvr_api.dll) are not probed;
// their GetGenericInterface calls are caught by the client-core hook.
std::vector<int> InterfaceVersionsInGame(const char* kTag, int lo, int hi);
std::vector<int> CompositorVersionsInGame() { return InterfaceVersionsInGame("IVRCompositor_0", 12, 29); }

std::vector<int> InterfaceVersionsInGame(const char* kTag, int lo, int hi) {
    std::vector<int> found;
    const size_t tag_len = strlen(kTag);
    HMODULE mods[512];
    DWORD bytes = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &bytes)) return found;
    wchar_t windir[MAX_PATH] = {};
    GetWindowsDirectoryW(windir, MAX_PATH);
    const size_t wl = wcslen(windir);
    for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < 512; ++i) {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(mods[i], path, MAX_PATH);
        if (_wcsnicmp(path, windir, wl) == 0) continue; // Windows' own DLLs
        const wchar_t* base = wcsrchr(path, L'\\');
        base = base ? base + 1 : path;
        // the runtime / OpenComposite DLLs list every version they know: only the game's modules count
        if (!_wcsicmp(base, L"openvr_api.dll") || !_wcsnicmp(base, L"vrclient", 8) || !_wcsnicmp(base, APP_ID_W L"_", sizeof(APP_ID "_") - 1))
            continue;
        MODULEINFO mi{};
        if (!K32GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof mi)) continue;
        const unsigned char* p = (const unsigned char*)mi.lpBaseOfDll;
        auto* dos = (const IMAGE_DOS_HEADER*)p;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) continue;
        auto* nt = (const IMAGE_NT_HEADERS*)(p + dos->e_lfanew);
        const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
        for (WORD k = 0; k < nt->FileHeader.NumberOfSections; ++k, ++sec) {
            if (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) continue; // strings live in data sections
            if (!(sec->Characteristics & IMAGE_SCN_MEM_READ)) continue;
            if (sec->VirtualAddress >= mi.SizeOfImage) continue;
            const unsigned char* s0 = p + sec->VirtualAddress;
            const size_t n = std::min<size_t>(sec->Misc.VirtualSize, mi.SizeOfImage - sec->VirtualAddress);
            for (size_t j = 0; j + tag_len + 3 <= n; ++j) {
                if (s0[j] != 'I' || memcmp(s0 + j, kTag, tag_len) != 0) continue;
                const unsigned char* d = s0 + j + tag_len;
                if (d[0] < '0' || d[0] > '9' || d[1] < '0' || d[1] > '9') continue;
                const int v = (d[0] - '0') * 10 + (d[1] - '0');
                if (v >= lo && v <= hi && std::find(found.begin(), found.end(), v) == found.end()) found.push_back(v);
            }
        }
    }
    return found;
}

// OpenComposite / OpenOVR in place of SteamVR's openvr_api.dll: it says so in
// its own strings. Its frames are processed by the OpenXR layer, so nothing is
// probed there at all.
bool IsOpenComposite(HMODULE m) {
    MODULEINFO mi{};
    if (!m || !K32GetModuleInformation(GetCurrentProcess(), m, &mi, sizeof mi)) return false;
    const unsigned char* p = (const unsigned char*)mi.lpBaseOfDll;
    auto* nt = (const IMAGE_NT_HEADERS*)(p + ((const IMAGE_DOS_HEADER*)p)->e_lfanew);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    static const char kTag[] = "OpenComposite";
    for (WORD k = 0; k < nt->FileHeader.NumberOfSections; ++k, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) || !(sec->Characteristics & IMAGE_SCN_MEM_READ)) continue;
        if (sec->VirtualAddress >= mi.SizeOfImage) continue;
        const unsigned char* s0 = p + sec->VirtualAddress;
        const size_t n = std::min<size_t>(sec->Misc.VirtualSize, mi.SizeOfImage - sec->VirtualAddress);
        for (size_t j = 0; j + sizeof kTag <= n; ++j)
            if (s0[j] == 'O' && memcmp(s0 + j, kTag, sizeof kTag - 1) == 0) return true;
    }
    return false;
}

int PatchExisting(const std::vector<int>& versions) {
    int patched = 0;
    // the game may have its IVRSystem already: its versions get the 3D Strength hook
    static std::vector<int> systems = InterfaceVersionsInGame("IVRSystem_0", 12, 23);
    for (int v : systems) {
        char name[32];
        snprintf(name, sizeof name, "IVRSystem_%03d", v);
        int err = 0;
        if (void* sys = g_real_ggi ? g_real_ggi(name, &err) : nullptr) PatchSystem(sys, v, false);
    }
    for (int v : versions) {
        char name[32];
        snprintf(name, sizeof name, "IVRCompositor_%03d", v);
        int err = 0;
        void* c = g_real_ggi ? g_real_ggi(name, &err) : nullptr; // openvr_api: safe before VR_Init
        if (c) { PatchCompositor(c, v, false); ++patched; }
    }
    return patched;
}

// OpenVR may be initialised only after the hook arrived: try for a minute
// until a compositor answers; later GetGenericInterface calls are caught by
// the detours anyway.
void PatchExistingLoop() {
    static std::atomic<bool> running{false};
    if (running.exchange(true)) return;
    if (IsOpenComposite(GetModuleHandleW(L"openvr_api.dll"))) {
        Log("openvr: openvr_api.dll is OpenComposite - its frames go through OpenXR (the OpenXR layer processes them)");
        running = false;
        return;
    }
    std::vector<int> versions = CompositorVersionsInGame();
    if (versions.empty()) {
        Log("openvr: no IVRCompositor version string in the game's modules - waiting for the game's own requests");
        running = false;
        return;
    }
    for (int i = 0; i < 30 && g_real_ggi; ++i) {
        if (int n = PatchExisting(versions)) {
            Log("openvr: OpenVR is running - %d compositor interface(s) patched", n);
            break;
        }
        Sleep(2000);
    }
    running = false;
}

using ShutdownFn = void (*)();
ShutdownFn g_real_shutdown = nullptr;
void HookShutdown() {
    g_system = nullptr;
    g_system_tried = false;
    g_head_valid = false;
    if (g_real_shutdown) g_real_shutdown();
}

} // namespace

namespace nvr::hook {
void InstallOpenVR(HMODULE m) {
    Log("openvr_api.dll detected");
    g_openvr_is_oc = IsOpenComposite(m);
    g_real_ggi = (GetGenericInterfaceFn)Install((void*)GetProcAddress(m, "VR_GetGenericInterface"),
                                                (void*)&HookGetGenericInterface, "VR_GetGenericInterface");
    g_real_shutdown = (ShutdownFn)Install((void*)GetProcAddress(m, "VR_ShutdownInternal"), (void*)&HookShutdown,
                                          "VR_ShutdownInternal");
    if (g_real_ggi) Defer(&PatchExistingLoop);
}

void InstallVrClient(HMODULE m) {
    using FactoryFn = void* (*)(const char*, int*);
    auto factory = (FactoryFn)GetProcAddress(m, "VRClientCoreFactory");
    if (!factory) return;
    std::lock_guard<std::mutex> l(g_mutex);
    if (g_core) return;
    for (const char* v : {"IVRClientCore_003", "IVRClientCore_002"}) {
        int rc = 0;
        void* core = factory(v, &rc);
        if (!core) continue;
        void** vt = *(void***)core;
        if (vt[3] == (void*)&HookCoreGgi) return;
        g_core = core;
        g_core_ggi = (CoreGgiFn)PatchSlot(&vt[3], (void*)&HookCoreGgi);
        Log("openvr: SteamVR client core %s hooked (covers games with OpenVR linked in statically)", v);
        return;
    }
}
} // namespace nvr::hook
