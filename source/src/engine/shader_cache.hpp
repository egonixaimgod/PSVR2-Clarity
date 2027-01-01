// Neural Rendering VR - GPL-3.0-or-later
// Compiled shaders kept on disk (%LOCALAPPDATA%\PSVR2Clarity\shadercache): D3DCompile's work done
// once per shader source, not at every game start. Frame generation's 18 shaders alone took over
// 30 s to compile on a busy CPU (an XRBridge32 game's host), so DLSS 5 / edge fill / frame
// generation came late - and, before 4.5.1, froze the headset's view meanwhile.
// The key is the source, entry point, target and flags (a changed shader is compiled again); a file
// that is not a whole DXBC blob is compiled again too. Drop-in for D3DCompile: CompilerOf(dll).
#pragma once
#include <windows.h>
#include <d3dcompiler.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace nvr {

inline pD3DCompile& RealD3DCompile() { static pD3DCompile f = nullptr; return f; }
using D3DCreateBlobFn = HRESULT(WINAPI*)(SIZE_T, ID3DBlob**);
inline D3DCreateBlobFn& RealD3DCreateBlob() { static D3DCreateBlobFn f = nullptr; return f; }

inline bool ShaderCachePath(wchar_t* out, size_t n, const char* entry, uint64_t key) {
    wchar_t la[MAX_PATH * 2] = {};
    const DWORD k = GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH * 2);
    if (!k || k >= MAX_PATH * 2) return false;
    _snwprintf(out, n, L"%ls\\" APP_ID_W, la);
    CreateDirectoryW(out, nullptr);
    _snwprintf(out, n, L"%ls\\" APP_ID_W L"\\shadercache", la);
    CreateDirectoryW(out, nullptr);
    wchar_t e[64] = {};
    for (int i = 0; i < 63 && entry[i]; ++i) e[i] = (entry[i] >= 'A' && entry[i] <= 'Z') || (entry[i] >= 'a' && entry[i] <= 'z') || (entry[i] >= '0' && entry[i] <= '9') ? entry[i] : L'_';
    _snwprintf(out, n, L"%ls\\" APP_ID_W L"\\shadercache\\%ls-%016llx.cso", la, e, (unsigned long long)key);
    return true;
}

// a whole compiled shader: "DXBC", and the size its header gives
inline bool WholeDxbc(const void* p, size_t n) {
    if (n < 32 || memcmp(p, "DXBC", 4) != 0) return false;
    uint32_t total = 0;
    memcpy(&total, (const char*)p + 24, 4);
    return total == n;
}

inline HRESULT WINAPI CachedD3DCompile(LPCVOID src, SIZE_T len, LPCSTR name, const D3D_SHADER_MACRO* defs, ID3DInclude* inc, LPCSTR entry,
                                       LPCSTR target, UINT f1, UINT f2, ID3DBlob** code, ID3DBlob** errors) {
    pD3DCompile real = RealD3DCompile();
    if (!real) return E_FAIL;
    if (defs || inc || !code || !entry || !target || !src || !len || !RealD3DCreateBlob())
        return real(src, len, name, defs, inc, entry, target, f1, f2, code, errors);
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](const void* p, size_t n) { for (size_t i = 0; i < n; ++i) { h ^= ((const uint8_t*)p)[i]; h *= 1099511628211ull; } };
    mix(src, len);
    mix(entry, strlen(entry) + 1);
    mix(target, strlen(target) + 1);
    mix(&f1, sizeof f1);
    mix(&f2, sizeof f2);
    wchar_t path[MAX_PATH * 3] = {};
    const bool have_path = ShaderCachePath(path, MAX_PATH * 3, entry, h);
    if (have_path) {
        HANDLE fh = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz{};
            ID3DBlob* b = nullptr;
            DWORD got = 0;
            bool ok = GetFileSizeEx(fh, &sz) && sz.QuadPart > 0 && sz.QuadPart < (16 << 20) &&
                      SUCCEEDED(RealD3DCreateBlob()((SIZE_T)sz.QuadPart, &b)) && b &&
                      ReadFile(fh, b->GetBufferPointer(), (DWORD)sz.QuadPart, &got, nullptr) && got == (DWORD)sz.QuadPart &&
                      WholeDxbc(b->GetBufferPointer(), got);
            CloseHandle(fh);
            if (ok) {
                *code = b;
                if (errors) *errors = nullptr;
                return S_OK;
            }
            if (b) b->Release();
            DeleteFileW(path); // (damaged: compiled again below)
        }
    }
    const HRESULT hr = real(src, len, name, defs, inc, entry, target, f1, f2, code, errors);
    if (SUCCEEDED(hr) && *code && have_path && WholeDxbc((*code)->GetBufferPointer(), (*code)->GetBufferSize())) {
        wchar_t tmp[MAX_PATH * 3 + 32] = {};
        _snwprintf(tmp, MAX_PATH * 3 + 32, L"%ls.%lu.tmp", path, GetCurrentProcessId());
        HANDLE fh = CreateFileW(tmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            DWORD w = 0;
            const bool ok = WriteFile(fh, (*code)->GetBufferPointer(), (DWORD)(*code)->GetBufferSize(), &w, nullptr) && w == (*code)->GetBufferSize();
            CloseHandle(fh);
            if (!ok || !MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp); // (whole files only)
        }
    }
    return hr;
}

// D3DCompile through the cache (null if the compiler DLL has no D3DCompile)
inline pD3DCompile CompilerOf(HMODULE dc) {
    if (!dc) return nullptr;
    auto f = (pD3DCompile)GetProcAddress(dc, "D3DCompile");
    if (!f) return nullptr;
    RealD3DCompile() = f;
    RealD3DCreateBlob() = (D3DCreateBlobFn)GetProcAddress(dc, "D3DCreateBlob");
    return &CachedD3DCompile;
}

} // namespace nvr
