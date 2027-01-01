// Neural Rendering VR - GPL-3.0-or-later
#include "bridge.hpp"
#include "../common/log.hpp"
#include <d3d11_4.h>
#include <dxgi.h>
#include <map>
#include <mutex>
#include <algorithm>

namespace nvr {

static EngineApi* g_last_engine = nullptr;
static const char* g_last_api = "";
EngineApi* LastEngine() { return g_last_engine; }
const char* LastGfxApi() { return g_last_api; }
void SetLastEngine(EngineApi* e, const char* api) { g_last_engine = e; g_last_api = api; }

namespace {

struct Opened {
    uint64_t generation = 0;
    uint64_t failed_generation = 0; // opening this generation failed: do not retry every frame
    ULONGLONG last_used = 0;
    uint64_t last_done = 0; // the engine is done with `in` at this value of the fence (0: not in use)
    ID3D11Texture2D* in = nullptr;
    ID3D11Texture2D* out = nullptr;
    ID3D11Fence* fence = nullptr;
    HANDLE fence_handle = nullptr;
};

struct DeviceCtx {
    ID3D11Device5* dev5 = nullptr;
    ID3D11DeviceContext4* ctx4 = nullptr;
    ID3D11Multithread* mt = nullptr; // apps that enabled D3D11 multithread protection
    EngineApi* engine = nullptr;
    bool failed = false;
    std::map<void*, Opened> eyes; // engine eye -> opened objects
    ULONGLONG next_prune = 0;
    // Which side creates the shared textures: D3D11 (default; works on every
    // driver) or D3D12. Switched when opening fails, each side tried at most twice.
    bool route_d3d11 = true;
    int route_failures[2] = {};
    ULONGLONG retry_at = 0; // both failed: tried from the start again then (a device lost for a moment, video memory full)
    ULONGLONG retry_wait = 2000;
};

std::mutex g_mutex;
std::map<ID3D11Device*, DeviceCtx> g_devices;

LUID AdapterLuid(ID3D11Device* dev) {
    LUID luid{};
    IDXGIDevice* dxgi = nullptr;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dxgi)))) {
        IDXGIAdapter* a = nullptr;
        if (SUCCEEDED(dxgi->GetAdapter(&a))) {
            DXGI_ADAPTER_DESC d{};
            a->GetDesc(&d);
            luid = d.AdapterLuid;
            a->Release();
        }
        dxgi->Release();
    }
    return luid;
}

// VR host processes that serve a game's frames from several threads
bool MultiThreadedHost() {
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    const wchar_t* n = wcsrchr(p, L'\\');
    n = n ? n + 1 : p;
    return _wcsicmp(n, L"xrbridge_host.exe") == 0 || _wcsicmp(n, L"xrbridge_host64.exe") == 0;
}

DeviceCtx* GetCtx(ID3D11Device* dev) {
    auto it = g_devices.find(dev);
    if (it != g_devices.end()) return it->second.failed ? nullptr : &it->second;
    DeviceCtx& c = g_devices[dev];
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&c.dev5)))) {
        Log("d3d11: ID3D11Device5 unavailable (Windows 10 1703+ required)");
        c.failed = true;
        return nullptr;
    }
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (!ctx || FAILED(ctx->QueryInterface(IID_PPV_ARGS(&c.ctx4)))) {
        if (ctx) ctx->Release();
        Log("d3d11: ID3D11DeviceContext4 unavailable");
        c.failed = true;
        return nullptr;
    }
    ctx->Release();
    if (FAILED(c.ctx4->QueryInterface(IID_PPV_ARGS(&c.mt)))) c.mt = nullptr;
    // A process that drives one D3D11 device from several threads without
    // D3D11's own lock (XRBridge32's host serves each game thread on its own
    // thread, with a lock of its own that our work cannot take): the immediate
    // context must not be used by two threads at once, or eye images come out
    // half-copied - flicker. D3D11's lock makes every call safe for everyone.
    if (c.mt && !c.mt->GetMultithreadProtected() && MultiThreadedHost()) {
        c.mt->SetMultithreadProtected(TRUE);
        Log("d3d11: this process uses the device from several threads - D3D11 multithread protection turned on");
    }
    c.engine = AcquireEngine(AdapterLuid(dev));
    if (!c.engine) { c.failed = true; Log("d3d11: engine unavailable"); return nullptr; }
    Log("d3d11: bridge ready for device %p", (void*)dev);
    return &c;
}

void ReleaseOpened(Opened& o) {
    if (o.in) o.in->Release();
    if (o.out) o.out->Release();
    o.in = o.out = nullptr;
}

} // namespace

namespace {
// One eye on its way: copied in and signalled, waiting for its Submit and copy back
struct Pending {
    Opened* o = nullptr;
    EyePlan plan;
    UINT sub = 0;
    Viewport v{};
};

// Plan the eye, open the engine's textures, copy the eye in and signal the
// engine (not flushed yet). g_mutex and the device's lock are held by the caller.
bool Prepare(DeviceCtx* c, ID3D11Texture2D* tex, uint32_t slice, const Viewport& vp, EyeInput& in, Pending& out) {
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    if (td.SampleDesc.Count > 1) { NVR_LOG_ONCE("d3d11: MSAA eye textures are not processed"); return false; }
    if (in.format == PixelFormat::Unknown) {
        bool srgb = false;
        in.format = FromDxgi(td.Format, &srgb);
        if (srgb) in.encoded = true;
    }
    Viewport v = vp;
    if (v.w == 0 || v.h == 0) { v.x = v.y = 0; v.w = td.Width; v.h = td.Height; }
    if (v.x + v.w > td.Width || v.y + v.h > td.Height) return false;
    in.eye_w = v.w;
    in.eye_h = v.h;

    if (c->retry_at && GetTickCount64() >= c->retry_at) {
        c->retry_at = 0;
        c->route_failures[0] = c->route_failures[1] = 0;
        c->route_d3d11 = true;
    }
    in.d3d11_route = c->route_d3d11;
    EyePlan plan;
    if (!c->engine->Plan(in, plan)) return false;

    // Engine eyes unused for 30 s are freed by the engine; close our views of
    // them too, or their video memory stays allocated.
    const ULONGLONG now = GetTickCount64();
    if (now > c->next_prune) {
        c->next_prune = now + 10000;
        for (auto it = c->eyes.begin(); it != c->eyes.end();) {
            if (now - it->second.last_used > 45000) {
                ReleaseOpened(it->second);
                if (it->second.fence) it->second.fence->Release();
                it = c->eyes.erase(it);
            } else ++it;
        }
    }
    Opened& o = c->eyes[plan.engine_eye];
    o.last_used = now;
    if (o.generation != plan.generation) {
        if (o.failed_generation == plan.generation) return false;
        ReleaseOpened(o);
        // A new generation may come with a new fence whose handle value equals
        // a recycled old one: always re-open the fence too.
        if (o.fence) o.fence->Release();
        o.fence = nullptr;
        o.fence_handle = nullptr;
        HRESULT h1 = c->dev5->OpenSharedResource1(plan.tex_in, IID_PPV_ARGS(&o.in));
        HRESULT h2 = SUCCEEDED(h1) ? c->dev5->OpenSharedResource1(plan.tex_out, IID_PPV_ARGS(&o.out)) : E_ABORT;
        if (FAILED(h1) || FAILED(h2)) {
            ReleaseOpened(o);
            o.failed_generation = plan.generation;
            const int route = c->route_d3d11 ? 1 : 0;
            ++c->route_failures[route];
            const bool flip = c->route_failures[1 - route] < 2;
            Log("d3d11: opening the engine's shared textures (created by %s) failed (in 0x%08lX, out 0x%08lX)%s",
                route ? "D3D11" : "D3D12", h1, h2,
                flip ? " - trying the other sharing direction" : " - both directions failed, this eye is not processed for now");
            if (flip) c->route_d3d11 = !c->route_d3d11;
            else if (!c->retry_at) c->retry_at = now + c->retry_wait;
            return false;
        }
        o.generation = plan.generation;
        o.last_done = 0;
        if (c->route_failures[0] || c->route_failures[1]) {
            c->route_failures[0] = c->route_failures[1] = 0;
            c->retry_at = 0;
            c->retry_wait = 2000;
            Log("d3d11: the engine's shared textures open again");
        }
    }
    if (o.fence_handle != plan.fence) {
        if (o.fence) o.fence->Release();
        o.fence = nullptr;
        HRESULT hf = c->dev5->OpenSharedFence(plan.fence, IID_PPV_ARGS(&o.fence));
        if (FAILED(hf)) {
            NVR_LOG_ONCE("d3d11: OpenSharedFence failed 0x%08lX", hf);
            o.fence_handle = nullptr;
            return false;
        }
        o.fence_handle = plan.fence;
    }
    // the engine may still read the last picture given to it (nothing waited for that where nothing came back)
    if (!plan.skip_in && o.last_done) c->ctx4->Wait(o.fence, o.last_done);
    out.o = &o;
    out.plan = plan;
    out.v = v;
    out.sub = D3D11CalcSubresource(0, slice, td.MipLevels);
    D3D11_BOX box{v.x + plan.x, v.y + plan.y, 0, v.x + plan.x + plan.w, v.y + plan.y + plan.h, 1};
    if (!plan.skip_in && plan.rim_in && plan.w > 256 && plan.h > 256) {
        // (4.6.3) edge fill between its whole captures: the four strips along the region's sides only
        // (about a seventh of its pixels) - the rim is what the fill is made of, every frame
        const UINT sx = RimStripPx(plan.w), sy = RimStripPx(plan.h), x0 = box.left, y0 = box.top;
        const D3D11_BOX strips[4] = {{x0, y0, 0, x0 + plan.w, y0 + sy, 1}, {x0, y0 + plan.h - sy, 0, x0 + plan.w, y0 + plan.h, 1},
                                     {x0, y0 + sy, 0, x0 + sx, y0 + plan.h - sy, 1}, {x0 + plan.w - sx, y0 + sy, 0, x0 + plan.w, y0 + plan.h - sy, 1}};
        for (const D3D11_BOX& b : strips) c->ctx4->CopySubresourceRegion(o.in, 0, b.left - x0, b.top - y0, 0, tex, out.sub, &b);
    } else if (!plan.skip_in) c->ctx4->CopySubresourceRegion(o.in, 0, 0, 0, 0, tex, out.sub, &box);
    c->ctx4->Signal(o.fence, plan.wait_value);
    return true;
}

struct MtLock {
    ID3D11Multithread* m;
    bool on;
    explicit MtLock(ID3D11Multithread* x) : m(x), on(x && x->GetMultithreadProtected()) { if (on) m->Enter(); }
    ~MtLock() { if (on) m->Leave(); }
};
} // namespace

int ProcessEyesD3D11(ID3D11Device* device, ID3D11Texture2D* tex, D3D11EyeJob* jobs, int n) {
    if (!device || !tex || n <= 0) return 0;
    std::lock_guard<std::mutex> l(g_mutex);
    DeviceCtx* c = GetCtx(device);
    if (!c) return 0;
    if (c->engine->Lost()) c->engine = RenewEngine(c->engine, AdapterLuid(device)); // after a lost GPU device: the new engine
    SetLastEngine(c->engine, "D3D11");
    // Every eye of this image is copied in and signalled first, with one
    // flush: the engine then works through all of them back to back, instead
    // of waiting for this context between two eyes (a GPU bubble per eye).
    Pending pend[8];
    bool ready[8] = {};
    n = std::min(n, 8);
    {
        MtLock mt_lock(c->mt); // another app thread may use the immediate context; respect its lock
        for (int i = 0; i < n; ++i) {
            jobs[i].done = false;
            ready[i] = Prepare(c, tex, jobs[i].slice, jobs[i].vp, *jobs[i].in, pend[i]);
        }
        c->ctx4->Flush();
    }
    // The engine records and submits on its own D3D12 queue (or in the engine
    // host for 32-bit games): it never touches this device. D3D11's device lock
    // is therefore not held meanwhile. Holding it stalled every other user of a
    // multithread-protected device for the length of DLSS 5's submit, which is
    // 1-2 ms per eye: the game's other threads in frame-ahead engines (Alan Wake
    // VR, NieR:Automata VR) and, in XRBridge32's host, the runtime's own work on
    // the device - choppy frames and lagging head tracking.
    // Both eyes of this image (left and right, DLSS 5 / post-processing): marked as a pair, the
    // left one first - the engine may run DLSS 5 once for both ([nr] stereo_atlas; it measures
    // that and keeps it only when faster). Nothing is waited on between the two submits.
    int order[8], first = -1, second = -1;
    for (int i = 0; i < n; ++i) {
        order[i] = i;
        const EyeInput& in = *jobs[i].in;
        if (!ready[i] || in.fg_op || in.pair) continue;
        if (in.eye == 0 && first < 0) first = i;
        else if (in.eye == 1 && second < 0) second = i;
    }
    const bool paired = first >= 0 && second >= 0;
    if (paired) {
        jobs[first].in->pair = 1;
        jobs[second].in->pair = 2;
        if (first > second) std::swap(order[first], order[second]); // (the left eye goes first)
    }
    for (int k = 0; k < n; ++k) {
        const int i = order[k];
        if (ready[i]) ready[i] = c->engine->Submit(*jobs[i].in, pend[i].plan);
    }
    if (paired) {
        c->engine->FlushPair(); // (whatever it held back goes to the GPU now)
        jobs[first].in->pair = jobs[second].in->pair = 0;
    }
    MtLock mt_lock(c->mt);
    int done = 0;
    for (int i = 0; i < n; ++i) {
        if (!ready[i]) continue;
        const Pending& p = pend[i];
        p.o->last_done = p.plan.done_value;
        if (!p.plan.skip_out) {
            c->ctx4->Wait(p.o->fence, p.plan.done_value);
            c->ctx4->CopySubresourceRegion(tex, p.sub, p.v.x + p.plan.x, p.v.y + p.plan.y, 0, p.o->out, 0, nullptr);
        }
        jobs[i].done = true;
        ++done;
    }
    return done;
}

bool ProcessEyeD3D11(ID3D11Device* device, ID3D11Texture2D* tex, uint32_t slice, const Viewport& vp, EyeInput& in) {
    D3D11EyeJob job{slice, vp, &in, false};
    return ProcessEyesD3D11(device, tex, &job, 1) == 1;
}

namespace {
struct SharedTex {
    ID3D11Texture2D* tex = nullptr;
    IDXGIKeyedMutex* km = nullptr;
    ULONGLONG last_used = 0;
    uint64_t last_done = 0; // the engine is done with `in` at this value of the fence (0: not in use)
};
std::mutex g_shared_mutex;
ID3D11Device* g_shared_dev = nullptr;
bool g_shared_failed = false;
std::map<HANDLE, SharedTex> g_shared;
} // namespace

bool ProcessEyeSharedHandle(HANDLE handle, uint32_t slice, const float* uv, int color_space, EyeInput& in) {
    if (!handle) return false;
    std::lock_guard<std::mutex> l(g_shared_mutex);
    if (g_shared_failed) return false;
    if (!g_shared_dev) {
        g_shared_dev = CreateOwnD3D11Device();
        if (!g_shared_dev) { g_shared_failed = true; Log("d3d11: no device of our own for shared-handle eyes - not processed"); return false; }
        Log("d3d11: own device ready for shared-handle eyes (Direct3D 9/10 games)");
    }
    const ULONGLONG now = GetTickCount64();
    // A game recreating its eye surfaces gives new handles: drop ones unused for 10 s
    for (auto it = g_shared.begin(); it != g_shared.end();) {
        if (now - it->second.last_used > 10000) {
            if (it->second.km) it->second.km->Release();
            if (it->second.tex) it->second.tex->Release();
            it = g_shared.erase(it);
        } else ++it;
    }
    SharedTex& st = g_shared[handle];
    if (!st.tex) {
        // Legacy (D3D9Ex / MISC_SHARED) handles first, then NT handles
        HRESULT hr = g_shared_dev->OpenSharedResource(handle, IID_PPV_ARGS(&st.tex));
        if (FAILED(hr)) {
            ID3D11Device1* d1 = nullptr;
            if (SUCCEEDED(g_shared_dev->QueryInterface(IID_PPV_ARGS(&d1)))) {
                hr = d1->OpenSharedResource1(handle, IID_PPV_ARGS(&st.tex));
                d1->Release();
            }
        }
        if (FAILED(hr) || !st.tex) {
            g_shared.erase(handle);
            NVR_LOG_ONCE("d3d11: opening a shared-handle eye texture failed 0x%08lX - not processed", hr);
            return false;
        }
        if (FAILED(st.tex->QueryInterface(IID_PPV_ARGS(&st.km)))) st.km = nullptr;
        D3D11_TEXTURE2D_DESC d{};
        st.tex->GetDesc(&d);
        Log("d3d11: shared-handle eye texture %ux%u format %d%s opened", d.Width, d.Height, (int)d.Format,
            st.km ? " (keyed mutex)" : "");
    }
    st.last_used = now;
    D3D11_TEXTURE2D_DESC d{};
    st.tex->GetDesc(&d);
    bool srgb = false;
    in.format = FromDxgi(d.Format, &srgb);
    const bool is_float = in.format == PixelFormat::RGBA16F || in.format == PixelFormat::RG11B10F;
    in.encoded = srgb || color_space == 1 || (color_space == 0 && !is_float);
    Viewport vp{0, 0, d.Width, d.Height};
    if (uv) {
        auto c01 = [](float f) { return f < 0.f ? 0.f : f > 1.f ? 1.f : f; };
        float u0 = c01(std::min(uv[0], uv[1])), u1 = c01(std::max(uv[0], uv[1]));
        float v0 = c01(std::min(uv[2], uv[3])), v1 = c01(std::max(uv[2], uv[3]));
        vp.x = (uint32_t)(u0 * d.Width + 0.5f);
        vp.y = (uint32_t)(v0 * d.Height + 0.5f);
        vp.w = (uint32_t)((u1 - u0) * d.Width + 0.5f);
        vp.h = (uint32_t)((v1 - v0) * d.Height + 0.5f);
        if (vp.x + vp.w > d.Width) vp.w = d.Width - vp.x;
        if (vp.y + vp.h > d.Height) vp.h = d.Height - vp.y;
    }
    if (st.km && st.km->AcquireSync(0, 100) != S_OK) return false;
    bool ok = ProcessEyeD3D11(g_shared_dev, st.tex, slice, vp, in);
    ID3D11DeviceContext* ctx = nullptr;
    g_shared_dev->GetImmediateContext(&ctx);
    if (ctx) {
        // The game's device / SteamVR read this texture next: our copy back must
        // be finished on the GPU first
        D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        ID3D11Query* q = nullptr;
        if (ok && SUCCEEDED(g_shared_dev->CreateQuery(&qd, &q))) {
            ctx->End(q);
            ctx->Flush();
            BOOL done = FALSE;
            const ULONGLONG until = GetTickCount64() + 50;
            while (ctx->GetData(q, &done, sizeof done, 0) != S_OK && GetTickCount64() < until) YieldProcessor();
            q->Release();
        } else ctx->Flush();
        ctx->Release();
    }
    if (st.km) st.km->ReleaseSync(0);
    return ok;
}

void ForgetD3D11Device(ID3D11Device* device) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto it = g_devices.find(device);
    if (it == g_devices.end()) return;
    DeviceCtx& c = it->second;
    if (c.ctx4) c.ctx4->Flush();
    for (auto& [k, o] : c.eyes) { ReleaseOpened(o); if (o.fence) o.fence->Release(); }
    if (c.mt) c.mt->Release();
    if (c.ctx4) c.ctx4->Release();
    if (c.dev5) c.dev5->Release();
    g_devices.erase(it);
}

} // namespace nvr

namespace nvr {

bool MakeSharedEyeTexture(HANDLE like, const float* uv, HANDLE* shared, void** keep, uint32_t* w, uint32_t* h) {
    *shared = nullptr; *keep = nullptr; *w = *h = 0;
    std::lock_guard<std::mutex> l(g_shared_mutex);
    if (g_shared_failed || !like) return false;
    if (!g_shared_dev) {
        g_shared_dev = CreateOwnD3D11Device();
        if (!g_shared_dev) { g_shared_failed = true; return false; }
    }
    ID3D11Texture2D* g = nullptr;
    HRESULT hr = g_shared_dev->OpenSharedResource(like, IID_PPV_ARGS(&g));
    if (FAILED(hr) || !g) {
        ID3D11Device1* d1 = nullptr;
        if (SUCCEEDED(g_shared_dev->QueryInterface(IID_PPV_ARGS(&d1)))) { hr = d1->OpenSharedResource1(like, IID_PPV_ARGS(&g)); d1->Release(); }
    }
    if (FAILED(hr) || !g) return false;
    D3D11_TEXTURE2D_DESC gd{};
    g->GetDesc(&gd);
    g->Release();
    float u0 = 0, u1 = 1, v0 = 0, v1 = 1;
    if (uv) {
        auto c01 = [](float f) { return f < 0.f ? 0.f : f > 1.f ? 1.f : f; };
        u0 = c01(std::min(uv[0], uv[1])); u1 = c01(std::max(uv[0], uv[1]));
        v0 = c01(std::min(uv[2], uv[3])); v1 = c01(std::max(uv[2], uv[3]));
    }
    const uint32_t W = std::max(1u, (uint32_t)((u1 - u0) * gd.Width + 0.5f)), H = std::max(1u, (uint32_t)((v1 - v0) * gd.Height + 0.5f));
    D3D11_TEXTURE2D_DESC d{};
    d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1; d.Format = gd.Format; d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    ID3D11Texture2D* t = nullptr;
    if (FAILED(g_shared_dev->CreateTexture2D(&d, nullptr, &t)) || !t) return false;
    IDXGIResource* r = nullptr;
    HANDLE sh = nullptr;
    if (SUCCEEDED(t->QueryInterface(IID_PPV_ARGS(&r))) && r) { r->GetSharedHandle(&sh); r->Release(); }
    if (!sh) { t->Release(); return false; }
    *shared = sh;
    *keep = t;
    *w = W; *h = H;
    return true;
}

void FreeSharedEyeTexture(void* keep) {
    if (keep) ((ID3D11Texture2D*)keep)->Release();
}

} // namespace nvr
