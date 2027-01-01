// Neural Rendering VR - GPL-3.0-or-later
#include "remote_env.hpp"
#include <winternl.h>
#include <vector>
#include <cwctype>

namespace nvr {
namespace {

#ifdef _WIN64
const wchar_t* const kNames[] = {L"DISABLE_XR_APILAYER_" APP_ID_UPPER_W L"_64", L"DISABLE_XR_APILAYER_" APP_ID_UPPER_W};
const wchar_t* const kDll = APP_ID_W L"_EnvFix.dll";
constexpr SIZE_T kParamsInPeb = 0x20, kEnvInParams = 0x80, kEnvSizeInParams = 0x3F0;
#else
const wchar_t* const kNames[] = {L"DISABLE_XR_APILAYER_" APP_ID_UPPER_W L"_32", L"DISABLE_XR_APILAYER_" APP_ID_UPPER_W};
const wchar_t* const kDll = APP_ID_W L"_EnvFix32.dll";
constexpr SIZE_T kParamsInPeb = 0x10, kEnvInParams = 0x48, kEnvSizeInParams = 0x290;
#endif

std::wstring ModuleDir() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&ModuleDir, &self);
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(self, p, MAX_PATH);
    std::wstring d(p);
    return d.substr(0, d.find_last_of(L'\\'));
}

bool IsFile(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// The environment block of `p` (UTF-16, double-NUL terminated); empty on failure
std::vector<wchar_t> ReadEnvironment(HANDLE p) {
    using Query = NTSTATUS(NTAPI*)(HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);
    static auto query = (Query)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess");
    if (!query) return {};
    PROCESS_BASIC_INFORMATION pbi{};
    if (query(p, ProcessBasicInformation, &pbi, sizeof pbi, nullptr) != 0 || !pbi.PebBaseAddress) return {};
    uintptr_t params = 0, env = 0;
    SIZE_T env_size = 0, got = 0;
    if (!ReadProcessMemory(p, (char*)pbi.PebBaseAddress + kParamsInPeb, &params, sizeof params, &got) || !params) return {};
    if (!ReadProcessMemory(p, (char*)params + kEnvInParams, &env, sizeof env, &got) || !env) return {};
    if (!ReadProcessMemory(p, (char*)params + kEnvSizeInParams, &env_size, sizeof env_size, &got)) env_size = 0;
    if (env_size == 0 || env_size > (1u << 20)) env_size = 64 * 1024;
    std::vector<wchar_t> block(env_size / sizeof(wchar_t) + 2, 0);
    // the block may end before env_size (or the page): read what can be read
    SIZE_T want = env_size;
    while (want >= 4096 && !ReadProcessMemory(p, (void*)env, block.data(), want, &got)) want /= 2;
    if (want < 4096 && !ReadProcessMemory(p, (void*)env, block.data(), want, &got)) return {};
    block.resize(got / sizeof(wchar_t) + 2, 0);
    block[block.size() - 1] = block[block.size() - 2] = 0;
    return block;
}

bool StartsWithName(const wchar_t* entry, const wchar_t* name) {
    size_t i = 0;
    for (; name[i]; ++i)
        if (!entry[i] || towupper(entry[i]) != towupper(name[i])) return false;
    return entry[i] == L'=';
}

} // namespace

std::wstring RemoteLayerSwitchOff(HANDLE p) {
    const std::vector<wchar_t> env = ReadEnvironment(p);
    for (size_t i = 0; i + 1 < env.size() && env[i];) {
        const wchar_t* e = &env[i];
        for (const wchar_t* n : kNames)
            if (StartsWithName(e, n)) return n;
        while (i < env.size() && env[i]) ++i;
        ++i;
    }
    return {};
}

std::wstring EnvFixDll() {
    wchar_t pd[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    const std::wstring dir = ModuleDir();
    for (const std::wstring& d : {dir, dir + L"\\layer", dir + L"\\..\\layer",
                                  (n ? std::wstring(pd) : std::wstring(L"C:\\ProgramData")) + L"\\" APP_ID_W L"\\layer"}) {
        const std::wstring p = d + L"\\" + kDll;
        if (IsFile(p)) return p;
    }
    return {};
}

bool ClearRemoteLayerSwitchOff(DWORD pid, std::wstring* why) {
    auto fail = [&](const wchar_t* w) { if (why) *why = w; return false; };
    const std::wstring dll = EnvFixDll();
    if (dll.empty()) return fail(APP_ID_W L"_EnvFix.dll not found (reinstall)");
    HANDLE p = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE |
                               PROCESS_VM_READ, FALSE, pid);
    if (!p) return fail(L"the process cannot be opened (runs as administrator?)");
    // XRBridge32 3.2 and later drop a game's layer switch-offs in their host by
    // themselves: then there is nothing to inject.
    if (RemoteLayerSwitchOff(p).empty()) {
        CloseHandle(p);
        if (why) *why = L"already clear (the process removed it itself)";
        return true;
    }
    bool ok = false;
    const SIZE_T bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* mem = VirtualAllocEx(p, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (mem && WriteProcessMemory(p, mem, dll.c_str(), bytes, nullptr)) {
        auto load = (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
        if (HANDLE t = CreateRemoteThread(p, nullptr, 0, load, mem, 0, nullptr)) {
            WaitForSingleObject(t, 3000);
            CloseHandle(t);
            ok = RemoteLayerSwitchOff(p).empty();
            if (!ok && why) *why = L"the variable is still set";
        } else if (why) *why = L"CreateRemoteThread failed";
    }
    if (mem) VirtualFreeEx(p, mem, 0, MEM_RELEASE);
    CloseHandle(p);
    return ok;
}

} // namespace nvr
