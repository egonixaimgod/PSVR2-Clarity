// Neural Rendering VR - GPL-3.0-or-later
// Both eyes in one DLSS 5 run (included at the end of engine.cpp). [nr] stereo_atlas.
//
// A VR frame runs DLSS 5 twice: once per eye. With this on, the two eyes' DLSS 5 inputs (the
// colour, motion and depth its first pass reads) are put side by side in one image, 32 pixels
// apart, and DLSS 5 runs once on that; its result is copied back to each eye, and every later
// step (more passes, the outer pass, the composite, post-processing) is per eye as before.
// One run instead of two saves DLSS 5's fixed cost per run (its setup, its smaller passes
// that keep part of the GPU idle) - at VR eye sizes NVIDIA's network may or may not be faster
// that way, which depends on the GPU, the driver and the size. So it is measured: for a few
// seconds each way, twice, both eyes' GPU time per frame; one run is kept only if it is at
// least 3 % faster, else two runs are (and the atlas' video memory freed). Measured again
// every 10 minutes and whenever the NR size changes.
//
// Only where both eyes come in one batch with nothing waited on between them: one image
// holding both eyes (side by side or a texture array) through Direct3D 11 or 12. The left
// eye's work is recorded in two lists (before / after its DLSS 5 run) that are held back
// until the right eye comes; the three lists then go to the GPU at once. Anything else that
// needs the GPU meanwhile sends the held-back eye on its own first (FlushPairLocked: DLSS 5
// runs for it alone, in the same atlas, so its history stays as it was).
namespace nvr {

namespace {
constexpr uint32_t kAtlasGutter = 32; // between the eyes: DLSS 5's filters don't reach across
constexpr ULONGLONG kTrialMs = 2500;   // per side, per round
constexpr ULONGLONG kRetrialMs = 600000;
} // namespace

bool Engine::PairListsMade(int slot) {
    for (int w = 0; w < 2; ++w) {
        if (pair_list_[slot][w]) continue;
        if (!pair_alloc_[slot][w] &&
            FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&pair_alloc_[slot][w]))))
            return false;
        if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, pair_alloc_[slot][w], nullptr,
                                              IID_PPV_ARGS(&pair_list_[slot][w])))) {
            pair_list_[slot][w] = nullptr;
            return false;
        }
        pair_list_[slot][w]->Close();
    }
    return true;
}

ID3D12GraphicsCommandList* Engine::PairList(int slot, int which) {
    if (!PairListsMade(slot)) return nullptr;
    // (the slot's ring wait is behind: its allocators are free)
    if (FAILED(pair_alloc_[slot][which]->Reset()) || FAILED(pair_list_[slot][which]->Reset(pair_alloc_[slot][which], nullptr))) return nullptr;
    return pair_list_[slot][which];
}

void Engine::PairListFailed(int slot, int which) {
    // a list whose Close failed is not reused (as the engine's own lists)
    if (pair_list_[slot][which]) {
        Retired r;
        r.objs.push_back(pair_list_[slot][which]);
        r.value = ring_counter_ + 2; // (after the pair that holds it)
        retired_.push_back(std::move(r));
        pair_list_[slot][which] = nullptr;
    }
}

void Engine::AtlasRelease() {
    if (!at_color_ && !at_feature_) return;
    if (park_.on) FlushPairLocked(); // (a held-back eye runs in it)
    Retired r;
    for (ID3D12Resource** t : {&at_color_, &at_motion_, &at_depth_, &at_out_})
        if (*t) { r.objs.push_back(*t); *t = nullptr; }
    if (at_feature_) r.features.push_back(at_feature_);
    if (at_params_.raw()) r.params.push_back(at_params_);
    at_feature_ = nullptr;
    at_params_ = ngx::Params();
    r.value = RetireMark();
    retired_.push_back(std::move(r));
    at_cw_ = at_ch_ = at_kw_ = at_kh_ = 0;
    at_preset_ = 0xFFFFFFFFu;
}

bool Engine::AtlasEnsure(ID3D12GraphicsCommandList* list, uint32_t cw, uint32_t ch) {
    const Settings& s = settings_;
    if (at_failed_) return false;
    const uint32_t aw = cw * 2 + kAtlasGutter;
    if (at_feature_ && at_kw_ == aw && at_kh_ == ch && at_preset_ == (uint32_t)s.preset && at_flags_ == s.ngx_create_flags && at_color_ &&
        at_cw_ == cw && at_ch_ == ch)
        return true;
    AtlasRelease();
    {   // video memory: about two eyes' worth (as EnsureFeature's estimate for a first pass)
        const long long have = VramHeadroomMb();
        const long long need = (long long)aw * ch * (24 + 26) / (1024 * 1024) + 120;
        if (have >= 0 && have < need) {
            NVR_LOG_ONCE("engine: both eyes in one DLSS 5 run need about %lld MB of video memory, %lld MB are left - two runs", need, have);
            return false;
        }
    }
    at_color_ = MakeTexture(device_, aw, ch, DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    at_motion_ = MakeTexture(device_, aw, ch, DXGI_FORMAT_R16G16_FLOAT, true, false, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    at_depth_ = MakeTexture(device_, aw, ch, DXGI_FORMAT_R32_FLOAT, true, false, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    at_out_ = MakeTexture(device_, aw, ch, DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!at_color_ || !at_motion_ || !at_depth_ || !at_out_ ||
        !CreateNr(list, aw, ch, at_params_, at_feature_, "both eyes")) {
        AtlasRelease();
        at_failed_ = true;
        snprintf(pair_message_, sizeof pair_message_, "Both eyes in one run: could not start here - two runs");
        Log("engine: both eyes in one DLSS 5 run: could not be set up (%ux%u) - one run per eye", aw, ch);
        return false;
    }
    at_cw_ = cw; at_ch_ = ch; at_kw_ = aw; at_kh_ = ch;
    at_preset_ = (uint32_t)s.preset; at_flags_ = s.ngx_create_flags;
    at_need_reset_ = true;
    Log("engine: DLSS-NR feature created %ux%u preset %d style %d (both eyes, %ux%u each)", aw, ch, s.preset, s.style, cw, ch);
    return true;
}

// r == nullptr: the left eye alone (the right half keeps the last frame's right eye)
bool Engine::AtlasRecord(ID3D12GraphicsCommandList* list, Eye& l, ID3D12Resource* l_out, Eye* r, ID3D12Resource* r_out, bool reset) {
    if (!r_out) r = nullptr;
    const bool have = at_feature_ && at_color_ && at_motion_ && at_depth_ && at_out_;
    const uint32_t W = l.ww, H = l.wh, x0 = W + kAtlasGutter, AW = 2 * W + kAtlasGutter;
    auto tr = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER br{};
        br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        br.Transition.pResource = res;
        br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        br.Transition.StateBefore = a;
        br.Transition.StateAfter = b;
        list->ResourceBarrier(1, &br);
    };
    auto copy = [&](ID3D12Resource* dst, uint32_t dx, ID3D12Resource* src, uint32_t sx, uint32_t w) {
        D3D12_TEXTURE_COPY_LOCATION d{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION sl{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_BOX box{sx, 0, 0, sx + w, H, 1};
        list->CopyTextureRegion(&d, dx, 0, 0, &sl, &box);
    };
    constexpr auto NPS = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, SRC = D3D12_RESOURCE_STATE_COPY_SOURCE,
                   DST = D3D12_RESOURCE_STATE_COPY_DEST, UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    // ---- in: the eyes' prepared colour / motion / depth (NON_PIXEL_SHADER_RESOURCE) side by side
    Eye* eyes[2] = {&l, r};
    ID3D12Resource* at[3] = {at_color_, at_motion_, at_depth_};
    if (!have) { // (gone meanwhile: the left eye's own colour, the right one is told)
        tr(l_out, UAV, DST);
        tr(l.color, NPS, SRC);
        copy(l_out, 0, l.color, 0, W);
        tr(l.color, SRC, NPS);
        tr(l_out, DST, UAV);
        return false;
    }
    for (Eye* e : eyes)
        if (e) for (ID3D12Resource* t : {e->color, e->motion, e->depth}) tr(t, NPS, SRC);
    for (ID3D12Resource* t : at) tr(t, NPS, DST);
    for (int k = 0; k < 3; ++k) {
        ID3D12Resource* ls = k == 0 ? l.color : k == 1 ? l.motion : l.depth;
        copy(at[k], 0, ls, 0, W);
        copy(at[k], W, ls, W - kAtlasGutter, kAtlasGutter); // the gap: the left eye's edge again (plain colour, still)
        if (r) copy(at[k], x0, k == 0 ? r->color : k == 1 ? r->motion : r->depth, 0, W);
    }
    for (ID3D12Resource* t : at) tr(t, DST, NPS);
    for (Eye* e : eyes)
        if (e) for (ID3D12Resource* t : {e->color, e->motion, e->depth}) tr(t, SRC, NPS);
    // ---- one run (motion vectors are in each eye's own UV: scaled by one eye's size)
    const ngx::Result res = EvalNr(list, at_feature_, at_params_, at_color_, at_out_, at_motion_, at_depth_, AW, H, (float)W, (float)H,
                                   reset || at_need_reset_, 0);
    const bool ok = ngx::Ok(res);
    if (ok) {
        at_need_reset_ = false;
    } else {
        SetError(NrState::EvalFailed, "DLSS-NR evaluation failed 0x%08X (both eyes)", res);
        at_failed_ = true; // (two runs from the next frame: the atlas is in this list, it is freed after it)
        snprintf(pair_message_, sizeof pair_message_, "Both eyes in one run: DLSS 5 refused it here - two runs");
    }
    // ---- out: each half back to its eye (where its first pass' result goes, UNORDERED_ACCESS);
    // failed: the left eye's own colour (the right one is told; the left one's later steps are recorded)
    D3D12_RESOURCE_BARRIER ub{};
    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    ub.UAV.pResource = at_out_;
    list->ResourceBarrier(1, &ub);
    tr(at_out_, UAV, SRC);
    tr(l_out, UAV, DST);
    if (ok) {
        copy(l_out, 0, at_out_, 0, W);
        if (r) { tr(r_out, UAV, DST); copy(r_out, 0, at_out_, x0, W); tr(r_out, DST, UAV); }
    } else {
        tr(l.color, NPS, SRC);
        copy(l_out, 0, l.color, 0, W);
        tr(l.color, SRC, NPS);
    }
    tr(l_out, DST, UAV);
    tr(at_out_, SRC, UAV);
    return ok;
}

void Engine::FlushPairLocked() {
    if (!park_.on) return;
    std::lock_guard<std::recursive_mutex> ng(ngx_mx_); // (DLSS 5 runs below; the frame may hold it already)
    const PairPark p = park_;
    park_ = PairPark{}; // (first: a rebuild below must not come back here)
    ID3D12GraphicsCommandList* fl = PairList(p.slot, 1);
    bool fl_ok = false;
    if (fl) {
        ID3D12DescriptorHeap* heaps[] = {heap_};
        fl->SetDescriptorHeaps(1, heaps);
        AtlasRecord(fl, *p.e, p.target, nullptr, nullptr, p.reset); // (alone: the right half keeps the last right eye)
        fl_ok = SUCCEEDED(fl->Close());
        if (!fl_ok) PairListFailed(p.slot, 1);
    }
    ID3D12CommandList* lists[3];
    UINT n = 0;
    if (p.front_ok) lists[n++] = p.front;
    if (fl_ok) lists[n++] = fl;
    if (p.back_ok) lists[n++] = p.back;
    if (n) queue_->ExecuteCommandLists(n, lists);
    if (p.e->fence) queue_->Signal(p.e->fence, p.done_value);
    ring_value_[p.slot] = ++ring_counter_;
    queue_->Signal(ring_fence_, ring_value_[p.slot]);
    ring_role_[p.slot] = 1;
    ring_trial_[p.slot] = 0; // (not a pair: not timed for the trial)
    ring_has_query_[p.slot] = p.front_ok && p.back_ok && fl_ok;
    static int told = 0;
    if (told < 3) { ++told; Log("engine: both eyes in one DLSS 5 run: the left eye went alone (other GPU work came between the eyes)"); }
}

void Engine::FlushPair() {
    std::lock_guard<std::mutex> l(mutex_);
    FlushPairLocked();
}

void Engine::PairSetPhase(int phase) {
    if (phase == pair_phase_) return;
    const bool was_one = PairActive();
    pair_phase_ = phase;
    pair_phase_at_ = GetTickCount64();
    if (PairActive() != was_one) {
        // the history that runs from here was not built by the frames before: both start anew
        at_need_reset_ = true;
        for (auto& e : eyes_) e->need_reset[0] = true;
    }
    if (phase == 3 || phase == 0) AtlasRelease();
}

void Engine::PairSample(int slot, float ms) {
    const int t = ring_trial_[slot];
    ring_trial_[slot] = 0;
    if (t != 1 && t != 2) return;
    if (pair_phase_ != t) return; // (from before a switch)
    // both eyes' time per frame: a pair's first slot spans both; an eye alone: twice its time
    pair_sum_[t - 1] += t == 2 ? ms : ms * 2;
    ++pair_n_[t - 1];
}

void Engine::PairTick(const Settings& s, uint32_t ww, uint32_t wh) {
    const ULONGLONG now = GetTickCount64();
    if (!s.nr_stereo_atlas || (selftest_ && !pair_test_)) {
        if (pair_phase_) {
            PairSetPhase(0);
            pair_message_[0] = 0;
        }
        return;
    }
    if (at_failed_) { PairSetPhase(3); return; }
    // tests: 1 = one run always, 2 = two runs always (no trial)
    static const int forced = [] {
        wchar_t b[8] = {};
        return GetEnvironmentVariableW(L"NVR_TEST_PAIR", b, 8) ? _wtoi(b) : 0;
    }();
    if (forced == 1 || forced == 2) {
        if (pair_phase_ != (forced == 1 ? 4 : 3)) {
            PairSetPhase(forced == 1 ? 4 : 3);
            snprintf(pair_message_, sizeof pair_message_, "Both eyes in one run: %s (test)", forced == 1 ? "on" : "off");
        }
        return;
    }
    if (ww != pair_w_ || wh != pair_h_) { // a new NR size: measured again
        pair_w_ = ww; pair_h_ = wh;
        if (pair_phase_ >= 3) pair_next_trial_ = now;
        else if (pair_phase_) { pair_round_ = 0; pair_sum_[0] = pair_sum_[1] = 0; pair_n_[0] = pair_n_[1] = 0; pair_phase_at_ = now; }
    }
    auto start = [&] {
        pair_round_ = 0;
        pair_sum_[0] = pair_sum_[1] = 0;
        pair_n_[0] = pair_n_[1] = 0;
        PairSetPhase(1);
        snprintf(pair_message_, sizeof pair_message_, "Both eyes in one run: measuring...");
    };
    if (pair_phase_ == 0) { start(); return; }
    if (pair_phase_ >= 3) {
        if (now >= pair_next_trial_) start();
        return;
    }
    if (now - pair_phase_at_ < kTrialMs) return;
    if (pair_phase_ == 1) { PairSetPhase(2); return; }
    if (++pair_round_ < 2) { PairSetPhase(1); return; }
    // decide
    pair_next_trial_ = now + kRetrialMs;
    if (pair_n_[0] < 20 || pair_n_[1] < 20) {
        // too few timed frames (pairs kept breaking up, or no timestamps): two runs, as without it
        PairSetPhase(3);
        snprintf(pair_message_, sizeof pair_message_, "Both eyes in one run: not enough frames to measure - two runs");
        Log("engine: both eyes in one DLSS 5 run: %d / %d frames timed - not enough, two runs (measured again in 10 min)", pair_n_[0], pair_n_[1]);
        return;
    }
    const double two = pair_sum_[0] / pair_n_[0], one = pair_sum_[1] / pair_n_[1];
    const bool keep = one < two * 0.97;
    PairSetPhase(keep ? 4 : 3);
    snprintf(pair_message_, sizeof pair_message_, "Both eyes in one run: %s (%.2f vs %.2f ms)", keep ? "kept, faster" : "slower here, two runs", one, two);
    Log("engine: both eyes in one DLSS 5 run: %.2f ms per frame, two runs %.2f ms (%d / %d frames, %ux%u per eye) - %s", one, two,
        pair_n_[1], pair_n_[0], ww, wh, keep ? "one run kept" : "two runs kept");
}

std::string Engine::PairSelfTest(int mode, int frames, bool* ok) {
    if (ok) *ok = false;
    LUID luid{};
    if (!DefaultAdapterLuid(luid)) return "No GPU adapter found";
    Engine* e = ForAdapter(luid);
    if (!e) return "The D3D12 engine could not start on this GPU (see logs)";
    return e->RunPairSelfTest(mode, frames, ok);
}

std::string Engine::RunPairSelfTest(int mode, int frames, bool* ok) {
    static std::vector<uint8_t> keep[2];
    Settings saved;
    {
        std::lock_guard<std::mutex> l(mutex_);
        saved = settings_;
        LoadSettings(settings_);
        settings_.enabled = true;
        settings_.nr_stereo_atlas = mode != 0;
        settings_.show_border = false;
        selftest_ = true;
        pair_test_ = true;
        eye_retry_after_ = 0;
        if (!ngx_.Ready() && ngx_loading_ != 1) { ngx_ = ngx::Runtime(); ngx_loading_ = 0; }
    }
    const uint64_t keys[2] = {0x5E1FA170ull, 0x5E1FA171ull};
    auto restore = [&]() {
        std::lock_guard<std::mutex> l(mutex_);
        FlushPairLocked();
        for (uint64_t k : keys)
            for (auto it = eyes_.begin(); it != eyes_.end(); ++it)
                if ((*it)->key == k) { ReleaseEyeResources(**it); if ((*it)->fence) (*it)->fence->Release(); eyes_.erase(it); break; }
        settings_ = saved;
        selftest_ = false;
        pair_test_ = false;
        test_active_ = 0.f;
    };
    EyeInput in[2];
    EyePlan plan[2];
    for (int k = 0; k < 2; ++k) {
        in[k].key = keys[k];
        in[k].eye = k;
        in[k].eye_w = 1024; in[k].eye_h = 896;
        in[k].format = PixelFormat::RGBA8;
        in[k].encoded = true;
        in[k].has_pose = true;
        in[k].fov = FovTan{-1, 1, 1, -1};
        if (!Plan(in[k], plan[k])) { std::string m = message_; restore(); return "FAILED: " + (m.empty() ? std::string("could not prepare the test") : m); }
    }
    Eye* eye[2] = {(Eye*)plan[0].engine_eye, (Eye*)plan[1].engine_eye};
    D3D12_RESOURCE_DESC td = eye[0]->in->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row_size = 0, total = 0;
    device_->GetCopyableFootprints(&td, 0, 1, 0, &fp, &rows, &row_size, &total);
    auto buffer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{type};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* r = nullptr;
        device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    ID3D12Resource* up = buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* down[2] = {buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST), buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST)};
    if (!up || !down[0] || !down[1]) {
        for (ID3D12Resource* r : {up, down[0], down[1]}) if (r) r->Release();
        restore();
        return "FAILED: buffer allocation";
    }
    const uint32_t w = plan[0].w, h = plan[0].h;
    void* map = nullptr;
    auto fill = [&](int k) { // (each eye its own picture: a mix-up of the halves shows)
        up->Map(0, nullptr, &map);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t* p = (uint8_t*)map + fp.Offset + (size_t)y * fp.Footprint.RowPitch + x * 4;
                const bool chk = ((x / (32 + 16 * k)) + (y / 32)) & 1;
                p[0] = (uint8_t)(40 + 150 * (k ? w - 1 - x : x) / w + (chk ? 20 : 0)); p[1] = (uint8_t)(60 + 120 * y / h);
                p[2] = (uint8_t)(90 + 60 * k + (chk ? 30 : 0)); p[3] = 255;
            }
        up->Unmap(0, nullptr);
    };
    auto trans = [](ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER br{};
        br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        br.Transition.pResource = r;
        br.Transition.StateBefore = a;
        br.Transition.StateAfter = b;
        l->ResourceBarrier(1, &br);
    };
    auto run = [&](auto&& record) {
        std::lock_guard<std::mutex> l(mutex_);
        FlushPairLocked();
        const int slot = ring_pos_;
        ring_pos_ = (ring_pos_ + 1) % kRing;
        if (ring_fence_->GetCompletedValue() < ring_value_[slot]) {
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
        ring_role_[slot] = ring_trial_[slot] = 0;
    };
    for (int k = 0; k < 2; ++k) {
        fill(k);
        run([&](ID3D12GraphicsCommandList* l) {
            trans(l, eye[k]->in, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dst{eye[k]->in, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            D3D12_TEXTURE_COPY_LOCATION from{up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            from.PlacedFootprint = fp;
            l->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
            trans(l, eye[k]->in, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        });
        WaitIdle(); // (the upload buffer is written again for the other eye)
    }
    const ULONGLONG t0 = GetTickCount64();
    int done = 0;
    // stress (tests): the NR size moves every 40 frames (automatic performance), back to 100 % for the last 20
    const bool stress = GetEnvironmentVariableW(L"NVR_TEST_PAIR_STRESS", nullptr, 0) > 0;
    for (int f = 0; f < frames; ++f) {
        if (stress) test_active_ = f >= frames - 20 ? 0.f : (f / 40) % 3 == 1 ? 0.7f : (f / 40) % 3 == 2 ? 0.55f : 0.f;
        bool okf = true;
        for (int k = 0; k < 2; ++k) okf &= Plan(in[k], plan[k]);
        // the bridges' batch: both planned (and copied in), then both submitted, then FlushPair
        in[0].pair = 1; in[1].pair = 2;
        // every 7th frame the right eye doesn't come (other GPU work between the eyes): the left one goes alone
        const bool alone = mode != 0 && f % 7 == 3;
        for (int k = 0; k < (alone ? 1 : 2) && okf; ++k) okf &= Submit(in[k], plan[k]);
        FlushPair();
        in[0].pair = in[1].pair = 0;
        done += okf;
        // a VR frame: the GPU work of this frame finished before the next (and its time read back)
        if (ring_fence_->GetCompletedValue() < ring_counter_) {
            WaitRing(ring_counter_, 2000);
        }
        Sleep(2);
    }
    const ULONGLONG ms = GetTickCount64() - t0;
    for (int k = 0; k < 2; ++k)
        run([&](ID3D12GraphicsCommandList* l) {
            trans(l, eye[k]->out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst{down[k], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            dst.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION from{eye[k]->out, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            l->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
            trans(l, eye[k]->out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        });
    WaitIdle();
    int maxd = mode ? 0 : -1;
    double changed = 0; // (how much the engine changed the picture: DLSS 5 ran)
    for (int k = 0; k < 2; ++k) {
        down[k]->Map(0, nullptr, &map);
        std::vector<uint8_t> img((size_t)w * h * 4);
        for (uint32_t y = 0; y < h; ++y) memcpy(&img[(size_t)y * w * 4], (uint8_t*)map + fp.Offset + (size_t)y * fp.Footprint.RowPitch, (size_t)w * 4);
        down[k]->Unmap(0, nullptr);
        if (mode == 0) keep[k] = img;
        else if (keep[k].size() == img.size())
            for (size_t i = 0; i < img.size(); ++i) maxd = std::max(maxd, std::abs((int)img[i] - (int)keep[k][i]));
        else maxd = 999;
        changed += img[(size_t)(h / 2 * w + w / 2) * 4];
    }
    for (ID3D12Resource* r : {up, down[0], down[1]}) r->Release();
    char b[400];
    snprintf(b, sizeof b, "frames %d/%d in %llu ms, DLSS 5 runs %u, gpu %.2f ms/frame, max diff %d, %s", done, frames, (unsigned long long)ms,
             nr_runs_, gpu_ms_, maxd, pair_message_[0] ? pair_message_ : "(no pair message)");
    (void)changed;
    const bool good = done == frames && state_ == NrState::Running;
    restore();
    if (ok) *ok = good;
    return b;
}

} // namespace nvr
