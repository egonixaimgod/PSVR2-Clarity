// Neural Rendering VR - GPL-3.0-or-later
#include "shader_cache.hpp"
#include "../common/safe_thread.hpp"
#include "engine.hpp"
#include "engine_eye.hpp"
#include "shaders.hpp"
#include "../common/log.hpp"
#include "../common/hotkeys.hpp"
#include "../common/ofxr_compat.hpp"
#include <objbase.h>
#include <psapi.h>
#include <cwctype>
#include <shlobj.h>
#include <wincodec.h>
#include <d3dcompiler.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <thread>

namespace nvr {

// (4.6.1: from the clock - an engine host started again after a crash never repeats an earlier host's numbers, so
// the game side opens its new textures instead of keeping the dead host's)
static uint64_t g_generation = GetTickCount64() << 20;
// (kDescPerEye: engine.hpp - 0..63 the passes above, 64.. the post effects (engine_fx.cpp), 160.. kStab*)
// (4.6.5) "DLSS 5 runs 1 in 2 / 1 in 3": the composite's second table (t3 Was, t4 XDelta) without / with the
// steadying textures, the four passes that fill them
enum { kStabWas = 160, kStabComp = 163, kStabResidT2 = 166, kStabResidT = 169, kStabDeltaIn = 172, kStabDeltaOut = 175,
       kStabModelIn = 178, kStabModelOut = 181, kStabModelIn2 = 184, kStabMaskIn = 187, kStabMaskOut = 190,
       // DLSS Quality: DLSS 5's small inputs (UAV), LoUp's textures; Ray Reconstruction: its source, its inputs (UAV)
       kLoPrepOut = 196, kLoUpIn = 199, kRrSrc = 202, kRrColor = 205, kRrAlb = 208, kRrNrm = 211, kRrSpec = 214, kDlaaSrc = 217,
       kVsSrc = 220, kVsIn = 223, kVsPic = 226 }; // (Video Super Resolution: its sources; its input and the picture, UAV)
static constexpr UINT kRootConstants = 60;

// [nr] pass_balance: DLSS 5's resolution for 2 / 3 passes, so that they cost about what one does
static float PassBalance(const Settings& s) {
    const int n = std::clamp(s.passes, 1, 3);
    return s.nr_pass_balance && n > 1 ? 1.f / std::sqrt((float)n) : 1.f;
}

static constexpr float kBalancedStructure = 0.25f; // (of the local structure you set, passes 2+)

static uint32_t Align8(uint32_t v) { return (v + 7u) & ~7u; }

// ---------------------------------------------------------------------------
// construction
// ---------------------------------------------------------------------------
// After a lost GPU device (a hang or driver reset - over-full video memory, a feature that
// faulted) the engine is made anew: the bridges re-open its new textures by themselves
// (new generations), so DLSS 5, frame generation and edge fill come back after a moment
// instead of staying off for the rest of the game.
Engine* Engine::ForAdapter(LUID luid) {
    static std::mutex m;
    static std::vector<Engine*> engines;
    std::lock_guard<std::mutex> l(m);
    for (Engine*& e : engines) {
        if (e->luid_.LowPart != luid.LowPart || e->luid_.HighPart != luid.HighPart) continue;
        if (!e->lost_) return e->init_ok_ ? e : nullptr;
        if (GetTickCount64() - e->lost_at_ < 1500) return nullptr;
        Log("engine: making a new GPU device after the lost one");
        Engine* old = e;
        Engine* n = new Engine(luid); // process lifetime, never destroyed
        if (!n->Init()) { Log("engine: the new device failed - tried again in a moment"); e->lost_at_ = GetTickCount64(); return nullptr; }
        e = n;
        old->ReleaseAfterLoss();
        return n;
    }
    Engine* e = new Engine(luid); // process lifetime, never destroyed
    engines.push_back(e);
    if (!e->Init()) return nullptr;
    return e;
}

// Video memory left before this process' budget (MB), -1 when unknown
long long Engine::VramHeadroomMb() {
    {   // tests: a GPU almost out of video memory (NVR_TEST_VRAM_MB=<MB left>)
        wchar_t b[16] = {};
        if (GetEnvironmentVariableW(L"NVR_TEST_VRAM_MB", b, 16)) return _wtoi(b);
    }
    const ULONGLONG now = GetTickCount64();
    if (now - vram_at_ < 1000) return vram_headroom_;
    vram_at_ = now;
    vram_headroom_ = -1;
    IDXGIFactory4* f = nullptr;
    HMODULE dx = GetModuleHandleW(L"dxgi.dll");
    using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    auto cf = dx ? (CreateFactory1Fn)GetProcAddress(dx, "CreateDXGIFactory1") : nullptr;
    if (cf && SUCCEEDED(cf(IID_PPV_ARGS(&f)))) {
        IDXGIAdapter3* a = nullptr;
        if (SUCCEEDED(f->EnumAdapterByLuid(luid_, IID_PPV_ARGS(&a)))) {
            DXGI_QUERY_VIDEO_MEMORY_INFO vm{};
            if (SUCCEEDED(a->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vm)) && vm.Budget)
                vram_headroom_ = ((long long)vm.Budget - (long long)vm.CurrentUsage) >> 20;
            a->Release();
        }
        f->Release();
    }
    return vram_headroom_;
}

long long Engine::VramUsedMb() {
    long long used = -1;
    IDXGIFactory4* f = nullptr;
    HMODULE dx = GetModuleHandleW(L"dxgi.dll");
    using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    auto cf = dx ? (CreateFactory1Fn)GetProcAddress(dx, "CreateDXGIFactory1") : nullptr;
    if (cf && SUCCEEDED(cf(IID_PPV_ARGS(&f)))) {
        IDXGIAdapter3* a = nullptr;
        if (SUCCEEDED(f->EnumAdapterByLuid(luid_, IID_PPV_ARGS(&a)))) {
            DXGI_QUERY_VIDEO_MEMORY_INFO vm{};
            if (SUCCEEDED(a->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vm))) used = (long long)(vm.CurrentUsage >> 20);
            a->Release();
        }
        f->Release();
    }
    return used;
}

bool Engine::CheckLostLocked() {
    if (lost_) return true;
    if (!device_) return false;
    const HRESULT removed = device_->GetDeviceRemovedReason();
    if (removed == S_OK) return false;
    lost_at_ = GetTickCount64();
    lost_ = true;
    init_ok_ = false;
    LogDeviceRemoved(removed);
    SetError(NrState::EvalFailed, "the GPU device was lost (0x%08lX) - starting again on a new one", removed);
    // Release the games' GPU queues: they wait on these fences for frames that will never be finished now.
    for (auto& eye : eyes_)
        if (eye->fence) eye->fence->Signal(eye->value + 1000000);
    return true;
}

void Engine::ReleaseAfterLoss() {
    std::lock_guard<std::mutex> l(mutex_);
    for (auto& e : eyes_) ReleaseEyeResources(*e);
    eyes_.clear();
    for (FgView* v : fg_views_) { FgRelease(*v, true); FgDelete(v); }
    fg_views_.clear();
    NvofCollect(true);
}

#ifndef NVR_FORCE_REMOTE
EngineApi* RenewEngine(EngineApi* e, LUID luid) {
    if (!e || !e->Lost()) return e;
    EngineApi* n = AcquireEngine(luid);
    return n ? n : e;
}
#endif

Engine::Engine(LUID luid) : luid_(luid) {
    LoadSettings(settings_);
    UseProfile(settings_, ThisProcessGame());
    Log("engine: per-game settings of %ls (post-processing %s)", settings_.profile_game.empty() ? L"new games" : settings_.profile_game.c_str(),
        settings_.post ? "on" : "off");
    shot_seen_ = ScreenshotRequests(); // only requests made from now on
    if (GetEnvironmentVariableW(L"NVR_TEST_SHOT", nullptr, 0)) --shot_seen_; // tests: the pending request counts
}

void Engine::SetError(NrState s, const char* fmt, ...) {
    char buf[sizeof message_];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (state_ != s || strcmp(buf, message_) != 0) Log("engine: %s", buf); // no per-frame log spam
    state_ = s;
    memcpy(message_, buf, sizeof message_);
}

// Something set in the window can't be done here: shown there (in its language) as long as it lasts
void Engine::Warn(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(warn_ + 1, sizeof warn_ - 1, fmt, ap);
    va_end(ap);
    warn_[0] = '!';
    warn_at_ = GetTickCount64();
}

std::string Engine::Message() const {
    std::lock_guard<std::mutex> l(mutex_);
    return message_;
}

bool Engine::Init() {
    init_tried_ = true;
    // A D3D12 game already has its device: D3D12CreateDevice will hand us the
    // same device (one per adapter and process), so leave its debug settings alone.
    const bool game_d3d12 = GetModuleHandleW(L"d3d12.dll") != nullptr;
    d3d12_ = LoadLibraryW(L"d3d12.dll");
    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    auto create_device = d3d12_ ? (PFN_D3D12_CREATE_DEVICE)GetProcAddress(d3d12_, "D3D12CreateDevice") : nullptr;
    using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    auto create_factory = dxgi ? (CreateFactory1Fn)GetProcAddress(dxgi, "CreateDXGIFactory1") : nullptr;
    if (!create_device || !create_factory) { SetError(NrState::Unsupported, "D3D12 / DXGI not available"); return false; }

    IDXGIFactory4* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    if (SUCCEEDED(create_factory(IID_PPV_ARGS(&factory)))) {
        factory->EnumAdapterByLuid(luid_, IID_PPV_ARGS(&adapter));
        factory->Release();
    }
    if (adapter) {
        DXGI_ADAPTER_DESC1 d{};
        adapter->GetDesc1(&d);
        Log("engine: adapter %ls (vendor 0x%04X, %llu MB)", d.Description, d.VendorId,
            (unsigned long long)(d.DedicatedVideoMemory >> 20));
        if (d.VendorId != 0x10DE) Log("engine: warning - not an NVIDIA adapter, DLSS-NR will not run");
    }
    // DRED: if the GPU ever hangs or faults, the log can say in which
    // command list and at which operation (see LogDeviceRemoved).
    if (settings_.dred && !game_d3d12) {
        using GetDebugFn = HRESULT(WINAPI*)(REFIID, void**);
        auto get_debug = (GetDebugFn)GetProcAddress(d3d12_, "D3D12GetDebugInterface");
        ID3D12DeviceRemovedExtendedDataSettings* dred = nullptr;
        if (get_debug && SUCCEEDED(get_debug(IID_PPV_ARGS(&dred))) && dred) {
            dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->Release();
        }
    }
    HRESULT hr = create_device(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_));
    if (adapter) adapter->Release();
    if (FAILED(hr)) { SetError(NrState::Unsupported, "D3D12CreateDevice failed 0x%08lX", hr); return false; }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    // NORMAL, not HIGH: long DLSS-NR work must not starve the VR runtime's
    // compositor (which then drops frames or gives up on the app)
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    if (FAILED(device_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_)))) {
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        if (FAILED(device_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_)))) {
            SetError(NrState::Unsupported, "CreateCommandQueue failed");
            return false;
        }
    }
    for (int i = 0; i < kRing; ++i) {
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc_[i]))) ||
            FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc_[i], nullptr,
                                              IID_PPV_ARGS(&list_[i])))) {
            SetError(NrState::Unsupported, "command list creation failed");
            return false;
        }
        list_[i]->Close();
        list_[i]->SetName(APP_NAME_W L" engine (DLSS-NR)");
    }
    device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ring_fence_));
    ring_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!MakeFgQueue()) Log("engine: no queue of its own for frame generation - it shares DLSS 5's");

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 32 * kDescPerEye;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_)))) {
        SetError(NrState::Unsupported, "descriptor heap creation failed");
        return false;
    }
    desc_size_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    desc_used_.assign(hd.NumDescriptors / kDescPerEye, false);

    D3D12_QUERY_HEAP_DESC qhd{};
    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhd.Count = kRing * 2;
    device_->CreateQueryHeap(&qhd, IID_PPV_ARGS(&queries_));
    D3D12_HEAP_PROPERTIES rb{};
    rb.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kRing * 16;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    device_->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                     IID_PPV_ARGS(&readback_));
    UINT64 freq = 0;
    if (SUCCEEDED(queue_->GetTimestampFrequency(&freq)) && freq) ts_freq_ = (double)freq;

    if (!InitPipelines()) return false;
    init_ok_ = true;
    FgWarmUp(); // frame generation shaders compiled in the background
    Log("engine: D3D12 device ready");
    return true;
}

bool Engine::InitPipelines() {
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = CompilerOf(dc); // (through the disk cache: shader_cache.hpp)
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    auto serialize = (SerializeFn)GetProcAddress(d3d12_, "D3D12SerializeRootSignature");
    if (!compile || !serialize) { SetError(NrState::Unsupported, "d3dcompiler_47.dll missing"); return false; }

    D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 0};
    // (4.6.5) a second table of textures (t3..t5) for the composite: 60 constants + 3 tables = 63 of the 64
    // DWORDs a root signature may have
    D3D12_DESCRIPTOR_RANGE srv2{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 3, 0, 0};
    D3D12_ROOT_PARAMETER rp[4] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants.Num32BitValues = kRootConstants;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable.NumDescriptorRanges = 1;
    rp[1].DescriptorTable.pDescriptorRanges = &srv;
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[2].DescriptorTable.NumDescriptorRanges = 1;
    rp[2].DescriptorTable.pDescriptorRanges = &uav;
    rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[3].DescriptorTable.NumDescriptorRanges = 1;
    rp[3].DescriptorTable.pDescriptorRanges = &srv2;
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    D3D12_ROOT_SIGNATURE_DESC rd{4, rp, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob *blob = nullptr, *err = nullptr;
    if (FAILED(serialize(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) {
        SetError(NrState::Unsupported, "root signature: %s", err ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }
    device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_));
    blob->Release();

    auto build = [&](const char* entry, ID3D12PipelineState** out) -> bool {
        ID3DBlob *code = nullptr, *errors = nullptr;
        HRESULT hr = compile(kEngineHlsl, sizeof(kEngineHlsl) - 1, "engine.hlsl", nullptr, nullptr, entry, "cs_5_0",
                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
        if (FAILED(hr)) {
            SetError(NrState::Unsupported, "shader %s: %s", entry,
                     errors ? (const char*)errors->GetBufferPointer() : "compile failed");
            if (errors) errors->Release();
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root_;
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        hr = device_->CreateComputePipelineState(&pd, IID_PPV_ARGS(out));
        code->Release();
        return SUCCEEDED(hr);
    };
    if (!(build("Prepare", &pso_prepare_) && build("Composite", &pso_composite_) && build("Post", &pso_post_) &&
          build("Residual", &pso_residual_) && build("DehazeH1", &pso_dh1_) &&
          build("DehazeV", &pso_dhv_) && build("DehazeH2", &pso_dh2_)))
        return false;
    // (4.6.5) "DLSS 5 runs 1 in 2 / 1 in 3", steady: without these two it works as before
    {
        auto build_opt = [&](const char* entry, ID3D12PipelineState** out) -> bool {
            ID3DBlob *code = nullptr, *errors = nullptr;
            HRESULT hr = compile(kEngineHlsl, sizeof(kEngineHlsl) - 1, "engine.hlsl", nullptr, nullptr, entry, "cs_5_0",
                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
            if (SUCCEEDED(hr)) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = root_;
                pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
                hr = device_->CreateComputePipelineState(&pd, IID_PPV_ARGS(out));
            } else {
                Log("engine: shader %s: %s", entry, errors ? (const char*)errors->GetBufferPointer() : "compile failed");
            }
            if (code) code->Release();
            if (errors) errors->Release();
            return SUCCEEDED(hr) && *out;
        };
        if (!(build_opt("ResidualT", &pso_residual_t_) && build_opt("ResidDelta", &pso_resid_delta_) && build_opt("ResidModel", &pso_resid_model_) &&
              build_opt("ReuseMask", &pso_reuse_mask_))) {
            Log("engine: the passes that steady \"DLSS 5 runs 1 in 2 / 1 in 3\" could not be built - it works as in 4.6.4");
            if (pso_residual_t_) { pso_residual_t_->Release(); pso_residual_t_ = nullptr; }
            if (pso_resid_delta_) { pso_resid_delta_->Release(); pso_resid_delta_ = nullptr; }
            if (pso_resid_model_) { pso_resid_model_->Release(); pso_resid_model_ = nullptr; }
            if (pso_reuse_mask_) { pso_reuse_mask_->Release(); pso_reuse_mask_ = nullptr; }
        }
    }

    // DLSS Quality and Ray Reconstruction: without these DLSS SR works as DLAA only
    {
        struct { const char* entry; ID3D12PipelineState** pso; } opt[] = {
            {"LoUp", &pso_lo_up_}, {"RrIn", &pso_rr_in_}, {"RrAlbedo", &pso_rr_alb_}, {"RrConst", &pso_rr_const_}, {"RrOut", &pso_rr_out_}};
        for (auto& o : opt) {
            const NrState st = state_;
            if (!build(o.entry, o.pso)) { Log("engine: shader %s could not be built (%s)", o.entry, message_); *o.pso = nullptr; state_ = st; message_[0] = 0; }
        }
    }

    {   // RTX Video Super Resolution
        struct { const char* entry; ID3D12PipelineState** pso; } opt[] = {{"VsrIn", &pso_vsr_in_}, {"VsrOut", &pso_vsr_out_}};
        for (auto& o : opt) {
            const NrState st = state_;
            if (!build(o.entry, o.pso)) { Log("engine: shader %s could not be built (%s)", o.entry, message_); *o.pso = nullptr; state_ = st; message_[0] = 0; }
        }
    }

    // store pass (render target) for formats without typed UAV stores
    {
        ID3DBlob* errors = nullptr;
        if (FAILED(compile(kStoreHlsl, sizeof(kStoreHlsl) - 1, "store.hlsl", nullptr, nullptr, "StoreVS", "vs_5_0",
                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs_store_, &errors)) ||
            FAILED(compile(kStoreHlsl, sizeof(kStoreHlsl) - 1, "store.hlsl", nullptr, nullptr, "StorePS", "ps_5_0",
                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps_store_, &errors)))
            Log("engine: store shaders: %s", errors ? (const char*)errors->GetBufferPointer() : "compile failed");
        if (errors) errors->Release();
        D3D12_DESCRIPTOR_RANGE one{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER gp{};
        gp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        gp.DescriptorTable.NumDescriptorRanges = 1;
        gp.DescriptorTable.pDescriptorRanges = &one;
        gp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC gd{1, &gp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ID3DBlob* gblob = nullptr;
        if (SUCCEEDED(serialize(&gd, D3D_ROOT_SIGNATURE_VERSION_1, &gblob, nullptr))) {
            device_->CreateRootSignature(0, gblob->GetBufferPointer(), gblob->GetBufferSize(), IID_PPV_ARGS(&root_gfx_));
            gblob->Release();
        }
        D3D12_DESCRIPTOR_HEAP_DESC rh{};
        rh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rh.NumDescriptors = (UINT)desc_used_.size();
        device_->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtv_heap_));
        rtv_size_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    return true;
}

void Engine::Configure(const Settings& s) {
    std::lock_guard<std::mutex> l(mutex_);
    ConfigureLocked(s);
}

namespace {
bool HeavyDiffers(const Settings& a, const Settings& b) {
    return a.working_scale != b.working_scale || a.fovea_width != b.fovea_width || a.fovea_height != b.fovea_height ||
           a.outer_scale != b.outer_scale || a.preset != b.preset || a.fovea_guard != b.fovea_guard || a.dlss_sr != b.dlss_sr ||
           a.dlss_sr_mode != b.dlss_sr_mode || a.dlss_sr_preset != b.dlss_sr_preset || a.dlss_rr != b.dlss_rr || a.dlss_rr_preset != b.dlss_rr_preset ||
           a.nr_pass_balance != b.nr_pass_balance || a.passes != b.passes || a.dlss_only != b.dlss_only ||
           (a.vsr > 0) != (b.vsr > 0) || a.vsr_source != b.vsr_source;
}
void CopyHeavy(Settings& d, const Settings& f) {
    d.working_scale = f.working_scale; d.fovea_width = f.fovea_width; d.fovea_height = f.fovea_height;
    d.outer_scale = f.outer_scale; d.preset = f.preset; d.fovea_guard = f.fovea_guard;
    d.dlss_sr = f.dlss_sr; d.dlss_sr_mode = f.dlss_sr_mode; d.dlss_sr_preset = f.dlss_sr_preset;
    d.dlss_rr = f.dlss_rr; d.dlss_rr_preset = f.dlss_rr_preset; d.nr_pass_balance = f.nr_pass_balance; d.passes = f.passes; d.dlss_only = f.dlss_only;
    if ((d.vsr > 0) != (f.vsr > 0)) d.vsr = f.vsr; // (another level needs no new textures)
    d.vsr_source = f.vsr_source;
}
constexpr ULONGLONG kSettleMs = 400;
} // namespace

void Engine::ApplySettledLocked() {
    if (!heavy_pending_ || GetTickCount64() - heavy_changed_at_ < kSettleMs) return;
    heavy_pending_ = false;
    if (!HeavyDiffers(settings_, pending_heavy_)) return;
    CopyHeavy(settings_, pending_heavy_);
}

void Engine::ConfigureLocked(const Settings& in) {
    Settings s = in;
    if (FxWanted(s)) FxWarmUp(); // post effects switched on: their shaders compile in the background now
    if (configured_ && HeavyDiffers(s, heavy_pending_ ? pending_heavy_ : settings_)) {
        pending_heavy_ = s;
        heavy_changed_at_ = GetTickCount64();
        heavy_pending_ = true;
    }
    if (configured_ && heavy_pending_) CopyHeavy(s, settings_); // keep what runs until the change settles
    configured_ = true;
    if (!in.enabled && !in.post && !selftest_ && (!eyes_.empty() || !fg_views_.empty()) && !idle_watch_.exchange(true))
        SafeDetach("engine: idle", [this] { IdleWatch(); }, [this] { idle_watch_ = false; });
    bool dll_changed = s.nr_dll != settings_.nr_dll;
    settings_ = s;
    if (dll_changed && !ngx_.Ready() && ngx_loading_ != 1) {
        ngx_ = ngx::Runtime(); // retry with the new path
        ngx_loading_ = 0;
        if (state_ == NrState::MissingDll || state_ == NrState::InitFailed) state_ = NrState::Idle;
    }
}

void Engine::WaitIdle() {
    if (!queue_ || !ring_fence_) return;
    if (park_.on) FlushPairLocked();
    SyncFgQueue();
    uint64_t v = ++ring_counter_;
    queue_->Signal(ring_fence_, v);
    // until the GPU is really done (resources are released after this): a slow GPU can
    // take longer than 2 s for a large step - the old 2 s limit then let buffers
    // still in use be freed (garbage frames, crashes). Up to 20 s, or a lost device.
    WaitRing(v, 20000);
}

bool Engine::WaitRing(uint64_t value, uint32_t ms) { return WaitFence(ring_fence_, value, ms); }
bool Engine::WaitFence(ID3D12Fence* f, uint64_t value, uint32_t ms) { // (or the GPU device is lost)
    const ULONGLONG end = GetTickCount64() + ms;
    while (f->GetCompletedValue() < value) {
        const ULONGLONG now = GetTickCount64();
        if (now >= end || (device_ && device_->GetDeviceRemovedReason() != S_OK)) return false;
        ResetEvent(ring_event_);
        if (FAILED(f->SetEventOnCompletion(value, ring_event_))) Sleep(1);
        else WaitForSingleObject(ring_event_, (DWORD)std::min<ULONGLONG>(end - now, 100)); // (woken early by an older wait: asked again)
    }
    return true;
}

// ---------------------------------------------------------------------------
// resources
// ---------------------------------------------------------------------------
uint64_t Engine::RetireMark() {
    // a held-back eye (both eyes in one DLSS 5 run) goes first: what is retired here may be in its lists
    if (park_.on) FlushPairLocked();
    SyncFgQueue(); // (what is retired may be in a made frame's list on the other queue)
    const uint64_t v = ++ring_counter_;
    if (queue_ && ring_fence_) queue_->Signal(ring_fence_, v);
    return v;
}

void Engine::CollectRetired(bool all) {
    NvofCollect(all);
    // models made for eyes released meanwhile: freed like any other once done
    for (auto it = nr_orphans_.begin(); it != nr_orphans_.end();) {
        if ((*it)->state.load(std::memory_order_acquire) != 2) { ++it; continue; }
        if ((*it)->ok) {
            Retired r;
            r.features.push_back((*it)->h_out);
            r.params.push_back((*it)->p);
            r.value = RetireMark();
            retired_.push_back(std::move(r));
        }
        it = nr_orphans_.erase(it);
    }
    if (retired_.empty()) return;
    // (NGX calls: with its lock - a model being made meanwhile: freed on a later frame, not waited for)
    std::unique_lock<std::recursive_mutex> ng(ngx_mx_, std::defer_lock);
    const bool have_ngx = all ? (ng.lock(), true) : ng.try_lock();
    std::unique_lock<std::mutex> vg(vsr_mx_, std::defer_lock);
    const bool have_vsr = all ? (vg.lock(), true) : vg.try_lock();
    const uint64_t done = ring_fence_ ? ring_fence_->GetCompletedValue() : UINT64_MAX;
    for (auto it = retired_.begin(); it != retired_.end();) {
        if (!all && done < it->value) { ++it; continue; }
        if (!have_ngx && (!it->features.empty() || !it->params.empty())) { ++it; continue; }
        if (!have_vsr && (!it->vs_features.empty() || !it->vs_params.empty())) { ++it; continue; }
        if (!all && (ngx_made_open_ || done < ngx_made_value_) &&
            (!it->features.empty() || !it->sr_features.empty() || !it->rr_features.empty())) { ++it; continue; }
        for (ngx::Handle* h : it->features) ngx_.Release(h);
        for (ngx::Params& p : it->params) ngx_.Destroy(p);
        for (ngx::Handle* h : it->dg_features) dlssg_.Release(h);
        for (ngx::Params& p : it->dg_params) dlssg_.Destroy(p);
        for (ngx::Handle* h : it->sr_features) dlss_sr_.Release(h);
        for (ngx::Params& p : it->sr_params) dlss_sr_.Destroy(p);
        for (ngx::Handle* h : it->rr_features) dlss_rr_.Release(h);
        for (ngx::Params& p : it->rr_params) dlss_rr_.Destroy(p);
        for (ngx::Handle* h : it->vs_features) vsr_.Release(h);
        for (ngx::Params& p : it->vs_params) vsr_.Destroy(p);
        for (IUnknown* u : it->objs) u->Release();
        if (it->desc_slot >= 0) desc_used_[it->desc_slot] = false;
        it = retired_.erase(it);
    }
}

void Engine::ReleaseEyeResources(Eye& e, bool keep_features) {
    // No queue stall: everything goes to the retired list and is freed once
    // the GPU is past this point (the eye's commands so far)
    Retired r;
    for (int p = 0; p < Eye::kSlots && !keep_features; ++p) {
        if (e.job[p]) { nr_orphans_.push_back(e.job[p]); e.job[p].reset(); } // (being made: freed when done)
        if (e.feature[p]) { r.features.push_back(e.feature[p]); e.feature[p] = nullptr; }
        if (e.params[p].raw()) { r.params.push_back(e.params[p]); e.params[p] = ngx::Params(); }
        e.fkey[p] = FeatureKey{};
        e.feature_failed[p] = false;
    }
    if (!keep_features) {
        if (e.sr) { r.sr_features.push_back(e.sr); e.sr = nullptr; }
        if (e.sr_p.raw()) { r.sr_params.push_back(e.sr_p); e.sr_p = ngx::Params(); }
        e.sr_w = e.sr_h = e.sr_ow = e.sr_oh = 0; e.sr_preset = -1; e.sr_failed = false; e.sr_reset = true;
        if (e.osr) { r.sr_features.push_back(e.osr); e.osr = nullptr; }
        if (e.osr_p.raw()) { r.sr_params.push_back(e.osr_p); e.osr_p = ngx::Params(); }
        e.osr_w = e.osr_h = 0; e.osr_failed = false;
        if (e.rr) { r.rr_features.push_back(e.rr); e.rr = nullptr; }
        if (e.rr_p.raw()) { r.rr_params.push_back(e.rr_p); e.rr_p = ngx::Params(); }
        e.rr_w = e.rr_h = e.rr_ow = e.rr_oh = 0; e.rr_preset = -1; e.rr_failed = false; e.rr_reset = true;
    }
    for (ID3D12Resource** res : {&e.in, &e.out, &e.color, &e.motion, &e.depth, &e.nrout, &e.pass_out[0], &e.pass_out[1],
                                 &e.mid, &e.stage, &e.pcolor, &e.pmotion, &e.pdepth, &e.pnrout, &e.dh1, &e.dh2, &e.dq,
                                 &e.fx, &e.sm_edges, &e.sm_blend, &e.color_prev, &e.nrout_prev, &e.nrdelta, &e.nrmodel, &e.nrmask, &e.sr_in,
                                 &e.lo_color, &e.lo_motion, &e.lo_depth, &e.lo_out, &e.rr_color, &e.rr_alb, &e.rr_nrm, &e.rr_spec,
                                 &e.vs_in, &e.vs_out, &e.vs_tile, &e.src2})
        if (*res) { r.objs.push_back(*res); *res = nullptr; }
    e.rr_const = false;
    e.sr_src_made = nullptr;
    e.stab_failed = e.stab_delta = false;
    for (auto& t : e.bd) if (t) { r.objs.push_back(t); t = nullptr; }
    for (auto& t : e.bu) if (t) { r.objs.push_back(t); t = nullptr; }
    for (ID3D12Resource** res : {&e.st_lum[0], &e.st_lum[1], &e.st_cost, &e.st_res[0], &e.st_res[1], &e.st_rb})
        if (*res) { if (*res == e.st_rb && e.st_rb_map) { e.st_rb->Unmap(0, nullptr); e.st_rb_map = nullptr; } r.objs.push_back(*res); *res = nullptr; }
    e.st_w = e.st_h = 0; e.st_have_prev = false; e.st_seen = 0;
    e.fx_bits = 0; e.fx_w = e.fx_h = 0; e.fx_gen = 0;
    for (HANDLE* h : {&e.hin, &e.hout})
        if (*h) { CloseHandle(*h); *h = nullptr; }
    for (IUnknown** u : {&e.in11, &e.out11})
        if (*u) { r.objs.push_back(*u); *u = nullptr; }
    if (e.desc_base >= 0) { r.desc_slot = e.desc_base / kDescPerEye; e.desc_base = -1; } // its descriptors may still be read
    if (!r.objs.empty() || !r.features.empty() || !r.params.empty() || !r.sr_features.empty() || !r.sr_params.empty() ||
        !r.rr_features.empty() || !r.rr_params.empty() || r.desc_slot >= 0) {
        r.value = RetireMark();
        retired_.push_back(std::move(r));
    }
    e.w = e.h = e.ww = e.wh = e.cw = e.ch = e.pw = e.ph = 0;
    e.lcw = e.lch = e.lw = e.lh = 0;
    e.vw = e.vh = e.vk = 0;
    e.rt_out = false;
    if (!keep_features) e.has_prev = false;
}

static ID3D12Resource* MakeTexture(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT f, bool uav, bool shared,
                                   D3D12_RESOURCE_STATES state, bool rt = false, bool simultaneous = true) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    if (rt) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    // D3D11 (and so every 32-bit game, which always goes through D3D11) can
    // only open a shared D3D12 texture created with simultaneous access.
    // Without it OpenSharedResource1 fails (seen on every D3D11 game).
    if (shared && simultaneous) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    ID3D12Resource* r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, shared ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE, &d, state,
                                            nullptr, IID_PPV_ARGS(&r))))
        return nullptr;
    return r;
}

// D3D11 consumers: the shared in/out textures are created by a D3D11 device on
// the engine's adapter (MISC_SHARED_NTHANDLE) and opened by D3D12. That is the
// direction every driver supports (it is how OpenXR runtimes share D3D11
// swapchains); D3D11 opening a D3D12-created texture fails on some drivers
// (E_INVALIDARG, seen on an RTX 4080 + Pimax).
bool Engine::MakeD3D11Shared(Eye& e, uint32_t w, uint32_t h, DXGI_FORMAT f, bool rt_out) {
    // The sharing device can be lost on its own (0x887A0005), with the game's device and the D3D12 one alive. It was
    // kept then: every later texture failed and the game showed its own image until it was restarted.
    static bool test_gone = false;
    auto lost = [&]() {
        auto* d = (ID3D11Device*)d3d11_;
        const HRESULT why = !d ? S_OK : test_gone ? DXGI_ERROR_DEVICE_REMOVED : d->GetDeviceRemovedReason();
        test_gone = false;
        if (why == S_OK) return false;
        const ULONGLONG now = GetTickCount64();
        Log("engine: the D3D11 sharing device was lost (0x%08lX, video memory in use %lld MB) - made anew", why, VramUsedMb());
        d->Release();
        d3d11_ = nullptr;
        const bool soon = d3d11_lost_at_ && now - d3d11_lost_at_ < 1000;
        d3d11_lost_at_ = now;
        d3d11_tried_ = soon; // (lost again at once: the next try comes a second later)
        return !soon;
    };
    if (d3d11_tried_ && !d3d11_ && d3d11_lost_at_ && GetTickCount64() - d3d11_lost_at_ >= 1000) d3d11_tried_ = false;
    lost();
    if (!d3d11_tried_) {
        d3d11_tried_ = true;
        HMODULE d11 = LoadLibraryW(L"d3d11.dll");
        HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
        using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
        auto create_factory = dxgi ? (CreateFactory1Fn)GetProcAddress(dxgi, "CreateDXGIFactory1") : nullptr;
        auto create = d11 ? (PFN_D3D11_CREATE_DEVICE)GetProcAddress(d11, "D3D11CreateDevice") : nullptr;
        IDXGIFactory4* factory = nullptr;
        IDXGIAdapter1* adapter = nullptr;
        if (create_factory && SUCCEEDED(create_factory(IID_PPV_ARGS(&factory)))) {
            factory->EnumAdapterByLuid(luid_, IID_PPV_ARGS(&adapter));
            factory->Release();
        }
        ID3D11Device* dev = nullptr;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (create && adapter &&
            SUCCEEDED(create(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, nullptr)))
            d3d11_ = dev;
        if (adapter) adapter->Release();
        Log("engine: D3D11 sharing device %s", d3d11_ ? "ready" : "unavailable");
    }
    auto* dev = (ID3D11Device*)d3d11_;
    if (!dev) return false;
    auto make = [&](bool out, IUnknown*& tex11, HANDLE& handle, ID3D12Resource*& res) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (out && !rt_out) d.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
        ID3D11Texture2D* t = nullptr;
        // tests (NVR_TEST_D3D11_LOST=n): the n-th texture finds its device removed
        static std::atomic<int> test_lost{[] { char b[16] = {}; return GetEnvironmentVariableA("NVR_TEST_D3D11_LOST", b, sizeof b) ? atoi(b) : 0; }()};
        if (test_lost > 0 && --test_lost == 0) test_gone = true;
        HRESULT hr = test_gone ? DXGI_ERROR_DEVICE_REMOVED : dev->CreateTexture2D(&d, nullptr, &t);
        IDXGIResource1* r1 = nullptr;
        if (SUCCEEDED(hr)) hr = t->QueryInterface(IID_PPV_ARGS(&r1));
        if (SUCCEEDED(hr)) hr = r1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle);
        if (r1) r1->Release();
        if (SUCCEEDED(hr)) hr = device_->OpenSharedHandle(handle, IID_PPV_ARGS(&res));
        tex11 = t;
        if (FAILED(hr)) NVR_LOG_ONCE("engine: D3D11-created shared texture failed 0x%08lX (%ux%u fmt %d)", hr, w, h, (int)f);
        return SUCCEEDED(hr);
    };
    if (make(false, e.in11, e.hin, e.in) && make(true, e.out11, e.hout, e.out)) {
        // the D3D11 device's work (texture creation) must be visible before D3D12 uses them
        ID3D11DeviceContext* ctx = nullptr;
        dev->GetImmediateContext(&ctx);
        if (ctx) { ctx->Flush(); ctx->Release(); }
        return true;
    }
    for (IUnknown** u : {&e.in11, &e.out11}) if (*u) { (*u)->Release(); *u = nullptr; }
    for (HANDLE* hh : {&e.hin, &e.hout}) if (*hh) { CloseHandle(*hh); *hh = nullptr; }
    for (ID3D12Resource** r : {&e.in, &e.out}) if (*r) { (*r)->Release(); *r = nullptr; }
    return lost() && MakeD3D11Shared(e, w, h, f, rt_out); // (once more on a new device; lost again within a second: no)
}

bool Engine::EnsureEye(Eye& e, uint32_t w, uint32_t h, uint32_t ww, uint32_t wh, PixelFormat f, bool post, bool d3d11_route,
                       uint32_t pw, uint32_t ph, uint32_t lcw, uint32_t lch, uint32_t vw, uint32_t vh, uint32_t vk) {
    const bool same_lo = e.lcw == lcw && e.lch == lch, same_vs = e.vw == vw && e.vh == vh && e.vk == vk;
    if (same_lo && same_vs && e.in && e.w == w && e.h == h && e.cw == ww && e.ch == wh && e.fmt == f && e.post == post &&
        e.d3d11_route == d3d11_route && e.pw == pw && e.ph == ph)
        return true;
    // (4.6.0) Post-processing switched off (same region): its textures are kept -
    // everything was reallocated and shared again before, a hitch each time (your FF7 Remake log: the eyes
    // made again every few seconds while settings were tried in the headset). Only what is missing is made.
    if (same_lo && same_vs && e.in && e.w == w && e.h == h && e.cw == ww && e.ch == wh && e.fmt == f && e.d3d11_route == d3d11_route && e.pw == pw &&
        e.ph == ph && (!post || e.mid)) {
        e.post = post;
        return true;
    }
    // Only the copied region changes (post-processing / outer pass / a
    // screenshot switching to the whole eye): the networks and their
    // temporal history stay, nothing hitches.
    const bool keep = same_lo && e.in && e.cw == ww && e.ch == wh && e.pw == pw && e.ph == ph;
    if (e.in || e.color) ReleaseEyeResources(e, keep);
    if (!keep) e.sized_at = GetTickCount64();

    const DXGI_FORMAT df = ToDxgi(f);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{df, {}, {}};
    if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof fs))) {
        SetError(NrState::Unsupported, "format %s is not supported on this GPU", FormatName(f));
        return false;
    }
    bool rt_out = force_rt_out_ || !(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
    if (rt_out && (!(fs.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) || !EnsureStorePso(df))) {
        SetError(NrState::Unsupported, "format %s cannot be written on this GPU", FormatName(f));
        return false;
    }

    const bool shared = !selftest_;
    e.d3d11_route = false;
    if (shared && d3d11_route && MakeD3D11Shared(e, w, h, df, rt_out)) e.d3d11_route = true;
    // Shared textures: with simultaneous access (needed by D3D11 consumers);
    // if the driver refuses that combination, without it (D3D12 / Vulkan / the
    // D3D11 path's own error then says why).
    for (int attempt = 0; attempt < (shared ? 2 : 1) && !e.d3d11_route; ++attempt) {
        const bool simultaneous = attempt == 0;
        e.in = MakeTexture(device_, w, h, df, false, shared, D3D12_RESOURCE_STATE_COMMON, false, simultaneous);
        e.out = MakeTexture(device_, w, h, df, !rt_out, shared, D3D12_RESOURCE_STATE_COMMON, rt_out, simultaneous);
        if (!shared) break;
        if (e.in && e.out && SUCCEEDED(device_->CreateSharedHandle(e.in, nullptr, GENERIC_ALL, nullptr, &e.hin)) &&
            SUCCEEDED(device_->CreateSharedHandle(e.out, nullptr, GENERIC_ALL, nullptr, &e.hout))) {
            if (!simultaneous) NVR_LOG_ONCE("engine: shared textures without simultaneous access (the driver refused it)");
            break;
        }
        if (e.hin) { CloseHandle(e.hin); e.hin = nullptr; }
        if (e.hout) { CloseHandle(e.hout); e.hout = nullptr; }
        if (e.in) { e.in->Release(); e.in = nullptr; }
        if (e.out) { e.out->Release(); e.out = nullptr; }
    }
    e.rt_out = rt_out;
    if (rt_out) e.stage = MakeTexture(device_, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    e.color = MakeTexture(device_, ww, wh, DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    e.motion = MakeTexture(device_, ww, wh, DXGI_FORMAT_R16G16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    e.depth = MakeTexture(device_, ww, wh, DXGI_FORMAT_R32_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    e.nrout = MakeTexture(device_, ww, wh, DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (lcw && lch) { // DLSS Quality: DLSS 5's own, smaller pictures
        e.lo_color = MakeTexture(device_, lcw, lch, DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        e.lo_motion = MakeTexture(device_, lcw, lch, DXGI_FORMAT_R16G16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        e.lo_depth = MakeTexture(device_, lcw, lch, DXGI_FORMAT_R32_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        e.lo_out = MakeTexture(device_, lcw, lch, DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (vw && vh) { // RTX Video Super Resolution (10 bits: no banding, and the same memory as 8)
        const bool eight = f == PixelFormat::RGBA8 || f == PixelFormat::BGRA8 || f == PixelFormat::BGRX8;
        e.vs_in = MakeTexture(device_, vw, vh, DXGI_FORMAT_R10G10B10A2_UNORM, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const Eye::VsTile tx = Eye::Tiles(vw), ty = Eye::Tiles(vh);
        if (tx.n * ty.n > 1)
            e.vs_tile = MakeTexture(device_, tx.size * vk / Eye::kVsUnit, ty.size * vk / Eye::kVsUnit, DXGI_FORMAT_R10G10B10A2_UNORM, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        e.vs_out = MakeTexture(device_, vw * vk / Eye::kVsUnit, vh * vk / Eye::kVsUnit, DXGI_FORMAT_R10G10B10A2_UNORM, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        e.src2 = MakeTexture(device_, w, h, eight ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    const bool vs_ok = !(vw && vh) || (e.vs_in && e.vs_out && e.src2 && (e.vs_tile || Eye::Tiles(vw).n * Eye::Tiles(vh).n == 1));
    const bool lo_ok = !(lcw && lch) || (e.lo_color && e.lo_motion && e.lo_depth && e.lo_out);
    if (post) {
        e.mid = MakeTexture(device_, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // Dehaze's blurred luma, all at 1/4 resolution (small: about 1 MB per eye)
        const uint32_t qw = std::max(1u, w / 4), qh = std::max(1u, h / 4);
        e.dh1 = MakeTexture(device_, qw, qh, DXGI_FORMAT_R16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        e.dh2 = MakeTexture(device_, qw, qh, DXGI_FORMAT_R16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        e.dq = MakeTexture(device_, qw, qh, DXGI_FORMAT_R16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (pw && ph) {
        e.pcolor = MakeTexture(device_, pw, ph, DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        e.pmotion = MakeTexture(device_, pw, ph, DXGI_FORMAT_R16G16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        e.pdepth = MakeTexture(device_, pw, ph, DXGI_FORMAT_R32_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        e.pnrout = MakeTexture(device_, pw, ph, DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    const bool periph_ok = !(pw && ph) || (e.pcolor && e.pmotion && e.pdepth && e.pnrout);
    if (!e.in || !e.out || !e.color || !e.motion || !e.depth || !e.nrout || (post && (!e.mid || !e.dh1 || !e.dh2 || !e.dq)) || (rt_out && !e.stage) || !periph_ok || !lo_ok || !vs_ok) {
        SetError(NrState::Unsupported, "texture allocation failed (%ux%u %s)", w, h, FormatName(f));
        ReleaseEyeResources(e);
        return false;
    }
    if (shared && (!e.hin || !e.hout)) {
        SetError(NrState::Unsupported, "CreateSharedHandle failed (driver cannot share textures between APIs)");
        ReleaseEyeResources(e);
        eye_retry_after_ = GetTickCount64() + 5000;
        return false;
    }
    if (shared && !e.fence) {
        if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&e.fence))) ||
            FAILED(device_->CreateSharedHandle(e.fence, nullptr, GENERIC_ALL, nullptr, &e.hfence))) {
            SetError(NrState::Unsupported, "shared fence creation failed");
            ReleaseEyeResources(e);
            return false;
        }
        e.value = 0;
    }

    // descriptors (tables of 3; see kD* below):
    //  SRV  prepare [0] in [1] - [2] -   | composite [3] in [4] nrout [5] pnrout | post [6] mid [7] - [8] -
    //  UAV  prepare [9] color [10] motion [11] depth | out [12] out/stage [13] - [14] -
    //       mid [15] mid [16] - [17] -   | outer prepare [18] pcolor [19] pmotion [20] pdepth
    //  [21] stage SRV (store pass)
    int block = -1;
    for (size_t i = 0; i < desc_used_.size(); ++i)
        if (!desc_used_[i]) { block = (int)i; break; }
    if (block < 0) { SetError(NrState::Unsupported, "out of descriptors"); ReleaseEyeResources(e); return false; }
    desc_used_[block] = true;
    e.desc_base = block * kDescPerEye;
    D3D12_CPU_DESCRIPTOR_HANDLE base = heap_->GetCPUDescriptorHandleForHeapStart();
    auto at = [&](int i) { D3D12_CPU_DESCRIPTOR_HANDLE h = base; h.ptr += (SIZE_T)(e.desc_base + i) * desc_size_; return h; };
    auto srv = [&](ID3D12Resource* r, DXGI_FORMAT fmt, int slot) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(r, &d, at(slot));
    };
    auto uav = [&](ID3D12Resource* r, DXGI_FORMAT fmt, int slot) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(r, nullptr, &d, at(slot));
    };
    const DXGI_FORMAT F16 = DXGI_FORMAT_R16G16B16A16_FLOAT, F2 = DXGI_FORMAT_R16G16_FLOAT, F1 = DXGI_FORMAT_R32_FLOAT;
    ID3D12Resource* const pic = e.pic(); // (with Video Super Resolution on: the picture with its result)
    const DXGI_FORMAT pf = e.src2 ? e.src2->GetDesc().Format : df;
    srv(pic, pf, 0); srv(nullptr, F16, 1); srv(nullptr, F16, 2);
    srv(pic, pf, 3); srv(e.nrout, F16, 4); srv(e.pnrout, F16, 5);
    srv(e.mid, F16, 6); srv(e.dq, DXGI_FORMAT_R16_FLOAT, 7); srv(pic, pf, 8); // (Post: composited image, Dehaze's dq, the eye itself)
    uav(e.color, F16, 9); uav(e.motion, F2, 10); uav(e.depth, F1, 11);
    if (e.rt_out) uav(e.stage, F16, 12);
    else uav(e.out, df, 12);
    uav(nullptr, F2, 13); uav(nullptr, F1, 14);
    uav(e.mid, F16, 15); uav(nullptr, F2, 16); uav(nullptr, F1, 17);
    uav(e.pcolor, F16, 18); uav(e.pmotion, F2, 19); uav(e.pdepth, F1, 20);
    srv(e.stage, F16, 21); // store pass input (rt_out)
    // [22]..[27] -
    uav(nullptr, F16, 22); uav(nullptr, F2, 23); uav(nullptr, F1, 24);
    srv(nullptr, F16, 25); srv(nullptr, F16, 26); srv(nullptr, F16, 27);
    // Post straight from the eye (4.6.0: with Dehaze too): [28] in [29] dq [30] -
    srv(pic, pf, 28); srv(e.dq, DXGI_FORMAT_R16_FLOAT, 29); srv(nullptr, F16, 30);
    // (4.6.5) the composite's second table: [160] color (DLSS 5's last input) [161] - [162] - ; the rest of 160..175 is
    // written when "DLSS 5 runs 1 in 2 / 1 in 3" is first used (EnsureStab)
    srv(e.color, F16, kStabWas); srv(nullptr, F16, kStabWas + 1); srv(nullptr, F16, kStabWas + 2);
    // residual pass: [32] color SRV | [35] nrout UAV ; outer: [38] pcolor SRV | [41] pnrout UAV
    srv(e.color, F16, 32); srv(nullptr, F16, 33); srv(nullptr, F16, 34);
    uav(e.nrout, F16, 35); uav(nullptr, F2, 36); uav(nullptr, F1, 37);
    srv(e.pcolor, F16, 38); srv(nullptr, F16, 39); srv(nullptr, F16, 40);
    uav(e.pnrout, F16, 41); uav(nullptr, F2, 42); uav(nullptr, F1, 43);
    // Dehaze: [44..46] -, -, dh1 UAV | [47] dh1 SRV | [50..52] -, -, dh2 UAV | [53] dh2 SRV | [56..58] -, -, dq UAV
    const DXGI_FORMAT R16 = DXGI_FORMAT_R16_FLOAT;
    uav(nullptr, F16, 44); uav(nullptr, F2, 45); uav(e.dh1, R16, 46);
    srv(e.dh1, R16, 47); srv(nullptr, F16, 48); srv(nullptr, F16, 49);
    uav(nullptr, F16, 50); uav(nullptr, F2, 51); uav(e.dh2, R16, 52);
    srv(e.dh2, R16, 53); srv(nullptr, F16, 54); srv(nullptr, F16, 55);
    uav(nullptr, F16, 56); uav(nullptr, F2, 57); uav(e.dq, R16, 58);
    // DLSS Quality
    uav(e.lo_color, F16, kLoPrepOut); uav(e.lo_motion, F2, kLoPrepOut + 1); uav(e.lo_depth, F1, kLoPrepOut + 2);
    srv(e.color, F16, kLoUpIn); srv(e.lo_color, F16, kLoUpIn + 1); srv(e.lo_out, F16, kLoUpIn + 2);
    const DXGI_FORMAT R10 = DXGI_FORMAT_R10G10B10A2_UNORM;
    srv(e.in, df, kVsSrc); srv(e.vs_out, R10, kVsSrc + 1); srv(nullptr, F16, kVsSrc + 2);
    uav(e.vs_in, R10, kVsIn); uav(nullptr, F2, kVsIn + 1); uav(nullptr, F1, kVsIn + 2);
    uav(e.src2, e.src2 ? pf : F16, kVsPic); uav(nullptr, F2, kVsPic + 1); uav(nullptr, F1, kVsPic + 2);
    e.have_resid = e.have_outer_resid = false;
    if (e.rt_out) {
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += (SIZE_T)block * rtv_size_;
        D3D12_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = df;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        device_->CreateRenderTargetView(e.out, &rd, rtv);
    }

    e.w = w; e.h = h; e.ww = ww; e.wh = wh; e.cw = ww; e.ch = wh; e.fmt = f; e.post = post; e.pw = pw; e.ph = ph;
    e.lcw = e.lw = lcw; e.lch = e.lh = lch; e.vw = vw; e.vh = vh; e.vk = vk;
    e.generation = ++g_generation;
    if (!keep) {
        for (bool& r : e.need_reset) r = true;
        e.has_prev = false;
    }
    Log("engine: eye %llu region %ux%u, NR %ux%u%s%s, %s%s%s", (unsigned long long)e.key, w, h, lcw ? lcw : ww, lch ? lch : wh,
        lcw ? (" -> DLSS " + std::to_string(ww) + "x" + std::to_string(wh)).c_str() : "",
        pw ? (" + outer " + std::to_string(pw) + "x" + std::to_string(ph)).c_str() : "", FormatName(f),
        rt_out ? " (written by a render-target pass: no compute writes for this format)" : "",
        !shared ? "" : e.d3d11_route ? ", shared from D3D11" : d3d11_route ? ", shared from D3D12 (D3D11 route failed)" : "");
    return true;
}

static ngx::Result ScalingRatioCallback(ngx::Parameter* p) {
    ngx::Params params(p);
    float scale = 1.0f;
    if (!ngx::Ok(params.GetF("DLSSNR.Scale", &scale))) scale = 1.0f;
    params.SetF("DLSSNR.ScalingRatio", std::clamp(scale, 0.1f, 1.0f));
    return ngx::kSuccess;
}

// As RenoDX's DLSS addon (build 2026-10-25) sets them per evaluation: Enabled 1,
// Intensity, GlobalToneStrength 1.0 (always), Local Tone / Structure, the
// character (skin) strength only with the auto mask (0 without it), Style as an
// int ("Model A / B / C" in the addon), the render preset as an int (#1-#3).
static void SetTuning(const ngx::Params& p, const Settings& s) {
    p.SetI("DLSSNR.Hint.Render.Preset", s.preset);
    p.SetU("DLSSNR.Enabled", 1u);
    p.SetF("DLSSNR.Intensity", s.intensity);
    p.SetF("DLSSNR.GlobalToneStrength", 1.0f);
    p.SetF("DLSSNR.LocalToneStrength", s.local_tone);
    p.SetF("DLSSNR.LocalStructureStrength", s.local_structure);
    p.SetF("DLSSNR.SkinStructureStrength", s.auto_mask ? s.skin_structure : 0.0f);
    p.SetP("DLSSNR.ControlMask", nullptr);
    p.SetU("DLSSNR.UseAutoMask", s.auto_mask ? 1u : 0u);
    p.SetI("DLSSNR.Style", s.style);
    p.SetU("DLSSNR.UICorrection", s.ui_correction ? 1u : 0u);
}

bool Engine::EnsurePassOutput(Eye& e, int i) {
    if (e.pass_out[i]) return true;
    e.pass_out[i] = MakeTexture(device_, e.ncw(), e.nch(), DXGI_FORMAT_R16G16B16A16_FLOAT, true, false,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!e.pass_out[i]) Log("engine: intermediate texture %d allocation failed; fewer passes", i + 1);
    return e.pass_out[i] != nullptr;
}

// (4.6.5) "DLSS 5 runs 1 in 2 / 1 in 3", steady: five more textures an eye (about two and a half of DLSS 5's
// input in memory), made the first time DLSS 5 does not run on every frame - nobody else pays for them. Their
// descriptors go into slots nothing recorded so far reads, so nothing in flight sees them change.
bool Engine::EnsureStab(Eye& e) {
    if (e.color_prev) return true;
    if (e.stab_failed || !pso_residual_t_ || !pso_resid_delta_ || !pso_resid_model_ || !pso_reuse_mask_ || !e.in || !e.color || !e.nrout || !e.motion || e.desc_base < 0 || !e.cw || !e.ch) return false;
    const DXGI_FORMAT F16 = DXGI_FORMAT_R16G16B16A16_FLOAT, F2 = DXGI_FORMAT_R16G16_FLOAT, F1 = DXGI_FORMAT_R32_FLOAT;
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    e.color_prev = MakeTexture(device_, e.cw, e.ch, F16, false, false, rest);
    e.nrout_prev = MakeTexture(device_, e.cw, e.ch, F16, false, false, rest);
    e.nrdelta = MakeTexture(device_, (e.cw + 1) / 2, (e.ch + 1) / 2, F16, true, false, rest);
    e.nrmodel = MakeTexture(device_, (e.cw + 3) / 4, 2 * ((e.ch + 3) / 4), F16, true, false, rest);
    e.nrmask = MakeTexture(device_, (e.cw + 7) / 8, (e.ch + 7) / 8, DXGI_FORMAT_R16_FLOAT, true, false, rest);
    if (!e.color_prev || !e.nrout_prev || !e.nrdelta || !e.nrmodel || !e.nrmask) {
        for (ID3D12Resource** r : {&e.color_prev, &e.nrout_prev, &e.nrdelta, &e.nrmodel, &e.nrmask})
            if (*r) { (*r)->Release(); *r = nullptr; }
        e.stab_failed = true;
        Log("engine: no memory for the textures that steady \"DLSS 5 runs 1 in 2 / 1 in 3\" (%ux%u) - it works as in 4.6.4", e.cw, e.ch);
        return false;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE base = heap_->GetCPUDescriptorHandleForHeapStart();
    auto at = [&](int i) { D3D12_CPU_DESCRIPTOR_HANDLE h = base; h.ptr += (SIZE_T)(e.desc_base + i) * desc_size_; return h; };
    auto srv = [&](ID3D12Resource* r, DXGI_FORMAT fmt, int slot) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(r, &d, at(slot));
    };
    auto uav = [&](ID3D12Resource* r, DXGI_FORMAT fmt, int slot) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(r, nullptr, &d, at(slot));
    };
    const DXGI_FORMAT R16 = DXGI_FORMAT_R16_FLOAT;
    srv(e.nrmask, R16, kStabComp); srv(e.nrdelta, F16, kStabComp + 1); srv(e.nrmodel, F16, kStabComp + 2);
    srv(e.nrout_prev, F16, kStabResidT2); srv(nullptr, F16, kStabResidT2 + 1); srv(nullptr, F16, kStabResidT2 + 2);
    srv(e.color, F16, kStabResidT); srv(e.color_prev, F16, kStabResidT + 1); srv(e.motion, F2, kStabResidT + 2);
    srv(e.nrout, F16, kStabDeltaIn); srv(e.nrout_prev, F16, kStabDeltaIn + 1); srv(e.motion, F2, kStabDeltaIn + 2);
    uav(e.nrdelta, F16, kStabDeltaOut); uav(nullptr, F2, kStabDeltaOut + 1); uav(nullptr, F1, kStabDeltaOut + 2);
    srv(e.color, F16, kStabModelIn); srv(e.nrout, F16, kStabModelIn + 1); srv(e.motion, F2, kStabModelIn + 2);
    uav(e.nrmodel, F16, kStabModelOut); uav(nullptr, F2, kStabModelOut + 1); uav(nullptr, F1, kStabModelOut + 2);
    srv(e.color_prev, F16, kStabModelIn2); srv(nullptr, F16, kStabModelIn2 + 1); srv(nullptr, F16, kStabModelIn2 + 2);
    srv(e.pic(), e.pic_fmt(), kStabMaskIn); srv(e.color, F16, kStabMaskIn + 1); srv(nullptr, F16, kStabMaskIn + 2);
    uav(nullptr, F16, kStabMaskOut); uav(nullptr, F2, kStabMaskOut + 1); uav(e.nrmask, R16, kStabMaskOut + 2);
    e.stab_delta = false;
    return true;
}

// Graphics pipeline that copies `stage` into a render target of format `f`
// (full-screen triangle, Load in the pixel shader: pixel-exact, no filtering).
bool Engine::EnsureStorePso(DXGI_FORMAT f) {
    auto it = pso_store_.find(f);
    if (it != pso_store_.end()) return it->second != nullptr;
    pso_store_[f] = nullptr;
    if (!root_gfx_ || !vs_store_ || !ps_store_) return false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root_gfx_;
    pd.VS = {vs_store_->GetBufferPointer(), vs_store_->GetBufferSize()};
    pd.PS = {ps_store_->GetBufferPointer(), ps_store_->GetBufferSize()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = f;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = nullptr;
    if (FAILED(device_->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)))) {
        Log("engine: store pipeline for format %d failed", (int)f);
        return false;
    }
    pso_store_[f] = pso;
    return true;
}

bool Engine::CreateNr(ID3D12GraphicsCommandList* list, uint32_t W, uint32_t H, ngx::Params& p_out, ngx::Handle*& h_out, const char* what) {
    std::lock_guard<std::recursive_mutex> ng(ngx_mx_);
    ngx_made_open_ = true;
    std::string err;
    if (!CreateNrWith(settings_, list, W, H, p_out, h_out, &err)) {
        SetError(NrState::FeatureFailed, "%s (%ux%u, %s)", err.c_str(), W, H, what);
        return false;
    }
    ++features_made_;
    return true;
}

// (with ngx_mx_ held; no engine state written: also run on a thread of its own)
bool Engine::CreateNrWith(const Settings& s, ID3D12GraphicsCommandList* list, uint32_t W, uint32_t H, ngx::Params& p_out, ngx::Handle*& h_out,
                          std::string* err) {
    h_out = nullptr;
    ngx::Params p = ngx_.Allocate();
    if (!p.raw()) { if (err) *err = "AllocateParameters failed"; return false; }
    p.SetU("Width", W); p.SetU("Height", H); p.SetU("OutWidth", W); p.SetU("OutHeight", H);
    p.SetU("DLSSNR.Width", W); p.SetU("DLSSNR.Height", H);
    p.SetU("DLSSNR.InputWidth", W); p.SetU("DLSSNR.InputHeight", H);
    p.SetU("DLSSNR.OutputWidth", W); p.SetU("DLSSNR.OutputHeight", H);
    p.SetU("DLSSNR.Output.Width", W); p.SetU("DLSSNR.Output.Height", H);
    p.SetF("DLSSNR.ScalingRatio", 1.0f);
    p.SetF("DLSSNR.Scale", 1.0f);
    p.SetU("DLSSNR.Upscaling", 0u);
    p.SetU("DLSSNR.Enabled", 1u);
    SetTuning(p, s);
    p.SetP("DLSSNRComputeScalingRatioCallback", (void*)&ScalingRatioCallback);
    p.SetU("PerfQualityValue", 0u);
    p.SetU("DLSS.Feature.Create.Flags", s.ngx_create_flags);
    p.SetU("CreationNodeMask", 1u);
    p.SetU("VisibilityNodeMask", 1u);
    // NGX keeps a released feature's video memory for reuse unless told
    // otherwise: every rebuild at another size (NR resolution, fovea size,
    // passes, preset) then left its buffers behind - hundreds of MB each at
    // VR eye sizes. Same switch DLSS integrations set (NVSDK_NGX_Parameter_
    // FreeMemOnReleaseFeature).
    p.SetU("FreeMemOnReleaseFeature", 1u);
    ngx::Handle* h = nullptr;
    ngx::Result r = ngx_.Create(list, p, &h);
    if (!ngx::Ok(r) || !h) {
        ngx_.Destroy(p);
        if (err) { char b[96]; snprintf(b, sizeof b, "DLSS-NR feature creation failed 0x%08X", r); *err = b; }
        return false;
    }
    p_out = p;
    h_out = h;
    return true;
}

// A model made on a thread of its own: its own command list on the engine's queue, waited for there
void Engine::RunNrJob(NrJob& j) {
    std::lock_guard<std::recursive_mutex> ng(ngx_mx_);
    j.ok = false;
    if (!bg_alloc_) {
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&bg_alloc_))) ||
            FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, bg_alloc_, nullptr, IID_PPV_ARGS(&bg_list_))) ||
            FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&bg_fence_)))) {
            j.err = "no command list for it";
            j.state.store(2, std::memory_order_release);
            return;
        }
        bg_list_->Close();
    }
    if (bg_fence_->GetCompletedValue() < bg_value_) { // (the last one's list must be done before its allocator is reused)
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ev) { bg_fence_->SetEventOnCompletion(bg_value_, ev); WaitForSingleObject(ev, 10000); CloseHandle(ev); }
    }
    bg_alloc_->Reset();
    bg_list_->Reset(bg_alloc_, nullptr);
    {   // tests (NVR_TEST_SLOW_MODEL_MS): NGX taking that long to make a model
        static const int slow = [] { char b[16] = {}; return GetEnvironmentVariableA("NVR_TEST_SLOW_MODEL_MS", b, sizeof b) ? atoi(b) : 0; }();
        if (slow > 0) Sleep((DWORD)slow);
    }
    j.ok = CreateNrWith(j.s, bg_list_, j.w, j.h, j.p, j.h_out, &j.err);
    if (SUCCEEDED(bg_list_->Close())) {
        ID3D12CommandList* lists[] = {bg_list_};
        queue_->ExecuteCommandLists(1, lists);
    }
    queue_->Signal(bg_fence_, ++bg_value_);
    if (bg_fence_->GetCompletedValue() < bg_value_) { // (its first use waits for the GPU part of the creation)
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ev) { bg_fence_->SetEventOnCompletion(bg_value_, ev); WaitForSingleObject(ev, 10000); CloseHandle(ev); }
    }
    j.state.store(2, std::memory_order_release);
}

ngx::Result Engine::EvalNr(ID3D12GraphicsCommandList* list, ngx::Handle* f, const ngx::Params& p, ID3D12Resource* color, ID3D12Resource* out,
                           ID3D12Resource* motion, ID3D12Resource* depth, uint32_t W, uint32_t H, float mx, float my, bool reset, int pass) {
    p.SetRes("DLSSNR.Color", color);
    p.SetRes("DLSSNR.Output", out);
    p.SetRes("DLSSNR.MVec", motion);
    p.SetRes("DLSSNR.Depth", depth);
    for (const char* pre : {"DLSSNR.Color", "DLSSNR.Output", "DLSSNR.Depth", "DLSSNR.MVec"}) {
        char k[64];
        snprintf(k, sizeof k, "%sSubrectBaseX", pre); p.SetU(k, 0u);
        snprintf(k, sizeof k, "%sSubrectBaseY", pre); p.SetU(k, 0u);
        snprintf(k, sizeof k, "%sSubrectWidth", pre); p.SetU(k, W);
        snprintf(k, sizeof k, "%sSubrectHeight", pre); p.SetU(k, H);
    }
    p.SetF("DLSSNR.MVecScaleX", mx); // vectors are stored in region UV
    p.SetF("DLSSNR.MVecScaleY", my);
    p.SetU("DLSSNR.DepthInverted", 0u);
    p.SetU("DLSSNR.Enabled", 1u);
    p.SetU("DLSSNR.Reset", reset ? 1u : 0u);
    p.SetF("DLSSNR.ScalingRatio", 1.0f);
    p.SetF("DLSSNR.Scale", 1.0f);
    p.SetU("DLSSNR.Upscaling", 0u);
    SetTuning(p, settings_);
    // Passes 2+ keep the profile but not its local tone: tone darkens a
    // little on every pass and would stack (NeuralScreen measured mean
    // luminance 0.988 -> 0.978 -> 0.970 for 1, 2, 3 passes).
    if (pass > 0 && pass < 3) p.SetF("DLSSNR.LocalToneStrength", 0.0f);
    // Balanced passes run on fewer, larger pixels: fine structure strengthened again on every one of them turns
    // into a coarse grain (stone, roof tiles). Passes 2+ add less of it there.
    if (pass > 0 && pass < 3 && PassBalance(settings_) < 1.f) {
        static const float test_k = [] { wchar_t b[16] = {}; return GetEnvironmentVariableW(L"NVR_TEST_PASS_STRUCT", b, 16) ? (float)_wtof(b) : -1.f; }();
        p.SetF("DLSSNR.LocalStructureStrength", settings_.local_structure * (test_k >= 0.f ? test_k : kBalancedStructure));
    }
    return ngx_.Evaluate(list, f, p);
}

bool Engine::EnsureFeature(Eye& e, ID3D12GraphicsCommandList* list, int pass) {
    const Settings& s = settings_;
    FeatureKey k;
    const bool outer = pass == Eye::kPeriph;
    k.ww = outer ? e.pw : e.ncw(); k.wh = outer ? e.ph : e.nch(); k.preset = (uint32_t)s.preset; k.style = (uint32_t)s.style;
    k.flags = s.ngx_create_flags; k.intensity = s.intensity; k.tone = s.local_tone;
    k.structure = s.local_structure; k.skin = s.skin_structure; k.auto_mask = s.auto_mask; k.ui = s.ui_correction;
    if (e.feature[pass] && e.fkey[pass] == k) return true;
    if (e.feature_failed[pass] && e.fkey[pass] == k) return false;
    if (e.feature[pass] || e.params[pass].raw()) {
        // the old feature is freed once the GPU is done with it (no stall)
        Retired r;
        if (e.feature[pass]) r.features.push_back(e.feature[pass]);
        if (e.params[pass].raw()) r.params.push_back(e.params[pass]);
        r.value = RetireMark();
        retired_.push_back(std::move(r));
        e.feature[pass] = nullptr;
        e.params[pass] = ngx::Params();
    }
    e.fkey[pass] = k;
    e.feature_failed[pass] = false;
    char what[24] = "outer";
    if (!outer) snprintf(what, sizeof what, "pass %d", pass + 1);
    ngx::Params p;
    ngx::Handle* h = nullptr;
    if (!selftest_ || async_test_) {
        // made on a thread of its own: this frame (and the next, until it is ready) shows the game's image
        std::shared_ptr<NrJob>& job = e.job[pass];
        if (job && job->state.load(std::memory_order_acquire) == 2) {
            std::shared_ptr<NrJob> done = job;
            job.reset();
            if (done->ok && done->w == k.ww && done->h == k.wh && done->preset == k.preset && done->flags == k.flags) {
                p = done->p;
                h = done->h_out;
                ++features_made_;
            } else if (done->ok) { // made for an older size / preset: freed, and the one wanted now started below
                Retired r;
                r.features.push_back(done->h_out);
                r.params.push_back(done->p);
                r.value = RetireMark();
                retired_.push_back(std::move(r));
            } else {
                SetError(NrState::FeatureFailed, "%s (%ux%u, %s)", done->err.c_str(), done->w, done->h, done->what.c_str());
                e.feature_failed[pass] = true;
                Warn("A DLSS 5 nem indult el ekkora képpel. 5 másodpercenként újrapróbálom.");
                return false;
            }
        } else if (job) {
            return false; // still being made
        }
        if (!h) {
            auto j = std::make_shared<NrJob>();
            j->w = k.ww; j->h = k.wh; j->preset = k.preset; j->flags = k.flags;
            j->s = settings_;
            j->what = what;
            j->state.store(1);
            job = j;
            if (!nr_async_told_) {
                nr_async_told_ = true;
                Log("engine: DLSS 5's models are made on a thread of their own - the game's image is shown until each is ready");
            }
            SafeDetach("engine: DLSS 5 model", [this, j] { RunNrJob(*j); },
                       [j] { j->ok = false; j->err = "no thread"; j->state.store(2, std::memory_order_release); });
            return false;
        }
    } else if (!CreateNr(list, k.ww, k.wh, p, h, what)) { e.feature_failed[pass] = true; return false; }
    const unsigned W = k.ww, H = k.wh;
    e.params[pass] = p;
    e.feature[pass] = h;
    e.need_reset[pass] = true;
    if (outer) Log("engine: DLSS-NR feature created %ux%u preset %d style %d (outer, low resolution)", W, H, s.preset, s.style);
    else Log("engine: DLSS-NR feature created %ux%u preset %d style %d (pass %d)", W, H, s.preset, s.style, pass + 1);
    return true;
}

// ---------------------------------------------------------------------------
// NGX runtime: loaded on a background thread so the first VR frame never
// freezes the headset while the network loads (frames pass through meanwhile)
// ---------------------------------------------------------------------------
bool Engine::EnsureNgx() {
    if (ngx_loading_.load() == 1) return false; // background thread owns ngx_ right now
    if (ngx_.Ready()) return true;
    if (selftest_) { // the self-test wants the result now
        if (ngx_loading_ == 1) return false;
        ngx_.SetArchGate(settings_.arch_spoof);
        if (!ngx_.Init(device_, settings_.nr_dll, settings_.ngx_app_id)) {
            SetError(ngx_.Missing() ? NrState::MissingDll : NrState::InitFailed, "%s", ngx_.Error().c_str());
            return false;
        }
        ngx_loading_ = 2;
        return true;
    }
    int st = ngx_loading_.load();
    if (st == 1) return false; // still loading
    if (st == 2) {             // finished, but not ready -> failed
        SetError(ngx_.Missing() ? NrState::MissingDll : NrState::InitFailed, "%s", ngx_.Error().c_str());
        return false;
    }
    ngx_loading_ = 1;
    snprintf(message_, sizeof message_, "Loading the DLSS-NR runtime...");
    std::wstring dll = settings_.nr_dll;
    uint64_t app = settings_.ngx_app_id;
    ngx_.SetArchGate(settings_.arch_spoof);
    SafeDetach("engine: DLSS-NR runtime load", [this, dll, app]() {
        bool ok = ngx_.Init(device_, dll, app);
        Log("engine: DLSS-NR runtime %s", ok ? "ready" : ngx_.Error().c_str());
        ngx_loading_ = 2;
    }, [this] { ngx_loading_ = 2; });
    return false;
}

void Engine::DropEye(Eye& e) {
    ReleaseEyeResources(e); // retired: freed once the GPU is past it
    if (e.fence) {
        Retired r;
        r.objs.push_back(e.fence);
        r.value = RetireMark();
        retired_.push_back(std::move(r));
        e.fence = nullptr;
    }
    if (e.hfence) { CloseHandle(e.hfence); e.hfence = nullptr; }
}

void Engine::IdleWatch() {
    Sleep(5000);
    bool left = true;
    for (int i = 0; i < 60 && left; ++i) {
        if (i) Sleep(50);
        std::lock_guard<std::mutex> l(mutex_);
        if (settings_.enabled || settings_.post || lost_) break; // (switched on again meanwhile)
        if (!i) {
            const bool any = !eyes_.empty() || !fg_views_.empty() || !vsr_models_.empty();
            for (auto& e : eyes_) DropEye(*e);
            eyes_.clear();
            for (FgView* v : fg_views_) { FgRelease(*v, true); FgDelete(v); }
            fg_views_.clear();
            if (any) Log("engine: everything is switched off - its video memory goes back to the game");
        }
        VsrTrim(true);
        CollectRetired(false);
        left = !retired_.empty() || !vsr_models_.empty() || !nr_orphans_.empty();
    }
    idle_watch_ = false;
}

void Engine::CollectUnusedEyes() {
    ULONGLONG now = GetTickCount64();
    if (now < next_gc_) return;
    next_gc_ = now + 1000;
    // (4.6.6) An eye replaced by a newer one of the same view - the game made new swapchains (a resolution or FOV
    // changed live: Pimax's SBoys3 driver, OpenXR Toolkit, a game's own setting) - goes after 5 s instead of 30: until
    // then both sizes were held, which at Pimax sizes is gigabytes of video memory and could run a card out of it.
    // (Only large eyes - over 2 MP, where the memory matters - and only for a newer eye of another size: a menu's
    // screen used for a while does not cost the scene's eye its resources. Making them again is asynchronous anyway.)
    auto replaced = [&](const Eye& o) {
        if (o.view < 0 || now - o.last_used <= 5000 || (uint64_t)o.src_w * o.src_h < 2000000ull) return false;
        for (auto& p : eyes_)
            if (p.get() != &o && p->view == o.view && p->made_at > o.last_used && now - p->last_used < 1000 &&
                (p->src_w != o.src_w || p->src_h != o.src_h))
                return true;
        return false;
    };
    // Large eyes not used for 3 s go at once when little video memory is left (they are made again when needed)
    bool idle = false;
    for (auto& p : eyes_) idle = idle || (now - p->last_used > 3000 && (uint64_t)p->src_w * p->src_h > 2000000ull && p->in);
    const long long left = idle ? VramHeadroomMb() : -1;
    const bool tight = left >= 0 && left < 2500;
    for (auto it = eyes_.begin(); it != eyes_.end();) {
        const bool swapped = replaced(**it) || (tight && now - (*it)->last_used > 3000 && (uint64_t)(*it)->src_w * (*it)->src_h > 2000000ull);
        if ((now - (*it)->last_used > 30000 || swapped) && (*it)->key != 0x5E1F7E57ull) {
            DropEye(**it);
            if (swapped) NVR_LOG_ONCE("engine: an eye replaced by a new one (new swapchains, a new size?) or unused with little video memory left - its resources released");
            else Log("engine: released resources of an eye unused for 30 s");
            it = eyes_.erase(it);
        } else ++it;
    }
}

bool Engine::DefaultAdapterLuid(LUID& luid) { return nvr::DefaultAdapterLuid(luid); }

#ifdef _WIN64
// In-process engine, or the separate engine host process. The host is used for
// games that already run NVIDIA's NGX (their own DLSS / Streamline): in the
// game's process PSVR2 Clarity's DLSS-NR would share that NGX state and the game's
// D3D12 device (one per adapter and process), which crashed RE Engine games.
// [advanced] engine_host: 0 never, 1 always, 2 auto (default).
// A module that wraps D3D devices: ReShade (any name: it exports
// ReShadeRegisterAddon), Special K, or a d3d11 / dxgi / d3d12 DLL that is not
// the system's (a proxy in the game folder).
static std::wstring GraphicsWrapperInProcess() {
    HMODULE mods[1024];
    DWORD bytes = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &bytes)) return {};
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring sysdir = std::wstring(sys) + L"\\";
    HMODULE self = nullptr; // our own hook can be the game's dxgi.dll (per-game install): not a wrapper
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&GraphicsWrapperInProcess, &self);
    for (DWORD i = 0; i < bytes / sizeof(HMODULE); ++i) {
        if (mods[i] == self) continue;
        wchar_t path[MAX_PATH] = {};
        if (!GetModuleFileNameW(mods[i], path, MAX_PATH)) continue;
        std::wstring p = path, name = p.substr(p.find_last_of(L"\\/") + 1);
        for (auto& ch : name) ch = (wchar_t)towlower(ch);
        if (GetProcAddress(mods[i], "ReShadeRegisterAddon")) return name;
        if (name.rfind(L"specialk", 0) == 0) return name;
        if (name.rfind(L"realvr", 0) == 0) return name; // Luke Ross' R.E.A.L. VR: hooks D3D11 / D3D12 and the game's NGX
        if (name == L"d3d11.dll" || name == L"dxgi.dll" || name == L"d3d12.dll") {
            std::wstring lp = p;
            for (auto& ch : lp) ch = (wchar_t)towlower(ch);
            std::wstring ls = sysdir;
            for (auto& ch : ls) ch = (wchar_t)towlower(ch);
            if (lp.rfind(ls, 0) != 0 && lp.find(L"\\syswow64\\") == std::wstring::npos) return name + L" (not the system's)";
        }
    }
    return {};
}

#ifndef NVR_FORCE_REMOTE
EngineApi* AcquireEngine(LUID luid) {
    static int mode = -1; // decided once per process
    if (mode < 0) {
        Settings s;
        LoadSettings(s);
        const wchar_t* found = nullptr;
        for (const wchar_t* m : {L"_nvngx.dll", L"nvngx_dlss.dll", L"nvngx_dlssg.dll", L"sl.interposer.dll", L"sl.common.dll"})
            if (GetModuleHandleW(m)) { found = m; break; }
        // Graphics wrappers (ReShade and its add-ons, Special K, proxy
        // d3d11 / dxgi / d3d12 DLLs from the game folder) wrap every device
        // created in the process, also DLSS 5's own D3D12 / D3D11 sharing
        // devices, and their add-ons may not expect such devices (a ReShade
        // OpenXR add-on crashed on one). Then DLSS 5 runs in the engine host,
        // where no wrapper is loaded; the game only opens shared textures.
        std::wstring wrapper = found ? L"" : GraphicsWrapperInProcess();
        // OFXR-Bridge hooks D3D12 queues, command lists and NVIDIA NGX in the
        // whole process (to capture the game's DLSS guides): DLSS 5's own
        // queue and NGX calls would go through those hooks too. In the engine
        // host they stay out of OFXR's way; the game only opens shared textures.
        const std::wstring ofxr = (found || !wrapper.empty()) ? L"" : OfxrLayerModule();
        const bool remote = s.engine_host == 1 || (s.engine_host == 2 && (found || !wrapper.empty() || !ofxr.empty()));
        mode = remote ? 1 : 0;
        if (remote)
            Log("engine: running DLSS 5 in " APP_ID "_Engine.exe (%ls)",
                found ? (std::wstring(found) + L" is loaded: the game runs NVIDIA NGX itself").c_str()
                : !wrapper.empty() ? (wrapper + L" is loaded: DLSS 5's own devices stay out of graphics wrappers").c_str()
                : !ofxr.empty() ? L"OFXR-Bridge is loaded: DLSS 5 stays out of its D3D12 / NGX hooks"
                                : L"engine_host=1");
    }
    if (mode == 1) {
        if (EngineApi* r = AcquireRemoteEngine(luid)) return r;
        Log("engine: " APP_ID "_Engine.exe is not there - running in the game's own process");
        mode = 0;
    }
    return Engine::ForAdapter(luid);
}
#endif
#endif

// ---------------------------------------------------------------------------
// per frame
// ---------------------------------------------------------------------------
bool Engine::Plan(const EyeInput& in, EyePlan& out) {
    std::lock_guard<std::mutex> l(mutex_);
    if (lost_) return false; // (a new engine takes over: RenewEngine)
    ApplySettledLocked();
    VsrTrim(false);
    CollectRetired(false);
    out = EyePlan{};
    if (in.fg_op) return FgPlanLocked(in, out); // frame generation (capture / generate)
    FgCollect();
    {   // each eye image format once in the log (what the game hands over)
        static uint32_t seen = 0;
        const uint32_t bit = 1u << ((uint32_t)in.format & 31);
        if (!(seen & bit)) { seen |= bit; Log("engine: eye images in %s", FormatName(in.format)); }
    }
    const Settings& s = settings_;
    // DLSS 5 off (master switch, or the in-headset hotkey): post-processing can
    // still run on its own when the user asked for that
    // [nr] dlss_only: DLSS / RR on the game's own picture, in the place of DLSS 5's result (nothing to do with DLSS off)
    const bool only = s.dlss_only && s.dlss_sr;
    const bool nr_wanted = s.enabled && !in.nr_off && (!s.dlss_only || only);
    // RTX Video Super Resolution: with either switch, also when nothing else is chosen below them
    const bool vsr = s.vsr > 0 && s.enabled && !in.nr_off && pso_vsr_in_ && pso_vsr_out_;
    if (!init_ok_ || in.eye_w < 64 || in.eye_h < 64) return false;
    // a screenshot asked for while everything is off: the plain eye image is saved
    const bool shot = ScreenshotRecent() && ShotWanted(in);
    if (!nr_wanted && !vsr && !(s.post && s.post_without_nr) && !shot) return false;
    if (in.format == PixelFormat::Unknown) { NVR_LOG_ONCE("engine: unsupported swapchain format"); return false; }

    // DLSS-NR may be unavailable (no runtime yet / still loading): post-processing still runs.
    const bool nr_available = nr_wanted && (only || EnsureNgx());
    if (!nr_available && !vsr && !s.post && !shot) return false;
    CollectUnusedEyes();

    Eye* e = nullptr;
    for (auto& p : eyes_)
        if (p->key == in.key) { e = p.get(); break; }
    if (!e) {
        eyes_.push_back(std::make_unique<Eye>());
        e = eyes_.back().get();
        e->key = in.key;
        e->made_at = GetTickCount64();
    }
    e->last_used = GetTickCount64();
    if (in.eye == 0 || in.eye == 1) e->view = in.eye;
    e->src_w = in.eye_w; e->src_h = in.eye_h;

    // ---- region -----------------------------------------------------------
    const uint32_t W = in.eye_w, H = in.eye_h;
    uint32_t x = 0, y = 0, w = W, h = H;
    float cx = 0.5f * W, cy = 0.5f * H, rx = 0.5f * W, ry = 0.5f * H;
    // (the outside at 100 % too: one whole picture at full resolution - the same result, not worked out twice)
    const bool foveated = s.foveated && s.outer_scale < 0.995f && !s.fov_game_off && !in.full;
    if (foveated) {
        float cu, cv;
        FoveaCentre(s, in, e->gaze_cu, e->gaze_cv, cu, cv);
        // (4.6.9) diagnostics: once per eye, where the eye-tracked fovea first went
        if (e->gaze_cu >= 0.f && !e->gaze_logged) { e->gaze_logged = true; Log("engine: eye-tracked fovea (eye %u) at %.2f, %.2f", in.eye, in.gaze_u, in.gaze_v); }
        rx = 0.5f * s.fovea_width * W;
        ry = 0.5f * s.fovea_height * H;
        // Guard band: DLSS 5 gets a margin around the fovea that is never
        // shown. At the edge of what it is given, the network has no history
        // for what the head turn brings in and clamps the old frame there: the
        // edge band smears for a few frames ("drag"), and that band used to be
        // the fovea's visible, feathered edge - in the middle of the view. The
        // bigger the head turn per frame (games at 45 fps through XRBridge32,
        // OpenComposite, frame-ahead engines), the wider it was.
        const float guard = std::clamp(s.fovea_guard, 0.f, 0.25f);
        const float gx = guard * W, gy = guard * H;
        w = std::min<uint32_t>(W, Align8((uint32_t)std::ceil(2.f * rx + 2.f * gx)));
        h = std::min<uint32_t>(H, Align8((uint32_t)std::ceil(2.f * ry + 2.f * gy)));
        cx = cu * W;
        cy = cv * H;
        x = (uint32_t)std::clamp<long>(std::lround(cx - 0.5f * w), 0, (long)(W - w));
        y = (uint32_t)std::clamp<long>(std::lround(cy - 0.5f * h), 0, (long)(H - h));
    }
    // Every pixel of the region goes through 1:1, whatever its size: what is set in the window is what runs.
    // 2 / 3 passes at about one's GPU time: each on 1/2 or 1/3 of the pixels
    const float bal = only ? 1.f : PassBalance(s), res = only ? 1.f : s.working_scale; // (without DLSS 5 its resolution means nothing)
    // DLSS Quality: DLSS 5 on 67 % of the region (times the NR resolution you set), then DLSS scales it up. The
    // region's own size stays the size of everything after it. (Not when DLSS can't run here: the change is put on the
    // full image then, as ever)
    const bool lo_mode = nr_available && s.dlss_sr && s.dlss_sr_mode > 0 && pso_lo_up_ && w >= 192 && h >= 192 &&
                         (dlss_sr_state_ != -1 || s.dlss_sr_dll != dlss_sr_tried_path_ || (s.dlss_rr && dlss_rr_state_ != -1));
    const float dyn = only ? 1.f : test_active_ > 0 ? test_active_ : 1.f;
    float lo_scale = 0.f;
    if (lo_mode) {
        static constexpr float kMode[] = {1.f, 2.f / 3.f, 0.58f, 0.5f, 1.f / 3.f}; // (NVIDIA's own ratios)
        lo_scale = std::max(kMode[std::clamp(s.dlss_sr_mode, 0, 4)] * res * bal, 1.f / 3.f); // (DLSS scales up three times at most)
    }
    const float scale = lo_mode ? 1.f : res * bal * dyn;
    // 100 % is exact: the network gets the region's own pixels 1:1 (padded to
    // a multiple of 8, never resampled), and its output goes back 1:1.
    const bool native = scale >= 0.98f;
    auto work = [&](float sc, uint32_t& ow, uint32_t& oh) {
        if (sc >= 0.98f) { ow = Align8(w); oh = Align8(h); return; }
        ow = std::min(Align8(std::max<uint32_t>(64, (uint32_t)std::lround(w * sc))), Align8(w));
        oh = std::min(Align8(std::max<uint32_t>(64, (uint32_t)std::lround(h * sc))), Align8(h));
    };
    uint32_t ww, wh, cww, cwh;
    work(scale, ww, wh);
    work(lo_mode ? 1.f : res * bal, cww, cwh); // capacity: automatic performance only goes below what you set
    uint32_t lw = 0, lh = 0, lcw = 0, lch = 0;
    if (lo_mode) { work(lo_scale, lcw, lch); work(std::max(0.2f, lo_scale * dyn), lw, lh); lw = std::min(lw, lcw); lh = std::min(lh, lch); }
    cww = std::max(cww, ww);
    cwh = std::max(cwh, wh);
    // Video Super Resolution or post-processing alone: no textures for DLSS 5 / DLSS, and their models go too
    if (nr_wanted) e->nr_used = GetTickCount64();
    if (!nr_wanted && (vsr || GetTickCount64() - e->nr_used > 5000)) ww = wh = cww = cwh = 64;
    // Its input: the picture at the size the video has there (its pixels per radian in the middle of the view, against the
    // eye's own) - the network makes the eye's size of it. 1:1 when the video is not smaller, or for a game.
    uint32_t vw = 0, vh = 0, vk = 0;
    if (vsr) {
        static constexpr float kVideo[] = {0.f, 4096.f, 5760.f, 6144.f, 8192.f, 2048.f, 10240.f};
        const float span = FovUsable(in.fov) ? in.fov.right - in.fov.left : 2.3f; // (tangents)
        const float up = s.vsr_source > 0 ? 16.f * (float)W * 6.2831853f / (kVideo[std::clamp(s.vsr_source, 1, 6)] * span) : 16.f; // (sixteenths)
        vk = (uint32_t)std::clamp(up + 0.1f, 16.f, 128.f);
        // (a view that changes a hair from frame to frame makes no new model)
        if (e->vk && s.vsr_source > 0 && up > (float)e->vk - 0.3f && up < (float)e->vk + 1.3f) vk = e->vk;
        vw = ((w * Eye::kVsUnit + vk - 1) / vk + 15) & ~15u; // (whole pixels come out of it at any sixteenth)
        vh = ((h * Eye::kVsUnit + vk - 1) / vk + 15) & ~15u;
    }
    // Outer pass: DLSS 5 (or, without it, DLSS) on the whole eye at the resolution set for the outside, under the
    // fovea, so the processed look has no visible edge.
    const bool periph = foveated && nr_available && s.periph_nr && (!only || s.dlss_sr) && (w < W || h < H);
    uint32_t pw = 0, ph = 0;
    if (periph) {
        const float ps = std::clamp(s.outer_scale, 0.2f, 1.f);
        pw = std::min(Align8(W), Align8(std::max<uint32_t>(64, (uint32_t)std::lround(W * ps))));
        ph = std::min(Align8(H), Align8(std::max<uint32_t>(64, (uint32_t)std::lround(H * ps))));
    }

    // Copied region: the NR rectangle, or the whole eye with post-processing / the outer pass.
    const bool post = s.post;
    // screenshot: the whole eye is copied for the frame that is saved
    const bool full = post || periph || ShotWanted(in);
    const uint32_t rx0 = full ? 0 : x, ry0 = full ? 0 : y, rw = full ? W : w, rh = full ? H : h;

    if (GetTickCount64() < eye_retry_after_) return false;
    if (!EnsureEye(*e, rw, rh, cww, cwh, in.format, post, in.d3d11_route, pw, ph, lcw, lch, vw, vh, vk)) {
        eye_retry_after_ = GetTickCount64() + 5000; // retry later, not every frame
        Warn("Ekkora kép már nem fér el a kártya memóriájában, ezért most nem fut semmi. Vedd lejjebb valamelyik felbontást.");
        return false;
    }
    if (e->ww != ww || e->wh != wh || e->lw != lw || e->lh != lh) { // another active size inside the same textures and features
        e->ww = ww;
        e->wh = wh;
        e->lw = lw;
        e->lh = lh;
        for (bool& r : e->need_reset) r = true; // the history was made at the other size
        e->have_resid = e->have_outer_resid = false;
    }
    if (e->feature_failed[0] && !only) {
        // same settings already failed: do not round-trip the GPU for nothing
        FeatureKey k;
        k.ww = e->ncw(); k.wh = e->nch(); k.preset = (uint32_t)s.preset; k.style = (uint32_t)s.style; k.flags = s.ngx_create_flags;
        k.intensity = s.intensity; k.tone = s.local_tone; k.structure = s.local_structure; k.skin = s.skin_structure;
        k.auto_mask = s.auto_mask; k.ui = s.ui_correction;
        if (k == e->fkey[0] && !post && !vsr) return false; // with post-processing the frame still runs (NR off)
    }
    e->nr_enabled = nr_available;
    e->native = native;
    e->periph = periph;
    e->nr_rect[0] = (float)(x - rx0); e->nr_rect[1] = (float)(y - ry0); e->nr_rect[2] = (float)w; e->nr_rect[3] = (float)h;

    e->foveated = foveated;
    e->rect[0] = (float)x; e->rect[1] = (float)y; e->rect[2] = (float)w; e->rect[3] = (float)h;
    e->mask[0] = (cx - x) / w;
    e->mask[1] = (cy - y) / h;
    e->mask[2] = rx / w;
    e->mask[3] = ry / h;

    out.run = true;
    out.x = rx0; out.y = ry0; out.w = rw; out.h = rh;
    out.tex_in = e->hin;
    out.tex_out = e->hout;
    out.fence = e->hfence;
    out.generation = e->generation;
    out.wait_value = ++e->value;
    out.done_value = ++e->value;
    out.engine_eye = e;
    // frame generation takes the picture from here: nothing goes back to the game (whole eyes only)
    out.skip_out = in.chain && rx0 == 0 && ry0 == 0 && rw == W && rh == H && FgChainReady(in.fg_view, W, H);
    e->chain_frame = out.skip_out ? (int64_t)in.fg_frame : -1;
    last_region_w_ = w; last_region_h_ = h; last_work_w_ = lo_mode ? lw : ww; last_work_h_ = lo_mode ? lh : wh;
    last_eye_w_ = W; last_eye_h_ = H;
    return true;
}

struct Constants {
    uint32_t sizes[4];
    uint32_t mode[4];
    float params[4];
    float mask[4];
    float cur_tan[4];
    float prev_tan[4];
    float cur_rect[4];
    float prev_rect[4];
    float eye_sizes[4];
    float rot[12];
    float nr_rect[4];
    float post[4];
    float post2[4];
};
static_assert(sizeof(Constants) == kRootConstants * 4, "root constants");

// ---- device-removed report (DRED) ---------------------------------------------
// MinGW's d3d12.h lacks the DRED output interface: minimal declarations.
namespace dred {
struct BreadcrumbNode {
    const char* list_name_a; const wchar_t* list_name_w; const char* queue_name_a; const wchar_t* queue_name_w;
    ID3D12GraphicsCommandList* list; ID3D12CommandQueue* queue;
    UINT32 count; const UINT32* last_value; const UINT32* history; const BreadcrumbNode* next;
};
struct AllocationNode { const char* name_a; const wchar_t* name_w; UINT type; const AllocationNode* next; };
struct PageFault { UINT64 va; const AllocationNode* existing; const AllocationNode* freed; };
MIDL_INTERFACE("98931D33-5AE8-4791-AA3C-1A73A2934E71") Data : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetAutoBreadcrumbsOutput(const BreadcrumbNode** head) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPageFaultAllocationOutput(PageFault* out) = 0;
};
} // namespace dred

void Engine::LogDeviceRemoved(HRESULT reason) {
    Log("engine: GPU device lost 0x%08lX (%s)", reason,
        reason == (HRESULT)0x887A0006 ? "DEVICE_HUNG: a command took too long or faulted" :
        reason == (HRESULT)0x887A0005 ? "DEVICE_REMOVED: driver reset / TDR" :
        reason == (HRESULT)0x887A0020 ? "DRIVER_INTERNAL_ERROR" : "other");
    static const IID iid = {0x98931d33, 0x5ae8, 0x4791, {0xaa, 0x3c, 0x1a, 0x73, 0xa2, 0x93, 0x4e, 0x71}};
    dred::Data* d = nullptr;
    if (!device_ || FAILED(device_->QueryInterface(iid, (void**)&d)) || !d) { Log("engine: no DRED data"); return; }
    const dred::BreadcrumbNode* n = nullptr;
    if (SUCCEEDED(d->GetAutoBreadcrumbsOutput(&n))) {
        for (int i = 0; n && i < 16; n = n->next, ++i) {
            UINT32 done = n->last_value ? *n->last_value : 0;
            if (done >= n->count) continue; // finished lists are not the culprit
            Log("engine: DRED unfinished list '%ls' on '%ls': %u of %u operations done, next op %u", 
                n->list_name_w ? n->list_name_w : L"?", n->queue_name_w ? n->queue_name_w : L"?", done, n->count,
                n->history && done < n->count ? n->history[done] : 0u);
        }
    }
    dred::PageFault pf{};
    if (SUCCEEDED(d->GetPageFaultAllocationOutput(&pf)) && pf.va) {
        Log("engine: DRED page fault at GPU VA 0x%llX", (unsigned long long)pf.va);
        for (auto* a = pf.existing; a; a = a->next) Log("engine:   near live allocation '%ls'", a->name_w ? a->name_w : L"?");
        for (auto* a = pf.freed; a; a = a->next) Log("engine:   near freed allocation '%ls'", a->name_w ? a->name_w : L"?");
    }
    d->Release();
    // video memory at the time, for "out of VRAM" hangs
    IDXGIFactory4* f = nullptr;
    HMODULE dx = GetModuleHandleW(L"dxgi.dll");
    using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    auto cf = dx ? (CreateFactory1Fn)GetProcAddress(dx, "CreateDXGIFactory1") : nullptr;
    if (cf && SUCCEEDED(cf(IID_PPV_ARGS(&f)))) {
        IDXGIAdapter3* a = nullptr;
        if (SUCCEEDED(f->EnumAdapterByLuid(luid_, IID_PPV_ARGS(&a)))) {
            DXGI_QUERY_VIDEO_MEMORY_INFO vm{};
            if (SUCCEEDED(a->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vm)))
                Log("engine: video memory in use %llu MB of a %llu MB budget", (unsigned long long)(vm.CurrentUsage >> 20),
                    (unsigned long long)(vm.Budget >> 20));
            a->Release();
        }
        f->Release();
    }
}

bool Engine::Submit(const EyeInput& in, const EyePlan& plan) {
    std::lock_guard<std::mutex> l(mutex_);
    const bool ok = SubmitLocked(in, plan);
    if (!ok && !in.fg_op && plan.engine_eye) ((Eye*)plan.engine_eye)->chain_frame = -1; // (the capture takes the game's picture)
    return ok;
}
bool Engine::SubmitLocked(const EyeInput& in, const EyePlan& plan) {
    Eye* e = (Eye*)plan.engine_eye;
    // a left eye held back for one DLSS 5 run with the right one: anything else than that right
    // eye sends it to the GPU on its own first (the ring's order, the bridge's waits)
    if (park_.on && (in.pair != 2 || in.fg_op || !e || !plan.run || e == park_.e)) FlushPairLocked();
    if (!e || !plan.run) return false;
    if (in.fg_op) {
        const bool ok = FgSubmitLocked(in, plan);
        if (!ok && e->fence) queue_->Signal(e->fence, plan.done_value); // the bridge may already wait for it
        return ok;
    }
    // The same image as last time (an alternate-eye game's copied eye, a pair sent again): out still
    // holds its finished result - given back as it is, no GPU work (XRBridge32 with same-tick AER ran
    // DLSS 5 up to six times per game frame). Only for exactly the same camera and region, at most 3
    // times in a row (whatever was taken for a copy is processed again soon).
    if (in.repeat && e->last_ok && e->last_gen == e->generation && e->repeats < 3 && in.has_pose && plan.x == e->last_x && plan.y == e->last_y &&
        plan.w == e->last_w && plan.h == e->last_h && memcmp(&in.orientation, &e->last_q, sizeof(Quat)) == 0 &&
        memcmp(&in.fov, &e->last_fov, sizeof(FovTan)) == 0) {
        ++e->repeats;
        if (++reused_repeats_ == 1)
            Log("engine: an image sent again (an alternate-eye game's copied eye, or a pair sent again) gets its last result back - no DLSS 5 run for it");
        if (e->fence) {
            queue_->Wait(e->fence, plan.wait_value);
            queue_->Signal(e->fence, plan.done_value);
        }
        return true;
    }
    e->last_ok = false; // (set again below once this run is recorded)
    submit_at_ = GetTickCount64();
    last_vsr_ = 0; last_outer_ = false;
    const Settings& s = settings_;
    const bool only = s.dlss_only && s.dlss_sr; // (DLSS / RR on the game's own picture, no DLSS 5: see PlanLocked)

    const int slot = ring_pos_;
    if (!WaitRing(ring_value_[slot], kHangMs)) { // (a slow card is waited for: only a stuck one is not)
        // GPU is far behind: never reset an allocator that is still in use.
        // Nothing was queued and nothing will be signalled - the bridge skips this frame.
        SetError(NrState::EvalFailed, "engine GPU queue is behind - skipping frames");
        return false;
    }
    ring_pos_ = (ring_pos_ + 1) % kRing;
    if (in.pair) PairTick(s, e->cw, e->ch); // (the NR size you set: automatic performance moving it must not restart the trial)
    if (ring_has_query_[slot] && readback_ && ts_freq_ > 0) {
        D3D12_RANGE r{(SIZE_T)slot * 16, (SIZE_T)slot * 16 + 16};
        void* p = nullptr;
        if (SUCCEEDED(readback_->Map(0, &r, &p)) && p) {
            const uint64_t* t = (const uint64_t*)((char*)p + slot * 16);
            if (t[1] > t[0]) {
                float ms = (float)((t[1] - t[0]) * 1000.0 / ts_freq_);
                // both eyes: a pair's first slot spans the pair (its lists run around the second eye's)
                if (ring_role_[slot] != 2) {
                    const float both = ring_role_[slot] == 1 ? ms : ms * 2;
                    gpu_ms_ = gpu_ms_ <= 0 ? both : gpu_ms_ * 0.95f + both * 0.05f;
                }
                PairSample(slot, ms);
            }
            D3D12_RANGE none{0, 0};
            readback_->Unmap(0, &none);
        }
    }

    ID3D12CommandAllocator* a = alloc_[slot];
    if (!list_[slot]) { // (the one before failed and could not be replaced then)
        if (SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, nullptr, IID_PPV_ARGS(&list_[slot]))))
            list_[slot]->Close(); // (a new list starts open; Reset below expects it closed)
        else
            list_[slot] = nullptr;
    }
    ID3D12GraphicsCommandList* list = list_[slot];
    if (!list) {
        SetError(NrState::EvalFailed, "no command list");
        if (e->fence) queue_->Signal(e->fence, plan.done_value); // the bridge may already wait for it
        return false;
    }
    a->Reset();
    list->Reset(a, nullptr);
    if (e->fence) queue_->Wait(e->fence, plan.wait_value);

    auto barrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        list->ResourceBarrier(1, &b);
    };
    auto uav_barrier = [&](ID3D12Resource* r) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.UAV.pResource = r;
        list->ResourceBarrier(1, &b);
    };
    const D3D12_GPU_DESCRIPTOR_HANDLE gbase = heap_->GetGPUDescriptorHandleForHeapStart();
    auto gpu = [&](int i) { D3D12_GPU_DESCRIPTOR_HANDLE h = gbase; h.ptr += (UINT64)(e->desc_base + i) * desc_size_; return h; };
    auto bind = [&]() {
        list->SetDescriptorHeaps(1, &heap_);
        list->SetComputeRootSignature(root_);
    };

    // ---- constants --------------------------------------------------------
    Constants c{};
    c.sizes[0] = e->w; c.sizes[1] = e->h; c.sizes[2] = e->ww; c.sizes[3] = e->wh;
    c.mode[0] = in.encoded ? 1u : 0u;
    uint32_t flags = 0;
    if (e->foveated) flags |= 2u;
    if (s.show_border) flags |= 4u;
    if (e->native) flags |= 16u;
    if (s.nr_upscale) flags |= 32u;
    c.params[0] = s.blend; c.params[1] = s.feather; c.params[2] = s.roundness; c.params[3] = s.depth_value;
    memcpy(c.mask, e->mask, sizeof c.mask);
    memcpy(c.cur_rect, e->rect, sizeof c.cur_rect);
    memcpy(c.nr_rect, e->nr_rect, sizeof c.nr_rect);
    c.post[0] = s.post_sharpen; c.post[1] = s.post_contrast; c.post[2] = s.post_saturation; c.post[3] = s.post_tone;
    c.post2[0] = s.post_fxaa;
    c.post2[1] = s.post_detail;
    c.post2[2] = s.nr_upscale ? s.upscale_detail : 0.f;
    c.post2[3] = (float)std::clamp(s.nr_upscale_filter, 0, 3);
    c.mode[2] = 0; // (Mode.zw: the composite's origin - set for that pass only)
    c.cur_tan[0] = in.fov.left; c.cur_tan[1] = in.fov.right; c.cur_tan[2] = in.fov.up; c.cur_tan[3] = in.fov.down;
    c.eye_sizes[0] = (float)in.eye_w; c.eye_sizes[1] = (float)in.eye_h;

    bool reset = s.motion == MotionMode::ResetEveryFrame; // per-pass first-frame resets: need_reset[]
    if (s.motion == MotionMode::HeadRotation && in.has_pose && e->has_prev && !reset) {
        Quat delta = Normalize(Mul(Conj(e->prev_q), in.orientation)); // current eye -> previous eye
        float angle = 2.f * std::acos(std::min(1.f, std::fabs(delta.w)));
        if (angle > 0.35f) reset = true; // > ~20 deg in one frame: a cut / teleport / recenter
        float m[9];
        ToMatrix(delta, m);
        c.rot[0] = m[0]; c.rot[1] = m[1]; c.rot[2] = m[2];
        c.rot[4] = m[3]; c.rot[5] = m[4]; c.rot[6] = m[5];
        c.rot[8] = m[6]; c.rot[9] = m[7]; c.rot[10] = m[8];
        c.prev_tan[0] = e->prev_fov.left; c.prev_tan[1] = e->prev_fov.right;
        c.prev_tan[2] = e->prev_fov.up; c.prev_tan[3] = e->prev_fov.down;
        memcpy(c.prev_rect, e->prev_rect, sizeof c.prev_rect);
        c.eye_sizes[2] = (float)e->prev_eye_w; c.eye_sizes[3] = (float)e->prev_eye_h;
        if (!reset) flags |= 1u;
    }
    c.mode[1] = flags;

    // ---- detail-keeping NR and DLSS 5 every 2nd / 3rd frame ----------------
    // Residual (as RenoDX's "RGB residual" scale reconstruction): below 100 %
    // NR resolution only DLSS 5's change is scaled up and put on the game's
    // full-resolution image, so the game's own detail stays sharp. With a
    // cadence > 1 DLSS 5 runs on every 2nd / 3rd frame of an eye; in between
    // its last change is moved with the head turn and put on the new frame
    // (as Neural Upstream reuses its last result).
    int cadence = s.dlss_only ? 1 : std::clamp(s.nr_cadence, 1, 4); // (DLSS 5's own setting: without it every frame)
    // Screen viewers (Osiris VR Viewer, VRScreenCap): they draw every headset frame (90 Hz and more)
    // while the 3D game they show runs at its own rate on the same GPU - DLSS 5 on every one of those
    // frames costs far more than in a VR mod. DLSS 5 runs on every 2nd frame there ([advanced]
    // viewer_cadence), its change moved with the head and put on the frames in between
    const bool resid = e->nr_enabled && (((s.nr_keep_detail || (!only && PassBalance(s) < 1.f)) && !e->native) || cadence > 1);
    bool reuse = false;
    // (any temporal history mode: the reused change is moved by the head turn since DLSS 5's last
    // run, from the eye poses - not from the history's motion; "1 in 2 / 3" used to do nothing
    // unless the history was set to "Head")
    if (resid && cadence > 1 && e->have_resid && in.has_pose && e->resid_age + 1 < cadence) {
        const Quat d = Normalize(Mul(Conj(e->resid_q), in.orientation));
        // (4.6.3) A stick turn under way no longer makes DLSS 5 run on every frame (it did: the frame rate fell
        // whenever the game's own camera turned - the opposite of what "1 in 2 / 1 in 3" is for). The reused
        // change is moved by the measured turn as well (below); only a turn too fast to follow - over about
        // 3 degrees a game frame - still gets a fresh run.
        const float st_rate = e->st_seen / (float)std::max(1, e->st_gap);
        // (4.6.5: and only while DLSS 5's resolution is what it was at that run - the automatic performance moves it)
        reuse = 2.f * std::acos(std::min(1.f, std::fabs(d.w))) < 0.35f && e->resid_rect[2] == e->rect[2] && e->resid_rect[3] == e->rect[3] &&
                st_rate < 0.055f && e->resid_act[0] == c.sizes[2] && e->resid_act[1] == c.sizes[3];
    }
    if (!resid) e->have_resid = e->have_outer_resid = false;
    // DLSS 5 on every 2nd / 3rd frame together with the outer pass (foveated): both changes are
    // reused, moved with the head (the outer pass' prepare still runs - see `outer` below)
    // (4.6.5) ...and steady: the frames in between show what the frame DLSS 5 ran on shows (shaders.hpp
    // ResidualT), and its look goes from one run to the next in even steps (ResidDelta)
    static const bool no_stab = GetEnvironmentVariableW(L"NVR_TEST_NO_STAB", nullptr, 0) > 0; // (tests: A / B)
    const bool stab = resid && cadence > 1 && !no_stab && EnsureStab(*e);
    static const int stab_skip = [] { wchar_t b[8] = {}; return GetEnvironmentVariableW(L"NVR_TEST_STAB_SKIP", b, 8) ? _wtoi(b) : 0; }(); // (tests: what each part costs)
    // the run before, kept to compare this run with (only when this one works on the same pixels)
    const bool stab_prev = stab && !reuse && e->have_resid && !reset && e->resid_age < 5 && e->resid_act[0] == c.sizes[2] &&
                           e->resid_act[1] == c.sizes[3] && e->resid_rect[2] == e->rect[2] && e->resid_rect[3] == e->rect[3];

    // ---- prepare ----------------------------------------------------------
    list->EndQuery(queries_, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
    bind();
    if (stab_prev && !(stab_skip & 1)) {
        const D3D12_RESOURCE_STATES UA = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NPS = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        for (ID3D12Resource* r : {e->color, e->nrout}) barrier(r, UA, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (ID3D12Resource* r : {e->color_prev, e->nrout_prev}) barrier(r, NPS, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(e->color_prev, e->color);
        list->CopyResource(e->nrout_prev, e->nrout);
        for (ID3D12Resource* r : {e->color, e->nrout}) barrier(r, D3D12_RESOURCE_STATE_COPY_SOURCE, UA);
        for (ID3D12Resource* r : {e->color_prev, e->nrout_prev}) barrier(r, D3D12_RESOURCE_STATE_COPY_DEST, NPS);
    }
    barrier(e->in, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (e->src2) { RunVsr(list, *e, c); bind(); }
    // DLSS 5's inputs (colour, motion, depth at its resolution): not needed when it
    // doesn't run this frame (post-processing only, DLSS 5 off, a reused frame)
    if (e->nr_enabled && !reuse) {
        list->SetPipelineState(pso_prepare_);
        list->SetComputeRoot32BitConstants(0, kRootConstants, &c, 0);
        list->SetComputeRootDescriptorTable(1, gpu(0));
        list->SetComputeRootDescriptorTable(2, gpu(9));
        list->Dispatch((e->ww + 7) / 8, (e->wh + 7) / 8, 1);
        if (e->lo()) { // DLSS Quality: DLSS 5's own, smaller inputs
            Constants o = c;
            o.sizes[2] = e->lw; o.sizes[3] = e->lh;
            o.mode[1] &= ~16u; // resampled, never 1:1
            list->SetComputeRoot32BitConstants(0, kRootConstants, &o, 0);
            list->SetComputeRootDescriptorTable(2, gpu(kLoPrepOut));
            list->Dispatch((e->lw + 7) / 8, (e->lh + 7) / 8, 1);
            list->SetComputeRoot32BitConstants(0, kRootConstants, &c, 0);
        }
    }
    // outer pass input: the whole eye (the region is the whole eye then) at low resolution
    const bool outer = e->periph && e->pcolor && e->nr_enabled;
    // On a frame where the fovea's DLSS 5 is reused (every 2nd / 3rd frame, or automatic performance)
    // the outer pass is reused too: its last change (it ran with the fovea's last run), moved by the
    // head turn like the fovea's - its change only adds the network's look to the fresh image there.
    // (Before, it ran on every frame: even at its lowest resolution it kept costing.)
    const bool outer_reused = outer && reuse && resid && e->have_outer_resid && !reset;
    if (outer && !outer_reused) {
        list->SetPipelineState(pso_prepare_); // (the fovea's prepare may not have run)
        list->SetComputeRootDescriptorTable(1, gpu(0));
        Constants o = c;
        o.sizes[2] = e->pw; o.sizes[3] = e->ph;
        o.nr_rect[0] = 0; o.nr_rect[1] = 0; o.nr_rect[2] = (float)e->w; o.nr_rect[3] = (float)e->h;
        o.cur_rect[0] = 0; o.cur_rect[1] = 0; o.cur_rect[2] = (float)in.eye_w; o.cur_rect[3] = (float)in.eye_h;
        o.prev_rect[0] = 0; o.prev_rect[1] = 0; o.prev_rect[2] = (float)e->prev_eye_w; o.prev_rect[3] = (float)e->prev_eye_h;
        o.mode[1] &= ~16u; // resampled, never 1:1
        list->SetComputeRoot32BitConstants(0, kRootConstants, &o, 0);
        list->SetComputeRootDescriptorTable(2, gpu(18));
        list->Dispatch((e->pw + 7) / 8, (e->ph + 7) / 8, 1);
    }
    // stick / controller turns: the turn left after the head's rotation, into DLSS 5's motion
    if (e->nr_enabled && !reuse && in.has_pose && s.motion == MotionMode::HeadRotation && !s.ignore_scene_turn) {
        uav_barrier(nullptr);
        SceneTurnIn st;
        st.region_w = e->w; st.region_h = e->h; st.work_w = e->ww; st.work_h = e->wh;
        memcpy(st.cur_tan, c.cur_tan, 16); memcpy(st.prev_tan, c.prev_tan, 16);
        memcpy(st.cur_rect, c.cur_rect, 16); memcpy(st.prev_rect, c.prev_rect, 16);
        memcpy(st.eye_sizes, c.eye_sizes, 16); memcpy(st.rot, c.rot, 48); memcpy(st.nr_rect, c.nr_rect, 16);
        st.native = (c.mode[1] & 16u) != 0;
        st.perceptual = c.mode[0] != 0;
        SceneTurnRecord(list, *e, st, (c.mode[1] & 1u) != 0);
        bind(); // the engine's own root signature and heap again
    }
    uav_barrier(nullptr);
    barrier(e->color, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(e->motion, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(e->depth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (e->lo())
        for (ID3D12Resource* r : {e->lo_color, e->lo_motion, e->lo_depth})
            barrier(r, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (outer) {
        barrier(e->pcolor, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barrier(e->pmotion, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barrier(e->pdepth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    // ---- DLSS-NR: 1 to 3 model passes (hard cap 3) ------------------------
    // pass 1: color -> A; pass 2: A -> B; pass 3: B -> A ...; the last pass
    // writes nrout. Each pass is its own feature with its own history. All or
    // nothing: if any pass fails, nrout is not used and the original is kept.
    bool nr_ok = false;
    // the passes asked for, always (4.3): neither the automatic performance nor the overload guard
    // takes model passes away any more - they lower the NR resolution instead
    int passes = only ? 1 : std::clamp(s.passes, 1, (int)Eye::kMaxPasses);
    // Both eyes in one DLSS 5 run: this left eye's first pass is held back for the right eye
    // (park_me), or this right eye runs it for both (atlas_me)
    bool park_me = false, atlas_me = false;
    ID3D12GraphicsCommandList* back_list = nullptr; // (the left eye's second list, open)
    // NGX (DLSS 5): only tried here - a model being made on its own thread holds it: this frame shows the
    // game's image rather than wait (the self-test waits)
    std::unique_lock<std::recursive_mutex> ngx_lock(ngx_mx_, std::defer_lock);
    const bool ngx_free = selftest_ && !async_test_ ? (ngx_lock.lock(), true) : ngx_lock.try_lock();
    const bool nr_go = e->nr_enabled && ngx_free;
    if (in.pair && !reuse && nr_go && !only && !e->lo() && PairActive() && (!selftest_ || pair_test_)) {
        if (in.pair == 1 && e->ww >= 64 && e->wh >= 64 && !ShotWanted(in) && PairListsMade(slot) && AtlasEnsure(list, e->cw, e->ch)) {
            back_list = PairList(slot, 0);
            park_me = back_list != nullptr;
        } else if (in.pair == 2 && park_.on && park_.e != e && park_.ww == e->ww && park_.wh == e->wh && park_.cw == e->cw &&
                   park_.ch == e->ch && at_feature_) {
            atlas_me = true;
        }
    }
    if (park_.on && !atlas_me) FlushPairLocked();
    PairPark pair_with{}; // the left eye whose DLSS 5 run is recorded in this right eye's list
    if (only) {
        // its models are not needed: their video memory goes to DLSS and the game
        for (int p = 0; p < (int)(sizeof e->feature / sizeof e->feature[0]); ++p) {
            if (!e->feature[p] && !e->params[p].raw()) continue;
            Retired r;
            if (e->feature[p]) r.features.push_back(e->feature[p]);
            if (e->params[p].raw()) r.params.push_back(e->params[p]);
            r.value = RetireMark();
            retired_.push_back(std::move(r));
            e->feature[p] = nullptr; e->params[p] = ngx::Params(); e->fkey[p] = FeatureKey{};
        }
        if (!reuse && nr_go) { // the picture itself where DLSS 5's result would be
            const D3D12_RESOURCE_STATES UA = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NPS = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            ID3D12Resource *const from = e->lo() ? e->lo_color : e->color, *const to = e->lo() ? e->lo_out : e->nrout;
            barrier(from, NPS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            barrier(to, UA, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyResource(to, from);
            barrier(from, D3D12_RESOURCE_STATE_COPY_SOURCE, NPS);
            barrier(to, D3D12_RESOURCE_STATE_COPY_DEST, UA);
            nr_ok = true;
        }
    } else if (!reuse && nr_go && (park_me || atlas_me || EnsureFeature(*e, list, 0))) { // nr_enabled implies EnsureNgx() succeeded this frame
        for (int p = 1; p < passes; ++p)
            if (!(EnsurePassOutput(*e, (p - 1) & 1) && EnsureFeature(*e, list, p))) { passes = p; break; }
        const bool lo = e->lo(); // (DLSS Quality: DLSS 5 on its own smaller pictures)
        const unsigned W = lo ? e->lw : e->ww, H = lo ? e->lh : e->wh;
        ID3D12Resource *const first = lo ? e->lo_color : e->color, *const mvec = lo ? e->lo_motion : e->motion, *const dep = lo ? e->lo_depth : e->depth;
        ID3D12Resource* input = first;
        nr_ok = true;
        for (int pass = 0; pass < passes && nr_ok; ++pass) {
            ID3D12Resource* output = pass == passes - 1 ? (lo ? e->lo_out : e->nrout) : e->pass_out[pass & 1];
            if (pass == 0 && atlas_me && !park_.on) { // (sent to the GPU meanwhile: a rebuild above)
                atlas_me = false;
                if (!EnsureFeature(*e, list, 0)) { nr_ok = false; break; }
            }
            if (pass == 0 && park_me) {
                // what this eye did so far goes first; DLSS 5 runs with the right eye; the rest of
                // this eye is recorded now into a second list that runs after it
                barrier(e->in, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON); // (shared: no state across lists)
                park_ = PairPark{};
                park_.front_ok = SUCCEEDED(list->Close());
                park_.front = list;
                park_.e = e;
                park_.slot = slot;
                park_.target = output;
                park_.ww = e->ww; park_.wh = e->wh; park_.cw = e->cw; park_.ch = e->ch;
                park_.reset = reset;
                list = back_list;
                bind();
                barrier(e->in, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                e->need_reset[0] = true; // (its own first pass' history is old by the time it runs again)
            } else if (pass == 0 && atlas_me) {
                const bool run = AtlasRecord(list, *park_.e, park_.target, e, output, reset || park_.reset);
                pair_with = park_; // (its lists go around this one from here on, whatever happens below)
                park_ = PairPark{};
                bind();
                e->need_reset[0] = true;
                if (!run) { nr_ok = false; break; }
            } else {
                ngx::Result r = EvalNr(list, e->feature[pass], e->params[pass], input, output, mvec, dep, W, H, (float)W, (float)H,
                                       reset || e->need_reset[pass], pass);
                if (!ngx::Ok(r)) {
                    nr_ok = false;
                    SetError(NrState::EvalFailed, "DLSS-NR evaluation failed 0x%08X (pass %d)", r, pass + 1);
                    break;
                }
                e->need_reset[pass] = false;
            }
            if (pass < passes - 1) {
                // this pass' output becomes the next pass' input; the previous input goes back to UAV
                uav_barrier(output);
                barrier(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                if (input != first)
                    barrier(input, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                input = output;
            }
        }
        if (input != first) // the last intermediate read
            barrier(input, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    const bool parked = park_me && park_.e == e && park_.front;
    // ---- DLSS Super Resolution (DLAA) on DLSS 5's result ---------------------
    // (not with both eyes in one DLSS 5 run: there the result is written in another list)
    static const float kReuseLimit = [] { wchar_t b[16] = {}; return GetEnvironmentVariableW(L"NVR_TEST_REUSE_LIMIT", b, 16) ? (float)_wtof(b) : 0.03f; }();
    const bool rr = s.dlss_sr && s.dlss_rr && dlss_rr_state_ != -1 && !e->rr_failed;
    if (nr_ok && e->lo()) {
        // DLSS Quality: DLSS 5's small result, scaled up by DLSS SR (or RR) into nrout; then the game's own detail
        // that the small picture could not hold. DLSS not there (yet): scaled up by the shader alone.
        uav_barrier(e->lo_out);
        barrier(e->lo_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bool up = rr && RunDlssRr(list, *e, reset);
        if (!up) up = RunDlssSr(list, *e, reset);
        bind();
        static const float test_k = [] { wchar_t b[16] = {}; return GetEnvironmentVariableW(L"NVR_TEST_LO_DETAIL", b, 16) ? (float)_wtof(b) : -1.f; }();
        const float k = test_k >= 0.f ? test_k : (s.nr_keep_detail || !up) ? 1.f : 0.f;
        const float lim = up && cadence > 1 ? kReuseLimit : 1.f;
        if (!up || k > 0.f || lim < 1.f) {
            Constants o = c;
            o.sizes[0] = e->ww; o.sizes[1] = e->wh; o.sizes[2] = e->lw; o.sizes[3] = e->lh;
            o.mode[2] = up ? 1u : 0u;
            o.post[0] = k;
            o.post[1] = lim;
            uav_barrier(e->nrout);
            list->SetPipelineState(pso_lo_up_);
            list->SetComputeRoot32BitConstants(0, kRootConstants, &o, 0);
            list->SetComputeRootDescriptorTable(1, gpu(kLoUpIn));
            list->SetComputeRootDescriptorTable(2, gpu(35));
            list->Dispatch((e->ww + 7) / 8, (e->wh + 7) / 8, 1);
        }
        barrier(e->lo_out, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        last_sr_ = up ? (rr && !e->rr_failed ? 2 : 1) : 0;
    } else if (nr_ok && s.dlss_sr && !park_me && !pair_with.e) {
        bool up = rr && RunDlssRr(list, *e, reset);
        if (!up) up = RunDlssSr(list, *e, reset);
        last_sr_ = up ? (rr && !e->rr_failed ? 2 : 1) : 0;
        bind(); // (NGX sets its own heap and root signature)
        if (up && cadence > 1 && pso_lo_up_ && e->sr_in) { // (what the frames in between carry on: see LoUp)
            D3D12_CPU_DESCRIPTOR_HANDLE h = heap_->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)(e->desc_base + kDlaaSrc) * desc_size_;
            if (e->sr_src_made != e->sr_in) {
                for (int i = 0; i < 3; ++i, h.ptr += desc_size_) {
                    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
                    d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    d.Texture2D.MipLevels = 1;
                    device_->CreateShaderResourceView(i ? nullptr : e->sr_in, &d, h);
                }
                e->sr_src_made = e->sr_in;
            }
            Constants o = c;
            o.sizes[0] = e->ww; o.sizes[1] = e->wh; o.sizes[2] = e->ww; o.sizes[3] = e->wh;
            o.mode[2] = 2u;
            o.post[1] = kReuseLimit;
            uav_barrier(e->nrout);
            list->SetPipelineState(pso_lo_up_);
            list->SetComputeRoot32BitConstants(0, kRootConstants, &o, 0);
            list->SetComputeRootDescriptorTable(1, gpu(kDlaaSrc));
            list->SetComputeRootDescriptorTable(2, gpu(35));
            list->Dispatch((e->ww + 7) / 8, (e->wh + 7) / 8, 1);
        }
    } else if (!reuse) last_sr_ = 0;
    if (only && nr_ok && last_sr_ == 0) nr_ok = false; // (DLSS not there (yet), or no video memory: the game's image as it is)
    last_passes_ = nr_ok ? (uint32_t)passes : 0u; last_x_ = (uint32_t)std::max(0.f, e->rect[0]); last_y_ = (uint32_t)std::max(0.f, e->rect[1]);
    if (nr_ok) { c.mode[1] |= 8u; ++nr_runs_; }

    // ---- outer pass: one DLSS-NR evaluation on the low-resolution whole eye --
    bool outer_ok = false;
    if (only && outer && nr_ok) {
        outer_ok = RunOuterSr(list, *e, reset || e->need_reset[Eye::kPeriph]);
        if (outer_ok) e->need_reset[Eye::kPeriph] = false;
        bind(); // (NGX sets its own heap and root signature)
    } else if (outer && !outer_reused && (nr_ok || reuse) && ngx_free && EnsureFeature(*e, list, Eye::kPeriph)) {
        const unsigned W = e->pw, H = e->ph;
        const ngx::Params& p = e->params[Eye::kPeriph];
        p.SetRes("DLSSNR.Color", e->pcolor);
        p.SetRes("DLSSNR.Output", e->pnrout);
        p.SetRes("DLSSNR.MVec", e->pmotion);
        p.SetRes("DLSSNR.Depth", e->pdepth);
        for (const char* pre : {"DLSSNR.Color", "DLSSNR.Output", "DLSSNR.Depth", "DLSSNR.MVec"}) {
            char k[64];
            snprintf(k, sizeof k, "%sSubrectBaseX", pre); p.SetU(k, 0u);
            snprintf(k, sizeof k, "%sSubrectBaseY", pre); p.SetU(k, 0u);
            snprintf(k, sizeof k, "%sSubrectWidth", pre); p.SetU(k, W);
            snprintf(k, sizeof k, "%sSubrectHeight", pre); p.SetU(k, H);
        }
        p.SetF("DLSSNR.MVecScaleX", (float)W);
        p.SetF("DLSSNR.MVecScaleY", (float)H);
        p.SetU("DLSSNR.DepthInverted", 0u);
        p.SetU("DLSSNR.Enabled", 1u);
        p.SetU("DLSSNR.Reset", (reset || e->need_reset[Eye::kPeriph]) ? 1u : 0u);
        p.SetF("DLSSNR.ScalingRatio", 1.0f);
        p.SetF("DLSSNR.Scale", 1.0f);
        p.SetU("DLSSNR.Upscaling", 0u);
        SetTuning(p, s);
        ngx::Result r = ngx_.Evaluate(list, e->feature[Eye::kPeriph], p);
        if (ngx::Ok(r)) {
            outer_ok = true;
            e->need_reset[Eye::kPeriph] = false;
        } else {
            NVR_LOG_ONCE("engine: outer DLSS-NR evaluation failed 0x%08X - fovea only", r);
        }
    }
    last_outer_ = outer_ok;
    if (outer_ok) c.mode[1] |= 64u;
    if (resid && reuse && outer_ok) {
        // the outer pass ran fresh on a reused frame: its change only
        bind();
        uav_barrier(e->pnrout);
        list->SetPipelineState(pso_residual_);
        Constants o = c;
        o.sizes[2] = e->pw; o.sizes[3] = e->ph;
        list->SetComputeRoot32BitConstants(0, kRootConstants, &o, 0);
        list->SetComputeRootDescriptorTable(1, gpu(38));
        list->SetComputeRootDescriptorTable(2, gpu(41));
        list->Dispatch((e->pw + 7) / 8, (e->ph + 7) / 8, 1);
        // (not kept for the next reused frames: it is relative to this frame's camera, theirs to the
        // fovea's last run - the outer pass runs again on them until the fovea's next run)
    }
    if (resid && !reuse && nr_ok) {
        // ---- DLSS 5's change: output minus input, in place -------------------
        bind();
        uav_barrier(e->nrout);
        if (stab) {
            // (with where it has a history and where the frames in between cannot use it - for all of them)
            list->SetPipelineState(pso_residual_t_);
            Constants o = c;
            o.mode[2] = stab_prev ? 1u : 0u;
            o.mode[3] = (uint32_t)std::clamp(e->resid_age + 1, 1, 4); // (game frames since the run before)
            list->SetComputeRoot32BitConstants(0, kRootConstants, &o, 0);
            list->SetComputeRootDescriptorTable(1, gpu(kStabResidT));
            list->SetComputeRootDescriptorTable(3, gpu(kStabResidT2));
        } else {
            list->SetPipelineState(pso_residual_);
            list->SetComputeRoot32BitConstants(0, kRootConstants, &c, 0);
            list->SetComputeRootDescriptorTable(1, gpu(32));
        }
        list->SetComputeRootDescriptorTable(2, gpu(35));
        list->Dispatch((e->ww + 7) / 8, (e->wh + 7) / 8, 1);
        if (outer_ok) {
            list->SetPipelineState(pso_residual_);
            uav_barrier(e->pnrout);
            Constants o = c;
            o.sizes[2] = e->pw; o.sizes[3] = e->ph;
            list->SetComputeRoot32BitConstants(0, kRootConstants, &o, 0);
            list->SetComputeRootDescriptorTable(1, gpu(38));
            list->SetComputeRootDescriptorTable(2, gpu(41));
            list->Dispatch((e->pw + 7) / 8, (e->ph + 7) / 8, 1);
        }
        e->have_resid = true;
        e->have_outer_resid = outer_ok;
        e->st_gap = std::clamp(e->resid_age + 1, 1, 4); // (game frames since DLSS 5's run before this one)
        e->resid_age = 0;
        // (4.6.0) "DLSS 5 runs 1 in 2 / 1 in 3": the right eye runs a frame after the left (its first run counts as one
        // frame older): never both eyes fresh in one frame and both reused in the next - each frame one eye has DLSS 5's
        // newest look, the steps no longer flicker in step in both eyes, and the GPU work is spread evenly over the
        // frames (no heavy every-2nd-frame spike - steadier frame times). Not with both eyes in one run (the atlas).
        // (1 in 4: two frames after - half the cycle, 4.6.6)
        if (cadence > 1 && in.eye == 1 && !e->staggered && !(in.pair && PairActive())) { e->staggered = true; e->resid_age = cadence >= 4 ? -2 : -1; }
        e->resid_q = in.orientation;
        e->resid_fov = in.fov;
        memcpy(e->resid_rect, e->rect, sizeof e->resid_rect);
        e->resid_eye_w = in.eye_w;
        e->resid_eye_h = in.eye_h;
        e->resid_act[0] = c.sizes[2]; e->resid_act[1] = c.sizes[3];
    } else if (resid && !nr_ok && !reuse) {
        e->have_resid = e->have_outer_resid = false;
    }
    if (!e->have_resid) e->stab_delta = false;
    if (resid && (nr_ok || reuse)) c.mode[1] |= 128u;
    float reuse_st[2] = {0.f, 0.f}; // (4.6.9) the stick turn put into the reused change's move (the composite takes it out again)
    if (reuse) {
        // the last run's change, moved by the head turn since then
        ++e->resid_age;
        Quat delta = Normalize(Mul(Conj(e->resid_q), in.orientation));
        float m[9];
        ToMatrix(delta, m);
        {   // the scene's own turn since DLSS 5's run (a stick turn): its measured rate, carried on - as the
            // motion pass applies it (fg_shaders.hpp SmTurn: pitch, then yaw, then the head's rotation)
            const float k = (float)std::max(1, e->resid_age) / (float)std::max(1, e->st_gap);
            const float ya = std::clamp(e->st_ab[0] * k, -0.15f, 0.15f), pi = std::clamp(e->st_ab[1] * k, -0.15f, 0.15f);
            if (std::fabs(ya) + std::fabs(pi) > 1e-5f) {
                reuse_st[0] = ya; reuse_st[1] = pi;
                const float ca = std::cos(ya), sa = std::sin(ya), cb = std::cos(pi), sb = std::sin(pi);
                const float t[9] = {ca, sa * sb, sa * cb, 0, cb, -sb, -sa, ca * sb, ca * cb}; // yaw * pitch
                float r[9];
                for (int i = 0; i < 3; ++i)
                    for (int j = 0; j < 3; ++j) r[i * 3 + j] = m[i * 3] * t[j] + m[i * 3 + 1] * t[3 + j] + m[i * 3 + 2] * t[6 + j];
                memcpy(m, r, sizeof m);
            }
        }
        c.rot[0] = m[0]; c.rot[1] = m[1]; c.rot[2] = m[2];
        c.rot[4] = m[3]; c.rot[5] = m[4]; c.rot[6] = m[5];
        c.rot[8] = m[6]; c.rot[9] = m[7]; c.rot[10] = m[8];
        c.prev_tan[0] = e->resid_fov.left; c.prev_tan[1] = e->resid_fov.right;
        c.prev_tan[2] = e->resid_fov.up; c.prev_tan[3] = e->resid_fov.down;
        memcpy(c.prev_rect, e->resid_rect, sizeof c.prev_rect);
        c.eye_sizes[2] = (float)e->resid_eye_w; c.eye_sizes[3] = (float)e->resid_eye_h;
        c.mode[1] |= 8u | 256u | (outer_ok ? 64u : 0u) | (outer_reused ? 64u | 512u : 0u);
        last_reused_ = true;
    } else {
        last_reused_ = false;
    }

    // ---- composite --------------------------------------------------------
    bind(); // NGX may have changed heaps / root signature
    uav_barrier(e->nrout);
    barrier(e->nrout, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (outer) {
        uav_barrier(e->pnrout);
        barrier(e->pnrout, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    if (stab && resid && reuse && !(stab_skip & 8)) {
        // ---- a frame in between: how much of the picture has moved on since DLSS 5's run ----
        const uint32_t mw = (c.sizes[2] + 7) / 8, mh = (c.sizes[3] + 7) / 8;
        barrier(e->nrmask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->SetPipelineState(pso_reuse_mask_);
        Constants o = c;
        o.params[0] = (float)mw; o.params[1] = (float)mh;
        list->SetComputeRoot32BitConstants(0, kRootConstants, &o, 0);
        list->SetComputeRootDescriptorTable(1, gpu(kStabMaskIn));
        list->SetComputeRootDescriptorTable(2, gpu(kStabMaskOut));
        list->Dispatch((mw + 7) / 8, (mh + 7) / 8, 1);
        uav_barrier(e->nrmask);
        barrier(e->nrmask, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    if (stab && resid && !reuse && nr_ok) {
        // ---- DLSS 5's look as a rule for the frames in between (a quarter of its resolution) ----
        if (!(stab_skip & 2)) {
            const uint32_t mw = (c.sizes[2] + 3) / 4, mh = (c.sizes[3] + 3) / 4;
            barrier(e->nrmodel, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->SetPipelineState(pso_resid_model_);
            Constants o = c;
            o.sizes[0] = mw; o.sizes[1] = mh;
            o.mode[2] = stab_prev ? 1u : 0u;
            list->SetComputeRoot32BitConstants(0, kRootConstants, &o, 0);
            list->SetComputeRootDescriptorTable(1, gpu(kStabModelIn));
            list->SetComputeRootDescriptorTable(2, gpu(kStabModelOut));
            list->SetComputeRootDescriptorTable(3, gpu(kStabModelIn2));
            list->Dispatch((mw + 7) / 8, (mh + 7) / 8, 1);
            uav_barrier(e->nrmodel);
            barrier(e->nrmodel, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        // ---- the fade from the run before to this one (half of DLSS 5's resolution) ----
        e->stab_delta = false;
        if (stab_prev && !(stab_skip & 4)) {
            const uint32_t dw = (c.sizes[2] + 1) / 2, dh = (c.sizes[3] + 1) / 2;
            barrier(e->nrdelta, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->SetPipelineState(pso_resid_delta_);
            Constants o = c;
            o.sizes[0] = dw; o.sizes[1] = dh;
            list->SetComputeRoot32BitConstants(0, kRootConstants, &o, 0);
            list->SetComputeRootDescriptorTable(1, gpu(kStabDeltaIn));
            list->SetComputeRootDescriptorTable(2, gpu(kStabDeltaOut));
            list->Dispatch((dw + 7) / 8, (dh + 7) / 8, 1);
            uav_barrier(e->nrdelta);
            barrier(e->nrdelta, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            e->stab_delta = true;
        }
    }
    if (!e->rt_out) barrier(e->out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const int final_uav = 12; // finished image: `out` (or `stage`)
    // Post-processing alone (DLSS 5 not running, no SMAA / Advanced sharpen / Light
    // bloom / Dehaze): the composite would only copy the eye - Post reads it directly
    // (one full-eye read and write less per eye and frame)
    // (4.6.0: Advanced Sharpen alone runs inside Post - no pass of its own; Dehaze reads the eye directly too)
    const uint32_t fx_want = e->post ? FxWanted(s) : 0u;
    const bool fold_sharpen = fx_want == 2u; // (kFxSharpen, engine_fx.cpp)
    const bool direct_post = e->post && !e->nr_enabled && !outer && (!fx_want || fold_sharpen);
    // (4.6.3) ...and with SMAA / Advanced Sharpen with others / Light Bloom the first of them reads the eye itself:
    // the composite's copy of the whole eye (a read and a write of every pixel, into a 16-bit image) is left out
    // whenever DLSS 5 is not running - post-processing on its own, a game with DLSS 5 switched off
    static const bool no_direct_fx = GetEnvironmentVariableW(L"NVR_TEST_NO_DIRECT_FX", nullptr, 0) > 0; // (tests: A / B)
    const bool direct_fx = !no_direct_fx && e->post && !e->nr_enabled && !outer && fx_want && !fold_sharpen && FxReady();
    float split[4] = {0, 0, 0, 0}; // Post: the box of `mid` the composite wrote (none: all of it)
    if (!direct_post && !direct_fx) {
        list->SetPipelineState(pso_composite_);
        list->SetComputeRoot32BitConstants(0, kRootConstants, &c, 0);
        // (a reused change: t3 is DLSS 5's last input - F_RCONF; since 4.6.5 with the outer pass too, which
        // needed that texture slot before)
        const bool rconf = reuse && e->color;
        Constants cc = c;
        if (rconf) cc.mode[1] |= 1024u;
        // (4.6.5) steady "1 in 2 / 1 in 3" (F_STAB), and how much of the run before is still shown: with
        // "1 in 2" a half on the frame DLSS 5 ran on and none on the next; with "1 in 3" two thirds, a third, none
        cc.post[0] = 0.f; cc.post[1] = 0.f;
        if (stab && resid && (nr_ok || reuse)) {
            cc.mode[1] |= 2048u;
            if (e->stab_delta) cc.post[0] = std::max(0.f, 1.f - (float)(std::max(0, e->resid_age) + 1) / (float)cadence);
            // (4.6.9) on a frame in between: 1 / frames since DLSS 5's run (the leading edge's band, shaders.hpp)
            static const bool no_edge = GetEnvironmentVariableW(L"NVR_TEST_NO_STAB_EDGE", nullptr, 0) > 0; // (tests: A / B)
            // (and on the frame it runs on, 1 / frames since the run before - none when that was the frame before)
            cc.rot[3] = reuse_st[0]; cc.rot[7] = reuse_st[1]; // (WarpEyePxHead)
            cc.post[1] = no_edge ? 0.f : reuse ? (e->resid_age > 0 ? 1.f / (float)e->resid_age : 0.f) : (e->st_gap > 1 ? 1.f / (float)e->st_gap : 0.f);
        }
        // (4.6.3) A fovea with post-processing (the region is the whole eye then): everything outside DLSS 5's
        // rectangle is the game's own image - the composite only copied it into `mid` for Post to read. Now
        // only the box around the rectangle is composited and Post reads the eye itself outside it: with the
        // default fovea two thirds of a whole-eye pass less, every frame. Not with the outer pass (it changes
        // the whole eye), SMAA / Light Bloom / Dehaze (they read `mid` everywhere).
        uint32_t dw = e->w, dh = e->h;
        static const bool no_split = GetEnvironmentVariableW(L"NVR_TEST_NO_SPLIT", nullptr, 0) > 0; // (tests: A / B)
        if (!no_split && e->post && !outer && (!fx_want || fold_sharpen) && s.post_dehaze <= 0.f && c.nr_rect[2] > 0 && c.nr_rect[3] > 0) {
            const int x0 = std::max(0, (int)std::floor(c.nr_rect[0]) - 2), y0 = std::max(0, (int)std::floor(c.nr_rect[1]) - 2);
            const int x1 = std::min((int)e->w, (int)std::ceil(c.nr_rect[0] + c.nr_rect[2]) + 2);
            const int y1 = std::min((int)e->h, (int)std::ceil(c.nr_rect[1] + c.nr_rect[3]) + 2);
            if (x1 - x0 > 16 && y1 - y0 > 16 && (uint64_t)(x1 - x0) * (y1 - y0) * 100 < (uint64_t)e->w * e->h * 85) {
                cc.mode[2] = (uint32_t)x0; cc.mode[3] = (uint32_t)y0;
                dw = (uint32_t)(x1 - x0); dh = (uint32_t)(y1 - y0);
                // what Post may read from `mid`: one pixel inside (its bilinear taps stay within what was written);
                // at the region's own border nothing lies outside
                split[0] = x0 > 0 ? x0 + 1.f : 0.f; split[1] = y0 > 0 ? y0 + 1.f : 0.f;
                split[2] = x1 < (int)e->w ? x1 - 1.f : (float)e->w; split[3] = y1 < (int)e->h ? y1 - 1.f : (float)e->h;
            }
        }
        list->SetComputeRoot32BitConstants(0, kRootConstants, &cc, 0);
        list->SetComputeRootDescriptorTable(1, gpu(3));
        list->SetComputeRootDescriptorTable(3, gpu(stab ? kStabComp : kStabWas));
        list->SetComputeRootDescriptorTable(2, gpu(e->post ? 15 : final_uav));
        list->Dispatch((dw + 7) / 8, (dh + 7) / 8, 1);
    }
    if (e->post) {
        // ---- post-processing over the whole eye ------------------------------
        uav_barrier(e->mid);
        barrier(e->mid, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        // SMAA, Advanced Sharpen, Light Bloom (engine_fx.cpp): their result is in `mid` or `fx`
        const uint32_t fx_bits = direct_post || fold_sharpen ? 0u : fx_want;
        fx_in_list_ = fx_bits != 0;
        const bool fx_ran = fx_bits && FxRecord(list, *e, s, c.mode[0], fx_bits, direct_fx);
        // (from the eye: the result is in `fx` or `mid`; had the effects not run after all - no memory for
        // their images - Post reads the eye itself)
        const bool in_fx = fx_ran;
        const bool fx_fell = direct_fx && !fx_wrote_;
        bind();
        // (image, Dehaze's dq) for the passes below; direct: the eye itself
        const int post_srv = direct_post || fx_fell ? 28 : in_fx ? 145 : 6;
        Constants pc = c;
        pc.rot[3] = std::clamp(s.post_dehaze, 0.f, 1.f); // Rot0.w: Dehaze strength
        pc.rot[4] = fold_sharpen ? std::clamp(s.post_adv_sharpen, 0.f, 1.f) : 0.f; // Rot1.x: Advanced Sharpen in Post
        pc.rot[5] = 1.f;                                                             // Rot1.y: protect outlines
        pc.rot[8] = split[0]; pc.rot[9] = split[1]; pc.rot[10] = split[2]; pc.rot[11] = split[3]; // Rot2: the composited box
        if (pc.rot[3] > 0.f && e->dh1 && e->dh2 && e->dq) {
            // ---- Dehaze: blurred luma at 1/4 resolution, 3 small passes (Post reads it once) ---
            const uint32_t qw = std::max(1u, e->w / 4), qh = std::max(1u, e->h / 4), hw = qw, hh = qh;
            pc.sizes[2] = qw; pc.sizes[3] = qh; // output size of all three
            list->SetComputeRoot32BitConstants(0, kRootConstants, &pc, 0);
            list->SetPipelineState(pso_dh1_);
            list->SetComputeRootDescriptorTable(1, gpu(post_srv)); // mid / fx
            list->SetComputeRootDescriptorTable(2, gpu(44)); // -> dh1
            list->Dispatch((hw + 7) / 8, (hh + 7) / 8, 1);
            uav_barrier(e->dh1);
            barrier(e->dh1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            list->SetPipelineState(pso_dhv_);
            list->SetComputeRootDescriptorTable(1, gpu(47)); // dh1
            list->SetComputeRootDescriptorTable(2, gpu(50)); // -> dh2
            list->Dispatch((hw + 7) / 8, (hh + 7) / 8, 1);
            uav_barrier(e->dh2);
            barrier(e->dh2, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            pc.sizes[2] = qw; pc.sizes[3] = qh; // 1/4
            list->SetComputeRoot32BitConstants(0, kRootConstants, &pc, 0);
            list->SetPipelineState(pso_dh2_);
            list->SetComputeRootDescriptorTable(1, gpu(53)); // dh2
            list->SetComputeRootDescriptorTable(2, gpu(56)); // -> dq
            list->Dispatch((qw + 7) / 8, (qh + 7) / 8, 1);
            uav_barrier(e->dq);
            barrier(e->dq, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            barrier(e->dh1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            barrier(e->dh2, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        } else {
            pc.rot[3] = 0.f;
        }
        list->SetPipelineState(pso_post_);
        list->SetComputeRoot32BitConstants(0, kRootConstants, &pc, 0);
        list->SetComputeRootDescriptorTable(1, gpu(post_srv));
        list->SetComputeRootDescriptorTable(2, gpu(final_uav));
        list->Dispatch((e->w + 7) / 8, (e->h + 7) / 8, 1);
        barrier(e->mid, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (in_fx) barrier(e->fx, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (pc.rot[3] > 0.f) barrier(e->dq, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (e->rt_out) {
        // ---- store pass: stage -> out (render target) ---------------------------
        uav_barrier(e->stage);
        barrier(e->stage, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        barrier(e->out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += (SIZE_T)(e->desc_base / kDescPerEye) * rtv_size_;
        list->SetGraphicsRootSignature(root_gfx_);
        list->SetPipelineState(pso_store_[e->out->GetDesc().Format]);
        list->SetGraphicsRootDescriptorTable(0, gpu(21));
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
        uav_barrier(e->out);
        barrier(e->out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    }
    barrier(e->in, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (e->src2) barrier(e->src2, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(e->nrout, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(e->color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(e->motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(e->depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (e->lo())
        for (ID3D12Resource* r : {e->lo_color, e->lo_motion, e->lo_depth})
            barrier(r, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (outer) {
        for (ID3D12Resource* r : {e->pcolor, e->pmotion, e->pdepth, e->pnrout})
            barrier(r, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    CaptureIfRequested(*e, in, list, e->out, D3D12_RESOURCE_STATE_COMMON);
    list->EndQuery(queries_, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
    list->ResolveQueryData(queries_, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, readback_, (UINT64)slot * 16);

    bool ok = SUCCEEDED(list->Close());
    // a pair: the left eye's lists go around this right eye's (its DLSS 5 run is in this one)
    if (parked) {
        // the left eye of a pair: held back until the right eye's DLSS 5 run is recorded
        park_.back = list;
        park_.back_ok = ok;
        park_.done_value = plan.done_value;
        park_.trial = (uint8_t)(pair_phase_ == 2 && GetTickCount64() - pair_phase_at_ > 400 ? 2 : 0);
        park_.on = true;
        if (!ok) { SetError(NrState::EvalFailed, "command list close failed"); PairListFailed(slot, 0); }
    } else if (ok) {
        ID3D12CommandList* lists[3];
        UINT n = 0;
        if (pair_with.on && pair_with.front_ok) lists[n++] = pair_with.front;
        lists[n++] = list;
        if (pair_with.on && pair_with.back_ok) lists[n++] = pair_with.back;
        queue_->ExecuteCommandLists(n, lists);
    } else {
        if (pair_with.on) { // (the left eye's lists without the run: its image as it was)
            ID3D12CommandList* lists[2];
            UINT n = 0;
            if (pair_with.front_ok) lists[n++] = pair_with.front;
            if (pair_with.back_ok) lists[n++] = pair_with.back;
            if (n) queue_->ExecuteCommandLists(n, lists);
        }
        SetError(NrState::EvalFailed, "command list close failed");
        // a list whose Close failed is not reused (resetting it is where drivers fall over): a
        // new one for this slot.
        list_[slot]->Release();
        list_[slot] = nullptr;
        if (SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc_[slot], nullptr, IID_PPV_ARGS(&list_[slot]))))
            list_[slot]->Close();
        if (smaa_luts_in_list_) smaa_luts_ready_ = false;
        if (fx_in_list_ && fx_state_ > 0) {
            Log("post effects: a frame with them failed");
        }
    }
    smaa_luts_in_list_ = false;
    fx_in_list_ = false;
    if (pair_with.on) {
        if (pair_with.e->fence) queue_->Signal(pair_with.e->fence, pair_with.done_value);
        ring_value_[pair_with.slot] = ++ring_counter_;
        ring_role_[pair_with.slot] = 1;
        ring_trial_[pair_with.slot] = ok && nr_ok ? pair_with.trial : 0;
        ring_has_query_[pair_with.slot] = ok && pair_with.front_ok && pair_with.back_ok;
    }
    // (the trial's two-run side: a pair's eyes, DLSS 5 run fresh)
    ring_role_[slot] = parked ? 1 : pair_with.on ? 2 : 0;
    ring_trial_[slot] = !parked && !pair_with.on && in.pair && nr_ok && pair_phase_ == 1 && GetTickCount64() - pair_phase_at_ > 400 ? 1 : 0;
    if (parked) {
        ring_has_query_[slot] = false; // (set when the pair runs)
    } else {
        if (e->fence) queue_->Signal(e->fence, plan.done_value); // always: the bridge may already be waiting on it
        ring_value_[slot] = ++ring_counter_;
        queue_->Signal(ring_fence_, ring_value_[slot]);
        if (ngx_made_open_) { ngx_made_open_ = false; ngx_made_value_ = ring_value_[slot]; }
        ring_has_query_[slot] = ok;
    }
    if (!shots_new_.empty()) {
        // its own fence: the PNG writer waits for exactly this work
        if (ok && !shot_fence_) device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&shot_fence_));
        if (ok && shot_fence_) queue_->Signal(shot_fence_, ++shot_fence_value_);
        if (ok && shot_fence_) StartShotWriters(shot_fence_value_);
        else for (Shot& sh : shots_new_) sh.buffer->Release();
        shots_new_.clear();
    }

    if (ok && in.has_pose) { // (an image sent again may get this result back)
        e->last_ok = true;
        e->last_gen = e->generation;
        e->last_x = plan.x; e->last_y = plan.y; e->last_w = plan.w; e->last_h = plan.h;
        e->last_q = in.orientation;
        e->last_fov = in.fov;
        e->repeats = 0;
    }
    if (in.has_pose && !reuse) { // DLSS 5's history spans from its last run to its next
        e->has_prev = true;
        e->prev_q = in.orientation;
        e->prev_fov = in.fov;
        memcpy(e->prev_rect, e->rect, sizeof e->prev_rect);
        e->prev_eye_w = in.eye_w;
        e->prev_eye_h = in.eye_h;
    }
    if (ok && nr_ok) state_ = NrState::Running;
    CheckLostLocked();
    return ok;
}

// ---------------------------------------------------------------------------
// screenshots (hotkey): the processed eye images as PNG
// ---------------------------------------------------------------------------
bool Engine::ShotWanted(const EyeInput& in) {
    if ((selftest_ && !GetEnvironmentVariableW(L"NVR_TEST_SHOT", nullptr, 0)) || in.eye > 1) return false; // quad-view inner views: the outer ones are the picture
    const long req = ScreenshotRequests();
    const ULONGLONG now = GetTickCount64();
    if (req != shot_seen_) {
        shot_seen_ = req;
        shot_keys_.clear();
        shot_eyes_.clear();
        shot_until_ = now + 3000;
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t b[64];
        swprintf(b, 64, L"%04u-%02u-%02u_%02u-%02u-%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        shot_stamp_ = b;
    }
    // which eyes: both (two PNGs), or only the left / the right one
    const int which = settings_.screenshot_eyes;
    if ((which == 1 && in.eye != 0) || (which == 2 && in.eye != 1)) return false;
    if (now >= shot_until_ || shot_keys_.size() >= (which ? 1u : 2u)) return false;
    return std::find(shot_keys_.begin(), shot_keys_.end(), in.key) == shot_keys_.end();
}

void Engine::CaptureIfRequested(Eye& e, const EyeInput& in, ID3D12GraphicsCommandList* list, ID3D12Resource* src,
                                D3D12_RESOURCE_STATES state) {
    if (!ShotWanted(in) || e.w != in.eye_w || e.h != in.eye_h || !src) return; // not the whole eye yet: next frame
    shot_keys_.push_back(in.key);
    D3D12_RESOURCE_DESC td = src->GetDesc();
    Shot sh;
    UINT rows = 0;
    UINT64 row_size = 0, total = 0;
    device_->GetCopyableFootprints(&td, 0, 1, 0, &sh.fp, &rows, &row_size, &total);
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    // every row padded to RowPitch: the reader maps Offset + RowPitch * h bytes
    // (GetCopyableFootprints' total leaves the last row short - Map refused that range)
    bd.Width = std::max<UINT64>(total, sh.fp.Offset + (UINT64)sh.fp.Footprint.RowPitch * rows);
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&sh.buffer)))) {
        Log("engine: screenshot buffer allocation failed");
        return;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = src;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = state;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{sh.buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = sh.fp;
    D3D12_TEXTURE_COPY_LOCATION from{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
    sh.w = e.w;
    sh.h = e.h;
    sh.format = td.Format;
    sh.perceptual = src != e.out && in.encoded; // `fin` holds the same values as the eye image would
    sh.eye = in.eye;
    sh.stamp = shot_stamp_;
    // two views reporting the same eye (rare): keep both files
    sh.suffix = (in.eye == 0 ? L"_left" : L"_right");
    for (size_t i = 0; i + 1 < shot_keys_.size(); ++i)
        if (shot_eyes_.size() > i && shot_eyes_[i] == in.eye) sh.suffix += L"_" + std::to_wstring(shot_keys_.size());
    shot_eyes_.resize(shot_keys_.size());
    shot_eyes_.back() = in.eye;
    shots_new_.push_back(sh);
}

namespace {
float Half(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp((float)m, -24) : e == 31 ? 65504.f : std::ldexp((float)(m | 1024), (int)e - 25);
    return s ? -v : v;
}
uint8_t Srgb8(float v) {
    v = std::clamp(v, 0.f, 1.f);
    v = v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f;
    return (uint8_t)std::lround(v * 255.f);
}
float Uf11(uint32_t v, int mbits) { // unsigned small floats of R11G11B10
    const uint32_t e = v >> mbits, m = v & ((1u << mbits) - 1);
    if (e == 0) return std::ldexp((float)m, -14 - mbits);
    if (e == 31) return 65000.f;
    return std::ldexp((float)(m | (1u << mbits)), (int)e - 15 - mbits);
}
// pixel -> BGR8 (8/10-bit formats hold display values; float formats are linear)
uint8_t Unorm8(float v) { return (uint8_t)std::lround(std::clamp(v, 0.f, 1.f) * 255.f); }
bool ToBgr(DXGI_FORMAT f, const uint8_t* p, uint8_t* o, bool perceptual) {
    if (perceptual && (f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS)) {
        uint16_t c[3]; memcpy(c, p, 6);
        o[2] = Unorm8(Half(c[0])); o[1] = Unorm8(Half(c[1])); o[0] = Unorm8(Half(c[2]));
        return true;
    }
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; return true;
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; return true;
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS: {
        uint32_t v; memcpy(&v, p, 4);
        o[2] = (uint8_t)(((v >> 0) & 1023) * 255 / 1023); o[1] = (uint8_t)(((v >> 10) & 1023) * 255 / 1023);
        o[0] = (uint8_t)(((v >> 20) & 1023) * 255 / 1023); return true;
    }
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS: {
        uint16_t c[3]; memcpy(c, p, 6);
        o[2] = Srgb8(Half(c[0])); o[1] = Srgb8(Half(c[1])); o[0] = Srgb8(Half(c[2])); return true;
    }
    case DXGI_FORMAT_R32G32B32A32_FLOAT: {
        float c[3]; memcpy(c, p, 12);
        o[2] = Srgb8(c[0]); o[1] = Srgb8(c[1]); o[0] = Srgb8(c[2]); return true;
    }
    case DXGI_FORMAT_R11G11B10_FLOAT: {
        uint32_t v; memcpy(&v, p, 4);
        o[2] = Srgb8(Uf11(v & 2047, 6)); o[1] = Srgb8(Uf11((v >> 11) & 2047, 6)); o[0] = Srgb8(Uf11(v >> 22, 5)); return true;
    }
    default: return false;
    }
}
uint32_t BytesPerPixel(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    default: return 4;
    }
}
const GUID kClsidWic = {0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}};
const GUID kIidWicFactory = {0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}};
const GUID kPng = {0x1b7cfaf4, 0x713f, 0x473c, {0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf}};
const GUID kBgr24 = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0c}};

bool WritePng(const std::wstring& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& bgr) {
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    IWICImagingFactory* f = nullptr;
    IWICStream* st = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    if (SUCCEEDED(CoCreateInstance(kClsidWic, nullptr, CLSCTX_INPROC_SERVER, kIidWicFactory, (void**)&f)) &&
        SUCCEEDED(f->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(f->CreateEncoder(kPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) &&
        SUCCEEDED(fr->SetSize(w, h))) {
        WICPixelFormatGUID pf = kBgr24;
        if (SUCCEEDED(fr->SetPixelFormat(&pf)) && pf == kBgr24 &&
            SUCCEEDED(fr->WritePixels(h, w * 3, (UINT)bgr.size(), (BYTE*)bgr.data())) && SUCCEEDED(fr->Commit()) &&
            SUCCEEDED(enc->Commit()))
            ok = true;
    }
    if (fr) fr->Release();
    if (enc) enc->Release();
    if (st) st->Release();
    if (f) f->Release();
    if (SUCCEEDED(co)) CoUninitialize();
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

std::wstring GameName() {
    {   // the game this process works for (engine host, XRBridge32's host)
        std::wstring g = ThisProcessGame();
        if (g.size() > 4 && _wcsicmp(g.c_str() + g.size() - 4, L".exe") == 0) g.resize(g.size() - 4);
        if (!g.empty()) return g;
    }
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring n = p;
    n = n.substr(n.find_last_of(L"\\/") + 1);
    if (n.size() > 4) n.resize(n.size() - 4);
    // the engine host works for a game: name the file after that game
    if (n.find(L"_Engine") != std::wstring::npos) {
        wchar_t g[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"NVR_GAME", g, MAX_PATH)) n = g;
        else n = L"VR";
    }
    return n;
}
} // namespace

void Engine::StartShotWriters(uint64_t ring_value) {
    const std::wstring folder = ScreenshotFolder(settings_);
    for (Shot sh : shots_new_) {
        SafeDetach("screenshot", [this, sh, folder, ring_value]() {
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (shot_fence_->GetCompletedValue() < ring_value && ev) {
                shot_fence_->SetEventOnCompletion(ring_value, ev);
                WaitForSingleObject(ev, 10000);
            }
            if (ev) CloseHandle(ev);
            std::vector<uint8_t> bgr((size_t)sh.w * sh.h * 3);
            bool conv = true;
            void* map = nullptr;
            const uint64_t done = shot_fence_->GetCompletedValue();
            HRESULT mh = E_PENDING;
            if (done >= ring_value) {
                // (a driver refused Map without a range on a real system - E_INVALIDARG, XRBridge32's host:
                // tried again with the exact range, then after a moment)
                const D3D12_RESOURCE_DESC bdsc = sh.buffer->GetDesc();
                const D3D12_RANGE all{0, (SIZE_T)bdsc.Width};
                for (int attempt = 0; attempt < 3 && !map; ++attempt) {
                    mh = sh.buffer->Map(0, attempt == 0 ? nullptr : &all, &map);
                    if (FAILED(mh)) { map = nullptr; if (attempt) Sleep(20); }
                }
            }
            if (done >= ring_value && SUCCEEDED(mh) && map) {
                const uint32_t bpp = BytesPerPixel(sh.format);
                for (uint32_t y = 0; y < sh.h && conv; ++y) {
                    const uint8_t* row = (const uint8_t*)map + sh.fp.Offset + (size_t)y * sh.fp.Footprint.RowPitch;
                    for (uint32_t x = 0; x < sh.w && conv; ++x) conv = ToBgr(sh.format, row + x * bpp, &bgr[((size_t)y * sh.w + x) * 3], sh.perceptual);
                }
                D3D12_RANGE none{0, 0};
                sh.buffer->Unmap(0, &none);
                if (!conv) Log("engine: screenshot: eye format %d cannot be converted", (int)sh.format);
            } else {
                conv = false;
                Log("engine: screenshot: GPU copy not readable (fence %llu of %llu, map 0x%08lX)", (unsigned long long)done,
                    (unsigned long long)ring_value, (unsigned long)mh);
            }
            sh.buffer->Release();
            if (!conv) return;
            const std::wstring name = GameName() + L"_" + sh.stamp + sh.suffix + L".png";
            std::wstring path;
            bool ok = false;
            for (const std::wstring& dir : {folder, DataDir() + L"\\Screenshots"}) {
                SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
                path = dir + L"\\" + name;
                if ((ok = WritePng(path, sh.w, sh.h, bgr))) break;
                Log("engine: could not write %ls - trying the next folder", path.c_str());
            }
            if (!ok) { Log("engine: screenshot could not be saved"); return; }
            Log("engine: screenshot saved %ls (%ux%u)", path.c_str(), sh.w, sh.h);
            {
                std::lock_guard<std::mutex> l(mutex_);
                snprintf(message_, sizeof message_, "Screenshot saved: %ls", name.c_str());
            }
            if (HWND panel = FindWindowW(APP_ID_W L".Control", nullptr)) PostMessageW(panel, kScreenshotSavedMsg, sh.eye, 0);
        });
    }
}


// ---------------------------------------------------------------------------
// self-test
// ---------------------------------------------------------------------------
std::string Engine::SelfTest(bool* ok) {
    if (ok) *ok = false;
    LUID luid{};
    if (!DefaultAdapterLuid(luid)) return "No GPU adapter found";
    Engine* e = ForAdapter(luid);
    if (!e) return "The D3D12 engine could not start on this GPU (see logs)";
    return e->RunSelfTest(ok);
}

std::string Engine::RunSelfTest(bool* ok) {
    Settings saved;
    {
        std::lock_guard<std::mutex> l(mutex_);
        saved = settings_;
        LoadSettings(settings_); // newest path to the NR runtime
        UseProfile(settings_, saved.profile_game.empty() ? ThisProcessGame() : saved.profile_game);
        settings_.fov_game_off = false; // (the self-test checks the fovea)
        settings_.enabled = true;
        settings_.foveated = true;
        settings_.fovea_width = settings_.fovea_height = 0.5f;
        settings_.show_border = true;
        settings_.blend = 1.f;
        settings_.working_scale = 1.f;
        settings_.post = false;
        settings_.periph_nr = false;
        settings_.post_without_nr = false;
        { // tests: NR resolution, detail keeping, cadence
            wchar_t b[16] = {};
            if (GetEnvironmentVariableW(L"NVR_TEST_SCALE", b, 16)) { settings_.working_scale = (float)_wtof(b); settings_.show_border = false; }
            // the fovea's size (a headset's real region in the benchmark)
            if (GetEnvironmentVariableW(L"NVR_TEST_FOVEA_W", b, 16)) { settings_.fovea_width = (float)_wtof(b); settings_.show_border = false; }
            if (GetEnvironmentVariableW(L"NVR_TEST_FOVEA_H", b, 16)) { settings_.fovea_height = (float)_wtof(b); settings_.show_border = false; }
            if (GetEnvironmentVariableW(L"NVR_TEST_KEEP", b, 16)) settings_.nr_keep_detail = _wtoi(b) != 0;
            if (GetEnvironmentVariableW(L"NVR_TEST_CADENCE", b, 16)) settings_.nr_cadence = _wtoi(b);
            if (GetEnvironmentVariableW(L"NVR_TEST_MOTION", b, 16)) settings_.motion = (MotionMode)std::clamp(_wtoi(b), 0, 2);
            // the NR upscaler's filter (0 nearest .. 3 Lanczos) and its detail (sharpens the DLSS 5 layer)
            if (GetEnvironmentVariableW(L"NVR_TEST_UPFILTER", b, 16)) { settings_.nr_upscale = true; settings_.nr_upscale_filter = _wtoi(b); }
            if (GetEnvironmentVariableW(L"NVR_TEST_UPDETAIL", b, 16)) { settings_.nr_upscale = true; settings_.upscale_detail = (float)_wtof(b); }
            if (GetEnvironmentVariableW(L"NVR_TEST_SCENE_TURN", b, 16)) { settings_.foveated = false; settings_.nr_cadence = 1; settings_.show_border = false; }
            if (GetEnvironmentVariableW(L"NVR_TEST_HEAD_LOCKED", b, 16)) { settings_.foveated = false; settings_.nr_cadence = 1; settings_.show_border = false; }
            // "DLSS 5 runs 1 in 2 / 1 in 3" over a sequence of frames (see NVR_TEST_STAB below)
            if (GetEnvironmentVariableW(L"NVR_TEST_STAB", b, 16)) {
                // (NVR_TEST_STAB_FOV=1: with the fovea; =2: with the fovea and the outer pass)
                wchar_t fv[8] = {};
                const int fov = GetEnvironmentVariableW(L"NVR_TEST_STAB_FOV", fv, 8) ? _wtoi(fv) : 0;
                settings_.foveated = fov != 0; settings_.periph_nr = fov == 2; settings_.show_border = false;
            }
            test_active_ = GetEnvironmentVariableW(L"NVR_TEST_ACTIVE", b, 16) ? (float)_wtof(b) : 0.f;
            if (GetEnvironmentVariableW(L"NVR_TEST_DEHAZE", b, 16)) {
                settings_.post = true; settings_.post_dehaze = (float)_wtof(b); settings_.show_border = false;
                settings_.post_sharpen = settings_.post_fxaa = settings_.post_contrast = settings_.post_tone = settings_.post_detail = 0.f;
                settings_.post_saturation = 1.f;
            }
            // post-processing without DLSS 5 (1: sharpen + colour only - the direct path; 2: with SMAA)
            if (GetEnvironmentVariableW(L"NVR_TEST_POSTONLY", b, 16)) {
                const int mode = _wtoi(b);
                settings_.enabled = false; settings_.post = true; settings_.post_without_nr = true; settings_.show_border = false;
                settings_.post_dehaze = 0.f; settings_.post_sharpen = 1.f; settings_.post_saturation = 1.3f;
                settings_.post_fxaa = settings_.post_contrast = settings_.post_tone = settings_.post_detail = 0.f;
                settings_.post_smaa = mode == 2; settings_.post_smaa_amount = mode == 2 ? 1.f : 0.f; settings_.post_adv_sharpen = 0.f; settings_.post_bloom = 0.f;
            }
            // every combination of the app's / VR panel's image settings (combo_test.exe)
            if (GetEnvironmentVariableW(L"NVR_TEST_COMBO", b, 16)) {
                const int m = _wtoi(b);
                settings_.show_border = false;
                settings_.enabled = (m & 1) != 0;
                settings_.foveated = (m & 2) != 0;
                settings_.post = (m & 4) != 0;
                settings_.post_without_nr = true;
                settings_.post_smaa = (m & 8) != 0; settings_.post_smaa_amount = (m & 8) ? 0.8f : 0.f;
                settings_.post_adv_sharpen = (m & 16) ? 0.7f : 0.f;
                settings_.post_bloom = (m & 32) ? 0.5f : 0.f;
                settings_.post_fxaa = (m & 64) ? 1.f : 0.f;
                settings_.post_dehaze = (m & 128) ? 0.6f : 0.f;
                settings_.nr_cadence = (m & 256) ? 2 : 1;
                settings_.working_scale = (m & 512) ? 0.5f : 1.f;
                settings_.nr_keep_detail = (m & 1024) != 0;
                settings_.post_sharpen = (m & 2048) ? 0.8f : 0.f;
                settings_.periph_nr = (m & 4096) != 0;
                settings_.fov_game_off = (m & 8192) != 0; // VR panel: Foveated DLSS 5 off for this game
            }
            // post effects alone (bits: 1 SMAA, 2 Advanced Sharpen, 4 Light Bloom)
            if (GetEnvironmentVariableW(L"NVR_TEST_FX", b, 16)) {
                const int bits = _wtoi(b);
                settings_.post = true; settings_.show_border = false; settings_.post_dehaze = 0.f;
                settings_.post_sharpen = settings_.post_fxaa = settings_.post_contrast = settings_.post_tone = settings_.post_detail = 0.f;
                settings_.post_saturation = 1.f;
                settings_.post_smaa = (bits & 1) != 0; settings_.post_smaa_quality = 3; settings_.post_smaa_amount = (bits & 1) ? 1.f : 0.f;
                settings_.post_adv_sharpen = (bits & 2) ? 1.f : 0.f;
                settings_.post_bloom = (bits & 4) ? 1.f : 0.f; settings_.post_bloom_threshold = 0.6f; // (the default threshold)
            }
        }
        selftest_ = true;
        eye_retry_after_ = 0;
        if (!ngx_.Ready() && ngx_loading_ != 1) { ngx_ = ngx::Runtime(); ngx_loading_ = 0; }
    }
    auto restore = [&]() {
        std::lock_guard<std::mutex> l(mutex_);
        for (uint64_t k : {0x5E1F7E57ull, 0x5E1F7E58ull})
            for (auto it = eyes_.begin(); it != eyes_.end(); ++it)
                if ((*it)->key == k) { ReleaseEyeResources(**it); if ((*it)->fence) (*it)->fence->Release(); if ((*it)->hfence) CloseHandle((*it)->hfence); eyes_.erase(it); break; }
        settings_ = saved;
        selftest_ = false;
    };
    EyeInput in;
    in.key = 0x5E1F7E57ull;
    in.eye_w = in.eye_h = 1024;
    { // tests: an eye width whose rows are not a multiple of 256 bytes (real headsets: 3472...)
        wchar_t b[16] = {};
        if (GetEnvironmentVariableW(L"NVR_TEST_EYE_W", b, 16) && _wtoi(b) >= 64) in.eye_w = (uint32_t)_wtoi(b);
        if (GetEnvironmentVariableW(L"NVR_TEST_EYE_H", b, 16) && _wtoi(b) >= 64) in.eye_h = (uint32_t)_wtoi(b);
    }
    in.format = PixelFormat::RGBA8;
    in.encoded = true;
    in.has_pose = true;
    in.fov = FovTan{-1, 1, 1, -1};
    EyePlan plan;
    if (!Plan(in, plan)) {
        std::string m = message_;
        restore();
        return "FAILED: " + (m.empty() ? std::string("could not prepare the test") : m);
    }
    Eye* eye = (Eye*)plan.engine_eye;
    const uint32_t w = plan.w, h = plan.h;

    // test image: smooth gradient with a checker, uploaded into the region texture
    D3D12_RESOURCE_DESC td = eye->in->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row_size = 0, total = 0;
    device_->GetCopyableFootprints(&td, 0, 1, 0, &fp, &rows, &row_size, &total);
    auto buffer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = type;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* r = nullptr;
        device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    ID3D12Resource* up = buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* down = buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    std::vector<uint8_t> src((size_t)w * h * 4);
    // post-effect tests: hard, aliased slanted bands too (what anti-aliasing is for)
    const bool fx_pattern = GetEnvironmentVariableW(L"NVR_TEST_FX", nullptr, 0) != 0;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t* p = &src[((size_t)y * w + x) * 4];
            bool chk = ((x / 32) + (y / 32)) & 1;
            p[0] = (uint8_t)(40 + 150 * x / w + (chk ? 20 : 0));
            p[1] = (uint8_t)(60 + 120 * y / h);
            p[2] = (uint8_t)(90 + (chk ? 30 : 0));
            p[3] = 255;
            if (fx_pattern && ((x + 3 * y) / 40) % 3 == 0) { p[0] = 235; p[1] = 230; p[2] = 220; }
        }
    if (!up || !down) { if (up) up->Release(); if (down) down->Release(); restore(); return "FAILED: buffer allocation"; }
    void* map = nullptr;
    up->Map(0, nullptr, &map);
    for (uint32_t y = 0; y < h; ++y) memcpy((uint8_t*)map + fp.Offset + (size_t)y * fp.Footprint.RowPitch, &src[(size_t)y * w * 4], (size_t)w * 4);
    up->Unmap(0, nullptr);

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
        br.Transition.Subresource = 0;
        br.Transition.StateBefore = a;
        br.Transition.StateAfter = b;
        l->ResourceBarrier(1, &br);
    };
    run([&](ID3D12GraphicsCommandList* l) {
        trans(l, eye->in, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{eye->in, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION from{up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        from.PlacedFootprint = fp;
        l->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
        trans(l, eye->in, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    });

    // a few frames, so the temporal path (history, motion vectors) runs too
    ULONGLONG t0 = GetTickCount64();
    const int made0 = features_made_;
    const float act = test_active_;
    nr_runs_ = 0;
    int test_frames = 4; // tests: more frames (NVR_TEST_FRAMES), e.g. to count DLSS 5's runs with a cadence
    {
        wchar_t b[16] = {};
        if (GetEnvironmentVariableW(L"NVR_TEST_FRAMES", b, 16)) test_frames = std::clamp(_wtoi(b), 2, 30);
    }
    // tests: a stick turn (NVR_TEST_SCENE_TURN=<degrees per frame>): the scene turns,
    // the head does not - the image is drawn anew for each frame from directions
    float st_deg = 0.f;
    {
        wchar_t b[16] = {};
        if (GetEnvironmentVariableW(L"NVR_TEST_SCENE_TURN", b, 16)) st_deg = (float)_wtof(b);
    }
    // tests: a head-locked picture (NVR_TEST_HEAD_LOCKED=<degrees per frame>): the head
    // turns, the image does not move (Osiris / screen viewers with "lock to head", HUD-only frames):
    // the scene turn must take the head's turn back out, so DLSS 5 gets no motion
    float hl_deg = 0.f;
    {
        wchar_t b[16] = {};
        if (GetEnvironmentVariableW(L"NVR_TEST_HEAD_LOCKED", b, 16)) hl_deg = (float)_wtof(b);
    }
    auto scene_image = [&](float yaw_deg) {
        auto hash = [](int x, int y) { uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u; h = (h ^ (h >> 13)) * 1274126177u; return (h ^ (h >> 16)) & 255u; };
        auto noise = [&](float u, float v) { // value noise, bilinear
            int x0 = (int)std::floor(u), y0 = (int)std::floor(v);
            float fx = u - x0, fy = v - y0;
            float a = (float)hash(x0, y0), b2 = (float)hash(x0 + 1, y0), c2 = (float)hash(x0, y0 + 1), d = (float)hash(x0 + 1, y0 + 1);
            return (a * (1 - fx) + b2 * fx) * (1 - fy) + (c2 * (1 - fx) + d * fx) * fy;
        };
        void* mp = nullptr;
        up->Map(0, nullptr, &mp);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                const float tx = -1.f + 2.f * (x + 0.5f) / w, ty = 1.f - 2.f * (y + 0.5f) / h;
                const float az = std::atan(tx) * 57.2958f + yaw_deg, el = std::atan(ty / std::sqrt(1 + tx * tx)) * 57.2958f;
                const float n1 = noise(az / 1.5f, el / 1.5f), n2 = noise(az / 6.f + 50, el / 6.f + 50);
                uint8_t* q = (uint8_t*)mp + fp.Offset + (size_t)y * fp.Footprint.RowPitch + x * 4;
                q[0] = (uint8_t)(n1 * 0.6f + n2 * 0.4f); q[1] = (uint8_t)(n2 * 0.7f + 40); q[2] = (uint8_t)(n1 * 0.5f + 60); q[3] = 255;
            }
        up->Unmap(0, nullptr);
        run([&](ID3D12GraphicsCommandList* l) {
            trans(l, eye->in, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dst{eye->in, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            D3D12_TEXTURE_COPY_LOCATION from{up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            from.PlacedFootprint = fp;
            l->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
            trans(l, eye->in, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        });
    };
    if (st_deg != 0.f || hl_deg != 0.f) { scene_image(0.f); in.orientation = Quat{}; }
    // tests (NVR_TEST_ASYNC_MODELS): models made as in a game - every frame timed until DLSS 5 runs
    char async_line[200] = {};
    async_test_ = GetEnvironmentVariableW(L"NVR_TEST_ASYNC_MODELS", nullptr, 0) != 0;
    if (async_test_) {
        {   // (from scratch: this eye's models are made again, as at a game's start)
            std::lock_guard<std::mutex> l(mutex_);
            Retired r;
            for (int p = 0; p < Eye::kSlots; ++p) {
                if (eye->feature[p]) { r.features.push_back(eye->feature[p]); eye->feature[p] = nullptr; }
                if (eye->params[p].raw()) { r.params.push_back(eye->params[p]); eye->params[p] = ngx::Params(); }
                eye->fkey[p] = FeatureKey{};
                eye->feature_failed[p] = false;
            }
            r.value = RetireMark();
            retired_.push_back(std::move(r));
        }
        const unsigned runs0 = nr_runs_;
        const ULONGLONG ta = GetTickCount64();
        double slowest = 0;
        int before = 0;
        LARGE_INTEGER fq;
        QueryPerformanceFrequency(&fq);
        while (GetTickCount64() - ta < 30000) {
            LARGE_INTEGER a, b;
            QueryPerformanceCounter(&a);
            if (Plan(in, plan)) Submit(in, plan);
            QueryPerformanceCounter(&b);
            slowest = std::max(slowest, (b.QuadPart - a.QuadPart) * 1000.0 / fq.QuadPart);
            if (nr_runs_ > runs0) break;
            ++before;
            Sleep(11);
        }
        snprintf(async_line, sizeof async_line, "\nAsync models: DLSS 5 ran after %d frames with the game's image (%.1f s), slowest frame %.0f ms%s",
                 before, (GetTickCount64() - ta) / 1000.0, slowest, nr_runs_ > runs0 ? "" : " - DLSS 5 never ran");
        async_test_ = false;
    }
    bool submitted = Submit(in, plan);
    for (int i = 0; i < test_frames - 1 && submitted; ++i) {
        if (st_deg != 0.f) { scene_image(st_deg * (i + 1)); if (Plan(in, plan)) submitted = Submit(in, plan); continue; }
        if (hl_deg != 0.f) {
            const float a = hl_deg * (i + 1) * 3.14159265f / 360.f;
            in.orientation = Normalize(Quat{0, std::sin(a), 0, std::cos(a)});
            scene_image(0.f); // (the same picture, written again like a new frame)
            if (Plan(in, plan)) submitted = Submit(in, plan);
            continue;
        }
        in.orientation = Normalize(Quat{0, 0.01f * (i + 1), 0, 1});
        if (act > 0) test_active_ = (i & 1) ? 1.f : act; // the automatic performance moving the NR resolution (50, 50, 100, 50 %)
        if (Plan(in, plan)) submitted = Submit(in, plan);
    }
    // tests (NVR_TEST_STAB=<scene>, NVR_TEST_STAB_DUMP=<folder>): "DLSS 5 runs 1 in 2 /
    // 1 in 3" over a sequence of frames, every finished image written as a PPM - compared outside with the same
    // sequence run on every frame. Scenes: 1 nothing moves, 2 a square crossing a still background, 3 the lower
    // half of the picture sliding (walking past something near), 4 the head turning in a still world.
    {
        wchar_t b[16] = {}, dir[MAX_PATH] = {};
        const int sc = GetEnvironmentVariableW(L"NVR_TEST_STAB", b, 16) ? _wtoi(b) : 0;
        if (sc && submitted && GetEnvironmentVariableW(L"NVR_TEST_STAB_DUMP", dir, MAX_PATH)) {
            const float speed = GetEnvironmentVariableW(L"NVR_TEST_STAB_SPEED", b, 16) ? (float)_wtof(b) : 4.f;
            auto hash = [](int x, int y) { uint32_t q = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u; q = (q ^ (q >> 13)) * 1274126177u; return (q ^ (q >> 16)) & 255u; };
            auto noise = [&](float u, float v) {
                int x0 = (int)std::floor(u), y0 = (int)std::floor(v);
                float fx = u - x0, fy = v - y0;
                float a = (float)hash(x0, y0), b2 = (float)hash(x0 + 1, y0), c2 = (float)hash(x0, y0 + 1), d = (float)hash(x0 + 1, y0 + 1);
                return (a * (1 - fx) + b2 * fx) * (1 - fy) + (c2 * (1 - fx) + d * fx) * fy;
            };
            // NVR_TEST_STAB_SRC=<P6 PPM>: a real picture as the world (scene 4: _PPD pixels of it a degree)
            std::vector<uint8_t> pic; int pw_ = 0, ph_ = 0;
            {
                wchar_t sp[MAX_PATH] = {};
                if (GetEnvironmentVariableW(L"NVR_TEST_STAB_SRC", sp, MAX_PATH))
                    if (FILE* f = _wfopen(sp, L"rb")) {
                        int mx = 0;
                        if (fscanf(f, "P6 %d %d %d", &pw_, &ph_, &mx) == 3 && pw_ > 1 && ph_ > 1 && pw_ <= 16384 && ph_ <= 16384) {
                            fgetc(f);
                            pic.resize((size_t)pw_ * ph_ * 3);
                            if (fread(pic.data(), 1, pic.size(), f) != pic.size()) pic.clear();
                        }
                        fclose(f);
                    }
            }
            const float ppd = GetEnvironmentVariableW(L"NVR_TEST_STAB_PPD", b, 16) ? (float)_wtof(b) : 11.f;
            auto world = [&](float u, float v, uint8_t* q) { // a textured world: large shapes, fine grain, a few hard edges
                if (!pic.empty()) {
                    u = std::clamp(u, 0.f, pw_ - 1.001f); v = std::clamp(v, 0.f, ph_ - 1.001f);
                    const int x0 = (int)u, y0 = (int)v;
                    const float fx = u - x0, fy = v - y0;
                    const uint8_t *p0 = &pic[((size_t)y0 * pw_ + x0) * 3], *p1 = p0 + (size_t)pw_ * 3;
                    for (int c = 0; c < 3; ++c)
                        q[c] = (uint8_t)std::lround((p0[c] * (1 - fx) + p0[c + 3] * fx) * (1 - fy) + (p1[c] * (1 - fx) + p1[c + 3] * fx) * fy);
                    q[3] = 255;
                    return;
                }
                const float n1 = noise(u / 7.f, v / 7.f), n2 = noise(u / 40.f + 50, v / 40.f + 50), n3 = noise(u / 2.f + 9, v / 2.f + 3);
                const bool bar = std::fmod(std::fabs(u) + 0.35f * std::fabs(v), 190.f) < 22.f;
                q[0] = (uint8_t)std::clamp(n1 * 0.35f + n2 * 0.45f + n3 * 0.12f + (bar ? 60.f : 0.f), 0.f, 255.f);
                q[1] = (uint8_t)std::clamp(n2 * 0.6f + n3 * 0.1f + 40.f, 0.f, 255.f);
                q[2] = (uint8_t)std::clamp(n1 * 0.4f + 50.f + (bar ? -30.f : 0.f), 0.f, 255.f);
                q[3] = 255;
            };
            auto frame_image = [&](int i) {
                void* mp = nullptr;
                up->Map(0, nullptr, &mp);
                const float off = speed * i;
                for (uint32_t y = 0; y < h; ++y) {
                    uint8_t* row = (uint8_t*)mp + fp.Offset + (size_t)y * fp.Footprint.RowPitch;
                    for (uint32_t x = 0; x < w; ++x) {
                        uint8_t* q = row + x * 4;
                        if (sc == 4) {
                            const float tx = -1.f + 2.f * (x + 0.5f) / w, ty = 1.f - 2.f * (y + 0.5f) / h;
                            const float az = std::atan(tx) * 57.2958f + 0.1f * speed * i, el = std::atan(ty / std::sqrt(1 + tx * tx)) * 57.2958f;
                            if (pic.empty()) world(az * 11.f + 3000.f, -el * 11.f + 3000.f, q);
                            else world(az * ppd + pw_ * 0.5f, -el * ppd + ph_ * 0.5f, q);
                        } else if (sc == 3 && y >= h / 2) {
                            world((float)x + off, (float)y, q);
                        } else {
                            world((float)x, (float)y, q);
                        }
                        if (sc == 2) {
                            const float sx = 180.f + off, sy = h * 0.45f;
                            if (x >= sx && x < sx + 130.f && y >= sy && y < sy + 130.f) {
                                const bool st = ((int)(x - sx) / 9) & 1;
                                q[0] = st ? 240 : 205; q[1] = st ? 170 : 120; q[2] = 40;
                            }
                        }
                    }
                }
                up->Unmap(0, nullptr);
                run([&](ID3D12GraphicsCommandList* l) {
                    trans(l, eye->in, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                    D3D12_TEXTURE_COPY_LOCATION dst{eye->in, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                    D3D12_TEXTURE_COPY_LOCATION from{up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                    from.PlacedFootprint = fp;
                    l->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
                    trans(l, eye->in, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                });
            };
            int frames = 20;
            if (GetEnvironmentVariableW(L"NVR_TEST_STAB_FRAMES", b, 16)) frames = std::clamp(_wtoi(b), 4, 60);
            for (int i = 0; i < frames && submitted; ++i) {
                frame_image(i);
                // (scene 4: the head turns left by what the world moves right in the picture)
                static const float sign = GetEnvironmentVariableW(L"NVR_TEST_STAB_SIGN", nullptr, 0) > 0 ? -1.f : 1.f;
                const float a = sc == 4 ? sign * 0.1f * speed * i * 3.14159265f / 360.f : 0.f;
                in.orientation = Normalize(Quat{0, std::sin(a), 0, std::cos(a)});
                submitted = Plan(in, plan) && Submit(in, plan);
                WaitIdle();
                run([&](ID3D12GraphicsCommandList* l) {
                    trans(l, eye->out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    D3D12_TEXTURE_COPY_LOCATION dst{down, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                    dst.PlacedFootprint = fp;
                    D3D12_TEXTURE_COPY_LOCATION from{eye->out, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                    l->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
                    trans(l, eye->out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                });
                WaitIdle();
                wchar_t path[MAX_PATH + 32];
                swprintf(path, MAX_PATH + 32, L"%ls\\f%02d.ppm", dir, i);
                void* m = nullptr;
                down->Map(0, nullptr, &m);
                if (FILE* f = _wfopen(path, L"wb")) {
                    fprintf(f, "P6\n%u %u\n255\n", w, h);
                    for (uint32_t y = 0; y < h; ++y)
                        for (uint32_t x = 0; x < w; ++x) fwrite((const uint8_t*)m + fp.Offset + (size_t)y * fp.Footprint.RowPitch + x * 4, 1, 3, f);
                    fclose(f);
                }
                D3D12_RANGE none{0, 0};
                down->Unmap(0, &none);
            }
        }
    }
    // tests (NVR_TEST_BENCH=<frames>): the same frame again and again, each timed until the GPU
    // is done - what one frame of the chosen settings costs (on a software GPU: the shaders' work, relatively)
    // NVR_TEST_BENCH_STEREO=1: both eyes in every frame, as a headset has them (time per frame, video
    // memory of the whole pair)
    char bench_line[400] = {};
    {
        wchar_t b[16] = {};
        const int nb = GetEnvironmentVariableW(L"NVR_TEST_BENCH", b, 16) ? std::clamp(_wtoi(b), 1, 600) : 0;
        const bool stereo = GetEnvironmentVariableW(L"NVR_TEST_BENCH_STEREO", b, 16) && _wtoi(b) != 0;
        if (nb && submitted) {
            EyeInput r = in;
            r.key = 0x5E1F7E58ull;
            r.eye = 1;
            EyePlan rp;
            const Quat q0 = in.orientation;
            unsigned runs = nr_runs_;
            auto frame = [&](int i) {
                const float a = 0.002f * (float)(i + 1);
                in.orientation = r.orientation = Normalize(Quat{0, std::sin(a) * 0.05f, 0, 1});
                if (Plan(in, plan)) Submit(in, plan);
                if (stereo && Plan(r, rp)) Submit(r, rp);
            };
            for (int i = 0; i < 24; ++i) frame(i); // (models made, clocks up)
            WaitIdle();
            runs = nr_runs_;
            LARGE_INTEGER fq, t0, t1;
            QueryPerformanceFrequency(&fq);
            std::vector<double> v;
            double sum = 0;
            for (int i = 0; i < nb; ++i) {
                QueryPerformanceCounter(&t0);
                frame(i + 24);
                WaitIdle();
                QueryPerformanceCounter(&t1);
                v.push_back((t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart);
                sum += v.back();
            }
            runs = nr_runs_ - runs;
            std::sort(v.begin(), v.end());
            snprintf(bench_line, sizeof bench_line, "\nBench: mean %.2f ms, median %.2f, p95 %.2f, max %.2f - %d frames, %s, eye %ux%u, region %ux%u, NR %ux%u, %u pass(es), DLSS 5 runs %.2f a frame, video memory %lld MB",
                     sum / nb, v[v.size() / 2], v[(size_t)(v.size() * 0.95)], v.back(), nb, stereo ? "both eyes" : "one eye", in.eye_w, in.eye_h, w, h,
                     eye->lo() ? eye->lw : eye->ww, eye->lo() ? eye->lh : eye->wh, last_passes_, runs / (double)nb, VramUsedMb());
            if (last_sr_) strncat(bench_line, last_sr_ == 2 ? ", DLSS RR ran" : ", DLSS SR ran", sizeof bench_line - strlen(bench_line) - 1);
            in.orientation = q0;
        }
    }
    // tests (NVR_TEST_REPEAT): the same image sent again, marked (EyeInput::repeat) - as an
    // alternate-eye game's copied eye or a pair sent again: 3 times its last result back (no DLSS 5 run,
    // the same pixels), the 4th time DLSS 5 runs again
    char repeat_line[220] = {};
    if (submitted && GetEnvironmentVariableW(L"NVR_TEST_REPEAT", nullptr, 0)) {
        auto read_out = [&]() {
            run([&](ID3D12GraphicsCommandList* l) {
                trans(l, eye->out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION dst{down, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                dst.PlacedFootprint = fp;
                D3D12_TEXTURE_COPY_LOCATION from{eye->out, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                l->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
                trans(l, eye->out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            });
            WaitIdle();
            std::vector<uint8_t> v((size_t)w * h * 4);
            void* m = nullptr;
            down->Map(0, nullptr, &m);
            for (uint32_t y = 0; y < h; ++y) memcpy(&v[(size_t)y * w * 4], (const uint8_t*)m + fp.Offset + (size_t)y * fp.Footprint.RowPitch, (size_t)w * 4);
            D3D12_RANGE none{0, 0};
            down->Unmap(0, &none);
            return v;
        };
        WaitIdle();
        const std::vector<uint8_t> before = read_out();
        const unsigned r0 = nr_runs_;
        in.repeat = 1;
        int given = 0;
        for (int k = 0; k < 3; ++k)
            if (Plan(in, plan) && Submit(in, plan)) ++given;
        WaitIdle();
        const unsigned runs3 = nr_runs_ - r0;
        const bool same = read_out() == before;
        if (Plan(in, plan)) Submit(in, plan);
        WaitIdle();
        const unsigned runs4 = nr_runs_ - r0;
        in.repeat = 0;
        snprintf(repeat_line, sizeof repeat_line, "\nRepeats: 3 images sent again - DLSS 5 ran %u time(s), %d given back, pixels %s; the 4th: DLSS 5 ran %s",
                 runs3, given, same ? "identical" : "CHANGED", runs4 > runs3 ? "again" : "NOT");
    }
    if (GetEnvironmentVariableW(L"NVR_TEST_PANEL", nullptr, 0)) // tests: frames at a VR rate, for the panel
        for (int i = 0, n = [] { wchar_t b[8] = {}; return GetEnvironmentVariableW(L"NVR_TEST_PANEL_FRAMES", b, 8) ? _wtoi(b) : 60; }();
             i < n && submitted; ++i) {
            Sleep(12);
            if (Plan(in, plan)) submitted = Submit(in, plan);
        }
    run([&](ID3D12GraphicsCommandList* l) {
        trans(l, eye->out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{down, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION from{eye->out, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        l->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
        trans(l, eye->out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    });
    WaitIdle();
    ULONGLONG elapsed = GetTickCount64() - t0;

    // analyse
    int cyan = 0;
    double diff_center = 0;
    int center_n = 0;
    bool corner_same = true;
    down->Map(0, nullptr, &map);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* o = (const uint8_t*)map + fp.Offset + (size_t)y * fp.Footprint.RowPitch + x * 4;
            const uint8_t* i = &src[((size_t)y * w + x) * 4];
            if (o[0] < 20 && o[1] > 180 && o[2] > 220) ++cyan;
            float dx = (x + 0.5f) / w - 0.5f, dy = (y + 0.5f) / h - 0.5f;
            if (dx * dx + dy * dy < 0.04f) { diff_center += std::abs(o[0] - i[0]) + std::abs(o[1] - i[1]) + std::abs(o[2] - i[2]); ++center_n; }
            if ((x < 4 || x >= w - 4) && (y < 4 || y >= h - 4))
                corner_same = corner_same && o[0] == i[0] && o[1] == i[1] && o[2] == i[2];
        }
    {   // tests: the finished image as a PPM file (NVR_TEST_DUMP=<path>)
        wchar_t dump[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"NVR_TEST_DUMP", dump, MAX_PATH))
            if (FILE* f = _wfopen(dump, L"wb")) {
                fprintf(f, "P6\n%u %u\n255\n", w, h);
                for (uint32_t y = 0; y < h; ++y)
                    for (uint32_t x = 0; x < w; ++x) fwrite((const uint8_t*)map + fp.Offset + (size_t)y * fp.Footprint.RowPitch + x * 4, 1, 3, f);
                fclose(f);
            }
    }
    down->Unmap(0, nullptr);

    if (st_deg != 0.f || hl_deg != 0.f) { // tests: what the scene turn measured (radians -> degrees)
        WaitIdle();
        const float yaw = eye->st_rb_map ? eye->st_rb_map[0] * 57.2958f : 0.f, pitch = eye->st_rb_map ? eye->st_rb_map[1] * 57.2958f : 0.f;
        char t[160];
        snprintf(t, sizeof t, "Scene turn measured: yaw %.3f pitch %.3f degrees (confidence %.2f); ", yaw, pitch, eye->st_rb_map ? eye->st_rb_map[2] : 0.f);
        scene_turn_report_ = t;
    } else scene_turn_report_.clear();
    char rep[1500];
    const bool nr_ran = state_ == NrState::Running;
    std::wstring rt_path = ngx_.LoadedPath();
    std::wstring rt_name = rt_path.substr(rt_path.find_last_of(L"\\/") + 1);
    snprintf(rep, sizeof rep,
             "%s\n"
             "Runtime: %ls\n"
             "Fovea %ux%u of a 1024x1024 eye \xC2\xB7 NR %ux%u \xC2\xB7 %u pass%s \xC2\xB7 4 frames in %llu ms\n"
             "DLSS-NR %s \xC2\xB7 composite %s \xC2\xB7 outline %s \xC2\xB7 rest untouched %s\n"
             "Average change inside the fovea: %.1f/255%s \xC2\xB7 features made %d \xC2\xB7 DLSS 5 ran on %u of %d frames",
             nr_ran && cyan > 0 && corner_same ? "PASSED - DLSS 5 runs on this GPU" : "FAILED",
             rt_name.empty() ? L"(not loaded)" : rt_name.c_str(), w, h, eye->ww, eye->wh, last_passes_,
             last_passes_ == 1 ? "" : "es", (unsigned long long)elapsed,
             nr_ran ? "ok" : message_, submitted ? "ok" : "failed", cyan > 0 ? "ok" : "missing",
             corner_same ? "yes" : "NO", center_n ? diff_center / center_n / 3 : 0.0,
             !nr_ran ? "" : diff_center < 1 ? " (unchanged)" : "", features_made_ - made0, nr_runs_, test_frames);
    if (async_line[0]) strncat(rep, async_line, sizeof rep - strlen(rep) - 1);
    if (repeat_line[0]) strncat(rep, repeat_line, sizeof rep - strlen(rep) - 1);
    if (bench_line[0]) strncat(rep, bench_line, sizeof rep - strlen(rep) - 1);
    test_active_ = 0.f;
    // phase 2: post-processing over the whole eye (FXAA, sharpen, grading)
    bool post_ok = false;
    {
        {
            std::lock_guard<std::mutex> l(mutex_);
            settings_.post = true;
            settings_.post_fxaa = 0.5f;
            settings_.post_sharpen = 0.5f;
            settings_.post_contrast = 0.1f;
            settings_.post_saturation = 1.2f;
            settings_.post_tone = 0.3f;
        }
        EyePlan p2;
        if (Plan(in, p2) && p2.w == in.eye_w && p2.h == in.eye_h && Submit(in, p2)) {
            WaitIdle();
            post_ok = device_->GetDeviceRemovedReason() == S_OK;
        }
    }
    {
        size_t len = strlen(rep);
        snprintf(rep + len, sizeof rep - len, "\nPost-processing (FXAA, sharpen, contrast, saturation, tone): %s",
                 post_ok ? "ok" : "FAILED");
    }
    // phase 2b: outer low-resolution pass + NR upscaler at 50 % NR resolution
    bool outer_ok = false;
    {
        {
            std::lock_guard<std::mutex> l(mutex_);
            settings_.post = false;
            settings_.periph_nr = true;
            settings_.nr_upscale = true;
            settings_.upscale_detail = 0.5f;
            settings_.working_scale = 0.5f;
        }
        EyePlan p2;
        if (Plan(in, p2) && p2.w == in.eye_w && p2.h == in.eye_h && Submit(in, p2) && Plan(in, p2) && Submit(in, p2)) {
            WaitIdle();
            outer_ok = device_->GetDeviceRemovedReason() == S_OK;
        }
        std::lock_guard<std::mutex> l(mutex_);
        settings_.periph_nr = false;
        settings_.working_scale = 1.f;
    }
    {
        size_t len = strlen(rep);
        snprintf(rep + len, sizeof rep - len, "\nOuter DLSS 5 (low resolution) + NR upscaler: %s", outer_ok ? "ok" : "FAILED");
    }
    // phase 3: a B8G8R8A8 eye (UEVR, Unreal, Oculus games) through the
    // render-target store pass, which formats without compute writes use
    bool bgra_ok = false;
    {
        {
            std::lock_guard<std::mutex> l(mutex_);
            settings_.post = false;
            force_rt_out_ = true;
        }
        EyeInput b = in;
        b.key = 0x5E1F7E58ull;
        b.format = PixelFormat::BGRA8;
        EyePlan p3;
        if (Plan(b, p3) && p3.w == w && p3.h == h) {
            Eye* be = (Eye*)p3.engine_eye;
            run([&](ID3D12GraphicsCommandList* l) { // same test image (byte order does not matter for the check)
                trans(l, be->in, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION dst{be->in, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                D3D12_TEXTURE_COPY_LOCATION from{up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                from.PlacedFootprint = fp;
                from.PlacedFootprint.Footprint.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                l->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
                trans(l, be->in, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            });
            if (Submit(b, p3)) {
                run([&](ID3D12GraphicsCommandList* l) {
                    trans(l, be->out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    D3D12_TEXTURE_COPY_LOCATION dst{down, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                    dst.PlacedFootprint = fp;
                    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    D3D12_TEXTURE_COPY_LOCATION from{be->out, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                    l->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
                    trans(l, be->out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                });
                WaitIdle();
                // untouched corners must come back bit-exact through stage -> render target
                bool same = true;
                down->Map(0, nullptr, &map);
                for (uint32_t yy = 0; yy < h; ++yy)
                    for (uint32_t xx = 0; xx < w; ++xx) {
                        if (!((xx < 4 || xx >= w - 4) && (yy < 4 || yy >= h - 4))) continue;
                        const uint8_t* o = (const uint8_t*)map + fp.Offset + (size_t)yy * fp.Footprint.RowPitch + xx * 4;
                        const uint8_t* i = &src[((size_t)yy * w + xx) * 4];
                        same = same && o[0] == i[0] && o[1] == i[1] && o[2] == i[2];
                    }
                down->Unmap(0, nullptr);
                bgra_ok = same && be->rt_out && device_->GetDeviceRemovedReason() == S_OK;
            }
        }
        std::lock_guard<std::mutex> l(mutex_);
        force_rt_out_ = false;
    }
    up->Release();
    down->Release();
    {
        size_t len = strlen(rep);
        snprintf(rep + len, sizeof rep - len, "\nBGRA eyes (store pass): %s", bgra_ok ? "ok" : "FAILED");
    }
    {
        size_t len = strlen(rep);
        snprintf(rep + len, sizeof rep - len, "\n%s", SharingReport().c_str());
    }
    if (ngx::Runtime::ArchSpoofed()) {
        size_t len = strlen(rep);
        snprintf(rep + len, sizeof rep - len, "\nGPU: RTX 20/30/40 - the NR runtime's Blackwell-only check is answered (arch_spoof)");
    }
    if (ok) *ok = nr_ran && cyan > 0 && corner_same && post_ok && outer_ok && bgra_ok;
    Log("self-test: %s", rep);
    restore();
    return scene_turn_report_ + rep;
}

// How D3D11 games (and every 32-bit / OpenGL game) can share images with the
// engine on this PC: a game-like D3D11 device opens a texture created by D3D11
// (the route PSVR2 Clarity uses first) and one created by D3D12.
std::string Engine::SharingReport() {
    HMODULE d11 = LoadLibraryW(L"d3d11.dll");
    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    auto create_factory = dxgi ? (CreateFactory1Fn)GetProcAddress(dxgi, "CreateDXGIFactory1") : nullptr;
    auto create = d11 ? (PFN_D3D11_CREATE_DEVICE)GetProcAddress(d11, "D3D11CreateDevice") : nullptr;
    IDXGIFactory4* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    if (create_factory && SUCCEEDED(create_factory(IID_PPV_ARGS(&factory)))) {
        factory->EnumAdapterByLuid(luid_, IID_PPV_ARGS(&adapter));
        factory->Release();
    }
    ID3D11Device* game = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    if (create && adapter) create(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &game, nullptr, nullptr);
    if (adapter) adapter->Release();
    ID3D11Device1* game1 = nullptr;
    if (!game || FAILED(game->QueryInterface(IID_PPV_ARGS(&game1)))) {
        if (game) game->Release();
        return "D3D11 games: not checked (no D3D11.1 device)";
    }
    auto try_open = [&](HANDLE h) -> HRESULT {
        ID3D11Texture2D* t = nullptr;
        HRESULT hr = game1->OpenSharedResource1(h, IID_PPV_ARGS(&t));
        if (t) t->Release();
        return hr;
    };
    HRESULT via11 = E_FAIL, via12 = E_FAIL;
    {
        Eye tmp;
        std::lock_guard<std::mutex> l(mutex_);
        if (MakeD3D11Shared(tmp, 256, 256, DXGI_FORMAT_B8G8R8A8_UNORM, true)) {
            via11 = try_open(tmp.hin);
            if (SUCCEEDED(via11)) via11 = try_open(tmp.hout);
        }
        for (IUnknown** u : {&tmp.in11, &tmp.out11}) if (*u) (*u)->Release();
        for (HANDLE h : {tmp.hin, tmp.hout}) if (h) CloseHandle(h);
        for (ID3D12Resource* r : {tmp.in, tmp.out}) if (r) r->Release();
    }
    {
        ID3D12Resource* r = MakeTexture(device_, 256, 256, DXGI_FORMAT_B8G8R8A8_UNORM, false, true, D3D12_RESOURCE_STATE_COMMON);
        HANDLE h = nullptr;
        if (r && SUCCEEDED(device_->CreateSharedHandle(r, nullptr, GENERIC_ALL, nullptr, &h))) via12 = try_open(h);
        if (h) CloseHandle(h);
        if (r) r->Release();
    }
    game1->Release();
    game->Release();
    char buf[200];
    snprintf(buf, sizeof buf, "D3D11 / 32-bit / OpenGL games: sharing %s (D3D11-created 0x%08lX, D3D12-created 0x%08lX)",
             SUCCEEDED(via11) || SUCCEEDED(via12) ? "ok" : "FAILED", via11, via12);
    Log("self-test: %s", buf);
    return buf;
}

void Engine::FillStatus(StatusSlot* slot) const {
    if (!slot) return;
    // Called from xrEndFrame for the app's display: while a submit or a feature
    // rebuild holds the engine (up to ~0.7 s), skip this update instead of
    // making the game's frame wait for it.
    std::unique_lock<std::mutex> l(mutex_, std::try_to_lock);
    if (!l.owns_lock()) return;
    slot->state = (uint32_t)state_;
    slot->eye_w = last_eye_w_; slot->eye_h = last_eye_h_;
    slot->region_w = last_region_w_; slot->region_h = last_region_h_;
    slot->work_w = last_work_w_; slot->work_h = last_work_h_;
    slot->gpu_ms = gpu_ms_;
    slot->passes = last_passes_;
    const bool warn = warn_at_ && GetTickCount64() - warn_at_ < 3000;
    memcpy(slot->message, warn ? warn_ : message_, sizeof slot->message);
    // for the log: what really ran on the last picture
    static const char* const kModeName[] = {"DLAA", "Quality", "Balanced", "Performance", "Ultra Performance"};
    const Settings& s = settings_;
    std::string d;
    char b[120];
    if (!submit_at_ || GetTickCount64() - submit_at_ > 1500) { d = "no DLSS, Super Resolution or post-processing ran"; slot->gpu_ms = 0; }
    else {
        if (!s.dlss_only && last_passes_) { snprintf(b, sizeof b, "DLSS 5 on %ux%u x%u, ", last_work_w_, last_work_h_, last_passes_); d += b; }
        if (last_sr_) { snprintf(b, sizeof b, "%s %s, ", last_sr_ == 2 ? "Ray Reconstruction" : "DLSS", kModeName[std::clamp(s.dlss_sr_mode, 0, 4)]); d += b; }
        if (last_sr_ && s.dlss_sr_mode) { snprintf(b, sizeof b, "from %ux%u, ", last_work_w_, last_work_h_); d += b; }
        if (last_vsr_) { snprintf(b, sizeof b, "Super Resolution %d %ux%u to %ux%u, ", last_vsr_, last_vsw_, last_vsh_, last_vsow_, last_vsoh_); d += b; }
        if (d.empty()) d = "nothing ran on it, ";
        snprintf(b, sizeof b, "area %ux%u at %u,%u, %s", last_region_w_, last_region_h_, last_x_, last_y_, last_outer_ ? "outside too" : "outside not");
        d += b;
    }
    strncpy(slot->detail, d.c_str(), sizeof slot->detail - 1);
}

} // namespace nvr

namespace nvr {
// DLSS Super Resolution (NVIDIA's nvngx_dlss.dll, NGX feature 1) as DLAA on DLSS 5's output:
// loaded on a thread of its own the first time it is wanted (like DLSS Gen).
bool Engine::DlssSrReady() {
    int st = dlss_sr_state_;
    if (st == 1) return true;
    if (st == 2) return false;
    if (st == -1 && settings_.dlss_sr_dll == dlss_sr_tried_path_ && dlss_sr_missing_) { Warn("A DLSS fájlja (nvngx_dlss.dll) hiányzik vagy nem indul. Nézd meg a DLL-ek oldalt."); return false; }
    dlss_sr_missing_ = true; // (looked for again in 5 s if it does not load)
    dlss_sr_tried_path_ = settings_.dlss_sr_dll;
    dlss_sr_ = ngx::Runtime();
    dlss_sr_.Configure(L"nvngx_dlss.dll", ngx::kFeatureSuperSampling);
    auto load = [this](std::wstring path, uint64_t app) {
        const bool ok = dlss_sr_.Init(device_, path, app);
        if (ok) Log("dlss-sr: DLSS Super Resolution ready (%ls)", dlss_sr_.LoadedPath().c_str());
        else Log("dlss-sr: DLSS Super Resolution unavailable: %s", dlss_sr_.Error().c_str());
        dlss_sr_state_ = ok ? 1 : -1;
    };
    if (selftest_) { load(dlss_sr_tried_path_, settings_.ngx_app_id); return dlss_sr_state_ == 1; }
    dlss_sr_state_ = 2;
    SafeDetach("dlss-sr: load", [load, p = dlss_sr_tried_path_, app = settings_.ngx_app_id] { load(p, app); },
               [this] { dlss_sr_state_ = -1; });
    return false;
}

static void SrTransition(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER br{};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource = r;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.StateBefore = a;
    br.Transition.StateAfter = b;
    list->ResourceBarrier(1, &br);
}

// NVSDK_NGX_PerfQuality_Value for an input / output ratio
static int PerfQualityOf(float r) {
    return r >= 0.98f ? 5 /* DLAA */ : r >= 0.62f ? 2 /* Quality */ : r >= 0.54f ? 1 /* Balanced */ : r >= 0.42f ? 0 /* Performance */ : 3 /* Ultra Performance */;
}
static const char* PerfQualityName(int q) {
    return q == 5 ? "DLAA" : q == 2 ? "Quality" : q == 1 ? "Balanced" : q == 0 ? "Performance" : "Ultra Performance";
}
static const char* const kSrModes[] = {"DLAA", "Quality", "Balanced", "Performance", "UltraPerformance", "UltraQuality"};

// A game that changes its eye size a few times in a row (DeoVR's start: 6144, 4637, 2408, 2048, 4096 wide): the models are
// made once the size has stayed the same for a while. By then the last size's textures and models are freed too - before,
// both were in video memory at once, and making the next model took 30 s.
bool Engine::SrSettled(const Eye& e) const {
    return selftest_ || !e.sized_at || GetTickCount64() - e.sized_at >= 1500;
}

// DLSS Super Resolution on DLSS 5's result, with DLSS 5's own motion (region UV, scaled by its size) and depth.
//   DLAA:    nrout (UAV, ww x wh) -> copy -> 1:1 -> nrout. Its temporal history smooths edges and shimmer.
//   Quality: lo_out (readable, lw x lh) -> the region's size -> nrout.
bool Engine::RunDlssSr(ID3D12GraphicsCommandList* list, Eye& e, bool reset) {
    const Settings& s = settings_;
    const bool lo = e.lo();
    // made once for the NR resolution set (cw x ch); while automatic performance runs DLSS 5 lower it pauses
    // (no rebuild on every step), its history reset for when it comes back
    const uint32_t W = lo ? e.lw : e.ww, H = lo ? e.lh : e.wh;
    const uint32_t OW = lo ? (uint32_t)std::lround(e.nr_rect[2]) : W, OH = lo ? (uint32_t)std::lround(e.nr_rect[3]) : H;
    ID3D12Resource *motion = lo ? e.lo_motion : e.motion, *depth = lo ? e.lo_depth : e.depth;
    if (W != e.ncw() || H != e.nch()) { e.sr_reset = true; return false; }
    if (W < 64 || H < 64 || !e.nrout || !motion || !depth) return false;
    if (!DlssSrReady() || (!e.sr && !SrSettled(e))) return false;
    if (!lo && !e.sr_in) {
        const D3D12_RESOURCE_DESC od = e.nrout->GetDesc();
        e.sr_in = MakeTexture(device_, (uint32_t)od.Width, od.Height, od.Format, false, false,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (!e.sr_in) { NVR_LOG_ONCE("dlss-sr: no video memory for its input"); e.sr_failed = true; Warn("Nincs elég videómemória a DLSS-hez. 5 másodpercenként újrapróbálom."); return false; }
        e.sr_reset = true;
    }
    if (e.sr && (e.sr_w != W || e.sr_h != H || e.sr_ow != OW || e.sr_oh != OH || e.sr_preset != s.dlss_sr_preset)) {
        Retired r;
        r.sr_features.push_back(e.sr);
        if (e.sr_p.raw()) r.sr_params.push_back(e.sr_p);
        r.value = RetireMark();
        retired_.push_back(std::move(r));
        e.sr = nullptr; e.sr_p = ngx::Params();
        if (e.sr_w) e.sr_failed = false; // (0: thrown away after a failed frame)
    }
    if (e.sr_failed) return false;
    const int q = PerfQualityOf((float)W / (float)std::max(1u, OW));
    if (!e.sr) {
        e.sr_p = dlss_sr_.Allocate();
        const ngx::Params& P = e.sr_p;
        if (!P.raw()) { e.sr_failed = true; return false; }
        P.SetU("CreationNodeMask", 1u); P.SetU("VisibilityNodeMask", 1u);
        P.SetU("Width", W); P.SetU("Height", H);
        P.SetU("OutWidth", OW); P.SetU("OutHeight", OH);
        P.SetI("PerfQualityValue", q);
        P.SetI("RTXValue", 0);
        P.SetI("DLSS.Feature.Create.Flags", 1 << 1); // MVLowRes: motion at the input resolution
        P.SetI("DLSS.Enable.Output.Subrects", 0);
        for (const char* k : kSrModes) P.SetU((std::string("DLSS.Hint.Render.Preset.") + k).c_str(), (unsigned)s.dlss_sr_preset);
        ngx_made_open_ = true;
        const ngx::Result cr = dlss_sr_.Create(list, P, &e.sr);
        Log("dlss-sr: %s feature %ux%u -> %ux%u preset %d -> 0x%08X", PerfQualityName(q), W, H, OW, OH, s.dlss_sr_preset, cr);
        if (!ngx::Ok(cr) || !e.sr) {
            e.sr = nullptr;
            dlss_sr_.Destroy(e.sr_p); e.sr_p = ngx::Params();
            e.sr_failed = true;
            Warn("A DLSS nem indult el ekkora képpel (0x%08X). 5 másodpercenként újrapróbálom.", cr);
            return false;
        }
        e.sr_w = W; e.sr_h = H; e.sr_ow = OW; e.sr_oh = OH; e.sr_preset = s.dlss_sr_preset; e.sr_reset = true;
    }
    if (!lo) { // DLSS 5's result becomes DLSS SR's input
        SrTransition(list, e.nrout, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        SrTransition(list, e.sr_in, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(e.sr_in, e.nrout);
        SrTransition(list, e.nrout, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        SrTransition(list, e.sr_in, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    const ngx::Params& P = e.sr_p;
    P.SetRes("Color", lo ? e.lo_out : e.sr_in);
    P.SetRes("Output", e.nrout);
    P.SetRes("Depth", depth);
    P.SetRes("MotionVectors", motion);
    for (const char* k : {"TransparencyMask", "ExposureTexture", "DLSS.Input.Bias.Current.Color.Mask"}) P.SetRes(k, nullptr);
    P.SetF("Jitter.Offset.X", 0.0f); P.SetF("Jitter.Offset.Y", 0.0f);
    P.SetF("Sharpness", 0.0f);
    P.SetI("Reset", (reset || e.sr_reset) ? 1 : 0);
    P.SetF("MV.Scale.X", (float)W); P.SetF("MV.Scale.Y", (float)H); // vectors are stored in region UV
    for (const char* k : {"DLSS.Input.Color.Subrect.Base.X", "DLSS.Input.Color.Subrect.Base.Y", "DLSS.Input.Depth.Subrect.Base.X",
                          "DLSS.Input.Depth.Subrect.Base.Y", "DLSS.Input.MV.Subrect.Base.X", "DLSS.Input.MV.Subrect.Base.Y",
                          "DLSS.Output.Subrect.Base.X", "DLSS.Output.Subrect.Base.Y"})
        P.SetU(k, 0u);
    P.SetU("DLSS.Render.Subrect.Dimensions.Width", W);
    P.SetU("DLSS.Render.Subrect.Dimensions.Height", H);
    P.SetF("DLSS.Pre.Exposure", 1.0f);
    P.SetF("DLSS.Exposure.Scale", 1.0f);
    const ngx::Result r = dlss_sr_.Evaluate(list, e.sr, P);
    if (!ngx::Ok(r)) {
        Log("dlss-sr: evaluation failed 0x%08X - a new feature in 5 s", r);
        e.sr_failed = true;
        e.sr_w = 0; // (made anew then)
        return false;
    }
    D3D12_RESOURCE_BARRIER u{};
    u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    u.UAV.pResource = e.nrout;
    list->ResourceBarrier(1, &u);
    e.sr_reset = false;
    static int told = -1;
    const int now = q + (s.dlss_only ? 100 : 0);
    if (told != now) { told = now; Log("dlss-sr: %s running on %s (%ux%u -> %ux%u, preset %d)", PerfQualityName(q), s.dlss_only ? "the game's own picture, without DLSS 5" : "DLSS 5's output", W, H, OW, OH, s.dlss_sr_preset); }
    return true;
}

// ---- RTX Video Super Resolution ------------------------------------------------
bool Engine::VsrReady() {
    const int st = vsr_state_;
    if (st == 1) return true;
    if (st == 2) return false;
    if (st == -1 && settings_.vsr_dll == vsr_tried_path_ && vsr_missing_) { Warn("Az RTX Super Resolution fájlja (nvngx_vsr.dll) hiányzik vagy nem indul. Nézd meg a DLL-ek oldalt."); return false; }
    vsr_missing_ = true; // (looked for again in 5 s if it does not load)
    vsr_tried_path_ = settings_.vsr_dll;
    vsr_ = ngx::Runtime();
    vsr_.Configure(L"nvngx_vsr.dll", ngx::kFeatureVideoSuperRes);
    auto load = [this](std::wstring path, uint64_t app) {
        const bool ok = vsr_.Init(device_, path, app);
        if (ok) Log("vsr: RTX Video Super Resolution ready (%ls)", vsr_.LoadedPath().c_str());
        else Log("vsr: RTX Video Super Resolution unavailable: %s", vsr_.Error().c_str());
        vsr_state_ = ok ? 1 : -1;
    };
    if (selftest_) { load(vsr_tried_path_, settings_.ngx_app_id); return vsr_state_ == 1; }
    vsr_state_ = 2;
    SafeDetach("vsr: load", [load, p = vsr_tried_path_, app = settings_.ngx_app_id] { load(p, app); }, [this] { vsr_state_ = -1; });
    return false;
}

// On a thread of its own, with its own command list on the engine's queue (NVIDIA's first one on a computer takes
// seconds, later ones some hundredths)
void Engine::MakeVsrModel(VsrModel& m) {
    std::lock_guard<std::mutex> ng(vsr_mx_);
    ID3D12CommandAllocator* a = nullptr;
    ID3D12GraphicsCommandList* l = nullptr;
    ID3D12Fence* f = nullptr;
    bool ok = SUCCEEDED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))) &&
              SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, nullptr, IID_PPV_ARGS(&l))) &&
              SUCCEEDED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)));
    if (ok) {
        const ULONGLONG t0 = GetTickCount64();
        m.p = vsr_.Allocate();
        ngx::Handle* h = nullptr;
        if (m.p.raw()) {
            m.p.SetU("CreationNodeMask", 1u); m.p.SetU("VisibilityNodeMask", 1u);
            m.p.SetU("Width", m.w); m.p.SetU("Height", m.h);
            m.p.SetU("OutWidth", m.ow); m.p.SetU("OutHeight", m.oh);
            m.p.SetU("VSR.QualityLevel", (unsigned)m.level);
            m.p.SetF("VSR.ModelStrength", 1.f);
            m.p.SetU("FreeMemOnReleaseFeature", 1u);
            m.r = vsr_.Create(l, m.p, &h);
        }
        ok = h && ngx::Ok(m.r);
        l->Close();
        ID3D12CommandList* lists[] = {l};
        queue_->ExecuteCommandLists(1, lists);
        queue_->Signal(f, 1);
        // (its first use waits for the GPU part of the creation)
        while (f->GetCompletedValue() < 1 && device_->GetDeviceRemovedReason() == S_OK) Sleep(1);
        if (ok) m.f = h;
        else if (m.p.raw()) { vsr_.Destroy(m.p); m.p = ngx::Params(); }
        Log("vsr: quality %d, %ux%u -> %ux%u: 0x%08X, %u ms", m.level, m.w, m.h, m.ow, m.oh, m.r, (unsigned)(GetTickCount64() - t0));
    }
    if (l) l->Release();
    if (a) a->Release();
    if (f) f->Release();
    m.state.store(ok ? 2 : -1, std::memory_order_release);
}

// The model for these sizes. Until it is there: one of another quality at the same sizes, or none.
std::shared_ptr<Engine::VsrModel> Engine::VsrFor(uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, int level) {
    std::shared_ptr<VsrModel> it, other;
    for (size_t i = 0; i < vsr_models_.size();) {
        const auto m = vsr_models_[i];
        const int st = m->state.load(std::memory_order_acquire);
        if (st == -1) {
            Warn("Az RTX Super Resolution nem indult el ekkora képpel (0x%08X). 5 másodpercenként újrapróbálom.", m->r);
            vsr_failed_ = true;
            vsr_models_.erase(vsr_models_.begin() + i);
            continue;
        }
        if (m->w == w && m->h == h && m->ow == ow && m->oh == oh) {
            if (m->level == level) it = m;
            else if (st == 2) other = m;
        }
        ++i;
    }
    if (it) it->used = vsr_tick_;
    if (it && it->state.load(std::memory_order_acquire) == 2) return it;
    if (!it && vsr_failed_) Warn("Az RTX Super Resolution nem indult el ekkora képpel. 5 másodpercenként újrapróbálom.");
    if (!it && !vsr_failed_) {
        it = std::make_shared<VsrModel>();
        it->w = w; it->h = h; it->ow = ow; it->oh = oh; it->level = level;
        it->used = vsr_tick_;
        it->since = GetTickCount64();
        vsr_models_.push_back(it);
        if (selftest_) { MakeVsrModel(*it); return it->state == 2 ? it : nullptr; }
        SafeDetach("vsr: model", [this, it] { MakeVsrModel(*it); }, [it] { it->state = -1; });
    }
    if (it && GetTickCount64() - it->since > 1000) Warn("Készül az RTX Super Resolution. Az első indítása eltart egy kicsit, utána azonnal megy.");
    if (other) other->used = vsr_tick_;
    return other;
}

// Models nobody used for some hundred frames (another size, another quality, switched off): their video memory goes back
void Engine::VsrTrim(bool all) {
    ++vsr_tick_;
    for (size_t i = 0; i < vsr_models_.size();) {
        const auto m = vsr_models_[i];
        const int st = m->state.load(std::memory_order_acquire);
        if (st == 1 || (!all && vsr_tick_ - m->used < 600)) { ++i; continue; }
        if (st == 2) {
            Retired r;
            r.vs_features.push_back(m->f);
            r.vs_params.push_back(m->p);
            r.value = RetireMark();
            retired_.push_back(std::move(r));
        }
        vsr_models_.erase(vsr_models_.begin() + i);
    }
}

// in -> src2: the game's picture, with the network's result in the NR rectangle. (in: readable, src2: written, then readable)
void Engine::RunVsr(ID3D12GraphicsCommandList* list, Eye& e, const Constants& c) {
    const D3D12_RESOURCE_STATES UA = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NPS = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_GPU_DESCRIPTOR_HANDLE g = heap_->GetGPUDescriptorHandleForHeapStart();
    auto gpu = [&](int i) { D3D12_GPU_DESCRIPTOR_HANDLE h = g; h.ptr += (UINT64)(e.desc_base + i) * desc_size_; return h; };
    auto run = [&](ID3D12PipelineState* pso, const Constants& o, int out, uint32_t w, uint32_t h) {
        list->SetDescriptorHeaps(1, &heap_);
        list->SetComputeRootSignature(root_);
        list->SetPipelineState(pso);
        list->SetComputeRoot32BitConstants(0, kRootConstants, &o, 0);
        list->SetComputeRootDescriptorTable(1, gpu(kVsSrc));
        list->SetComputeRootDescriptorTable(2, gpu(out));
        list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    };
    bool ok = false;
    int m_level = 0;
    if (VsrReady()) {
        const Eye::VsTile tx = Eye::Tiles(e.vw), ty = Eye::Tiles(e.vh);
        const uint32_t k = e.vk, u = Eye::kVsUnit;
        const auto m = VsrFor(tx.size, ty.size, tx.size * k / u, ty.size * k / u, std::clamp(settings_.vsr, 1, 4));
        std::unique_lock<std::mutex> ng(vsr_mx_, std::defer_lock);
        if (m && (selftest_ ? (ng.lock(), true) : ng.try_lock())) { // (busy: another model is being made)
            Constants o = c;
            o.sizes[2] = e.vw; o.sizes[3] = e.vh;
            o.params[0] = (float)k / (float)u;
            run(pso_vsr_in_, o, kVsIn, e.vw, e.vh);
            SrTransition(list, e.vs_in, UA, NPS);
            const ngx::Params& P = m->p;
            ngx::Result r = ngx::kSuccess;
            ok = true;
            for (uint32_t j = 0; j < ty.n && ok; ++j)
                for (uint32_t i = 0; i < tx.n && ok; ++i) {
                    const uint32_t x0 = i * tx.core, y0 = j * ty.core; // this piece's own part, and where its input begins
                    const uint32_t sx = std::min(x0 > 32 ? x0 - 32 : 0, e.vw - tx.size), sy = std::min(y0 > 32 ? y0 - 32 : 0, e.vh - ty.size);
                    ID3D12Resource* const to = e.vs_tile ? e.vs_tile : e.vs_out;
                    P.SetRes("Input1", e.vs_in);
                    P.SetRes("Output", to);
                    P.SetU("Rect.X", sx); P.SetU("Rect.Y", sy); P.SetU("Rect.W", tx.size); P.SetU("Rect.H", ty.size);
                    P.SetU("OutRect.X", 0u); P.SetU("OutRect.Y", 0u); P.SetU("OutRect.W", tx.size * k / u); P.SetU("OutRect.H", ty.size * k / u);
                    P.SetU("VSR.QualityLevel", (unsigned)m->level);
                    P.SetF("VSR.ModelStrength", 1.f);
                    r = vsr_.Evaluate(list, m->f, P);
                    ok = ngx::Ok(r);
                    if (!ok || !e.vs_tile) continue;
                    SrTransition(list, to, UA, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    SrTransition(list, e.vs_out, UA, D3D12_RESOURCE_STATE_COPY_DEST);
                    D3D12_TEXTURE_COPY_LOCATION d{e.vs_out, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, q{to, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                    const uint32_t x1 = std::min(e.vw, x0 + tx.core), y1 = std::min(e.vh, y0 + ty.core);
                    const D3D12_BOX box{(x0 - sx) * k / u, (y0 - sy) * k / u, 0, (x1 - sx) * k / u, (y1 - sy) * k / u, 1};
                    list->CopyTextureRegion(&d, x0 * k / u, y0 * k / u, 0, &q, &box);
                    SrTransition(list, to, D3D12_RESOURCE_STATE_COPY_SOURCE, UA);
                    SrTransition(list, e.vs_out, D3D12_RESOURCE_STATE_COPY_DEST, UA);
                }
            SrTransition(list, e.vs_in, NPS, UA);
            if (!ok) {
                Log("vsr: evaluation failed 0x%08X - a new model in 5 s", r);
                Warn("Az RTX Super Resolution hibát jelzett (0x%08X). 5 másodpercenként újrapróbálom.", r);
                vsr_failed_ = true;
                m->used = 0; m->level = -1; // (not used again, freed when the GPU is past it)
            } else {
                m_level = m->level;
                static int told = -1;
                const int now = m->level * 100000 + (int)e.vw;
                if (told != now) { told = now; Log("vsr: running, quality %d, %ux%u -> %ux%u, %u piece(s)", m->level, e.vw, e.vh, e.vw * k / u, e.vh * k / u, tx.n * ty.n); }
            }
        }
    }
    if (ok) { last_vsr_ = m_level; last_vsw_ = e.vw; last_vsh_ = e.vh; last_vsow_ = e.vw * e.vk / Eye::kVsUnit; last_vsoh_ = e.vh * e.vk / Eye::kVsUnit; }
    if (ok) SrTransition(list, e.vs_out, UA, NPS);
    Constants o = c;
    o.mode[1] = ok ? 1u : 0u;
    const float fx = std::max(16.f, settings_.fovea_guard * c.eye_sizes[0]), fy = std::max(16.f, settings_.fovea_guard * c.eye_sizes[1]);
    o.mask[0] = e.rect[0] > 0.5f ? fx : 0.f;                              // (no fade where the picture itself ends)
    o.mask[1] = e.rect[1] > 0.5f ? fy : 0.f;
    o.mask[2] = e.rect[0] + e.rect[2] < c.eye_sizes[0] - 0.5f ? fx : 0.f;
    o.mask[3] = e.rect[1] + e.rect[3] < c.eye_sizes[1] - 0.5f ? fy : 0.f;
    run(pso_vsr_out_, o, kVsPic, e.w, e.h);
    if (ok) SrTransition(list, e.vs_out, NPS, UA);
    SrTransition(list, e.src2, UA, NPS);
}

// Without DLSS 5: the part outside the fovea - DLAA on the whole eye at the outside's resolution (pcolor -> pnrout).
bool Engine::RunOuterSr(ID3D12GraphicsCommandList* list, Eye& e, bool reset) {
    const Settings& s = settings_;
    const uint32_t W = e.pw, H = e.ph;
    if (W < 64 || H < 64 || !e.pcolor || !e.pnrout || !e.pmotion || !e.pdepth) return false;
    if (!DlssSrReady() || (!e.osr && !SrSettled(e))) return false;
    if (e.osr && (e.osr_w != W || e.osr_h != H || e.osr_preset != s.dlss_sr_preset)) {
        Retired r;
        r.sr_features.push_back(e.osr);
        if (e.osr_p.raw()) r.sr_params.push_back(e.osr_p);
        r.value = RetireMark();
        retired_.push_back(std::move(r));
        e.osr = nullptr; e.osr_p = ngx::Params();
        if (e.osr_w) e.osr_failed = false;
    }
    if (e.osr_failed) return false;
    if (!e.osr) {
        e.osr_p = dlss_sr_.Allocate();
        const ngx::Params& P = e.osr_p;
        if (!P.raw()) { e.osr_failed = true; return false; }
        P.SetU("CreationNodeMask", 1u); P.SetU("VisibilityNodeMask", 1u);
        P.SetU("Width", W); P.SetU("Height", H); P.SetU("OutWidth", W); P.SetU("OutHeight", H);
        P.SetI("PerfQualityValue", 5); // DLAA
        P.SetI("RTXValue", 0);
        P.SetI("DLSS.Feature.Create.Flags", 1 << 1); // MVLowRes
        P.SetI("DLSS.Enable.Output.Subrects", 0);
        for (const char* k : kSrModes) P.SetU((std::string("DLSS.Hint.Render.Preset.") + k).c_str(), (unsigned)s.dlss_sr_preset);
        ngx_made_open_ = true;
        const ngx::Result cr = dlss_sr_.Create(list, P, &e.osr);
        Log("dlss-sr: DLAA feature outside the fovea %ux%u preset %d -> 0x%08X", W, H, s.dlss_sr_preset, cr);
        if (!ngx::Ok(cr) || !e.osr) {
            e.osr = nullptr;
            dlss_sr_.Destroy(e.osr_p); e.osr_p = ngx::Params();
            e.osr_failed = true;
            Warn("A külső részen a DLSS nem indult el ekkora képpel (0x%08X). 5 másodpercenként újrapróbálom.", cr);
            return false;
        }
        e.osr_w = W; e.osr_h = H; e.osr_preset = s.dlss_sr_preset; reset = true;
    }
    const ngx::Params& P = e.osr_p;
    P.SetRes("Color", e.pcolor); P.SetRes("Output", e.pnrout); P.SetRes("Depth", e.pdepth); P.SetRes("MotionVectors", e.pmotion);
    for (const char* k : {"TransparencyMask", "ExposureTexture", "DLSS.Input.Bias.Current.Color.Mask"}) P.SetRes(k, nullptr);
    P.SetF("Jitter.Offset.X", 0.0f); P.SetF("Jitter.Offset.Y", 0.0f);
    P.SetF("Sharpness", 0.0f);
    P.SetI("Reset", reset ? 1 : 0);
    P.SetF("MV.Scale.X", (float)W); P.SetF("MV.Scale.Y", (float)H);
    for (const char* k : {"DLSS.Input.Color.Subrect.Base.X", "DLSS.Input.Color.Subrect.Base.Y", "DLSS.Input.Depth.Subrect.Base.X",
                          "DLSS.Input.Depth.Subrect.Base.Y", "DLSS.Input.MV.Subrect.Base.X", "DLSS.Input.MV.Subrect.Base.Y",
                          "DLSS.Output.Subrect.Base.X", "DLSS.Output.Subrect.Base.Y"})
        P.SetU(k, 0u);
    P.SetU("DLSS.Render.Subrect.Dimensions.Width", W);
    P.SetU("DLSS.Render.Subrect.Dimensions.Height", H);
    P.SetF("DLSS.Pre.Exposure", 1.0f);
    P.SetF("DLSS.Exposure.Scale", 1.0f);
    const ngx::Result r = dlss_sr_.Evaluate(list, e.osr, P);
    if (!ngx::Ok(r)) {
        Log("dlss-sr: outside the fovea: evaluation failed 0x%08X - a new feature in 5 s", r);
        e.osr_failed = true;
        e.osr_w = 0; // (made anew then)
        return false;
    }
    D3D12_RESOURCE_BARRIER u{};
    u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    u.UAV.pResource = e.pnrout;
    list->ResourceBarrier(1, &u);
    return true;
}

bool Engine::DlssRrReady() {
    int st = dlss_rr_state_;
    if (st == 1) return true;
    if (st == 2) return false;
    if (st == -1 && settings_.dlss_rr_dll == dlss_rr_tried_path_ && dlss_rr_missing_) { Warn("A Ray Reconstruction fájlja (nvngx_dlssd.dll) hiányzik vagy nem indul. Nézd meg a DLL-ek oldalt."); return false; }
    dlss_rr_missing_ = true;
    dlss_rr_tried_path_ = settings_.dlss_rr_dll;
    dlss_rr_ = ngx::Runtime();
    dlss_rr_.Configure(L"nvngx_dlssd.dll", ngx::kFeatureRayReconstruction);
    auto load = [this](std::wstring path, uint64_t app) {
        const bool ok = dlss_rr_.Init(device_, path, app);
        if (ok) Log("dlss-rr: DLSS Ray Reconstruction ready (%ls)", dlss_rr_.LoadedPath().c_str());
        else Log("dlss-rr: DLSS Ray Reconstruction unavailable: %s", dlss_rr_.Error().c_str());
        dlss_rr_state_ = ok ? 1 : -1;
    };
    if (selftest_) { load(dlss_rr_tried_path_, settings_.ngx_app_id); return dlss_rr_state_ == 1; }
    dlss_rr_state_ = 2;
    SafeDetach("dlss-rr: load", [load, p = dlss_rr_tried_path_, app = settings_.ngx_app_id] { load(p, app); },
               [this] { dlss_rr_state_ = -1; });
    return false;
}

// DLSS Ray Reconstruction in Super Resolution's place: DLSS 5's result in linear light, guides made from the picture
// (its own colour without the grain as albedo, one flat surface facing the eye: normals, roughness 1, no specular).
bool Engine::RunDlssRr(ID3D12GraphicsCommandList* list, Eye& e, bool reset) {
    const Settings& s = settings_;
    const bool lo = e.lo();
    const uint32_t W = lo ? e.lw : e.ww, H = lo ? e.lh : e.wh;
    const uint32_t OW = lo ? (uint32_t)std::lround(e.nr_rect[2]) : W, OH = lo ? (uint32_t)std::lround(e.nr_rect[3]) : H;
    ID3D12Resource *motion = lo ? e.lo_motion : e.motion, *depth = lo ? e.lo_depth : e.depth;
    if (W != e.ncw() || H != e.nch()) { e.rr_reset = true; return false; } // (it has no dynamic resolution)
    if (W < 64 || H < 64 || !e.nrout || !motion || !depth || !pso_rr_in_ || !pso_rr_alb_ || !pso_rr_const_ || !pso_rr_out_) return false;
    if (!DlssRrReady() || (!e.rr && !SrSettled(e))) return false;
    const D3D12_RESOURCE_STATES NPS = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, UA = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const DXGI_FORMAT F16 = DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (!e.rr_color) {
        if (!lo && !e.sr_in) {
            const D3D12_RESOURCE_DESC od = e.nrout->GetDesc();
            e.sr_in = MakeTexture(device_, (uint32_t)od.Width, od.Height, od.Format, false, false, NPS);
        }
        for (ID3D12Resource** t : {&e.rr_color, &e.rr_alb, &e.rr_nrm, &e.rr_spec}) *t = MakeTexture(device_, W, H, F16, true, false, UA);
        if (!e.rr_color || !e.rr_alb || !e.rr_nrm || !e.rr_spec || (!lo && !e.sr_in)) {
            for (ID3D12Resource** t : {&e.rr_color, &e.rr_alb, &e.rr_nrm, &e.rr_spec}) if (*t) { (*t)->Release(); *t = nullptr; }
            e.rr_failed = true;
            Log("dlss-rr: no video memory for its inputs - tried again in 5 s");
            Warn("Nincs elég videómemória a Ray Reconstructionhöz. 5 másodpercenként újrapróbálom.");
            return false;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE base = heap_->GetCPUDescriptorHandleForHeapStart();
        auto at = [&](int i) { D3D12_CPU_DESCRIPTOR_HANDLE h = base; h.ptr += (SIZE_T)(e.desc_base + i) * desc_size_; return h; };
        auto uav = [&](ID3D12Resource* r, DXGI_FORMAT f, int slot) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
            d.Format = f; d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device_->CreateUnorderedAccessView(r, nullptr, &d, at(slot));
        };
        for (int i = 0; i < 3; ++i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = F16; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Texture2D.MipLevels = 1;
            device_->CreateShaderResourceView(i ? nullptr : lo ? e.lo_out : e.sr_in, &d, at(kRrSrc + i));
        }
        const struct { ID3D12Resource* r; int slot; } u[] = {{e.rr_color, kRrColor}, {e.rr_alb, kRrAlb}, {e.rr_nrm, kRrNrm}, {e.rr_spec, kRrSpec}};
        for (auto& x : u) { uav(x.r, F16, x.slot); uav(nullptr, DXGI_FORMAT_R16G16_FLOAT, x.slot + 1); uav(nullptr, DXGI_FORMAT_R32_FLOAT, x.slot + 2); }
        e.rr_const = false;
        e.rr_reset = true;
    }
    if (e.rr && (e.rr_w != W || e.rr_h != H || e.rr_ow != OW || e.rr_oh != OH || e.rr_preset != s.dlss_rr_preset)) {
        Retired r;
        r.rr_features.push_back(e.rr);
        if (e.rr_p.raw()) r.rr_params.push_back(e.rr_p);
        r.value = RetireMark();
        retired_.push_back(std::move(r));
        e.rr = nullptr; e.rr_p = ngx::Params();
    }
    const int q = PerfQualityOf((float)W / (float)std::max(1u, OW));
    if (!e.rr) {
        e.rr_p = dlss_rr_.Allocate();
        const ngx::Params& P = e.rr_p;
        if (!P.raw()) { e.rr_failed = true; return false; }
        P.SetU("CreationNodeMask", 1u); P.SetU("VisibilityNodeMask", 1u);
        P.SetU("Width", W); P.SetU("Height", H);
        P.SetU("OutWidth", OW); P.SetU("OutHeight", OH);
        P.SetI("PerfQualityValue", q);
        P.SetI("DLSS.Feature.Create.Flags", (1 << 0) | (1 << 1) | (1 << 6)); // linear (HDR) colour, motion at the input resolution, auto exposure
        P.SetI("DLSS.Enable.Output.Subrects", 0);
        P.SetI("DLSS.Denoise.Mode", 1);    // NVSDK_NGX_DLSS_Denoise_Mode_DLUnified
        P.SetU("DLSS.Roughness.Mode", 1u); // packed: normals.w
        P.SetU("DLSS.Use.HW.Depth", 0u);   // linear depth
        for (const char* k : kSrModes) P.SetU((std::string("RayReconstruction.Hint.Render.Preset.") + k).c_str(), (unsigned)s.dlss_rr_preset);
        ngx_made_open_ = true;
        const long long left = VramHeadroomMb();
        const ULONGLONG t0 = GetTickCount64();
        const ngx::Result cr = dlss_rr_.Create(list, P, &e.rr);
        Log("dlss-rr: %s feature %ux%u -> %ux%u preset %d -> 0x%08X (%llu ms, %lld MB of video memory were left)", PerfQualityName(q), W, H, OW, OH,
            s.dlss_rr_preset, cr, (unsigned long long)(GetTickCount64() - t0), left);
        if (!ngx::Ok(cr) || !e.rr) {
            e.rr = nullptr;
            dlss_rr_.Destroy(e.rr_p); e.rr_p = ngx::Params();
            e.rr_failed = true;
            Warn("A Ray Reconstruction nem indult el ekkora képpel (0x%08X). 5 másodpercenként újrapróbálom.", cr);
            return false;
        }
        e.rr_w = W; e.rr_h = H; e.rr_ow = OW; e.rr_oh = OH; e.rr_preset = s.dlss_rr_preset; e.rr_reset = true;
    }
    if (!lo) {
        SrTransition(list, e.nrout, UA, D3D12_RESOURCE_STATE_COPY_SOURCE);
        SrTransition(list, e.sr_in, NPS, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(e.sr_in, e.nrout);
        SrTransition(list, e.nrout, D3D12_RESOURCE_STATE_COPY_SOURCE, UA);
        SrTransition(list, e.sr_in, D3D12_RESOURCE_STATE_COPY_DEST, NPS);
    }
    // ---- its inputs
    const D3D12_GPU_DESCRIPTOR_HANDLE gbase = heap_->GetGPUDescriptorHandleForHeapStart();
    auto gpu = [&](int i) { D3D12_GPU_DESCRIPTOR_HANDLE h = gbase; h.ptr += (UINT64)(e.desc_base + i) * desc_size_; return h; };
    Constants c{};
    c.sizes[0] = OW; c.sizes[1] = OH; c.sizes[2] = W; c.sizes[3] = H;
    auto pass = [&](ID3D12PipelineState* pso, int uav_slot, uint32_t w, uint32_t h) {
        list->SetDescriptorHeaps(1, &heap_);
        list->SetComputeRootSignature(root_);
        list->SetPipelineState(pso);
        list->SetComputeRoot32BitConstants(0, kRootConstants, &c, 0);
        list->SetComputeRootDescriptorTable(1, gpu(kRrSrc));
        list->SetComputeRootDescriptorTable(2, gpu(uav_slot));
        list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    };
    pass(pso_rr_in_, kRrColor, W, H);
    pass(pso_rr_alb_, kRrAlb, W, H);
    if (!e.rr_const) {
        c.params[0] = 0.f; c.params[1] = 0.f; c.params[2] = 1.f; c.params[3] = 1.f; // facing the eye, roughness 1
        pass(pso_rr_const_, kRrNrm, W, H);
        c.params[2] = 0.f; // no specular
        pass(pso_rr_const_, kRrSpec, W, H);
        e.rr_const = true;
    }
    for (ID3D12Resource* t : {e.rr_color, e.rr_alb, e.rr_nrm, e.rr_spec}) SrTransition(list, t, UA, NPS);
    const ngx::Params& P = e.rr_p;
    P.SetRes("Color", e.rr_color);
    P.SetRes("Output", e.nrout);
    P.SetRes("Depth", depth);
    P.SetRes("MotionVectors", motion);
    P.SetRes("DLSS.Input.DiffuseAlbedo", e.rr_alb);
    P.SetRes("DLSS.Input.SpecularAlbedo", e.rr_spec);
    P.SetRes("GBuffer.Normals", e.rr_nrm);
    P.SetRes("GBuffer.Roughness", nullptr);
    P.SetRes("GBuffer.SpecularMvec", motion);
    for (const char* k : {"TransparencyMask", "ExposureTexture", "DLSS.Input.Bias.Current.Color.Mask"}) P.SetRes(k, nullptr);
    P.SetF("Jitter.Offset.X", 0.0f); P.SetF("Jitter.Offset.Y", 0.0f);
    P.SetF("Sharpness", 0.0f);
    P.SetI("Reset", (reset || e.rr_reset) ? 1 : 0);
    P.SetF("MV.Scale.X", (float)W); P.SetF("MV.Scale.Y", (float)H);
    for (const char* k : {"DLSS.Input.Color.Subrect.Base.X", "DLSS.Input.Color.Subrect.Base.Y", "DLSS.Input.Depth.Subrect.Base.X",
                          "DLSS.Input.Depth.Subrect.Base.Y", "DLSS.Input.MV.Subrect.Base.X", "DLSS.Input.MV.Subrect.Base.Y",
                          "DLSS.Output.Subrect.Base.X", "DLSS.Output.Subrect.Base.Y", "DLSS.Input.DiffuseAlbedo.Subrect.Base.X",
                          "DLSS.Input.DiffuseAlbedo.Subrect.Base.Y", "DLSS.Input.SpecularAlbedo.Subrect.Base.X", "DLSS.Input.SpecularAlbedo.Subrect.Base.Y",
                          "DLSS.Input.Normals.Subrect.Base.X", "DLSS.Input.Normals.Subrect.Base.Y"})
        P.SetU(k, 0u);
    P.SetU("DLSS.Render.Subrect.Dimensions.Width", W);
    P.SetU("DLSS.Render.Subrect.Dimensions.Height", H);
    P.SetF("DLSS.Pre.Exposure", 1.0f);
    P.SetF("DLSS.Exposure.Scale", 1.0f);
    const ngx::Result r = dlss_rr_.Evaluate(list, e.rr, P);
    for (ID3D12Resource* t : {e.rr_color, e.rr_alb, e.rr_nrm, e.rr_spec}) SrTransition(list, t, NPS, UA);
    if (!ngx::Ok(r)) {
        Log("dlss-rr: evaluation failed 0x%08X - a new feature in 5 s", r);
        e.rr_failed = true;
        e.rr_w = 0; // (made anew then)
        return false;
    }
    D3D12_RESOURCE_BARRIER u{};
    u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    u.UAV.pResource = e.nrout;
    list->ResourceBarrier(1, &u);
    pass(pso_rr_out_, 35, OW, OH); // back to display values, in place
    list->ResourceBarrier(1, &u);
    e.rr_reset = false;
    static int told = -1;
    const int now = q + (s.dlss_only ? 100 : 0);
    if (told != now) { told = now; Log("dlss-rr: %s running on %s (%ux%u -> %ux%u, preset %d)", PerfQualityName(q), s.dlss_only ? "the game's own picture, without DLSS 5" : "DLSS 5's output", W, H, OW, OH, s.dlss_rr_preset); }
    return true;
}
} // namespace nvr

#include "engine_atlas.inc"
