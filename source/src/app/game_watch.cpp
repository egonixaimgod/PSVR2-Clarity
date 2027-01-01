// Neural Rendering VR - GPL-3.0-or-later
//
// PSVR2Clarity-Agent.exe (64-bit) / PSVR2Clarity-Agent32.exe (32-bit)
//
// Universal install for native OpenVR (SteamVR) and Oculus (LibOVR) games: the
// agent runs at logon, watches processes, and when one loads openvr_api.dll,
// the SteamVR client (vrclient*.dll) or LibOVRRT*_1.dll it loads PSVR2 Clarity's
// hook into it. No game folder is touched. OpenXR games need nothing here - the
// OpenXR layer is already global. Each agent handles processes of its own
// bitness; the 64-bit agent starts the 32-bit one.
//
// Processes are watched for their whole life (fast while they start, then
// every couple of seconds for graphics processes), so VR that starts late is
// covered too: UEVR or other injectors attached minutes after the game
// started, games with a "VR mode" switch, Luke Ross' R.E.A.L. VR launchers.
//
// If the installer created the "PSVR2 Clarity Agent" scheduled task (highest
// privileges), an unelevated agent hands over to it, so games running as
// administrator can be reached too.
//
// Exits when the event "Local\PSVR2Clarity.Agent.Quit" is set (installer/uninstall).
#include "../common/layer_order.hpp"
#include <windows.h>
#include <tlhelp32.h>
#include <cwchar>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include "../common/log.hpp"
#include "../common/hotkeys.hpp"
#include "../common/anticheat.hpp"
#include "../common/settings.hpp"
#include "../common/hotkeys.hpp"
#include "../common/secattr.hpp"
#include "../common/remote_env.hpp"
#include "../common/pvr_gaze.hpp"

using namespace nvr;
namespace nvr { DWORD WINAPI GameWatchThread(void* quit_event); }
static constexpr bool kInApp = true;

namespace {

constexpr bool k64 = true;
const wchar_t* kHookName = APP_ID_W L"_Hook.dll";
const wchar_t* kOvrDll = L"libovrrt64_1.dll";
const wchar_t* kVrClient = L"vrclient_x64.dll";

// VR runtime / platform processes that load openvr_api or LibOVR themselves.
const wchar_t* kSkip[] = {
    L"vrserver.exe", L"vrcompositor.exe", L"vrmonitor.exe", L"vrdashboard.exe", L"vrwebhelper.exe",
    L"vrstartup.exe", L"vrprismhost.exe", L"vrservice.exe", L"steam.exe", L"steamwebhelper.exe",
    L"ovrserver_x64.exe", L"ovrservice_x64.exe", L"ovrredir.exe", L"oculusclient.exe", L"oculusdash.exe",
    L"oculusdebugtool.exe", L"psvr2_dialog.exe", L"psvr2_overlay.exe", APP_ID_LOWER_W L".exe", APP_ID_LOWER_W L"-agent.exe", APP_ID_LOWER_W L"-agent32.exe",
    APP_ID_LOWER_W L"-enginehost.exe", APP_ID_LOWER_W L"-layerinstaller.exe", L"virtualdesktop.streamer.exe",
    L"pimaxclient.exe", L"pi_server.exe", L"openxr-explorer.exe",
    // Steam / SteamVR helpers that load openvr_api or Vulkan: SteamVR runs some
    // of them while starting and must never get a hook (seen: steamsysinfo,
    // vulkandriverquery64 injected right before a SteamVR crash)
    L"steamsysinfo.exe", L"vulkandriverquery.exe", L"vulkandriverquery64.exe", L"gldriverquery.exe",
    L"gldriverquery64.exe", L"steamerrorreporter.exe", L"steamerrorreporter64.exe", L"vrcmd.exe", L"vrpathreg.exe",
    L"vrserverhelper.exe", L"vrdashboard.exe", L"vrwebhelper.exe", L"steamtours.exe", L"steamservice.exe",
    L"gameoverlayui.exe", L"gameoverlayui64.exe", L"vrmonitor.exe", L"lighthouse_console.exe", L"vrsettings.exe",
    // other VR runtimes' processes
    L"pimaxplay.exe", L"pi_overlay.exe", L"piservicelauncher.exe", L"virtualdesktop.service.exe",
    L"ovrserverhelper_x64.exe", L"oculusdash.exe", L"vrcompanion.exe",
    // OpenVR overlay / companion / capture tools and mod launchers: they load openvr_api but never
    // submit a game's eyes - a hook there could only get in their way (4.4.9)
    L"advancedsettings.exe", L"ovr toolkit.exe", L"ovrtoolkit.exe", L"xsoverlay.exe", L"fpsvr.exe", L"desktopplus.exe",
    L"desktop+.exe", L"openvr-spacecalibrator.exe", L"spacecalibrator.exe", L"reviveoverlay.exe", L"reviveinjector.exe",
    L"alvr_dashboard.exe", L"alvr_launcher.exe", L"alvr_vrcompositor_wrapper.exe", L"uevrinjector.exe", L"liv.app.exe",
    L"liv.compositor.exe", L"vrcx.exe", L"ovrdrop.exe", L"vrhandsframe.exe", L"openvr-inputemulator.exe",
    L"mixedrealityportal.exe", L"wmrsteamvrdriver.exe", L"companion.exe", L"openxr-toolkit-companion.exe",
    L"vdxr-config.exe", L"vrchat-osc.exe", L"steamvr_room_setup.exe", L"vrstartuphelper.exe", L"vivepro_eye_tracking.exe",
    L"psvr2_overlay.exe", L"psvr2_dialog.exe",
    L"sr_runtime.exe", L"tobii.service.exe", L"pimaxxr-config.exe", L"virtualdesktop.dashboard.exe", L"opencomposite.exe",
};

std::wstring Lower(std::wstring s);

// Anything installed with Steam itself or with SteamVR is a tool, not a game.
bool SteamOrRuntimeTool(HANDLE proc) {
    wchar_t path[MAX_PATH * 2] = {};
    DWORD n = MAX_PATH * 2;
    if (!QueryFullProcessImageNameW(proc, 0, path, &n)) return false;
    std::wstring p = Lower(path);
    if (p.find(L"\\steamapps\\common\\steamvr\\") != std::wstring::npos) return true;
    static std::wstring steam = [] {
        wchar_t b[MAX_PATH] = {};
        DWORD sz = sizeof b, type = 0;
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, &type, b, &sz) != ERROR_SUCCESS)
            return std::wstring();
        std::wstring r = Lower(b);
        for (auto& c : r) if (c == L'/') c = L'\\';
        if (!r.empty() && r.back() != L'\\') r += L'\\';
        return r;
    }();
    if (steam.empty() || p.compare(0, steam.size(), steam) != 0) return false;
    // inside the Steam folder: only games (steamapps\common\<game>) are fair game
    return p.find(L"\\steamapps\\") == std::wstring::npos;
}

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

const std::wstring& WinDir() {
    static std::wstring dir = [] {
        wchar_t w[MAX_PATH] = {};
        GetWindowsDirectoryW(w, MAX_PATH);
        return Lower(w);
    }();
    return dir;
}

std::wstring ExeDir() {
    wchar_t p[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, p, MAX_PATH * 2);
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L"\\/"));
}

bool FileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// Same bitness as this agent?
bool SameBitness(HANDLE proc) {
    BOOL wow = FALSE;
    if (!IsWow64Process(proc, &wow)) return false;
    if (k64) return !wow;
    static BOOL self_wow = -1;
    if (self_wow == -1 && !IsWow64Process(GetCurrentProcess(), &self_wow)) self_wow = FALSE;
    return self_wow ? wow : TRUE; // 32-bit Windows: everything is 32-bit
}

bool g_debug = false; // NVR_AGENT_DEBUG=1

enum class Vr { None, OpenVR, VrClient, Oculus, Hooked };

struct Scan {
    Vr vr = Vr::None;
    bool gfx = false;        // has a D3D / Vulkan / OpenGL module
    std::wstring anticheat;  // an anti-cheat module is loaded: never inject
    bool xr_layer = false;   // PSVR2 Clarity's OpenXR layer is loaded: an OpenXR app
    bool xr_direct = false;  // the active OpenXR runtime DLL is loaded without any OpenXR loader
    bool xr_mod = false;     // a module of the game's folder talks to OpenXR runtimes without a loader
    std::wstring xr_mod_name;
    std::wstring exe_path;
};

// The active OpenXR runtime's DLL (ActiveRuntime manifest -> library_path), in
// lower case; refreshed every 30 s. This agent's bitness reads its own
// registry view, as the games of that bitness do.
std::wstring ActiveRuntimeLibrary() {
    static std::wstring cached;
    static ULONGLONG next = 0;
    const ULONGLONG now = GetTickCount64();
    if (now < next) return cached;
    next = now + 30000;
    cached.clear();
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", 0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) return cached;
    wchar_t json[1024] = {};
    DWORD n = sizeof json - 2;
    const bool ok = RegQueryValueExW(k, L"ActiveRuntime", nullptr, nullptr, (BYTE*)json, &n) == ERROR_SUCCESS;
    RegCloseKey(k);
    if (!ok) return cached;
    FILE* f = _wfopen(json, L"rb");
    if (!f) return cached;
    std::string text(16384, '\0');
    text.resize(fread(text.data(), 1, text.size(), f));
    fclose(f);
    size_t p = text.find("\"library_path\"");
    if (p == std::string::npos) return cached;
    p = text.find('"', text.find(':', p) + 1);
    const size_t e = p == std::string::npos ? p : text.find('"', p + 1);
    if (e == std::string::npos) return cached;
    std::string lib = text.substr(p + 1, e - p - 1);
    std::string unescaped;
    for (size_t i = 0; i < lib.size(); ++i) {
        if (lib[i] == '\\' && i + 1 < lib.size() && lib[i + 1] == '\\') ++i;
        unescaped += lib[i] == '/' ? '\\' : lib[i];
    }
    std::wstring w(unescaped.begin(), unescaped.end()); // runtime paths are ASCII in practice
    const bool relative = w.size() < 2 || (w[1] != L':' && !(w[0] == L'\\' && w[1] == L'\\'));
    if (relative) {
        std::wstring dir(json);
        dir = dir.substr(0, dir.find_last_of(L"\\/") + 1);
        if (w.rfind(L".\\", 0) == 0) w = w.substr(2);
        w = dir + w;
    }
    wchar_t full[MAX_PATH * 2] = {};
    if (GetFullPathNameW(w.c_str(), MAX_PATH * 2, full, nullptr)) w = full;
    cached = Lower(w);
    return cached;
}

// Client modules of common anti-cheat systems: injecting into such a game can
// get the player banned, so the agent never does (list in runtime_state.cpp).
bool AntiCheatModule(const std::wstring& n) { return nvr::IsAntiCheatModuleName(n); }

// An OpenXR session runs in `pid` (marker created by PSVR2 Clarity's OpenXR layer).
bool OpenXrSession(DWORD pid) {
    wchar_t name[64];
    swprintf(name, 64, L"Local\\" APP_ID_W L".XR.%lu", pid);
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, name);
    if (h) CloseHandle(h);
    return h != nullptr;
}

// Does the module at `base` in `proc` export `want`? (PE32 or PE32+, read remotely)
bool RemoteExports(HANDLE proc, const BYTE* base, const char* want) {
    auto rd = [&](const void* at, void* out, SIZE_T n) {
        SIZE_T got = 0;
        return ReadProcessMemory(proc, at, out, n, &got) && got == n;
    };
    IMAGE_DOS_HEADER dos{};
    if (!rd(base, &dos, sizeof dos) || dos.e_magic != IMAGE_DOS_SIGNATURE) return false;
    DWORD sig = 0;
    WORD magic = 0;
    if (!rd(base + dos.e_lfanew, &sig, 4) || sig != IMAGE_NT_SIGNATURE) return false;
    const BYTE* opt = base + dos.e_lfanew + 4 + sizeof(IMAGE_FILE_HEADER);
    if (!rd(opt, &magic, 2)) return false;
    IMAGE_DATA_DIRECTORY dir{};
    const SIZE_T dd = magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC ? offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory)
                                                            : offsetof(IMAGE_OPTIONAL_HEADER32, DataDirectory);
    if (!rd(opt + dd + IMAGE_DIRECTORY_ENTRY_EXPORT * sizeof(IMAGE_DATA_DIRECTORY), &dir, sizeof dir) || !dir.VirtualAddress)
        return false;
    IMAGE_EXPORT_DIRECTORY ex{};
    if (!rd(base + dir.VirtualAddress, &ex, sizeof ex) || !ex.NumberOfNames || ex.NumberOfNames > 20000) return false;
    std::vector<DWORD> names(ex.NumberOfNames);
    if (!rd(base + ex.AddressOfNames, names.data(), names.size() * 4)) return false;
    const size_t len = strlen(want) + 1;
    char buf[64];
    for (DWORD rva : names)
        if (rd(base + rva, buf, len) && memcmp(buf, want, len) == 0) return true;
    return false;
}

// A DLL that negotiates with OpenXR runtimes itself and never with API layers:
// a mod that skips the OpenXR loader (NieR:Automata VR's d3d11.dll...).
// Loaders linked in statically (UEVR, OVRPlugin) look for API layers too and
// load ours already. Answers cached per file.
bool NotAGame(const std::wstring& exe_name);
// An .exe with the OpenXR loader linked in (it reads the registered layers itself)
bool StaticXrLoaderFile(const std::wstring& path) {
    bool found = false;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart < (256ll << 20))
        if (HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
            if (auto* v = (const char*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0)) {
                static const char k[] = "\\ApiLayers\\Implicit";
                const size_t n = (size_t)sz.QuadPart;
                for (size_t i = 0; i + sizeof k <= n && !found; ++i)
                    found = v[i] == '\\' && memcmp(v + i, k, sizeof k - 1) == 0;
                UnmapViewOfFile(v);
            }
            CloseHandle(m);
        }
    CloseHandle(f);
    return found;
}
bool LoaderlessXrFile(const std::wstring& path) {
    static std::map<std::wstring, bool> cache;
    auto it = cache.find(path);
    if (it != cache.end()) return it->second;
    bool runtime_if = false, layer_if = false;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz{};
        // (4.6.6: up to 64 MB, as the hook reads them - a mod with its upscalers built in is larger than 16)
        if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart < (64ll << 20)) {
            if (HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
                if (auto* v = (const char*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0)) {
                    static const char a[] = "xrNegotiateLoaderRuntimeInterface", b[] = "xrNegotiateLoaderApiLayerInterface";
                    const size_t n = (size_t)sz.QuadPart;
                    for (size_t i = 0; i + sizeof b <= n && !(runtime_if && layer_if); ++i) {
                        if (v[i] != 'x' || v[i + 1] != 'r') continue;
                        if (memcmp(v + i, a, sizeof a - 1) == 0) runtime_if = true;
                        else if (memcmp(v + i, b, sizeof b - 1) == 0) layer_if = true;
                    }
                    UnmapViewOfFile(v);
                }
                CloseHandle(m);
            }
        }
        CloseHandle(f);
    }
    return cache[path] = runtime_if && !layer_if;
}

Scan ScanModules(DWORD pid, std::set<uintptr_t>* probed) {
    Scan r;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return r;
    MODULEENTRY32W me{sizeof me};
    bool openvr = false, vrclient = false, ovr = false, xr_loader = false, xr_runtime = false;
    const std::wstring runtime_lib = ActiveRuntimeLibrary();
    std::vector<std::pair<const BYTE*, std::wstring>> others; // modules outside Windows: LibOVR under another name?
    std::vector<std::pair<std::wstring, std::wstring>> local; // modules of the game's folder (proxy DLLs, ASI mods)
    for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) {
        std::wstring n = Lower(me.szModule);
        if (n.rfind(APP_ID_LOWER_W L"_hook", 0) == 0) { r.vr = Vr::Hooked; break; }
        if (r.anticheat.empty() && AntiCheatModule(n)) r.anticheat = n;
        if (n == APP_ID_LOWER_W L"_xr.dll" || n == APP_ID_LOWER_W L"_xr32.dll") r.xr_layer = true;
        if (r.exe_path.empty()) r.exe_path = me.szExePath; // the first module is the .exe
        else {
            const std::wstring dir = Lower(r.exe_path.substr(0, r.exe_path.find_last_of(L'\\') + 1));
            const std::wstring mp = Lower(me.szExePath);
            // runtimes (XRBridge32's xrbridge32.dll, a runtime installed in a game
            // folder) negotiate with loaders themselves: they are not mods
            if (mp.rfind(dir, 0) == 0 && n != L"openxr_loader.dll" && n.rfind(APP_ID_LOWER_W, 0) != 0 &&
                n.rfind(L"xrbridge", 0) != 0 && (runtime_lib.empty() || mp != runtime_lib))
                local.push_back({me.szExePath, n});
        }
        if (n == L"openxr_loader.dll") xr_loader = true;
        if (!runtime_lib.empty() && Lower(me.szExePath) == runtime_lib) xr_runtime = true;
        if (n == L"openvr_api.dll") openvr = true;
        else if (n == kVrClient) vrclient = true;
        else if (n == kOvrDll) ovr = true;
        else if (n == L"d3d11.dll" || n == L"d3d12.dll" || n == L"vulkan-1.dll" || n == L"opengl32.dll" || n == L"dxgi.dll")
            r.gfx = true;
        else if (probed && !probed->count((uintptr_t)me.modBaseAddr) && Lower(me.szExePath).find(WinDir()) != 0)
            others.push_back({me.modBaseAddr, n});
    }
    CloseHandle(snap);
    if (r.vr != Vr::Hooked && !openvr && !ovr && r.gfx && !others.empty()) {
        if (HANDLE p = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
            for (auto& [base, name] : others) {
                probed->insert((uintptr_t)base);
                if (RemoteExports(p, base, "ovr_CommitTextureSwapChain")) {
                    Log("agent: %ls in pid %lu is an Oculus (LibOVR) runtime", name.c_str(), pid);
                    ovr = true;
                    break;
                }
            }
            CloseHandle(p);
        }
    }
    r.xr_direct = xr_runtime && !xr_loader && !r.xr_layer;
    const std::wstring exe_name = r.exe_path.substr(r.exe_path.find_last_of(L'\\') + 1);
    if (!xr_loader && !r.xr_layer && r.vr != Vr::Hooked && r.gfx && !NotAGame(exe_name)) {
        for (auto& [path, name] : local)
            if (LoaderlessXrFile(path)) { r.xr_mod = true; r.xr_mod_name = name; break; }
        // (4.6.6) A LibOVR runtime in the game's own folder that answers the game with OpenXR (Dying Light VR's
        // LibOVRRT64_1.dll): Meta's runtime never lives there. It loads the OpenXR runtime in the same call that
        // loads it (ovr_Initialize) - found only once it is loaded, the hook came too late to hand it the OpenXR
        // loader, and no OpenXR layer ran in such a game. Found in the folder, before the game loads it.
        if (!r.xr_mod && !ovr && !r.exe_path.empty()) {
            const std::wstring f = r.exe_path.substr(0, r.exe_path.find_last_of(L'\\') + 1) + kOvrDll;
            if (GetFileAttributesW(f.c_str()) != INVALID_FILE_ATTRIBUTES && LoaderlessXrFile(f)) {
                r.xr_mod = true;
                r.xr_mod_name = kOvrDll;
            }
        }
    }
    if (g_debug) { static int dbg = 0; if (dbg++ < 200 && (openvr || ovr || vrclient)) Log("agent: debug scan %lu openvr %d ovr %d vrclient %d", pid, openvr, ovr, vrclient); }
    if (r.vr == Vr::Hooked) return r;
    // openvr_api.dll first: UEVR and others carry both OpenVR and OpenXR.
    if (openvr) r.vr = Vr::OpenVR;
    else if (ovr) r.vr = Vr::Oculus;
    else if (vrclient) r.vr = Vr::VrClient; // OpenVR linked statically, or SteamVR's OpenXR runtime
    return r;
}

bool AlreadyHooked(DWORD pid) {
    wchar_t name[64];
    swprintf(name, 64, L"Local\\" APP_ID_W L".Hook.%lu", pid);
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, name);
    if (h) { CloseHandle(h); return true; }
    return false;
}

bool Inject(DWORD pid, const std::wstring& dll) {
    HANDLE p = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE |
                               PROCESS_VM_READ, FALSE, pid);
    if (!p) { Log("agent: cannot open pid %lu (%lu) - game running elevated? run " APP_NAME " as admin or use per-game install", pid, GetLastError()); return false; }
    bool ok = false;
    const SIZE_T bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* mem = VirtualAllocEx(p, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (mem && WriteProcessMemory(p, mem, dll.c_str(), bytes, nullptr)) {
        auto load = (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
        HANDLE t = CreateRemoteThread(p, nullptr, 0, load, mem, 0, nullptr);
        if (t) {
            ok = WaitForSingleObject(t, 10000) == WAIT_OBJECT_0;
            DWORD code = 0;
            GetExitCodeThread(t, &code);
            // the exit code is the low 32 bits of the HMODULE (can be 0 on x64):
            // the hook's own per-process mutex is the reliable answer
            ok = ok && (code != 0 || AlreadyHooked(pid));
            CloseHandle(t);
        }
    }
    if (mem) VirtualFreeEx(p, mem, 0, MEM_RELEASE);
    CloseHandle(p);
    return ok;
}

struct Tracked {
    ULONGLONG first_seen = 0;
    ULONGLONG next_scan = 0;
    ULONGLONG candidate_since = 0; // first scan that found a VR runtime
    ULONGLONG xr_direct_since = 0; // first scan that saw the OpenXR runtime without a loader
    bool xr_handled = false;
    bool xr_injected = false; // hook injected for a loaderless OpenXR mod
    bool xr_waiting = false;  // our OpenXR layer is loaded, no OpenXR session yet: it may still turn to OpenVR
    bool done = false;
    bool gfx = false;
    bool bitness_ok = false;
    int env_fixes = 0;        // times a switch-off of our OpenXR layer was removed from its environment
    std::set<uintptr_t> probed; // module bases already checked for LibOVR exports
    std::wstring exe;
};

// Copies extras\openxr_loader\<x64|x86>\openxr_loader.dll next to the game's
// .exe if no openxr_loader.dll is there yet (never replaces one).
// Browsers (WebXR), web views, launchers, streaming and chat apps use the
// OpenXR runtime directly on purpose: they are not games, and nothing goes
// next to their .exe.
bool NotAGame(const std::wstring& exe_name) {
    static const wchar_t* kSkip[] = {L"chrome.exe", L"msedge.exe", L"msedgewebview2.exe", L"firefox.exe", L"brave.exe",
                                     L"opera.exe", L"opera_gx.exe", L"vivaldi.exe", L"arc.exe", L"thorium.exe", L"chromium.exe",
                                     L"steamwebhelper.exe", L"discord.exe", L"obs64.exe", L"obs32.exe", L"electron.exe",
                                     L"cefsharp.browsersubprocess.exe", L"epicwebhelper.exe", L"qtwebengineprocess.exe"};
    const std::wstring n = Lower(exe_name);
    for (const wchar_t* k : kSkip)
        if (n == k) return true;
    return false;
}

void PlaceOpenXrLoader(const std::wstring& exe_path, const std::wstring& exe_name) {
    if (exe_path.empty()) return;
    if (NotAGame(exe_name)) {
        static std::vector<std::wstring> told;
        if (std::find(told.begin(), told.end(), exe_name) == told.end()) {
            told.push_back(exe_name);
            Log("agent: %ls uses the OpenXR runtime directly - not a game, left alone", exe_name.c_str());
        }
        return;
    }
    const std::wstring dir = exe_path.substr(0, exe_path.find_last_of(L'\\'));
    // never inside Windows or the runtime's own folder (runtime services load their own DLL)
    const std::wstring lib = ActiveRuntimeLibrary();
    if (Lower(dir).find(WinDir()) == 0 || (!lib.empty() && lib.rfind(Lower(dir) + L"\\", 0) == 0)) return;
    const std::wstring dst = dir + L"\\openxr_loader.dll";
    const std::wstring src = ExeDir() + (k64 ? L"\\extras\\openxr_loader\\x64\\openxr_loader.dll"
                                             : L"\\extras\\openxr_loader\\x86\\openxr_loader.dll");
    if (FileExists(dst)) {
        Log("agent: %ls talks to the OpenXR runtime directly, but %ls already exists - left as it is", exe_name.c_str(), dst.c_str());
        return;
    }
    if (!FileExists(src)) { Log("agent: %ls missing - reinstall layers", src.c_str()); return; }
    if (CopyFileW(src.c_str(), dst.c_str(), TRUE)) {
        // remembered, so uninstalling PSVR2 Clarity removes it again
        if (FILE* f = _wfopen((ExeDir() + L"\\placed_openxr_loaders.txt").c_str(), L"a, ccs=UTF-8")) {
            fwprintf(f, L"%ls\n", dst.c_str());
            fclose(f);
        }
        Log("agent: %ls talks to the OpenXR runtime directly (skipping the OpenXR loader, so no OpenXR layer loads) - "
            "placed the official openxr_loader.dll next to it; DLSS 5 works from the next start of the game", exe_name.c_str());
    } else
        Log("agent: %ls skips the OpenXR loader; placing openxr_loader.dll in %ls failed (%lu)", exe_name.c_str(), dir.c_str(),
            GetLastError());
}

bool Elevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    BOOL ok = GetTokenInformation(token, TokenElevation, &e, sizeof e, &n);
    CloseHandle(token);
    return ok && e.TokenIsElevated;
}


} // namespace

// Built into PSVR2Clarity.exe: a thread of its window finds the SteamVR games. No program of its own, no 32-bit
// companion, no file placed in a game's folder, no hotkeys (the window has them); it ends with the window.
DWORD WINAPI nvr::GameWatchThread(void* quit_event) {
    HANDLE quit = (HANDLE)quit_event;
    LogInit("app");
    g_debug = GetEnvironmentVariableW(L"NVR_AGENT_DEBUG", nullptr, 0) > 0;

    std::wstring hook = ExeDir() + L"\\hook\\" + kHookName;
    if (!FileExists(hook)) hook = ExeDir() + L"\\" + kHookName;
    if (!FileExists(hook)) { Log("agent: %ls missing", kHookName); return 1; }
    Log("agent: watching for OpenVR / Oculus games (%d-bit, %s), hook %ls", k64 ? 64 : 32,
        Elevated() ? "elevated: reaches games run as administrator" : "not elevated: games run as administrator are out of reach",
        hook.c_str());


    std::set<std::wstring> skip;
    for (auto* s : kSkip) skip.insert(s);
    // the OpenXR layer must be installed for "this game skips the loader" to mean anything
    const bool xr_layer_installed = FileExists(ExeDir() + (k64 ? L"\\layer\\" APP_ID_W L"_XR.json" : L"\\layer\\" APP_ID_W L"_XR32.json"));
    std::map<DWORD, Tracked> tracked;
    std::map<DWORD, HANDLE> xr_flags; // games marked for the hook: a mod there skips the OpenXR loader
    SettingsWatcher watcher;
    Settings settings;
    const DWORD self = GetCurrentProcessId();
    bool first_scan = true;

    // Global hotkeys (the 64-bit agent; the 32-bit companion only injects).
    // The agent runs elevated in the user's session, so it sees the keys also
    // while an elevated game has focus.
    // Hotkeys on a thread of their own: a slow process scan (a game folder
    // read for the first time) must never make the agent miss a key or look
    // gone to the games, which would then handle the keys as well
    struct HotkeyThread {
        HANDLE quit;
        static DWORD WINAPI Run(void* a) {
            HANDLE q = ((HotkeyThread*)a)->quit;
            HotkeyService hotkeys("agent");
            SettingsWatcher w;
            Settings s;
            while (WaitForSingleObject(q, 30) == WAIT_TIMEOUT) {
                w.Poll(s);
                hotkeys.Poll(s);
            }
            return 0;
        }
    };
    static HotkeyThread hk_ctx{quit};
    (void)hk_ctx;
    // Eye gaze for SteamVR / Oculus games (and OpenXR runtimes without the eye
    // gaze extension): read here once, published to every game. Idle unless a
    // setting asks for eye-tracked foveation.
    HANDLE gaze_thread = k64 ? CreateThread(nullptr, 0, &PvrGazeServiceThread, quit, 0, nullptr) : nullptr;
    (void)gaze_thread;
    ULONGLONG next_profiles = 0, next_order = 0;

    while (WaitForSingleObject(quit, 60) == WAIT_TIMEOUT) {
        watcher.Poll(settings);
        // OpenXR layer order: a frame generator (OFXR-Bridge) re-registered
        // while armed lands after us in HKCU, but in HKLM (run as administrator)
        // it can land before us - then DLSS 5 would process its generated
        // frames too and miss the game's own. Kept in order for the next game.
        if (!kInApp && k64 && GetTickCount64() >= next_order) {
            next_order = GetTickCount64() + 5000;
            std::wstring moved;
            if (EnsureLayerOrder(&moved) > 0) Log("agent: %ls", moved.c_str());
        }
        if (!kInApp && k64 && GetTickCount64() >= next_profiles) { // every VR game gets its own profile
            next_profiles = GetTickCount64() + 3000;
            const std::wstring g = ActiveVrGame();
            if (!g.empty() && !settings.profiles.count(g)) {
                // read-modify-write of config.ini: if the app (or the VR panel)
                // saved in between, its change wins and this is tried again later
                auto stamp = [] {
                    WIN32_FILE_ATTRIBUTE_DATA fad{};
                    GetFileAttributesExW(ConfigPath().c_str(), GetFileExInfoStandard, &fad);
                    return ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) | fad.ftLastWriteTime.dwLowDateTime;
                };
                const uint64_t before = stamp();
                Settings fresh;
                LoadSettings(fresh);
                bool saved = fresh.profiles.count(g) != 0;
                if (!saved) {
                    UseProfile(fresh, g); // new-game values
                    if (stamp() == before && SaveSettings(fresh)) {
                        saved = true;
                        Log("agent: %ls has its own post-processing / 3D Strength profile now", g.c_str());
                    }
                }
                if (saved) settings.profiles[g] = fresh.new_game;
            }
        }
        // The hook goes into VR games also while DLSS 5 is off: the in-VR panel
        // (F12) must be able to switch it back on in any game. The hook is
        // passive until something is switched on or the panel opens.
        const bool active = true;
        const bool want_vr = active && (settings.openvr || settings.oculus);
        const bool want_xr = active && settings.openxr && settings.auto_openxr_loader && xr_layer_installed;
        const bool want = want_vr || want_xr;
        const ULONGLONG now = GetTickCount64();

        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) continue;
        std::set<DWORD> alive;
        PROCESSENTRY32W pe{sizeof pe};
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
            DWORD pid = pe.th32ProcessID;
            alive.insert(pid);
            if (pid == self || pid <= 4 || tracked.count(pid)) continue;
            Tracked t;
            t.first_seen = now;
            t.exe = Lower(pe.szExeFile);
            t.done = skip.count(t.exe) != 0;
            if (!t.done) {
                DWORD session = 0, mine = 0;
                ProcessIdToSessionId(pid, &session);
                ProcessIdToSessionId(self, &mine);
                t.done = session != mine; // other users' / service processes
            }
            if (first_scan && !t.done) t.first_seen = now; // already running: watch like a new one
            tracked[pid] = t;
        }
        CloseHandle(snap);
        first_scan = false;
        for (auto it = tracked.begin(); it != tracked.end();)
            it = alive.count(it->first) ? std::next(it) : tracked.erase(it);
        for (auto it = xr_flags.begin(); it != xr_flags.end();) {
            if (alive.count(it->first)) { ++it; continue; }
            CloseHandle(it->second);
            it = xr_flags.erase(it);
        }
        if (!want) continue;

        for (auto& [pid, t] : tracked) {
            if (t.done) continue;
            if (now < t.next_scan) continue;
            const ULONGLONG age = now - t.first_seen;
            // fast while a process starts, then every 2 s for graphics processes
            // (VR can start late: UEVR, VR-mode switches) and every 20 s for others
            t.next_scan = now + (age < 10000 ? 60 : age < 60000 ? 250 : age < 180000 ? 1000 : t.gfx ? 2000 : 20000);
            if (!t.bitness_ok) { // first look: same bitness as this agent?
                HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                if (!p) { t.done = true; if (g_debug) Log("agent: debug pid %lu %ls not openable", pid, t.exe.c_str()); continue; }
                bool same = SameBitness(p);
                const bool tool = SteamOrRuntimeTool(p);
                CloseHandle(p);
                if (tool) { t.done = true; continue; }
                if (g_debug) Log("agent: debug pid %lu %ls same bitness %d", pid, t.exe.c_str(), same);
                if (!same) { t.done = true; continue; }
                t.bitness_ok = true;
            }
            Scan sc = ScanModules(pid, &t.probed);
            t.gfx |= sc.gfx;
            // A mod that switches off every OpenXR layer in its own process (AC
            // Unity VR's host, after one failed start, does that on every later
            // start): our layer's switch is taken out again while the process
            // starts - the OpenXR loader reads it at xrCreateInstance
            if (t.gfx && age < 120000 && t.env_fixes < 3 && sc.vr != Vr::Hooked && settings.openxr && xr_layer_installed &&
                !settings.keep_layer_switch_off && sc.anticheat.empty() && !sc.xr_layer) {
                if (HANDLE p = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid)) {
                    const std::wstring var = RemoteLayerSwitchOff(p);
                    CloseHandle(p);
                    if (!var.empty() && !GetEnvironmentVariableW(var.c_str(), nullptr, 0)) { // not set for everything by the user
                        ++t.env_fixes;
                        std::wstring why;
                        const bool ok = ClearRemoteLayerSwitchOff(pid, &why);
                        Log("agent: %ls (pid %lu) switched " APP_NAME "'s OpenXR layer off for itself (%ls) - %ls",
                            t.exe.c_str(), pid, var.c_str(),
                            ok ? L"switched back on ([advanced] keep_layer_switch_off=1 leaves it off)" : why.c_str());
                    }
                }
            }
            // Mods like NieR:Automata VR load the OpenXR runtime themselves and
            // skip the loader, so no OpenXR layer ever loads. Seen for 5 s
            // (layers load within milliseconds of the runtime): the official
            // loader is placed next to the game once, and is used from the
            // next launch on.
            if (want_xr && !t.xr_handled && sc.anticheat.empty()) {
                if (sc.xr_direct) {
                    if (!t.xr_direct_since) t.xr_direct_since = now;
                    else if (now - t.xr_direct_since > 5000) {
                        t.xr_handled = true;
                        // the OpenXR loader linked into the .exe (AC Unity VR's
                        // host): it loads layers itself, a loader DLL changes nothing
                        if (StaticXrLoaderFile(sc.exe_path))
                            Log("agent: %ls has the OpenXR loader built in, but " APP_NAME "'s layer is not loaded - "
                                "switched off by the app? (see the lines above)", t.exe.c_str());
                        else if (!kInApp)
                            PlaceOpenXrLoader(sc.exe_path, t.exe);
                    }
                } else {
                    t.xr_direct_since = 0;
                }
            }
            // ...and the hook, early (before the mod loads the runtime, which
            // NieR:Automata VR does after the game's D3D11 device exists): it
            // hands such a mod the OpenXR loader, so DLSS 5 works on the first start
            if (sc.xr_mod && !t.xr_injected && settings.openxr && xr_layer_installed && sc.anticheat.empty() &&
                sc.vr != Vr::Hooked && !AlreadyHooked(pid)) {
                t.xr_injected = true;
                // tells the hook why it is here (it reads no files itself)
                wchar_t fname[96];
                swprintf(fname, 96, L"Local\\" APP_ID_W L".XrMod.%lu", pid);
                if (HANDLE ev = CreateEventW(OpenSecurity(), TRUE, TRUE, fname)) xr_flags[pid] = ev;
                const bool ok = Inject(pid, hook);
                Log("agent: %ls (pid %lu): %ls talks to OpenXR without the OpenXR loader -> %s", t.exe.c_str(), pid,
                    sc.xr_mod_name.c_str(), ok ? "hook loaded (routes it through the loader)" : "injection failed");
                if (ok) continue;
            }
            if (!want_vr) continue;
            if (g_debug && sc.vr != Vr::None) Log("agent: debug pid %lu %ls vr=%d", pid, t.exe.c_str(), (int)sc.vr);
            if (!sc.anticheat.empty()) {
                t.done = true;
                Log("agent: %ls (pid %lu) runs anti-cheat (%ls) - left alone", t.exe.c_str(), pid, sc.anticheat.c_str());
                continue;
            }
            if (sc.vr == Vr::None) continue;
            if (sc.vr == Vr::Hooked || AlreadyHooked(pid)) { t.done = true; continue; }
            // LibOVR / vrclient alone may be the OpenXR runtime of an OpenXR app
            // (Meta / SteamVR), whose OpenXR layer appears right after the
            // runtime DLL. Give it a moment, then leave OpenXR apps alone.
            if (sc.vr == Vr::Oculus || sc.vr == Vr::VrClient) {
                // The OpenXR layer loads at xrCreateInstance, before the runtime
                // DLL: if it is there, this is an OpenXR app (e.g. a SteamVR
                // OpenXR mod like Shadow of the Tomb Raider VR) - no injection.
                // Only a session proves it, though: DeoVR (Unity's Oculus plugin) makes an OpenXR instance at its
                // start, drops it and loads openvr_api.dll a moment later. It was given up on here whenever a scan
                // fell in between, and then nothing was processed until it was started again.
                if (sc.xr_layer) {
                    if (OpenXrSession(pid)) {
                        t.done = true;
                        Log("agent: %ls (pid %lu) is an OpenXR app - the OpenXR layer handles it", t.exe.c_str(), pid);
                    } else if (!t.xr_waiting) {
                        t.xr_waiting = true;
                        Log("agent: %ls (pid %lu) loaded OpenXR, no session yet - watched in case it uses OpenVR", t.exe.c_str(), pid);
                    }
                    continue;
                }
                if (!t.candidate_since) { t.candidate_since = now; t.next_scan = now + 750; continue; }
                if (OpenXrSession(pid)) { t.done = true; Log("agent: %ls (pid %lu) is an OpenXR app - the OpenXR layer handles it", t.exe.c_str(), pid); continue; }
            }
            if (t.xr_waiting && OpenXrSession(pid)) { // (openvr_api.dll came along, but OpenXR is what it runs on)
                t.done = true;
                Log("agent: %ls (pid %lu) is an OpenXR app - the OpenXR layer handles it", t.exe.c_str(), pid);
                continue;
            }
            const bool is_ovr = sc.vr == Vr::Oculus;
            if ((!is_ovr && !settings.openvr) || (is_ovr && !settings.oculus)) continue; // toggled off: look again later
            t.done = true;
            bool ok = Inject(pid, hook);
            Log("agent: %ls (pid %lu, %ls) -> %s", t.exe.c_str(), pid,
                sc.vr == Vr::OpenVR ? L"OpenVR" : sc.vr == Vr::VrClient ? L"SteamVR client" : L"Oculus",
                ok ? "hook loaded" : "injection failed");
        }
    }
    Log("agent: quit");
    return 0;
}
