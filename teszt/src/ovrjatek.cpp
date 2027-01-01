// SteamVR-es (OpenVR) probajatek: egy kepet mozgat, es szemenkent beadja
#include <windows.h>
#include <d3d11.h>
#include <cstdio>
#include <cstdint>
#include <vector>
#include <string>
#include <algorithm>
struct Tex { void* handle; int type; int cs; };
int main(int c, char** a) {
    setvbuf(stdout, nullptr, _IONBF, 0); const double secs = atof(a[2]); FILE* f = fopen(a[1], "rb"); int pw, ph; fscanf(f, "P6 %d %d 255", &pw, &ph); fgetc(f); std::vector<uint8_t> rgb((size_t)pw * ph * 3), px((size_t)pw * ph * 4, 255); fread(rgb.data(), 1, rgb.size(), f); fclose(f); for (size_t i = 0; i < (size_t)pw * ph; ++i) memcpy(&px[i * 4], &rgb[i * 3], 3);
    ID3D11Device* dev; ID3D11DeviceContext* ctx; if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) return 4;
    HMODULE m = LoadLibraryA("openvr_api.dll"); auto ggi = (void* (*)(const char*, int*))GetProcAddress(m, "VR_GetGenericInterface"); if (!ggi) return 3; Sleep(c > 4 ? atoi(a[4]) : 1500); // (a jatek tolt)
    int e = 0; void* sys = ggi("IVRSystem_019", &e); void* comp = ggi("IVRCompositor_028", &e); auto vt = [](void* o) { return *(void***)o; };
    uint32_t W = 0, H = 0; ((void (*)(void*, uint32_t*, uint32_t*))vt(sys)[0])(sys, &W, &H); W = std::min<uint32_t>(W, pw); H = std::min<uint32_t>(H, ph); printf("a jatek ennyit rajzol: %ux%u\n", W, H);
    D3D11_TEXTURE2D_DESC d{}; d.Width = pw; d.Height = ph; d.MipLevels = d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; d.SampleDesc.Count = 1; d.BindFlags = D3D11_BIND_SHADER_RESOURCE; D3D11_SUBRESOURCE_DATA sd{px.data(), (UINT)pw * 4, 0}; ID3D11Texture2D* src; dev->CreateTexture2D(&d, &sd, &src);
    d.Width = W; d.Height = H; d.BindFlags |= D3D11_BIND_RENDER_TARGET; ID3D11Texture2D* et[2]; for (auto*& t : et) dev->CreateTexture2D(&d, nullptr, &t);
    auto* ment = (int*)GetProcAddress(m, "g_ment"); auto* sub = (int*)GetProcAddress(m, "g_submit"); auto* kap = (int*)GetProcAddress(m, "g_kapott"); strcpy((char*)GetProcAddress(m, "g_fajl"), a[3]);
    alignas(16) static char poses[64 * 80]; const ULONGLONG t0 = GetTickCount64(); ULONGLONG t1 = 0; int fr = 0, fr1 = 0, s1 = 0, off = 0; bool kert = false;
    while (GetTickCount64() - t0 < secs * 1000) {
        ((int (*)(void*, void*, uint32_t, void*, uint32_t))vt(comp)[2])(comp, poses, 1, nullptr, 0); if (!kert) off = (fr * 2) % (pw - W + 1); D3D11_BOX b{(UINT)off, 0, 0, (UINT)off + W, H, 1}; for (int i = 0; i < 2; ++i) ctx->CopySubresourceRegion(et[i], 0, 0, 0, 0, src, 0, &b);
        for (int i = 0; i < 2; ++i) { Tex t{et[i], 0, 0}; ((int (*)(void*, int, const void*, const void*, int))vt(comp)[5])(comp, i, &t, nullptr, 0); } ctx->Flush(); ++fr;
        if (!t1 && GetTickCount64() - t0 > secs * 1000 - 2500) { t1 = GetTickCount64(); fr1 = fr; s1 = sub[0]; } if (!kert && GetTickCount64() - t0 > secs * 1000 - 700) { kert = true; } if (kert && !*ment && GetTickCount64() - t0 > secs * 1000 - 300) { *ment = 1; }
    }
    const double s = (GetTickCount64() - t1) / 1000.0; printf("valodi %.1f fps, a headset %.1f kepet kap, eltolas %d, utolso kep %dx%d fmt %d flags %d, a horog %s\n", (fr - fr1) / s, (sub[0] - s1) / s, off, kap[0], kap[1], kap[2], kap[3], GetModuleHandleA("PSVR2Clarity_Hook.dll") ? "BENT van" : "nincs bent"); return 0;
}
