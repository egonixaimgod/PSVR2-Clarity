// Neural Rendering VR - GPL-3.0-or-later
//
// OpenGL bridge (OpenVR TextureType_OpenGL, OpenXR XR_KHR_opengl_enable).
//
// OpenGL cannot open the engine's D3D12 textures directly. Per GL context
// PSVR2 Clarity creates a small D3D11 device on the same GPU and shares one D3D11
// texture per eye with GL through WGL_NV_DX_interop2. Each frame:
//   1. GL blits the eye image into that texture, flipped to top-down rows
//      (GL rows are bottom-up; DLSS-NR and the foveation work top-down);
//   2. the D3D11 bridge runs the engine on it, exactly as for a D3D11 game;
//   3. GL blits the result back (flipped again).
// Locking an interop object orders GL after the D3D11 work queued before it,
// which includes the GPU-side wait for the engine.
//
// The game's GL state that the blits touch is saved and restored. Anything
// missing (no current context, no interop extension, no ID3D11Device5) means
// the frame passes through untouched.
#include "bridge.hpp"
#include "../common/log.hpp"
#include <d3d11.h>
#include <dxgi.h>
#include <algorithm>
#include <map>
#include <type_traits>
#include <mutex>

namespace nvr {

namespace {

// ---- GL / WGL entry points (loaded from the game's own opengl32.dll) --------
typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;

constexpr GLenum GL_TEXTURE_2D = 0x0DE1, GL_TEXTURE_2D_ARRAY = 0x8C1A, GL_TEXTURE_WIDTH = 0x1000,
                 GL_TEXTURE_HEIGHT = 0x1001, GL_TEXTURE_INTERNAL_FORMAT = 0x1003, GL_TEXTURE_BINDING_2D = 0x8069,
                 GL_TEXTURE_BINDING_2D_ARRAY = 0x8C1D, GL_READ_FRAMEBUFFER = 0x8CA8, GL_DRAW_FRAMEBUFFER = 0x8CA9,
                 GL_READ_FRAMEBUFFER_BINDING = 0x8CAA, GL_DRAW_FRAMEBUFFER_BINDING = 0x8CA6,
                 GL_COLOR_ATTACHMENT0 = 0x8CE0, GL_FRAMEBUFFER_COMPLETE = 0x8CD5, GL_COLOR_BUFFER_BIT = 0x4000,
                 GL_NEAREST = 0x2600, GL_SCISSOR_TEST = 0x0C11, GL_FRAMEBUFFER_SRGB = 0x8DB9,
                 GL_RASTERIZER_DISCARD = 0x8C89, GL_COLOR_WRITEMASK = 0x0C23, GL_VENDOR = 0x1F00,
                 GL_READ_BUFFER = 0x0C02, GL_DRAW_BUFFER0 = 0x8825;
constexpr GLenum GL_RGBA8 = 0x8058, GL_SRGB8_ALPHA8 = 0x8C43, GL_RGBA16F = 0x881A, GL_RGBA32F = 0x8814,
                 GL_RGB10_A2 = 0x8059, GL_R11F_G11F_B10F = 0x8C3A, GL_RGB16F = 0x881B, GL_SRGB8 = 0x8C41;
constexpr GLenum WGL_ACCESS_READ_WRITE_NV = 0x0001;

struct Gl {
    bool ok = false;
    void(WINAPI* GetIntegerv)(GLenum, GLint*) = nullptr;
    void(WINAPI* GetBooleanv)(GLenum, GLboolean*) = nullptr;
    GLboolean(WINAPI* IsEnabled)(GLenum) = nullptr;
    void(WINAPI* Enable)(GLenum) = nullptr;
    void(WINAPI* Disable)(GLenum) = nullptr;
    void(WINAPI* ColorMask)(GLboolean, GLboolean, GLboolean, GLboolean) = nullptr;
    void(WINAPI* BindTexture)(GLenum, GLuint) = nullptr;
    void(WINAPI* GetTexLevelParameteriv)(GLenum, GLint, GLenum, GLint*) = nullptr;
    void(WINAPI* GenTextures)(GLsizei, GLuint*) = nullptr;
    void(WINAPI* ReadBuffer)(GLenum) = nullptr;
    const unsigned char*(WINAPI* GetString)(GLenum) = nullptr;
    PROC(WINAPI* GetProcAddress)(LPCSTR) = nullptr;
    HGLRC(WINAPI* GetCurrentContext)() = nullptr;
    // GL 3.0+ (wglGetProcAddress)
    void(WINAPI* GenFramebuffers)(GLsizei, GLuint*) = nullptr;
    void(WINAPI* BindFramebuffer)(GLenum, GLuint) = nullptr;
    void(WINAPI* FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint) = nullptr;
    void(WINAPI* FramebufferTextureLayer)(GLenum, GLenum, GLuint, GLint, GLint) = nullptr;
    GLenum(WINAPI* CheckFramebufferStatus)(GLenum) = nullptr;
    void(WINAPI* BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum) = nullptr;
    void(WINAPI* DrawBuffers)(GLsizei, const GLenum*) = nullptr;
    // WGL_NV_DX_interop2
    HANDLE(WINAPI* DXOpenDeviceNV)(void*) = nullptr;
    HANDLE(WINAPI* DXRegisterObjectNV)(HANDLE, void*, GLuint, GLenum, GLenum) = nullptr;
    BOOL(WINAPI* DXUnregisterObjectNV)(HANDLE, HANDLE) = nullptr;
    BOOL(WINAPI* DXLockObjectsNV)(HANDLE, GLint, HANDLE*) = nullptr;
    BOOL(WINAPI* DXUnlockObjectsNV)(HANDLE, GLint, HANDLE*) = nullptr;
};

template <class F>
void Load(HMODULE m, const char* n, F& out) { out = (F)GetProcAddress(m, n); }

struct GlEye {
    ID3D11Texture2D* tex = nullptr;
    GLuint name = 0;
    HANDLE interop = nullptr;
    uint32_t w = 0, h = 0;
    bool fp = false;
};

struct GlCtx {
    Gl gl;
    bool failed = false;
    ID3D11Device* dev = nullptr;
    HANDLE interop_dev = nullptr;
    GLuint fbo[2] = {};
    std::map<uint64_t, GlEye> eyes;
};

std::mutex g_mutex;
std::map<HGLRC, GlCtx> g_ctx;

bool LoadGl(Gl& g) {
    HMODULE m = GetModuleHandleW(L"opengl32.dll");
    if (!m) return false;
    Load(m, "glGetIntegerv", g.GetIntegerv);
    Load(m, "glGetBooleanv", g.GetBooleanv);
    Load(m, "glIsEnabled", g.IsEnabled);
    Load(m, "glEnable", g.Enable);
    Load(m, "glDisable", g.Disable);
    Load(m, "glColorMask", g.ColorMask);
    Load(m, "glBindTexture", g.BindTexture);
    Load(m, "glGetTexLevelParameteriv", g.GetTexLevelParameteriv);
    Load(m, "glGenTextures", g.GenTextures);
    Load(m, "glReadBuffer", g.ReadBuffer);
    Load(m, "glGetString", g.GetString);
    Load(m, "wglGetProcAddress", g.GetProcAddress);
    Load(m, "wglGetCurrentContext", g.GetCurrentContext);
    if (!g.GetIntegerv || !g.GetProcAddress || !g.GetCurrentContext || !g.BindTexture || !g.GetTexLevelParameteriv ||
        !g.IsEnabled || !g.Enable || !g.Disable || !g.ColorMask || !g.GenTextures)
        return false;
    auto ext = [&](const char* n, auto& out) { out = (std::remove_reference_t<decltype(out)>)g.GetProcAddress(n); };
    ext("glGenFramebuffers", g.GenFramebuffers);
    ext("glBindFramebuffer", g.BindFramebuffer);
    ext("glFramebufferTexture2D", g.FramebufferTexture2D);
    ext("glFramebufferTextureLayer", g.FramebufferTextureLayer);
    ext("glCheckFramebufferStatus", g.CheckFramebufferStatus);
    ext("glBlitFramebuffer", g.BlitFramebuffer);
    ext("glDrawBuffers", g.DrawBuffers);
    ext("wglDXOpenDeviceNV", g.DXOpenDeviceNV);
    ext("wglDXRegisterObjectNV", g.DXRegisterObjectNV);
    ext("wglDXUnregisterObjectNV", g.DXUnregisterObjectNV);
    ext("wglDXLockObjectsNV", g.DXLockObjectsNV);
    ext("wglDXUnlockObjectsNV", g.DXUnlockObjectsNV);
    g.ok = g.GenFramebuffers && g.BindFramebuffer && g.FramebufferTexture2D && g.CheckFramebufferStatus &&
           g.BlitFramebuffer && g.DXOpenDeviceNV && g.DXRegisterObjectNV && g.DXLockObjectsNV && g.DXUnlockObjectsNV;
    return g.ok;
}

ID3D11Device* CreateDevice() {
    LUID luid{};
    if (!DefaultAdapterLuid(luid)) return nullptr;
    // loaded at run time, like the other bridges: no import on d3d11/dxgi
    HMODULE dxgi = LoadLibraryW(L"dxgi.dll"), d3d11 = LoadLibraryW(L"d3d11.dll");
    auto create_factory = dxgi ? (HRESULT(WINAPI*)(REFIID, void**))GetProcAddress(dxgi, "CreateDXGIFactory1") : nullptr;
    auto create_device = d3d11 ? (PFN_D3D11_CREATE_DEVICE)GetProcAddress(d3d11, "D3D11CreateDevice") : nullptr;
    if (!create_factory || !create_device) return nullptr;
    IDXGIFactory1* f = nullptr;
    if (FAILED(create_factory(IID_PPV_ARGS(&f)))) return nullptr;
    IDXGIAdapter1* chosen = nullptr;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* a = nullptr;
        if (f->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if (!chosen && memcmp(&d.AdapterLuid, &luid, sizeof luid) == 0) chosen = a;
        else a->Release();
    }
    f->Release();
    ID3D11Device* dev = nullptr;
    D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = create_device(chosen, chosen ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fl, 2,
                                   D3D11_SDK_VERSION, &dev, nullptr, nullptr);
    if (chosen) chosen->Release();
    return SUCCEEDED(hr) ? dev : nullptr;
}

GlCtx* GetCtx(HGLRC rc, const Gl& probe) {
    auto it = g_ctx.find(rc);
    if (it != g_ctx.end()) return it->second.failed ? nullptr : &it->second;
    GlCtx& c = g_ctx[rc];
    c.gl = probe;
    c.failed = true;
    if (!c.gl.ok) { Log("opengl: WGL_NV_DX_interop2 / framebuffer objects unavailable - OpenGL eyes are not processed"); return nullptr; }
    c.dev = CreateDevice();
    if (!c.dev) { Log("opengl: no D3D11 device for interop"); return nullptr; }
    c.interop_dev = c.gl.DXOpenDeviceNV(c.dev);
    if (!c.interop_dev) { Log("opengl: wglDXOpenDeviceNV failed (%lu)", GetLastError()); return nullptr; }
    c.gl.GenFramebuffers(2, c.fbo);
    c.failed = false;
    const unsigned char* vendor = c.gl.GetString ? c.gl.GetString(GL_VENDOR) : nullptr;
    Log("opengl: interop ready (%s)", vendor ? (const char*)vendor : "?");
    return &c;
}

bool IsFloat(GLint f) { return f == (GLint)GL_RGBA16F || f == (GLint)GL_RGBA32F || f == (GLint)GL_R11F_G11F_B10F || f == (GLint)GL_RGB16F; }

// Saves and restores the GL state the blits change.
struct GlState {
    const Gl& g;
    GLint rfb = 0, dfb = 0, tex2d = 0, tex2da = 0, read_buf = 0, draw_buf = 0;
    GLboolean scissor = 0, srgb = 0, discard = 0, mask[4] = {1, 1, 1, 1};
    explicit GlState(const Gl& gl) : g(gl) {
        g.GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rfb);
        g.GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &dfb);
        g.GetIntegerv(GL_TEXTURE_BINDING_2D, &tex2d);
        g.GetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &tex2da);
        scissor = g.IsEnabled(GL_SCISSOR_TEST);
        srgb = g.IsEnabled(GL_FRAMEBUFFER_SRGB);
        discard = g.IsEnabled(GL_RASTERIZER_DISCARD);
        if (g.GetBooleanv) g.GetBooleanv(GL_COLOR_WRITEMASK, mask);
    }
    void Neutral() {
        g.Disable(GL_SCISSOR_TEST);
        g.Disable(GL_FRAMEBUFFER_SRGB); // raw copy of the stored values
        g.Disable(GL_RASTERIZER_DISCARD);
        g.ColorMask(1, 1, 1, 1);
    }
    ~GlState() {
        g.BindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)rfb);
        g.BindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)dfb);
        g.BindTexture(GL_TEXTURE_2D, (GLuint)tex2d);
        g.BindTexture(GL_TEXTURE_2D_ARRAY, (GLuint)tex2da);
        (scissor ? g.Enable : g.Disable)(GL_SCISSOR_TEST);
        (srgb ? g.Enable : g.Disable)(GL_FRAMEBUFFER_SRGB);
        (discard ? g.Enable : g.Disable)(GL_RASTERIZER_DISCARD);
        g.ColorMask(mask[0], mask[1], mask[2], mask[3]);
    }
};

void Attach(const Gl& g, GLenum fb, GLuint tex, GLenum target, uint32_t layer) {
    if (target == GL_TEXTURE_2D_ARRAY && g.FramebufferTextureLayer)
        g.FramebufferTextureLayer(fb, GL_COLOR_ATTACHMENT0, tex, 0, (GLint)layer);
    else
        g.FramebufferTexture2D(fb, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
}

} // namespace

ID3D11Device* CreateOwnD3D11Device() { return CreateDevice(); }

bool ProcessEyeGL(uint32_t texture, uint32_t target, uint32_t layer, int64_t gl_format, float u0, float u1,
                  const Viewport* rect_gl, EyeInput& in) {
    std::lock_guard<std::mutex> l(g_mutex);
    // WGL extension entry points are the driver's, the same for every context
    // of this process: resolve once, while a context is current.
    static Gl probe;
    static bool loaded = false;
    if (!loaded) {
        HMODULE m = GetModuleHandleW(L"opengl32.dll");
        auto cur = m ? (HGLRC(WINAPI*)())GetProcAddress(m, "wglGetCurrentContext") : nullptr;
        if (!cur || !cur()) { NVR_LOG_ONCE("opengl: no current GL context at submit - not processed"); return false; }
        LoadGl(probe);
        loaded = true;
    }
    HGLRC rc = probe.GetCurrentContext ? probe.GetCurrentContext() : nullptr;
    if (!rc || !texture) { NVR_LOG_ONCE("opengl: no current GL context at submit - not processed"); return false; }
    GlCtx* c = GetCtx(rc, probe);
    if (!c) return false;
    const Gl& g = c->gl;
    GlState saved(g);
    if (target != GL_TEXTURE_2D_ARRAY) target = GL_TEXTURE_2D;

    // size and format of the game's texture
    g.BindTexture(target, texture);
    GLint W = 0, H = 0, fmt = (GLint)gl_format;
    g.GetTexLevelParameteriv(target, 0, GL_TEXTURE_WIDTH, &W);
    g.GetTexLevelParameteriv(target, 0, GL_TEXTURE_HEIGHT, &H);
    if (!fmt) g.GetTexLevelParameteriv(target, 0, GL_TEXTURE_INTERNAL_FORMAT, &fmt);
    if (W < 64 || H < 64) return false;
    const bool fp = IsFloat(fmt);
    // eye area in the top-down shared texture
    Viewport vp_top_down;
    if (rect_gl && rect_gl->w && rect_gl->h) {
        vp_top_down = *rect_gl;
        if (rect_gl->y + rect_gl->h > (uint32_t)H) return false;
        vp_top_down.y = (uint32_t)H - (rect_gl->y + rect_gl->h);
    } else {
        u0 = std::clamp(std::min(u0, u1), 0.f, 1.f);
        u1 = std::clamp(std::max(u0, u1), 0.f, 1.f);
        vp_top_down.x = (uint32_t)(u0 * W + 0.5f);
        vp_top_down.w = (uint32_t)((u1 - u0) * W + 0.5f);
        vp_top_down.y = 0;
        vp_top_down.h = (uint32_t)H;
    }

    // the shared eye texture (whole eye, top-down)
    const uint64_t key = ((uint64_t)texture << 20) ^ ((uint64_t)layer << 8) ^ (uint64_t)in.eye;
    GlEye& e = c->eyes[key];
    if (!e.tex || e.w != (uint32_t)W || e.h != (uint32_t)H || e.fp != fp) {
        if (e.interop) g.DXUnregisterObjectNV(c->interop_dev, e.interop);
        if (e.tex) e.tex->Release();
        e = GlEye{};
        D3D11_TEXTURE2D_DESC d{};
        d.Width = (UINT)W;
        d.Height = (UINT)H;
        d.MipLevels = d.ArraySize = 1;
        d.Format = fp ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(c->dev->CreateTexture2D(&d, nullptr, &e.tex))) { e = GlEye{}; return false; }
        g.GenTextures(1, &e.name);
        e.interop = g.DXRegisterObjectNV(c->interop_dev, e.tex, e.name, GL_TEXTURE_2D, WGL_ACCESS_READ_WRITE_NV);
        if (!e.interop) {
            Log("opengl: wglDXRegisterObjectNV failed (%lu)", GetLastError());
            e.tex->Release();
            e = GlEye{};
            return false;
        }
        e.w = (uint32_t)W;
        e.h = (uint32_t)H;
        e.fp = fp;
    }

    // format seen by the engine
    if (in.format == PixelFormat::Unknown) in.format = fp ? PixelFormat::RGBA16F : PixelFormat::RGBA8;
    if (fmt == (GLint)GL_SRGB8_ALPHA8 || fmt == (GLint)GL_SRGB8) in.encoded = true;
    if (fp) in.encoded = false; // float images hold linear light

    auto blit = [&](GLuint src, GLenum src_target, uint32_t src_layer, GLuint dst, GLenum dst_target, uint32_t dst_layer) {
        saved.Neutral();
        g.BindFramebuffer(GL_READ_FRAMEBUFFER, c->fbo[0]);
        Attach(g, GL_READ_FRAMEBUFFER, src, src_target, src_layer);
        if (g.ReadBuffer) g.ReadBuffer(GL_COLOR_ATTACHMENT0);
        g.BindFramebuffer(GL_DRAW_FRAMEBUFFER, c->fbo[1]);
        Attach(g, GL_DRAW_FRAMEBUFFER, dst, dst_target, dst_layer);
        if (g.DrawBuffers) { GLenum b = GL_COLOR_ATTACHMENT0; g.DrawBuffers(1, &b); }
        if (g.CheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE ||
            g.CheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            return false;
        // vertical flip: GL rows are bottom-up, the shared texture is top-down
        g.BlitFramebuffer(0, 0, W, H, 0, H, W, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        return true;
    };

    HANDLE obj = e.interop;
    if (!g.DXLockObjectsNV(c->interop_dev, 1, &obj)) return false;
    bool ok = blit(texture, target, layer, e.name, GL_TEXTURE_2D, 0);
    g.DXUnlockObjectsNV(c->interop_dev, 1, &obj);
    if (!ok) { NVR_LOG_ONCE("opengl: framebuffer for the eye texture is incomplete - not processed"); return false; }

    ok = ProcessEyeD3D11(c->dev, e.tex, 0, vp_top_down, in);
    if (!ok) return false;
    ID3D11DeviceContext* ctx = nullptr;
    c->dev->GetImmediateContext(&ctx);
    if (ctx) { ctx->Flush(); ctx->Release(); }

    if (!g.DXLockObjectsNV(c->interop_dev, 1, &obj)) return false; // waits for the D3D11 work above
    ok = blit(e.name, GL_TEXTURE_2D, 0, texture, target, layer);
    g.DXUnlockObjectsNV(c->interop_dev, 1, &obj);
    return ok;
}

} // namespace nvr
