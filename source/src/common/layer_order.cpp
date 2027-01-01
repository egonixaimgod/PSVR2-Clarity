// Neural Rendering VR - GPL-3.0-or-later
#include "layer_order.hpp"
#include <windows.h>
#include <vector>
#include <cwctype>

namespace nvr {
namespace {

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

struct Value {
    std::wstring name;
    DWORD type = 0;
    std::vector<BYTE> data;
};

bool IsOurs(const std::wstring& lower) {
    return lower.find(APP_ID_LOWER_W L"_xr") != std::wstring::npos;
}

int FixKey(REGSAM view, std::wstring* log) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0,
                      KEY_READ | KEY_SET_VALUE | view, &k) != ERROR_SUCCESS)
        return 0;
    std::vector<Value> values;
    for (DWORD i = 0;; ++i) {
        wchar_t name[1024];
        DWORD nlen = 1024, type = 0, dlen = 0;
        LONG r = RegEnumValueW(k, i, name, &nlen, nullptr, &type, nullptr, &dlen);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r != ERROR_SUCCESS) continue;
        Value v;
        v.name = name;
        v.type = type;
        v.data.resize(dlen ? dlen : 1);
        DWORD n2 = 1024;
        DWORD d2 = (DWORD)v.data.size();
        if (RegEnumValueW(k, i, name, &n2, nullptr, &type, v.data.data(), &d2) != ERROR_SUCCESS) continue;
        v.data.resize(d2);
        values.push_back(std::move(v));
    }
    // our position: the first PSVR2 Clarity value
    size_t ours = values.size();
    for (size_t i = 0; i < values.size(); ++i)
        if (IsOurs(Lower(values[i].name))) { ours = i; break; }
    int moved = 0;
    if (ours < values.size())
        for (size_t i = 0; i < ours; ++i) {
            if (!IsFrameGenLayerManifest(values[i].name)) continue;
            const Value& v = values[i];
            // written again: the value goes to the end of the key, after ours
            if (RegDeleteValueW(k, v.name.c_str()) == ERROR_SUCCESS &&
                RegSetValueExW(k, v.name.c_str(), 0, v.type, v.data.data(), (DWORD)v.data.size()) == ERROR_SUCCESS) {
                ++moved;
                if (log) *log += L"OpenXR layer order: " + v.name + L" moved after " APP_NAME_W L"\n";
            }
        }
    RegCloseKey(k);
    return moved;
}

} // namespace

bool IsFrameGenLayerManifest(const std::wstring& path) {
    const std::wstring l = Lower(path);
    return l.find(L"xrframebridge") != std::wstring::npos || l.find(L"ofxrbridge") != std::wstring::npos ||
           l.find(L"ofxr-bridge") != std::wstring::npos || l.find(L"ofxr_bridge") != std::wstring::npos;
}

int EnsureLayerOrder(std::wstring* log) {
    return FixKey(KEY_WOW64_64KEY, log) + FixKey(KEY_WOW64_32KEY, log);
}

LayerOrderInfo ReadLayerOrder() {
    LayerOrderInfo info;
    int pos = 0, ours_at = -1, ofxr_at = -1;
    for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        HKEY k;
        if (RegOpenKeyExW(root, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS)
            continue;
        for (DWORD i = 0;; ++i) {
            wchar_t name[1024];
            DWORD nlen = 1024, type = 0, data = 1, dlen = sizeof data;
            const LONG r = RegEnumValueW(k, i, name, &nlen, nullptr, &type, (BYTE*)&data, &dlen);
            if (r == ERROR_NO_MORE_ITEMS) break;
            if (r != ERROR_SUCCESS && r != ERROR_MORE_DATA) continue;
            const bool on = r == ERROR_SUCCESS && type == REG_DWORD && data == 0;
            const std::wstring l = Lower(name);
            ++pos;
            if (IsOurs(l)) {
                if (on && ours_at < 0) { info.ours = true; ours_at = pos; }
            } else if (IsFrameGenLayerManifest(l)) {
                info.ofxr = true;
                if (root == HKEY_CURRENT_USER) info.ofxr_hkcu = true;
                if (on && ofxr_at < 0) { info.ofxr_on = true; ofxr_at = pos; }
            }
        }
        RegCloseKey(k);
    }
    info.ofxr_above = info.ours && info.ofxr_on && ofxr_at < ours_at;
    return info;
}

} // namespace nvr
