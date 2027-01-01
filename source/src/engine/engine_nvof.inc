// Neural Rendering VR - GPL-3.0-or-later
// NVIDIA hardware optical flow for frame generation (included at the end of engine_fg.cpp,
// which defines FgView). The optical flow engine of RTX 20 and newer GPUs is a block of its
// own beside the shader cores: it makes frame generation's motion between two frames while
// the shaders stay free for the game (as OFXR-Bridge and dlss5-bridge use it). The API comes
// with the NVIDIA driver (nvofapi64.dll); its headers are NVIDIA's MIT-licensed Optical Flow
// SDK headers (third_party/nvof).
//
// Never trusted blindly: its first pairs are made both ways and compared with the shader
// flow (sign and unit calibrated from that, off if they disagree), then checked again every
// 90th pair; and its time per pair is measured against the shader flow's - slower here, it
// is left off. Any failure: the shader flow, as before.
namespace nvr {

namespace {
NV_OF_D3D12_API_FUNCTION_LIST& Of(void* p) { return *(NV_OF_D3D12_API_FUNCTION_LIST*)p; }

ID3D12Resource* OfTexture(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT f) { // (lives in COMMON)
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = std::max(1u, w); d.Height = std::max(1u, h); d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = f; d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r))))
        return nullptr;
    return r;
}
ID3D12Resource* OfReadback(ID3D12Device* dev, uint64_t size) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1; d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&r))))
        return nullptr;
    return r;
}
bool WaitFence(ID3D12Fence* f, uint64_t v, DWORD ms) {
    if (f->GetCompletedValue() >= v) return true;
    HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!e) return false;
    f->SetEventOnCompletion(v, e);
    const bool ok = WaitForSingleObject(e, ms) == WAIT_OBJECT_0 || f->GetCompletedValue() >= v;
    CloseHandle(e);
    return ok;
}
} // namespace

bool Engine::NvofLoad() {
    if (nvof_state_) return nvof_state_ > 0;
    nvof_state_ = -1;
    wchar_t test[MAX_PATH] = {};
    // (tests: a stand-in with the same API - NVR_TEST_NVOF_DLL)
    if (GetEnvironmentVariableW(L"NVR_TEST_NVOF_DLL", test, MAX_PATH)) nvof_dll_ = LoadLibraryW(test);
    else nvof_dll_ = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!nvof_dll_) {
        snprintf(nvof_message_, sizeof nvof_message_, "NVIDIA optical flow: not on this PC - shader optical flow");
        Log("framegen: NVIDIA hardware optical flow: nvofapi64.dll not found (an NVIDIA RTX GPU and its driver) - shader optical flow");
        return false;
    }
    using CreateFn = NV_OF_STATUS(NVOFAPI*)(uint32_t, NV_OF_D3D12_API_FUNCTION_LIST*);
    auto create = (CreateFn)GetProcAddress(nvof_dll_, "NvOFAPICreateInstanceD3D12");
    auto* fl = new NV_OF_D3D12_API_FUNCTION_LIST{};
    const NV_OF_STATUS st = create ? create(NV_OF_API_VERSION, fl) : NV_OF_ERR_OF_NOT_AVAILABLE;
    if (st != NV_OF_SUCCESS || !fl->nvCreateOpticalFlowD3D12 || !fl->nvOFInit || !fl->nvOFExecuteD3D12 || !fl->nvOFRegisterResourceD3D12 ||
        !fl->nvOFUnregisterResourceD3D12 || !fl->nvOFDestroy || !fl->nvOFGetCaps || !fl->nvOFGetSurfaceFormatCountD3D12 ||
        !fl->nvOFGetSurfaceFormatD3D12) {
        delete fl;
        snprintf(nvof_message_, sizeof nvof_message_, "NVIDIA optical flow: the driver refused (%d) - shader optical flow", (int)st);
        Log("framegen: NVIDIA hardware optical flow: NvOFAPICreateInstanceD3D12 (API %d.%d) -> %d - shader optical flow", NV_OF_API_MAJOR_VERSION,
            NV_OF_API_MINOR_VERSION, (int)st);
        return false;
    }
    nvof_api_ = fl;
    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, (UINT)(kRing * 4), 0};
    if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&nvof_ready_))) ||
        FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&nvof_done_))) ||
        FAILED(device_->CreateQueryHeap(&qd, IID_PPV_ARGS(&fg_ts_))) || !(fg_ts_rb_ = OfReadback(device_, kRing * 32))) {
        Log("framegen: NVIDIA hardware optical flow: fences / timing not made - shader optical flow");
        return false;
    }
    for (int i = 0; i < kRing; ++i) {
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc2_[i]))) ||
            FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2_[i], nullptr, IID_PPV_ARGS(&list2_[i])))) {
            Log("framegen: NVIDIA hardware optical flow: command lists not made - shader optical flow");
            return false;
        }
        list2_[i]->Close();
    }
    nvof_state_ = 1;
    // (tests: trusted from the start - the hardware flow alone, to measure it)
    if (GetEnvironmentVariableW(L"NVR_TEST_NVOF_TRUST", nullptr, 0) > 0) nvof_trust_ = 1;
    snprintf(nvof_message_, sizeof nvof_message_, "NVIDIA optical flow: checking it against the shader flow");
    Log("framegen: NVIDIA hardware optical flow engine found (API %d.%d) - checked against the shader flow first", NV_OF_API_MAJOR_VERSION,
        NV_OF_API_MINOR_VERSION);
    return true;
}

bool Engine::NvofWanted(FgView& v) const {
    // (4.6.0, as OFXR-Bridge: NVIDIA Optical Flow is a backend you choose, used as it is - not checked
    // against the shader flow first; the composition's own per-pixel check takes what it explains badly)
    return settings_.fg_method == 1 && nvof_state_ >= 0 && v.levels > 0 && !(v.hw && v.hw->failed) && fg_ofluma_ && fg_ofout_;
}

Engine::HwFlowView* Engine::NvofEnsure(FgView& v, int quality) {
    if (!NvofLoad()) return nullptr;
    if (v.hw && v.hw->failed) return nullptr;
    // OFXR's calculation scale: 100 / 75 / 50 % of the eye (even sizes); quality = its preset 0..2
    const int pct = settings_.fg_nv_scale;
    const uint32_t want_w = std::max(64u, (v.w * (uint32_t)pct / 100u + 1u) & ~1u), want_h = std::max(64u, (v.h * (uint32_t)pct / 100u + 1u) & ~1u);
    if (v.hw && v.hw->w == want_w && v.hw->h == want_h && v.hw->quality == quality) return v.hw;
    if (v.hw) NvofRelease(v);
    auto* hv = new HwFlowView;
    v.hw = hv;
    hv->w = want_w; hv->h = want_h; hv->quality = quality;
    auto& A = Of(nvof_api_);
    auto fail = [&](const char* what, int code) -> HwFlowView* {
        hv->failed = true;
        snprintf(nvof_message_, sizeof nvof_message_, "NVIDIA optical flow: %s (%d) - shader optical flow", what, code);
        Log("framegen: NVIDIA hardware optical flow for %ux%u: %s (%d) - shader optical flow for this view", hv->w, hv->h, what, code);
        return nullptr;
    };
    NV_OF_STATUS st = A.nvCreateOpticalFlowD3D12(device_, &hv->of);
    if (st != NV_OF_SUCCESS || !hv->of) return fail("no context", (int)st);
    auto has_format = [&](NV_OF_BUFFER_USAGE u, DXGI_FORMAT f) {
        uint32_t n = 0;
        if (A.nvOFGetSurfaceFormatCountD3D12(hv->of, u, NV_OF_MODE_OPTICALFLOW, &n) != NV_OF_SUCCESS || !n || n > 64) return false;
        DXGI_FORMAT fs[64] = {};
        if (A.nvOFGetSurfaceFormatD3D12(hv->of, u, NV_OF_MODE_OPTICALFLOW, fs) != NV_OF_SUCCESS) return false;
        for (uint32_t i = 0; i < n; ++i) if (fs[i] == f) return true;
        return false;
    };
    if (!has_format(NV_OF_BUFFER_USAGE_INPUT, DXGI_FORMAT_R8_UNORM)) return fail("8-bit input not offered", 0);
    if (!has_format(NV_OF_BUFFER_USAGE_OUTPUT, DXGI_FORMAT_R16G16_SINT)) return fail("vector output not offered", 0);
    auto caps = [&](NV_OF_CAPS c, uint32_t* out, uint32_t& n) {
        n = 0;
        if (A.nvOFGetCaps(hv->of, c, nullptr, &n) != NV_OF_SUCCESS || !n || n > 8) return false;
        return A.nvOFGetCaps(hv->of, c, out, &n) == NV_OF_SUCCESS;
    };
    uint32_t grids[8] = {}, ng = 0, lim[8] = {}, nl = 0;
    if (!caps(NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES, grids, ng)) return fail("no grid sizes", 0);
    if (caps(NV_OF_CAPS_WIDTH_MIN, lim, nl) && hv->w < lim[0]) return fail("image too small", (int)lim[0]);
    if (caps(NV_OF_CAPS_HEIGHT_MIN, lim, nl) && hv->h < lim[0]) return fail("image too small", (int)lim[0]);
    if (caps(NV_OF_CAPS_WIDTH_MAX, lim, nl) && hv->w > lim[0]) return fail("image too large", (int)lim[0]);
    if (caps(NV_OF_CAPS_HEIGHT_MAX, lim, nl) && hv->h > lim[0]) return fail("image too large", (int)lim[0]);
    // the finest grid offered up to 4 (2 on Ampere and newer: one vector per 2x2 pixels - the flow
    // pyramid's final level is half the input, so 2 matches it exactly; Turing offers 4)
    hv->grid = 0;
    for (uint32_t i = 0; i < ng; ++i) if (grids[i] >= 2 && grids[i] <= 4 && (!hv->grid || grids[i] < hv->grid)) hv->grid = grids[i];
    if (!hv->grid) hv->grid = grids[0];
    hv->ow = (hv->w + hv->grid - 1) / hv->grid; hv->oh = (hv->h + hv->grid - 1) / hv->grid;
    auto init = [&](NV_OF_PRED_DIRECTION dir) {
        NV_OF_INIT_PARAMS ip{};
        ip.width = hv->w; ip.height = hv->h;
        ip.outGridSize = (NV_OF_OUTPUT_VECTOR_GRID_SIZE)hv->grid;
        ip.hintGridSize = NV_OF_HINT_VECTOR_GRID_SIZE_UNDEFINED;
        ip.mode = NV_OF_MODE_OPTICALFLOW;
        // OFXR's presets: Fast, Medium, Slow
        ip.perfLevel = quality >= 2 ? NV_OF_PERF_LEVEL_SLOW : quality == 1 ? NV_OF_PERF_LEVEL_MEDIUM : NV_OF_PERF_LEVEL_FAST;
        ip.enableExternalHints = NV_OF_FALSE;
        ip.enableOutputCost = NV_OF_FALSE;
        ip.disparityRange = NV_OF_STEREO_DISPARITY_RANGE_UNDEFINED;
        ip.enableRoi = NV_OF_FALSE;
        ip.predDirection = dir;
        ip.enableGlobalFlow = NV_OF_FALSE;
        ip.inputBufferFormat = NV_OF_BUFFER_FORMAT_GRAYSCALE8;
        return A.nvOFInit(hv->of, &ip);
    };
    st = init(NV_OF_PRED_DIRECTION_BOTH);
    hv->both = st == NV_OF_SUCCESS;
    if (!hv->both) {
        // (Turing: one direction per run - a new context, then forward only, run twice)
        A.nvOFDestroy(hv->of);
        hv->of = nullptr;
        st = A.nvCreateOpticalFlowD3D12(device_, &hv->of);
        if (st != NV_OF_SUCCESS || !hv->of) return fail("no context", (int)st);
        st = init(NV_OF_PRED_DIRECTION_FORWARD);
        if (st != NV_OF_SUCCESS) return fail("init refused", (int)st);
    }
    hv->in[0] = OfTexture(device_, hv->w, hv->h, DXGI_FORMAT_R8_UNORM);
    hv->in[1] = OfTexture(device_, hv->w, hv->h, DXGI_FORMAT_R8_UNORM);
    hv->fwd = OfTexture(device_, hv->ow, hv->oh, DXGI_FORMAT_R16G16_SINT);
    hv->bwd = OfTexture(device_, hv->ow, hv->oh, DXGI_FORMAT_R16G16_SINT);
    hv->vflow = FgTexture(device_, v.lw[v.final_level], v.lh[v.final_level], DXGI_FORMAT_R16G16B16A16_FLOAT);
    hv->check = FgTexture(device_, 2, 1, DXGI_FORMAT_R32G32B32A32_FLOAT);
    hv->check_rb = OfReadback(device_, 256);
    if (!hv->in[0] || !hv->in[1] || !hv->fwd || !hv->bwd || !hv->vflow || !hv->check || !hv->check_rb) return fail("no video memory", 0);
    auto reg = [&](ID3D12Resource* r, NvOFGPUBufferHandle* h) {
        NV_OF_REGISTER_RESOURCE_PARAMS_D3D12 rp{};
        rp.resource = r;
        rp.inputFencePoint.fence = nvof_ready_;
        rp.inputFencePoint.value = nvof_ready_v_;
        rp.hOFGpuBuffer = h;
        rp.outputFencePoint.fence = nvof_done_;
        rp.outputFencePoint.value = nvof_done_v_ + 1;
        const NV_OF_STATUS rs = A.nvOFRegisterResourceD3D12(hv->of, &rp);
        if (rs != NV_OF_SUCCESS || !*h) return (int)rs ? (int)rs : -1;
        ++nvof_done_v_;
        // (registration runs on the GPU: finished before the first use - start-up only)
        return WaitFence(nvof_done_, nvof_done_v_, 2000) ? 0 : -2;
    };
    for (int i = 0; i < 2; ++i) if (int r = reg(hv->in[i], &hv->hin[i])) return fail("input not registered", r);
    if (int r = reg(hv->fwd, &hv->hfwd)) return fail("output not registered", r);
    if (int r = reg(hv->bwd, &hv->hbwd)) return fail("output not registered", r);
    Log("framegen: NVIDIA hardware optical flow for view %u: %ux%u, one vector per %ux%u pixels, %s, effort %s", v.view, hv->w, hv->h, hv->grid,
        hv->grid, hv->both ? "both directions in one run" : "one direction per run", quality >= 2 ? "slow" : quality == 1 ? "medium" : "fast");
    return hv;
}

bool Engine::NvofExecute(HwFlowView* hv) {
    auto& A = Of(nvof_api_);
    NV_OF_FENCE_POINT wait{nvof_ready_, nvof_ready_v_};
    auto run = [&](NvOFGPUBufferHandle input, NvOFGPUBufferHandle ref, NvOFGPUBufferHandle out, NvOFGPUBufferHandle bwd_out) {
        NV_OF_EXECUTE_INPUT_PARAMS_D3D12 ip{};
        ip.inputFrame = input;
        ip.referenceFrame = ref;
        ip.disableTemporalHints = NV_OF_TRUE; // (pairs are independent: A and B are re-taken every pair)
        ip.numFencePoints = 1;
        ip.fencePoint = &wait;
        NV_OF_FENCE_POINT done{nvof_done_, nvof_done_v_ + 1};
        NV_OF_EXECUTE_OUTPUT_PARAMS_D3D12 op{};
        op.outputBuffer = out;
        op.bwdOutputBuffer = bwd_out;
        op.fencePoint = &done;
        const NV_OF_STATUS st = A.nvOFExecuteD3D12(hv->of, &ip, &op);
        if (st != NV_OF_SUCCESS) {
            hv->failed = true;
            snprintf(nvof_message_, sizeof nvof_message_, "NVIDIA optical flow: a run failed (%d) - shader optical flow", (int)st);
            Log("framegen: NVIDIA hardware optical flow: a run failed (%d) - shader optical flow for this view", (int)st);
            return false;
        }
        ++nvof_done_v_;
        return true;
    };
    // input A, reference B': for each place of A, where it is in B' (A -> B'); and back
    bool ok = hv->both ? run(hv->hin[0], hv->hin[1], hv->hfwd, hv->hbwd)
                       : run(hv->hin[0], hv->hin[1], hv->hfwd, nullptr) && run(hv->hin[1], hv->hin[0], hv->hbwd, nullptr);
    if (nvof_done_v_) queue_->Wait(nvof_done_, nvof_done_v_); // (what follows on the queue reads the flows)
    return ok;
}

void Engine::NvofRelease(FgView& v) {
    // (4.6.1) not destroyed here: the flow engine may still have a run queued that waits for the frame being
    // recorded right now (a calculation-scale change mid-frame). Destroying it then - after a 1 s wait that could
    // not end - crashed NVIDIA's driver in the engine host (your Cyberpunk log: nvwgf2umx.dll, DLSS 5 and frame
    // generation off for the game). It is destroyed once both our queue and the flow engine are past it.
    HwFlowView* hv = v.hw;
    if (!hv) return;
    v.hw = nullptr;
    nvof_zombies_.push_back(NvofZombie{hv, RetireMark(), nvof_done_v_});
}
void Engine::NvofCollect(bool all) {
    const uint64_t ring = ring_fence_ ? ring_fence_->GetCompletedValue() : UINT64_MAX;
    const uint64_t done = nvof_done_ ? nvof_done_->GetCompletedValue() : UINT64_MAX;
    for (auto it = nvof_zombies_.begin(); it != nvof_zombies_.end();) {
        if (!all && (ring < it->mark || done < it->done)) { ++it; continue; }
        if (all && nvof_done_) WaitFence(nvof_done_, it->done, 2000);
        NvofDestroy(static_cast<HwFlowView*>(it->hv));
        it = nvof_zombies_.erase(it);
    }
}
void Engine::NvofDestroy(HwFlowView* hv) {
    if (nvof_api_ && hv->of) {
        auto& A = Of(nvof_api_);
        for (NvOFGPUBufferHandle h : {hv->hin[0], hv->hin[1], hv->hfwd, hv->hbwd})
            if (h) { NV_OF_UNREGISTER_RESOURCE_PARAMS_D3D12 up{h}; A.nvOFUnregisterResourceD3D12(&up); }
        A.nvOFDestroy(hv->of);
    }
    Retired r;
    for (ID3D12Resource* x : {hv->in[0], hv->in[1], hv->fwd, hv->bwd, hv->vflow, hv->check, hv->check_rb})
        if (x) r.objs.push_back(x);
    if (!r.objs.empty()) { r.value = RetireMark(); retired_.push_back(std::move(r)); }
    delete hv;
}

// A finished check: how well each flow explains the pair (FgOfCheck) - the luma difference along
// the shader flow, along the hardware flow as it is, the other way round, twice and half as long,
// and with no motion. The hardware flow passes when it explains the pair about as well as the
// shader flow (within 20 %); a sign or a unit off by two is found from the same numbers and
// calibrated; nonsense explains it worse than no motion and fails.
void Engine::NvofReadCheck(FgView& v) {
    HwFlowView* hv = v.hw;
    if (!hv || !hv->check_pending || ring_fence_->GetCompletedValue() < hv->check_ring) return;
    hv->check_pending = false;
    float d[8] = {};
    D3D12_RANGE rr{0, 32};
    void* p = nullptr;
    if (FAILED(hv->check_rb->Map(0, &rr, &p)) || !p) return;
    memcpy(d, p, 32);
    D3D12_RANGE none{0, 0};
    hv->check_rb->Unmap(0, &none);
    const float n = d[6];
    if (n < 60) {
        // (too little texture to tell - a dark or flat scene; trusted after enough of them, checked again later)
        if (nvof_trust_ == 0 && nvof_pairs_ > 240) {
            nvof_trust_ = 1;
            snprintf(nvof_message_, sizeof nvof_message_, "NVIDIA optical flow: on (checked again as the scene changes)");
            Log("framegen: NVIDIA hardware optical flow: too little texture to check yet - on, checked again every 90th pair");
        }
        return;
    }
    const float sh = d[0] / n, still = d[5] / n;
    static const float kScale[4] = {1.f, -1.f, 2.f, 0.5f};
    int best = 0;
    for (int m = 1; m < 4; ++m) if (d[1 + m] < d[1 + best] * 0.8f) best = m; // (another scale only when clearly better)
    for (int m = 1; m < 4; ++m) if (d[1 + m] < d[1 + best] && best != 0) best = m;
    const float hw = d[1 + best] / n;
    const bool good = hw <= sh * 1.2f + 0.002f && (hw < still * 0.98f || still - sh < 0.004f);
    Log("framegen: NVIDIA optical flow check: luma error along the hardware flow %.4f (x%.1f), the shader flow %.4f, no motion %.4f (%d places)%s",
        hw, kScale[best], sh, still, (int)n, good ? (best == 0 ? " - as good" : " - calibrated") : " - worse");
    // a direction / scale other than the documented one: only after it won twice in a row (one odd
    // pair - a cut, a flash - must not turn the flow round)
    static int pending_best = 0, pending_n = 0;
    if (good && best != 0) {
        if (pending_best == best) ++pending_n;
        else { pending_best = best; pending_n = 1; }
        if (pending_n < 2) return; // (not counted either way yet)
    }
    pending_best = pending_n = 0;
    if (good) {
        nvof_scale_ *= kScale[best];
        ++nvof_checks_ok_;
        nvof_checks_bad_ = 0;
        if (nvof_trust_ == 0 && nvof_checks_ok_ >= 3) {
            nvof_trust_ = 1;
            snprintf(nvof_message_, sizeof nvof_message_, "NVIDIA optical flow: on (as good as the shader flow)");
            Log("framegen: NVIDIA hardware optical flow explains the frames as well as the shader flow (calibration %.1f) - on", nvof_scale_);
        }
    } else if (++nvof_checks_bad_ >= 3) {
        nvof_trust_ = -1;
        snprintf(nvof_message_, sizeof nvof_message_, "NVIDIA optical flow: worse than the shader flow here - off");
        Log("framegen: NVIDIA hardware optical flow explained the frames worse than the shader flow 3 times - shader optical flow from now on");
    }
}

// The flow's GPU time per pair (timestamps of the last use of this ring slot): the hardware
// flow (inputs, its run, the wait for it, the conversion) against the shader flow.
void Engine::FgReadTimes(int slot) {
    const uint8_t kind = fg_ts_kind_[slot];
    fg_ts_kind_[slot] = 0;
    if (!kind || !fg_ts_rb_ || ts_freq_ <= 0) return;
    D3D12_RANGE rr{(SIZE_T)slot * 32, (SIZE_T)slot * 32 + 24};
    void* p = nullptr;
    if (FAILED(fg_ts_rb_->Map(0, &rr, &p)) || !p) return;
    uint64_t t[3];
    memcpy(t, (char*)p + slot * 32, 24);
    D3D12_RANGE none{0, 0};
    fg_ts_rb_->Unmap(0, &none);
    auto ms = [&](uint64_t a, uint64_t b) { return b > a ? (float)((b - a) * 1000.0 / ts_freq_) : -1.f; };
    auto add = [](float& ema, int& n, float v) { if (v < 0 || v > 100) return; ema = n ? ema * 0.9f + v * 0.1f : v; ++n; };
    if (kind & 2) add(flow_ms_hw_, flow_n_hw_, ms(t[0], t[1]));
    if (kind == 1) add(flow_ms_sh_, flow_n_sh_, ms(t[0], t[2]));
    if (kind == 3) add(flow_ms_sh_, flow_n_sh_, ms(t[1], t[2]));
    // slower here (its wait on the queue longer than the shaders' work, with a margin: it leaves
    // the shader cores free for the game): left off
    if (nvof_trust_ == 1 && flow_n_hw_ >= 30 && flow_n_sh_ >= 3 && flow_ms_hw_ > flow_ms_sh_ * 1.5f + 0.3f) {
        nvof_trust_ = -2;
        snprintf(nvof_message_, sizeof nvof_message_, "NVIDIA optical flow: slower here (%.2f ms vs %.2f ms) - off", flow_ms_hw_, flow_ms_sh_);
        Log("framegen: NVIDIA hardware optical flow takes %.2f ms per pair, the shader flow %.2f ms - shader optical flow from now on", flow_ms_hw_,
            flow_ms_sh_);
    } else if (nvof_trust_ == 1 && flow_n_hw_ == 30) {
        snprintf(nvof_message_, sizeof nvof_message_, "NVIDIA optical flow: on (%.2f ms per pair, shaders %.2f ms)", flow_ms_hw_, flow_ms_sh_);
        Log("framegen: NVIDIA hardware optical flow: %.2f ms per pair (the shader flow: %.2f ms) - on", flow_ms_hw_, flow_ms_sh_);
    }
}

} // namespace nvr
