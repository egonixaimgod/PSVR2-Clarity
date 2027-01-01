// Neural Rendering VR - GPL-3.0-or-later
#include "ngx.hpp"
#include "../common/log.hpp"
#include "../common/settings.hpp"
#include <atomic>
#include <cstring>
#include <psapi.h>
#include <map>
#include <mutex>
#include <string>

namespace nvr::ngx {

// ---------------------------------------------------------------------------
// NVSDK_NGX_Parameter vtable slots
// ---------------------------------------------------------------------------
struct Layout {
    int setVoid, setD12, setD11, setI, setU, setD, setF, setULL;
    int getVoid, getD12, getD11, getI, getU, getD, getF, getULL;
    int reset;
};
// MSVC: overloads grouped, reverse declaration order.
static constexpr Layout kMsvc{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
// Declaration order (Itanium-style), kept as a fallback.
static constexpr Layout kDecl{7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8, 16};
static Layout g_layout = kMsvc;

template <class F>
static F Slot(Parameter* p, int i) {
    void** vt = *reinterpret_cast<void***>(p);
    return reinterpret_cast<F>(vt[i]);
}

void Params::SetU(const char* k, unsigned v) const {
    if (p_) Slot<void (*)(Parameter*, const char*, unsigned)>(p_, g_layout.setU)(p_, k, v);
}
void Params::SetI(const char* k, int v) const {
    if (p_) Slot<void (*)(Parameter*, const char*, int)>(p_, g_layout.setI)(p_, k, v);
}
void Params::SetF(const char* k, float v) const {
    if (p_) Slot<void (*)(Parameter*, const char*, float)>(p_, g_layout.setF)(p_, k, v);
}
void Params::SetULL(const char* k, unsigned long long v) const {
    if (p_) Slot<void (*)(Parameter*, const char*, unsigned long long)>(p_, g_layout.setULL)(p_, k, v);
}
void Params::SetP(const char* k, void* v) const {
    if (p_) Slot<void (*)(Parameter*, const char*, void*)>(p_, g_layout.setVoid)(p_, k, v);
}
void Params::SetRes(const char* k, ID3D12Resource* v) const {
    if (p_) Slot<void (*)(Parameter*, const char*, ID3D12Resource*)>(p_, g_layout.setD12)(p_, k, v);
}
Result Params::GetU(const char* k, unsigned* v) const {
    return p_ ? Slot<Result (*)(Parameter*, const char*, unsigned*)>(p_, g_layout.getU)(p_, k, v) : kFail;
}
Result Params::GetF(const char* k, float* v) const {
    return p_ ? Slot<Result (*)(Parameter*, const char*, float*)>(p_, g_layout.getF)(p_, k, v) : kFail;
}

bool ProbeLayout(Parameter* p) {
    for (const Layout* l : {&kMsvc, &kDecl}) {
        alignas(16) unsigned char buf[16] = {};
        Slot<void (*)(Parameter*, const char*, float)>(p, l->setF)(p, APP_ID ".Probe", 1234.5f);
        Result r = Slot<Result (*)(Parameter*, const char*, float*)>(p, l->getF)(p, APP_ID ".Probe", (float*)buf);
        float f;
        memcpy(&f, buf, sizeof f);
        if (Ok(r) && f == 1234.5f) {
            g_layout = *l;
            Log("NGX parameter layout: %s", l == &kMsvc ? "MSVC" : "declaration order");
            return true;
        }
    }
    Log("NGX parameter layout probe inconclusive; assuming MSVC");
    g_layout = kMsvc;
    return false;
}

// ---------------------------------------------------------------------------
// Own parameter map with an MSVC-compatible vtable
// ---------------------------------------------------------------------------
namespace {

struct Value {
    enum Type { U64, F32, F64, U32, I32, PTR } type = U32;
    union { unsigned long long u64; float f32; double f64; unsigned u32; int i32; void* ptr; };
    Value() : u64(0) {}
};

struct OwnParam {
    void** vtable;
    std::map<std::string, Value>* data;
    std::mutex* mutex;
};

Value* Find(OwnParam* s, const char* k) {
    auto it = s->data->find(k);
    return it == s->data->end() ? nullptr : &it->second;
}
template <class T>
void Put(OwnParam* s, const char* k, Value::Type t, T v) {
    std::lock_guard<std::mutex> l(*s->mutex);
    Value val;
    val.type = t;
    memcpy(&val.u64, &v, sizeof(T));
    (*s->data)[k] = val;
}
bool AsInt(const Value& v, unsigned long long& out) {
    switch (v.type) {
    case Value::U64: out = v.u64; return true;
    case Value::U32: out = v.u32; return true;
    case Value::I32: out = (unsigned long long)(long long)v.i32; return true;
    case Value::F32: out = (unsigned long long)v.f32; return true;
    case Value::F64: out = (unsigned long long)v.f64; return true;
    default: return false;
    }
}
bool AsDouble(const Value& v, double& out) {
    switch (v.type) {
    case Value::F32: out = v.f32; return true;
    case Value::F64: out = v.f64; return true;
    case Value::U32: out = v.u32; return true;
    case Value::I32: out = v.i32; return true;
    case Value::U64: out = (double)v.u64; return true;
    default: return false;
    }
}

void SetULL(OwnParam* s, const char* k, unsigned long long v) { Put(s, k, Value::U64, v); }
void SetFlt(OwnParam* s, const char* k, float v) { Put(s, k, Value::F32, v); }
void SetDbl(OwnParam* s, const char* k, double v) { Put(s, k, Value::F64, v); }
void SetUInt(OwnParam* s, const char* k, unsigned v) { Put(s, k, Value::U32, v); }
void SetInt(OwnParam* s, const char* k, int v) { Put(s, k, Value::I32, v); }
void SetPtr(OwnParam* s, const char* k, void* v) { Put(s, k, Value::PTR, v); }

Result GetULL(OwnParam* s, const char* k, unsigned long long* o) {
    std::lock_guard<std::mutex> l(*s->mutex);
    Value* v = Find(s, k);
    unsigned long long x;
    if (!v || !o || !AsInt(*v, x)) return kFail;
    *o = x;
    return kSuccess;
}
Result GetUInt(OwnParam* s, const char* k, unsigned* o) {
    unsigned long long x;
    if (!Ok(GetULL(s, k, &x)) || !o) return kFail;
    *o = (unsigned)x;
    return kSuccess;
}
Result GetInt(OwnParam* s, const char* k, int* o) {
    unsigned long long x;
    if (!Ok(GetULL(s, k, &x)) || !o) return kFail;
    *o = (int)x;
    return kSuccess;
}
Result GetDbl(OwnParam* s, const char* k, double* o) {
    std::lock_guard<std::mutex> l(*s->mutex);
    Value* v = Find(s, k);
    double x;
    if (!v || !o || !AsDouble(*v, x)) return kFail;
    *o = x;
    return kSuccess;
}
Result GetFlt(OwnParam* s, const char* k, float* o) {
    double x;
    if (!Ok(GetDbl(s, k, &x)) || !o) return kFail;
    *o = (float)x;
    return kSuccess;
}
Result GetPtr(OwnParam* s, const char* k, void** o) {
    std::lock_guard<std::mutex> l(*s->mutex);
    Value* v = Find(s, k);
    if (!v || !o) return kFail;
    if (v->type == Value::PTR || v->type == Value::U64) { *o = v->ptr; return kSuccess; }
    return kFail;
}
void ResetAll(OwnParam* s) {
    std::lock_guard<std::mutex> l(*s->mutex);
    s->data->clear();
}

void* g_own_vtable[17] = {
    (void*)&SetPtr,  (void*)&SetPtr,  (void*)&SetPtr,  (void*)&SetInt,
    (void*)&SetUInt, (void*)&SetDbl,  (void*)&SetFlt,  (void*)&SetULL,
    (void*)&GetPtr,  (void*)&GetPtr,  (void*)&GetPtr,  (void*)&GetInt,
    (void*)&GetUInt, (void*)&GetDbl,  (void*)&GetFlt,  (void*)&GetULL,
    (void*)&ResetAll,
};

} // namespace

Parameter* CreateOwnParameter() {
    auto* p = new OwnParam{g_own_vtable, new std::map<std::string, Value>(), new std::mutex()};
    return reinterpret_cast<Parameter*>(p);
}

void DestroyOwnParameter(Parameter* p) {
    auto* s = reinterpret_cast<OwnParam*>(p);
    if (!s) return;
    delete s->data;
    delete s->mutex;
    delete s;
}

// ---------------------------------------------------------------------------
// Runtime loading
// ---------------------------------------------------------------------------
namespace {

HMODULE g_self = nullptr;
using GetModuleFileNameWFn = DWORD(WINAPI*)(HMODULE, LPWSTR, DWORD);
GetModuleFileNameWFn g_real_gmfn = nullptr;

// The NR runtime checks which module is calling it. Loaded by PSVR2 Clarity it
// would see PSVR2Clarity_XR.dll / dxgi.dll; it expects NGX's loader, nvngx.dll.
DWORD WINAPI HookGetModuleFileNameW(HMODULE module, LPWSTR out, DWORD cap) {
    if (module == g_self && out && cap) {
        static const wchar_t id[] = L"nvngx.dll";
        const DWORD len = (DWORD)(std::size(id) - 1);
        if (cap <= len) { out[0] = 0; SetLastError(ERROR_INSUFFICIENT_BUFFER); return cap; }
        memcpy(out, id, sizeof id);
        return len;
    }
    return g_real_gmfn ? g_real_gmfn(module, out, cap) : 0;
}

// ---------------------------------------------------------------------------
// GPU architecture filter (written for PSVR2Clarity; see README "Credits")
//
// Shipped nvngx_dlssnr.dll builds stop at feature creation on GPUs older than
// Blackwell, after asking NVAPI for the GPU architecture. PSVR2 Clarity does not
// touch NVAPI itself. It only changes what the NR runtime DLL receives when it
// looks NVAPI up:
//
//   1. the NR runtime's import of GetProcAddress is redirected (in that DLL's
//      import table only - nothing else in the process is affected);
//   2. when it asks for "nvapi_QueryInterface", it gets PSVR2 Clarity's lookup
//      function, which hands every NVAPI function through unchanged except
//      NvAPI_GPU_GetArchInfo;
//   3. that one is wrapped: it calls the real function and, for a Turing,
//      Ampere or Ada GPU, reports the Blackwell identity as published in
//      NVIDIA's NVAPI reference (NV_GPU_ARCHITECTURE_GB200 = 0x1B0,
//      NV_GPU_ARCH_IMPLEMENTATION_GB202 = 0x2, NV_GPU_CHIP_REV_A01 = 0x11).
//
// The game, its own DLSS and every other module keep calling the real NVAPI.
// [advanced] arch_spoof=0 turns the filter off.
// ---------------------------------------------------------------------------
struct NvArchInfo { unsigned version, architecture, implementation, revision; };
using NvQueryInterfaceFn = void*(__cdecl*)(unsigned);
using NvGetArchInfoFn = int(__cdecl*)(void*, NvArchInfo*);
using GetProcAddressFn = FARPROC(WINAPI*)(HMODULE, LPCSTR);
constexpr unsigned kIdGetArchInfo = 0xD8265D24u;                       // NvAPI_GPU_GetArchInfo
constexpr unsigned kTU100 = 0x160u, kGA100 = 0x170u, kAD100 = 0x190u; // NV_GPU_ARCHITECTURE_*
constexpr unsigned kGB200 = 0x1B0u, kImplGB202 = 0x2u, kRevA01 = 0x11u;

GetProcAddressFn g_nr_real_gpa = nullptr;            // the NR runtime's original import
std::atomic<NvQueryInterfaceFn> g_real_qi{nullptr};
std::atomic<NvGetArchInfoFn> g_real_arch{nullptr};
std::atomic<int> g_arch_spoofed{0};
std::atomic<unsigned> g_arch_seen{0};

int __cdecl FilteredGetArchInfo(void* gpu, NvArchInfo* info) {
    NvGetArchInfoFn real = g_real_arch.load();
    if (!real) return -1; // NVAPI_ERROR
    const int r = real(gpu, info);
    if (r != 0 || !info) return r;
    const unsigned family = info->architecture & ~0xFu;
    if (family == kTU100 || family == kGA100 || family == kAD100) {
        g_arch_seen = info->architecture;
        info->architecture = kGB200;
        info->implementation = kImplGB202;
        info->revision = kRevA01;
        if (!g_arch_spoofed.exchange(1))
            Log("arch: the NR runtime asked for the GPU architecture: 0x%X, answered Blackwell (0x%X)", g_arch_seen.load(), kGB200);
    }
    return r;
}

void* __cdecl FilteredQueryInterface(unsigned id) {
    NvQueryInterfaceFn real = g_real_qi.load();
    void* fn = real ? real(id) : nullptr;
    if (id == kIdGetArchInfo && fn) {
        g_real_arch = (NvGetArchInfoFn)fn;
        return (void*)&FilteredGetArchInfo;
    }
    return fn;
}

FARPROC WINAPI NrGetProcAddress(HMODULE module, LPCSTR name) {
    FARPROC p = g_nr_real_gpa ? g_nr_real_gpa(module, name) : nullptr;
    // ordinals are small integers, not strings
    if (p && ((uintptr_t)name >> 16) != 0 && strcmp(name, "nvapi_QueryInterface") == 0) {
        g_real_qi = (NvQueryInterfaceFn)p;
        return (FARPROC)&FilteredQueryInterface;
    }
    return p;
}

bool PatchImport(HMODULE module, const char* name, void* repl, void** orig);

// 1 installed, -1 not possible (the NR runtime does not import GetProcAddress)
int SetupArchGate(HMODULE nr) {
    if (!PatchImport(nr, "GetProcAddress", (void*)&NrGetProcAddress, (void**)&g_nr_real_gpa) || !g_nr_real_gpa) {
        Log("arch: the NR runtime does not import GetProcAddress - no architecture filter");
        return -1;
    }
    Log("arch: filter installed in the NR runtime's imports (GPU architecture answers only for that DLL)");
    return 1;
}

bool PatchImport(HMODULE module, const char* name, void* repl, void** orig) {
    auto* base = reinterpret_cast<unsigned char*>(module);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    bool patched = false;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
        if (!d->OriginalFirstThunk || !d->FirstThunk) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            auto* ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (strcmp(reinterpret_cast<const char*>(ibn->Name), name) != 0) continue;
            void** slot = reinterpret_cast<void**>(&slots->u1.Function);
            DWORD old;
            if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) continue;
            if (orig && !*orig) *orig = *slot;
            InterlockedExchangePointer(slot, repl);
            VirtualProtect(slot, sizeof(void*), old, &old);
            patched = true;
        }
    }
    return patched;
}

std::wstring ModuleDir(HMODULE m) {
    wchar_t p[MAX_PATH * 2] = {};
    DWORD n = GetModuleFileNameW(m, p, (DWORD)std::size(p));
    std::wstring s(p, n);
    size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : s.substr(0, slash);
}

bool FileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring ProgramDataDir() {
    wchar_t b[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"ProgramData", b, MAX_PATH);
    return n ? std::wstring(b) + L"\\" APP_ID_W : L"C:\\ProgramData\\" APP_ID_W;
}

} // namespace

bool Runtime::ArchSpoofed() { return g_arch_spoofed != 0; }

bool Runtime::Init(ID3D12Device* device, const std::wstring& dll_path, uint64_t app_id) {
    if (ready_) return true;
    if (!error_.empty()) return false; // failed before; do not retry every frame
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&HookGetModuleFileNameW), &g_self);

    const std::wstring nm = dll_name_;
    std::wstring candidates[] = {
        dll_path,
        ModuleDir(g_self) + L"\\" + nm,
        ModuleDir(g_self) + L"\\runtime\\" + nm,
        DataDir() + L"\\runtime\\" + nm,
        ProgramDataDir() + L"\\runtime\\" + nm,
    };
    for (auto& c : candidates) {
        if (c.empty() || !FileExists(c)) continue;
        module_ = LoadLibraryExW(c.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (module_ && is_nr_) { // so the "another DLSS-NR mod" check never counts PSVR2 Clarity's own copy
            wchar_t loaded[MAX_PATH * 2] = {};
            GetModuleFileNameW(module_, loaded, MAX_PATH * 2);
            SetEnvironmentVariableW(L"NVR_OWN_NR", loaded);
        }
        Log("%s runtime %ls -> %s (err %lu)", is_nr_ ? "NR" : "NGX feature", c.c_str(), module_ ? "loaded" : "FAILED", module_ ? 0ul : GetLastError());
        if (module_) { path_ = c; break; }
    }
    if (!module_) {
        missing_ = true;
        char b[160];
        snprintf(b, sizeof b, "%ls not found - %s", dll_name_,
                 is_nr_ ? "set its path in " APP_ID ".exe" : "place it next to " APP_ID ".exe");
        error_ = b;
        Log("%s", error_.c_str());
        return false;
    }

    if (!PatchImport(module_, "GetModuleFileNameW", (void*)&HookGetModuleFileNameW, (void**)&g_real_gmfn)) {
        Log("warning: could not patch GetModuleFileNameW import of the NR runtime");
    }
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(module_), &pinned);

    init_ = (InitExtFn)GetProcAddress(module_, "NVSDK_NGX_D3D12_Init_Ext");
    create_ = (CreateFn)GetProcAddress(module_, "NVSDK_NGX_D3D12_CreateFeature");
    eval_ = (EvalFn)GetProcAddress(module_, "NVSDK_NGX_D3D12_EvaluateFeature");
    release_ = (ReleaseFn)GetProcAddress(module_, "NVSDK_NGX_D3D12_ReleaseFeature");
    alloc_ = (AllocFn)GetProcAddress(module_, "NVSDK_NGX_D3D12_AllocateParameters");
    destroy_ = (DestroyFn)GetProcAddress(module_, "NVSDK_NGX_D3D12_DestroyParameters");
    // Never borrow a parameter allocator from a game's own NGX core (_nvngx.dll):
    // its objects belong to another NGX instance. Without exports of our own,
    // PSVR2 Clarity's parameter map is used (the path the self-test checks).
    own_params_ = !alloc_ || !destroy_;
    if (!init_ || !create_ || !eval_ || !release_) {
        char b[160];
        snprintf(b, sizeof b, "%ls lacks the NGX D3D12 entry points (wrong file or version)", dll_name_);
        error_ = b;
        Log("%s", error_.c_str());
        return false;
    }

    if (arch_gate_ && is_nr_) SetupArchGate(module_);

    std::wstring data = DataDir();
    Result r = init_(app_id, data.c_str(), device, 0x15u, nullptr);
    Log("NVSDK_NGX_D3D12_Init_Ext(app 0x%llX) -> 0x%08X", (unsigned long long)app_id, r);
    if (g_arch_spoofed)
        Log("arch: GPU architecture 0x%X - the NR runtime was told Blackwell (0x%X); everything else sees the real value",
            g_arch_seen.load(), kGB200);
    if (!Ok(r)) {
        char buf[160];
        snprintf(buf, sizeof buf, "NGX Init_Ext failed 0x%08X - update the NVIDIA driver, turn on hardware-accelerated GPU scheduling, use an RTX GPU", r);
        error_ = buf;
        return false;
    }
    if (own_params_) Log("NGX parameters: " APP_NAME "'s own parameter map");
    else {
        Parameter* p = nullptr;
        if (Ok(alloc_(&p)) && p) { ProbeLayout(p); destroy_(p); }
    }
    ready_ = true;
    return true;
}

Params Runtime::Allocate() {
    if (own_params_) return Params(CreateOwnParameter());
    Parameter* p = nullptr;
    if (!Ok(alloc_(&p))) return Params();
    return Params(p);
}

void Runtime::Destroy(Params p) {
    if (!p.raw()) return;
    if (own_params_) DestroyOwnParameter(p.raw());
    else destroy_(p.raw());
}

Result Runtime::Create(ID3D12GraphicsCommandList* list, Params p, Handle** out) {
    return create_ ? create_(list, feature_, p.raw(), out) : kFail;
}

Result Runtime::Evaluate(ID3D12GraphicsCommandList* list, Handle* h, Params p) {
    return eval_ ? eval_(list, h, p.raw(), nullptr) : kFail;
}

void Runtime::Release(Handle* h) {
    if (h && release_) release_(h);
}

} // namespace nvr::ngx
