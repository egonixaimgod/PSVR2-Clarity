// Neural Rendering VR - GPL-3.0-or-later
// Client modules of common anti-cheat systems. PSVR2 Clarity never works
// inside a process that has one loaded: the agent does not inject, the OpenXR
// layer passes frames through. The list is not complete.
#pragma once
#include <string>

namespace nvr {
inline bool IsAntiCheatModuleName(const std::wstring& lower_name) {
    static const wchar_t* const kNames[] = {
        L"easyanticheat", L"eac_launcher", L"beclient", L"battleye", L"vgk", L"vanguard", L"gameguard", L"npggnt",
        L"xigncode", L"x3.xem", L"anticheatexpert", L"ace-base", L"faceit", L"mhyprot", L"equ8", L"nprotect",
        L"ricochet", L"atvi-randgrid", L"pbcl", L"punkbuster"};
    for (const wchar_t* k : kNames)
        if (lower_name.find(k) != std::wstring::npos) return true;
    return false;
}
} // namespace nvr
