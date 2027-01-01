// Neural Rendering VR - GPL-3.0-or-later
//
// Native Oculus (LibOVR) games. The Oculus runtime DLL LibOVRRT64_1.dll is
// detoured. Each committed texture swap chain is processed in
// ovr_CommitTextureSwapChain, before the runtime takes it; which part of the
// chain is which eye comes from the eye-FOV layers of the last submitted frame.
//
// Struct layouts mirror the public Oculus PC SDK C ABI (OVR_CAPI.h). The 128
// reserved bytes in ovrLayerHeader exist from SDK minor version 25 on; the
// version the game requested is read in ovr_Initialize. (Same approach as the
// GPL-3 CheekyFoveatedDLSS libovr_abi.hpp.)
#include "../common/pvr_gaze.hpp"
#include "../common/fg_mods.hpp"
#include "hook.hpp"
#include "../bridge/bridge.hpp"
#include "../common/failed.hpp"
#include "../common/log.hpp"
#include "../common/runtime_state.hpp"
#include "../common/edition.hpp"
#include "../common/fg_pacer.hpp"
#include "../common/fps_meter.hpp"
#include "../common/fill_size.hpp"
#include "../common/fg_aer.hpp"
#include "../bridge/game_vrs.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <atomic>
#include "../common/fill_adapt.hpp"
#include <map>
#include <mutex>
#include <vector>

using namespace nvr;

namespace {

using Result = int32_t;
using Session = void*;
using Chain = void*;

#pragma pack(push, 8)
struct InitParams { uint32_t Flags; uint32_t RequestedMinorVersion; void* LogCallback; uintptr_t UserData; uint32_t ConnectionTimeoutMS; uint32_t pad; };
struct ChainDesc { int Type, Format, ArraySize, Width, Height, MipLevels, SampleCount; char StaticImage; char pad[3]; unsigned MiscFlags, BindFlags; };
struct Recti { int x, y, w, h; };
struct FovPort { float UpTan, DownTan, LeftTan, RightTan; };
struct Quatf { float x, y, z, w; };
struct Posef { Quatf Orientation; float Position[3]; };
struct alignas(8) Header { int Type; unsigned Flags; char Reserved[128]; };
struct alignas(8) LegacyHeader { int Type; unsigned Flags; };
template <class H> struct alignas(8) EyeFov {
    H Header;
    Chain ColorTexture[2];
    Recti Viewport[2];
    FovPort Fov[2];
    Posef RenderPose[2];
    double SensorSampleTime;
};
struct Matrix4f { float M[4][4]; };
template <class H> struct alignas(8) EyeMatrix {
    H Header;
    Chain ColorTexture[2];
    Recti Viewport[2];
    Posef RenderPose[2];
    Matrix4f Matrix[2];
    double SensorSampleTime;
};
template <class H> struct alignas(8) Quad {
    H Header;
    Chain ColorTexture;
    Recti Viewport;
    Posef QuadPoseCenter;
    float QuadSize[2];
};
// ovrPoseStatef / ovrTrackingState (OVR_CAPI.h)
struct alignas(8) PoseState { Posef ThePose; float AngVel[3], LinVel[3], AngAcc[3], LinAcc[3]; float pad0; double TimeInSeconds; };
struct alignas(8) TrackingState { PoseState HeadPose; unsigned StatusFlags; PoseState HandPoses[2]; unsigned HandStatusFlags[2]; Posef CalibratedOrigin; };
#pragma pack(pop)
static_assert(sizeof(PoseState) == 88 && offsetof(TrackingState, HandPoses) == 96 && offsetof(TrackingState, CalibratedOrigin) == 280,
              "ovrTrackingState");
static_assert(offsetof(EyeFov<Header>, ColorTexture) == 136, "ovrLayerEyeFov");
static_assert(offsetof(EyeFov<LegacyHeader>, ColorTexture) == 8, "legacy ovrLayerEyeFov");
static_assert(sizeof(ChainDesc) == 40, "ovrTextureSwapChainDesc");

enum { LayerEyeFov = 1, LayerEyeFovDepth = 2, LayerQuad = 3, LayerEyeMatrix = 5, LayerEyeFovMultires = 7 };
constexpr unsigned kLayerHeadLocked = 4; // ovrLayerFlag_HeadLocked

using InitializeFn = Result (*)(const InitParams*);
using CreateChainDXFn = Result (*)(Session, IUnknown*, const ChainDesc*, Chain*);
using CreateChainVkFn = Result (*)(Session, VkDevice, const ChainDesc*, Chain*);
using CreateChainGLFn = Result (*)(Session, const ChainDesc*, Chain*);   // OVR_CAPI_GL.h
using GetBufferGLFn = Result (*)(Session, Chain, int, unsigned int*);
using SetSyncQueueVkFn = Result (*)(Session, VkQueue);
using GetBufferDXFn = Result (*)(Session, Chain, int, IID, void**);
using GetBufferVkFn = Result (*)(Session, Chain, int, VkImage*);
using GetCurrentIndexFn = Result (*)(Session, Chain, int*);
using GetDescFn = Result (*)(Session, Chain, ChainDesc*);
using CommitFn = Result (*)(Session, Chain);
using DestroyChainFn = void (*)(Session, Chain);
using EndFrameFn = Result (*)(Session, long long, const void*, const void* const*, unsigned);
using DestroyFn = void (*)(Session);
using WaitToBeginFn = Result (*)(Session, long long);
using BeginFrameFn = Result (*)(Session, long long);

InitializeFn r_init = nullptr;
CreateChainDXFn r_create_dx = nullptr;
CreateChainVkFn r_create_vk = nullptr;
CreateChainGLFn r_create_gl = nullptr;
GetBufferGLFn r_buffer_gl = nullptr;
SetSyncQueueVkFn r_sync_queue = nullptr;
GetBufferDXFn r_buffer_dx = nullptr;
GetBufferVkFn r_buffer_vk = nullptr;
GetCurrentIndexFn r_current = nullptr;
GetDescFn r_desc = nullptr;
CommitFn r_commit = nullptr;
DestroyChainFn r_destroy_chain = nullptr;
EndFrameFn r_end = nullptr, r_submit = nullptr, r_submit2 = nullptr;
DestroyFn r_destroy = nullptr;
WaitToBeginFn r_wait_begin = nullptr;
BeginFrameFn r_begin = nullptr;

enum class Gfx { Unknown, D3D11, D3D12, Vulkan, OpenGL };

struct EyeUse { int eye; Recti vp; FovPort fov; Quatf pose; unsigned flags; };
constexpr unsigned kOriginBottomLeft = 0x02; // ovrLayerFlag_TextureOriginAtBottomLeft (OpenGL)
// (4.6.0) A Direct3D / Vulkan game (or its mod) that says its images start at the bottom: the image rows are the
// view's bottom first. The engine's tangents are given upside down to match - DLSS 5's motion, frame generation's
// head compensation and edge fill's geometry then read the rows the right way (before, a fill made from such an
// image came out mirrored against it, and pitch moved the wrong way in made frames). Our own layers copy the
// game's flags, so what we write is stored the same way round.
std::atomic<bool> g_ovr_flip{false};
FovTan OvrTan(const FovPort& f, bool flip) {
    return flip ? FovTan{-f.LeftTan, f.RightTan, -f.DownTan, f.UpTan} : FovTan{-f.LeftTan, f.RightTan, f.UpTan, -f.DownTan};
}

struct ChainInfo {
    Session session = nullptr;
    Gfx gfx = Gfx::Unknown;
    ID3D11Device* d3d11 = nullptr;
    ID3D12CommandQueue* d3d12 = nullptr;
    VkDevice vk = VK_NULL_HANDLE;
    ChainDesc desc{};
    std::vector<uint64_t> buffers; // ID3D11Texture2D* / ID3D12Resource* / VkImage (64-bit even in 32-bit builds)
    std::vector<EyeUse> uses;
};

std::mutex g_mutex;
uint32_t g_minor = 0;
std::map<Chain, ChainInfo> g_chains;
std::map<Session, VkQueue> g_vk_queue;

// ---- frame generation (LibOVR) ---------------------------------------------
// At the game's ovr_EndFrame / ovr_SubmitFrame the frames in between (made
// from the last two committed frames) are submitted first, each in a frame of
// its own, with the eye poses they were made for, then the game's frame.
// Direct3D 11 / 12 swap chains; eye-FOV scene layers.
struct OvrFgEye { Chain chain = nullptr; int w = 0, h = 0, fmt = 0; std::vector<uint64_t> bufs; };
// (4.6.3) Frame generation "a frame ahead" (see OvrFgPresent): what one game frame leaves for the next one to show
struct OvrFgAhead {
    OvrFgEye made[3][2], real[2];
    Posef made_pose[3][2]{}, real_pose[2]{};
    FovPort fov[2]{};
    int n = 0;          // made frames held (the multiplier - 1)
    int64_t frame = -1; // the game frame they belong to
    bool ok = false;
    bool aer = false;   // made in AER mode (4.6.5)
};
struct OvrFg {
    OvrFgEye out[2];
    OvrFgAhead ahead;
    bool ahead_logged = false;
    bool ahead_off = false; // the runtime gave no chains for it: frames are made the direct way this session
    // the game's own image of each eye as last committed (a Direct3D 11 texture and the eye's rectangle in it):
    // the copy of the game's frame kept a frame ahead is made from it directly
    uint64_t game_buf[2] = {0, 0};
    Recti game_vp[2]{};
    unsigned game_flags[2] = {0, 0};
    Session session = nullptr;
    bool have_prev = false;
    Posef prev_pose[2]{};
    bool captured[2] = {};
    uint32_t frame = 0;
    FgPacer pacer;
    double period_ms = 0;
    int64_t last_end = 0;
    ULONGLONG changed_at = 0;
    bool logged = false;
    Failed refused; // the runtime rejected a generated frame: this one goes as it is, tried again in a moment
    int64_t last_call = 0;
    // each eye's own last two captures: made frames are made per eye between its own two,
    // at the same moment for both eyes (alternate-eye rendering: two frames apart)
    int64_t cap_frame[2][2] = {{-1, -1}, {-1, -1}};
    Posef cap_pose[2][2]{};
    // alternate-eye rendering: one eye's render pose unchanged while the other moved on,
    // the unchanged one alternating; its image is a copy then (kept out of the history)
    Posef aer_pose[2]{};
    bool aer_pose_ok = false;
    int aer_stale_last = -1, aer_hits = 0;
    bool aer = false;
    AerPhase phase;     // AER mode: which eye of a pair is the older one
    int logged_older = -2;
    // edge fill (VR panel): its own chains, the frame each eye's fill history holds
    OvrFgEye fill_out[2];
    int64_t fill_cap[2] = {-1, -1};
    bool fill_logged = false;
} g_ofg;
// every swap chain of our own
std::vector<OvrFgEye*> OvrFgChains() {
    std::vector<OvrFgEye*> v{&g_ofg.out[0], &g_ofg.out[1], &g_ofg.fill_out[0], &g_ofg.fill_out[1]};
    for (int e = 0; e < 2; ++e) {
        v.push_back(&g_ofg.ahead.real[e]);
        for (int i = 0; i < 3; ++i) v.push_back(&g_ofg.ahead.made[i][e]);
    }
    return v;
}
// (4.6.3) Chains of ours no longer used (the way frames are made changed: a frame ahead <-> direct / AER mode):
// given back a few game frames later - the runtime may still be showing the last frame that named them.
// Runtimes allow only so many chains, and each holds three eye images of video memory.
struct OvrDeadChain { Chain chain; Session session; int frames; };
std::vector<OvrDeadChain> g_ovr_dead;
void OvrFgRetire(OvrFgEye& o) {
    if (o.chain) g_ovr_dead.push_back(OvrDeadChain{o.chain, g_ofg.session, 6});
    o = OvrFgEye{};
}
// edge fill on for Oculus games
bool OvrFillOn() {
    static const bool anticheat = !AntiCheatInProcess().empty();
    const Settings& st = Runtime::Get().Current();
    return !anticheat && st.oculus && st.fill_mode > 0;
}

// Tests (NVR_TEST_FG_PRESENTER): the presenter's decisions without a working GPU
// bridge (Wine shares no textures): captures and made frames count as done
bool OvrFgTestPresenter() {
    static const bool t = GetEnvironmentVariableW(L"NVR_TEST_FG_PRESENTER", nullptr, 0) != 0;
    return t;
}

// real time (100 ns): speed hacks change the game's own clocks, not this one
int64_t OvrQpc() { return (int64_t)Real100ns(); }
double OvrMs(int64_t d) { return d / 10000.0; }


bool OvrOk(Result r) { return r >= 0; }
thread_local bool t_ovr_gen = false; // the frame being handed to the runtime is a made one (FPS counter)
// edge fill's place in the chain of submits (FilledReal); "dry": the fill is made, nothing is handed to the runtime
// (frame generation a frame ahead makes the fill for the frames it shows next time)
thread_local EndFrameFn t_fill_real = nullptr;
thread_local bool t_fill_dry = false;
Result FilledReal(Session s, long long frame, const void* scale, const void* const* layers, unsigned n);
Result FillPass(Session s, long long frame, const void* scale, const void* const* layers, unsigned n) {
    return t_fill_dry ? (Result)0 : t_fill_real(s, frame, scale, layers, n);
}

PixelFormat OvrFormat(int f, bool* srgb, int* vk) {
    *srgb = false;
    *vk = 0;
    switch (f) {
    case 5: *srgb = true; [[fallthrough]];
    case 4: *vk = *srgb ? 43 : 37; return PixelFormat::RGBA8;
    case 9: *srgb = true; [[fallthrough]];
    case 8: return PixelFormat::BGRX8; // B8G8R8X8 (D3D only)
    case 7: *srgb = true; [[fallthrough]];
    case 6: *vk = *srgb ? 50 : 44; return PixelFormat::BGRA8;
    case 10: *vk = 97; return PixelFormat::RGBA16F;
    case 25: *vk = 122; return PixelFormat::RG11B10F;
    default: return PixelFormat::Unknown;
    }
}

Result HookInitialize(const InitParams* p) {
    g_minor = p ? p->RequestedMinorVersion : 0;
    Log("libovr: ovr_Initialize, SDK minor version %u", g_minor);
    return r_init(p);
}

Result HookCreateChainDX(Session s, IUnknown* d3d, const ChainDesc* desc, Chain* out) {
    Result r = r_create_dx(s, d3d, desc, out);
    try { // (the runtime's answer goes back as it is: an error of ours here never reaches the game)
        if (!OvrOk(r) || !out || !*out || !d3d || !desc) return r;
        std::lock_guard<std::mutex> l(g_mutex);
        ChainInfo& c = g_chains[*out];
        c = ChainInfo{};
        c.session = s;
        c.desc = *desc;
        ID3D12CommandQueue* q = nullptr;
        ID3D11Device* dev = nullptr;
        if (SUCCEEDED(d3d->QueryInterface(IID_PPV_ARGS(&q)))) { c.gfx = Gfx::D3D12; c.d3d12 = q; q->Release(); }
        else if (SUCCEEDED(d3d->QueryInterface(IID_PPV_ARGS(&dev)))) { c.gfx = Gfx::D3D11; c.d3d11 = dev; dev->Release(); }
    } catch (const std::exception& e) {
        hook::GuardFailed("ovr_CreateTextureSwapChainDX", e.what());
    } catch (...) {
        hook::GuardFailed("ovr_CreateTextureSwapChainDX", "unknown error");
    }
    return r;
}

Result HookCreateChainVk(Session s, VkDevice dev, const ChainDesc* desc, Chain* out) {
    Result r = r_create_vk(s, dev, desc, out);
    try { // (the runtime's answer goes back as it is: an error of ours here never reaches the game)
        if (!OvrOk(r) || !out || !*out || !desc) return r;
        std::lock_guard<std::mutex> l(g_mutex);
        ChainInfo& c = g_chains[*out];
        c = ChainInfo{};
        c.session = s;
        c.desc = *desc;
        c.gfx = Gfx::Vulkan;
        c.vk = dev;
    } catch (const std::exception& e) {
        hook::GuardFailed("ovr_CreateTextureSwapChainVk", e.what());
    } catch (...) {
        hook::GuardFailed("ovr_CreateTextureSwapChainVk", "unknown error");
    }
    return r;
}

Result HookCreateChainGL(Session s, const ChainDesc* desc, Chain* out) {
    Result r = r_create_gl(s, desc, out);
    try { // (the runtime's answer goes back as it is: an error of ours here never reaches the game)
        if (!OvrOk(r) || !out || !*out || !desc) return r;
        std::lock_guard<std::mutex> l(g_mutex);
        ChainInfo& c = g_chains[*out];
        c = ChainInfo{};
        c.session = s;
        c.desc = *desc;
        c.gfx = Gfx::OpenGL;
    } catch (const std::exception& e) {
        hook::GuardFailed("ovr_CreateTextureSwapChainGL", e.what());
    } catch (...) {
        hook::GuardFailed("ovr_CreateTextureSwapChainGL", "unknown error");
    }
    return r;
}

Result HookSetSyncQueueVk(Session s, VkQueue q) {
    try { std::lock_guard<std::mutex> l(g_mutex); g_vk_queue[s] = q; } catch (...) { hook::GuardFailed("ovr_SetSynchronizationQueueVk", "error"); }
    return r_sync_queue(s, q);
}

void DestroyChainInfo(Chain chain) {
    std::lock_guard<std::mutex> l(g_mutex);
    g_chains.erase(chain);
}

void HookDestroyChain(Session s, Chain chain) {
    try { DestroyChainInfo(chain); } catch (...) { hook::GuardFailed("ovr_DestroyTextureSwapChain", "error"); }
    g_ofg.game_buf[0] = g_ofg.game_buf[1] = 0; // (a chain's images go with it: the next commit names them again)
    r_destroy_chain(s, chain); // (always destroyed, once)
}

uint64_t Buffer(ChainInfo& c, Chain chain, int index) {
    if (index < 0) return 0;
    if ((size_t)index < c.buffers.size() && c.buffers[index]) return c.buffers[index];
    uint64_t p = 0;
    if (c.gfx == Gfx::D3D11 && r_buffer_dx) {
        ID3D11Texture2D* t = nullptr;
        if (OvrOk(r_buffer_dx(c.session, chain, index, __uuidof(ID3D11Texture2D), (void**)&t)) && t) { p = (uint64_t)(uintptr_t)t; t->Release(); }
    } else if (c.gfx == Gfx::D3D12 && r_buffer_dx) {
        ID3D12Resource* t = nullptr;
        if (OvrOk(r_buffer_dx(c.session, chain, index, __uuidof(ID3D12Resource), (void**)&t)) && t) { p = (uint64_t)(uintptr_t)t; t->Release(); }
    } else if (c.gfx == Gfx::OpenGL && r_buffer_gl) {
        unsigned int name = 0;
        if (OvrOk(r_buffer_gl(c.session, chain, index, &name))) p = name;
    } else if (c.gfx == Gfx::Vulkan && r_buffer_vk) {
        VkImage img = VK_NULL_HANDLE;
        if (OvrOk(r_buffer_vk(c.session, chain, index, &img))) p = (uint64_t)img;
    }
    if ((size_t)index >= c.buffers.size()) c.buffers.resize(index + 1, 0);
    c.buffers[index] = p;
    return p;
}

// ---- D3D12 queue capture --------------------------------------------------
// A D3D12 swap chain created before PSVR2 Clarity arrived carries no queue. The
// game's direct queue is learned from ID3D12CommandQueue::ExecuteCommandLists
// (vtable slot 10, shared by every queue of the D3D12 runtime).
using ExecFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
ExecFn g_real_exec = nullptr;
std::mutex g_queue_mutex;
std::map<ID3D12Device*, ID3D12CommandQueue*> g_direct_queue; // last direct queue seen per device

void STDMETHODCALLTYPE HookExec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    static thread_local ID3D12CommandQueue* last = nullptr;
    try { // (the game's submit always goes on: an error of ours here would leave its frame unsubmitted)
        if (q && q != last) {
            last = q;
            if (q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                ID3D12Device* dev = nullptr;
                if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&dev)))) {
                    std::lock_guard<std::mutex> l(g_queue_mutex);
                    g_direct_queue[dev] = q;
                    dev->Release();
                }
            }
        }
    } catch (...) {
        hook::GuardFailed("ExecuteCommandLists", "error");
    }
    g_real_exec(q, n, lists);
}

// Installed only when a D3D12 swap chain created before the hook arrived has
// to be recovered, and from that chain's own device. (Installing it in every
// LibOVR game, on a device of its own, crashed Luke Ross' Cyberpunk 2077 mod
// right away - and its swap chains are D3D11, so it was never needed there.)
void QueueCaptureFor(ID3D12Device* dev) {
    static std::atomic<bool> done{false};
    if (!dev || done.exchange(true)) return;
    D3D12_COMMAND_QUEUE_DESC qd{};
    ID3D12CommandQueue* q = nullptr;
    if (SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) {
        void* exec = (*(void***)q)[10];
        g_real_exec = (ExecFn)hook::Install(exec, (void*)&HookExec, "ID3D12CommandQueue::ExecuteCommandLists");
        q->Release();
    }
}

ID3D12CommandQueue* QueueFor(ID3D12Resource* r) {
    ID3D12Device* dev = nullptr;
    if (!r || FAILED(r->GetDevice(IID_PPV_ARGS(&dev)))) return nullptr;
    ID3D12CommandQueue* q = nullptr;
    {
        std::lock_guard<std::mutex> l(g_queue_mutex);
        auto it = g_direct_queue.find(dev);
        if (it != g_direct_queue.end()) q = it->second;
    }
    dev->Release();
    return q;
}

// Swap chain created before PSVR2 Clarity was injected: D3D11 chains are recovered
// from the chain itself (texture -> device), D3D12 chains with the game's
// direct queue seen by the capture above. Vulkan chains need the per-game install.
ChainInfo* Recover(Session s, Chain chain) {
    if (!r_desc || !r_buffer_dx) return nullptr;
    ChainDesc d{};
    if (!OvrOk(r_desc(s, chain, &d))) return nullptr;
    ID3D11Texture2D* t = nullptr;
    if (!OvrOk(r_buffer_dx(s, chain, 0, __uuidof(ID3D11Texture2D), (void**)&t)) || !t) {
        ID3D12Resource* r12 = nullptr;
        if (OvrOk(r_buffer_dx(s, chain, 0, __uuidof(ID3D12Resource), (void**)&r12)) && r12) {
            ID3D12CommandQueue* q = QueueFor(r12);
            if (!q) {
                ID3D12Device* dev = nullptr;
                if (SUCCEEDED(r12->GetDevice(IID_PPV_ARGS(&dev)))) { QueueCaptureFor(dev); dev->Release(); }
                r12->Release();
                NVR_LOG_ONCE("libovr: a D3D12 swap chain existed before " APP_NAME " loaded - learning the game's queue");
                return nullptr; // queue not seen yet: try again next commit
            }
            r12->Release();
            ChainInfo& c = g_chains[chain];
            c = ChainInfo{};
            c.session = s;
            c.desc = d;
            c.gfx = Gfx::D3D12;
            c.d3d12 = q;
            Log("libovr: recovered a D3D12 swap chain created before " APP_NAME " loaded");
            return &c;
        }
        unsigned int gl_name = 0;
        using CurrentContextFn = HGLRC(WINAPI*)();
        HMODULE gl = GetModuleHandleW(L"opengl32.dll");
        auto current = gl ? (CurrentContextFn)GetProcAddress(gl, "wglGetCurrentContext") : nullptr;
        if (r_buffer_gl && current && current() && OvrOk(r_buffer_gl(s, chain, 0, &gl_name)) && gl_name) {
            ChainInfo& c = g_chains[chain];
            c = ChainInfo{};
            c.session = s;
            c.desc = d;
            c.gfx = Gfx::OpenGL;
            Log("libovr: recovered an OpenGL swap chain created before " APP_NAME " loaded");
            return &c;
        }
        VkImage img = VK_NULL_HANDLE;
        VkDevice vk = VkLayerSingleDevice();
        if (r_buffer_vk && vk && OvrOk(r_buffer_vk(s, chain, 0, &img)) && img) {
            ChainInfo& c = g_chains[chain];
            c = ChainInfo{};
            c.session = s;
            c.desc = d;
            c.gfx = Gfx::Vulkan;
            c.vk = vk;
            Log("libovr: recovered a Vulkan swap chain created before " APP_NAME " loaded (device from the Vulkan layer)");
            return &c;
        }
        NVR_LOG_ONCE("libovr: a Vulkan swap chain existed before " APP_NAME " loaded - install the Vulkan helper layer "
                     "(" APP_ID "-LayerInstaller) and restart the game");
        return nullptr;
    }
    ID3D11Device* dev = nullptr;
    t->GetDevice(&dev);
    t->Release();
    if (!dev) return nullptr;
    ChainInfo& c = g_chains[chain];
    c = ChainInfo{};
    c.session = s;
    c.desc = d;
    c.gfx = Gfx::D3D11;
    c.d3d11 = dev;
    dev->Release(); // the game owns the device
    Log("libovr: recovered a D3D11 swap chain created before " APP_NAME " loaded");
    return &c;
}

// An OpenXR session in this process means the app is an OpenXR app on Meta's
// runtime (which lives in this same DLL), e.g. OVRPlugin or a mod host with a
// statically linked OpenXR loader. The OpenXR layer processes its frames.
bool OpenXrApp() {
    static ULONGLONG checked = 0;
    static bool result = false;
    ULONGLONG now = GetTickCount64();
    if (hook::XrRouted()) { // (4.6.6) a LibOVR runtime answering with OpenXR, routed through the OpenXR loader
        if (!result) { result = true; Log("libovr: this LibOVR runtime answers the game with OpenXR - left to the OpenXR layer"); }
        return true;
    }
    if (now - checked > 1000) {
        checked = now;
        bool r = IsOpenXrProcess();
        if (r && !result) Log("libovr: this process runs an OpenXR session - left to the OpenXR layer");
        result = r;
    }
    return result;
}

bool FgOnOvr(Gfx g) {
    const Settings& st = Runtime::Get().Current();
    return kFrameGen && st.fg_on && st.oculus && (g == Gfx::D3D11 || g == Gfx::D3D12 || g == Gfx::OpenGL || g == Gfx::Vulkan);
}

// The game's Vulkan device and queue for a chain (g_mutex held)
bool OvrVkEye(const ChainInfo& c, VkEye& e) {
    e.device = c.vk;
    e.physical = VkLookupPhysical(c.vk);
    e.queue_family = hook::VkQueueFamilyOf(c.vk); // recorded by the vkCreateDevice hook or the Vulkan layer
    auto q = g_vk_queue.find(c.session);
    if (q != g_vk_queue.end()) e.queue = q->second;
    else {
        // ovr_SetSynchronizationQueueVk ran before PSVR2 Clarity arrived: the
        // game's queue is (practically always) queue 0 of its first family
        using GetQueueFn = void(VKAPI_PTR*)(VkDevice, uint32_t, uint32_t, VkQueue*);
        HMODULE vkm = GetModuleHandleW(L"vulkan-1.dll");
        auto gdpa = vkm ? (PFN_vkGetDeviceProcAddr)GetProcAddress(vkm, "vkGetDeviceProcAddr") : nullptr;
        auto get_queue = gdpa ? (GetQueueFn)gdpa(c.vk, "vkGetDeviceQueue") : nullptr;
        if (get_queue) get_queue(c.vk, e.queue_family, 0, &e.queue);
        if (!e.queue) return false;
        g_vk_queue[c.session] = e.queue;
        NVR_LOG_ONCE("libovr: Vulkan sync queue not seen - using queue 0 of family %u", e.queue_family);
    }
    return true;
}

void ProcessChain(Session session, Chain chain) {
    Runtime& rt = Runtime::Get();
    const Settings& st = rt.Tick();
    if (OpenXrApp()) return;
    {   // tests (NVR_TEST_STALL_MS): our work on each frame made that slow - the stall guard must stop it
        static const int stall = [] { char b[16] = {}; return GetEnvironmentVariableA("NVR_TEST_STALL_MS", b, sizeof b) ? atoi(b) : 0; }();
        if (stall > 0) Sleep((DWORD)stall);
    }
    const bool dlss = rt.Active(Api::Oculus);
    const bool fill = OvrFillOn();
    if (!dlss && !st.fg_on && !fill) return;
    std::lock_guard<std::mutex> l(g_mutex);
    auto it = g_chains.find(chain);
    ChainInfo* found = it != g_chains.end() ? &it->second : Recover(session, chain);
    if (!found) return;
    ChainInfo& c = *found;
    if (c.uses.empty() || c.gfx == Gfx::Unknown || c.desc.SampleCount > 1 || c.desc.StaticImage) {
        NVR_LOG_ONCE("libovr: commit of a chain that is not an eye image yet (eye uses %u, graphics %d, samples %d, static %d)",
                     (unsigned)c.uses.size(), (int)c.gfx, c.desc.SampleCount, (int)c.desc.StaticImage);
        return;
    }
    static bool first_commit[5] = {}; // once per graphics API
    if (!first_commit[(int)c.gfx]) {
        first_commit[(int)c.gfx] = true;
        Log("libovr: first eye commit (%dx%d, format %d, %s)", c.desc.Width, c.desc.Height, c.desc.Format,
            c.gfx == Gfx::D3D11 ? "D3D11" : c.gfx == Gfx::D3D12 ? "D3D12" : c.gfx == Gfx::OpenGL ? "OpenGL" : "Vulkan");
    }
    int index = -1;
    if (!r_current || !OvrOk(r_current(c.session, chain, &index))) return;
    const uint64_t buf = Buffer(c, chain, index);
    if (!buf) return;
    const bool fg = FgOnOvr(c.gfx);
    if (!dlss && !fg && !fill) return;
    if (dlss) rt.Claim(Api::Oculus);
    bool srgb = false;
    int vkfmt = 0;
    PixelFormat fmt = OvrFormat(c.desc.Format, &srgb, &vkfmt);
    for (const EyeUse& u : c.uses) {
        EyeInput in;
        in.key = 0x0C0000000ull + (uint64_t)(uintptr_t)chain * 4 + (uint64_t)u.eye;
        in.eye = u.eye;
        in.has_pose = true;
        in.orientation = Normalize(Quat{u.pose.x, u.pose.y, u.pose.z, u.pose.w});
        in.fov = OvrTan(u.fov, c.gfx != Gfx::OpenGL && (u.flags & kOriginBottomLeft));
        // Eye-tracked fovea from the agent's shared feed (LibOVR has no gaze for
        // PC games). The head is taken midway between the two eye orientations,
        // so canted displays still get each eye's own projection.
        if (st.center == CenterMode::EyeTracking && u.eye >= 0 && u.eye <= 1) {
            static Quat eye_q[2];
            static bool eye_seen[2];
            eye_q[u.eye] = in.orientation;
            eye_seen[u.eye] = true;
            Quat head = in.orientation;
            if (eye_seen[0] && eye_seen[1]) {
                Quat a = eye_q[0], b = eye_q[1];
                if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0) b = Quat{-b.x, -b.y, -b.z, -b.w};
                head = Normalize(Quat{a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w});
            }
            Vec3 dir;
            float gu, gv;
            if (SharedGaze(st.gaze_hold_ms, dir) && GazeToEyeUV(dir, Normalize(Mul(Conj(head), in.orientation)), in.fov, gu, gv)) {
                in.has_gaze = true;
                in.gaze_u = gu;
                in.gaze_v = gv;
                VrsSetGaze(u.eye, true, gu, gv);
                NVR_LOG_ONCE("libovr: eye-tracked fovea from the shared gaze feed");
            }
        }
        if (u.eye >= 0 && u.eye <= 1) { g_ofg.game_buf[u.eye] = buf; g_ofg.game_vp[u.eye] = u.vp; g_ofg.game_flags[u.eye] = u.flags; }
        Viewport vp{(uint32_t)std::max(0, u.vp.x), (uint32_t)std::max(0, u.vp.y), (uint32_t)std::max(0, u.vp.w),
                    (uint32_t)std::max(0, u.vp.h)};
        for (int pass = 0; pass < 3; ++pass) {
        if (pass == 0 && !dlss) continue;
        if (pass == 1) { // frame generation: the finished eye into the history
            if (!fg || u.eye < 0 || u.eye > 1) continue;
            if (g_ofg.aer && g_ofg.aer_stale_last >= 0 && u.eye == 1 - g_ofg.aer_stale_last) continue; // the stale eye's copy
            in.key = 0x0F6C000000ull + (uint64_t)u.eye;
            in.full = true; // (the gaze goes along: where the sharp area of the made frames is)
            in.fg_op = 1;
            in.fg_view = (uint32_t)u.eye;
            in.fg_frame = g_ofg.frame;
        }
        if (pass == 2) { // edge fill: the finished eye into the fill's own history (the newest frame)
            if (!fill || u.eye < 0 || u.eye > 1) continue;
            // (4.6.3) every frame - the whole image every 3rd, the rim only in between (see the OpenXR layer)
            static int64_t whole[2] = {-1, -1};
            if (g_ofg.fill_cap[u.eye] < 0 || whole[u.eye] < 0 || (int64_t)g_ofg.frame - whole[u.eye] >= FillWholeEvery(st.fill_mode) ||
                (int64_t)g_ofg.frame < whole[u.eye])
                { whole[u.eye] = (int64_t)g_ofg.frame; in.fill = 0; }
            else in.fill = 32;
            in.key = 0x0F6C000020ull + (uint64_t)u.eye;
            in.full = true;
            in.has_gaze = false;
            in.fg_op = 1;
            in.fg_view = 8u + (uint32_t)u.eye;
            in.fg_frame = g_ofg.frame;
        }
        bool ok = false;
        switch (c.gfx) {
        case Gfx::OpenGL: {
            // GL rows count from the bottom; the layer says which way the app drew
            Viewport r = vp;
            if (!(u.flags & kOriginBottomLeft)) r.y = (uint32_t)std::max(0, c.desc.Height - u.vp.y - u.vp.h);
            in.encoded = srgb || (fmt != PixelFormat::RGBA16F && fmt != PixelFormat::RG11B10F);
            ok = ProcessEyeGL((uint32_t)buf, c.desc.ArraySize > 1 ? 0x8C1A : 0x0DE1, c.desc.ArraySize > 1 ? (uint32_t)u.eye : 0u, 0, 0.f, 1.f, &r, in);
            break;
        }
        case Gfx::D3D11:
            in.format = fmt; // the chain may be typeless: the swap chain format says what it holds
            in.encoded = srgb || (fmt != PixelFormat::RGBA16F && fmt != PixelFormat::RG11B10F);
            ok = ProcessEyeD3D11(c.d3d11, (ID3D11Texture2D*)(uintptr_t)buf, 0, vp, in);
            break;
        case Gfx::D3D12:
            in.format = fmt;
            in.encoded = srgb || (fmt != PixelFormat::RGBA16F && fmt != PixelFormat::RG11B10F);
            ok = ProcessEyeD3D12(c.d3d12, (ID3D12Resource*)(uintptr_t)buf, 0, vp, (D3D12_RESOURCE_STATES)st.d3d12_state_oculus, in);
            break;
        case Gfx::Vulkan: {
            if (!vkfmt) break;
            VkEye e;
            if (!OvrVkEye(c, e)) break;
            e.image = (VkImage)buf;
            e.format = vkfmt;
            e.layout = (VkImageLayout)st.vk_layout_oculus;
            in.format = fmt;
            in.encoded = srgb || (fmt != PixelFormat::RGBA16F && fmt != PixelFormat::RG11B10F);
            ok = ProcessEyeVulkan(e, vp, in);
            break;
        }
        default: break;
        }
        // (only a capture that worked counts: made frames come from real history)
        if (pass == 1 && (ok || OvrFgTestPresenter())) g_ofg.captured[u.eye] = true;
        if (pass == 2 && (ok || OvrFgTestPresenter())) g_ofg.fill_cap[u.eye] = g_ofg.frame;
        }
    }
}

// Who called: the game, or the runtime itself (SteamVR's client library and the Oculus runtime call their own
// entry points too). Read once, in the detour the caller entered - there "the return address" is the caller's
// whatever the compiler inlines. (Until 4.6.5 the functions below asked for it themselves: right only while
// the compiler inlined them into their detour, which it stopped doing for one of them as it grew.)
static thread_local bool t_game_call = true;
struct GameCallScope {
    bool prev;
    explicit GameCallScope(bool g) : prev(t_game_call) { t_game_call = g; }
    ~GameCallScope() { t_game_call = prev; }
};
#define NVR_ENTER() GameCallScope nvr_scope_(!hook::FromRuntimeModule(__builtin_return_address(0)))
#define NVR_GAME_CALL() (t_game_call)

static Result HookCommitImpl(Session s, Chain chain) {
    if (NVR_GAME_CALL()) ProcessChain(s, chain);
    return r_commit(s, chain);
}
Result HookCommit(Session s, Chain chain) {
    NVR_ENTER();
    try {
        return HookCommitImpl(s, chain);
    } catch (const std::exception& e) {
        hook::GuardFailed("ovr_CommitTextureSwapChain", e.what());
    } catch (...) {
        hook::GuardFailed("ovr_CommitTextureSwapChain", "unknown error");
    }
    return r_commit(s, chain);
}

template <class H>
void ParseLayer(const void* layer) {
    auto* L = reinterpret_cast<const EyeFov<H>*>(layer);
    for (int eye = 0; eye < 2; ++eye) {
        Chain chain = L->ColorTexture[eye] ? L->ColorTexture[eye] : L->ColorTexture[0];
        auto it = g_chains.find(chain);
        if (it == g_chains.end()) continue;
        it->second.uses.push_back(EyeUse{eye, L->Viewport[eye], L->Fov[eye], L->RenderPose[eye].Orientation, L->Header.Flags});
        if (eye == 0) {
            const bool flip = (L->Header.Flags & kOriginBottomLeft) != 0;
            if (flip != g_ovr_flip.exchange(flip) && flip && it->second.gfx != Gfx::OpenGL)
                Log("libovr: the game's eye images start at the bottom (layer flag) - read the right way round");
        }
        if (Runtime::Get().Current().vrs) { // game render foveation: the eye render targets, the game's device
            const FovPort& f = L->Fov[eye];
            VrsSetEye(eye, (uint32_t)L->Viewport[eye].w, (uint32_t)L->Viewport[eye].h, FovTan{-f.LeftTan, f.RightTan, f.UpTan, -f.DownTan});
            if (it->second.gfx == Gfx::D3D11) VrsAttachD3D11(it->second.d3d11);
            else if (it->second.gfx == Gfx::D3D12 && it->second.d3d12) {
                ID3D12Device* d = nullptr;
                if (SUCCEEDED(it->second.d3d12->GetDevice(IID_PPV_ARGS(&d))) && d) { VrsAttachD3D12(d); d->Release(); }
            }
        }
    }
}

// EyeMatrix layers carry a projection matrix instead of FOV tangents.
template <class H>
void ParseMatrixLayer(const void* layer) {
    auto* L = reinterpret_cast<const EyeMatrix<H>*>(layer);
    for (int eye = 0; eye < 2; ++eye) {
        Chain chain = L->ColorTexture[eye] ? L->ColorTexture[eye] : L->ColorTexture[0];
        auto it = g_chains.find(chain);
        if (it == g_chains.end()) continue;
        const auto& M = L->Matrix[eye].M;
        FovPort f{1, 1, 1, 1};
        if (std::fabs(M[0][0]) > 1e-4f && std::fabs(M[1][1]) > 1e-4f) {
            f.LeftTan = (1.f - M[0][2]) / M[0][0];
            f.RightTan = (1.f + M[0][2]) / M[0][0];
            f.UpTan = (1.f + M[1][2]) / M[1][1];
            f.DownTan = (1.f - M[1][2]) / M[1][1];
        }
        it->second.uses.push_back(EyeUse{eye, L->Viewport[eye], f, L->RenderPose[eye].Orientation, L->Header.Flags});
    }
}

// SDK >= 1.25 headers have 128 reserved bytes. Decide per layer by checking
// which layout points at a swap chain we know (both offsets lie inside either
// struct, so the probe never reads past the layer).
bool ModernHeader(const void* layer) {
    Chain modern = reinterpret_cast<const EyeFov<Header>*>(layer)->ColorTexture[0];
    Chain legacy = reinterpret_cast<const EyeFov<LegacyHeader>*>(layer)->ColorTexture[0];
    if (g_chains.count(modern)) return true;
    if (g_chains.count(legacy)) return false;
    return g_minor >= 25;
}

void OnFrame(const void* const* layers, unsigned count) {
    {
        std::lock_guard<std::mutex> l(g_mutex);
        static int described = 0; // first frames' layer types, for troubleshooting
        if (described < 3) {
            ++described;
            char list[160] = {};
            size_t len = 0;
            for (unsigned i = 0; i < count && i < 10 && len + 8 < sizeof list; ++i)
                len += snprintf(list + len, sizeof list - len, "%s%d", i ? "," : "",
                                layers && layers[i] ? *reinterpret_cast<const int*>(layers[i]) : 0);
            Log("libovr: frame with %u layer(s), types [%s] (1 EyeFov, 2 EyeFovDepth, 3 Quad, 5 EyeMatrix, 7 Multires)", count, list);
        }
        bool found = false;
        for (unsigned i = 0; i < count && !found; ++i) {
            const void* layer = layers ? layers[i] : nullptr;
            if (!layer) continue;
            int type = *reinterpret_cast<const int*>(layer);
            if (type != LayerEyeFov && type != LayerEyeFovDepth && type != LayerEyeFovMultires && type != LayerEyeMatrix)
                continue;
            for (auto& [k, c] : g_chains) c.uses.clear();
            const bool modern = ModernHeader(layer);
            static int logged = -1;
            if (logged != (int)modern) {
                logged = modern;
                Log("libovr: eye layers use the %s header (type %d)", modern ? "SDK 1.25+" : "legacy pre-1.25", type);
            }
            if (type == LayerEyeMatrix) {
                if (modern) ParseMatrixLayer<Header>(layer);
                else ParseMatrixLayer<LegacyHeader>(layer);
            } else if (modern) ParseLayer<Header>(layer);
            else ParseLayer<LegacyHeader>(layer);
            found = true; // the first eye-FOV layer is the scene
        }
    }
    if (OpenXrApp()) return;
    Runtime& rt = Runtime::Get();
    rt.Tick();
    rt.FrameDone(Api::Oculus, LastGfxApi(), "Oculus", false);
}

Quatf SlerpOvr(Quatf a, Quatf b, float t) {
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0) { b = Quatf{-b.x, -b.y, -b.z, -b.w}; d = -d; }
    Quat r;
    if (d > 0.9995f) r = Normalize(Quat{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t});
    else {
        const float th = std::acos(std::min(1.f, d)), sn = std::sin(th);
        const float wa = std::sin((1 - t) * th) / sn, wb = std::sin(t * th) / sn;
        r = Normalize(Quat{a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb});
    }
    return Quatf{r.x, r.y, r.z, r.w};
}

int OvrMultiplier() {
    const Settings& st = Runtime::Get().Current();
    FgPacer& p = g_ofg.pacer;
    p.cap = FgCapFor(st);
    if (p.last_base != FgPacer::Base(FgModeFor(st)) || p.last_cap != p.cap || (FgModeFor(st) != 3 && !st.fg_fill))
        p.Update(FgModeFor(st), st.fg_fill, 0, 0, g_ofg.period_ms, "libovr");
    return std::clamp(p.m, 1, FgPacer::kMax);
}

// Our swap chain for eye e's generated frames (game's chain format, eye size)
bool OvrFgEnsure(Session s, ChainInfo& game, int e, int w, int h, bool fill = false, OvrFgEye* target = nullptr) {
    OvrFgEye& o = target ? *target : fill ? g_ofg.fill_out[e] : g_ofg.out[e];
    if (o.chain && o.w == w && o.h == h && o.fmt == game.desc.Format && g_ofg.session == s) return true;
    // (only within its own session: a chain of an older session went with it - the game called ovr_Destroy /
    // ovr_Initialize again. Destroying it through the old session read freed memory in Pimax's LibPVRRT: GTA V
    // stopped. ovr_Destroy destroys ours while its session still exists.)
    // (4.7.2: a few frames later, not now - the frame shown last may still name it; a live size change destroyed it
    // under the compositor before)
    if (o.chain && r_destroy_chain && g_ofg.session == s) g_ovr_dead.push_back(OvrDeadChain{o.chain, s, 6});
    if (g_ofg.session != s) {
        for (OvrFgEye* x : OvrFgChains()) *x = OvrFgEye{};
        g_ofg.ahead.ok = false;
        g_ofg.ahead.frame = -1;
        g_ofg.ahead_off = false;
        g_ofg.fill_cap[0] = g_ofg.fill_cap[1] = -1;
    }
    o = OvrFgEye{};
    g_ofg.session = s;
    ChainDesc d = game.desc;
    d.ArraySize = 1; d.Width = w; d.Height = h; d.MipLevels = 1; d.SampleCount = 1; d.StaticImage = 0;
    d.BindFlags |= 0x0001; // ovrTextureBind_DX_RenderTarget
    bool made = false;
    if (game.gfx == Gfx::OpenGL) {
        d.BindFlags = 0; // (DX bind flags mean nothing to a GL chain)
        made = r_create_gl && OvrOk(r_create_gl(s, &d, &o.chain)) && o.chain; // (the game's GL context is current here)
    } else if (game.gfx == Gfx::Vulkan) {
        d.BindFlags = 0;
        made = r_create_vk && game.vk && OvrOk(r_create_vk(s, game.vk, &d, &o.chain)) && o.chain;
    } else {
        IUnknown* dev = game.gfx == Gfx::D3D12 ? (IUnknown*)game.d3d12 : (IUnknown*)game.d3d11;
        made = r_create_dx && dev && OvrOk(r_create_dx(s, dev, &d, &o.chain)) && o.chain;
    }
    if (!made) {
        NVR_LOG_ONCE("libovr: the runtime refused a swap chain of our own (frame generation / edge fill)");
        o.chain = nullptr;
        return false;
    }
    o.w = w; o.h = h; o.fmt = d.Format;
    Log("libovr: %s swap chain for eye %d: %dx%d", fill ? "edge fill" : "frame generation", e, w, h);
    return true;
}

// Writes eye e's frame at t into our chain and commits it.
thread_local const FovPort* t_fill_cap_fov = nullptr; // (set around an edge fill OvrFgMake, see FilledRealT)
// (4.6.3) Eye e's image as the game last committed it, straight into the next image of a chain of ours (Direct3D
// 11: one copy on the game's own device - no pass through the engine and its shared images) and committed.
// False when it cannot be done that way (another graphics API, sizes that differ): the engine makes the copy.
bool OvrCopyGameEye(Session s, ChainInfo& game, int e, OvrFgEye& o) {
    if (game.gfx != Gfx::D3D11 || !game.d3d11 || !g_ofg.game_buf[e] || !o.chain || !r_current || !r_buffer_dx) return false;
    const Recti vp = g_ofg.game_vp[e];
    if (vp.w != o.w || vp.h != o.h || vp.x < 0 || vp.y < 0) return false;
    auto* src = (ID3D11Texture2D*)(uintptr_t)g_ofg.game_buf[e];
    D3D11_TEXTURE2D_DESC sd{}, dd{};
    src->GetDesc(&sd);
    int y = vp.y;
    if (g_ofg.game_flags[e] & kOriginBottomLeft) y = (int)sd.Height - vp.y - vp.h; // (rows counted from the bottom)
    if (y < 0 || vp.x + vp.w > (int)sd.Width || y + vp.h > (int)sd.Height || sd.SampleDesc.Count != 1) return false;
    int index = -1;
    if (!OvrOk(r_current(s, o.chain, &index)) || index < 0) return false;
    void* p = nullptr;
    r_buffer_dx(s, o.chain, index, __uuidof(ID3D11Texture2D), &p);
    if (!p) return false;
    auto* dst = (ID3D11Texture2D*)p;
    dst->GetDesc(&dd);
    bool ok = dd.Format == sd.Format && (int)dd.Width >= vp.w && (int)dd.Height >= vp.h && dd.SampleDesc.Count == 1;
    if (ok) {
        ID3D11DeviceContext* ctx = nullptr;
        game.d3d11->GetImmediateContext(&ctx);
        ok = ctx != nullptr;
        if (ctx) {
            const D3D11_BOX box{(UINT)vp.x, (UINT)y, 0, (UINT)(vp.x + vp.w), (UINT)(y + vp.h), 1};
            ctx->CopySubresourceRegion(dst, 0, 0, 0, 0, src, 0, &box);
            ctx->Release();
        }
    }
    dst->Release();
    if (ok) r_commit(s, o.chain);
    return ok;
}
// (target: another chain of ours; copy_frame >= 0: that captured game frame itself, as it is)
bool OvrFgMake(Session s, ChainInfo& game, int e, float t, const Posef& pose, const FovPort& fov, int fill = 0, OvrFgEye* target = nullptr,
               int64_t copy_frame = -1) {
    OvrFgEye& o = target ? *target : fill ? g_ofg.fill_out[e] : g_ofg.out[e];
    int index = -1;
    if (!r_current || !OvrOk(r_current(s, o.chain, &index)) || index < 0) return false;
    if ((size_t)index >= o.bufs.size()) o.bufs.resize(index + 1, 0);
    if (!o.bufs[index]) {
        if (game.gfx == Gfx::OpenGL) {
            unsigned int name = 0;
            if (!r_buffer_gl || !OvrOk(r_buffer_gl(s, o.chain, index, &name)) || !name) return false;
            o.bufs[index] = name;
        } else if (game.gfx == Gfx::Vulkan) {
            VkImage img = VK_NULL_HANDLE;
            if (!r_buffer_vk || !OvrOk(r_buffer_vk(s, o.chain, index, &img)) || !img) return false;
            o.bufs[index] = (uint64_t)img;
        } else {
            void* p = nullptr;
            if (game.gfx == Gfx::D3D12) r_buffer_dx(s, o.chain, index, __uuidof(ID3D12Resource), &p);
            else r_buffer_dx(s, o.chain, index, __uuidof(ID3D11Texture2D), &p);
            if (!p) return false;
            o.bufs[index] = (uint64_t)(uintptr_t)p;
            ((IUnknown*)p)->Release();
        }
    }
    bool srgb = false;
    int vkfmt = 0;
    const PixelFormat fmt = OvrFormat(game.desc.Format, &srgb, &vkfmt);
    EyeInput in;
    in.key = 0x0F6C000010ull + (uint64_t)e;
    in.eye = e;
    in.full = true;
    in.format = fmt;
    in.encoded = srgb || (fmt != PixelFormat::RGBA16F && fmt != PixelFormat::RG11B10F);
    in.has_pose = true;
    in.orientation = Normalize(Quat{pose.Orientation.x, pose.Orientation.y, pose.Orientation.z, pose.Orientation.w});
    in.fov = OvrTan(fov, game.gfx != Gfx::OpenGL && g_ovr_flip.load());
    in.fg_op = 2;
    in.fg_view = (uint32_t)e;
    in.fg_t = t;
    if (fill) { in.key = 0x0F6C000030ull + (uint64_t)e; in.fg_view = 8u + (uint32_t)e; in.fill = (uint32_t)fill; }
    if (copy_frame >= 0) { in.fill = 8; in.fg_frame = (uint32_t)copy_frame; }
    if (fill && t_fill_cap_fov) { // the newest captured frame's own field of view: its camera goes with this request
        const FovTan ct = OvrTan(*t_fill_cap_fov, game.gfx != Gfx::OpenGL && g_ovr_flip.load());
        in.has_center = kFillCam;
        in.gaze_u = ct.left; in.gaze_v = ct.right; in.center_u = ct.up; in.center_v = ct.down;
    }
    const Viewport vp{0, 0, (uint32_t)o.w, (uint32_t)o.h};
    const Settings& st = Runtime::Get().Current();
    bool ok = false;
    switch (game.gfx) {
    case Gfx::D3D12:
        ok = ProcessEyeD3D12(game.d3d12, (ID3D12Resource*)(uintptr_t)o.bufs[index], 0, vp, (D3D12_RESOURCE_STATES)st.d3d12_state_oculus, in);
        break;
    case Gfx::D3D11: ok = ProcessEyeD3D11(game.d3d11, (ID3D11Texture2D*)(uintptr_t)o.bufs[index], 0, vp, in); break;
    case Gfx::OpenGL: ok = ProcessEyeGL((uint32_t)o.bufs[index], 0x0DE1, 0, 0, 0.f, 1.f, &vp, in); break;
    case Gfx::Vulkan: {
        if (!vkfmt) break;
        VkEye ve;
        {
            std::lock_guard<std::mutex> l(g_mutex);
            if (!OvrVkEye(game, ve)) break;
        }
        ve.image = (VkImage)o.bufs[index];
        ve.format = vkfmt;
        ve.layout = (VkImageLayout)st.vk_layout_oculus;
        ok = ProcessEyeVulkan(ve, vp, in);
        break;
    }
    default: break;
    }
    r_commit(s, o.chain);
    return ok;
}

// (4.6.0) The headset's frame period from the time between our submits: the shortest seen, drifting up slowly.
// An average (before) took in every frame our own work or the engine host made late - 20-28 ms on a 72 Hz Pimax
// (13.9 ms) - and the multiplier chased a refresh rate the headset does not have.
double OvrPeriod(double cur, double d) {
    if (cur <= 0) return d;
    if (d < cur) return std::max(d, cur * 0.8); // (one odd short interval moves it 20 % at most)
    return cur + (d - cur) * 0.002;
}
template <class H>
Result OvrFgPresent(Session s, long long frame, const void* scale, const void* const* layers, unsigned n, int scene_i, bool end_frame,
                    EndFrameFn real) {
    auto* L = reinterpret_cast<const EyeFov<H>*>(layers[scene_i]);
    const int64_t entry = OvrQpc(); // the game's frame is done: its busy time ends here
    const int m = OvrMultiplier();
    ChainInfo game;
    bool known = false;
    {
        std::lock_guard<std::mutex> l(g_mutex);
        auto it = g_chains.find(L->ColorTexture[0]);
        if (it != g_chains.end()) { game = it->second; known = true; }
    }
    // alternate-eye rendering: one eye's render pose exactly last frame's while the other moved
    {
        OvrFg& f = g_ofg;
        int caps = (int)f.captured[0] + (int)f.captured[1];
        int dec = 2;
        if (f.aer_pose_ok) {
            const bool same0 = memcmp(&L->RenderPose[0], &f.aer_pose[0], sizeof(Posef)) == 0;
            const bool same1 = memcmp(&L->RenderPose[1], &f.aer_pose[1], sizeof(Posef)) == 0;
            if (same0 != same1) {
                const int stale = same0 ? 0 : 1;
                if (stale != f.aer_stale_last && f.aer_stale_last >= 0) caps = 1;
                f.aer_stale_last = stale;
            } else if (!same0) { f.aer_stale_last = -1; dec = 4; }
        }
        f.aer_pose[0] = L->RenderPose[0]; f.aer_pose[1] = L->RenderPose[1]; f.aer_pose_ok = true;
        if (caps == 1) f.aer_hits = std::min(f.aer_hits + 1, 24);
        else if (caps == 2) f.aer_hits = std::max(f.aer_hits - dec, 0);
        const bool aer = f.aer ? f.aer_hits > 0 : f.aer_hits >= 6;
        if (aer != f.aer) {
            f.aer = aer;
            Log(aer ? "libovr: the game renders one eye per frame (alternate-eye rendering) - frame generation makes each eye from its own "
                      "frames, both at the same moment"
                    : "libovr: both eyes are rendered every frame again");
        }
        // each eye's own history (what went into the generator this frame)
        const int64_t cf = (int64_t)f.frame - 1;
        for (int e = 0; e < 2; ++e) {
            if (!f.captured[e] || f.cap_frame[e][0] == cf) continue;
            f.cap_frame[e][1] = f.cap_frame[e][0];
            f.cap_pose[e][1] = f.cap_pose[e][0];
            f.cap_frame[e][0] = cf;
            f.cap_pose[e][0] = L->RenderPose[e];
        }
    }
    const int64_t nf = (int64_t)g_ofg.frame - 1; // this frame
    // (4.6.3) The frames captured at this frame's commits get the camera they are submitted with now. At the
    // commit only last frame's layer was known: every frame in the generator's history carried the pose of the
    // frame before it, and each made frame - made for its true camera - was drawn turned by one whole game
    // frame of head motion. Looking around, every second frame shown sat a few degrees off: the judder and the
    // faint second image in Cyberpunk. (The OpenXR layer and edge fill always did this.)
    if (EngineApi* eng = LastEngine())
        for (int e = 0; e < 2; ++e) {
            if (!g_ofg.captured[e]) continue;
            EyeInput pin;
            pin.fg_op = 3;
            pin.fg_view = (uint32_t)e;
            pin.fg_frame = (uint32_t)nf;
            pin.has_pose = true;
            const Posef& p = L->RenderPose[e];
            pin.orientation = Normalize(Quat{p.Orientation.x, p.Orientation.y, p.Orientation.z, p.Orientation.w});
            pin.fov = OvrTan(L->Fov[e], game.gfx != Gfx::OpenGL && (L->Header.Flags & kOriginBottomLeft));
            EyePlan dummy;
            eng->Plan(pin, dummy);
        }
    // AER mode (per game): every frame shown has both eyes at one moment
    const Settings& fst = Runtime::Get().Current();
    // (4.6.3) the eyes' order is looked for in every game (cheap): seen half a frame apart, AER mode comes on by
    // itself; the per-game setting turns it on where the mod's poses cannot tell (fg_aer.hpp AerChoose)
    double ofs[2] = {0, 0};
    AerChoice aer_c;
    {
        const float ql[4] = {L->RenderPose[0].Orientation.x, L->RenderPose[0].Orientation.y, L->RenderPose[0].Orientation.z, L->RenderPose[0].Orientation.w};
        const float qr[4] = {L->RenderPose[1].Orientation.x, L->RenderPose[1].Orientation.y, L->RenderPose[1].Orientation.z, L->RenderPose[1].Orientation.w};
        g_ofg.phase.Track(g_ofg.aer);
        g_ofg.phase.Update(ql, qr);
        aer_c = AerChoose(g_ofg.phase, g_ofg.aer, fst.fg_aer == 1, fst.fg_aer_swap != 0);
        if (aer_c.why != g_ofg.logged_older) {
            g_ofg.logged_older = aer_c.why;
            if (aer_c.why || fst.fg_aer == 1) Log("libovr: frame generation AER mode - %s", AerWhy(aer_c.why, fst.fg_aer == 1));
        }
        AerOffsets(aer_c.shift, g_ofg.aer, aer_c.older, ofs);
        static AerEvidence ev;
        char line[320];
        ev.Note((int)g_ofg.captured[0] + (int)g_ofg.captured[1]);
        if (ev.Line(g_ofg.phase, line, sizeof line)) Log("libovr: frame generation - %s", line);
    }
    const bool aer_mode = aer_c.mode;
    bool pairs = true;
    for (int e = 0; e < 2; ++e) {
        const int64_t last = g_ofg.cap_frame[e][0], prev = g_ofg.cap_frame[e][1];
        pairs = pairs && prev >= 0 && last > prev && last - prev <= 3 && nf - last <= 2;
    }
    const bool base = known && pairs && (g_ofg.captured[0] || g_ofg.captured[1]) && (m >= 2 || aer_mode);
    // (4.6.3) A frame ahead - how frames are shown with "Smooth" frame generation (not AER mode, not low latency):
    // what a game frame shows was made and finished on the GPU during the game frame before.
    // Before, the frame between the last two game frames was made from the game's newest frame at its very
    // submit - while the GPU was still drawing that frame. Both went to the runtime with their GPU work
    // outstanding, one headset frame apart; whenever the game's frame took the GPU longer than one headset
    // frame (every game that needs frame generation), both were ready at the same refresh: the runtime showed
    // the newest and the made frame never appeared, or late and out of order (a faint second image, no
    // smoother than without). Now each game frame N makes its in-between frames (N-1 .. N) and a copy of
    // itself into chains of their own and leaves them for the next game frame to show - finished by then -
    // while it shows what frame N-1 left: every refresh gets a new, finished image, in order. The cost: one
    // game frame more delay, and those chains (as OFXR-Bridge's buffered delivery pays; "Low latency" keeps
    // the direct way).
    static const bool no_ahead = GetEnvironmentVariableW(L"NVR_TEST_FG_NO_AHEAD", nullptr, 0) > 0;
    // (4.6.5: in AER mode too, from 2x - its two or more frames per game frame were made from the eye image the GPU
    // was still drawing and sent a headset frame apart, so the first was never finished in time: judder, and no
    // smoother than 1x. OFXR-Bridge 0.4.0's "AER 4X" delivers each frame finished the same way.)
    const bool ahead = base && m >= 2 && m <= 4 && fst.fg_latency != 1 && !no_ahead && !g_ofg.ahead_off;
    if (base && g_ofg.session == s) { // the other way's chains go
        if (ahead) { OvrFgRetire(g_ofg.out[0]); OvrFgRetire(g_ofg.out[1]); }
        else {
            for (int e = 0; e < 2; ++e) {
                OvrFgRetire(g_ofg.ahead.real[e]);
                for (int i = 0; i < 3; ++i) OvrFgRetire(g_ofg.ahead.made[i][e]);
            }
            g_ofg.ahead.ok = false;
        }
    }
    for (auto it = g_ovr_dead.begin(); it != g_ovr_dead.end();) {
        if (it->session != s) { it = g_ovr_dead.erase(it); continue; } // (went with its session)
        if (--it->frames > 0) { ++it; continue; }
        if (r_destroy_chain) r_destroy_chain(s, it->chain);
        it = g_ovr_dead.erase(it);
    }
    const bool can = base && (ahead || (OvrFgEnsure(s, game, 0, L->Viewport[0].w, L->Viewport[0].h) &&
                                        OvrFgEnsure(s, game, 1, L->Viewport[1].w, L->Viewport[1].h)));
    Result result = 0;
    bool aer_done = false;
    Result aer_rr = 0;
    if (can && aer_mode && !ahead) {
        if (!g_ofg.logged) { g_ofg.logged = true; Log("libovr: frame generation on (%dx, AER mode)", m); }
        double last[2], prev[2];
        for (int e = 0; e < 2; ++e) { last[e] = (double)g_ofg.cap_frame[e][0] + ofs[e]; prev[e] = (double)g_ofg.cap_frame[e][1] + ofs[e]; }
        const double Tend = AerEnd(last, fst.fg_latency == 1);
        bool made_all = true, begun = true; // (the game began this frame; each submit ends one, the next begins one)
        for (int i = 0; i < m; ++i) {
            const double T = Tend - (double)(m - 1 - i) / m;
            if (end_frame && !begun) {
                if (r_wait_begin) { r_wait_begin(s, frame); }
                if (r_begin) { r_begin(s, frame); }
                begun = true;
            }
            EyeFov<H> g = *L;
            for (int e = 0; e < 2; ++e) {
                const double span = last[e] - prev[e];
                const float t = (float)std::clamp((T - prev[e]) / span, 0.0, 1.0 + 1.0 / span);
                if (std::fabs(t - 1.f) < 1e-3f) continue; // this eye's newest frame: the game's own image
                const Posef& A = g_ofg.cap_pose[e][1];
                const Posef& B = g_ofg.cap_pose[e][0];
                Posef p;
                p.Orientation = SlerpOvr(A.Orientation, B.Orientation, t);
                for (int k = 0; k < 3; ++k) p.Position[k] = A.Position[k] + (B.Position[k] - A.Position[k]) * t;
                if (OvrFgMake(s, game, e, t, p, L->Fov[e]) || OvrFgTestPresenter()) {
                    g.Header.Type = LayerEyeFov;
                    g.ColorTexture[e] = g_ofg.out[e].chain;
                    g.Viewport[e] = Recti{0, 0, g_ofg.out[e].w, g_ofg.out[e].h};
                    g.RenderPose[e] = p;
                } else {
                    made_all = false;
                    NVR_LOG_ONCE("libovr: a made frame could not be made - that frame is left out (the runtime holds the last one)");
                }
            }
            // (4.6.1) an eye that could not be made (the engine host busy): the whole in-between frame is left out - the
            // game's newer image in its place flashed ahead and back ("a faint game frame flashing") and put the eyes
            // out of step; the game's own last frame always goes
            if (!made_all && i < m - 1) { made_all = true; continue; }
            std::vector<const void*> ls(layers, layers + n);
            ls[scene_i] = &g;
            t_ovr_gen = i < m - 1;
            const Result r = real(s, frame, scale, ls.data(), n);
            begun = false;
            t_ovr_gen = false;
            if (i == m - 1) aer_rr = r;
            if (!OvrOk(r)) {
                g_ofg.refused = true;
                Log("libovr: the runtime rejected a generated frame (%d) - tried again in a moment", (int)r);
                break;
            }
            const int64_t q = OvrQpc();
            if (g_ofg.last_call && i < m - 1) {
                const double d = OvrMs(q - g_ofg.last_call);
                if (d > 4 && d < 40) g_ofg.period_ms = OvrPeriod(g_ofg.period_ms, d);
            }
            if (i < m - 1) g_ofg.last_call = q;
            if (i == m - 1) aer_done = true;
        }
    } else if (can && ahead) {
        if (!g_ofg.ahead_logged) {
            g_ofg.ahead_logged = g_ofg.logged = true;
            Log("libovr: frame generation on (%dx%s) - frames are made one game frame ahead and shown finished, in order", m, aer_mode ? ", AER mode" : "");
        }
        // (AER mode: where each eye's own frames lie, and the moment of the cycle's last frame - as the direct way)
        double a_last[2], a_prev[2];
        for (int e = 0; e < 2; ++e) { a_last[e] = (double)g_ofg.cap_frame[e][0] + ofs[e]; a_prev[e] = (double)g_ofg.cap_frame[e][1] + ofs[e]; }
        const double a_end = AerEnd(a_last, false);
        auto eye_t = [&](int e, double T) {
            const double span = a_last[e] - a_prev[e];
            return (float)std::clamp((T - a_prev[e]) / span, 0.0, 1.0 + 1.0 / span);
        };
        // (One chain per eye and place in the cycle: each is shown first - the image the last game frame committed -
        // and written after, into its next image, as a game does with its own chain.)
        OvrFgAhead& W = g_ofg.ahead;
        OvrFgAhead& R = g_ofg.ahead;
        // 1. show what the last game frame left: its in-between frames, then itself
        if (R.ok && R.frame == nf - 1 && R.n == m - 1 && R.aer == aer_mode) {
            bool begun = true; // (the game began this frame; each submit ends one, the next begins one)
            for (int i = 0; i < m; ++i) {
                if (end_frame && !begun) {
                    if (r_wait_begin) { r_wait_begin(s, frame); }
                    if (r_begin) { r_begin(s, frame); }
                    begun = true;
                }
                EyeFov<H> g = *L;
                g.Header.Type = LayerEyeFov;
                for (int e = 0; e < 2; ++e) {
                    const OvrFgEye& o = i < m - 1 ? R.made[i][e] : R.real[e];
                    g.ColorTexture[e] = o.chain;
                    g.Viewport[e] = Recti{0, 0, o.w, o.h};
                    g.RenderPose[e] = i < m - 1 ? R.made_pose[i][e] : R.real_pose[e];
                    g.Fov[e] = R.fov[e];
                }
                std::vector<const void*> ls(layers, layers + n);
                ls[scene_i] = &g;
                t_ovr_gen = i < m - 1;
                const Result r = real(s, frame, scale, ls.data(), n);
                begun = false;
                t_ovr_gen = false;
                if (i == m - 1) { aer_rr = r; aer_done = true; }
                if (!OvrOk(r)) { // never risk the game's frames: the game's own frame follows
                    g_ofg.refused = true;
                    aer_done = false;
                    Log("libovr: the runtime rejected a frame made ahead (%d) - tried again in a moment", (int)r);
                    break;
                }
                const int64_t q = OvrQpc();
                if (g_ofg.last_call && i > 0) {
                    const double d = OvrMs(q - g_ofg.last_call);
                    if (d > 4 && d < 40) g_ofg.period_ms = OvrPeriod(g_ofg.period_ms, d);
                }
                g_ofg.last_call = q;
            }
        }
        // 2. what this game frame leaves for the next one
        W.ok = false;
        W.n = 0;
        W.frame = nf;
        bool ok = !g_ofg.refused;
        for (int e = 0; e < 2 && ok; ++e) {
            ok = OvrFgEnsure(s, game, e, L->Viewport[e].w, L->Viewport[e].h, false, &W.real[e]);
            for (int i = 0; i < m - 1 && ok; ++i) ok = OvrFgEnsure(s, game, e, L->Viewport[e].w, L->Viewport[e].h, false, &W.made[i][e]);
        }
        if (!ok && !g_ofg.refused) { // no chains for it from this runtime: the direct way from the next frame on
            g_ofg.ahead_off = true;
            Log("libovr: the runtime gave no further swap chains - frames are made the direct way (not a frame ahead)");
        }
        for (int i = 1; i < m && ok; ++i) {
            const float T = (float)(nf - 1) + (float)i / m; // the moment of this made frame, in frames
            for (int e = 0; e < 2 && ok; ++e) {
                const float last = (float)g_ofg.cap_frame[e][0], prev = (float)g_ofg.cap_frame[e][1], span = last - prev;
                // per eye, between its own two (AER mode: both eyes at one moment of the cycle)
                const float t = aer_mode ? eye_t(e, a_end - (double)(m - i) / m) : std::clamp((T - prev) / span, 0.f, 1.f + 1.f / span);
                const Posef& A = g_ofg.cap_pose[e][1];
                const Posef& B = g_ofg.cap_pose[e][0];
                Posef p;
                p.Orientation = SlerpOvr(A.Orientation, B.Orientation, t);
                for (int k = 0; k < 3; ++k) p.Position[k] = A.Position[k] + (B.Position[k] - A.Position[k]) * t;
                ok = OvrFgMake(s, game, e, t, p, L->Fov[e], 0, &W.made[i - 1][e]) || OvrFgTestPresenter();
                W.made_pose[i - 1][e] = p;
            }
        }
        for (int e = 0; e < 2 && ok; ++e) {
            // (AER mode: the cycle's last frame - the eye whose newest image is of that very moment as it is, the
            // other eye made for it)
            const float tl = aer_mode ? eye_t(e, a_end) : 1.f;
            if (aer_mode && std::fabs(tl - 1.f) >= 1e-3f) {
                const Posef& A = g_ofg.cap_pose[e][1];
                const Posef& B = g_ofg.cap_pose[e][0];
                Posef p;
                p.Orientation = SlerpOvr(A.Orientation, B.Orientation, tl);
                for (int k = 0; k < 3; ++k) p.Position[k] = A.Position[k] + (B.Position[k] - A.Position[k]) * tl;
                ok = OvrFgMake(s, game, e, tl, p, L->Fov[e], 0, &W.real[e]) || OvrFgTestPresenter();
                W.real_pose[e] = p;
                W.fov[e] = L->Fov[e];
                continue;
            }
            // (an eye not captured this frame - an alternate-eye game not seen as one yet: its newest frame)
            // (Direct3D 11: copied on the game's device from its committed image; else through the engine, pixel for pixel)
            ok = OvrCopyGameEye(s, game, e, W.real[e]) ||
                 OvrFgMake(s, game, e, 1.f, L->RenderPose[e], L->Fov[e], 0, &W.real[e], g_ofg.cap_frame[e][0]) || OvrFgTestPresenter();
            W.real_pose[e] = L->RenderPose[e];
            W.fov[e] = L->Fov[e];
        }
        if (ok) { W.ok = true; W.n = m - 1; W.aer = aer_mode; }
        else if (!g_ofg.ahead_off) NVR_LOG_ONCE("libovr: a frame could not be made ahead (the engine busy) - the game's own frames are shown until it can");
        // 3. edge fill for the frames shown next time: made now from this game frame (shown, they find it finished)
        if (aer_done && !g_ofg.refused && t_fill_real && OvrFillOn() && !OpenXrApp()) {
            t_fill_dry = true;
            FilledReal(s, frame, scale, layers, n);
            t_fill_dry = false;
        }
    } else if (can) {
        if (!g_ofg.logged) { g_ofg.logged = true; Log("libovr: frame generation on (%dx)", m); }
        bool made_all = true, begun = true; // (the game began this frame; each submit ends one, the next begins one)
        for (int i = 1; i < m; ++i) {
            const float T = (float)(nf - 1) + (float)i / m; // the moment of this made frame, in frames
            if (end_frame && !begun) {
                if (r_wait_begin) { r_wait_begin(s, frame); }
                if (r_begin) { r_begin(s, frame); }
                begun = true;
            }
            EyeFov<H> g = *L;
            g.Header.Type = LayerEyeFov;
            for (int e = 0; e < 2; ++e) {
                const float last = (float)g_ofg.cap_frame[e][0], prev = (float)g_ofg.cap_frame[e][1], span = last - prev;
                const float t = std::clamp((T - prev) / span, 0.f, 1.f + 1.f / span); // per eye, between its own two
                const Posef& A = g_ofg.cap_pose[e][1];
                const Posef& B = g_ofg.cap_pose[e][0];
                Posef p;
                p.Orientation = SlerpOvr(A.Orientation, B.Orientation, t);
                for (int k = 0; k < 3; ++k) p.Position[k] = A.Position[k] + (B.Position[k] - A.Position[k]) * t;
                if (OvrFgMake(s, game, e, t, p, L->Fov[e]) || OvrFgTestPresenter()) {
                    g.ColorTexture[e] = g_ofg.out[e].chain;
                    g.Viewport[e] = Recti{0, 0, g_ofg.out[e].w, g_ofg.out[e].h};
                    g.RenderPose[e] = p;
                } else {
                    // not made (the engine host busy): this in-between frame is left out (see the AER path)
                    made_all = false;
                    NVR_LOG_ONCE("libovr: a made frame could not be made - that frame is left out (the runtime holds the last one)");
                }
            }
            if (!made_all) { made_all = true; continue; } // (the begun frame goes to the next submit)
            std::vector<const void*> ls(layers, layers + n);
            ls[scene_i] = &g;
            t_ovr_gen = true;
            result = real(s, frame, scale, ls.data(), n);
            begun = false;
            t_ovr_gen = false;
            if (!OvrOk(result)) {
                g_ofg.refused = true;
                Log("libovr: the runtime rejected a generated frame (%d) - tried again in a moment", (int)result);
                break;
            }
            const int64_t q = OvrQpc();
            if (g_ofg.last_call) {
                const double d = OvrMs(q - g_ofg.last_call);
                if (d > 4 && d < 40) g_ofg.period_ms = OvrPeriod(g_ofg.period_ms, d);
            }
            g_ofg.last_call = q;
        }
        if (end_frame && !g_ofg.refused && !begun) {
            if (r_wait_begin) { r_wait_begin(s, frame); }
            if (r_begin) { r_begin(s, frame); }
        }
    }
    const Result rr = aer_done ? aer_rr : real(s, frame, scale, layers, n);
    {
        const int64_t q = OvrQpc();
        if (can && g_ofg.last_call) {
            const double d = OvrMs(q - g_ofg.last_call);
            if (d > 4 && d < 40) g_ofg.period_ms = OvrPeriod(g_ofg.period_ms, d);
        }
        static int64_t last_real = 0, last_return = 0;
        if (last_real && last_return) {
            const Settings& st = Runtime::Get().Current();
            g_ofg.pacer.cap = FgCapFor(st);
            g_ofg.pacer.Update(FgModeFor(st), st.fg_fill, OvrMs(entry - last_return), OvrMs(q - last_real), g_ofg.period_ms, "libovr");
        }
        last_real = q;
        last_return = OvrQpc();
        g_ofg.last_call = q;
    }
    for (int e = 0; e < 2; ++e) g_ofg.prev_pose[e] = L->RenderPose[e];
    g_ofg.have_prev = true;
    g_ofg.captured[0] = g_ofg.captured[1] = false;
    return can ? (OvrOk(rr) ? rr : result) : rr;
}

// The scene layer (first eye-FOV layer) for frame generation, or -1
int OvrScene(const void* const* layers, unsigned n, bool* modern) {
    for (unsigned i = 0; i < n; ++i) {
        const void* layer = layers ? layers[i] : nullptr;
        if (!layer) continue;
        const int type = *reinterpret_cast<const int*>(layer);
        if (type == LayerEyeFov || type == LayerEyeFovDepth) { *modern = ModernHeader(layer); return (int)i; }
        if (type == LayerEyeMatrix || type == LayerEyeFovMultires) {
            NVR_LOG_ONCE("libovr: frame generation needs an eye-FOV scene layer (this game uses type %d) - frames pass unchanged", type);
            return -1;
        }
    }
    return -1;
}

// Depth boost (a convergence shift): the runtime is told each eye's field
// of view shifted a little (left eye right, right eye left), so it shows the images shifted -
// the zero-parallax plane moves. Same direction as the OpenXR layer's. The eye-FOV layers are
// copied with the shifted Fov; everything else passes as it is.
thread_local EndFrameFn t_shift_real = nullptr;
float OvrDepthShift() {
    const Settings& st = Runtime::Get().Current();
    static const bool anticheat = !AntiCheatInProcess().empty();
    return (st.oculus && !anticheat && st.depth_boost) ? std::clamp(st.depth_shift, 0.f, 1.f) * 0.05f : 0.f; // 3D Strength
}
// Camera (VR panel): the game's centre moved - its poses shifted by the offset (ovr_GetTrackingState);
// the layers go back to the real poses here
bool OvrCam(float o[3]) {
    static const bool anticheat = !AntiCheatInProcess().empty();
    return !anticheat && !OpenXrApp() && Runtime::Get().CameraOffset(Api::Oculus, o);
}
Result ShiftedReal(Session s, long long frame, const void* scale, const void* const* layers, unsigned n) {
    const float a = OvrDepthShift();
    float cam[3];
    const bool cm = OvrCam(cam);
    if ((std::fabs(a) < 1e-6f && !cm) || !layers) return t_shift_real(s, frame, scale, layers, n);
    std::vector<const void*> ls(layers, layers + n);
    std::vector<std::vector<unsigned char>> keep;
    keep.reserve(n);
    for (unsigned i = 0; i < n; ++i) {
        const void* l = layers[i];
        if (!l) continue;
        const int type = *reinterpret_cast<const int*>(l);
        if (type == LayerQuad && cm) { // a world-fixed quad: back to the real place
            const bool modern = ModernHeader(l);
            const unsigned flags = reinterpret_cast<const unsigned*>(l)[1];
            if (flags & kLayerHeadLocked) continue;
            const size_t size = modern ? sizeof(Quad<Header>) : sizeof(Quad<LegacyHeader>);
            keep.emplace_back((const unsigned char*)l, (const unsigned char*)l + size);
            Posef& qp = modern ? reinterpret_cast<Quad<Header>*>(keep.back().data())->QuadPoseCenter
                               : reinterpret_cast<Quad<LegacyHeader>*>(keep.back().data())->QuadPoseCenter;
            for (int k = 0; k < 3; ++k) qp.Position[k] -= cam[k];
            ls[i] = keep.back().data();
            continue;
        }
        if (type != LayerEyeFov && type != LayerEyeFovDepth) continue;
        const bool modern = ModernHeader(l);
        const size_t base = modern ? sizeof(EyeFov<Header>) : sizeof(EyeFov<LegacyHeader>);
        const size_t size = base + (type == LayerEyeFovDepth ? 32 : 0); // + DepthTexture[2], ProjectionDesc
        keep.emplace_back((const unsigned char*)l, (const unsigned char*)l + size);
        FovPort* fov = modern ? reinterpret_cast<EyeFov<Header>*>(keep.back().data())->Fov
                              : reinterpret_cast<EyeFov<LegacyHeader>*>(keep.back().data())->Fov;
        fov[0].LeftTan -= a; fov[0].RightTan += a;   // left eye: the frustum told to the runtime moves right
        fov[1].LeftTan += a; fov[1].RightTan -= a;   // right eye: left
        if (cm && !(reinterpret_cast<const unsigned*>(l)[1] & kLayerHeadLocked)) {
            Posef* rp = modern ? reinterpret_cast<EyeFov<Header>*>(keep.back().data())->RenderPose
                               : reinterpret_cast<EyeFov<LegacyHeader>*>(keep.back().data())->RenderPose;
            for (int e = 0; e < 2; ++e) for (int k = 0; k < 3; ++k) rp[e].Position[k] -= cam[k];
        }
        ls[i] = keep.back().data();
    }
    return t_shift_real(s, frame, scale, ls.data(), n);
}

// Edge fill: a wider eye layer of our own under the scene, made from the game's newest frame
ChainInfo g_fill_game; // the game's eye chain (its graphics API / device), for generated frames too
bool g_fill_game_ok = false;
FovPort FillFovOvr(const FovPort& f, float deg) {
    const float m = deg * 3.14159265f / 180.f, lim = 72.f * 3.14159265f / 180.f; // (towards 90 degrees the image grows without bound)
    auto wid = [&](float t) { return std::tan(std::min(std::atan(t) + m, lim)); };
    return FovPort{wid(f.UpTan), wid(f.DownTan), wid(f.LeftTan), wid(f.RightTan)};
}
// (4.6.3) The game's eye layer without its outermost half percent (the fill's shader begins the fill at the same
// line, engine fg_shaders.hpp kInset): many games leave a dark or coloured line at their image's edge - it stayed
// visible between the picture and the fill ("lines where the fill meets the game"). Only the layer's numbers
// change (viewport and field of view together: every pixel stays where it was); the image is not touched.
// A copy of the whole layer (EyeFovDepth carries its depth chains and projection after the EyeFov part).
template <class H>
const void* OvrCropScene(const EyeFov<H>* L, std::vector<uint8_t>& store) {
    constexpr float kInset = 0.005f;
    const size_t size = sizeof(EyeFov<H>) + (L->Header.Type == LayerEyeFovDepth ? 2 * sizeof(Chain) + 16 : 0);
    store.resize(size + 16);
    memcpy(store.data(), L, size);
    auto* c = reinterpret_cast<EyeFov<H>*>(store.data());
    for (int e = 0; e < 2; ++e) {
        Recti& v = c->Viewport[e];
        FovPort& f = c->Fov[e];
        const int dx = (int)std::lround(v.w * kInset), dy = (int)std::lround(v.h * kInset);
        if (v.w < 64 || v.h < 64 || dx < 1 || dy < 1) return L;
        const float kx = (f.LeftTan + f.RightTan) * dx / v.w, ky = (f.UpTan + f.DownTan) * dy / v.h;
        v.x += dx; v.y += dy; v.w -= 2 * dx; v.h -= 2 * dy;
        f.LeftTan -= kx; f.RightTan -= kx; f.UpTan -= ky; f.DownTan -= ky;
    }
    return c;
}
template <class H>
Result FilledRealT(Session s, long long frame, const void* scale, const void* const* layers, unsigned n, int scene_i) {
    auto* L = reinterpret_cast<const EyeFov<H>*>(layers[scene_i]);
    std::vector<uint8_t> crop_store;
    if (L->Header.Flags & kLayerHeadLocked || n >= 15) return FillPass(s, frame, scale, layers, n);
    bool real_frame = false;
    {
        std::lock_guard<std::mutex> l(g_mutex);
        auto it = g_chains.find(L->ColorTexture[0]);
        if (it != g_chains.end()) { g_fill_game = it->second; g_fill_game_ok = true; real_frame = true; }
    }
    if (!g_fill_game_ok || g_ofg.fill_cap[0] < 0 || g_ofg.fill_cap[1] < 0) return FillPass(s, frame, scale, layers, n);
    const Settings& st = Runtime::Get().Current();
    EyeFov<H> fl = *L;
    fl.Header.Type = LayerEyeFov;
    // a generated frame: the fill made for the game's newest frame, as it is (world-locked by its
    // own render pose - no GPU work)
    static Posef last_pose[2];
    static FovPort last_fov[2];
    static bool have_last = false;
    // (between captures - every 3rd frame - the last fill as it is, with its own pose: the runtime turns it)
    // (4.6.1 fix: the captures of this frame were made at its commits, before ovr_SubmitFrame counted the frame -
    // they carry the number before. Compared with the new number, no frame ever counted as captured: the first
    // fill stayed on screen for the whole game - "edge fill not working at all")
    const int64_t this_frame = (int64_t)g_ofg.frame - 1;
    if (real_frame && have_last && g_ofg.fill_cap[0] != this_frame && g_ofg.fill_cap[1] != this_frame) real_frame = false;
    if (!real_frame) {
        if (!have_last || !g_ofg.fill_out[0].chain || !g_ofg.fill_out[1].chain) return FillPass(s, frame, scale, layers, n);
        for (int e = 0; e < 2; ++e) {
            fl.ColorTexture[e] = g_ofg.fill_out[e].chain;
            fl.Viewport[e] = Recti{0, 0, g_ofg.fill_out[e].w, g_ofg.fill_out[e].h};
            fl.Fov[e] = last_fov[e];
            fl.RenderPose[e] = last_pose[e];
        }
        std::vector<const void*> ls(layers, layers + n);
        ls[scene_i] = OvrCropScene(L, crop_store);
        ls.insert(ls.begin() + scene_i, &fl);
        return FillPass(s, frame, scale, ls.data(), n + 1);
    }
    for (int e = 0; e < 2; ++e) {
        // (4.6.3: the fill history's camera - the pose and field of view this frame is shown with - goes to the
        // engine with the request that makes the fill, not in one of its own)
        static FillAdapt adapt;
        if (e == 0) adapt.Note(Normalize(Quat{L->RenderPose[0].Orientation.x, L->RenderPose[0].Orientation.y, L->RenderPose[0].Orientation.z,
                                              L->RenderPose[0].Orientation.w}));
        const FovPort wide = FillFovOvr(L->Fov[e], adapt.Margin(st.fill_margin));
        const float sx = (wide.LeftTan + wide.RightTan) / std::max(1e-4f, L->Fov[e].LeftTan + L->Fov[e].RightTan);
        const float sy = (wide.UpTan + wide.DownTan) / std::max(1e-4f, L->Fov[e].UpTan + L->Fov[e].DownTan);
        uint32_t fw = 0, fh = 0;
        FillImageSize((float)L->Viewport[e].w, (float)L->Viewport[e].h, sx, sy, fw, fh);
        int w = (int)fw, h = (int)fh;
        {   // (a chain within 12 % of the size wanted is kept - a field of view moving by a pixel made new ones)
            const OvrFgEye& cur = g_ofg.fill_out[e];
            if (cur.chain && g_ofg.session == s && w <= cur.w * 1.7f && w >= cur.w * 0.88f && h <= cur.h * 1.7f && h >= cur.h * 0.88f) {
                w = cur.w;
                h = cur.h;
            }
        }
        if (!OvrFgEnsure(s, g_fill_game, e, w, h, true)) return FillPass(s, frame, scale, layers, n);
        t_fill_cap_fov = &L->Fov[e];
        const bool fill_made = OvrFgMake(s, g_fill_game, e, 0.f, L->RenderPose[e], wide, std::clamp(st.fill_mode, 1, 3)) || OvrFgTestPresenter();
        t_fill_cap_fov = nullptr;
        if (!fill_made) return FillPass(s, frame, scale, layers, n);
        fl.ColorTexture[e] = g_ofg.fill_out[e].chain;
        fl.Viewport[e] = Recti{0, 0, g_ofg.fill_out[e].w, g_ofg.fill_out[e].h};
        fl.Fov[e] = wide;
        last_fov[e] = wide;
        last_pose[e] = L->RenderPose[e];
    }
    have_last = true;
    if (!g_ofg.fill_logged) {
        g_ofg.fill_logged = true;
        Log("libovr: edge fill on (%s, %.0f deg on each side) - a layer under the game's", st.fill_mode == 1 ? "edge stretch" :
            st.fill_mode == 2 ? "mirror" : "rim repeat", st.fill_margin);
    }
    std::vector<const void*> ls(layers, layers + n);
    ls[scene_i] = OvrCropScene(L, crop_store);
    ls.insert(ls.begin() + scene_i, &fl);
    return FillPass(s, frame, scale, ls.data(), n + 1);
}
// (4.6.0) A VR mod with an edge fill of its own submits a second world-locked eye-FOV layer wider than its scene:
// only one edge fill should show - the mod's - so ours stands aside while it is there (hysteresis: 30 frames).
template <class H>
bool OvrModFillsT(const void* const* layers, unsigned n) {
    const EyeFov<H>* first = nullptr;
    const float tol = 0.0087f; // ~0.5 degree (tangents)
    for (unsigned i = 0; i < n; ++i) {
        const void* layer = layers[i];
        if (!layer) continue;
        const int type = *reinterpret_cast<const int*>(layer);
        if (type != LayerEyeFov && type != LayerEyeFovDepth) continue;
        auto* L = reinterpret_cast<const EyeFov<H>*>(layer);
        if (L->Header.Flags & kLayerHeadLocked) continue;
        if (!first) { first = L; continue; }
        for (int e = 0; e < 2; ++e) {
            const FovPort &a = first->Fov[e], &b = L->Fov[e];
            if (std::fabs(a.UpTan - b.UpTan) > tol || std::fabs(a.DownTan - b.DownTan) > tol || std::fabs(a.LeftTan - b.LeftTan) > tol ||
                std::fabs(a.RightTan - b.RightTan) > tol)
                return true; // two world-locked eye layers of different reach: one is the mod's fill
        }
    }
    return false;
}
bool OvrFillStandsAside(const void* const* layers, unsigned n, bool modern) {
    static int votes = 0;
    static bool aside = false;
    const bool mod = modern ? OvrModFillsT<Header>(layers, n) : OvrModFillsT<LegacyHeader>(layers, n);
    votes = std::clamp(votes + (mod ? 1 : -1), 0, 90);
    const bool was = aside;
    if (!aside && votes >= 30) aside = true;
    else if (aside && votes == 0) aside = false;
    if (aside != was)
        Log("libovr: edge fill %s", aside ? "stands aside - the VR mod fills the edge itself (one edge fill only: the mod's)"
                                          : "back on - the VR mod's own edge fill is gone");
    return aside;
}
Result FilledReal(Session s, long long frame, const void* scale, const void* const* layers, unsigned n) {
    bool modern = true;
    const int scene = layers && OvrFillOn() ? OvrScene(layers, n, &modern) : -1;
    if (scene < 0 || OvrFillStandsAside(layers, n, modern)) return FillPass(s, frame, scale, layers, n);
    return modern ? FilledRealT<Header>(s, frame, scale, layers, n, scene) : FilledRealT<LegacyHeader>(s, frame, scale, layers, n, scene);
}

// The VR panel's FPS counter: every frame handed to the runtime (t_ovr_gen: one made by frame generation)
thread_local EndFrameFn t_count_real = nullptr;
// (4.7.5) the runtime's own frame call: not counted by the hang watchdog (a runtime may hold it while the headset is off)
thread_local EndFrameFn t_rt_real = nullptr;
Result RtReal(Session s, long long frame, const void* scale, const void* const* layers, unsigned n) {
    
    return t_rt_real(s, frame, scale, layers, n);
}
Result CountedReal(Session s, long long frame, const void* scale, const void* const* layers, unsigned n) {
    const Result r = t_count_real(s, frame, scale, layers, n);
    if (OvrOk(r)) { NoteFrameOut(t_ovr_gen); if (t_ovr_gen) NoteFrameMade(); }
    return r;
}

Result OvrFrame(Session s, long long frame, const void* scale, const void* const* layers, unsigned n, bool end_frame, EndFrameFn real) {
    float cam_o[3];
    t_rt_real = real;
    real = &RtReal;
    if (!OpenXrApp()) { t_count_real = real; real = &CountedReal; }
    t_ovr_gen = false;
    if (OvrFillOn() && !OpenXrApp()) { t_fill_real = real; real = &FilledReal; }
    if (std::fabs(OvrDepthShift()) > 1e-6f || OvrCam(cam_o)) { t_shift_real = real; real = &ShiftedReal; }
    OnFrame(layers, n);
    ++g_ofg.frame;
    const Settings& st = Runtime::Get().Current();
    if (g_ofg.session != s && g_ofg.session) g_ofg.refused = false; // a new session gets a new try
    if (!kFrameGen || !st.fg_on || !st.oculus || OpenXrApp() || !layers || g_ofg.refused) {
        g_ofg.have_prev = false;
        for (auto& c : g_ofg.cap_frame) c[0] = c[1] = -1; // (off: a fresh start when it comes back)
        return real(s, frame, scale, layers, n);
    }
    bool modern = true;
    const int scene = OvrScene(layers, n, &modern);
    if (scene < 0) return real(s, frame, scale, layers, n);
    return modern ? OvrFgPresent<Header>(s, frame, scale, layers, n, scene, end_frame, real)
                  : OvrFgPresent<LegacyHeader>(s, frame, scale, layers, n, scene, end_frame, real);
}

static Result HookEndFrameImpl(Session s, long long frame, const void* scale, const void* const* layers, unsigned n) {
    if (NVR_GAME_CALL()) return OvrFrame(s, frame, scale, layers, n, true, r_end);
    return r_end(s, frame, scale, layers, n);
}
Result HookEndFrame(Session s, long long frame, const void* scale, const void* const* layers, unsigned n) {
    NVR_ENTER();
    try {
        return HookEndFrameImpl(s, frame, scale, layers, n);
    } catch (const std::exception& e) {
        hook::GuardFailed("ovr_EndFrame", e.what());
    } catch (...) {
        hook::GuardFailed("ovr_EndFrame", "unknown error");
    }
    return r_end(s, frame, scale, layers, n);
}
static Result HookSubmitFrameImpl(Session s, long long frame, const void* scale, const void* const* layers, unsigned n) {
    if (NVR_GAME_CALL()) return OvrFrame(s, frame, scale, layers, n, false, r_submit);
    return r_submit(s, frame, scale, layers, n);
}
Result HookSubmitFrame(Session s, long long frame, const void* scale, const void* const* layers, unsigned n) {
    NVR_ENTER();
    try {
        return HookSubmitFrameImpl(s, frame, scale, layers, n);
    } catch (const std::exception& e) {
        hook::GuardFailed("ovr_SubmitFrame", e.what());
    } catch (...) {
        hook::GuardFailed("ovr_SubmitFrame", "unknown error");
    }
    return r_submit(s, frame, scale, layers, n);
}
static Result HookSubmitFrame2Impl(Session s, long long frame, const void* scale, const void* const* layers, unsigned n) {
    if (NVR_GAME_CALL()) return OvrFrame(s, frame, scale, layers, n, false, r_submit2);
    return r_submit2(s, frame, scale, layers, n);
}
Result HookSubmitFrame2(Session s, long long frame, const void* scale, const void* const* layers, unsigned n) {
    NVR_ENTER();
    try {
        return HookSubmitFrame2Impl(s, frame, scale, layers, n);
    } catch (const std::exception& e) {
        hook::GuardFailed("ovr_SubmitFrame2", e.what());
    } catch (...) {
        hook::GuardFailed("ovr_SubmitFrame2", "unknown error");
    }
    return r_submit2(s, frame, scale, layers, n);
}

void HookDestroy(Session s) {
    try {
        std::lock_guard<std::mutex> l(g_mutex);
        for (auto it = g_chains.begin(); it != g_chains.end();) {
            if (it->second.session == s) {
                if (it->second.gfx == Gfx::D3D11) ForgetD3D11Device(it->second.d3d11);
                if (it->second.gfx == Gfx::D3D12) ForgetD3D12Queue(it->second.d3d12);
                if (it->second.gfx == Gfx::Vulkan) ForgetVkDevice(it->second.vk);
                it = g_chains.erase(it);
            } else ++it;
        }
        g_vk_queue.erase(s);
        if (g_ofg.session == s) { // our own chains (frame generation, edge fill): destroyed while the session still is
            g_ofg.ahead.ok = false;
            g_ofg.ahead.frame = -1;
            for (OvrFgEye* x : OvrFgChains()) {
                if (x->chain && r_destroy_chain) r_destroy_chain(s, x->chain);
                *x = OvrFgEye{};
            }
            g_ofg.game_buf[0] = g_ofg.game_buf[1] = 0;
            for (const OvrDeadChain& d : g_ovr_dead)
                if (d.session == s && r_destroy_chain) r_destroy_chain(s, d.chain);
            g_ovr_dead.clear();
            g_ofg.fill_cap[0] = g_ofg.fill_cap[1] = -1;
            g_ofg.session = nullptr;
            g_ofg.have_prev = false;
        }
    } catch (...) {
        hook::GuardFailed("ovr_Destroy", "error");
    }
    r_destroy(s); // (always destroyed, once)
}

// Compatibility runtimes (e.g. Pimax Play's LibPVRRT) implement only part of
// the API: the unsupported functions are often one shared "return an error /
// return 0" stub that several exports point at. A detour installed there would
// also receive calls to the other functions, with other arguments (and a
// "return 0" stub reads as success): such exports are left alone.
template <class F>
void Hook(HMODULE m, const char* name, F detour, F& real) {
    void* target = (void*)GetProcAddress(m, name);
    if (!target) return;
    // exports that may legitimately be one function (same signature)
    static const char* const kFrameGroup[] = {"ovr_EndFrame", "ovr_SubmitFrame", "ovr_SubmitFrame2"};
    int shared = 0;
    for (const std::string& other : hook::ExportNamesAt(m, target)) {
        if (other == name) continue;
        bool same_kind = false;
        for (const char* g : kFrameGroup)
            for (const char* g2 : kFrameGroup) same_kind |= other == g && strcmp(name, g2) == 0;
        if (!same_kind) ++shared;
    }
    if (shared > 0) ++shared; // count including this export
    if (shared > 1 || hook::IsTrivialStub(target)) {
        Log("libovr: %s not hooked - %s", name, shared > 1 ? "shared stub of several exports (not implemented by this runtime)"
                                                          : "trivial stub (not implemented by this runtime)");
        return;
    }
    real = (F)hook::Install(target, (void*)detour, name);
}
template <class F>
void Get(HMODULE m, const char* name, F& out) { out = (F)GetProcAddress(m, name); }

// ---- 3D Strength: the eye offsets LibOVR gives the game ---------------------
// ovrEyeRenderDesc (OVR_CAPI.h): Eye, Fov, DistortedViewport,
// PixelsPerTanAngleAtCenter, then the eye's offset from the head:
//   ovr_GetRenderDesc2 (SDK 1.17+): ovrPosef HmdToEyePose (quat, then position)
//   ovr_GetRenderDesc  (older):     ovrVector3f HmdToEyeOffset
// Returned by value: the hidden result pointer is the first argument.
struct OvrFov { float up, down, left, right; };
struct OvrRenderDesc2 { int eye; OvrFov fov; int vp[4]; float ppt[2]; float q[4]; float p[3]; };
struct OvrRenderDesc1 { int eye; OvrFov fov; int vp[4]; float ppt[2]; float off[3]; };
static_assert(sizeof(OvrRenderDesc2) == 72 && sizeof(OvrRenderDesc1) == 56, "LibOVR layouts");
using RenderDesc2Fn = OvrRenderDesc2* (__cdecl*)(OvrRenderDesc2*, void*, int, OvrFov);
using RenderDesc1Fn = OvrRenderDesc1* (__cdecl*)(OvrRenderDesc1*, void*, int, OvrFov);
RenderDesc2Fn r_render_desc2 = nullptr;
RenderDesc1Fn r_render_desc1 = nullptr;

float OvrStereoScale(void* ret_addr) {
    if (hook::FromRuntimeModule(ret_addr) || OpenXrApp()) return 1.f; // the runtime's own calls / an OpenXR app
    return Runtime::Get().StereoScale(Api::Oculus);
}
OvrRenderDesc2* __cdecl HookRenderDesc2(OvrRenderDesc2* out, void* session, int eye, OvrFov fov) {
    OvrRenderDesc2* r = r_render_desc2(out, session, eye, fov);
    const float k = OvrStereoScale(__builtin_return_address(0));
    if (r && std::fabs(k - 1.f) > 1e-4f) r->p[0] *= k;
    return r;
}
OvrRenderDesc1* __cdecl HookRenderDesc1(OvrRenderDesc1* out, void* session, int eye, OvrFov fov) {
    OvrRenderDesc1* r = r_render_desc1(out, session, eye, fov);
    const float k = OvrStereoScale(__builtin_return_address(0));
    if (r && std::fabs(k - 1.f) > 1e-4f) r->off[0] *= k;
    return r;
}

// Camera: ovr_GetTrackingState (the head and hands; ovr_GetEyePoses uses it too) - the game's
// centre moved by the offset. Returned by value: the hidden result pointer is the first argument.
using TrackingStateFn = TrackingState* (__cdecl*)(TrackingState*, void*, double, char);
TrackingStateFn r_tracking = nullptr;
TrackingState* __cdecl HookTrackingState(TrackingState* out, void* session, double t, char marker) {
    TrackingState* r = r_tracking(out, session, t, marker);
    float o[3];
    if (r && !hook::FromRuntimeModule(__builtin_return_address(0)) && OvrCam(o))
        for (int k = 0; k < 3; ++k) {
            r->HeadPose.ThePose.Position[k] += o[k];
            r->HandPoses[0].ThePose.Position[k] += o[k];
            r->HandPoses[1].ThePose.Position[k] += o[k];
        }
    return r;
}

} // namespace

namespace nvr::hook {
void InstallLibOVR(HMODULE m) {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(m, path, MAX_PATH);
    Log("Oculus (LibOVR) runtime detected: %ls", path);
    Hook(m, "ovr_Initialize", &HookInitialize, r_init);
    Hook(m, "ovr_CreateTextureSwapChainDX", &HookCreateChainDX, r_create_dx);
    Hook(m, "ovr_CreateTextureSwapChainVk", &HookCreateChainVk, r_create_vk);
    Hook(m, "ovr_CreateTextureSwapChainGL", &HookCreateChainGL, r_create_gl);
    Hook(m, "ovr_SetSynchronizationQueueVk", &HookSetSyncQueueVk, r_sync_queue);
    Hook(m, "ovr_CommitTextureSwapChain", &HookCommit, r_commit);
    Hook(m, "ovr_DestroyTextureSwapChain", &HookDestroyChain, r_destroy_chain);
    Hook(m, "ovr_EndFrame", &HookEndFrame, r_end);
    Hook(m, "ovr_SubmitFrame", &HookSubmitFrame, r_submit);
    Hook(m, "ovr_SubmitFrame2", &HookSubmitFrame2, r_submit2);
    Hook(m, "ovr_Destroy", &HookDestroy, r_destroy);
    Hook(m, "ovr_GetRenderDesc2", &HookRenderDesc2, r_render_desc2); // 3D Strength
    Hook(m, "ovr_GetRenderDesc", &HookRenderDesc1, r_render_desc1);
    Hook(m, "ovr_GetTrackingState", &HookTrackingState, r_tracking); // Camera
    Get(m, "ovr_GetTextureSwapChainBufferDX", r_buffer_dx);
    Get(m, "ovr_GetTextureSwapChainBufferVk", r_buffer_vk);
    Get(m, "ovr_GetTextureSwapChainBufferGL", r_buffer_gl);
    Get(m, "ovr_GetTextureSwapChainCurrentIndex", r_current);
    Get(m, "ovr_GetTextureSwapChainDesc", r_desc);
    Get(m, "ovr_WaitToBeginFrame", r_wait_begin); // frame generation's extra frames
    Get(m, "ovr_BeginFrame", r_begin);
    if (!g_minor) g_minor = 25; // initialised before PSVR2 Clarity loaded: assume a current SDK
}

// Kept for the hook's module watcher: the capture is now installed on demand
// (QueueCaptureFor, from the first D3D12 swap chain that needs it).
void InstallD3D12QueueCapture() {}
} // namespace nvr::hook
