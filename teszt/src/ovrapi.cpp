// hamis SteamVR: a headset utemere var, es elteszi, mi erkezik a szemekbe
#include <initializer_list>
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <utility>
struct M34 { float m[3][4]; };
struct Pose { M34 mat; float v[3], av[3]; int result; bool valid, connected; };
struct Tex { void* handle; int type; int cs; };
extern "C" __declspec(dllexport) int g_ment = 0; extern "C" __declspec(dllexport) int g_submit[2] = {}; extern "C" __declspec(dllexport) char g_fajl[260] = {}; extern "C" __declspec(dllexport) int g_kert[2] = {4096, 4176}; extern "C" __declspec(dllexport) int g_kapott[4] = {};
static double qf() { static double f = [] { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return (double)q.QuadPart; }(); return f; }
static double now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart / qf(); }
static int STP(void*, int) { return 0; } static int GTP(void*) { return 1; }
static double kov = 0;
static int WGP(void*, Pose* r, uint32_t n, Pose* g, uint32_t gn) { const double T = 1 / 120.0; double t = now(); if (t > kov) kov = t + T - std::fmod(t, T); while (now() < kov) Sleep(0); kov += T;
    for (Pose* p : {r, g}) if (p && (p == r ? n : gn)) { memset(p, 0, sizeof *p); p->mat = M34{{{1, 0, 0, 0}, {0, 1, 0, 1.6f}, {0, 0, 1, 0}}}; p->valid = p->connected = true; p->result = 200; } return 0; }
static int LP(void*, Pose* r, uint32_t n, Pose* g, uint32_t gn) { for (Pose* p : {r, g}) if (p && (p == r ? n : gn)) { memset(p, 0, sizeof *p); p->mat = M34{{{1, 0, 0, 0}, {0, 1, 0, 1.6f}, {0, 0, 1, 0}}}; p->valid = p->connected = true; p->result = 200; } return 0; }
static int LPI(void*, uint32_t, Pose* a, Pose* b) { return LP(nullptr, a, 1, b, 1); }
struct T12 { ID3D12Resource* r; ID3D12CommandQueue* q; uint32_t node; };
static void Ment12(const T12* x) {
    ID3D12Device* dev; x->r->GetDevice(IID_PPV_ARGS(&dev)); D3D12_RESOURCE_DESC d = x->r->GetDesc(); D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; UINT64 tot; dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &tot);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK}; D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, tot, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR}; ID3D12Resource* rb; dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb));
    ID3D12CommandAllocator* a; dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)); ID3D12GraphicsCommandList* l; dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, nullptr, IID_PPV_ARGS(&l));
    D3D12_RESOURCE_BARRIER br{}; br.Transition = {x->r, 0xffffffff, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE}; l->ResourceBarrier(1, &br); D3D12_TEXTURE_COPY_LOCATION s{x->r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, e{rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}; e.PlacedFootprint = fp; l->CopyTextureRegion(&e, 0, 0, 0, &s, nullptr); std::swap(br.Transition.StateBefore, br.Transition.StateAfter); l->ResourceBarrier(1, &br); l->Close();
    ID3D12CommandList* ls[] = {l}; x->q->ExecuteCommandLists(1, ls); ID3D12Fence* f; dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)); x->q->Signal(f, 1); while (f->GetCompletedValue() < 1) Sleep(1);
    unsigned char* m; rb->Map(0, nullptr, (void**)&m); const UINT W = (UINT)d.Width, H = d.Height; if (FILE* o = fopen(g_fajl, "wb")) { fprintf(o, "P6\n%u %u\n255\n", W, H); auto* row = new unsigned char[W * 3]; for (UINT y = 0; y < H; ++y) { for (UINT i = 0; i < W; ++i) memcpy(row + i * 3, m + (size_t)y * fp.Footprint.RowPitch + i * 4, 3); fwrite(row, 1, W * 3, o); } delete[] row; fclose(o); }
}
static int Sub(void*, int eye, const Tex* t, const float* b, int flags) {
    if (t && t->type == 4) { ++g_submit[eye & 1]; auto* x = (T12*)t->handle; auto d = x->r->GetDesc(); g_kapott[0] = (int)d.Width; g_kapott[1] = d.Height; g_kapott[2] = d.Format; g_kapott[3] = flags; if (g_ment == eye + 1) { g_ment = 0; Ment12(x); } return 0; }
    ++g_submit[eye & 1]; if (!t || !t->handle || t->type != 0) return 0; auto* x = (ID3D11Texture2D*)t->handle; D3D11_TEXTURE2D_DESC d; x->GetDesc(&d); g_kapott[0] = d.Width; g_kapott[1] = d.Height; g_kapott[2] = d.Format; g_kapott[3] = flags;
    if (g_ment == eye + 1) { g_ment = 0; ID3D11Device* dev; x->GetDevice(&dev); ID3D11DeviceContext* c; dev->GetImmediateContext(&c); D3D11_TEXTURE2D_DESC s = d; s.Usage = D3D11_USAGE_STAGING; s.BindFlags = 0; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ; s.MiscFlags = 0; s.ArraySize = 1; s.MipLevels = 1; ID3D11Texture2D* st = nullptr; dev->CreateTexture2D(&s, nullptr, &st);
        if (st) { c->CopySubresourceRegion(st, 0, 0, 0, 0, x, 0, nullptr); D3D11_MAPPED_SUBRESOURCE m; if (SUCCEEDED(c->Map(st, 0, D3D11_MAP_READ, 0, &m))) { float u0 = b ? b[0] : 0, v0 = b ? b[1] : 0, u1 = b ? b[2] : 1, v1 = b ? b[3] : 1; UINT X = (UINT)(u0 * d.Width + .5f), Y = (UINT)(v0 * d.Height + .5f), W = (UINT)((u1 - u0) * d.Width + .5f), H = (UINT)((v1 - v0) * d.Height + .5f);
            if (FILE* f = fopen(g_fajl, "wb")) { fprintf(f, "P6\n%u %u\n255\n", W, H); auto* row = new unsigned char[W * 3]; for (UINT y = 0; y < H; ++y) { auto* p = (unsigned char*)m.pData + (y + Y) * m.RowPitch + X * 4; for (UINT i = 0; i < W; ++i) memcpy(row + i * 3, p + i * 4, 3); fwrite(row, 1, W * 3, f); } delete[] row; fclose(f); } c->Unmap(st, 0); } st->Release(); } c->Release(); dev->Release(); }
    return 0; }
static int Nop(void*) { return 0; }
static void* cvt[64]; static struct { void** vt; } comp = {cvt};
static void PR(void*, int eye, float* l, float* r, float* t, float* b) { *l = eye ? -1.24f : -1.39f; *r = eye ? 1.39f : 1.24f; *t = -1.34f; *b = 1.34f; }
static M34* E2H(void*, M34* o, int eye) { *o = M34{{{1, 0, 0, eye ? .032f : -.032f}, {0, 1, 0, 0}, {0, 0, 1, 0}}}; return o; }
static void RT(void*, uint32_t* w, uint32_t* h) { *w = 4832; *h = 4928; }
static void* svt[64]; static struct { void** vt; } sys = {svt};
extern "C" __declspec(dllexport) void* VR_GetGenericInterface(const char* v, int* err) {
    static bool kesz = [] { for (auto& p : cvt) p = (void*)&Nop; for (auto& p : svt) p = (void*)&Nop; cvt[0] = (void*)&STP; cvt[1] = (void*)&GTP; cvt[2] = (void*)&WGP; cvt[3] = (void*)&LP; cvt[4] = (void*)&LPI; cvt[5] = (void*)&Sub; svt[0] = (void*)&RT; svt[2] = (void*)&PR; svt[4] = (void*)&E2H; return true; }(); (void)kesz;
    if (err) *err = 0; if (!strcmp(v, "IVRCompositor_028")) return &comp; if (!strcmp(v, "IVRSystem_019")) return &sys; if (err) *err = 105; return nullptr; }
extern "C" __declspec(dllexport) void VR_ShutdownInternal() {}
extern "C" __declspec(dllexport) bool VR_IsInterfaceVersionValid(const char* v) { return !strcmp(v, "IVRCompositor_028") || !strcmp(v, "IVRSystem_019"); }
