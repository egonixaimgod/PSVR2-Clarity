// Neural Rendering VR - GPL-3.0-or-later
// Game render foveation (variable rate shading). See game_vrs.hpp.
#include "game_vrs.hpp"
#include "../common/log.hpp"
#include "../common/runtime_state.hpp"
#include "../common/settings.hpp"
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace nvr {
namespace {

// ---- the pattern ------------------------------------------------------------------
std::mutex g_mx;
struct EyeInfo { uint32_t w = 0, h = 0; FovTan fov; bool valid = false; };
EyeInfo g_eye[2];
// eye tracking: where each eye looks (in its image), quantised so a resting gaze
// keeps one pattern; as OpenXR Toolkit does, the fovea follows the gaze
constexpr int kGazeSteps = 24;
struct GazeInfo { int qu = -1, qv = -1; ULONGLONG at = 0; };
GazeInfo g_gaze[2];
uint32_t GazeKey() { // 0: no gaze (fixed fovea)
    std::lock_guard<std::mutex> l(g_mx);
    const ULONGLONG now = GetTickCount64();
    uint32_t k = 0;
    for (int e = 0; e < 2; ++e) {
        const GazeInfo& g = g_gaze[e];
        if (g.qu < 0 || now - g.at > 500) return 0;
        k = (k << 12) | (uint32_t)(g.qu << 6) | (uint32_t)g.qv;
    }
    return k | 0x80000000u;
}
std::atomic<uint64_t> g_applied{0};
bool TestMode() { return GetEnvironmentVariableW(L"NVR_TEST_VRS", nullptr, 0) != 0; }
bool g_test = false; // set when attaching (tests: decisions only, no VRS commands)

// One module per process does it (the OpenXR layer and the per-game hook can both be loaded).
bool Owner() {
    static const bool own = [] {
        wchar_t n[64];
        swprintf(n, 64, L"Local\\" APP_ID_W L"_VRS_%lu", GetCurrentProcessId());
        HANDLE m = CreateMutexW(nullptr, FALSE, n);
        return m && GetLastError() != ERROR_ALREADY_EXISTS;
    }();
    return own;
}

// kSingle: one eye, not known which (its sharp area covers both eyes' places); kLeft / kRight: a slice of a two-slice
// target; kPair: both slices drawn at once (Direct3D 11: a pattern for each)
enum Layout { kNone = 0, kSingle = 1, kSideBySide = 2, kLeft = 3, kRight = 4, kPair = 5 };
const char* LayoutName(Layout l) {
    return l == kSideBySide ? "both eyes side by side" : l == kLeft ? "left eye" : l == kRight ? "right eye" : l == kPair ? "both eyes, two slices" : "one eye";
}
// The slices of a two-slice target are the eyes
Layout BySlice(Layout l, uint32_t array, uint32_t first, uint32_t count, bool pair_ok) {
    if (l != kSingle || array != 2 || first > 1) return l;
    if (count == 1) return first ? kRight : kLeft;
    return pair_ok ? kPair : l;
}

struct Key {
    uint32_t w, h, layout, gen, gaze;
    bool operator<(const Key& o) const { return std::tie(w, h, layout, gen, gaze) < std::tie(o.w, o.h, o.layout, o.gen, o.gaze); }
};

// What the settings look like now (a change rebuilds the patterns).
uint32_t SettingsGen(const Settings& s) {
    uint32_t h = 2166136261u;
    auto mix = [&](float f) { uint32_t v; memcpy(&v, &f, 4); h = (h ^ v) * 16777619u; };
    mix(s.fovea_width); mix(s.fovea_height); mix(s.roundness); mix(s.offset_x); mix(s.offset_y); mix(s.outer_scale);
    std::lock_guard<std::mutex> l(g_mx);
    for (auto& e : g_eye) { mix(e.fov.left); mix(e.fov.right); mix(e.fov.up); mix(e.fov.down); }
    return h;
}

// Is a render target of w x h (array a) an eye render target? Which layout?
Layout Classify(uint32_t w, uint32_t h, uint32_t array) {
    uint32_t ew, eh;
    {
        std::lock_guard<std::mutex> l(g_mx);
        if (!g_eye[0].valid && !g_eye[1].valid) return kNone;
        const EyeInfo& e = g_eye[0].valid ? g_eye[0] : g_eye[1];
        ew = e.w; eh = e.h;
    }
    if (!ew || !eh || w < 64 || h < 64) return kNone;
    // shadow maps and other square power-of-two targets (unless the eyes are square-ish themselves)
    const bool pow2 = (w & (w - 1)) == 0 && (h & (h - 1)) == 0;
    const float eye_aspect = (float)ew / eh, aspect = (float)w / h;
    if (w == h && pow2 && std::fabs(eye_aspect - 1.f) > 0.03f) return kNone;
    if (h < eh * 0.75f || h > eh * 1.7f) return kNone;
    if (array <= 1 && aspect > eye_aspect * 1.6f && aspect < eye_aspect * 2.4f && w >= ew * 1.5f) return kSideBySide;
    if (aspect > eye_aspect * 0.8f && aspect < eye_aspect * 1.25f && w >= ew * 0.75f) return kSingle;
    return kNone;
}

// The shading rate of every tile (codes: see below).
std::vector<uint8_t> Pattern(uint32_t tw, uint32_t th, Layout layout, const Settings& s, uint32_t gaze) {
    FovTan f[2];
    {
        std::lock_guard<std::mutex> l(g_mx);
        for (int i = 0; i < 2; ++i) f[i] = g_eye[i].valid ? g_eye[i].fov : g_eye[1 - i].fov;
    }
    auto centre = [&](const FovTan& t, float& cx, float& cy) {
        const float w = t.right - t.left, h = t.up - t.down;
        cx = w > 0 ? -t.left / w : 0.5f;
        cy = h > 0 ? t.up / h : 0.5f;
        cx = std::clamp(cx + s.offset_x, 0.f, 1.f);
        cy = std::clamp(cy + s.offset_y, 0.f, 1.f);
    };
    float cx[2], cy[2];
    centre(f[0], cx[0], cy[0]);
    centre(f[1], cx[1], cy[1]);
    if (gaze) { // eye-tracked: the fovea is where each eye looks
        for (int e = 0; e < 2; ++e) {
            const uint32_t q = (gaze >> (e == 0 ? 12 : 0)) & 0xFFF;
            cx[e] = ((q >> 6) + 0.5f) / kGazeSteps;
            cy[e] = ((q & 63) + 0.5f) / kGazeSteps;
        }
    }
    if (layout == kLeft || layout == kRight) { const int e = layout == kRight; cx[0] = cx[e]; cy[0] = cy[e]; }
    // a single-eye target may be either eye: the fovea covers both eyes' centres
    float extra = 0.f;
    if (layout == kSingle) { extra = std::fabs(cx[0] - cx[1]) * 0.5f; cx[0] = (cx[0] + cx[1]) * 0.5f; cy[0] = (cy[0] + cy[1]) * 0.5f; }
    // The full-rate area is exactly the size set in the app (plus half a step of the quantised gaze); outside it the
    // set resolution, with a narrow band one step finer between the two.
    // Pattern codes: 0 full rate, 3 2x1 (70 % of the resolution), 1 2x2 (50 %), 4 2x4 (35 %), 2 4x4 (25 %).
    const float o = s.outer_scale;
    const uint8_t outer = o > 0.85f ? 0 : o > 0.6f ? 3 : o > 0.42f ? 1 : o > 0.3f ? 4 : 2;
    const uint8_t band = outer == 0 || outer == 3 ? outer : outer == 1 ? 3 : 1;
    const float ring = 1.15f;
    if (gaze) extra += 0.5f / kGazeSteps;
    const float rx = std::max(0.05f, s.fovea_width * 0.5f + extra), ry = std::max(0.05f, s.fovea_height * 0.5f + (gaze ? 0.5f / kGazeSteps : 0.f));
    const float p = 2.f + 6.f * (1.f - std::clamp(s.roundness, 0.f, 1.f)); // 2 ellipse .. 8 almost a rectangle
    std::vector<uint8_t> d((size_t)tw * th);
    for (uint32_t y = 0; y < th; ++y)
        for (uint32_t x = 0; x < tw; ++x) {
            float u = (x + 0.5f) / tw, v = (y + 0.5f) / th;
            int e = 0;
            if (layout == kSideBySide) { e = u >= 0.5f ? 1 : 0; u = e ? (u - 0.5f) * 2.f : u * 2.f; }
            const float dx = std::fabs(u - cx[e]) / rx, dy = std::fabs(v - cy[e]) / ry;
            const float dist = std::pow(std::pow(dx, p) + std::pow(dy, p), 1.f / p);
            d[(size_t)y * tw + x] = dist < 1.f ? 0 : dist < ring ? band : outer;
        }
    return d;
}

template <class F>
void PatchSlot(void** vt, int i, void* fn, F* orig) {
    DWORD old = 0;
    if (!VirtualProtect(&vt[i], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return;
    if (vt[i] != fn) { *orig = (F)vt[i]; vt[i] = fn; }
    VirtualProtect(&vt[i], sizeof(void*), old, &old);
}

bool Wanted() {
    const Settings& s = Runtime::Get().Current();
    return s.vrs && s.foveated && Owner();
}

// ---- Direct3D 11 (NVAPI) --------------------------------------------------------
struct NvCaps { uint32_t bits; uint16_t sm[4]; uint32_t reserved[13]; };          // NV_D3D1x_GRAPHICS_CAPS_V2
struct NvSrrvDesc { uint32_t version; DXGI_FORMAT format; uint32_t dim; uint32_t mip, first, count; }; // ..._RESOURCE_VIEW_DESC_V1
struct NvVpRate { bool enable; int table[16]; };                                  // NV_D3D11_VIEWPORT_SHADING_RATE_DESC_V1
struct NvVpRates { uint32_t version; uint32_t count; NvVpRate* viewports; };      // NV_D3D11_VIEWPORTS_SHADING_RATE_DESC_V1
using NvQI = void*(__cdecl*)(unsigned);
using NvInit = int(__cdecl*)();
using NvGetCaps = int(__cdecl*)(IUnknown*, uint32_t, NvCaps*);
using NvCreateSrrv = int(__cdecl*)(ID3D11Device*, ID3D11Resource*, NvSrrvDesc*, IUnknown**);
using NvSetSrrv = int(__cdecl*)(IUnknown*, IUnknown*);
using NvSetRates = int(__cdecl*)(IUnknown*, NvVpRates*);

struct D3D11State {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* imm = nullptr;
    ID3D11Multithread* mt = nullptr; // the context's own lock
    bool tried = false, ok = false, on = false;
    NvCreateSrrv create = nullptr;
    NvSetSrrv set_view = nullptr;
    NvSetRates set_rates = nullptr;
    struct Pat { ID3D11Texture2D* tex; IUnknown* view; uint64_t used; };
    struct Old { ID3D11Texture2D* tex; IUnknown* view; ULONGLONG at; };
    std::map<Key, Pat> views;
    std::vector<Old> retired;
    uint64_t uses = 0;
    IUnknown* bound = nullptr;
} g11;
std::mutex g11_mx;

// NVIDIA's calls on the context do not take Direct3D's lock themselves. With frame generation the presenter thread uses the
// same context: without the lock the driver's command stream got mixed up, and the game froze or crashed in nvwgf2umx.dll.
// Always this lock first and g11_mx inside it: the presenter's own calls arrive here with this one held.
struct ContextLock {
    ID3D11Multithread* m;
    explicit ContextLock(ID3D11DeviceContext* ctx) : m(ctx == g11.imm && g11.mt && g11.mt->GetMultithreadProtected() ? g11.mt : nullptr) { if (m) m->Enter(); }
    ~ContextLock() { if (m) m->Leave(); }
    ContextLock(const ContextLock&) = delete;
    ContextLock& operator=(const ContextLock&) = delete;
};

using OMSetRT11 = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using OMSetRTUav11 = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT,
                                               UINT, ID3D11UnorderedAccessView* const*, const UINT*);
// Direct3D 11 gives a context another function table while it runs (multithread protection switched on, the first deferred
// context...): each table that was changed keeps its own originals, and the game's context is looked at every frame.
struct Table11 { void** vt; OMSetRT11 om; OMSetRTUav11 uav; };
Table11 g11_tables[8];
std::atomic<int> g11_table_n{0};
const Table11* TableOf(void* ctx) {
    void** vt = *(void***)ctx;
    const int n = g11_table_n.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) if (g11_tables[i].vt == vt) return &g11_tables[i];
    return n ? &g11_tables[n - 1] : nullptr; // (changed between the call and here: any of them does the same)
}

void Rates11(bool enable) {
    NvVpRate vp[16];
    for (auto& v : vp) {
        v.enable = enable;
        for (int& t : v.table) t = 5;                // NV_PIXEL_X1_PER_RASTER_PIXEL
        v.table[1] = 8;                              // NV_PIXEL_X1_PER_2X2_RASTER_PIXELS
        v.table[2] = 11;                             // NV_PIXEL_X1_PER_4X4_RASTER_PIXELS
        v.table[3] = 7;                              // NV_PIXEL_X1_PER_1X2_RASTER_PIXELS
        v.table[4] = 10;                             // NV_PIXEL_X1_PER_2X4_RASTER_PIXELS
    }
    NvVpRates d{(uint32_t)(sizeof(NvVpRates) | (1u << 16)), 16, vp};
    if (!enable) d.count = 0; // 0 viewports: VRS off everywhere
    g11.set_rates(g11.imm, &d);
}

void OnRT11(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* rtvs) {
    if (ctx != g11.imm || !g11.ok) return;
    std::lock_guard<std::mutex> l(g11_mx);
    Layout layout = kNone;
    uint32_t w = 0, h = 0;
    if (n && rtvs && rtvs[0] && Wanted()) {
        ID3D11Resource* r = nullptr;
        rtvs[0]->GetResource(&r);
        ID3D11Texture2D* t = nullptr;
        if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) {
            D3D11_TEXTURE2D_DESC d{};
            t->GetDesc(&d);
            D3D11_RENDER_TARGET_VIEW_DESC vd{};
            rtvs[0]->GetDesc(&vd);
            const UINT mip = vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D ? vd.Texture2D.MipSlice
                           : vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? vd.Texture2DArray.MipSlice : 0;
            w = std::max(1u, d.Width >> mip); h = std::max(1u, d.Height >> mip);
            layout = Classify(w, h, d.ArraySize);
            if (vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY)
                layout = BySlice(layout, d.ArraySize, vd.Texture2DArray.FirstArraySlice, vd.Texture2DArray.ArraySize, true);
            else if (vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY)
                layout = BySlice(layout, d.ArraySize, vd.Texture2DMSArray.FirstArraySlice, vd.Texture2DMSArray.ArraySize, true);
            t->Release();
        }
        if (r) r->Release();
    }
    if (layout == kNone) {
        if (g11.on) { Rates11(false); g11.on = false; }
        return;
    }
    const Settings& s = Runtime::Get().Current();
    const uint32_t gz = s.center == CenterMode::EyeTracking ? GazeKey() : 0;
    const Key k{w, h, (uint32_t)layout, SettingsGen(s), gz};
    auto it = g11.views.find(k);
    if (it == g11.views.end()) {
        const uint32_t tw = (w + 15) / 16, th = (h + 15) / 16;
        const bool pair = layout == kPair;
        const std::vector<uint8_t> data = Pattern(tw, th, pair ? kLeft : layout, s, gz);
        const std::vector<uint8_t> right = pair ? Pattern(tw, th, kRight, s, gz) : std::vector<uint8_t>();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = tw; td.Height = th; td.MipLevels = 1; td.ArraySize = pair ? 2 : 1; td.Format = DXGI_FORMAT_R8_UINT;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA sd[2] = {{data.data(), tw, 0}, {right.data(), tw, 0}};
        ID3D11Texture2D* tex = nullptr;
        IUnknown* view = nullptr;
        if (SUCCEEDED(g11.dev->CreateTexture2D(&td, sd, &tex))) {
            NvSrrvDesc vd{(uint32_t)(sizeof(NvSrrvDesc) | (1u << 16)), DXGI_FORMAT_R8_UINT, pair ? 5u /* TEXTURE2DARRAY */ : 4u /* TEXTURE2D */, 0, 0, pair ? 2u : 0u};
            if (g11.create(g11.dev, tex, &vd, &view) != 0) view = nullptr;
        }
        if (!view) {
            if (tex) tex->Release();
            NVR_LOG_ONCE("vrs: D3D11 shading-rate view refused by the driver - game render foveation off");
            g11.ok = false;
            return;
        }
        // many patterns (the gaze moves, settings change): the oldest go, released
        // only seconds later (the context may still have one bound)
        const ULONGLONG now = GetTickCount64();
        for (auto r = g11.retired.begin(); r != g11.retired.end();)
            if (now - r->at > 3000) { r->view->Release(); r->tex->Release(); r = g11.retired.erase(r); } else ++r;
        while (g11.views.size() >= 64) {
            auto oldest = g11.views.begin();
            for (auto v = g11.views.begin(); v != g11.views.end(); ++v)
                if (v->second.used < oldest->second.used) oldest = v;
            g11.retired.push_back({oldest->second.tex, oldest->second.view, now});
            g11.views.erase(oldest);
        }
        it = g11.views.emplace(k, D3D11State::Pat{tex, view, 0}).first;
        if (!gz) Log("vrs: D3D11 pattern for %ux%u render targets (%s, %ux%u tiles)", w, h, LayoutName(layout),
                     tw, th);
        else NVR_LOG_ONCE("vrs: D3D11 patterns follow the eye tracker");
    }
    it->second.used = ++g11.uses;
    if (!g11.on || g11.bound != it->second.view) { g11.set_view(g11.imm, it->second.view); g11.bound = it->second.view; }
    if (!g11.on) { Rates11(true); g11.on = true; }
    ++g_applied;
}

void STDMETHODCALLTYPE Hook_OMSetRT11(ID3D11DeviceContext* self, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    ContextLock lock(self); // (the target and its rates belong together)
    if (const Table11* t = TableOf(self)) t->om(self, n, rtvs, dsv);
    OnRT11(self, n, rtvs);
}
void STDMETHODCALLTYPE Hook_OMSetRTUav11(ID3D11DeviceContext* self, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv,
                                         UINT us, UINT un, ID3D11UnorderedAccessView* const* uavs, const UINT* counts) {
    ContextLock lock(self);
    if (const Table11* t = TableOf(self)) t->uav(self, n, rtvs, dsv, us, un, uavs, counts);
    if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) OnRT11(self, n, rtvs);
}

// The context's function table as it is now (g11_mx held)
bool HookTable11() {
    void** vt = *(void***)g11.imm;
    if (vt[33] == (void*)&Hook_OMSetRT11) return true;
    const int n = g11_table_n.load();
    int at = 0;
    while (at < n && g11_tables[at].vt != vt) ++at;
    if (at == 8) return false;
    g11_tables[at] = Table11{vt, (OMSetRT11)vt[33], (OMSetRTUav11)vt[34]};
    if (at == n) g11_table_n.store(n + 1, std::memory_order_release); // (before the first call can come through it)
    OMSetRT11 a = nullptr;
    OMSetRTUav11 b = nullptr;
    PatchSlot(vt, 33, (void*)&Hook_OMSetRT11, &a);
    PatchSlot(vt, 34, (void*)&Hook_OMSetRTUav11, &b);
    return vt[33] == (void*)&Hook_OMSetRT11;
}

// ---- Direct3D 12 (VRS tier 2) ------------------------------------------------------
// Not in MinGW's d3d12.h: the few declarations used here.
constexpr D3D12_FEATURE kFeatureOptions6 = (D3D12_FEATURE)30;
struct Options6 { BOOL additional_rates; BOOL per_primitive_vp; int tier; UINT tile; BOOL background; };
constexpr D3D12_RESOURCE_STATES kShadingRateSource = (D3D12_RESOURCE_STATES)0x1000000;
const GUID kIID_List5 = {0x55050859, 0x4024, 0x474c, {0x87, 0xf5, 0x64, 0x72, 0xea, 0xee, 0x44, 0xea}};
const GUID kIID_List4 = {0x8754318e, 0xd3a9, 0x4541, {0x98, 0xcf, 0x64, 0x5b, 0x50, 0xdc, 0x48, 0x74}};
constexpr int kSlotOMSetRT = 46, kSlotBeginRenderPass = 68, kSlotRSSetShadingRate = 77, kSlotRSSetShadingRateImage = 78;
constexpr int kSlotCreateRTV = 20;
using SetRate12 = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, int, const int*);
using SetRateImage12 = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12Resource*);

struct RtInfo { ID3D12Device* dev; uint32_t w, h, array, first, count; };
struct ListInfo { bool v5 = false; bool on = false; ID3D12Device* dev = nullptr; };
struct D3D12State {
    ID3D12Device* dev = nullptr;
    bool tried = false, ok = false, rates4x4 = false;
    UINT tile = 16;
    ID3D12CommandQueue* queue = nullptr;
} g12;
std::mutex g12_mx;
std::mutex g12_rtv_mx;
std::unordered_map<SIZE_T, RtInfo> g12_rtv;
std::unordered_map<ID3D12GraphicsCommandList*, ListInfo> g12_lists;

using CreateRTV12 = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using OMSetRT12 = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                            const D3D12_CPU_DESCRIPTOR_HANDLE*);
using BeginRP12 = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const void*, const void*, int);
CreateRTV12 r_create_rtv = nullptr;
OMSetRT12 r_om12 = nullptr;
BeginRP12 r_begin_rp = nullptr;
SetRate12 r_rate12 = nullptr;
SetRateImage12 r_rate_image12 = nullptr;

// The game (or a VR mod in it - vrframework mods, Northlight / other engines with a VRS
// setting) sets shading rates itself: ours stands aside for the rest of the session and
// leaves its rates alone (two foveations fighting over one shading-rate image would
// undo each other). Resets to full rate (1x1, no image) are not "using VRS".
thread_local bool t_ours = false;
std::atomic<bool> g12_game_vrs{false};
void GameVrsCall(ID3D12GraphicsCommandList* list) {
    if (g12_game_vrs.load(std::memory_order_relaxed) || !g12.dev) return;
    ID3D12Device* d = nullptr;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&d))) || !d) return;
    d->Release(); // only compared
    if (d != g12.dev) return;
    if (!g12_game_vrs.exchange(true))
        Log("vrs: the game (or a mod in it) sets its own shading rates (variable rate shading) - game render foveation stands aside, "
            "its own stays as it is");
}
void STDMETHODCALLTYPE Hook_SetRate12(ID3D12GraphicsCommandList* self, int base, const int* combiners) {
    if (!t_ours && (base != 0 /* 1X1 */ || (combiners && (combiners[0] != 0 || combiners[1] != 0)))) GameVrsCall(self);
    r_rate12(self, base, combiners);
}
void STDMETHODCALLTYPE Hook_SetRateImage12(ID3D12GraphicsCommandList* self, ID3D12Resource* img) {
    if (!t_ours && img) GameVrsCall(self);
    r_rate_image12(self, img);
}

void STDMETHODCALLTYPE Hook_CreateRTV12(ID3D12Device* self, ID3D12Resource* res, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                        D3D12_CPU_DESCRIPTOR_HANDLE h) {
    r_create_rtv(self, res, desc, h);
    std::lock_guard<std::mutex> l(g12_rtv_mx);
    if (!res) { g12_rtv.erase(h.ptr); return; }
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) { g12_rtv.erase(h.ptr); return; }
    UINT mip = 0;
    if (desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D) mip = desc->Texture2D.MipSlice;
    if (desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) mip = desc->Texture2DArray.MipSlice;
    uint32_t first = 0, count = 0;
    if (desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) { first = desc->Texture2DArray.FirstArraySlice; count = desc->Texture2DArray.ArraySize; }
    if (desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY) { first = desc->Texture2DMSArray.FirstArraySlice; count = desc->Texture2DMSArray.ArraySize; }
    g12_rtv[h.ptr] = RtInfo{self, std::max(1u, (uint32_t)(d.Width >> mip)), std::max(1u, d.Height >> mip), d.DepthOrArraySize, first, count};
    if (g12_rtv.size() > 200000) g12_rtv.clear(); // never grows without bound
}

// The pattern texture for a render target size: made on our own queue without
// waiting for it (until it's there, the last pattern of that size is used), then
// left in SHADING_RATE_SOURCE. Old ones are released seconds after their last use.
struct Upload12 { ID3D12Resource* img; ID3D12Resource* up; ID3D12CommandAllocator* a; ID3D12GraphicsCommandList* list; };
struct Pat12 { ID3D12Resource* img; uint64_t used; };
std::map<Key, Pat12> g12_ready;
std::map<Key, Upload12> g12_pending;
std::map<uint64_t, ID3D12Resource*> g12_last; // (w, h, layout) -> the last pattern used
struct Old12 { ID3D12Resource* r; ULONGLONG at; };
std::vector<Old12> g12_retired;
ID3D12Fence* g12_fence = nullptr;
uint64_t g12_fence_value = 0, g12_uses = 0;
std::map<Key, uint64_t> g12_pending_value;

void Collect12() {
    const ULONGLONG now = GetTickCount64();
    const uint64_t done = g12_fence ? g12_fence->GetCompletedValue() : 0;
    for (auto p = g12_pending.begin(); p != g12_pending.end();) {
        if (g12_pending_value[p->first] <= done) {
            for (IUnknown* u : {(IUnknown*)p->second.up, (IUnknown*)p->second.list, (IUnknown*)p->second.a}) if (u) u->Release();
            g12_ready[p->first] = Pat12{p->second.img, ++g12_uses};
            g12_pending_value.erase(p->first);
            p = g12_pending.erase(p);
        } else ++p;
    }
    for (auto r = g12_retired.begin(); r != g12_retired.end();)
        if (now - r->at > 3000) { r->r->Release(); r = g12_retired.erase(r); } else ++r;
    while (g12_ready.size() > 64) {
        auto oldest = g12_ready.begin();
        for (auto v = g12_ready.begin(); v != g12_ready.end(); ++v) if (v->second.used < oldest->second.used) oldest = v;
        for (auto l = g12_last.begin(); l != g12_last.end();) if (l->second == oldest->second.img) l = g12_last.erase(l); else ++l;
        g12_retired.push_back({oldest->second.img, now});
        g12_ready.erase(oldest);
    }
}

bool Start12(const Key& k, Layout layout, const Settings& s) {
    const uint32_t tw = (k.w + g12.tile - 1) / g12.tile, th = (k.h + g12.tile - 1) / g12.tile;
    std::vector<uint8_t> lv = Pattern(tw, th, layout, s, k.gaze);
    for (auto& v : lv) v = v == 0 ? 0x0 /* 1X1 */ : v == 1 ? 0x5 /* 2X2 */ : v == 3 ? 0x4 /* 2X1 */ : !g12.rates4x4 ? 0x5 : v == 4 ? 0x6 /* 2X4 */ : 0xA /* 4X4 */;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = tw; td.Height = th; td.DepthOrArraySize = 1; td.MipLevels = 1; td.Format = DXGI_FORMAT_R8_UINT; td.SampleDesc.Count = 1;
    Upload12 u{};
    if (FAILED(g12.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&u.img))))
        return false;
    const UINT pitch = (tw + 255) & ~255u;
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (UINT64)pitch * th; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bool ok = SUCCEEDED(g12.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                         IID_PPV_ARGS(&u.up)));
    if (ok && !g12.queue) {
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
        ok = SUCCEEDED(g12.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g12.queue)));
    }
    if (ok && !g12_fence) ok = SUCCEEDED(g12.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g12_fence)));
    ok = ok && SUCCEEDED(g12.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&u.a))) &&
         SUCCEEDED(g12.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, u.a, nullptr, IID_PPV_ARGS(&u.list)));
    if (ok) {
        uint8_t* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (SUCCEEDED(u.up->Map(0, &none, (void**)&p)) && p) {
            for (uint32_t y = 0; y < th; ++y) memcpy(p + (size_t)y * pitch, lv.data() + (size_t)y * tw, tw);
            u.up->Unmap(0, nullptr);
        } else ok = false;
    }
    if (ok) {
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = u.img; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = u.up; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8_UINT, tw, th, 1, pitch};
        u.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = u.img;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = kShadingRateSource;
        u.list->ResourceBarrier(1, &b);
        ok = SUCCEEDED(u.list->Close());
    }
    if (!ok) {
        for (IUnknown* x : {(IUnknown*)u.img, (IUnknown*)u.up, (IUnknown*)u.list, (IUnknown*)u.a}) if (x) x->Release();
        return false;
    }
    ID3D12CommandList* lists[] = {u.list};
    g12.queue->ExecuteCommandLists(1, lists);
    g12.queue->Signal(g12_fence, ++g12_fence_value);
    g12_pending[k] = u;
    g12_pending_value[k] = g12_fence_value;
    if (!k.gaze)
        Log("vrs: D3D12 pattern for %ux%u render targets (%s, %ux%u tiles of %u px)", k.w, k.h,
            LayoutName(layout), tw, th, g12.tile);
    else NVR_LOG_ONCE("vrs: D3D12 patterns follow the eye tracker");
    return true;
}

ID3D12Resource* Image12(uint32_t w, uint32_t h, Layout layout) {
    const Settings& s = Runtime::Get().Current();
    const uint32_t gz = s.center == CenterMode::EyeTracking ? GazeKey() : 0;
    const Key k{w, h, (uint32_t)layout, SettingsGen(s), gz};
    const uint64_t wh = ((uint64_t)w << 34) | ((uint64_t)h << 4) | (uint64_t)layout;
    if (g_test) {
        if (!g12_ready.count(k)) {
            g12_ready[k] = Pat12{nullptr, 0};
            Log("vrs: (test) D3D12 pattern for %ux%u render targets, %ux%u tiles", w, h, (w + g12.tile - 1) / g12.tile, (h + g12.tile - 1) / g12.tile);
        }
        return nullptr;
    }
    Collect12();
    auto it = g12_ready.find(k);
    if (it != g12_ready.end()) {
        it->second.used = ++g12_uses;
        g12_last[wh] = it->second.img;
        return it->second.img;
    }
    if (!g12_pending.count(k) && g12_pending.size() < 4) Start12(k, layout, s);
    auto last = g12_last.find(wh);
    return last != g12_last.end() ? last->second : nullptr; // (none yet: no VRS for a frame or two)
}

void OnRT12(ID3D12GraphicsCommandList* list, SIZE_T rt0, bool has_rt) {
    if (!g12.ok) return;
    std::lock_guard<std::mutex> l(g12_mx);
    ListInfo& li = g12_lists[list];
    if (!li.dev) {
        list->GetDevice(IID_PPV_ARGS(&li.dev));
        if (li.dev) li.dev->Release(); // only compared
        ID3D12GraphicsCommandList* l5 = nullptr;
        if (SUCCEEDED(list->QueryInterface(kIID_List5, (void**)&l5)) && l5) { li.v5 = true; l5->Release(); }
        if (g12_lists.size() > 4096) { ListInfo keep = li; g12_lists.clear(); g12_lists[list] = keep; }
    }
    if (li.dev != g12.dev || (!li.v5 && !g_test)) return; // not the game's (our engine's lists use another device)
    if (g12_game_vrs.load(std::memory_order_relaxed)) { li.on = false; return; } // the game's own VRS: untouched
    struct Ours { Ours() { t_ours = true; } ~Ours() { t_ours = false; } } ours; // (our own calls below)
    Layout layout = kNone;
    uint32_t w = 0, h = 0;
    if (has_rt && Wanted()) {
        std::lock_guard<std::mutex> lr(g12_rtv_mx);
        auto it = g12_rtv.find(rt0);
        if (it != g12_rtv.end() && it->second.dev == g12.dev) {
            w = it->second.w; h = it->second.h;
            layout = Classify(w, h, it->second.array);
            if (it->second.count) layout = BySlice(layout, it->second.array, it->second.first, it->second.count, false); // (its rate image has one slice)
        }
    }
    void** vt = *(void***)list;
    if (layout == kNone) {
        if (li.on && !g_test) {
            ((SetRateImage12)vt[kSlotRSSetShadingRateImage])(list, nullptr);
            ((SetRate12)vt[kSlotRSSetShadingRate])(list, 0, nullptr);
        }
        li.on = false;
        return;
    }
    ID3D12Resource* img = Image12(w, h, layout);
    if (!img && !g_test) return;
    if (!g_test) {
        const int combiners[2] = {0 /* passthrough */, 3 /* max: the game's own coarser rates stay */};
        ((SetRate12)vt[kSlotRSSetShadingRate])(list, 0 /* 1X1 */, combiners);
        ((SetRateImage12)vt[kSlotRSSetShadingRateImage])(list, img);
    }
    li.on = true;
    ++g_applied;
}

void STDMETHODCALLTYPE Hook_OMSetRT12(ID3D12GraphicsCommandList* self, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
                                      const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    r_om12(self, n, rts, single, ds);
    OnRT12(self, n && rts ? rts[0].ptr : 0, n && rts);
}
void STDMETHODCALLTYPE Hook_BeginRP12(ID3D12GraphicsCommandList* self, UINT n, const void* rts, const void* ds, int flags) {
    r_begin_rp(self, n, rts, ds, flags);
    // D3D12_RENDER_PASS_RENDER_TARGET_DESC starts with the CPU descriptor handle
    OnRT12(self, n && rts ? ((const D3D12_CPU_DESCRIPTOR_HANDLE*)rts)->ptr : 0, n && rts);
}

} // namespace

void VrsSetEye(int eye, uint32_t w, uint32_t h, const FovTan& fov) {
    if (eye < 0 || eye > 1 || !w || !h) return;
    std::lock_guard<std::mutex> l(g_mx);
    g_eye[eye] = EyeInfo{w, h, fov, true};
}

uint64_t VrsAppliedCount() { return g_applied.load(); }

void VrsSetGaze(int eye, bool valid, float u, float v) {
    if (eye < 0 || eye > 1) return;
    std::lock_guard<std::mutex> l(g_mx);
    GazeInfo& g = g_gaze[eye];
    if (!valid) { g.qu = g.qv = -1; return; }
    const int qu = std::clamp((int)(u * kGazeSteps), 0, kGazeSteps - 1), qv = std::clamp((int)(v * kGazeSteps), 0, kGazeSteps - 1);
    // hysteresis: a gaze resting on a step boundary does not flip between two patterns
    if (g.qu >= 0) {
        const float cu = (g.qu + 0.5f) / kGazeSteps, cv = (g.qv + 0.5f) / kGazeSteps;
        if (std::fabs(u - cu) < 0.7f / kGazeSteps && std::fabs(v - cv) < 0.7f / kGazeSteps) { g.at = GetTickCount64(); return; }
    }
    g.qu = qu; g.qv = qv; g.at = GetTickCount64();
}

void VrsAttachD3D11(ID3D11Device* dev) {
    if (dev && g11.ok && dev == g11.dev) {
        std::lock_guard<std::mutex> l(g11_mx);
        HookTable11();
        return;
    }
    if (!dev || g11.tried) return;
    if (!Owner()) { NVR_LOG_ONCE("vrs: another " APP_NAME " module in this game does the game render foveation"); return; }
    if (!Runtime::Get().Current().vrs) return; // tried again once it is switched on
    std::lock_guard<std::mutex> l(g11_mx);
    if (g11.tried) return;
    g11.tried = true;
    HMODULE nv = LoadLibraryW(sizeof(void*) == 8 ? L"nvapi64.dll" : L"nvapi.dll");
    auto qi = nv ? (NvQI)GetProcAddress(nv, "nvapi_QueryInterface") : nullptr;
    auto init = qi ? (NvInit)qi(0x0150E828u) : nullptr;
    auto caps = qi ? (NvGetCaps)qi(0x52b1499au) : nullptr;
    g11.create = qi ? (NvCreateSrrv)qi(0x99ca2dffu) : nullptr;
    g11.set_view = qi ? (NvSetSrrv)qi(0x1b0c2f83u) : nullptr;
    g11.set_rates = qi ? (NvSetRates)qi(0x34f7938fu) : nullptr;
    const int ir = init ? init() : -1;
    if (!init || !caps || !g11.create || !g11.set_view || !g11.set_rates || ir != 0) {
        Log("vrs: D3D11 game render foveation needs an NVIDIA GPU (NVAPI%s) - off",
            !nv ? " not found" : !qi ? " without its interface" : !(caps && g11.create && g11.set_view && g11.set_rates) ? " without VRS" : " did not start");
        return;
    }
    NvCaps c{};
    if (caps(dev, (uint32_t)(sizeof(NvCaps) | (2u << 16)), &c) != 0 || !(c.bits & 2u)) {
        Log("vrs: this GPU has no variable rate shading (NVIDIA RTX / GTX 16 needed) - game render foveation off");
        return;
    }
    g11.dev = dev;
    dev->GetImmediateContext(&g11.imm);
    if (!g11.imm) return;
    if (FAILED(g11.imm->QueryInterface(IID_PPV_ARGS(&g11.mt)))) g11.mt = nullptr;
    g11.imm->Release(); // the device keeps it
    g11.ok = HookTable11();
    Log("vrs: D3D11 game render foveation ready (NVIDIA VRS)");
}

void VrsWatchD3D12(ID3D12Device* dev) {
    static std::mutex mx;
    std::lock_guard<std::mutex> l(mx);
    ID3D12Device* own = nullptr;
    if (!dev) { // (Direct3D 12 has one device per GPU in a process: this is the game's, if it has made it already)
        HMODULE d3d = GetModuleHandleW(L"d3d12.dll");
        auto create = d3d ? (HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**))GetProcAddress(d3d, "D3D12CreateDevice") : nullptr;
        if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&own))) || !own) return;
        dev = own;
    }
    PatchSlot(*(void***)dev, kSlotCreateRTV, (void*)&Hook_CreateRTV12, &r_create_rtv);
    if (own) own->Release();
}

void VrsAttachD3D12(ID3D12Device* dev) {
    if (!dev || g12.tried) return;
    if (!Owner()) { NVR_LOG_ONCE("vrs: another " APP_NAME " module in this game does the game render foveation"); return; }
    if (!Runtime::Get().Current().vrs) return;
    std::lock_guard<std::mutex> l(g12_mx);
    if (g12.tried) return;
    g12.tried = true;
    g_test = TestMode();
    Options6 o{};
    const bool have = SUCCEEDED(dev->CheckFeatureSupport(kFeatureOptions6, &o, sizeof o));
    if (!g_test && (!have || o.tier < 2 || !o.tile)) {
        Log("vrs: this GPU has no D3D12 variable rate shading tier 2 - game render foveation off");
        return;
    }
    g12.dev = dev;
    g12.tile = o.tile ? o.tile : 16;
    g12.rates4x4 = o.additional_rates != FALSE;
    // the device's CreateRenderTargetView, and the command lists' OMSetRenderTargets / BeginRenderPass (shared vtables)
    VrsWatchD3D12(dev);
    ID3D12CommandAllocator* a = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    if (SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))) &&
        SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, nullptr, IID_PPV_ARGS(&list)))) {
        void** vt = *(void***)list;
        PatchSlot(vt, kSlotOMSetRT, (void*)&Hook_OMSetRT12, &r_om12);
        ID3D12GraphicsCommandList* l4 = nullptr;
        if (SUCCEEDED(list->QueryInterface(kIID_List4, (void**)&l4)) && l4) {
            PatchSlot(vt, kSlotBeginRenderPass, (void*)&Hook_BeginRP12, &r_begin_rp);
            l4->Release();
        }
        ID3D12GraphicsCommandList* l5 = nullptr;
        if (SUCCEEDED(list->QueryInterface(kIID_List5, (void**)&l5)) && l5) { // to see the game's own VRS
            PatchSlot(vt, kSlotRSSetShadingRate, (void*)&Hook_SetRate12, &r_rate12);
            PatchSlot(vt, kSlotRSSetShadingRateImage, (void*)&Hook_SetRateImage12, &r_rate_image12);
            l5->Release();
        }
        list->Close();
    }
    if (list) list->Release();
    if (a) a->Release();
    g12.ok = r_create_rtv && r_om12;
    Log("vrs: D3D12 game render foveation ready (tier %d, %u px tiles%s)%s", o.tier, g12.tile, g12.rates4x4 ? ", 4x4" : "",
        g_test ? " [test: decisions only]" : "");
}

} // namespace nvr
