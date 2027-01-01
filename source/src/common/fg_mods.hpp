// Neural Rendering VR - GPL-3.0-or-later
// Frame generation next to mods that make frames of their own.
//
// Luke Ross' R.E.A.L. VR (2611 and later) can interpolate frames itself ("frame
// interpolation with fps cap at 1/2 .. 1/6 the headset refresh rate", "double frame
// rate without interpolation") and submits through OpenXR or OpenVR. With it in the
// game, frame generation only fills in what reaches the headset below its refresh
// rate (adaptive): a fixed 2x / 3x on top of the mod's own frames would halve what
// the mod shows. It also stays in the game's loop (no presenter thread): the mod
// paces its frames itself.
#pragma once
#include <atomic>
#include <string>
#include <windows.h>
#include <psapi.h>
#include <cwctype>
#include <cwchar>
#include <algorithm>
#include "log.hpp"
#include "settings.hpp"

namespace nvr {

inline bool RealVrInProcess() {
    static ULONGLONG next = 0;
    static bool found = false;
    const ULONGLONG now = GetTickCount64();
    if (now >= next) {
        next = now + 5000;
        bool f = GetModuleHandleW(L"RealVR64.dll") || GetModuleHandleW(L"RealVR.dll") || GetModuleHandleW(L"RealVR32.dll") ||
                 GetEnvironmentVariableW(L"NVR_TEST_REALVR", nullptr, 0) != 0; // (tests)
        if (!f) { // (4.6.0) its other names (the mod's DLL is renamed per game: "...RealVR...", "...R.E.A.L...")
            HMODULE mods[512];
            DWORD need = 0;
            if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need))
                for (DWORD i = 0; i < std::min<DWORD>(need / sizeof(HMODULE), 512) && !f; ++i) {
                    wchar_t nm[MAX_PATH] = {};
                    if (!K32GetModuleBaseNameW(GetCurrentProcess(), mods[i], nm, MAX_PATH)) continue;
                    for (wchar_t* c = nm; *c; ++c) *c = (wchar_t)towlower(*c);
                    f = wcsstr(nm, L"realvr") || wcsstr(nm, L"r.e.a.l") || wcsstr(nm, L"lukeross");
                }
        }
        if (f && !found)
            Log("framegen: Luke Ross' R.E.A.L. VR runs in this game - frame generation fills in only below the headset's refresh rate "
                "(adaptive; the mod may make frames of its own), in the game's loop");
        found = f;
    }
    return found;
}
// UEVR (praydog's Unreal Engine VR injector) in this game
inline bool UevrInProcess() {
    static ULONGLONG next = 0;
    static bool found = false;
    const ULONGLONG now = GetTickCount64();
    if (now >= next) {
        next = now + 5000;
        const bool f = GetModuleHandleW(L"UEVRBackend.dll") || GetModuleHandleW(L"UEVRPluginNullifier.dll") ||
                       GetEnvironmentVariableW(L"NVR_TEST_UEVR", nullptr, 0) != 0; // (tests)
        if (f && !found) Log("framegen: UEVR runs in this game (the presenter shows the game's other layers from copies of its own; [framegen] presenter_uevr=0: the game's loop)");
        found = f;
    }
    return found;
}
// The frame generation mode in effect (0 2x, 1 3x, 2 4x, 3 adaptive): 2x / 3x / 4x "only when
// needed" (or with Luke Ross' mod in the game) run adaptive, with that multiplier as the most
inline int FgModeFor(const Settings& st) {
    const int mode = std::clamp(st.fg_mode, 0, 3);
    return mode < 3 && (st.fg_upto || RealVrInProcess()) ? 3 : mode;
}
// The most frames per game frame the mode allows (FgPacer::cap)
inline int FgCapFor(const Settings& st) {
    const int mode = std::clamp(st.fg_mode, 0, 3);
    if (mode < 3 && (st.fg_upto || RealVrInProcess())) return mode == 0 ? 2 : mode == 1 ? 3 : 4;
    return 6;
}

} // namespace nvr
