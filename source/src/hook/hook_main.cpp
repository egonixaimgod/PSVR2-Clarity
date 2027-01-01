// Neural Rendering VR - GPL-3.0-or-later
//
// Entry point of the OpenVR / Oculus hook. Built in several forms, 64- and
// 32-bit:
//   * PSVR2Clarity_Hook[32].dll - injected by PSVR2Clarity-Agent into VR games
//     (universal install, NVR_INJECTED);
//   * PSVR2Clarity_Hook[32]_dxgi.dll / _version.dll - per-game fallback, copied next
//     to a game as dxgi.dll / version.dll; every export jumps to the system DLL.
// Nothing happens unless the game loads OpenVR (openvr_api.dll) or the Oculus
// runtime (LibOVRRT64_1.dll / LibOVRRT32_1.dll). If both forms end up in one
// process, the second one stays inert.
#include "hook.hpp"
#include "../common/log.hpp"
#include "../common/runtime_state.hpp"
#include <MinHook.h>
#include <atomic>
#include <algorithm>
#include <cwchar>
#include <psapi.h>
#include <cwctype>
#include <mutex>
#include <cstring>
#include "../common/anticheat.hpp"
#include "../bridge/game_vrs.hpp"

static const char nvr_proxy_dll[] = "injected";

#define NVR_LIBOVR_DLL L"LibOVRRT64_1.dll"

// Lets the installer tell PSVR2 Clarity's dxgi.dll/version.dll from other mods'.
extern "C" __attribute__((used)) const char nvr_hook_marker[] = APP_ID_UPPER "-HOOK-PROXY-7F3A";

namespace nvr::hook {

static bool g_mh_ok = false;

void* Install(void* target, void* detour, const char* what) {
    if (!g_mh_ok || !target) return nullptr;
    void* original = nullptr;
    MH_STATUS s = MH_CreateHook(target, detour, &original);
    if (s == MH_OK) s = MH_EnableHook(target);
    Log("hook %s: %s", what, s == MH_OK ? "ok" : MH_StatusToString(s));
    return s == MH_OK ? original : nullptr;
}

int ExportsAt(HMODULE m, void* target) {
    auto* base = reinterpret_cast<unsigned char*>(m);
    if (!m || !target) return 0;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress) return 0;
    auto* ex = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    auto* funcs = reinterpret_cast<DWORD*>(base + ex->AddressOfFunctions);
    const DWORD rva = (DWORD)((unsigned char*)target - base);
    int n = 0;
    for (DWORD i = 0; i < ex->NumberOfFunctions; ++i) n += funcs[i] == rva;
    return n;
}

std::vector<std::string> ExportNamesAt(HMODULE m, void* target) {
    std::vector<std::string> out;
    auto* base = reinterpret_cast<unsigned char*>(m);
    if (!m || !target) return out;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return out;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress) return out;
    auto* ex = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    auto* funcs = reinterpret_cast<DWORD*>(base + ex->AddressOfFunctions);
    auto* names = reinterpret_cast<DWORD*>(base + ex->AddressOfNames);
    auto* ords = reinterpret_cast<WORD*>(base + ex->AddressOfNameOrdinals);
    const DWORD rva = (DWORD)((unsigned char*)target - base);
    for (DWORD i = 0; i < ex->NumberOfNames; ++i)
        if (ords[i] < ex->NumberOfFunctions && funcs[ords[i]] == rva) out.emplace_back((const char*)(base + names[i]));
    return out;
}

bool IsTrivialStub(void* target) {
    auto* p = (const unsigned char*)target;
    if (!p) return false;
    if (p[0] == 0x33 && p[1] == 0xC0 && p[2] == 0xC3) return true;                          // xor eax,eax; ret
    if (p[0] == 0x31 && p[1] == 0xC0 && p[2] == 0xC3) return true;
    if (p[0] == 0xB8 && p[5] == 0xC3) return true;                                          // mov eax,imm32; ret
    if (p[0] == 0x83 && p[1] == 0xC8 && p[3] == 0xC3) return true;                          // or eax,imm8; ret
    if (p[0] == 0xC3) return true;                                                          // ret
    return false;
}

static DWORD WINAPI DeferThread(LPVOID p) {
    ((void (*)())p)();
    return 0;
}

void Defer(void (*fn)()) {
    HANDLE t = CreateThread(nullptr, 0, &DeferThread, (LPVOID)fn, 0, nullptr);
    if (t) CloseHandle(t);
    else fn();
}

std::atomic<bool> g_xr_routed{false};
bool XrRouted() { return g_xr_routed.load(std::memory_order_relaxed); }

bool FromRuntimeModule(void* ret) {
    HMODULE m = nullptr;
    if (!ret || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    (LPCWSTR)ret, &m) || !m)
        return false;
    // cache the last few answers: this runs once per submitted eye
    static std::mutex mu;
    std::lock_guard<std::mutex> lock(mu);
    static HMODULE yes[4] = {}, no[8] = {};
    static int yi = 0, ni = 0;
    for (HMODULE h : yes) if (h == m) return true;
    for (HMODULE h : no) if (h == m) return false;
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(m, path, MAX_PATH);
    const wchar_t* n = wcsrchr(path, L'\\');
    n = n ? n + 1 : path;
    wchar_t low[MAX_PATH];
    size_t i = 0;
    for (; n[i] && i + 1 < MAX_PATH; ++i) low[i] = (wchar_t)towlower(n[i]);
    low[i] = 0;
    const bool runtime = wcsncmp(low, L"vrclient", 8) == 0 || wcsncmp(low, L"libovrrt", 8) == 0 ||
                         wcsncmp(low, L"libpvrrt", 8) == 0 /* Pimax Play's Oculus support */ ||
                         wcsncmp(low, L"librevive", 9) == 0 || wcsncmp(low, L"vrcompositor", 12) == 0 ||
                         wcsncmp(low, L"steamxr", 7) == 0;
    if (runtime) { yes[yi++ & 3] = m; Log("hook: calls from %ls are the runtime's own - ignored", n); }
    else no[ni++ & 7] = m;
    return runtime;
}

void GuardFailed(const char* fn, const char* what) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1) < 20) Log("hook: %s stopped by an error inside " APP_NAME " (%s) - passed on to the runtime as it is", fn, what);
}

void* PatchSlot(void** slot, void* value) {
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return nullptr;
    void* prev = InterlockedExchangePointer(slot, value);
    VirtualProtect(slot, sizeof(void*), old, &old);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    return prev;
}

} // namespace nvr::hook

using namespace nvr;

namespace {

HMODULE g_self = nullptr;
std::atomic<bool> g_openvr_done{false}, g_libovr_done{false}, g_vulkan_done{false}, g_vrclient_done{false};
thread_local bool t_in_check = false;

using LoadLibraryExWFn = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
LoadLibraryExWFn g_real_load = nullptr;


// The Oculus runtime by its exports, not its name: compatibility runtimes
// (Pimax Play's Oculus support, ReVive...) may serve LibOVR from another file.
HMODULE FindLibOvrByExports() {
    HMODULE mods[1024];
    DWORD bytes = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &bytes)) return nullptr;
    const DWORD n = std::min<DWORD>(bytes / sizeof(HMODULE), 1024);
    static uint64_t searched = 0; // skip the probe while the module list is unchanged
    uint64_t sig = 14695981039346656037ull ^ n;
    for (DWORD i = 0; i < n; ++i) sig = (sig ^ (uintptr_t)mods[i]) * 1099511628211ull;
    if (sig == searched) return nullptr;
    for (DWORD i = 0; i < n; ++i) {
        if (mods[i] == g_self) continue;
        if (GetProcAddress(mods[i], "ovr_CommitTextureSwapChain") && GetProcAddress(mods[i], "ovr_GetTextureSwapChainBufferDX") &&
            GetProcAddress(mods[i], "ovr_GetTextureSwapChainCurrentIndex") &&
            (GetProcAddress(mods[i], "ovr_EndFrame") || GetProcAddress(mods[i], "ovr_SubmitFrame2") ||
             GetProcAddress(mods[i], "ovr_SubmitFrame")))
            return mods[i];
    }
    searched = sig;
    return nullptr;
}

void CheckModules() {
    if (t_in_check) return;
    t_in_check = true;
    if (!g_openvr_done) {
        if (HMODULE m = GetModuleHandleW(L"openvr_api.dll")) {
            if (!g_openvr_done.exchange(true)) hook::InstallOpenVR(m);
        }
    }
    if (!g_libovr_done) {
        // Meta's OpenXR runtime lives in the same DLL. The LibOVR hook ignores
        // the runtime's own calls and stands aside once an OpenXR session
        // exists, so it is safe to install either way (static OpenXR loaders,
        // as in OVRPlugin or mod host processes, have no openxr_loader.dll).
        HMODULE m = GetModuleHandleW(NVR_LIBOVR_DLL);
        if (!m) m = FindLibOvrByExports();
        if (m && !g_libovr_done.exchange(true)) hook::InstallLibOVR(m);
    }
    if (g_libovr_done && GetModuleHandleW(L"d3d12.dll")) hook::InstallD3D12QueueCapture();
    static std::atomic<bool> d3d12_watched{false};
    if ((g_openvr_done || g_libovr_done) && GetModuleHandleW(L"d3d12.dll") && !d3d12_watched.exchange(true))
        hook::Defer([] { VrsWatchD3D12(nullptr); });
    if (!g_vrclient_done) {
        HMODULE m = GetModuleHandleW(sizeof(void*) == 8 ? L"vrclient_x64.dll" : L"vrclient.dll");
        if (m && !g_vrclient_done.exchange(true)) hook::InstallVrClient(m);
    }
    if (!g_vulkan_done) {
        if (HMODULE m = GetModuleHandleW(L"vulkan-1.dll")) {
            if (!g_vulkan_done.exchange(true)) hook::InstallVulkan(m);
        }
    }
    t_in_check = false;
}

void ScanForLoaderlessXr();

HMODULE WINAPI HookLoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags) {
    HMODULE m = g_real_load(name, file, flags);
    if (m && !(flags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE))) {
        const DWORD keep = GetLastError(); // (the game's LoadLibrary result as it was, error code included)
        try {
            CheckModules();
        } catch (const std::exception& e) {
            hook::GuardFailed("LoadLibraryExW", e.what());
        } catch (...) {
            hook::GuardFailed("LoadLibraryExW", "unknown error");
        }
        SetLastError(keep);
    }
    return m;
}

// ---- OpenXR mods that skip the OpenXR loader --------------------------------
// Some mods (NieR:Automata VR's d3d11.dll and others) read the active runtime's
// manifest and talk to the runtime DLL directly, so no OpenXR API layer - and
// no DLSS 5 - ever loads. When such a module asks the runtime for its entry
// points, it gets the official OpenXR loader's instead: the loader then loads
// the API layers (ours, OpenXR Toolkit...) and the same runtime below them.
using GetProcAddressFn = FARPROC(WINAPI*)(HMODULE, LPCSTR);
GetProcAddressFn g_real_gpa = nullptr;
using XrGipa = int(__stdcall*)(uint64_t instance, const char* name, void(__stdcall** fn)()); // XRAPI_PTR = stdcall
XrGipa g_loader_gipa = nullptr;
bool g_loader_failed = false;
std::recursive_mutex g_xr_mu;

bool FileHas(const wchar_t* path, const char* a, const char* b, bool* has_b) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool has_a = false;
    *has_b = false;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart < (64ll << 20)) {
        HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (m) {
            if (auto* v = (const char*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0)) {
                const size_t n = (size_t)sz.QuadPart, la = strlen(a), lb = strlen(b);
                for (size_t i = 0; i + la <= n; ++i) {
                    if (v[i] != 'x') continue;
                    if (!has_a && memcmp(v + i, a, la) == 0) has_a = true;
                    else if (!*has_b && i + lb <= n && memcmp(v + i, b, lb) == 0) *has_b = true;
                    if (has_a && *has_b) break;
                }
                UnmapViewOfFile(v);
            }
            CloseHandle(m);
        }
    }
    CloseHandle(f);
    return has_a;
}

// Does module `caller` talk to OpenXR runtimes itself, with no loader of its own?
bool LoaderlessXrClient(HMODULE caller) {
    static std::vector<std::pair<HMODULE, bool>> cache;
    for (auto& [m, v] : cache) if (m == caller) return v;
    bool v = false;
    if (caller != g_self && !g_real_gpa(caller, "xrCreateInstance") && !g_real_gpa(caller, "xrNegotiateLoaderApiLayerInterface") &&
        !g_real_gpa(caller, "xrNegotiateLoaderRuntimeInterface")) {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(caller, path, MAX_PATH);
        bool layer_api = false;
        // A loader linked in statically (UEVR, OVRPlugin...) looks for API layers too: it loads ours already
        v = FileHas(path, "xrNegotiateLoaderRuntimeInterface", "xrNegotiateLoaderApiLayerInterface", &layer_api) && !layer_api;
    }
    cache.push_back({caller, v});
    return v;
}

XrGipa LoaderGipa() {
    if (g_loader_gipa || g_loader_failed) return g_loader_gipa;
    wchar_t dir[MAX_PATH] = {};
    GetModuleFileNameW(g_self, dir, MAX_PATH);
    if (wchar_t* sl = wcsrchr(dir, L'\\')) *sl = 0;
    std::wstring base = dir;
    const size_t k = base.find_last_of(L'\\');
    if (k != std::wstring::npos && _wcsicmp(base.c_str() + k + 1, L"hook") == 0) base.resize(k);
    const std::wstring path = base + (sizeof(void*) == 8 ? L"\\extras\\openxr_loader\\x64\\openxr_loader.dll"
                                                         : L"\\extras\\openxr_loader\\x86\\openxr_loader.dll");
    HMODULE m = g_real_load ? g_real_load(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH) : nullptr;
    g_loader_gipa = m ? (XrGipa)(void*)g_real_gpa(m, "xrGetInstanceProcAddr") : nullptr;
    g_loader_failed = !g_loader_gipa;
    if (g_loader_failed) Log("openxr: %ls could not be loaded (%lu) - a mod that skips the OpenXR loader gets no DLSS 5", path.c_str(), GetLastError());
    return g_loader_gipa;
}

struct XrLoaderInfo { int type; uint32_t ver; size_t size; uint32_t min_if, max_if; uint64_t min_api, max_api; };
struct XrRuntimeRequest { int type; uint32_t ver; size_t size; uint32_t runtime_if; uint64_t runtime_api; XrGipa gipa; };

int __stdcall ShimNegotiate(const XrLoaderInfo* li, XrRuntimeRequest* rr) {
    if (!li || !rr || !g_loader_gipa) return -1; // XR_ERROR_VALIDATION_FAILURE
    rr->runtime_if = 1;
    const uint64_t v1_1 = (1ull << 48) | (1ull << 32); // XR_MAKE_VERSION(1, 1, 0)
    rr->runtime_api = li->max_api < v1_1 ? li->max_api : v1_1;
    if (rr->runtime_api < li->min_api) rr->runtime_api = li->min_api;
    rr->gipa = g_loader_gipa;
    return 0;
}

GetProcAddressFn g_real_gpa_k32 = nullptr; // kernel32's export (a stub that skips kernelbase's export)
FARPROC Redirect(HMODULE m, LPCSTR name, FARPROC r, void* ret);
FARPROC WINAPI HookGetProcAddress(HMODULE m, LPCSTR name) {
    return Redirect(m, name, g_real_gpa(m, name), __builtin_return_address(0));
}
FARPROC WINAPI HookGetProcAddressK32(HMODULE m, LPCSTR name) {
    return Redirect(m, name, (g_real_gpa_k32 ? g_real_gpa_k32 : g_real_gpa)(m, name), __builtin_return_address(0));
}
FARPROC Redirect(HMODULE m, LPCSTR name, FARPROC r, void* ret) {
    if (!r || !name || !HIWORD((ULONG_PTR)name) || name[0] != 'x' || name[1] != 'r') return r;
    const bool neg = strcmp(name, "xrNegotiateLoaderRuntimeInterface") == 0;
    if (!neg && strcmp(name, "xrGetInstanceProcAddr") != 0) return r;
    // asked of a runtime (it negotiates with loaders), by a module that is no loader or layer
    if (!g_real_gpa(m, "xrNegotiateLoaderRuntimeInterface") || g_real_gpa(m, "xrNegotiateLoaderApiLayerInterface") ||
        g_real_gpa(m, "xrCreateInstance"))
        return r;
    HMODULE caller = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)ret, &caller) || !caller || caller == m)
        return r;
    const Settings& st = Runtime::Get().Current();
    if (!st.openxr) return r;
    std::lock_guard<std::recursive_mutex> l(g_xr_mu);
    if (!LoaderlessXrClient(caller) || !LoaderGipa()) return r;
    wchar_t cn[MAX_PATH] = {};
    GetModuleFileNameW(caller, cn, MAX_PATH);
    const wchar_t* sl = wcsrchr(cn, L'\\');
    Log("openxr: %ls talks to the OpenXR runtime directly (no OpenXR loader) - it gets the OpenXR loader's %s, "
        "so DLSS 5's OpenXR layer runs", sl ? sl + 1 : cn, neg ? "negotiation" : "entry point");
    hook::g_xr_routed = true;
    return neg ? (FARPROC)(void*)&ShimNegotiate : (FARPROC)(void*)g_loader_gipa;
}

// Installs the GetProcAddress redirect only in processes that have such a
// module, among the modules of the game's folder (proxy DLLs, ASI mods).
void* g_gpa_target = nullptr;     // kernelbase!GetProcAddress
void* g_gpa_target_k32 = nullptr; // kernel32!GetProcAddress, when it is not the same function
std::atomic<bool> g_gpa_hooked{false};
// Only in a process the agent marked (it read the game folder's DLLs, off
// the game's threads): no file is read here while a game or mod starts.
void ScanForLoaderlessXr() {
    if (g_gpa_hooked || !g_gpa_target || !hook::g_mh_ok) return;
    wchar_t name[96];
    swprintf(name, 96, L"Local\\" APP_ID_W L".XrMod.%lu", GetCurrentProcessId());
    HANDLE flag = OpenEventW(SYNCHRONIZE, FALSE, name);
    if (!flag) return;
    CloseHandle(flag);
    std::lock_guard<std::recursive_mutex> l(g_xr_mu);
    if (g_gpa_hooked) return;
    if (!AntiCheatInProcess().empty()) return;
    Log("openxr: the agent found a mod here that can load the OpenXR runtime without the OpenXR loader - watching for it");
    { // (4.6.6) came too late? the runtime is loaded already, with no OpenXR loader in the process
        HMODULE mods[512];
        DWORD need = 0;
        if (!GetModuleHandleW(L"openxr_loader.dll") && EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need))
            for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 512; ++i)
                if (mods[i] != g_self && GetProcAddress(mods[i], "xrNegotiateLoaderRuntimeInterface") &&
                    !GetProcAddress(mods[i], "xrNegotiateLoaderApiLayerInterface")) {
                    Log("openxr: the OpenXR runtime was loaded before " APP_NAME " got here - the mod keeps talking to it "
                        "directly this time (no OpenXR layer); from the next start of the game it goes through the loader");
                    break;
                }
    }
    g_gpa_hooked = true;
    // the trampoline is in place before the hook goes live (other threads call GetProcAddress meanwhile)
    void* orig = nullptr;
    MH_STATUS st = MH_CreateHook(g_gpa_target, (void*)&HookGetProcAddress, &orig);
    if (st == MH_OK) {
        g_real_gpa = (GetProcAddressFn)orig;
        st = MH_EnableHook(g_gpa_target);
        if (st != MH_OK) g_real_gpa = &GetProcAddress;
    }
    Log("hook GetProcAddress: %s", st == MH_OK ? "ok" : MH_StatusToString(st));
    if (g_gpa_target_k32) {
        void* o2 = nullptr;
        MH_STATUS s2 = MH_CreateHook(g_gpa_target_k32, (void*)&HookGetProcAddressK32, &o2);
        if (s2 == MH_OK) {
            g_real_gpa_k32 = (GetProcAddressFn)o2;
            s2 = MH_EnableHook(g_gpa_target_k32);
        }
        Log("hook kernel32 GetProcAddress: %s", s2 == MH_OK ? "ok" : MH_StatusToString(s2));
    }
}

void Start() {
    // One hook per process: the agent may inject into a game that also has the
    // per-game dxgi.dll / version.dll copy.
    wchar_t guard[64];
    swprintf(guard, 64, L"Local\\" APP_ID_W L".Hook.%lu", GetCurrentProcessId());
    HANDLE g = CreateMutexW(nullptr, FALSE, guard);
    if (g && GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(g); return; }
    // a leftover hook of NeuralVR (this app's name before 1.8) in the same game
    swprintf(guard, 64, L"Local\\NeuralVR.Hook.%lu", GetCurrentProcessId());
    HANDLE old = CreateMutexW(nullptr, FALSE, guard);
    if (old && GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(old); return; }
    LogInit("hook");
    InstallCrashLog();
    Runtime::Get().OnlyWithApp();
    const Settings& s = Runtime::Get().Current();
    Log(APP_NAME " hook loaded (%s, %d-bit; OpenVR %s, Oculus %s)", nvr_proxy_dll, (int)(sizeof(void*) * 8),
        s.openvr ? "on" : "off", s.oculus ? "on" : "off");
    hook::g_mh_ok = MH_Initialize() == MH_OK;
    if (!hook::g_mh_ok) { Log("MinHook init failed"); return; }
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    void* target = kb ? (void*)GetProcAddress(kb, "LoadLibraryExW") : nullptr;
    if (!target) target = (void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryExW");
    g_real_load = (LoadLibraryExWFn)hook::Install(target, (void*)&HookLoadLibraryExW, "LoadLibraryExW");
    g_real_gpa = &GetProcAddress;
    g_gpa_target = kb ? (void*)GetProcAddress(kb, "GetProcAddress") : nullptr;
    g_gpa_target_k32 = (void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetProcAddress");
    if (!g_gpa_target) std::swap(g_gpa_target, g_gpa_target_k32);
    if (g_gpa_target_k32 == g_gpa_target) g_gpa_target_k32 = nullptr;
    ScanForLoaderlessXr(); // marked by the agent: a mod here skips the OpenXR loader
    CheckModules(); // statically linked openvr_api.dll is already loaded
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_DETACH && reserved) LogProcessExiting(); // (4.7.1: the process ends - log.hpp)
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = module;
        DisableThreadLibraryCalls(module);
        volatile char keep = nvr_hook_marker[0];
        (void)keep;
        // injected: stay loaded for the life of the process
        HMODULE pin = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&DllMain, &pin);
        Start();
    }
    return TRUE;
}
