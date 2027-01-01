// PSVR2 Clarity - GPL-3.0-or-later
// The window registers the layers when it opens and removes them when it closes. If it could not (ended by force, a power
// cut), the entries stay; a game then still loads the layers, which do nothing without the window - and here they take
// their own entries away, so that the next game does not even load them.
#pragma once
#include <windows.h>
#include <string>

namespace nvr {

inline void DropLeftoverLayers(const void* in_this_dll) {
    if (HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\" APP_ID_W L".ControlPanel")) { CloseHandle(m); return; } // the window is open
    if (GetLastError() != ERROR_FILE_NOT_FOUND) return;
    HMODULE self = nullptr;
    wchar_t p[1024] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)in_this_dll, &self)) return;
    wchar_t raw[1024] = {};
    const DWORD n = GetModuleFileNameW(self, raw, 1024);
    if (!n || n >= 1024) return;
    const DWORD f = GetFullPathNameW(raw, 1024, p, nullptr);
    if (!f || f >= 1024) return;
    std::wstring dir(p);
    dir.resize(dir.find_last_of(L'\\') + 1);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", (dir + APP_ID_W L"_XR.json").c_str());
    RegDeleteKeyValueW(HKEY_CURRENT_USER, L"SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers", (dir + APP_ID_W L"_VkLayer.json").c_str());
}

} // namespace nvr
