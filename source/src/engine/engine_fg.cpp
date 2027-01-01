// Neural Rendering VR - GPL-3.0-or-later
// Frame generation in the engine: history of the last two frames per view,
// optical flow between them (FidelityFX-style, or DLSS Gen's network), and
// the frames in between. See fg_shaders.hpp for the method.
#include "shader_cache.hpp"
#include "../common/safe_thread.hpp"
#include "engine.hpp"
#include "engine_eye.hpp"
#include "fg_shaders.hpp"
#include "../common/log.hpp"
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

#include "../../third_party/nvof/nvOpticalFlowD3D12.h"

namespace nvr {

struct Engine::HwFlowView {
    NvOFHandle of = nullptr;
    uint32_t w = 0, h = 0, grid = 4, ow = 0, oh = 0;
    bool both = false;                 // one run gives both directions (Ampere and newer)
    int quality = -1;
    ID3D12Resource *in[2] = {}, *fwd = nullptr, *bwd = nullptr;
    ID3D12Resource *vflow = nullptr, *check = nullptr, *check_rb = nullptr;
    NvOFGPUBufferHandle hin[2] = {}, hfwd = nullptr, hbwd = nullptr;
    uint64_t check_ring = 0;
    bool check_pending = false;
    bool failed = false;
};

struct FgConstants {
    uint32_t size[4];
    uint32_t mode[4];
    float tan_a[4], tan_b[4], tan_t[4];
    float mba[12], mta[12], mab[12];
    float params[4];
};
static_assert(sizeof(FgConstants) == 60 * 4, "frame generation constants");

struct Engine::FgView {
    uint32_t view = 0;
    uint32_t w = 0, h = 0;
    PixelFormat fmt = PixelFormat::Unknown;
    bool encoded = true;
    // the game's captured frames (2; 3 for variable frame generation: the game's newest image goes
    // in while the presenter still makes frames from the two before)
    // 2; variable frame generation: 4 - the pair on show, the next one waiting for its moment, the one being made: so neither
    // the game nor DLSS 5 ever waits for the frames on show (3 where the video memory has no room for the fourth)
    ID3D12Resource* hist[4] = {};
    DXGI_FORMAT hf = DXGI_FORMAT_R16G16B16A16_FLOAT; // their format: 8 bits a channel where the game's picture has no more
    Quat q[4];
    FovTan fov[4];
    bool valid[4] = {};
    uint32_t frame[4] = {};
    int newest = -1;
    bool three = false;
    ULONGLONG slots_retry = 0;
    uint32_t flow_a = 0xFFFFFFFFu, flow_b = 0xFFFFFFFFu; // the pair the flow was made for (three slots)
    int Slots() const { return !three || !hist[2] ? 2 : hist[3] ? 4 : 3; }
    // optical flow (A = older, B = newer)
    static constexpr int kLevels = 6;
    int quality = -1, levels = 0, final_level = 0;
    uint32_t lw[kLevels] = {}, lh[kLevels] = {};
    ID3D12Resource *lum_a[kLevels] = {}, *lum_b[kLevels] = {}, *flow[kLevels] = {}, *flow_m = nullptr;
    bool flow_ok = false;
    bool flow_hw = false; // (4.6.0) the pair's flow came from NVIDIA Optical Flow (OFXR's NVIDIA-only options apply)
    HwFlowView* hw = nullptr;      // NVIDIA hardware optical flow for this view (engine_nvof.inc)
    ID3D12Resource* gain = nullptr; // 1x1: the brightness of B against A (fades, flashes, a pause menu's dim)
    bool gain_ok = false;
    ID3D12Resource* cutq = nullptr; // 1x1: the last pair is a cut the pictures show (4.6.5, FgCutCheck)
    bool cutq_ok = false;
    // (4.6.6) 1x1: the whole view's turn for the last pair, worked out once (FgTurn) - from the coarsest flow
    // (for the finer levels of the search) and from the final flow (for the made frames)
    ID3D12Resource *turn_c = nullptr, *turn_m = nullptr;
    bool turn_c_ok = false, turn_m_ok = false;
    bool cut = false;              // the last pair is a scene cut / teleport: rotation only
    bool flow_dirty = false;       // a new frame came: the flow is made at the next generated frame
    // DLSS Gen: the network's features for this view and the frame they made. Layer 0 is the whole eye - with foveated rendering
    // at the outside's resolution -, layer 1 the sharp area at full resolution (foveated rendering only).
    struct DgLayer {
        ngx::Handle* f = nullptr;
        ngx::Params p;
        uint32_t w = 0, h = 0, mw = 0, mh = 0; // the picture, the motion grid
        ID3D12Resource *color = nullptr, *out = nullptr, *mv = nullptr, *depth = nullptr;
        ID3D12Resource *flag_buf = nullptr, *flag = nullptr; // "interpolation disabled" (the network's own scene-cut call)
        unsigned long long id = 0;     // the backbuffer frame id (one per real frame)
        uint32_t last = 0xFFFFFFFFu;   // the app frame the network saw last (its history)
        // the part of the eye it shows (x, y, w, h in pixels) and the sharp area's centre, in the pair's older / newer frame
        float ra[4] = {}, rb[4] = {}, ca[2] = {}, cb[2] = {};
    } dg[2];
    int dg_layers = 1;
    uint64_t dg_size = 0;          // the sizes wanted last, and since when (a slider being dragged)
    ULONGLONG dg_size_at = 0;
    ID3D12Resource* dg_mid = nullptr;
    float cu[4] = {0.5f, 0.5f, 0.5f, 0.5f}, cv[4] = {0.5f, 0.5f, 0.5f, 0.5f}; // the sharp area's centre in each captured frame
    float gaze_u = -1.f, gaze_v = -1.f;
    bool dg_ok = false;            // dg_mid holds frame number dg_n of dg_of between the last two (2x: 1 of 2)
    uint32_t dg_n = 0, dg_of = 0;
    bool dg_pair_ok = false;       // the network has seen both frames of the pair
    uint64_t cap_ring[4] = {};     // the engine queue's list each captured frame was made in
    uint64_t made_own = 0;         // frame generation's own queue: the last list that made a frame of this view
    uint64_t gen_ring = 0;         // the engine queue's last list that made a frame of this view
    ID3D12Resource* xf = nullptr;  // extrapolation: what arrives where (FgXGather; RGBA16F, a quarter of the flow grid)
    uint32_t xw = 0, xh = 0;
    uint32_t dg_a = 0xFFFFFFFFu, dg_b = 0xFFFFFFFFu; // ...these two (app frames): shown only for this very pair
    ULONGLONG last_used = 0;
    // (4.6.3) edge fill: the rim of the newest history frame is captured every game frame, the whole
    // image every third (the bridge copies four side strips in between - EyePlan::rim_in). The rim
    // belongs to the newest capture's camera (q / fov[newest]); the inside to the last whole one's:
    uint64_t full_gen = 0;         // the shared image (Eye::generation) holds a whole capture of this view
    bool rim_only = false;         // the newest slot: its rim is newer than its inside
    // two small blurred copies of the newest frame's picture (a quarter and a sixteenth of the history's size):
    // the fill's blur reads them instead of a disc of 13 readings a pixel
    ID3D12Resource *fill_l1 = nullptr, *fill_l2 = nullptr;
    ID3D12Resource *fill_t1 = nullptr, *fill_t2 = nullptr; // (4.6.6) their sizes again: where they are smoothed from
    bool fill_sm = false;                                  // (4.6.6) the copies of the newest capture were smoothed
    uint32_t l1w = 0, l1h = 0, l2w = 0, l2h = 0;
    Quat deep_q;                   // the inside's camera
    FovTan deep_fov;
};

// A DLSS Gen layer's feature and textures, to be released when the GPU is done with them
template <class Layer, class Old> static void DropDgLayer(Layer& l, Old& r) {
    for (ID3D12Resource* x : {l.color, l.out, l.mv, l.depth, l.flag_buf, l.flag}) if (x) r.objs.push_back(x);
    if (l.f) r.dg_features.push_back(l.f);
    if (l.p.raw()) r.dg_params.push_back(l.p);
    l = Layer();
}

constexpr uint32_t kFillView = 8; // fg_view 8 / 9: edge fill's own history (left / right)
namespace {
constexpr int kFgDescriptors = 16384;
constexpr int kTable = 9; // 7 SRV + 2 UAV per dispatch

void Matrix(const Quat& from, const Quat& to, float out[12]) {
    // direction in camera `from` -> direction in camera `to`
    float m[9];
    ToMatrix(Normalize(Mul(Conj(to), from)), m);
    out[0] = m[0]; out[1] = m[1]; out[2] = m[2]; out[3] = 0;
    out[4] = m[3]; out[5] = m[4]; out[6] = m[5]; out[7] = 0;
    out[8] = m[6]; out[9] = m[7]; out[10] = m[8]; out[11] = 0;
}
void Tan(const FovTan& f, float out[4]) { out[0] = f.left; out[1] = f.right; out[2] = f.up; out[3] = f.down; }

Quat Slerp(Quat a, Quat b, float t) {
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0) { b = Quat{-b.x, -b.y, -b.z, -b.w}; d = -d; }
    if (d > 0.9995f)
        return Normalize(Quat{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t});
    const float th = std::acos(std::min(1.f, d)), s = std::sin(th);
    const float wa = std::sin((1 - t) * th) / s, wb = std::sin(t * th) / s;
    return Normalize(Quat{a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb});
}
} // namespace

Quat FgSlerp(const Quat& a, const Quat& b, float t) { return Slerp(a, b, t); }

// ---- shader warm-up ---------------------------------------------------------
// Compiling the frame generation shaders takes a moment; done on a thread of
// its own when the engine starts, so switching frame generation on in the
// middle of a game does not stall a frame (Cheeky 0.7's "no shader stalls").
namespace {
const char* const kFgEntries[] = {"FgIngest", "FgLuma", "FgDown", "FgFlow", "FgMedian", "FgGenerate",
                                  "SmLuma", "SmSearch", "SmPick", "SmMotion", "FgDgIn", "FgDgMv", "FgDgOut", "FgGain", "FgOfIn", "FgOfCheck", "FgOfOut",
                                  "FgXGather", "FgExtrap", "FgOfxr", "FgOfLuma", "FgOfxrGain", "FgFill", "FgFillDown", "FgCopy", "FgCutCheck", "FgTurn"};
constexpr int kFgPasses = 27;
constexpr int kFgRequired = 6; // (the first six: frame generation itself; the rest are optional)
std::mutex g_fg_blob_mx;
ID3DBlob* g_fg_blobs[kFgPasses] = {};
bool g_fg_warm_started = false;
ID3DBlob* CompileFg(int i) {
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = CompilerOf(dc); // (through the disk cache: shader_cache.hpp)
    if (!compile) return nullptr;
    ID3DBlob *code = nullptr, *errors = nullptr;
    // (the hardware flow's conversion reads integer textures: a small source of its own)
    const bool of = strcmp(kFgEntries[i], "FgOfOut") == 0;
    HRESULT hr = compile(of ? kFgOfHlsl : kFgHlsl, of ? sizeof(kFgOfHlsl) - 1 : sizeof(kFgHlsl) - 1, "framegen.hlsl", nullptr, nullptr, kFgEntries[i], "cs_5_0",
                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr)) {
        Log("framegen: shader %s: %s", kFgEntries[i], errors ? (const char*)errors->GetBufferPointer() : "compile failed");
        if (errors) errors->Release();
        return nullptr;
    }
    if (errors) errors->Release();
    return code;
}
// the compiled shader i (from the warm-up, else compiled now)
ID3DBlob* FgBlob(int i) {
    {
        std::lock_guard<std::mutex> l(g_fg_blob_mx);
        if (g_fg_blobs[i]) { g_fg_blobs[i]->AddRef(); return g_fg_blobs[i]; }
    }
    return CompileFg(i);
}
} // namespace

// every shader compiled by the warm-up (the scene turn waits for it - no stall in a frame)
static bool g_fg_warm_done = false;
bool FgShadersReady() {
    std::lock_guard<std::mutex> l(g_fg_blob_mx);
    return g_fg_warm_done;
}

void FgWarmUp() {
    {
        std::lock_guard<std::mutex> l(g_fg_blob_mx);
        if (g_fg_warm_started) return;
        g_fg_warm_started = true;
    }
    SafeDetach("framegen: shader warm-up", [] {
        // (below the game's threads: compiling took over 30 s of CPU on a first start - CPU-bound games,
        // XRBridge32's among them, must not lose frames to it; it just finishes a little later)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (int i = 0; i < kFgPasses; ++i) {
            ID3DBlob* b = CompileFg(i);
            std::lock_guard<std::mutex> l(g_fg_blob_mx);
            if (!g_fg_blobs[i]) g_fg_blobs[i] = b;
            else if (b) b->Release();
        }
        std::lock_guard<std::mutex> l(g_fg_blob_mx);
        g_fg_warm_done = true;
    }, [] { std::lock_guard<std::mutex> l(g_fg_blob_mx); g_fg_warm_done = true; }); // (the rest compiled when first used)
}

// Never waits in a game's frame: the first call starts the pipelines on a thread of their own and
// returns false (the frame passes unchanged: no frame generation / edge fill for it), later calls
// return true once they are ready. The self-tests wait for them.
bool Engine::FgInit() {
    int st = fg_init_state_.load(std::memory_order_acquire);
    if (st == 2) return true;
    if (st < 0) return false;
    int idle = 0;
    if (selftest_) { // (measured right away: made here, or waited for)
        if (fg_init_state_.compare_exchange_strong(idle, 1)) {
            const bool ok = FgInitNow();
            fg_init_state_.store(ok ? 2 : -1, std::memory_order_release);
            return ok;
        }
        for (int i = 0; i < 6000 && fg_init_state_.load() == 1; ++i) Sleep(20);
        return fg_init_state_.load() == 2;
    }
    if (fg_init_state_.compare_exchange_strong(idle, 1)) {
        FgWarmUp();
        Log("framegen: getting ready on a thread of its own (shaders) - frames pass unchanged until then");
        const ULONGLONG t0 = GetTickCount64();
        SafeDetach("framegen: pipelines", [this, t0] {
            // the warm-up's shaders first (whatever it has not compiled after 2 min: compiled here)
            for (int i = 0; i < 2400 && !FgShadersReady(); ++i) Sleep(50);
            {   // tests (NVR_TEST_SLOW_FG_MS): a CPU that takes that long more
                char b[16] = {};
                if (GetEnvironmentVariableA("NVR_TEST_SLOW_FG_MS", b, sizeof b)) Sleep((DWORD)atoi(b));
            }
            const bool ok = FgInitNow();
            Log("framegen: %s after %.1f s (no game frame waited for it)", ok ? "pipelines ready" : "pipelines unavailable",
                (GetTickCount64() - t0) / 1000.0);
            fg_init_state_.store(ok ? 2 : -1, std::memory_order_release);
        }, [this] { fg_init_state_.store(-1, std::memory_order_release); });
    }
    return false;
}

bool Engine::FgInitNow() {
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = CompilerOf(dc); // (through the disk cache: shader_cache.hpp)
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    auto serialize = (SerializeFn)GetProcAddress(d3d12_, "D3D12SerializeRootSignature");
    if (!compile || !serialize) return false;
    D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 7, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 7};
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants.Num32BitValues = 60;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {srv, uav};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable.NumDescriptorRanges = 2;
    rp[1].DescriptorTable.pDescriptorRanges = ranges;
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_ROOT_SIGNATURE_DESC rd{2, rp, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob *blob = nullptr, *err = nullptr;
    if (FAILED(serialize(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) {
        Log("framegen: root signature: %s", err ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }
    device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&fg_root_));
    blob->Release();
    const char* const* entries = kFgEntries;
    ID3D12PipelineState** outs[] = {&fg_ingest_, &fg_luma_, &fg_down_, &fg_flow_, &fg_median_, &fg_generate_,
                                    &st_luma_, &st_search_, &st_pick_, &st_motion_, &dg_in_, &dg_mv_, &dg_out_, &fg_gain_, &fg_ofin_, &fg_ofcheck_, &fg_ofout_,
                                    &fg_xgather_, &fg_extrap_, &fg_ofxr_, &fg_ofluma_, &fg_ofxrg_, &fg_fill_, &fg_filldown_, &fg_copy_, &fg_cutq_, &fg_turn_};
    for (int i = 0; i < kFgPasses; ++i) {
        ID3DBlob* code = FgBlob(i);
        if (!code && i >= kFgRequired) continue; // the scene turn's and DLSS Gen's passes are optional (DLSS 5's motion then comes from the
                                       // head alone; frame generation falls back to FidelityFX)
        if (!code) {
            fg_root_->Release();
            fg_root_ = nullptr;
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = fg_root_;
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        HRESULT hr = device_->CreateComputePipelineState(&pd, IID_PPV_ARGS(outs[i]));
        code->Release();
        if (FAILED(hr) && i >= kFgRequired) { *outs[i] = nullptr; continue; }
        if (FAILED(hr)) { Log("framegen: pipeline %s failed", entries[i]); fg_root_->Release(); fg_root_ = nullptr; return false; }
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kFgDescriptors;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&fg_heap_)))) { fg_root_->Release(); fg_root_ = nullptr; return false; }
    Log("framegen: ready (optical flow%s)", "");
    return true;
}

// A table of 6 SRVs + 2 UAVs from the descriptor ring. The ring is large
// (thousands of dispatches); before it laps, the GPU work that used the old
// entries is waited for.
bool Engine::MakeFgQueue() {
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH; // (a few milliseconds of work each: the frames the headset waits for)
    bool ok = SUCCEEDED(device_->CreateCommandQueue(&qd, IID_PPV_ARGS(&fg_queue_))) &&
              SUCCEEDED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fg_fence_)));
    for (int i = 0; i < kFgRing && ok; ++i) {
        ok = SUCCEEDED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&fg_alloc_[i]))) &&
             SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, fg_alloc_[i], nullptr, IID_PPV_ARGS(&fg_list_[i])));
        if (ok) { fg_list_[i]->Close(); fg_list_[i]->SetName(APP_NAME_W L" frame generation"); }
    }
    if (!ok) {
        for (int i = 0; i < kFgRing; ++i) {
            if (fg_list_[i]) { fg_list_[i]->Release(); fg_list_[i] = nullptr; }
            if (fg_alloc_[i]) { fg_alloc_[i]->Release(); fg_alloc_[i] = nullptr; }
        }
        if (fg_fence_) { fg_fence_->Release(); fg_fence_ = nullptr; }
        if (fg_queue_) { fg_queue_->Release(); fg_queue_ = nullptr; }
    }
    return ok;
}
void Engine::SyncFgQueue() {
    if (!fg_queue_ || !queue_ || fg_counter_ <= fg_synced_) return;
    queue_->Wait(fg_fence_, fg_counter_);
    fg_synced_ = fg_counter_;
}
// Frame generation holds this eye's history at this size and keeps three frames: its next capture will take the picture
bool Engine::FgChainReady(uint32_t view, uint32_t w, uint32_t h) {
    if (view >= kFillView || fg_init_state_.load(std::memory_order_acquire) != 2) return false;
    const FgView* v = FgFind(view, false);
    return v && v->w == w && v->h == h && v->three && v->hist[0] && v->hist[1] && v->hist[2] && v->newest >= 0; // (three or four)
}

D3D12_GPU_DESCRIPTOR_HANDLE Engine::FgTable(ID3D12Resource* const srv[7], const DXGI_FORMAT srv_fmt[7],
                                            ID3D12Resource* const uav[2], const DXGI_FORMAT uav_fmt[2]) {
    FgDescRing& r = fg_desc_[fg_own_ ? 1 : 0];
    if (!r.size) { r.size = kFgDescriptors / 2 / kTable / 2 * 2; r.base = fg_own_ ? kFgDescriptors / 2 : 0; } // (tables)
    const int half = r.size / 2;
    if (r.pos % half == 0) { // the next half: free once the GPU is done with the lists that used it last
        const int h = (r.pos / half) & 1;
        const uint64_t now = (fg_own_ ? fg_counter_ : ring_counter_) + 1; // (the list being recorded now)
        r.mark[1 - h] = now + 16; // (its own number may be a few higher: resources retired while it is recorded take one each)
        const uint64_t until = std::min(r.mark[h], now - 1);
        if (r.mark[h]) WaitFence(fg_own_ ? fg_fence_ : ring_fence_, until, kHangMs);
    }
    const int base = r.base + r.pos * kTable;
    r.pos = (r.pos + 1) % r.size;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = fg_heap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = fg_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)base * desc_size_;
    gpu.ptr += (UINT64)base * desc_size_;
    for (int i = 0; i < 7; ++i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = srv_fmt[i] != DXGI_FORMAT_UNKNOWN ? srv_fmt[i] : DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = cpu;
        h.ptr += (SIZE_T)i * desc_size_;
        device_->CreateShaderResourceView(srv[i], &d, h);
    }
    for (int i = 0; i < 2; ++i) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = uav_fmt[i] != DXGI_FORMAT_UNKNOWN ? uav_fmt[i] : DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        D3D12_CPU_DESCRIPTOR_HANDLE h = cpu;
        h.ptr += (SIZE_T)(7 + i) * desc_size_;
        device_->CreateUnorderedAccessView(uav[i], nullptr, &d, h);
    }
    return gpu;
}

static ID3D12Resource* FgTexture(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT f);

// ---- scene turn: DLSS 5's motion in stick / controller turns ------------------
// (shaders: fg_shaders.hpp "scene turn"). Called after Prepare with e.in readable
// (NON_PIXEL_SHADER_RESOURCE) and e.motion as a UAV; records on the FG root / heap
// (the caller binds its own again). Only on frames DLSS 5 runs: the "previous"
// small luma is the frame DLSS 5's history was made from.
bool Engine::SceneTurnRecord(ID3D12GraphicsCommandList* list, Eye& e, const SceneTurnIn& in, bool motion_valid) {
    if (!fg_root_ && !FgShadersReady()) return false; // the warm-up is still compiling: no stall in a frame
    if (!FgInit() || !st_luma_ || !st_search_ || !st_pick_ || !st_motion_) return false;
    const uint32_t sw = 192;
    const float aspect = in.cur_rect[2] > 0 ? in.cur_rect[3] / in.cur_rect[2] : 1.f;
    const uint32_t sh = (uint32_t)std::clamp((int)std::lround(sw * aspect), 48, 320);
    constexpr uint32_t kCoarseW = 41, kCoarseH = 17, kFine = 11;
    if (e.st_w != sw || e.st_h != sh || !e.st_lum[0]) {
        Retired r;
        for (ID3D12Resource** res : {&e.st_lum[0], &e.st_lum[1], &e.st_cost, &e.st_res[0], &e.st_res[1], &e.st_rb})
            if (*res) { if (*res == e.st_rb && e.st_rb_map) { e.st_rb->Unmap(0, nullptr); e.st_rb_map = nullptr; } r.objs.push_back(*res); *res = nullptr; }
        if (!r.objs.empty()) { r.value = RetireMark(); retired_.push_back(std::move(r)); }
        e.st_lum[0] = FgTexture(device_, sw, sh, DXGI_FORMAT_R16_FLOAT);
        e.st_lum[1] = FgTexture(device_, sw, sh, DXGI_FORMAT_R16_FLOAT);
        e.st_cost = FgTexture(device_, kCoarseW * kCoarseH, 1, DXGI_FORMAT_R32G32B32A32_FLOAT);
        e.st_res[0] = FgTexture(device_, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT);
        e.st_res[1] = FgTexture(device_, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT);
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 256; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&e.st_rb))))
            e.st_rb = nullptr;
        if (e.st_rb) {
            void* p = nullptr;
            if (SUCCEEDED(e.st_rb->Map(0, nullptr, &p)) && p) { e.st_rb_map = (float*)p; memset(p, 0, 16); }
        }
        e.st_w = sw; e.st_h = sh;
        e.st_have_prev = false;
        if (!e.st_lum[0] || !e.st_lum[1] || !e.st_cost || !e.st_res[0] || !e.st_res[1]) { e.st_w = e.st_h = 0; return false; }
    }
    // what the CPU sees of the last turns (for "DLSS 5 every 2nd / 3rd frame")
    if (e.st_rb_map) {
        e.st_seen = std::sqrt(e.st_rb_map[0] * e.st_rb_map[0] + e.st_rb_map[1] * e.st_rb_map[1]);
        e.st_ab[0] = std::isfinite(e.st_rb_map[0]) ? e.st_rb_map[0] : 0.f;
        e.st_ab[1] = std::isfinite(e.st_rb_map[1]) ? e.st_rb_map[1] : 0.f;
    }
    FgConstants c{};
    c.size[0] = in.region_w; c.size[1] = in.region_h; c.size[2] = sw; c.size[3] = sh;
    c.mode[0] = in.perceptual ? 1u : 0u;
    memcpy(c.tan_a, in.cur_tan, 16); memcpy(c.tan_b, in.prev_tan, 16); memcpy(c.tan_t, in.cur_rect, 16);
    memcpy(c.mba, in.rot, 48);
    memcpy(c.mta, in.prev_rect, 16); memcpy(c.mta + 4, in.eye_sizes, 16); memcpy(c.mta + 8, in.nr_rect, 16);
    c.params[0] = 0.10f; // the turn must lower the frames' difference by 10 %
    const DXGI_FORMAT F4 = DXGI_FORMAT_R32G32B32A32_FLOAT, R16 = DXGI_FORMAT_R16_FLOAT, F2 = DXGI_FORMAT_R16G16_FLOAT;
    list->SetDescriptorHeaps(1, &fg_heap_);
    list->SetComputeRootSignature(fg_root_);
    auto barrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER x{};
        x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        x.Transition.pResource = r; x.Transition.StateBefore = a; x.Transition.StateAfter = b;
        x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        list->ResourceBarrier(1, &x);
    };
    auto uavb = [&]() { D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; list->ResourceBarrier(1, &b); };
    const auto U = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, S = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto run = [&](ID3D12PipelineState* pso, const FgConstants& k, std::initializer_list<ID3D12Resource*> srvs, std::initializer_list<DXGI_FORMAT> sf,
                   ID3D12Resource* uav, DXGI_FORMAT uf, uint32_t gx, uint32_t gy) {
        ID3D12Resource* sr[7] = {};
        DXGI_FORMAT sfm[7] = {};
        int i = 0;
        for (auto* r : srvs) sr[i++] = r;
        i = 0;
        for (auto f : sf) sfm[i++] = f;
        for (int j = 0; j < 7; ++j) if (sr[j] && sr[j] != e.in) barrier(sr[j], U, S);
        ID3D12Resource* ur[2] = {uav, nullptr};
        DXGI_FORMAT ufm[2] = {uf, F4};
        list->SetPipelineState(pso);
        list->SetComputeRoot32BitConstants(0, 60, &k, 0);
        list->SetComputeRootDescriptorTable(1, FgTable(sr, sfm, ur, ufm));
        list->Dispatch(gx, gy, 1);
        for (int j = 0; j < 7; ++j) if (sr[j] && sr[j] != e.in) barrier(sr[j], S, U);
        uavb();
    };
    const int cur = e.st_cur, prev = 1 - e.st_cur;
    run(st_luma_, c, {e.in}, {ToDxgi(e.fmt)}, e.st_lum[cur], R16, (sw + 7) / 8, (sh + 7) / 8);
    bool applied = false;
    if (e.st_have_prev && motion_valid) {
        FgConstants k = c;
        k.params[0] = 0.10f;
        k.mab[4] = (float)kCoarseW; k.mab[5] = (float)kCoarseH; k.mab[6] = 0.5f * 3.14159265f / 180.f; // 0.5 degree steps
        run(st_search_, k, {e.st_lum[cur], e.st_lum[prev], nullptr}, {R16, R16, F4}, e.st_cost, F4, (kCoarseW * kCoarseH + 63) / 64, 1);
        run(st_pick_, k, {e.st_cost, nullptr}, {F4, F4}, e.st_res[0], F4, 1, 1);
        k.mode[2] = 1u; // fine: +-0.5 degree around the coarse turn, 0.1 degree steps
        k.mab[4] = (float)kFine; k.mab[5] = (float)kFine; k.mab[6] = 0.1f * 3.14159265f / 180.f;
        run(st_search_, k, {e.st_lum[cur], e.st_lum[prev], e.st_res[0]}, {R16, R16, F4}, e.st_cost, F4, (kFine * kFine + 63) / 64, 1);
        run(st_pick_, k, {e.st_cost, e.st_res[0]}, {F4, F4}, e.st_res[1], F4, 1, 1);
        // the eye's motion again, with the turn (working size); Prepare's stays where there is none
        FgConstants m = c;
        m.size[2] = in.work_w; m.size[3] = in.work_h;
        m.mode[2] = in.native ? 2u : 0u;
        run(st_motion_, m, {e.st_res[1]}, {F4}, e.motion, F2, (in.work_w + 7) / 8, (in.work_h + 7) / 8);
        if (e.lo_motion) { // (DLSS Quality: DLSS 5's own, smaller motion)
            m.size[2] = e.lw; m.size[3] = e.lh;
            m.mode[2] = 0u;
            run(st_motion_, m, {e.st_res[1]}, {F4}, e.lo_motion, F2, (e.lw + 7) / 8, (e.lh + 7) / 8);
        }
        if (e.st_rb) {
            barrier(e.st_res[1], U, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = e.st_rb;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Footprint = {F4, 1, 1, 1, 256};
            src.pResource = e.st_res[1];
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            barrier(e.st_res[1], D3D12_RESOURCE_STATE_COPY_SOURCE, U);
        }
        applied = true;
    }
    e.st_cur = prev; // this frame's luma is the previous one next time
    e.st_have_prev = true;
    return applied;
}

Engine::FgView* Engine::FgFind(uint32_t view, bool create) {
    for (FgView* v : fg_views_)
        if (v->view == view) return v;
    if (!create) return nullptr;
    fg_views_.push_back(new FgView());
    fg_views_.back()->view = view;
    return fg_views_.back();
}

void Engine::FgDelete(FgView* v) { delete v; }

void Engine::FgRelease(FgView& v, bool history) {
    NvofRelease(v); // (its size follows the flow's)
    std::vector<ID3D12Resource*> rs;
    if (history) for (auto*& r : v.hist) { rs.push_back(r); r = nullptr; }
    if (history) {
        rs.push_back(v.fill_l1); rs.push_back(v.fill_l2); v.fill_l1 = v.fill_l2 = nullptr;
        rs.push_back(v.fill_t1); rs.push_back(v.fill_t2); v.fill_t1 = v.fill_t2 = nullptr;
    }
    if (history) { v.full_gen = 0; v.rim_only = false; }
    for (int l = 0; l < FgView::kLevels; ++l) {
        rs.push_back(v.lum_a[l]); rs.push_back(v.lum_b[l]); rs.push_back(v.flow[l]);
        v.lum_a[l] = v.lum_b[l] = v.flow[l] = nullptr;
    }
    rs.push_back(v.flow_m); v.flow_m = nullptr;
    rs.push_back(v.xf); v.xf = nullptr; v.xw = v.xh = 0;
    rs.push_back(v.gain); v.gain = nullptr; v.gain_ok = false;
    rs.push_back(v.cutq); v.cutq = nullptr; v.cutq_ok = false;
    rs.push_back(v.turn_c); rs.push_back(v.turn_m); v.turn_c = v.turn_m = nullptr; v.turn_c_ok = v.turn_m_ok = false;
    Retired r;
    // DLSS Gen: its motion textures follow the motion grid; the rest and its features the eye size
    for (auto& l : v.dg) {
        if (history) { DropDgLayer(l, r); continue; }
        rs.push_back(l.mv); rs.push_back(l.depth); l.mv = l.depth = nullptr;
    }
    if (history) { rs.push_back(v.dg_mid); v.dg_mid = nullptr; }
    v.dg_ok = false;
    for (auto* x : rs) if (x) r.objs.push_back(x);
    if (!r.objs.empty() || !r.dg_features.empty() || !r.dg_params.empty()) {
        r.value = RetireMark();
        retired_.push_back(std::move(r));
    }
    v.levels = 0;
    v.quality = -1;
    v.flow_ok = false;
    if (history) { v.valid[0] = v.valid[1] = v.valid[2] = v.valid[3] = false; v.newest = -1; v.w = v.h = 0; v.three = false; }
    v.flow_a = v.flow_b = 0xFFFFFFFFu;
}

static ID3D12Resource* FgBuffer(ID3D12Device* dev, uint64_t size) { // a small UAV buffer
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1; d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&r))))
        return nullptr;
    return r;
}
static ID3D12Resource* FgTexture(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT f) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = std::max(1u, w); d.Height = std::max(1u, h); d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = f; d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&r))))
        return nullptr;
    return r;
}

bool Engine::FgEnsure(FgView& v, uint32_t w, uint32_t h, PixelFormat fmt, bool encoded, int quality) {
    if (v.w != w || v.h != h || v.fmt != fmt) {
        FgRelease(v, true);
        // (edge fill: a third of the resolution is plenty - its picture is a soft rim, about a quarter of the
        // eye's pixel density where it is shown; 4.6.0, a half before)
        const bool half = v.view == kFillView || v.view == kFillView + 1;
        const uint32_t hw = half ? std::max(1u, w / 3) : w, hh = half ? std::max(1u, h / 3) : h;
        v.hf = !half && (fmt == PixelFormat::RGBA8 || fmt == PixelFormat::BGRA8 || fmt == PixelFormat::BGRX8) ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
        v.hist[0] = FgTexture(device_, hw, hh, v.hf);
        v.hist[1] = FgTexture(device_, hw, hh, v.hf);
        if (!v.hist[0] || !v.hist[1]) { FgRelease(v, true); return false; }
        if (half) { // (optional: without them the fill blurs with its disc of readings)
            v.l1w = std::max(8u, hw / 4); v.l1h = std::max(8u, hh / 4);
            v.l2w = std::max(4u, v.l1w / 4); v.l2h = std::max(4u, v.l1h / 4);
            v.fill_l1 = FgTexture(device_, v.l1w, v.l1h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            v.fill_l2 = FgTexture(device_, v.l2w, v.l2h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            if (!v.fill_l1 || !v.fill_l2) {
                Retired r;
                for (ID3D12Resource** t : {&v.fill_l1, &v.fill_l2}) if (*t) { r.objs.push_back(*t); *t = nullptr; }
                if (!r.objs.empty()) { r.value = RetireMark(); retired_.push_back(std::move(r)); }
            } else { // (4.6.6; optional too: without them the copies are not smoothed - the fill as in 4.6.5, a little coarser far out)
                v.fill_t1 = FgTexture(device_, v.l1w, v.l1h, DXGI_FORMAT_R16G16B16A16_FLOAT);
                v.fill_t2 = FgTexture(device_, v.l2w, v.l2h, DXGI_FORMAT_R16G16B16A16_FLOAT);
                if (!v.fill_t1 || !v.fill_t2) {
                    Retired r;
                    for (ID3D12Resource** t : {&v.fill_t1, &v.fill_t2}) if (*t) { r.objs.push_back(*t); *t = nullptr; }
                    if (!r.objs.empty()) { r.value = RetireMark(); retired_.push_back(std::move(r)); }
                }
            }
        }
        v.w = w; v.h = h;
        Log("framegen: view %u history %ux%u", v.view, hw, hh);
    }
    v.fmt = fmt;
    v.encoded = encoded;
    if (v.view == kFillView || v.view == kFillView + 1) return true; // edge fill: the newest frame only - no motion search
    if (v.quality != quality || !v.levels) {
        FgRelease(v, false);
        static const float kScale[4] = {0.25f, 0.33f, 0.5f, 0.67f};
        const float sc = kScale[std::clamp(quality, 0, 3)];
        uint32_t lw = std::max(32u, (uint32_t)std::lround(w * sc)), lh = std::max(32u, (uint32_t)std::lround(h * sc));
        int n = 0;
        while (n < FgView::kLevels && std::min(lw, lh) >= 12) {
            v.lw[n] = lw; v.lh[n] = lh;
            v.lum_a[n] = FgTexture(device_, lw, lh, DXGI_FORMAT_R16_FLOAT);
            v.lum_b[n] = FgTexture(device_, lw, lh, DXGI_FORMAT_R16_FLOAT);
            v.flow[n] = FgTexture(device_, lw, lh, DXGI_FORMAT_R16G16B16A16_FLOAT);
            if (!v.lum_a[n] || !v.lum_b[n] || !v.flow[n]) { FgRelease(v, false); return false; }
            ++n;
            lw = (lw + 1) / 2; lh = (lh + 1) / 2;
        }
        v.levels = n;
        v.final_level = n >= 2 ? 1 : 0;
        v.flow_m = FgTexture(device_, v.lw[v.final_level], v.lh[v.final_level], DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!v.flow_m) { FgRelease(v, false); return false; }
        v.quality = quality;
        v.flow_ok = false;
    }
    return true;
}

bool Engine::FgPlanLocked(const EyeInput& in, EyePlan& out) {
    if (in.fg_op == 3) { // the pose the app submitted with the captured frame (xrEndFrame): nothing to run
        FgView* v = FgFind(in.fg_view, false);
        if (v && in.has_pose)
            for (int i = 0; i < v->Slots(); ++i)
                if (v->valid[i] && v->frame[i] == in.fg_frame) {
                    v->q[i] = in.orientation;
                    if (FovUsable(in.fov)) v->fov[i] = in.fov;
                }
        return false;
    }
    if (in.fg_op == 4) { // is the GPU done with this captured frame? (one that is not there: nothing to wait for)
        const FgView* v = FgFind(in.fg_view, false);
        if (v && (in.fill & 64u)) // (or with the last frame made for this view)
            return (!fg_fence_ || fg_fence_->GetCompletedValue() >= v->made_own) && ring_fence_->GetCompletedValue() >= v->gen_ring;
        if (v)
            for (int i = 0; i < v->Slots(); ++i)
                if (v->valid[i] && v->frame[i] == in.fg_frame) return ring_fence_->GetCompletedValue() >= v->cap_ring[i];
        return true;
    }
    if (!init_ok_ || in.eye_w < 64 || in.eye_h < 64 || in.format == PixelFormat::Unknown) return false;
    if (!FgInit()) {
        if (fg_init_state_.load() < 0) NVR_LOG_ONCE("framegen: unavailable on this GPU (shaders)");
        return false; // (still getting ready: this frame passes unchanged)
    }
    CollectUnusedEyes();
    Eye* e = nullptr;
    bool chained = false; // the finished picture is still here (EyeInput::chain): taken as it is, no textures of its own
    if (in.fg_op == 1 && in.chain)
        for (auto& p : eyes_)
            if (p->key == in.chain && p->chain_frame == (int64_t)in.fg_frame && p->out && p->w == in.eye_w && p->h == in.eye_h) {
                e = p.get();
                e->chain_frame = -1;
                chained = true;
                break;
            }
    if (!e)
    for (auto& p : eyes_)
        if (p->key == in.key) { e = p.get(); break; }
    if (!e) {
        eyes_.push_back(std::make_unique<Eye>());
        e = eyes_.back().get();
        e->key = in.key;
    }
    e->last_used = GetTickCount64();
    // after a resource failure: retry later, not every frame (each attempt costs time in the game's frame)
    if (GetTickCount64() < eye_retry_after_) return false;
    if (!chained && !EnsureEye(*e, in.eye_w, in.eye_h, 8, 8, in.format, false, in.d3d11_route)) {
        eye_retry_after_ = GetTickCount64() + 5000;
        return false;
    }
    FgView* v = FgFind(in.fg_view, true);
    v->last_used = GetTickCount64();
    // (4.6.0) a method no longer in use gives its video memory back: DLSS Gen's feature (about 64 bytes per pixel -
    // 1 GB for two 3114x2544 eyes) and NVIDIA Optical Flow's buffers stayed allocated after switching to another
    // method, and every switch back and forth added to what the game had left (your Cyberpunk session)
    if (in.fg_op == 1) {
        if (settings_.fg_method != 2 && (v->dg[0].f || v->dg[0].color || v->dg[1].f || v->dg_mid)) {
            Retired r;
            for (auto& l : v->dg) DropDgLayer(l, r);
            if (v->dg_mid) { r.objs.push_back(v->dg_mid); v->dg_mid = nullptr; }
            v->dg_ok = false;
            if (!r.objs.empty() || !r.dg_features.empty() || !r.dg_params.empty()) { r.value = RetireMark(); retired_.push_back(std::move(r)); }
            Log("framegen: view %u - DLSS Gen's memory given back (another method chosen)", v->view);
        }
        if (settings_.fg_method != 1 && v->hw) NvofRelease(*v);
    }
    if (in.fg_op == 1 && !FgEnsure(*v, in.eye_w, in.eye_h, in.format, in.encoded, settings_.fg_quality)) {
        NVR_LOG_ONCE("framegen: out of video memory for the history");
        return false;
    }
    if (in.fg_op == 1 && (in.fill & 16u) && (!v->hist[2] || !v->hist[3]) && GetTickCount64() >= v->slots_retry) { // variable frame generation: four
        const D3D12_RESOURCE_DESC hd = v->hist[0]->GetDesc();
        for (int i = 2; i < 4; ++i)
            if (!v->hist[i]) { v->hist[i] = FgTexture(device_, (uint32_t)hd.Width, hd.Height, v->hf); v->valid[i] = false; }
        if (v->hist[3]) Log("framegen: view %u history - four frames (variable frame generation)", v->view);
        else {
            v->slots_retry = GetTickCount64() + 5000;
            NVR_LOG_ONCE("framegen: no video memory for four history frames - %d", v->hist[2] ? 3 : 2);
            Warn("Kevés a videómemória a képkocka-generáláshoz, ezért akadozhat. Vedd lejjebb valamelyik felbontást.");
        }
    }
    if (in.fg_op == 1) v->three = (in.fill & 16u) && v->hist[2];
    // Two slots again after three (variable frame generation turned off - the presenter stops, an
    // alternate-eye game, 4.5.4): the newest frame may be in the third slot, which two-slot code never
    // looks at - 1 - newest was -1 there: the history before the array was read (a crash in an
    // XRBridge32 game with same-tick AER). The third slot is let go; the newest is the newer of the
    // other two (or none: the history starts again).
    if (v->Slots() == 2 && (v->newest < 0 || v->newest > 1 || v->valid[2] || v->valid[3])) {
        v->valid[2] = v->valid[3] = false;
        if (v->newest > 1 || v->newest < 0) {
            v->newest = -1;
            for (int i = 0; i < 2; ++i)
                if (v->valid[i] && (v->newest < 0 || v->frame[i] > v->frame[v->newest])) v->newest = i;
            v->flow_dirty = true;
            v->flow_ok = false;
            v->dg_ok = false;
        }
    }
    if (in.fg_op == 2 && v->newest < 0) return false; // nothing captured yet
    if (in.fg_op == 2 && (in.fill & 8u)) { // a captured frame itself (frame generation's presenter): it must still be there
        bool have = false;
        for (int i = 0; i < v->Slots(); ++i) have |= v->valid[i] && v->frame[i] == in.fg_frame;
        if (!have) return false;
    }
    if (in.fg_op == 2 && (in.fill & 3u) && in.has_center == kFillCam && in.has_pose && v->newest >= 0 && v->newest < v->Slots() && v->valid[v->newest]) {
        // (4.6.3) the newest captured frame's camera comes with the request to make the fill from it
        const FovTan f{in.gaze_u, in.gaze_v, in.center_u, in.center_v};
        v->q[v->newest] = in.orientation;
        if (FovUsable(f)) v->fov[v->newest] = f;
    }
    if (in.fg_op == 2 && (in.fill & 3u)) {
        // edge fill from a history without its camera (a capture that never got its pose):
        // turned through a zero camera every pixel took the image's corner - one flat,
        // flashing colour. Nothing is made then (the game's own black edge shows instead).
        const Quat& q = v->q[v->newest];
        const FovTan& f = v->fov[v->newest];
        const float qn = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
        const bool fov_ok = std::isfinite(f.left) && std::isfinite(f.right) && f.right - f.left > 0.05f && f.up - f.down > 0.05f &&
                            f.right - f.left < 40.f && f.up - f.down < 40.f;
        if (!(qn > 0.9f && qn < 1.1f) || !fov_ok) {
            NVR_LOG_ONCE("framegen: edge fill's newest frame has no valid camera yet (|q|^2 %.3f, fov %.2f..%.2f x %.2f..%.2f) - skipped",
                         qn, f.left, f.right, f.down, f.up);
            return false;
        }
    }
    out.run = true;
    out.x = 0; out.y = 0; out.w = in.eye_w; out.h = in.eye_h;
    out.tex_in = e->hin;
    out.tex_out = e->hout;
    out.fence = e->hfence;
    out.generation = e->generation;
    out.wait_value = ++e->value;
    out.done_value = ++e->value;
    out.engine_eye = e;
    out.skip_in = in.fg_op == 2 || chained;
    out.skip_out = in.fg_op == 1 || (in.fg_op == 2 && (in.fill & 128u)); // (asked for now, fetched later: 256)
    // edge fill's capture between its whole ones: the side strips only, into the newest history frame
    out.rim_in = in.fg_op == 1 && (in.fill & 32u) && (v->view == kFillView || v->view == kFillView + 1) && v->Slots() == 2 &&
                 v->newest >= 0 && v->valid[v->newest] && v->full_gen == e->generation && v->full_gen != 0;
    return true;
}

bool Engine::FgSubmitLocked(const EyeInput& in, const EyePlan& plan) {
    Eye* e = (Eye*)plan.engine_eye;
    FgView* v = FgFind(in.fg_view, false);
    if (!e || !v) return false;
    const Settings& s = settings_;
    // made frames go on their own queue (not edge fill's; not with NVIDIA Optical Flow, which has fences of its own with queue_)
    const bool own = in.fg_op == 2 && fg_queue_ && v->view < kFillView && !(in.fill & 3u) && s.fg_method != 1;
    fg_own_ = own;
    struct OwnOff { bool& b; ~OwnOff() { b = false; } } own_off{fg_own_};
    ID3D12CommandQueue* const queue = own ? fg_queue_ : queue_;
    if (in.fg_op == 2 && (in.fill & 256u)) { // the frame asked for earlier (128) is in `out`: the bridge copies it from there
        if (!e->fence) return false;
        queue->Wait(e->fence, plan.wait_value);
        queue->Signal(e->fence, plan.done_value);
        return true;
    }
    const int slot = own ? fg_ring_pos_ : ring_pos_;
    if (!WaitFence(own ? fg_fence_ : ring_fence_, own ? fg_ring_value_[slot] : ring_value_[slot], kHangMs)) return false;
    if (own) fg_ring_pos_ = (fg_ring_pos_ + 1) % kFgRing;
    else {
        ring_pos_ = (ring_pos_ + 1) % kRing;
        FgReadTimes(slot); // (this slot's last flow timing is finished)
        SyncFgQueue();     // (a capture into a frame the last made ones read; the flow's textures)
    }
    HwFlowView* checked_hw = nullptr; // a hardware flow check recorded in this slot
    ID3D12CommandAllocator* a = own ? fg_alloc_[slot] : alloc_[slot];
    ID3D12GraphicsCommandList* list = own ? fg_list_[slot] : list_[slot];
    a->Reset();
    list->Reset(a, nullptr);
    if (e->fence) queue->Wait(e->fence, plan.wait_value);
    // ---- the parts' GPU time, for the log (a line every five seconds) ----
    if (own && !fg_parts_ && !fg_parts_rb_) {
        D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, (UINT)(kFgRing * kFgParts), 0};
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = (UINT64)kFgRing * kFgParts * 8; rd.Height = 1; rd.DepthOrArraySize = 1;
        rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device_->CreateQueryHeap(&qh, IID_PPV_ARGS(&fg_parts_)))) fg_parts_ = nullptr;
        if (FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&fg_parts_rb_)))) fg_parts_rb_ = nullptr;
    }
    const bool parts = own && fg_parts_ && fg_parts_rb_ && slot < 64;
    uint32_t part_mask = 0;
    auto part = [&](int k) { if (parts) { list->EndQuery(fg_parts_, D3D12_QUERY_TYPE_TIMESTAMP, (UINT)(slot * kFgParts + k)); part_mask |= 1u << k; } };
    if (parts && fg_parts_used_[slot] == (1u << kFgParts) - 1u) { // (this slot's last list is finished: waited for above)
        UINT64 freq = 0;
        D3D12_RANGE rr{(SIZE_T)slot * kFgParts * 8, ((SIZE_T)slot + 1) * kFgParts * 8}, none{0, 0};
        void* mem = nullptr;
        if (SUCCEEDED(queue->GetTimestampFrequency(&freq)) && freq && SUCCEEDED(fg_parts_rb_->Map(0, &rr, &mem)) && mem) {
            const UINT64* q = (const UINT64*)mem + (size_t)slot * kFgParts;
            for (int k = 1; k < kFgParts; ++k) if (q[k] >= q[k - 1]) fg_parts_ms_[k] += (double)(q[k] - q[k - 1]) * 1000.0 / (double)freq;
            fg_parts_rb_->Unmap(0, &none);
            ++fg_parts_n_;
        }
        const ULONGLONG now = GetTickCount64();
        if (!fg_parts_at_) fg_parts_at_ = now;
        if (now - fg_parts_at_ >= 5000) {
            const double n = std::max(1u, fg_parts_n_);
            Log("framegen: GPU time for a made eye picture (average of %u): motion %.2f ms, the network on the whole eye %.2f, on the sharp area %.2f, put together %.2f, turned to the headset %.2f",
                fg_parts_n_, fg_parts_ms_[1] / n, fg_parts_ms_[2] / n, fg_parts_ms_[3] / n, fg_parts_ms_[4] / n, fg_parts_ms_[5] / n);
            for (double& x : fg_parts_ms_) x = 0;
            fg_parts_n_ = 0;
            fg_parts_at_ = now;
        }
    }
    if (parts) fg_parts_used_[slot] = 0;
    part(0);
    auto barrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        list->ResourceBarrier(1, &b);
    };
    auto uavb = [&]() {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        list->ResourceBarrier(1, &b);
    };
    // FG textures stay in UNORDERED_ACCESS; read as SRVs they are switched
    // around each pass that reads them
    const DXGI_FORMAT F16 = DXGI_FORMAT_R16G16B16A16_FLOAT, R16 = DXGI_FORMAT_R16_FLOAT, F32 = DXGI_FORMAT_R32G32B32A32_FLOAT;
    auto bind = [&]() {
        list->SetDescriptorHeaps(1, &fg_heap_);
        list->SetComputeRootSignature(fg_root_);
    };
    auto dispatch = [&](ID3D12PipelineState* pso, const FgConstants& c, std::initializer_list<ID3D12Resource*> srvs,
                        std::initializer_list<DXGI_FORMAT> sfmt, std::initializer_list<ID3D12Resource*> uavs,
                        std::initializer_list<DXGI_FORMAT> ufmt, uint32_t gx, uint32_t gy) {
        ID3D12Resource* sr[7] = {};
        DXGI_FORMAT sf[7] = {};
        ID3D12Resource* ur[2] = {};
        DXGI_FORMAT uf[2] = {};
        int i = 0;
        for (auto* r : srvs) sr[i++] = r;
        i = 0;
        for (auto f : sfmt) sf[i++] = f;
        i = 0;
        for (auto* r : uavs) ur[i++] = r;
        i = 0;
        for (auto f : ufmt) uf[i++] = f;
        // SRV reads: the read textures go to NON_PIXEL_SHADER_RESOURCE for the pass
        for (int k = 0; k < 7; ++k)
            if (sr[k] && sr[k] != e->in && sr[k] != e->out) barrier(sr[k], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->SetPipelineState(pso);
        list->SetComputeRoot32BitConstants(0, 60, &c, 0);
        list->SetComputeRootDescriptorTable(1, FgTable(sr, sf, ur, uf));
        list->Dispatch(gx, gy, 1);
        for (int k = 0; k < 7; ++k)
            if (sr[k] && sr[k] != e->in && sr[k] != e->out) barrier(sr[k], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        uavb();
    };
    auto g8 = [](uint32_t n) { return (n + 7) / 8; };
    bool ok = true;
    bind();
    if (in.fg_op == 1) {
        // ---- capture: into the history, then the flow to the frame before ----
        int idx = v->newest < 0 ? 0 : 1 - v->newest;
        // (4.6.3) edge fill, a rim capture: the strips along the sides go into the newest frame itself
        // (its inside stays: the last whole capture, with that capture's camera)
        const bool fill_view = v->view == kFillView || v->view == kFillView + 1;
        const bool rim = fill_view && (in.fill & 32u) && v->Slots() == 2 && v->newest >= 0 && v->valid[v->newest] &&
                         v->full_gen == e->generation && v->full_gen != 0;
        if (rim) idx = v->newest;
        if (v->Slots() >= 3) { // the oldest (an empty one first)
            idx = -1;
            for (int i = 0; i < v->Slots() && idx < 0; ++i) if (!v->valid[i]) idx = i;
            if (idx < 0) {
                idx = v->newest == 0 ? 1 : 0;
                for (int i = 0; i < v->Slots(); ++i) if (i != v->newest && v->frame[i] < v->frame[idx]) idx = i;
            }
        }
        if (idx < 0 || idx >= v->Slots() || !v->hist[idx]) { // (never outside the history)
            NVR_LOG_ONCE("framegen: no history slot for a capture (slot %d of %d) - frame passed", idx, v->Slots());
            return false;
        }
        FgConstants c{};
        const D3D12_RESOURCE_DESC hd = v->hist[idx]->GetDesc();
        c.size[0] = (uint32_t)hd.Width; c.size[1] = hd.Height;
        if (hd.Width < v->w) c.mode[2] = 256u; // edge fill's reduced history: k x k averaged
        if (rim) {
            c.mode[2] |= 1024u; // only the rim is written
            if (!v->rim_only) { v->deep_q = v->q[idx]; v->deep_fov = v->fov[idx]; }
            v->rim_only = true;
        } else if (fill_view) {
            v->rim_only = false;
            v->full_gen = e->generation;
        }
        ID3D12Resource* const from = plan.skip_in ? e->out : e->in; // (the finished picture still here, or the game's)
        barrier(from, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        dispatch(fg_ingest_, c, {from}, {ToDxgi(e->fmt)}, {v->hist[idx]}, {v->hf}, g8(c.size[0]), g8(c.size[1]));
        barrier(from, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (fill_view && v->fill_l1 && v->fill_l2 && fg_filldown_) { // the fill's two blurred copies of this frame
            FgConstants d{};
            // (4.6.6) each copy smoothed once after it is made (a few thousand pixels): one reading of it is then a
            // clean blur, shown however large
            const bool sm = v->fill_t1 && v->fill_t2 && v->l2w >= 16 && v->l2h >= 12;
            v->fill_sm = sm;
            d.size[0] = v->l1w; d.size[1] = v->l1h;
            d.mode[3] = 1u; // from the history: the picture inside its inset
            dispatch(fg_filldown_, d, {v->hist[idx]}, {v->hf}, {sm ? v->fill_t1 : v->fill_l1}, {F16}, g8(v->l1w), g8(v->l1h));
            if (sm) { d.mode[3] = 2u; dispatch(fg_filldown_, d, {v->fill_t1}, {F16}, {v->fill_l1}, {F16}, g8(v->l1w), g8(v->l1h)); }
            d.size[0] = v->l2w; d.size[1] = v->l2h;
            d.mode[3] = 0;
            dispatch(fg_filldown_, d, {v->fill_l1}, {F16}, {sm ? v->fill_t2 : v->fill_l2}, {F16}, g8(v->l2w), g8(v->l2h));
            if (sm) { d.mode[3] = 2u; dispatch(fg_filldown_, d, {v->fill_t2}, {F16}, {v->fill_l2}, {F16}, g8(v->l2w), g8(v->l2h)); }
        }
        v->q[idx] = in.has_pose ? in.orientation : Quat{};
        v->fov[idx] = in.fov;
        if (!FovUsable(v->fov[idx])) v->fov[idx] = FovTan{};
        v->valid[idx] = true;
        v->frame[idx] = in.fg_frame;
        if (!fill_view) FoveaCentre(s, in, v->gaze_u, v->gaze_v, v->cu[idx], v->cv[idx]);
        v->newest = idx;
        // the bridge may go on: the history copy is all it waited for
        list->Close();
        ID3D12CommandList* lists[] = {list};
        queue_->ExecuteCommandLists(1, lists);
        if (e->fence) queue_->Signal(e->fence, plan.done_value);
        ring_value_[slot] = ++ring_counter_;
        queue_->Signal(ring_fence_, ring_value_[slot]);
        v->cap_ring[idx] = ring_value_[slot];
        ring_has_query_[slot] = false;
        if (CheckLostLocked()) return false;
        // the flow is made when the first frame of this pair is (the eye
        // poses the app submits with this frame arrive by then)
        if (v->Slots() == 2) { // (three: the flow belongs to a pair of frames - made again when the pair changes)
            v->flow_dirty = true;
            v->flow_ok = false;
        }
        ++fg_captures_;
        return true;
    }

    // ---- generate: the frame at in.fg_t between the last two captures --------
    // the pair: the newest frame and the one before - or (variable frame generation, fill bit 16)
    // the frame the presenter names and the one before it
    int B = v->newest;
    if (B < 0 || B >= v->Slots() || !v->hist[B]) return false; // (never outside the history)
    if (in.fill & 16u)
        for (int i = 0; i < v->Slots(); ++i)
            if (v->valid[i] && v->frame[i] == in.fg_frame) B = i;
    int A = -1;
    for (int i = 0; i < v->Slots(); ++i)
        if (i != B && v->valid[i] && v->frame[i] < v->frame[B] && (A < 0 || v->frame[i] > v->frame[A])) A = i;
    if (A < 0) A = B == 0 ? 1 : 0;
    const bool two = v->valid[A] && v->valid[B] && A != B;
    if (v->Slots() >= 3 && two && !(in.fill & 11u) && (v->flow_a != v->frame[A] || v->flow_b != v->frame[B])) { // (a new pair: its flow; not for a copy / edge fill)
        v->flow_dirty = true;
        v->flow_ok = false;
        v->flow_a = v->frame[A];
        v->flow_b = v->frame[B];
    }
    const bool edge_fill = (in.fill & 3u) != 0;
    // frame generation's presenter: one captured frame itself (fg_frame), turned to this camera
    int copy_idx = -1;
    if (in.fill & 8u)
        for (int i = 0; i < v->Slots(); ++i)
            if (v->valid[i] && v->frame[i] == in.fg_frame) copy_idx = i;
    if (edge_fill) v->flow_dirty = false; // edge fill: the newest frame through a wider fov
    if (v->flow_dirty && two && copy_idx < 0) {
        v->flow_dirty = false;
        const Quat d = Normalize(Mul(Conj(v->q[A]), v->q[B]));
        const float angle = 2.f * std::acos(std::min(1.f, std::fabs(d.w)));
        v->cut = angle > 0.6f; // > ~35 deg between two frames: a cut, teleport or recentre
        // the brightness of B against A, seen through the same directions (fades, flashes, a
        // pause menu's dim, auto exposure): matching and blending compare A brought to B's
        // brightness, and a pixel taken from one frame alone gets the brightness of this moment
        v->gain_ok = false;
        if (fg_gain_ && !v->cut) {
            if (!v->gain) v->gain = FgTexture(device_, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT);
            if (v->gain) {
                bind();
                FgConstants gc{};
                gc.size[0] = v->w; gc.size[1] = v->h;
                gc.mode[0] = v->encoded ? 1u : 0u;
                Tan(v->fov[A], gc.tan_a); Tan(v->fov[B], gc.tan_b);
                Matrix(v->q[A], v->q[B], gc.mba);
                dispatch(fg_gain_, gc, {v->hist[A], v->hist[B]}, {v->hf, v->hf}, {v->gain}, {DXGI_FORMAT_R32G32B32A32_FLOAT}, 1, 1);
                v->gain_ok = true;
            }
        }
        // (DLSS Gen is made from this flow too; unavailable, it is FidelityFX)
        const bool need_flow = !v->cut;
        v->dg_ok = false; // (a new pair: the last middle frame is for the pair before - never shown for this one)
        v->cutq_ok = false;
        v->turn_c_ok = v->turn_m_ok = false;
        if (need_flow) {
            bind();
            FgConstants f{};
            f.size[0] = v->w; f.size[1] = v->h;
            f.mode[0] = v->encoded ? 1u : 0u;
            Tan(v->fov[A], f.tan_a); Tan(v->fov[B], f.tan_b); Tan(v->fov[B], f.tan_t);
            Matrix(v->q[A], v->q[B], f.mba);
            Matrix(v->q[B], v->q[A], f.mab);
            Matrix(v->q[A], v->q[A], f.mta);
            f.size[2] = v->lw[0]; f.size[3] = v->lh[0];
            const bool timing = !own && nvof_state_ > 0 && fg_ts_ && fg_ts_rb_;
            if (timing) list->EndQuery(fg_ts_, D3D12_QUERY_TYPE_TIMESTAMP, slot * 4 + 0);
            dispatch(fg_luma_, f, {v->hist[A], v->hist[B]}, {v->hf, v->hf}, {v->lum_a[0], v->lum_b[0]}, {R16, R16}, g8(v->lw[0]), g8(v->lh[0]));
            // ---- NVIDIA hardware optical flow (engine_nvof.inc): the optical flow engine makes the
            // motion; the shader cores stay free for the game. Checked against the shader flow first
            // (both run then) and every 90th pair after; until trusted, the shader flow is used.
            HwFlowView* hv = NvofWanted(*v) ? NvofEnsure(*v, s.fg_nv_preset) : nullptr;
            bool hw_ok = false, hw_check = false; // (no check against the shader flow since 4.6.0 - OFXR's way)
            if (hv) {
                ++nvof_pairs_;
                {
                    const DXGI_FORMAT R8 = DXGI_FORMAT_R8_UNORM, I16 = DXGI_FORMAT_R16G16_SINT;
                    FgConstants o = f;
                    o.size[2] = hv->w; o.size[3] = hv->h;
                    barrier(hv->in[0], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    barrier(hv->in[1], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    // (the eyes' own history at OFXR's calculation scale, B turned into A's camera)
                    dispatch(fg_ofluma_, o, {v->hist[A], v->hist[B]}, {v->hf, v->hf}, {hv->in[0], hv->in[1]}, {R8, R8}, g8(hv->w), g8(hv->h));
                    barrier(hv->in[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                    barrier(hv->in[1], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                    // this list goes now (the engine reads its inputs); the pair's other work follows in
                    // this ring slot's second list, after the queue waited for the flows
                    list->Close();
                    ID3D12CommandList* first[] = {list};
                    queue_->ExecuteCommandLists(1, first);
                    queue_->Signal(nvof_ready_, ++nvof_ready_v_);
                    hw_ok = NvofExecute(hv);
                    list = list2_[slot];
                    alloc2_[slot]->Reset();
                    list->Reset(alloc2_[slot], nullptr);
                    bind();
                    if (hw_ok) {
                        barrier(hv->fwd, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        barrier(hv->bwd, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        const int ofl = v->final_level;
                        FgConstants oc{};
                        oc.size[0] = hv->w; oc.size[1] = hv->h; oc.size[2] = v->lw[ofl]; oc.size[3] = v->lh[ofl];
                        oc.mode[0] = hv->grid; oc.mode[1] = hv->ow; oc.mode[2] = hv->oh;
                        oc.params[0] = nvof_scale_;
                        dispatch(fg_ofout_, oc, {hv->fwd, hv->bwd}, {I16, I16}, {hw_check ? hv->vflow : v->flow_m}, {F16}, g8(v->lw[ofl]),
                                 g8(v->lh[ofl]));
                        barrier(hv->fwd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                        barrier(hv->bwd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                        if (timing) list->EndQuery(fg_ts_, D3D12_QUERY_TYPE_TIMESTAMP, slot * 4 + 1);
                        NVR_LOG_ONCE("framegen: frames made from NVIDIA Optical Flow (%s preset, %d %% calculation scale)",
                                     s.fg_nv_preset >= 2 ? "Slow" : s.fg_nv_preset == 1 ? "Medium" : "Fast", s.fg_nv_scale);
                    }
                }
            }
            const bool shader_flow = !hw_ok;
            v->flow_hw = hw_ok;
            for (int l = 1; l < v->levels && shader_flow; ++l) {
                f.size[2] = v->lw[l]; f.size[3] = v->lh[l];
                dispatch(fg_down_, f, {v->lum_a[l - 1], v->lum_b[l - 1]}, {R16, R16}, {v->lum_a[l], v->lum_b[l]}, {R16, R16},
                         g8(v->lw[l]), g8(v->lh[l]));
            }
            for (int l = v->levels - 1; l >= v->final_level && shader_flow; --l) {
                f.size[2] = v->lw[l]; f.size[3] = v->lh[l];
                f.mode[1] = (uint32_t)l;
                f.mode[2] = (l == v->levels - 1 ? 16u : 0u) | (s.fg_hud_protect ? 2u : 0u) | (l == v->final_level ? 128u : 0u);
                f.mode[3] = (uint32_t)(v->levels - 1); // (the global motion is in the coarsest level's pixels)
                ID3D12Resource* coarse = l + 1 < v->levels ? v->flow[l + 1] : nullptr;
                // (the whole view's motion: worked out once from the coarsest level, 4.6.6 - else that level itself)
                ID3D12Resource* glob = l + 1 < v->levels ? (v->turn_c_ok ? v->turn_c : v->flow[v->levels - 1]) : nullptr;
                dispatch(fg_flow_, f, {v->lum_a[l], v->lum_b[l], coarse, glob, nullptr, nullptr, v->gain_ok ? v->gain : nullptr},
                         {R16, R16, F16, glob == v->turn_c ? F32 : F16, F16, F16, F32}, {v->flow[l]}, {F16}, g8(v->lw[l]),
                         g8(v->lh[l]));
                if (l == v->levels - 1 && v->levels > 1 && fg_turn_) {
                    if (!v->turn_c) v->turn_c = FgTexture(device_, 1, 1, F32);
                    if (v->turn_c) {
                        dispatch(fg_turn_, f, {v->flow[l]}, {F16}, {v->turn_c}, {F32}, 1, 1);
                        v->turn_c_ok = true;
                    }
                }
            }
            const int fl = v->final_level;
            f.size[2] = v->lw[fl]; f.size[3] = v->lh[fl];
            if (shader_flow) {
                dispatch(fg_median_, f, {v->flow[fl]}, {F16}, {v->flow_m}, {F16}, g8(v->lw[fl]), g8(v->lh[fl]));
                if (timing) list->EndQuery(fg_ts_, D3D12_QUERY_TYPE_TIMESTAMP, slot * 4 + 2);
            }
            if (hw_ok && hw_check) {
                // the check: both flows of this pair compared on the GPU, read back a few frames later
                dispatch(fg_ofcheck_, f, {v->flow_m, hv->vflow, v->lum_a[v->final_level], v->lum_b[v->final_level]}, {F16, F16, R16, R16}, {hv->check},
                         {DXGI_FORMAT_R32G32B32A32_FLOAT}, 1, 1);
                barrier(hv->check, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION cd{hv->check_rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                cd.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, 2, 1, 1, 256};
                D3D12_TEXTURE_COPY_LOCATION cs{hv->check, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                list->CopyTextureRegion(&cd, 0, 0, 0, &cs, nullptr);
                barrier(hv->check, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                hv->check_pending = true;
                hv->check_ring = ~0ull; // (set to this slot's ring value once it is signalled)
                checked_hw = hv;
            }
            if (timing) {
                // (only what was written this time is resolved)
                fg_ts_kind_[slot] = (uint8_t)((shader_flow ? 1 : 0) | (hw_ok ? 2 : 0));
                list->ResolveQueryData(fg_ts_, D3D12_QUERY_TYPE_TIMESTAMP, slot * 4, 1, fg_ts_rb_, (UINT64)slot * 32);
                if (hw_ok) list->ResolveQueryData(fg_ts_, D3D12_QUERY_TYPE_TIMESTAMP, slot * 4 + 1, 1, fg_ts_rb_, (UINT64)slot * 32 + 8);
                if (shader_flow) list->ResolveQueryData(fg_ts_, D3D12_QUERY_TYPE_TIMESTAMP, slot * 4 + 2, 1, fg_ts_rb_, (UINT64)slot * 32 + 16);
            }
            v->flow_ok = true;
            if (fg_turn_ && v->levels > 0) { // (4.6.6) the whole view's turn for the made frames, once
                if (!v->turn_m) v->turn_m = FgTexture(device_, 1, 1, F32);
                if (v->turn_m) {
                    dispatch(fg_turn_, f, {v->flow_m}, {F16}, {v->turn_m}, {F32}, 1, 1);
                    v->turn_m_ok = true;
                }
            }
            // (4.6.5) is this pair one scene? (a snap turn, a camera cut, a fade to a loading screen: the made
            // frame is the newest frame then - shaders: CutSeen)
            static const float cut_share = [] {
                wchar_t b[16] = {};
                return GetEnvironmentVariableW(L"NVR_TEST_FG_CUTQ", b, 16) ? (float)_wtof(b) : 0.5f; // (tests; 2: never)
            }();
            if (fg_cutq_ && cut_share <= 1.f) {
                if (!v->cutq) v->cutq = FgTexture(device_, 1, 1, R16);
                if (v->cutq) {
                    FgConstants qc{};
                    qc.params[0] = cut_share;
                    dispatch(fg_cutq_, qc, {v->lum_a[0], v->lum_b[0], v->flow_m, nullptr, nullptr, nullptr, v->gain_ok ? v->gain : nullptr},
                             {R16, R16, F16, F16, F16, R16, DXGI_FORMAT_R32G32B32A32_FLOAT}, {v->cutq}, {R16}, 1, 1);
                    v->cutq_ok = true;
                }
            }
        }
    } else if (v->flow_dirty) {
        v->cut = true;
    }
    // ---- DLSS Gen: the network makes frame number dg_want of dg_of between A and B (2x: 1 of 2, half way; 3x / 4x: its
    // multi frame generation, RTX 50) ----
    uint32_t dg_of = in.fg_of >= 2 ? in.fg_of : std::fabs(in.fg_t - 0.5f) < 0.07f ? 2u : 0u;
    uint32_t dg_want = dg_of ? (uint32_t)std::lround(in.fg_t * (float)dg_of) : 0u;
    if (dg_of > 2 && dlssg_multi_ < 0) { // (a card without multi frame generation: the one half way)
        dg_want = dg_want * 2 == dg_of ? 1 : 0;
        dg_of = dg_want ? 2 : 0;
    }
    const bool dg_new = v->dg_a != v->frame[A] || v->dg_b != v->frame[B];
    if (dg_new) { v->dg_ok = false; v->dg_n = v->dg_of = 0; }
    if (s.fg_method == 2 && two && !v->cut && v->flow_ok && copy_idx < 0 && !edge_fill && dg_want >= 1 && dg_want < dg_of && in.fg_t < 1.f &&
        (dg_new || (v->dg_pair_ok && (v->dg_n != dg_want || v->dg_of != dg_of))) && DlssgReady() && dg_in_ && dg_mv_ && dg_out_) {
        const int fl = v->final_level;
        v->dg_ok = false;
        bind();
        part(1);
        const uint32_t fw = v->lw[fl], fh = v->lh[fl];
        const DXGI_FORMAT RGBA8 = DXGI_FORMAT_R8G8B8A8_UNORM, RG16 = DXGI_FORMAT_R16G16_FLOAT, R32 = DXGI_FORMAT_R32_FLOAT;
        // ---- what the network makes: the whole eye; with foveated rendering the whole eye at the outside's resolution and the
        // sharp area at full resolution (one whole picture where the two together would be more work than that)
        struct Want { uint32_t w, h, mw, mh; } want[2] = {{v->w, v->h, fw, fh}, {}};
        int layers = 1;
        const float guard = std::clamp(s.fovea_guard, 0.f, 0.25f);
        if (s.foveated && s.outer_scale < 0.995f && !s.fov_game_off) {
            auto up8 = [](float x, uint32_t most) { return std::min(most, std::max(256u, ((uint32_t)std::ceil(x) + 7u) & ~7u)); };
            const uint32_t iw = up8((s.fovea_width + 2.f * guard) * v->w, v->w), ih = up8((s.fovea_height + 2.f * guard) * v->h, v->h);
            const uint32_t ow = up8(s.outer_scale * v->w, v->w), oh = up8(s.outer_scale * v->h, v->h);
            if ((uint64_t)iw * ih + (uint64_t)ow * oh < (uint64_t)v->w * v->h) {
                layers = 2;
                want[0] = {ow, oh, std::min(fw, ow), std::min(fh, oh)};
                want[1] = {iw, ih, std::max(32u, (uint32_t)((uint64_t)iw * fw / std::max(1u, v->w))), std::max(32u, (uint32_t)((uint64_t)ih * fh / std::max(1u, v->h)))};
            }
        }
        if (layers == 2 && v->dg_layers == 2 && v->dg[0].f && v->dg[1].f) {
            // a slider being dragged: the new sizes once it rests (a feature for every step would make the picture stutter)
            const uint64_t size = (uint64_t)want[0].w << 48 | (uint64_t)want[0].h << 32 | (uint64_t)want[1].w << 16 | want[1].h;
            const ULONGLONG now = GetTickCount64();
            if (size != v->dg_size) { v->dg_size = size; v->dg_size_at = now; }
            if (now - v->dg_size_at < 600)
                for (int li = 0; li < 2; ++li) want[li] = {v->dg[li].w, v->dg[li].h, v->dg[li].mw, v->dg[li].mh};
        }
        if (v->dg_layers != layers) { // foveated rendering switched: the sharp area's picture goes or comes
            if (layers == 1) {
                Retired r;
                DropDgLayer(v->dg[1], r);
                if (!r.objs.empty() || !r.dg_features.empty() || !r.dg_params.empty()) { r.value = RetireMark(); retired_.push_back(std::move(r)); }
            }
            v->dg_layers = layers;
        }
        if (!v->dg_mid) v->dg_mid = FgTexture(device_, v->w, v->h, v->hf);
        bool go = v->dg_mid != nullptr;
        for (int li = 0; li < layers && go; ++li) {
            FgView::DgLayer& l = v->dg[li];
            const Want& n = want[li];
            if ((l.f || l.color) && (l.w != n.w || l.h != n.h || l.mw != n.mw || l.mh != n.mh)) { // another size: a new feature
                Retired r;
                DropDgLayer(l, r);
                r.value = RetireMark();
                retired_.push_back(std::move(r));
            }
            l.w = n.w; l.h = n.h; l.mw = n.mw; l.mh = n.mh;
            if (!l.color) {
                l.color = FgTexture(device_, l.w, l.h, RGBA8);
                l.out = FgTexture(device_, l.w, l.h, RGBA8);
                l.flag_buf = FgBuffer(device_, 256);
                l.flag = FgTexture(device_, 1, 1, RGBA8);
            }
            if (!l.mv) { l.mv = FgTexture(device_, l.mw, l.mh, RG16); l.depth = FgTexture(device_, l.mw, l.mh, R32); }
            go = l.color && l.out && l.mv && l.depth && l.flag_buf && l.flag;
            if (go && !l.f && dlssg_state_ == 1) {
                l.p = dlssg_.Allocate();
                const ngx::Params& P = l.p;
                if (P.raw()) {
                    P.SetU("CreationNodeMask", 1); P.SetU("VisibilityNodeMask", 1);
                    P.SetU("Width", l.w); P.SetU("Height", l.h);
                    P.SetU("DLSSG.BackbufferFormat", (unsigned)RGBA8);
                    P.SetU("DLSSG.InternalWidth", l.mw); P.SetU("DLSSG.InternalHeight", l.mh);
                    P.SetU("DLSSG.DynamicResolution", 0);
                    const ngx::Result cr = dlssg_.Create(list, P, &l.f);
                    Log("framegen: DLSS Gen feature for view %u, %s (%ux%u of %ux%u, motion %ux%u) -> 0x%08X", v->view,
                        li ? "the sharp area" : "the whole eye", l.w, l.h, v->w, v->h, l.mw, l.mh, cr);
                    if (!ngx::Ok(cr) || !l.f) {
                        l.f = nullptr;
                        dlssg_.Destroy(l.p); l.p = ngx::Params();
                        dlssg_state_ = -3; // (tried again in 5 s; FidelityFX makes the frames meanwhile)
                        dlssg_retry_at_ = GetTickCount64() + 5000;
                        snprintf(fg_message_, sizeof fg_message_, "DLSS Gen refused (0x%08X) - FidelityFX instead", cr);
                        Warn("A DLSS Frame Generation nem indult el (0x%08X), addig az FSR készíti a köztes képeket. 5 másodpercenként újrapróbálom.", cr);
                    }
                }
                l.last = 0xFFFFFFFFu;
            }
            go = go && l.f;
        }
        if (go) {
            auto constants = [&](const FgView::DgLayer& l) {
                FgConstants g{};
                g.size[0] = l.w; g.size[1] = l.h; g.size[2] = l.mw; g.size[3] = l.mh;
                g.mode[0] = v->encoded ? 1u : 0u;
                Tan(v->fov[A], g.tan_a); Tan(v->fov[B], g.tan_b); Tan(v->fov[B], g.tan_t);
                Matrix(v->q[B], v->q[A], g.mab);
                memcpy(g.mta, l.rb, sizeof l.rb); memcpy(g.mta + 4, l.ra, sizeof l.ra);
                g.mta[8] = (float)v->w; g.mta[9] = (float)v->h; g.mta[10] = (float)fw; g.mta[11] = (float)fh;
                return g;
            };
            // one run of a layer's network: on the picture and the motion in its textures
            auto evaluate = [&](FgView::DgLayer& l, bool reset, uint32_t count, uint32_t index, bool new_frame) {
                for (ID3D12Resource* r : {l.color, l.mv, l.depth})
                    barrier(r, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                static const float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
                const ngx::Params& P = l.p;
                P.SetRes("DLSSG.Backbuffer", l.color);
                P.SetRes("DLSSG.MVecs", l.mv);
                P.SetRes("DLSSG.Depth", l.depth);
                P.SetRes("DLSSG.OutputInterpolated", l.out);
                for (const char* k : {"DLSSG.HUDLess", "DLSSG.UI", "DLSSG.UIAlpha", "DLSSG.BidirectionalDistortionField", "DLSSG.OutputReal"})
                    P.SetRes(k, nullptr);
                P.SetRes("DLSSG.OutputDisableInterpolation", l.flag_buf); // its own "do not show this one" (a cut it saw)
                P.SetU("DLSSG.MultiFrameCount", count); P.SetU("DLSSG.MultiFrameIndex", index);
                for (const char* k : {"DLSSG.CameraViewToClip", "DLSSG.ClipToCameraView", "DLSSG.ClipToLensClip", "DLSSG.ClipToPrevClip",
                                      "DLSSG.PrevClipToClip"})
                    P.SetP(k, (void*)kIdentity);
                // (the vectors are in uv; NGX wants them scaled to pixels of the motion grid - as OFXR-Bridge
                // measured, pixels handed over with a unit scale cost quality)
                P.SetF("DLSSG.MvecScaleX", (float)l.mw); P.SetF("DLSSG.MvecScaleY", (float)l.mh);
                for (const char* k : {"DLSSG.JitterOffsetX", "DLSSG.JitterOffsetY", "DLSSG.CameraPinholeOffsetX", "DLSSG.CameraPinholeOffsetY",
                                      "DLSSG.CameraPosX", "DLSSG.CameraPosY", "DLSSG.CameraPosZ", "DLSSG.CameraUpX", "DLSSG.CameraUpZ",
                                      "DLSSG.CameraRightY", "DLSSG.CameraRightZ", "DLSSG.CameraFwdX", "DLSSG.CameraFwdY"})
                    P.SetF(k, 0.f);
                P.SetF("DLSSG.CameraUpY", 1.f); P.SetF("DLSSG.CameraRightX", 1.f); P.SetF("DLSSG.CameraFwdZ", 1.f);
                P.SetF("DLSSG.CameraNear", 0.1f); P.SetF("DLSSG.CameraFar", 1000.f);
                P.SetF("DLSSG.CameraFOV", (std::atan(v->fov[B].up) - std::atan(v->fov[B].down)) * l.rb[3] / (float)std::max(1u, v->h)); // vertical, radians
                P.SetF("DLSSG.CameraAspectRatio", (float)l.w / (float)std::max(1u, l.h));
                P.SetU("DLSSG.ColorBuffersHDR", 0); P.SetU("DLSSG.DepthInverted", 0);
                P.SetU("DLSSG.CameraMotionIncluded", 1); P.SetU("DLSSG.Reset", reset ? 1 : 0);
                P.SetU("DLSSG.AutomodeOverrideReset", 0); P.SetU("DLSSG.NotRenderingGameFrames", 0);
                P.SetU("DLSSG.OrthoProjection", 1); P.SetU("DLSSG.MenuDetectionEnabled", 0);
                P.SetU("DLSSG.MvecDilated", 1); // (a dense optical flow: every pixel has its own vector - nothing to dilate)
                auto rect = [&](const char* name, uint32_t w, uint32_t h) {
                    char k[96];
                    snprintf(k, sizeof k, "DLSSG.%sSubrectBaseX", name); P.SetU(k, 0);
                    snprintf(k, sizeof k, "DLSSG.%sSubrectBaseY", name); P.SetU(k, 0);
                    snprintf(k, sizeof k, "DLSSG.%sSubrectWidth", name); P.SetU(k, w);
                    snprintf(k, sizeof k, "DLSSG.%sSubrectHeight", name); P.SetU(k, h);
                };
                rect("MVecs", l.mw, l.mh); rect("Depth", l.mw, l.mh);
                rect("InputBackbuffer", l.w, l.h); rect("OutputInterpolated", l.w, l.h); rect("OutputReal", l.w, l.h);
                if (new_frame) ++l.id;
                P.SetULL("DLSSG.BackbufferFrameID", l.id);
                dlssg_used_at_ = GetTickCount64();
                const ngx::Result er = dlssg_.Evaluate(list, l.f, P);
                bind(); // (the network may leave its own heaps and root signature on the list)
                for (ID3D12Resource* r : {l.color, l.mv, l.depth})
                    barrier(r, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                return er;
            };
            ngx::Result er = (ngx::Result)1;
            bool no_pair = false;
            for (int li = 0; li < layers && ngx::Ok(er); ++li) {
                FgView::DgLayer& l = v->dg[li];
                bool reset = false;
                if (dg_new) {
                    // where the picture is in the eye: the whole of it, or around a point
                    auto place = [&](float x, float y, float r[4]) {
                        r[0] = r[1] = 0.f; r[2] = (float)v->w; r[3] = (float)v->h;
                        if (!li) return;
                        r[0] = std::clamp(std::round(x - 0.5f * l.w), 0.f, (float)(v->w - l.w));
                        r[1] = std::clamp(std::round(y - 0.5f * l.h), 0.f, (float)(v->h - l.h));
                        r[2] = (float)l.w; r[3] = (float)l.h;
                    };
                    reset = l.last != v->frame[A]; // the network's last frame is not A: no pair yet
                    memcpy(l.ra, l.rb, sizeof l.ra);
                    l.ca[0] = v->cu[A] * v->w; l.ca[1] = v->cv[A] * v->h;
                    l.cb[0] = v->cu[B] * v->w; l.cb[1] = v->cv[B] * v->h;
                    if (std::fabs(l.cb[0] - l.ca[0]) > 0.2f * l.w || std::fabs(l.cb[1] - l.ca[1]) > 0.2f * l.h) memcpy(l.ca, l.cb, sizeof l.ca); // (the eyes jumped: there at once)
                    place(l.cb[0], l.cb[1], l.rb);
                    if (reset) memcpy(l.ra, l.rb, sizeof l.ra);
                    const uint32_t small_ = l.w < (uint32_t)l.rb[2] || l.h < (uint32_t)l.rb[3] ? 1u : 0u;
                    if (!reset && li) {
                        // how far the head's turn moved what is at the sharp area's centre (from the newer frame to the older one)
                        float mx = 0.f, my = 0.f;
                        const FovTan &fa = v->fov[A], &fb = v->fov[B];
                        const float u = l.cb[0] / v->w, w = l.cb[1] / v->h;
                        const Vec3 d = Rotate(Conj(v->q[A]), Rotate(v->q[B], Vec3{fb.left + (fb.right - fb.left) * u, fb.up - (fb.up - fb.down) * w, -1.f}));
                        if (d.z < -0.1f) {
                            mx = ((d.x / -d.z - fa.left) / (fa.right - fa.left) - u) * v->w;
                            my = ((fa.up - d.y / -d.z) / (fa.up - fa.down) - w) * v->h;
                        }
                        // What the sharp area shows now must have been in the cut before too. When the eyes jumped or the head turns
                        // quickly it was not: the older frame goes in once more, cut out where the same things were
                        const float gx = 0.5f * std::max(16.f, 0.5f * (l.w - s.fovea_width * v->w)), gy = 0.5f * std::max(16.f, 0.5f * (l.h - s.fovea_height * v->h));
                        if (std::fabs(l.rb[0] + mx - l.ra[0]) > gx || std::fabs(l.rb[1] + my - l.ra[1]) > gy) {
                            const float x = 0.5f * (l.ca[0] + l.cb[0]), y = 0.5f * (l.ca[1] + l.cb[1]);
                            place(x + 0.5f * mx, y + 0.5f * my, l.ra);
                            place(x - 0.5f * mx, y - 0.5f * my, l.rb);
                            float newer[4];
                            memcpy(newer, l.rb, sizeof newer);
                            memcpy(l.rb, l.ra, sizeof newer); // (alone in the network: no motion)
                            FgConstants g = constants(l);
                            g.mode[1] = small_;
                            dispatch(dg_in_, g, {v->hist[A]}, {v->hf}, {l.color}, {RGBA8}, g8(l.w), g8(l.h));
                            g.mode[2] = 32u; // FL_NOMOTION
                            dispatch(dg_mv_, g, {v->flow_m}, {F16}, {l.mv, l.depth}, {RG16, R32}, g8(l.mw), g8(l.mh));
                            er = evaluate(l, true, 1, 1, true);
                            uavb();
                            if (!ngx::Ok(er)) break;
                            memcpy(l.rb, newer, sizeof newer);
                        }
                    }
                    FgConstants g = constants(l);
                    g.mode[1] = small_;
                    dispatch(dg_in_, g, {v->hist[B]}, {v->hf}, {l.color}, {RGBA8}, g8(l.w), g8(l.h));
                    dispatch(dg_mv_, g, {v->flow_m}, {F16}, {l.mv, l.depth}, {RG16, R32}, g8(l.mw), g8(l.mh));
                }
                er = evaluate(l, reset, dg_of - 1, dg_want, dg_new);
                l.last = v->frame[B];
                no_pair |= reset;
                part(2 + li);
                if (layers == 1) part(3);
            }
            v->dg_a = v->frame[A]; v->dg_b = v->frame[B];
            if (dg_new) v->dg_pair_ok = !no_pair;
            if (ngx::Ok(er) && dg_of > 2 && !dlssg_multi_) { dlssg_multi_ = 1; Log("framegen: DLSS Gen makes every frame of %ux", dg_of); }
            if (!ngx::Ok(er) && dg_of > 2 && dlssg_multi_ <= 0) {
                dlssg_multi_ = -1;
                for (auto& l : v->dg) l.last = 0xFFFFFFFFu;
                Log("framegen: DLSS Gen's 3x / 4x is not available on this card (0x%08X) - FidelityFX makes the frames that are not half way", er);
                Warn("A DLSS 3x / 4x képkocka-generálás csak RTX 50-es kártyán megy. Ezen a kártyán az FSR készíti azokat a képeket, 2x-nél a DLSS.");
            } else if (!ngx::Ok(er)) {
                // a failed frame: new features and another try in 2 s, FidelityFX in between
                Log("framegen: DLSS Gen evaluate failed 0x%08X - a new feature in 2 s, FidelityFX meanwhile", er);
                Retired rt;
                for (auto& l : v->dg) DropDgLayer(l, rt);
                rt.value = RetireMark();
                retired_.push_back(std::move(rt));
                dlssg_state_ = -3;
                dlssg_retry_at_ = GetTickCount64() + 2000;
            } else if (!no_pair) {
                uavb();
                for (int li = 0; li < layers; ++li) {
                    // its "interpolation disabled" word into a 1x1 texture the conversion reads
                    FgView::DgLayer& l = v->dg[li];
                    barrier(l.flag_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    barrier(l.flag, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                    D3D12_TEXTURE_COPY_LOCATION fd{l.flag, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                    D3D12_TEXTURE_COPY_LOCATION fs{l.flag_buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                    fs.PlacedFootprint.Footprint = {RGBA8, 1, 1, 1, 256};
                    list->CopyTextureRegion(&fd, 0, 0, 0, &fs, nullptr);
                    barrier(l.flag, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    barrier(l.flag_buf, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
                // the whole eye, the sharp area over it where it is at this moment
                const FgView::DgLayer &o = v->dg[0], &i = v->dg[1];
                FgConstants g = constants(o);
                g.size[0] = v->w; g.size[1] = v->h;
                g.mode[1] = (o.w != v->w || o.h != v->h ? 1u : 0u) | (layers == 2 ? 2u : 0u);
                if (layers == 2) {
                    const float at = (float)dg_want / (float)dg_of;
                    for (int k = 0; k < 4; ++k) g.mta[k] = i.ra[k] + (i.rb[k] - i.ra[k]) * at;
                    for (int k = 0; k < 2; ++k) g.mta[4 + k] = i.ca[k] + (i.cb[k] - i.ca[k]) * at;
                    g.mta[6] = std::max(1.f, 0.5f * s.fovea_width * v->w); g.mta[7] = std::max(1.f, 0.5f * s.fovea_height * v->h);
                    // (the guard band around it fades out: at its very edge the network knows least)
                    g.params[0] = 1.f + 0.7f * guard / std::max(0.05f, 0.5f * std::max(s.fovea_width, s.fovea_height));
                    g.params[1] = at;
                    memcpy(g.mba, i.ra, sizeof i.ra); memcpy(g.mba + 4, i.rb, sizeof i.rb);
                    dispatch(dg_out_, g, {o.out, o.flag, v->hist[B], i.out, i.flag, o.mv}, {RGBA8, RGBA8, v->hf, RGBA8, RGBA8, RG16}, {v->dg_mid}, {v->hf}, g8(v->w), g8(v->h));
                } else dispatch(dg_out_, g, {o.out, o.flag, v->hist[B]}, {RGBA8, RGBA8, v->hf}, {v->dg_mid}, {v->hf}, g8(v->w), g8(v->h));
                part(4);
                v->dg_ok = true;
                v->dg_n = dg_want; v->dg_of = dg_of;
            }
        }
    }

    float t = std::clamp(in.fg_t, 0.f, 2.f);
    // DLSS Gen's frame, turned to this frame's camera; without it (an older card, its DLL missing, any moment
    // between two frames): by optical flow
    const bool use_dg = !edge_fill && copy_idx < 0 && s.fg_method == 2 && dlssg_state_ == 1 && two && !v->cut && v->dg_ok && v->flow_ok &&
                        v->dg_a == v->frame[A] && v->dg_b == v->frame[B] && dg_want && v->dg_n == dg_want && v->dg_of == dg_of && t <= 1.f;
    if (use_dg) t = (float)dg_want / (float)dg_of;
    FgConstants c{};
    c.size[0] = in.eye_w; c.size[1] = in.eye_h;
    c.mode[0] = v->encoded ? 1u : 0u;
    const int a_idx = two ? A : B;
    Tan(v->fov[a_idx], c.tan_a); Tan(v->fov[B], c.tan_b);
    Tan(FovUsable(in.fov) ? in.fov : v->fov[B], c.tan_t);
    const Quat qt = in.has_pose ? in.orientation : (two ? Slerp(v->q[A], v->q[B], t) : v->q[B]);
    Matrix(v->q[a_idx], v->q[B], c.mba);
    Matrix(qt, v->q[a_idx], c.mta);
    Matrix(v->q[B], v->q[a_idx], c.mab);
    uint32_t flags = 0;
    const bool extra = s.fg_latency == 1 && t > 1.f;
    if (copy_idx >= 0) {
        flags |= 64u;
        c.mode[3] = 0;
        Tan(v->fov[copy_idx], c.tan_a);
        Matrix(qt, v->q[copy_idx], c.mta);
    } else if (edge_fill) {
        flags |= 64u;
        c.mode[3] = std::clamp(in.fill & 3u, 1u, 3u) | (in.fill & 16u); // mode; 16: a ring (transparent inside)
        Tan(v->fov[B], c.tan_a);
        Matrix(qt, v->q[B], c.mta);
        // (4.6.3) the rim is newer than the inside: what the fill reads deeper than the rim, it reads through
        // the camera of the last whole capture (MAB / TanB: the rim's camera -> that one)
        const float dqn = v->deep_q.x * v->deep_q.x + v->deep_q.y * v->deep_q.y + v->deep_q.z * v->deep_q.z + v->deep_q.w * v->deep_q.w;
        if (v->rim_only && FovUsable(v->deep_fov) && dqn > 0.9f && dqn < 1.1f) {
            c.mode[3] |= 32u;
            Tan(v->deep_fov, c.tan_b);
            Matrix(v->q[B], v->deep_q, c.mab);
        }
    } else if (use_dg) {
        flags |= 64u | 32768u; // (FL_DGCUT: over a cut the newest frame, through MAB / TanB)
        // (4.6.8) read where DLSS Gen's straight-line midpoint put each point: half way between A and B (the shader)
        Tan(v->fov[A], c.tan_a);
        Matrix(qt, v->q[A], c.mta);
        Tan(v->fov[B], c.tan_b);
        Matrix(qt, v->q[B], c.mab);
    } else if (two && t < 0.002f) flags |= 64u;             // the older frame itself (AER mode: that eye's real frame)
    else if (!two || v->cut) flags |= 32u;                  // rotation only
    else if (extra) {
        if (v->flow_ok) flags |= 8u; else flags |= 32u;
    } else if (!v->flow_ok) {
        flags |= 32u;
    }
    {
        const int fl = v->final_level;
        c.params[1] = (float)v->lw[fl]; c.params[2] = (float)v->lh[fl];
    }
    c.params[0] = t;
    c.params[3] = 0.35f;
    if (selftest_ && (flags & 8u)) { wchar_t xd[4] = {}; if (GetEnvironmentVariableW(L"NVR_TEST_FG_XDEBUG", xd, 4)) flags |= 1024u; }
    if (s.fg_hud_protect && !(in.fill & 11u)) flags |= 2u; // generate: the pixel fixed on the screen is a candidate too (HUD)
    c.mode[2] = flags;
    ID3D12Resource* target = e->rt_out ? e->stage : e->out;
    const DXGI_FORMAT tf = e->rt_out ? F16 : ToDxgi(e->fmt);
    if (!e->rt_out) barrier(e->out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // the whole view's median motion (T3), in the coarsest level's pixels
    const bool glob = v->flow_ok && v->levels > 0;
    c.size[2] = glob ? v->lw[v->levels - 1] : 0; c.size[3] = glob ? v->lh[v->levels - 1] : 0;
    // extrapolation: what arrives where at this moment first (FgXGather), so each pixel also gets the
    // motion of something coming from far away (without that pass, the generate pass searches nearby)
    ID3D12Resource* xarr = nullptr;
    const bool xpass = (flags & 8u) && fg_extrap_; // (extrapolation's own pass; without it, the simple one in FgGenerate)
    if (xpass && v->flow_ok && fg_xgather_) {
        const uint32_t gw = v->lw[v->final_level], gh = v->lh[v->final_level];
        const uint32_t k = 4, cw = std::max(1u, (gw + k - 1) / k), ch = std::max(1u, (gh + k - 1) / k);
        if (v->xw != cw || v->xh != ch || !v->xf) {
            if (v->xf) { Retired r; r.objs.push_back(v->xf); r.value = RetireMark(); retired_.push_back(std::move(r)); }
            v->xf = FgTexture(device_, cw, ch, F16);
            v->xw = cw; v->xh = ch;
        }
        if (v->xf) {
            FgConstants xc{};
            xc.size[0] = cw; xc.size[1] = ch; xc.size[2] = gw; xc.size[3] = gh;
            xc.mode[0] = k;
            xc.mode[1] = 8; // (search radius in cells: 32 flow cells - for s = 0.5, a motion of 64 flow cells per game frame)
            xc.params[0] = t - 1.f;
            dispatch(fg_xgather_, xc, {v->flow_m}, {F16}, {v->xf}, {F16}, g8(cw), g8(ch));
            xarr = v->xf;
            flags |= 512u;
            c.mode[2] = flags;
        }
    }
    // (4.6.0) the frame in between as OFXR-Bridge makes it (FgOfxr) - not edge fill, a copy, DLSS Gen's
    // frame or extrapolation, which keep their own passes
    // As OFXR-Bridge: the stationary-patch test belongs to its NVIDIA Fast route; a scene cut or the first pair
    // shows the newest frame.
    const bool ofxr = !xpass && fg_ofxr_ && !(flags & (8u | 64u));
    if (ofxr) {
        if (v->flow_hw && s.fg_bidir) flags |= 2048u;                // FL_BIDIR (as OFXR: NVIDIA's flow only)
        if (v->flow_hw && s.fg_nv_preset == 0) flags |= 4096u;       // FL_FASTPATCH
        if (!two || v->cut) flags |= 8192u;                          // FL_CUT
        if (v->flow_hw && two && v->gain_ok && fg_ofxrg_) flags |= 16384u; // FL_GAIN: FgOfxrGain
        c.mode[2] = flags;
    }
    const bool turn1 = glob && v->turn_m_ok && v->turn_m; // (T3: the whole view's turn, worked out once - 4.6.6)
    // (4.6.3) a captured frame wanted through its own camera at its own size: the pixels themselves
    bool exact_copy = false;
    if (copy_idx >= 0 && fg_copy_ && v->hist[copy_idx]) {
        const D3D12_RESOURCE_DESC hd = v->hist[copy_idx]->GetDesc();
        const Quat& a = v->q[copy_idx];
        const FovTan& fa = v->fov[copy_idx];
        const FovTan ft = FovUsable(in.fov) ? in.fov : fa;
        const float sg = a.x * qt.x + a.y * qt.y + a.z * qt.z + a.w * qt.w < 0 ? -1.f : 1.f; // (q and -q: one rotation)
        const float dq = std::max(std::max(std::fabs(a.x - sg * qt.x), std::fabs(a.y - sg * qt.y)), std::max(std::fabs(a.z - sg * qt.z), std::fabs(a.w - sg * qt.w)));
        exact_copy = hd.Width == in.eye_w && hd.Height == in.eye_h && dq < 2e-6f && std::fabs(fa.left - ft.left) < 1e-6f &&
                     std::fabs(fa.right - ft.right) < 1e-6f && std::fabs(fa.up - ft.up) < 1e-6f && std::fabs(fa.down - ft.down) < 1e-6f;
    }
    if (exact_copy) {
        dispatch(fg_copy_, c, {v->hist[copy_idx]}, {v->hf}, {target}, {tf}, g8(in.eye_w), g8(in.eye_h));
    } else if (edge_fill && fg_fill_) {
        // (4.6.3) edge fill's own pass; its blur from the two blurred copies made at the capture
        const bool lv = v->fill_l1 && v->fill_l2 && fg_filldown_;
        if (lv) c.mode[3] |= 64u | (v->fill_sm ? 128u : 0u);
        dispatch(fg_fill_, c, {v->hist[B], nullptr, lv ? v->fill_l1 : nullptr, lv ? v->fill_l2 : nullptr}, {v->hf, F16, F16, F16}, {target}, {tf},
                 g8(in.eye_w), g8(in.eye_h));
    } else
    dispatch(xpass ? fg_extrap_ : ofxr ? ((flags & 16384u) ? fg_ofxrg_ : fg_ofxr_) : fg_generate_, c, {use_dg ? v->dg_mid : copy_idx >= 0 ? v->hist[copy_idx] : edge_fill ? v->hist[B] : v->hist[a_idx], v->hist[B], v->flow_ok ? v->flow_m : nullptr, glob ? (turn1 ? v->turn_m : v->flow[v->levels - 1]) : nullptr, use_dg && !xarr ? v->hist[A] : xarr,
                               two && v->flow_ok && v->cutq_ok && copy_idx < 0 && !edge_fill ? v->cutq : nullptr,
                               two && v->gain_ok && copy_idx < 0 && !edge_fill ? v->gain : nullptr},
             {v->hf, v->hf, F16, turn1 ? F32 : F16, use_dg && !xarr ? v->hf : F16, R16, DXGI_FORMAT_R32G32B32A32_FLOAT}, {target}, {tf}, g8(in.eye_w), g8(in.eye_h));
    if (e->rt_out) {
        // formats without typed UAV stores: the store pass (render target)
        list->SetDescriptorHeaps(1, &heap_);
        const D3D12_GPU_DESCRIPTOR_HANDLE gbase = heap_->GetGPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE st = gbase;
        st.ptr += (UINT64)(e->desc_base + 21) * desc_size_;
        barrier(e->stage, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        barrier(e->out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        // (4.6.5) the eye's own render target: its descriptor block's number. This said "/ 64" - what a block
        // was before the post effects got their descriptors (160 since, now kDescPerEye) - so only the very
        // first eye made in a session got its own; for every other one the made frame (or the edge fill) was
        // drawn into another eye's image, or nowhere, in games whose eye format takes no compute writes
        // (BGRA and others): a stale image shown as the "made" frame, the eyes out of step.
        static const bool old_slot = GetEnvironmentVariableW(L"NVR_TEST_FG_RT_OLD", nullptr, 0) > 0; // (tests: as before 4.6.5)
        rtv.ptr += (SIZE_T)(e->desc_base / (old_slot ? 64 : kDescPerEye)) * rtv_size_;
        list->SetGraphicsRootSignature(root_gfx_);
        list->SetPipelineState(pso_store_[e->out->GetDesc().Format]);
        list->SetGraphicsRootDescriptorTable(0, st);
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT vp{0, 0, (float)e->w, (float)e->h, 0, 1};
        D3D12_RECT sc{0, 0, (LONG)e->w, (LONG)e->h};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &sc);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);
        barrier(e->out, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
        barrier(e->stage, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    } else {
        barrier(e->out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    }
    if (part_mask == (1u << (kFgParts - 1)) - 1u) {
        part(kFgParts - 1);
        list->ResolveQueryData(fg_parts_, D3D12_QUERY_TYPE_TIMESTAMP, (UINT)(slot * kFgParts), kFgParts, fg_parts_rb_, (UINT64)slot * kFgParts * 8);
        fg_parts_used_[slot] = part_mask;
    }
    ok = SUCCEEDED(list->Close());
    if (own) { // after the captures it reads (finished long ago, as a rule)
        // (a captured frame shown as it is: that one only - the newest may still be waiting for DLSS 5)
        uint64_t after = v->gen_ring;
        if (copy_idx >= 0) after = std::max(after, v->cap_ring[copy_idx]);
        else for (int i : {A, B}) if (i >= 0) after = std::max(after, v->cap_ring[i]);
        if (after) fg_queue_->Wait(ring_fence_, after);
    }
    if (ok) {
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
    }
    if (e->fence) queue->Signal(e->fence, plan.done_value);
    if (own) {
        fg_ring_value_[slot] = ++fg_counter_;
        v->made_own = fg_counter_;
        fg_queue_->Signal(fg_fence_, fg_counter_);
        if (CheckLostLocked()) return false;
    } else {
        if (CheckLostLocked()) return false;
        ring_value_[slot] = ++ring_counter_;
        queue_->Signal(ring_fence_, ring_value_[slot]);
        ring_has_query_[slot] = false;
        v->gen_ring = ring_value_[slot];
    }
    if (checked_hw) checked_hw->check_ring = ring_value_[slot];
    if (edge_fill) { ++fill_made_; return ok; }
    if (copy_idx >= 0) return ok;
    ++fg_generated_;
    fg_last_mode_ = use_dg ? 3 : (flags & 32u) ? 0 : 1;
    return ok;
}

void Engine::FgCollect() {
    const ULONGLONG now = GetTickCount64();
    for (auto it = fg_views_.begin(); it != fg_views_.end();) {
        if (now - (*it)->last_used > 5000) {
            FgRelease(**it, true);
            delete *it;
            it = fg_views_.erase(it);
        } else ++it;
    }
}

} // namespace nvr

namespace nvr {

// ---------------------------------------------------------------------------
// self-test: a moving object in front of a still background, with the head
// turning between the two frames. The frame made at t = 0.5 is compared with
// the scene rendered at that moment, and with what a plain blend or a
// repeated frame would show.
// ---------------------------------------------------------------------------
std::string Engine::FgSelfTest(bool* ok) {
    if (ok) *ok = false;
    LUID luid{};
    if (!DefaultAdapterLuid(luid)) return "No GPU adapter found";
    Engine* e = ForAdapter(luid);
    if (!e) return "The D3D12 engine could not start on this GPU (see logs)";
    return e->RunFgSelfTest(ok);
}

bool Engine::FgPrepare(int ms) {
    static Engine* e = [] { // (looked up once: as a game frame, which has its engine already)
        LUID luid{};
        return DefaultAdapterLuid(luid) ? ForAdapter(luid) : nullptr;
    }();
    if (!e) return false;
    for (int t = 0;; t += 20) {
        if (e->FgInit()) return true;
        if (e->fg_init_state_.load() < 0 || t >= ms) return false;
        Sleep(20);
    }
}

std::string Engine::RunFgSelfTest(bool* ok) {
    // (NVR_TEST_BENCH: a larger frame, and the fill's passes timed below)
    const int bench_n = [] { wchar_t b[16] = {}; return GetEnvironmentVariableW(L"NVR_TEST_BENCH", b, 16) ? std::clamp(_wtoi(b), 1, 200) : 0; }();
    // NVR_TEST_FG_SIZE="w h": the picture's size; NVR_TEST_FG_DETAIL=<n>: a fine pattern, n radians per radian of view;
    // NVR_TEST_FG_FOV="w h outside": foveated rendering's sharp area and the outside's resolution (shares);
    // NVR_TEST_FG_GAZE="ua va ub vb": where the eye looks in the two frames
    auto numbers = [](const wchar_t* name, float* f, int n) {
        wchar_t b[96] = {};
        if (!GetEnvironmentVariableW(name, b, 96)) return false;
        const wchar_t* p = b;
        for (int i = 0; i < n; ++i) { wchar_t* e = nullptr; f[i] = (float)wcstod(p, &e); if (e == p) return false; p = e; }
        return true;
    };
    float t_size[2] = {}, t_fov[3] = {}, t_gaze[4] = {}, t_detail = 0.f;
    const bool sized = numbers(L"NVR_TEST_FG_SIZE", t_size, 2), t_foveated = numbers(L"NVR_TEST_FG_FOV", t_fov, 3), t_eyes = numbers(L"NVR_TEST_FG_GAZE", t_gaze, 4);
    numbers(L"NVR_TEST_FG_DETAIL", &t_detail, 1);
    const uint32_t W = sized ? std::clamp((uint32_t)t_size[0], 256u, 4096u) & ~7u : bench_n ? 1344 : 384,
                   H = sized ? std::clamp((uint32_t)t_size[1], 256u, 4096u) & ~7u : bench_n ? 1120 : 320;
    int fill_test = 0; // edge fill (NVR_TEST_FILL=1..3): the newest frame through a wider fov
    Settings saved;
    int rt_blocks = -1;
    bool rt_saved = false;
    std::vector<int> rt_marked;
    {
        std::lock_guard<std::mutex> l(mutex_);
        saved = settings_;
        wchar_t b[16] = {};
        settings_.fg_method = GetEnvironmentVariableW(L"NVR_TEST_FG_METHOD", b, 16) ? _wtoi(b) : 0;
        wchar_t dg[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"NVR_TEST_DLSSG_DLL", dg, MAX_PATH)) settings_.dlssg_dll = dg;
        fill_test = GetEnvironmentVariableW(L"NVR_TEST_FILL", b, 16) ? std::clamp(_wtoi(b), 0, 3) : 0;
        settings_.fg_quality = GetEnvironmentVariableW(L"NVR_TEST_FG_QUALITY", b, 16) ? std::clamp(_wtoi(b), 0, 3) : 2;
        settings_.foveated = t_foveated;
        if (t_foveated) {
            settings_.fovea_width = t_fov[0]; settings_.fovea_height = t_fov[1]; settings_.outer_scale = t_fov[2];
            settings_.offset_x = settings_.offset_y = 0.f;
            settings_.center = t_eyes ? CenterMode::EyeTracking : CenterMode::Fixed;
        }
        settings_.fg_latency = GetEnvironmentVariableW(L"NVR_TEST_FG_LATENCY", b, 16) ? std::clamp(_wtoi(b), 0, 1) : 0;
        settings_.fg_hud_protect = GetEnvironmentVariableW(L"NVR_TEST_FG_HUD", b, 16) ? _wtoi(b) != 0 : true;
        selftest_ = true;
        // (NVR_TEST_FG_RT=<n>: an eye format without compute writes - the made frame goes through
        // the render-target pass - and n eyes made before it, as in a game where DLSS 5's eyes come first)
        rt_blocks = GetEnvironmentVariableW(L"NVR_TEST_FG_RT", b, 16) ? std::clamp(_wtoi(b), 0, 8) : -1;
        if (rt_blocks >= 0) {
            rt_saved = force_rt_out_;
            force_rt_out_ = true;
            for (int i = 0; i < rt_blocks && i < (int)desc_used_.size(); ++i)
                if (!desc_used_[i]) { desc_used_[i] = true; rt_marked.push_back(i); }
        }
    }
    auto restore = [&]() {
        std::lock_guard<std::mutex> l(mutex_);
        for (uint64_t k : {0xF6C0ull, 0xF6C1ull})
            for (auto it = eyes_.begin(); it != eyes_.end(); ++it)
                if ((*it)->key == k) { ReleaseEyeResources(**it); if ((*it)->fence) (*it)->fence->Release(); if ((*it)->hfence) CloseHandle((*it)->hfence); eyes_.erase(it); break; }
        for (auto it = fg_views_.begin(); it != fg_views_.end(); ++it)
            if ((*it)->view == 0xF6 || (*it)->view == kFillView) { FgRelease(**it, true); delete *it; fg_views_.erase(it); break; }
        settings_ = saved;
        selftest_ = false;
        if (rt_blocks >= 0) force_rt_out_ = rt_saved;
        for (int i : rt_marked) desc_used_[i] = false;
        rt_marked.clear();
    };
    const FovTan fov{-0.9f, 0.9f, 0.75f, -0.75f};
    // Scenes (NVR_TEST_FG_SCENE): 0 a head turn and a box moving on its own;
    // 1 a stick turn - the game's camera turns 20 degrees between two frames while the head
    // stays still (the whole world sweeps across the image), with a screen-fixed HUD strip.
    wchar_t sb[8] = {};
    const int scene = GetEnvironmentVariableW(L"NVR_TEST_FG_SCENE", sb, 8) ? _wtoi(sb) : 0;
    float world = 0.f; // the game camera's own turn (the stick), radians
    float bright = 1.f; // scene 6: a fade (the whole picture darkens between the frames: a pause menu's dim, a fade out)
    float cam_x = 0.f, cam_z = 0.f; // scene 5: the head's position (metres): walking / leaning - parallax
    // the world: a background on the sphere of directions, and a box that moves
    auto render = [&](float yaw, float obj, std::vector<uint8_t>& img) {
        img.assign((size_t)W * H * 4, 255);
        const Quat q = Normalize(Quat{0, std::sin(yaw / 2), 0, std::cos(yaw / 2)});
        auto rows = [&](uint32_t y0, uint32_t step) {
        for (uint32_t y = y0; y < H; y += step)
            for (uint32_t x = 0; x < W; ++x) {
                const float u = (x + 0.5f) / W, v = (y + 0.5f) / H;
                const Vec3 d = Rotate(q, Vec3{fov.left + (fov.right - fov.left) * u, fov.up - (fov.up - fov.down) * v, -1.f});
                const float az = std::atan2(d.x, -d.z) + world, el = std::atan2(d.y, std::sqrt(d.x * d.x + d.z * d.z));
                float r = 0.5f + 0.35f * std::sin(az * 23.f) * std::cos(el * 17.f);
                float g = 0.5f + 0.35f * std::sin(az * 11.f + el * 29.f);
                float bl = 0.45f + 0.3f * std::cos((az - el) * 37.f);
                if (scene == 5 && d.y < -0.02f) { // a textured floor 1.6 m below the eyes: every row moves differently
                    const float t = -1.6f / d.y, px = cam_x + t * d.x, pz = cam_z + t * d.z;
                    const float k = std::exp(-t / 5.f); // (detail fades with distance like a mip: no moire at the horizon)
                    r = 0.45f + k * (0.25f * std::sin(px * 9.1f) * std::sin(pz * 7.3f) + 0.1f * std::sin(px * 31.f + pz * 17.f));
                    g = 0.42f + k * 0.22f * std::cos(px * 5.3f - pz * 11.9f);
                    bl = 0.38f + k * 0.18f * std::sin(px * 13.7f + pz * 3.1f + 1.f);
                }
                if (scene == 1 || scene == 4 || scene == 9) { // scenery without a short repeat (like a real one): structure at every scale
                    r = 0.5f + 0.22f * std::sin(az * 3.7f + 1.3f) * std::cos(el * 2.9f) + 0.14f * std::sin(az * 13.3f - el * 7.1f + 0.4f) +
                        0.08f * std::sin(az * 41.9f + el * 23.7f);
                    g = 0.5f + 0.2f * std::cos(az * 5.3f - el * 4.1f) + 0.15f * std::sin(az * 17.9f + el * 9.7f + 2.f) + 0.07f * std::cos(az * 53.1f);
                    bl = 0.45f + 0.18f * std::sin(az * 2.3f + el * 6.7f + 0.7f) + 0.12f * std::cos(az * 29.3f - el * 19.1f);
                }
                if (t_detail > 0) { const float f = 0.16f * std::sin(az * t_detail) * std::sin(el * t_detail); r += f; g += f; bl += f; }
                // the moving box (in the view's own angles: an object the head does not move)
                float bx = az - obj, by = el;
                if (scene == 5) { // a pillar 1.2 m ahead: parallax against the floor and the far scenery
                    const float zx = 0.25f - cam_x, zz = -1.2f - cam_z; // its centre relative to the head
                    bx = az - (std::atan2(zx, -zz) + world);
                    by = el + 0.05f;
                }
                if (std::fabs(bx) < 0.18f && std::fabs(by) < 0.15f) { // a textured crate
                    r = 0.55f + 0.3f * std::sin(bx * 31.f + 1.f) * std::sin(by * 23.f);
                    g = 0.35f + 0.25f * std::sin(bx * 13.f - by * 41.f);
                    bl = 0.15f + 0.1f * std::cos(bx * 57.f);
                    if (std::fabs(bx) > 0.16f || std::fabs(by) > 0.13f) r = g = bl = 0.08f; // its frame
                }
                if ((scene == 1 || scene == 4 || scene == 9) && v > 0.80f && v < 0.88f && u > 0.3f && u < 0.7f) { // the HUD: fixed on the screen
                    const bool stroke = ((int)(u * 160.f) % 3 == 0) || v < 0.81f || v > 0.87f;
                    r = g = bl = stroke ? 0.95f : 0.12f;
                }
                r *= bright; g *= bright; bl *= bright;
                uint8_t* p = &img[((size_t)y * W + x) * 4];
                p[0] = (uint8_t)std::lround(std::clamp(r, 0.f, 1.f) * 255);
                p[1] = (uint8_t)std::lround(std::clamp(g, 0.f, 1.f) * 255);
                p[2] = (uint8_t)std::lround(std::clamp(bl, 0.f, 1.f) * 255);
            }
        };
        std::vector<std::thread> th;
        for (uint32_t i = 1; i < 4; ++i) th.emplace_back(rows, i, 4u);
        rows(0, 4u);
        for (auto& x : th) x.join();
    };
    // scene 2: looking around fast - a 12 deg head turn between two game frames (a quick glance at
    // 45 fps), the box moving 7 deg; scene 3: the head turning one way (6 deg) while the box
    // crosses the other way (17 deg): large areas revealed and covered
    const float yaw_a = 0.f, yaw_b = scene == 1 || scene == 9 ? 0.f : scene == 2 ? 0.21f : scene == 3 ? 0.10f : scene == 4 ? 0.035f : scene == 5 ? 0.052f : 0.05f;
    const float obj_a = scene == 3 ? 0.15f : -0.06f, obj_b = scene == 1 || scene == 4 || scene == 9 ? -0.06f : scene == 3 ? -0.15f : 0.06f;
    // scene 1: a 20 deg stick turn (extreme: 900 deg/s at 45 fps); scene 4: a 5 deg one (a quick
    // stick turn at 45 fps, about 220 deg/s) with the head turning 2 deg too
    const float world_a = 0.f, world_b = scene == 1 ? 0.35f : scene == 4 ? 0.087f : scene == 9 ? 2.5f : 0.f; // (9: a cut - another place)
    // scene 5: walking - the head steps 6 cm sideways and 6 cm forward while turning 3 deg (a lean or
    // a brisk walk at 45 fps): the floor, a near pillar and the far scenery each move differently
    const float cx_b = scene == 5 ? 0.06f : 0.f, cz_b = scene == 5 ? -0.06f : 0.f;
    std::vector<uint8_t> A, B, T;
    // scene 6: a fade - the picture's brightness drops to 55 % between the frames while the head
    // turns 3 degrees and the box moves (the made frame: 77.5 %, everything in its middle place)
    const float br_b = scene == 6 ? 0.55f : scene == 7 ? 1.5f : scene == 8 ? 0.15f : 1.f; // (7: a flash, bright parts clip; 8: nearly black)
    world = world_a; cam_x = 0.f; cam_z = 0.f; bright = 1.f; render(yaw_a, obj_a, A);
    // (4.6.6) NVR_TEST_FILL_TEX=1: the fill of a textured picture (the scene itself) - for looking at
    // and measuring the seam between the picture and the fill; the corner colours are not checked then
    const bool fill_tex = fill_test && [] { wchar_t b[8] = {}; return GetEnvironmentVariableW(L"NVR_TEST_FILL_TEX", b, 8) && _wtoi(b) != 0; }();
    if (fill_test && !fill_tex) { // (4.6.0) edge fill's orientation: the picture's four quadrants in four colours (top-left red,
        // top-right green, bottom-left blue, bottom-right white) - the fill's corners must show the same
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                uint8_t* q = &A[((size_t)y * W + x) * 4];
                const bool r = x >= W / 2, b = y >= H / 2;
                q[0] = (uint8_t)(!b ? (!r ? 220 : 20) : (!r ? 20 : 230));
                q[1] = (uint8_t)(!b ? (!r ? 20 : 220) : (!r ? 20 : 230));
                q[2] = (uint8_t)(!b ? 20 : (!r ? 220 : 230));
                q[3] = 255;
            }
    }
    world = world_b; cam_x = cx_b; cam_z = cz_b; bright = br_b; render(yaw_b, obj_b, B);
    bright = (1.f + br_b) / 2;
    // NVR_TEST_FG_POSE_T: the made frame is shown at the head's orientation of a later
    // moment than its content (the display-time pose: where the head is when the frame is on screen),
    // e.g. 0.9 - the content is still the middle moment, the view turned further
    wchar_t pb[16] = {};
    // NVR_TEST_FG_T: the moment made (0.5 the middle; over 1: extrapolation - beyond the
    // newest frame, as with [framegen] latency=1 - the truth rendered at that moment: every motion of
    // the scene carried on at the same speed)
    wchar_t tb2[16] = {};
    const float gen_t = GetEnvironmentVariableW(L"NVR_TEST_FG_T", tb2, 16) ? std::clamp((float)_wtof(tb2), 0.f, 2.f) : 0.5f;
    const bool extrap = gen_t > 1.f;
    if (extrap) { std::lock_guard<std::mutex> l(mutex_); settings_.fg_latency = 1; }
    const float pose_t = GetEnvironmentVariableW(L"NVR_TEST_FG_POSE_T", pb, 16) ? (float)_wtof(pb) : gen_t;
    const float yaw_g = yaw_a + (yaw_b - yaw_a) * pose_t;
    // (brightness is not carried on: a fade or flash can end at any frame, and overshooting it would
    // flicker dark / bright - extrapolated frames keep the newest frame's brightness)
    bright = extrap ? br_b : 1.f + (br_b - 1.f) * gen_t;
    world = world_a + (world_b - world_a) * gen_t; cam_x = cx_b * gen_t; cam_z = cz_b * gen_t; render(yaw_g, obj_a + (obj_b - obj_a) * gen_t, T);
    if (!extrap) bright = (1.f + br_b) / 2; // (as before: the middle's brightness)

    EyeInput in;
    in.key = 0xF6C0ull;
    in.eye_w = W; in.eye_h = H;
    in.format = PixelFormat::RGBA8;
    in.encoded = true;
    in.has_pose = true;
    in.fov = fov;
    if (t_eyes) { in.has_gaze = true; in.gaze_u = t_gaze[0]; in.gaze_v = t_gaze[1]; }
    in.fg_view = fill_test ? kFillView : 0xF6;
    in.fg_op = 1;
    wchar_t thb[8] = {};
    const bool third = !fill_test && settings_.fg_method != 2 && GetEnvironmentVariableW(L"NVR_TEST_FG_THIRD", thb, 8) && _wtoi(thb) != 0;
    if (third) in.fill = 16;
    EyePlan plan;
    if (!Plan(in, plan)) { restore(); return "FAILED: frame generation could not start"; }
    Eye* cap = (Eye*)plan.engine_eye;
    D3D12_RESOURCE_DESC td = cap->in->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row_size = 0, total = 0;
    device_->GetCopyableFootprints(&td, 0, 1, 0, &fp, &rows, &row_size, &total);
    auto buffer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{type};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* r = nullptr;
        device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    ID3D12Resource* up = buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* down = buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!up || !down) { if (up) up->Release(); if (down) down->Release(); restore(); return "FAILED: buffers"; }
    auto run = [&](auto&& record) {
        std::lock_guard<std::mutex> l(mutex_);
        const int slot = ring_pos_;
        ring_pos_ = (ring_pos_ + 1) % kRing;
        if (ring_fence_->GetCompletedValue() < ring_value_[slot]) { // (never reset an allocator still in use)
            WaitRing(ring_value_[slot], 30000);
        }
        alloc_[slot]->Reset();
        list_[slot]->Reset(alloc_[slot], nullptr);
        record(list_[slot]);
        list_[slot]->Close();
        ID3D12CommandList* lists[] = {list_[slot]};
        queue_->ExecuteCommandLists(1, lists);
        ring_value_[slot] = ++ring_counter_;
        queue_->Signal(ring_fence_, ring_value_[slot]);
        ring_has_query_[slot] = false;
    };
    auto trans = [](ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER br{};
        br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        br.Transition.pResource = r;
        br.Transition.StateBefore = a;
        br.Transition.StateAfter = b;
        l->ResourceBarrier(1, &br);
    };
    auto upload = [&](const std::vector<uint8_t>& img) {
        void* map = nullptr;
        up->Map(0, nullptr, &map);
        for (uint32_t y = 0; y < H; ++y) memcpy((uint8_t*)map + fp.Offset + (size_t)y * fp.Footprint.RowPitch, &img[(size_t)y * W * 4], (size_t)W * 4);
        up->Unmap(0, nullptr);
        run([&](ID3D12GraphicsCommandList* l) {
            trans(l, cap->in, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dst{cap->in, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            D3D12_TEXTURE_COPY_LOCATION from{up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            from.PlacedFootprint = fp;
            l->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
            trans(l, cap->in, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        });
        WaitIdle();
    };
    const ULONGLONG t0 = GetTickCount64();
    bool good = true;
    if (settings_.fg_method == 2) {
        // DLSS Gen keeps its own history: it sees frame A once before the pair (as in a game)
        upload(A);
        in.orientation = Normalize(Quat{0, std::sin(yaw_a / 2), 0, std::cos(yaw_a / 2)});
        in.fg_frame = 0;
        good = Submit(in, plan);
        in.fg_frame = 1;
        good = good && Plan(in, plan) && Submit(in, plan);
        EyeInput g0 = in;
        g0.key = 0xF6C1ull; g0.fg_op = 2; g0.fg_t = 0.5f;
        EyePlan p0;
        good = good && Plan(g0, p0) && Submit(g0, p0);
        WaitIdle();
        good = good && Plan(in, plan);
    } else {
        upload(A);
        in.orientation = Normalize(Quat{0, std::sin(yaw_a / 2), 0, std::cos(yaw_a / 2)});
        in.fg_frame = 1;
        good = Submit(in, plan);
    }
    // (4.6.3) edge fill, a rim capture on top (what the bridges send between the whole captures): the same
    // frame's side strips, everything inside them magenta - the fill must come out as from the whole frame
    // (the rim from the strips, the inside from the history: nothing magenta)
    bool rim_granted = false;
    if (fill_test && good) {
        EyeInput rin = in;
        rin.fill = 32;
        rin.fg_frame = 2;
        EyePlan rp;
        if (Plan(rin, rp) && rp.rim_in) {
            rim_granted = true;
            std::vector<uint8_t> X = A;
            const uint32_t sx = RimStripPx(W), sy = RimStripPx(H);
            for (uint32_t y = sy; y + sy < H; ++y)
                for (uint32_t x = sx; x + sx < W; ++x) { uint8_t* p = &X[((size_t)y * W + x) * 4]; p[0] = 255; p[1] = 0; p[2] = 255; }
            upload(X);
            good = Submit(rin, rp);
        }
    }
    // edge fill: frame A seen through a field of view 25 degrees wider on each side
    const float fm = 25.f * 3.14159265f / 180.f;
    const FovTan wide{std::tan(std::atan(fov.left) - fm), std::tan(std::atan(fov.right) + fm), std::tan(std::atan(fov.up) + fm),
                      std::tan(std::atan(fov.down) - fm)};
    // NVR_TEST_FG_THIRD=1: variable frame generation's history - every capture keeps
    // three frames (fill 16), a newer game frame C comes in after the pair, and the frame between
    // A and B is still made from A and B (named by B's frame number), not from B and C
    if (!fill_test) {
        upload(B);
        if (t_eyes) { in.gaze_u = t_gaze[2]; in.gaze_v = t_gaze[3]; }
        in.orientation = Normalize(Quat{0, std::sin(yaw_b / 2), 0, std::cos(yaw_b / 2)});
        in.fg_frame = 2;
        good = good && Plan(in, plan) && Submit(in, plan);
    }
    if (third) {
        std::vector<uint8_t> C;
        const float yaw_c = yaw_b + (yaw_b - yaw_a);
        world = world_b + (world_b - world_a); cam_x = 2 * cx_b; cam_z = 2 * cz_b; bright = br_b;
        render(yaw_c, obj_b + (obj_b - obj_a) + 0.2f, C);
        bright = (1.f + br_b) / 2; world = (world_a + world_b) / 2; cam_x = cx_b / 2; cam_z = cz_b / 2;
        upload(C);
        in.orientation = Normalize(Quat{0, std::sin(yaw_c / 2), 0, std::cos(yaw_c / 2)});
        in.fg_frame = 3;
        good = good && Plan(in, plan) && Submit(in, plan);
        in.orientation = Normalize(Quat{0, std::sin(yaw_b / 2), 0, std::cos(yaw_b / 2)});
        in.fg_frame = 2; // the pair's newer frame (generation's copy of in names it)
        // NVR_TEST_FG_SLOTSWITCH=1: then back to two slots (variable frame generation off - the
        // presenter stopping for an alternate-eye game) with the newest frame in the third slot: the pair A, B
        // captured again with two slots and made as usual (before 4.5.4: the history before the array was read)
        wchar_t ssb[8] = {};
        if (GetEnvironmentVariableW(L"NVR_TEST_FG_SLOTSWITCH", ssb, 8) && _wtoi(ssb) != 0) {
            in.fill = 0;
            upload(A);
            in.orientation = Normalize(Quat{0, std::sin(yaw_a / 2), 0, std::cos(yaw_a / 2)});
            in.fg_frame = 4;
            good = good && Plan(in, plan) && Submit(in, plan);
            upload(B);
            in.orientation = Normalize(Quat{0, std::sin(yaw_b / 2), 0, std::cos(yaw_b / 2)});
            in.fg_frame = 5;
            good = good && Plan(in, plan) && Submit(in, plan);
        }
    }
    // NVR_TEST_FG_PAIRS=<n>: the same pair n times (as n pairs of a game): what
    // happens over several pairs - the hardware optical flow's checks against the shader flow
    {
        wchar_t nb[16] = {};
        const int pairs = GetEnvironmentVariableW(L"NVR_TEST_FG_PAIRS", nb, 16) ? std::clamp(_wtoi(nb), 1, 400) : 1;
        for (int k = 1; k < pairs && !fill_test && !third && good; ++k) {
            EyeInput g = in;
            g.key = 0xF6C1ull; g.fg_op = 2; g.fg_t = 0.5f;
            g.orientation = Normalize(Quat{0, std::sin(yaw_g / 2), 0, std::cos(yaw_g / 2)});
            EyePlan p;
            good = Plan(g, p) && Submit(g, p);
            WaitIdle();
            upload(A);
            in.orientation = Normalize(Quat{0, std::sin(yaw_a / 2), 0, std::cos(yaw_a / 2)});
            in.fg_frame = 1 + 2 * k;
            good = good && Plan(in, plan) && Submit(in, plan);
            upload(B);
            in.orientation = Normalize(Quat{0, std::sin(yaw_b / 2), 0, std::cos(yaw_b / 2)});
            in.fg_frame = 2 + 2 * k;
            good = good && Plan(in, plan) && Submit(in, plan);
        }
    }
    EyeInput gen = in;
    gen.key = 0xF6C1ull;
    gen.fg_op = 2;
    gen.fg_t = gen_t;
    gen.orientation = Normalize(Quat{0, std::sin(yaw_g / 2), 0, std::cos(yaw_g / 2)});
    if (fill_test) { gen.fill = (uint32_t)fill_test; gen.fov = wide; gen.orientation = in.orientation; }
    EyePlan gp;
    good = good && Plan(gen, gp) && Submit(gen, gp);
    Eye* out = (Eye*)gp.engine_eye;
    WaitIdle();
    const ULONGLONG ms = GetTickCount64() - t0;
    char bench_line[200] = {};
    if (bench_n && !fill_test && good) {
        // (4.6.6) frame generation's own work, each part timed until the GPU is done: a game frame taken in, the
        // first made frame of its pair (with the motion search), every further made frame of that pair (3x, 4x)
        LARGE_INTEGER fq, a, b;
        QueryPerformanceFrequency(&fq);
        double cap_best = 1e9, first_best = 1e9, more_best = 1e9;
        auto timed = [&](const EyeInput& x, EyePlan& p, double& best) {
            QueryPerformanceCounter(&a);
            if (Plan(x, p)) Submit(x, p);
            WaitIdle();
            QueryPerformanceCounter(&b);
            best = std::min(best, (b.QuadPart - a.QuadPart) * 1000.0 / fq.QuadPart);
        };
        for (int i = 0; i < bench_n; ++i) {
            EyeInput rin = in;
            rin.fg_frame = in.fg_frame + 1 + (uint32_t)i;
            rin.orientation = Normalize(Quat{0, std::sin((yaw_b + 0.01f * (i & 1)) / 2), 0, std::cos((yaw_b + 0.01f * (i & 1)) / 2)});
            EyePlan rp;
            timed(rin, rp, cap_best);
            timed(gen, gp, first_best);
            timed(gen, gp, more_best);
        }
        snprintf(bench_line, sizeof bench_line, "\nBench: frame taken in %.2f ms, first made frame of a pair %.2f ms, each further one %.2f ms (best of %d, %ux%u)",
                 cap_best, first_best, more_best, bench_n, W, H);
    }
    if (bench_n && fill_test && good) { // the fill's two per-frame passes, each timed until the GPU is done
        LARGE_INTEGER fq, a, b;
        QueryPerformanceFrequency(&fq);
        double gen_best = 1e9, cap_best = 1e9;
        for (int i = 0; i < bench_n; ++i) {
            EyeInput rin = in;
            rin.fill = 32;
            rin.fg_frame = 3 + (uint32_t)i;
            EyePlan rp;
            QueryPerformanceCounter(&a);
            if (Plan(rin, rp)) Submit(rin, rp);
            WaitIdle();
            QueryPerformanceCounter(&b);
            cap_best = std::min(cap_best, (b.QuadPart - a.QuadPart) * 1000.0 / fq.QuadPart);
            QueryPerformanceCounter(&a);
            if (Plan(gen, gp)) Submit(gen, gp);
            WaitIdle();
            QueryPerformanceCounter(&b);
            gen_best = std::min(gen_best, (b.QuadPart - a.QuadPart) * 1000.0 / fq.QuadPart);
        }
        snprintf(bench_line, sizeof bench_line, "\nBench: fill made in %.2f ms, rim captured in %.2f ms (best of %d, %ux%u)", gen_best, cap_best, bench_n, W, H);
    }
    std::vector<uint8_t> G((size_t)W * H * 4);
    if (good && out) {
        run([&](ID3D12GraphicsCommandList* l) {
            trans(l, out->out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst{down, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            dst.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION from{out->out, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            l->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
            trans(l, out->out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        });
        WaitIdle();
        void* map = nullptr;
        down->Map(0, nullptr, &map);
        for (uint32_t y = 0; y < H; ++y) memcpy(&G[(size_t)y * W * 4], (uint8_t*)map + fp.Offset + (size_t)y * fp.Footprint.RowPitch, (size_t)W * 4);
        down->Unmap(0, nullptr);
    }
    up->Release();
    down->Release();
    if (fill_test) {
        {   // tests: the fill as a PPM file (NVR_TEST_FG_DUMP=<dir>)
            wchar_t dir[MAX_PATH] = {};
            if (GetEnvironmentVariableW(L"NVR_TEST_FG_DUMP", dir, MAX_PATH))
                if (FILE* f = _wfopen((std::wstring(dir) + L"\\fill_" + std::to_wstring(fill_test) + L".ppm").c_str(), L"wb")) {
                    fprintf(f, "P6 %u %u 255\n", W, H);
                    for (size_t i = 0; i < (size_t)W * H; ++i) fwrite(&G[i * 4], 1, 3, f);
                    fclose(f);
                }
        }
        // the rim: the outermost columns, middle rows - against what each mode should show there
        auto at = [&](const std::vector<uint8_t>& img, float u, uint32_t y) { // A at u (0..1), bilinear in x
            const float fx = std::clamp(u * W - 0.5f, 0.f, (float)W - 1.f);
            const uint32_t x0 = (uint32_t)fx, x1 = std::min(W - 1, x0 + 1);
            const float k = fx - x0;
            double sum = 0;
            for (int c = 0; c < 3; ++c) sum += img[((size_t)y * W + x0) * 4 + c] * (1 - k) + img[((size_t)y * W + x1) * 4 + c] * k;
            return sum / 3.0;
        };
        double got = 0, want = 0, mid_got = 0, mid_want = 0, rim_lo = 0, rim_hi = 0;
        int n = 0;
        for (uint32_t y = H / 2 - 4; y <= H / 2 + 4; ++y) {
            const float uw = 0.5f / W;                                         // the fill's first column
            const float tx = wide.left + (wide.right - wide.left) * uw;
            const float ua = (tx - fov.left) / (fov.right - fov.left);         // where that is in A (< 0)
            const float um = fill_test == 2 ? -ua * 0.5f : 0.f;               // mirror: reflected, twice as wide
            const float tm = (wide.left + wide.right) * 0.5f;                  // the fill's middle column
            const uint32_t xm = (uint32_t)((tm - wide.left) / (wide.right - wide.left) * W);
            // the fill's rows: A's row at the same tangent
            const float ty = wide.up + (wide.down - wide.up) * ((y + 0.5f) / H);
            const uint32_t ya = (uint32_t)std::clamp((ty - fov.up) / (fov.down - fov.up) * H, 0.f, (float)H - 1.f);
            got += (G[((size_t)y * W) * 4] + G[((size_t)y * W) * 4 + 1] + G[((size_t)y * W) * 4 + 2]) / 3.0;
            if (fill_test == 3) {
                // rim repeat: the game's own rim band (no mirroring), so somewhere in its range
                double lo = 1e9, hi = -1e9;
                for (float u = 0.f; u <= 0.16f; u += 0.5f / W) { const double v = at(A, u, ya); lo = std::min(lo, v); hi = std::max(hi, v); }
                rim_lo += lo; rim_hi += hi;
            }
            want += at(A, fill_test == 2 ? um : 0.f, ya);
            mid_got += (G[((size_t)y * W + xm) * 4] + G[((size_t)y * W + xm) * 4 + 1] + G[((size_t)y * W + xm) * 4 + 2]) / 3.0;
            mid_want += at(A, 0.5f, ya);
            ++n;
        }
        got /= n; want /= n; mid_got /= n; mid_want /= n; rim_lo /= n; rim_hi /= n;
        restore();
        const bool rim_ok = fill_test == 3 ? got > rim_lo - 8.0 && got < rim_hi + 8.0 : std::fabs(got - want) < 14.0;
        // the fill's corners against the picture's quadrant colours (a flipped fill - up and down, left and right
        // swapped - shows the opposite corner's colour)
        auto px = [&](uint32_t x, uint32_t y, int c) { return (int)G[((size_t)y * W + x) * 4 + c]; };
        const uint32_t m = 6;
        const bool tl = px(m, m, 0) > 120 && px(m, m, 1) < 90 && px(m, m, 2) < 90;
        const bool tr = px(W - 1 - m, m, 1) > 120 && px(W - 1 - m, m, 0) < 90 && px(W - 1 - m, m, 2) < 90;
        const bool bl = px(m, H - 1 - m, 2) > 120 && px(m, H - 1 - m, 0) < 90 && px(m, H - 1 - m, 1) < 90;
        const bool br = px(W - 1 - m, H - 1 - m, 0) > 120 && px(W - 1 - m, H - 1 - m, 1) > 120 && px(W - 1 - m, H - 1 - m, 2) > 120;
        const bool orient = (tl && tr && bl && br) || fill_tex;
        // (4.6.3) the rim capture: granted, and nothing of its magenta inside reached the fill
        bool magenta = false;
        for (uint32_t y = 0; y < H && !magenta; y += 4)
            for (uint32_t x = 0; x < W && !magenta; x += 4) magenta = px(x, y, 0) > 200 && px(x, y, 1) < 70 && px(x, y, 2) > 200;
        const bool pass = good && orient && rim_granted && !magenta && rim_ok;
        if (!rim_granted) return "FAILED - edge fill: the rim capture was not granted (a whole capture is in the history)";
        if (magenta) { if (ok) *ok = false; return "FAILED - edge fill: a rim capture's inside reached the fill (only its side strips are new)"; }
        if (ok) *ok = pass;
        char rep[420], exp[64];
        if (fill_test == 3) snprintf(exp, sizeof exp, "within the game's rim band, %.1f..%.1f", rim_lo, rim_hi);
        else snprintf(exp, sizeof exp, "%.1f", want);
        snprintf(rep, sizeof rep, "%s - edge fill (%s) %ux%u, %llu ms\nrim %.1f (expected %s), middle %.1f (the frame: %.1f); "
                 "corners the right way round: top-left %d top-right %d bottom-left %d bottom-right %d",
                 pass ? "PASSED" : "FAILED", fill_test == 1 ? "edge stretch" : fill_test == 2 ? "mirror" : "rim repeat", W, H,
                 (unsigned long long)ms, got, exp, mid_got, mid_want, (int)tl, (int)tr, (int)bl, (int)br);
        (void)rim_ok;
        strncat(rep, bench_line, sizeof rep - strlen(rep) - 1);
        return rep;
    }
    // errors against the true middle frame (an 8-pixel border left out)
    auto err = [&](auto&& pixel) {
        double s = 0;
        int n = 0;
        for (uint32_t y = 8; y < H - 8; ++y)
            for (uint32_t x = 8; x < W - 8; ++x) {
                const size_t i = ((size_t)y * W + x) * 4;
                for (int c = 0; c < 3; ++c) s += std::fabs((double)pixel(i + c) - T[i + c]);
                n += 3;
            }
        return n ? s / n : 0.0;
    };
    {   // tests: the four images as PPM files
        wchar_t dir[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"NVR_TEST_FG_DUMP", dir, MAX_PATH))
            for (auto [name, img] : {std::pair<const wchar_t*, const std::vector<uint8_t>*>{L"a", &A}, {L"b", &B}, {L"truth", &T}, {L"generated", &G}}) {
                FILE* f = _wfopen((std::wstring(dir) + L"\\fg_" + name + L".ppm").c_str(), L"wb");
                if (!f) continue;
                fprintf(f, "P6 %u %u 255\n", W, H);
                for (size_t i = 0; i < (size_t)W * H; ++i) fwrite(&(*img)[i * 4], 1, 3, f);
                fclose(f);
            }
    }
    const double e_fg = err([&](size_t i) { return (double)G[i]; });
    // ghosts and smears: pixels far off the truth (any channel over 48/255), in %
    auto bad = [&](auto&& pixel) {
        int n = 0, b = 0;
        for (uint32_t y = 8; y < H - 8; ++y)
            for (uint32_t x = 8; x < W - 8; ++x, ++n) {
                const size_t i = ((size_t)y * W + x) * 4;
                for (int c = 0; c < 3; ++c)
                    if (std::fabs((double)pixel(i + c) - T[i + c]) > 48.0) { ++b; break; }
            }
        return n ? 100.0 * b / n : 0.0;
    };
    const double b_fg = bad([&](size_t i) { return (double)G[i]; }), b_blend = bad([&](size_t i) { return (A[i] + B[i]) * 0.5; });
    const double e_blend = err([&](size_t i) { return (A[i] + B[i]) * 0.5; });
    const double e_rep = err([&](size_t i) { return (double)B[i]; });
    // the newest frame turned to the made frame's head pose (what the headset's own reprojection shows
    // without a made frame): the bar extrapolation has to beat
    std::vector<uint8_t> Rb((size_t)W * H * 4, 0);
    {
        const Quat qg = Normalize(Quat{0, std::sin(yaw_g / 2), 0, std::cos(yaw_g / 2)}), qb = Normalize(Quat{0, std::sin(yaw_b / 2), 0, std::cos(yaw_b / 2)});
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const float u = (x + 0.5f) / W, v = (y + 0.5f) / H;
                const Vec3 d = Rotate(Conj(qb), Rotate(qg, Vec3{fov.left + (fov.right - fov.left) * u, fov.up - (fov.up - fov.down) * v, -1.f}));
                uint8_t* o = &Rb[((size_t)y * W + x) * 4];
                if (d.z >= -1e-4f) continue;
                const float tx = d.x / -d.z, ty = d.y / -d.z;
                const float fx = std::clamp((tx - fov.left) / (fov.right - fov.left) * W - 0.5f, 0.f, W - 1.001f);
                const float fy = std::clamp((fov.up - ty) / (fov.up - fov.down) * H - 0.5f, 0.f, H - 1.001f);
                const uint32_t x0 = (uint32_t)fx, y0 = (uint32_t)fy;
                const float kx = fx - x0, ky = fy - y0;
                for (int c = 0; c < 3; ++c) {
                    auto at = [&](uint32_t xx, uint32_t yy) { return (float)B[((size_t)yy * W + xx) * 4 + c]; };
                    o[c] = (uint8_t)std::lround(at(x0, y0) * (1 - kx) * (1 - ky) + at(x0 + 1, y0) * kx * (1 - ky) + at(x0, y0 + 1) * (1 - kx) * ky + at(x0 + 1, y0 + 1) * kx * ky);
                }
            }
    }
    const double e_rot = err([&](size_t i) { return (double)Rb[i]; });
    const double b_rot = bad([&](size_t i) { return (double)Rb[i]; });
    // motion clarity: the fine detail of the made frame against the true one (gradient energy;
    // a smeared or blended frame has less, doubled edges show as error above)
    auto detail = [&](auto&& pixel) {
        double s = 0;
        for (uint32_t y = 9; y < H - 9; ++y)
            for (uint32_t x = 9; x < W - 9; ++x) {
                const size_t i = ((size_t)y * W + x) * 4;
                for (int c = 0; c < 3; ++c) s += std::fabs(pixel(i + c) - pixel(i + 4 + c)) + std::fabs(pixel(i + c) - pixel(i + (size_t)W * 4 + c));
            }
        return s;
    };
    const double d_true = detail([&](size_t i) { return (double)T[i]; });
    const double clarity = d_true > 0 ? 100.0 * detail([&](size_t i) { return (double)G[i]; }) / d_true : 0.0;
    const double clarity_blend = d_true > 0 ? 100.0 * detail([&](size_t i) { return (A[i] + B[i]) * 0.5; }) / d_true : 0.0;
    const int mode = fg_last_mode_;
    restore();
    // (extrapolation: never worse than what the headset's own reprojection of the newest frame shows -
    // no more badly wrong pixels, the mean error at most a little above - and far from a repeated frame)
    const bool pass = good && (extrap ? b_fg <= b_rot + 0.5 && e_fg <= std::max(1.3 * e_rot, e_rot + 0.3) && e_fg < 0.8 * e_rep
                                      : e_fg < 0.6 * std::min(e_blend, e_rep));
    if (ok) *ok = pass;
    char rep[900];
    if (extrap) {
        snprintf(rep, sizeof rep,
                 "%s - frame generation, extrapolation t=%.2f (%s) %ux%u%s, %llu ms\n"
                 "Error against the true frame: generated %.2f/255, newest frame reprojected %.2f/255, repeated frame %.2f/255; "
                 "badly wrong pixels: generated %.1f%%, reprojected %.1f%%; detail kept: generated %.0f%%",
                 pass ? "PASSED" : "FAILED", gen_t, mode == 3 ? "DLSS Gen" : mode == 1 ? "optical flow" : mode == 0 ? "rotation only" : "not run", W, H,
                 scene == 1 ? " - stick turn 20 deg + HUD" : scene == 4 ? " - stick turn 5 deg + head 2 deg + HUD" : scene == 2 ? " - fast head turn 12 deg" : scene == 3 ? " - head and box crossing" : scene == 5 ? " - walking: head moves 8 cm + turns 3 deg (parallax)" : scene == 6 ? " - fade to 55 % + head turn + moving box" : scene == 7 ? " - flash to 150 % + head turn + moving box" : scene == 8 ? " - fade to 15 % + head turn + moving box" : "",
                 (unsigned long long)ms, e_fg, e_rot, e_rep, b_fg, b_rot, clarity);
        return rep;
    }
    snprintf(rep, sizeof rep,
             "%s - frame generation (%s) %ux%u%s, %llu ms\n"
             "Error against the true middle frame: generated %.2f/255, plain blend %.2f/255, repeated frame %.2f/255; "
             "badly wrong pixels: generated %.1f%%, plain blend %.1f%%; detail kept: generated %.0f%%, plain blend %.0f%%",
             pass ? "PASSED" : "FAILED", mode == 3 ? "DLSS Gen" : mode == 1 ? "optical flow" : mode == 0 ? "rotation only" : "not run", W, H,
             scene == 1 ? " - stick turn 20 deg + HUD" : scene == 4 ? " - stick turn 5 deg + head 2 deg + HUD" : scene == 2 ? " - fast head turn 12 deg" : scene == 3 ? " - head and box crossing" : scene == 5 ? " - walking: head moves 8 cm + turns 3 deg (parallax)" : scene == 6 ? " - fade to 55 % + head turn + moving box" : scene == 7 ? " - flash to 150 % + head turn + moving box" : scene == 8 ? " - fade to 15 % + head turn + moving box" : "",
             (unsigned long long)ms, e_fg, e_blend, e_rep, b_fg, b_blend, clarity, clarity_blend);
    strncat(rep, bench_line, sizeof rep - strlen(rep) - 1); // (with the bench its extra frames are what was read: the verdict above is not for them)
    return rep;
}

} // namespace nvr

namespace nvr {
// DLSS Gen's runtime (the user's nvngx_dlssg.dll): loaded on a thread of its own the
// first time it is chosen (FidelityFX meanwhile); again when its path changes.
// Unavailable -> FidelityFX, said in the status line.
bool Engine::DlssgReady() {
    int st = dlssg_state_;
    if (st == -3 && GetTickCount64() >= dlssg_retry_at_) { dlssg_state_ = 1; st = 1; } // paused: again
    if (st == -3) return false;
    if (st == 1) return true;
    if (st == 2) return false; // loading
    if (st == -1 && settings_.dlssg_dll == dlssg_tried_path_ && dlssg_missing_) { Warn("A Frame Generation fájlja (nvngx_dlssg.dll) hiányzik vagy nem indul, addig az FSR készíti a köztes képeket. Nézd meg a DLL-ek oldalt."); return false; }
    dlssg_missing_ = true;
    dlssg_tried_path_ = settings_.dlssg_dll;
    dlssg_ = ngx::Runtime();
    dlssg_.Configure(L"nvngx_dlssg.dll", ngx::kFeatureFrameGeneration);
    auto load = [this](std::wstring path, uint64_t app) {
        const bool ok = dlssg_.Init(device_, path, app);
        if (ok) Log("framegen: DLSS Gen ready (%ls)", dlssg_.LoadedPath().c_str());
        else {
            Log("framegen: DLSS Gen unavailable: %s - FidelityFX instead", dlssg_.Error().c_str());
            snprintf(fg_message_, sizeof fg_message_, "DLSS Gen: %.60s - FidelityFX", dlssg_.Error().c_str());
        }
        dlssg_state_ = ok ? 1 : -1;
    };
    if (selftest_) { load(dlssg_tried_path_, settings_.ngx_app_id); return dlssg_state_ == 1; }
    dlssg_state_ = 2;
    SafeDetach("framegen: DLSS Gen load", [load, p = dlssg_tried_path_, app = settings_.ngx_app_id] { load(p, app); }, [this] { dlssg_state_ = -1; });
    return false;
}
} // namespace nvr

#include "engine_nvof.inc"
