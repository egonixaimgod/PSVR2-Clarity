// Neural Rendering VR - GPL-3.0-or-later
// Pixel-format mapping and adapter lookup, shared by 32- and 64-bit builds.
#include "engine_api.hpp"

namespace nvr {

// ---------------------------------------------------------------------------
// formats
// ---------------------------------------------------------------------------
DXGI_FORMAT ToDxgi(PixelFormat f) {
    switch (f) {
    case PixelFormat::RGBA8: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case PixelFormat::BGRA8: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case PixelFormat::RGB10A2: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case PixelFormat::RGBA16F: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case PixelFormat::RG11B10F: return DXGI_FORMAT_R11G11B10_FLOAT;
    case PixelFormat::BGRX8: return DXGI_FORMAT_B8G8R8X8_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

PixelFormat FromDxgi(DXGI_FORMAT f, bool* srgb) {
    bool s = false;
    PixelFormat r = PixelFormat::Unknown;
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: s = true; [[fallthrough]];
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM: r = PixelFormat::RGBA8; break;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: s = true; [[fallthrough]];
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM: r = PixelFormat::BGRA8; break;
    // BGRX (no alpha) is its own copy group in D3D: kept as BGRX end to end
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: s = true; [[fallthrough]];
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM: r = PixelFormat::BGRX8; break;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM: r = PixelFormat::RGB10A2; break;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: r = PixelFormat::RGBA16F; break;
    case DXGI_FORMAT_R11G11B10_FLOAT: r = PixelFormat::RG11B10F; break;
    default: break;
    }
    if (srgb) *srgb = s;
    return r;
}

PixelFormat FromVk(int vk, bool* srgb) {
    bool s = false;
    PixelFormat r = PixelFormat::Unknown;
    switch (vk) {
    case 43: s = true; [[fallthrough]];      // VK_FORMAT_R8G8B8A8_SRGB
    case 37: r = PixelFormat::RGBA8; break;  // VK_FORMAT_R8G8B8A8_UNORM
    case 50: s = true; [[fallthrough]];      // VK_FORMAT_B8G8R8A8_SRGB
    case 44: r = PixelFormat::BGRA8; break;  // VK_FORMAT_B8G8R8A8_UNORM
    case 64: r = PixelFormat::RGB10A2; break;// VK_FORMAT_A2B10G10R10_UNORM_PACK32 (== DXGI R10G10B10A2)
    case 97: r = PixelFormat::RGBA16F; break;// VK_FORMAT_R16G16B16A16_SFLOAT
    case 122: r = PixelFormat::RG11B10F; break; // VK_FORMAT_B10G11R11_UFLOAT_PACK32
    default: break;
    }
    if (srgb) *srgb = s;
    return r;
}

const char* FormatName(PixelFormat f) {
    switch (f) {
    case PixelFormat::RGBA8: return "RGBA8";
    case PixelFormat::BGRA8: return "BGRA8";
    case PixelFormat::RGB10A2: return "RGB10A2";
    case PixelFormat::RGBA16F: return "RGBA16F";
    case PixelFormat::RG11B10F: return "R11G11B10F";
    case PixelFormat::BGRX8: return "BGRX8";
    default: return "unknown";
    }
}

bool DefaultAdapterLuid(LUID& luid) {
    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    auto create_factory = dxgi ? (CreateFactory1Fn)GetProcAddress(dxgi, "CreateDXGIFactory1") : nullptr;
    IDXGIFactory1* f = nullptr;
    if (!create_factory || FAILED(create_factory(IID_PPV_ARGS(&f)))) return false;
    bool found = false;
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        a->Release();
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (!found || d.VendorId == 0x10DE) { luid = d.AdapterLuid; found = true; }
        if (d.VendorId == 0x10DE) break;
    }
    f->Release();
    return found;
}

} // namespace nvr
