// Neural Rendering VR - GPL-3.0-or-later
#include "bridge.hpp"
#include "../common/log.hpp"
#include <cstdio>
#include <algorithm>
#include <map>
#include <mutex>

namespace nvr {

void SetLastEngine(EngineApi* e, const char* api);

namespace {

struct Opened {
    uint64_t generation = 0;
    ID3D12Resource* in = nullptr;
    ID3D12Resource* out = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE fence_handle = nullptr;
    ULONGLONG last_used = 0;
    uint64_t last_done = 0; // the engine is done with `in` at this value of the fence (0: not in use)
};

constexpr int kRing = 16;

struct QueueCtx {
    ID3D12Device* dev = nullptr;
    EngineApi* engine = nullptr;
    bool failed = false;
    ID3D12CommandAllocator* alloc[kRing] = {};
    ID3D12GraphicsCommandList* list[kRing] = {};
    uint64_t used[kRing] = {};
    ID3D12Fence* fence = nullptr;
    uint64_t counter = 0;
    int pos = 0;
    HANDLE event = nullptr;
    std::map<void*, Opened> eyes;
    ULONGLONG next_prune = 0;
    // Another program hooks ID3D12CommandQueue::ExecuteCommandLists (VR mods
    // built on REFramework-style D3D12 hooks, e.g. Control Resonant VR, which
    // submit their own VR frames from that hook): our copies then go on a
    // queue of our own, ordered against the game's queue with fences only
    // (Signal / Wait are not what such mods hook), so the mod's hook never
    // sees our command lists in the middle of its frame.
    ID3D12CommandQueue* own = nullptr;
    ID3D12Fence* sync = nullptr;     // game queue -> own queue and back
    uint64_t sync_value = 0;
};

// Who answers the game queue's ExecuteCommandLists: nullptr when Direct3D 12
// itself, else a short description of the hook
const char* HookedExecute(ID3D12CommandQueue* q) {
    if (GetEnvironmentVariableW(L"NVR_TEST_OWN_QUEUE", nullptr, 0)) return "test";
    void** vt = *(void***)q;
    const unsigned char* f = (const unsigned char*)vt[10]; // ExecuteCommandLists
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)f, &m) || !m)
        return "vtable entry outside any module";
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(m, path, MAX_PATH);
    const wchar_t* base = wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    if (_wcsicmp(base, L"d3d12.dll") && _wcsicmp(base, L"D3D12Core.dll") && _wcsicmp(base, L"D3D12SDKLayers.dll")) {
        static char who[MAX_PATH];
        snprintf(who, sizeof who, "vtable entry in %ls", base);
        return who;
    }
    // an inline hook: the function starts with a jump
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(f, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
        if (f[0] == 0xE9 || (f[0] == 0xFF && f[1] == 0x25) || (f[0] == 0x48 && f[1] == 0xB8 && f[10] == 0xFF && f[11] == 0xE0))
            return "inline jump at its start";
    }
    return nullptr;
}

std::mutex g_mutex;
std::map<ID3D12CommandQueue*, QueueCtx> g_queues;

QueueCtx* GetCtx(ID3D12CommandQueue* q) {
    auto it = g_queues.find(q);
    if (it != g_queues.end()) return it->second.failed ? nullptr : &it->second;
    QueueCtx& c = g_queues[q];
    c.failed = true;
    D3D12_COMMAND_QUEUE_DESC qd = q->GetDesc();
    if (qd.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) { // RENDER_TARGET transitions need a direct queue
        Log("d3d12: unsupported queue type %d", (int)qd.Type);
        return nullptr;
    }
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&c.dev)))) return nullptr;
    for (int i = 0; i < kRing; ++i) {
        if (FAILED(c.dev->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&c.alloc[i]))) ||
            FAILED(c.dev->CreateCommandList(0, qd.Type, c.alloc[i], nullptr, IID_PPV_ARGS(&c.list[i]))))
            return nullptr;
        c.list[i]->Close();
        c.list[i]->SetName(APP_NAME_W L" copy (game queue)");
    }
    if (FAILED(c.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&c.fence)))) return nullptr;
    if (const char* by = HookedExecute(q)) {
        D3D12_COMMAND_QUEUE_DESC od{};
        od.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        od.Priority = qd.Priority;
        if (SUCCEEDED(c.dev->CreateCommandQueue(&od, IID_PPV_ARGS(&c.own))) &&
            SUCCEEDED(c.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&c.sync)))) {
            c.own->SetName(APP_NAME_W L" copy queue");
            Log("d3d12: the game queue's ExecuteCommandLists is hooked (%s) - copies go on a queue of our own", by);
        } else {
            if (c.own) { c.own->Release(); c.own = nullptr; }
            Log("d3d12: the game queue's ExecuteCommandLists is hooked (%s); no queue of our own - using the game's", by);
        }
    }
    c.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    c.engine = AcquireEngine(c.dev->GetAdapterLuid());
    if (!c.engine) { Log("d3d12: engine unavailable"); return nullptr; }
    c.failed = false;
    Log("d3d12: bridge ready for queue %p", (void*)q);
    return &c;
}

// (the fence is asked again after every wake: a late signal of an earlier wait that ran out of time must not end this one)
void WaitFence(ID3D12Fence* f, uint64_t value, HANDLE ev, DWORD ms) {
    const ULONGLONG end = GetTickCount64() + ms;
    while (f->GetCompletedValue() < value) {
        const ULONGLONG now = GetTickCount64();
        if (now >= end) return;
        ResetEvent(ev);
        if (FAILED(f->SetEventOnCompletion(value, ev))) Sleep(1);
        else WaitForSingleObject(ev, (DWORD)(end - now));
    }
}

ID3D12GraphicsCommandList* Begin(QueueCtx& c, int& slot) {
    slot = c.pos;
    c.pos = (c.pos + 1) % kRing;
    WaitFence(c.fence, c.used[slot], c.event, 1000);
    c.alloc[slot]->Reset();
    c.list[slot]->Reset(c.alloc[slot], nullptr);
    return c.list[slot];
}

// The queue the copies run on (the game's, or our own after the game's work so far)
ID3D12CommandQueue* CopyQueue(QueueCtx& c, ID3D12CommandQueue* game) {
    if (!c.own) return game;
    game->Signal(c.sync, ++c.sync_value); // what the game recorded so far ...
    c.own->Wait(c.sync, c.sync_value);    // ... comes first
    return c.own;
}
// The game's later work (and the runtime's, which follows on the game's queue) after our copy
void BackToGame(QueueCtx& c, ID3D12CommandQueue* game) {
    if (!c.own) return;
    c.own->Signal(c.sync, ++c.sync_value);
    game->Wait(c.sync, c.sync_value);
}

void End(QueueCtx& c, ID3D12CommandQueue* q, int slot) {
    ID3D12GraphicsCommandList* l = c.list[slot];
    l->Close();
    ID3D12CommandList* lists[] = {l};
    q->ExecuteCommandLists(1, lists);
    c.used[slot] = ++c.counter;
    q->Signal(c.fence, c.used[slot]);
}

void Transition(ID3D12GraphicsCommandList* l, ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES a,
                D3D12_RESOURCE_STATES b) {
    if (a == b) return;
    D3D12_RESOURCE_BARRIER br{};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource = r;
    br.Transition.Subresource = sub;
    br.Transition.StateBefore = a;
    br.Transition.StateAfter = b;
    l->ResourceBarrier(1, &br);
}

void ReleaseOpened(Opened& o) {
    if (o.in) o.in->Release();
    if (o.out) o.out->Release();
    o.in = o.out = nullptr;
}

} // namespace

namespace {
// One eye on its way: copied in and signalled, waiting for its Submit and copy back
struct Pending12 {
    Opened* o = nullptr;
    EyePlan plan;
    UINT sub = 0, x = 0, y = 0;
};

// Plan the eye, open the engine's textures, copy the eye in and signal the engine.
// g_mutex is held by the caller; `cq` is the queue the copies run on.
bool Prepare12(QueueCtx* c, ID3D12CommandQueue* game, ID3D12CommandQueue*& cq, ID3D12Resource* tex, uint32_t slice, const Viewport& vp,
               D3D12_RESOURCE_STATES state, EyeInput& in, Pending12& out) {
    D3D12_RESOURCE_DESC td = tex->GetDesc();
    if (td.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return false;
    if (td.SampleDesc.Count > 1) { NVR_LOG_ONCE("d3d12: MSAA eye textures are not processed"); return false; }
    if (in.format == PixelFormat::Unknown) {
        bool srgb = false;
        in.format = FromDxgi(td.Format, &srgb);
        if (srgb) in.encoded = true;
    }
    Viewport v = vp;
    if (v.w == 0 || v.h == 0) { v.x = v.y = 0; v.w = (uint32_t)td.Width; v.h = td.Height; }
    if (v.x + v.w > td.Width || v.y + v.h > td.Height) return false;
    in.eye_w = v.w;
    in.eye_h = v.h;

    EyePlan plan;
    if (!c->engine->Plan(in, plan)) return false;

    // close views of engine eyes freed by the engine (unused for 30 s), else
    // their video memory stays allocated; 45 s: the GPU is long done with them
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
        ReleaseOpened(o);
        if (o.fence) o.fence->Release(); // re-open with the new generation (handle values get recycled)
        o.fence = nullptr;
        o.fence_handle = nullptr;
        const HRESULT h1 = c->dev->OpenSharedHandle(plan.tex_in, IID_PPV_ARGS(&o.in));
        const HRESULT h2 = SUCCEEDED(h1) ? c->dev->OpenSharedHandle(plan.tex_out, IID_PPV_ARGS(&o.out)) : E_ABORT;
        if (FAILED(h1) || FAILED(h2)) {
            ReleaseOpened(o);
            // the next frame tries again (a texture made a moment ago by the engine host can need a frame)
            Log("d3d12: OpenSharedHandle(texture) failed in 0x%08lX out 0x%08lX (handles %p %p) - retrying next frame",
                (unsigned long)h1, (unsigned long)h2, plan.tex_in, plan.tex_out);
            return false;
        }
        o.generation = plan.generation;
        o.last_done = 0;
    }
    if (o.fence_handle != plan.fence) {
        if (o.fence) o.fence->Release();
        o.fence = nullptr;
        if (FAILED(c->dev->OpenSharedHandle(plan.fence, IID_PPV_ARGS(&o.fence)))) {
            Log("d3d12: OpenSharedHandle(fence) failed");
            o.fence_handle = nullptr;
            return false;
        }
        o.fence_handle = plan.fence;
    }

    const UINT sub = slice * td.MipLevels; // mip 0 of the slice (plane 0)
    const UINT x = v.x + plan.x, y = v.y + plan.y;
    // the game's queue is synchronised with ours only now, when there is something to copy (an eye the
    // engine declines leaves the game's queue untouched - frame generation's presenter asks 90 times a second)
    if (!cq) cq = CopyQueue(*c, game);
    if (!plan.skip_in) {
        // the engine may still read the last picture given to it (nothing waited for that where nothing came back)
        if (o.last_done) cq->Wait(o.fence, o.last_done);
        int slot;
        ID3D12GraphicsCommandList* list = Begin(*c, slot);
        Transition(list, tex, sub, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(list, o.in, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{o.in, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION src{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        src.SubresourceIndex = sub;
        D3D12_BOX box{x, y, 0, x + plan.w, y + plan.h, 1};
        if (plan.rim_in && plan.w > 256 && plan.h > 256) { // (4.6.3) edge fill between its whole captures: the four side strips only
            const UINT sx = RimStripPx(plan.w), sy = RimStripPx(plan.h);
            const D3D12_BOX strips[4] = {{x, y, 0, x + plan.w, y + sy, 1}, {x, y + plan.h - sy, 0, x + plan.w, y + plan.h, 1},
                                         {x, y + sy, 0, x + sx, y + plan.h - sy, 1}, {x + plan.w - sx, y + sy, 0, x + plan.w, y + plan.h - sy, 1}};
            for (const D3D12_BOX& b : strips) list->CopyTextureRegion(&dst, b.left - x, b.top - y, 0, &src, &b);
        } else
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        Transition(list, o.in, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        Transition(list, tex, sub, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
        End(*c, cq, slot);
    }
    cq->Signal(o.fence, plan.wait_value);
    out.o = &o;
    out.plan = plan;
    out.sub = sub;
    out.x = x;
    out.y = y;
    return true;
}

// After the engine's Submit: wait for it on the copy queue and copy the eye back
void Finish12(QueueCtx* c, ID3D12CommandQueue* cq, ID3D12Resource* tex, D3D12_RESOURCE_STATES state, const Pending12& p) {
    p.o->last_done = p.plan.done_value;
    if (p.plan.skip_out) return;
    cq->Wait(p.o->fence, p.plan.done_value);
    int slot;
    ID3D12GraphicsCommandList* list = Begin(*c, slot);
    Transition(list, tex, p.sub, state, D3D12_RESOURCE_STATE_COPY_DEST);
    Transition(list, p.o->out, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst2{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst2.SubresourceIndex = p.sub;
    D3D12_TEXTURE_COPY_LOCATION src2{p.o->out, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    src2.SubresourceIndex = 0;
    list->CopyTextureRegion(&dst2, p.x, p.y, 0, &src2, nullptr);
    Transition(list, p.o->out, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    Transition(list, tex, p.sub, D3D12_RESOURCE_STATE_COPY_DEST, state);
    End(*c, cq, slot);
}
} // namespace

int ProcessEyesD3D12(ID3D12CommandQueue* queue, ID3D12Resource* tex, D3D12EyeJob* jobs, int n, D3D12_RESOURCE_STATES state) {
    if (!queue || !tex || n <= 0) return 0;
    std::lock_guard<std::mutex> l(g_mutex);
    QueueCtx* c = GetCtx(queue);
    if (!c) return 0;
    if (c->engine->Lost()) c->engine = RenewEngine(c->engine, c->dev->GetAdapterLuid()); // after a lost GPU device: the new engine
    SetLastEngine(c->engine, "D3D12");
    n = std::min(n, 8);
    ID3D12CommandQueue* cq = nullptr; // (the copy queue, synchronised with the game's when first needed)
    // every eye of this image copied in and signalled first, then the engine's submits back to
    // back, then the copies back (as Direct3D 11's batch): nothing on this queue waits for the
    // engine before every eye is in
    Pending12 pend[8];
    bool ready[8] = {};
    for (int i = 0; i < n; ++i) {
        jobs[i].done = false;
        ready[i] = Prepare12(c, queue, cq, tex, jobs[i].slice, jobs[i].vp, state, *jobs[i].in, pend[i]);
    }
    // both eyes: a pair for the engine (one DLSS 5 run for both when that is faster, [nr] stereo_atlas)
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
        if (first > second) std::swap(order[first], order[second]);
    }
    for (int k = 0; k < n; ++k) {
        const int i = order[k];
        if (ready[i]) ready[i] = c->engine->Submit(*jobs[i].in, pend[i].plan);
    }
    if (paired) {
        c->engine->FlushPair();
        jobs[first].in->pair = jobs[second].in->pair = 0;
    }
    int done = 0;
    for (int i = 0; i < n; ++i) {
        if (!ready[i]) continue;
        Finish12(c, cq, tex, state, pend[i]);
        jobs[i].done = true;
        ++done;
    }
    if (cq) BackToGame(*c, queue);
    return done;
}

bool ProcessEyeD3D12(ID3D12CommandQueue* queue, ID3D12Resource* tex, uint32_t slice, const Viewport& vp,
                     D3D12_RESOURCE_STATES state, EyeInput& in) {
    D3D12EyeJob job{slice, vp, &in, false};
    return ProcessEyesD3D12(queue, tex, &job, 1, state) == 1;
}

void ForgetD3D12Queue(ID3D12CommandQueue* queue) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto it = g_queues.find(queue);
    if (it == g_queues.end()) return;
    QueueCtx& c = it->second;
    if (c.fence && c.event && c.counter && c.fence->GetCompletedValue() < c.counter) WaitFence(c.fence, c.counter, c.event, 2000);
    for (auto& [k, o] : c.eyes) { ReleaseOpened(o); if (o.fence) o.fence->Release(); }
    for (int i = 0; i < kRing; ++i) {
        if (c.list[i]) c.list[i]->Release();
        if (c.alloc[i]) c.alloc[i]->Release();
    }
    if (c.own && c.sync) { // our queue drained too
        c.own->Signal(c.sync, ++c.sync_value);
        if (c.event) WaitFence(c.sync, c.sync_value, c.event, 2000);
    }
    if (c.sync) c.sync->Release();
    if (c.own) c.own->Release();
    if (c.fence) c.fence->Release();
    if (c.event) CloseHandle(c.event);
    if (c.dev) c.dev->Release();
    g_queues.erase(it);
}

} // namespace nvr
