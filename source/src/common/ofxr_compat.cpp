// Neural Rendering VR - GPL-3.0-or-later
#include "ofxr_compat.hpp"
#include <windows.h>
#include <shlobj.h>
#include <cwctype>

namespace nvr {
namespace {

const wchar_t* const kLayerDlls[] = {L"XR_APILAYER_XRFrameBridge_diagnostic.dll", L"XR_APILAYER_OFXRBridge.dll",
                                     L"XR_APILAYER_XRFrameBridge.dll"};

std::wstring Dir(const std::wstring& p) {
    const size_t i = p.find_last_of(L"\\/");
    return i == std::wstring::npos ? std::wstring() : p.substr(0, i);
}

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

std::wstring SettingsDir() {
    wchar_t over[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"OFXR_BRIDGE_PROFILE_DIR", over, MAX_PATH) && over[0]) return over;
    PWSTR local = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) r = std::wstring(local) + L"\\ofxr-bridge";
    if (local) CoTaskMemFree(local);
    return r;
}

bool FileExists(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

} // namespace

std::wstring OfxrLayerModule() {
    for (const wchar_t* n : kLayerDlls)
        if (HMODULE m = GetModuleHandleW(n)) {
            wchar_t p[MAX_PATH * 2] = {};
            GetModuleFileNameW(m, p, MAX_PATH * 2);
            return p;
        }
    return {};
}

bool IsOfxrModule(const std::wstring& path) {
    const std::wstring d = Dir(path);
    if (d.empty()) return false;
    for (const wchar_t* n : kLayerDlls)
        if (FileExists(d + L"\\" + n)) return true;
    // OFXR's folder layout: <package>\ofxr\..., tray beside it
    const std::wstring l = Lower(d);
    return l.find(L"ofxr") != std::wstring::npos && FileExists(Dir(d) + L"\\OFXRBridgeTray.exe");
}

int OfxrSetting(const wchar_t* key, int def) {
    const std::wstring dir = SettingsDir();
    if (dir.empty()) return def;
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* name = wcsrchr(exe, L'\\');
    name = name ? name + 1 : exe;
    const std::wstring profile = dir + L"\\Profiles\\" + name + L".ini";
    constexpr int kMissing = -0x7FFF;
    if (FileExists(profile)) {
        const int v = (int)GetPrivateProfileIntW(L"ofxr", key, kMissing, profile.c_str());
        if (v != kMissing) return v;
    }
    const std::wstring global = dir + L"\\ofxr-bridge.ini";
    if (FileExists(global)) {
        const int v = (int)GetPrivateProfileIntW(L"ofxr", key, kMissing, global.c_str());
        if (v != kMissing) return v;
    }
    return def;
}

bool OfxrFrameGenOn() {
    if (OfxrLayerModule().empty()) return false;
    return OfxrSetting(L"enabled", 1) != 0;
}

bool OfxrNeuralRenderingOn() { return OfxrSetting(L"nr_enabled", 0) != 0; }

} // namespace nvr
