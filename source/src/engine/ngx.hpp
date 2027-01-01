// Neural Rendering VR - GPL-3.0-or-later
//
// Loader for NVIDIA's DLSS-NR runtime (nvngx_dlssnr.dll, "DLSS 5", NGX
// feature 18). The DLL is NOT shipped with PSVR2 Clarity - the user supplies it.
//
// The NR feature contract (feature id 18, the DLSSNR.* parameter names, the
// Init_Ext entry point and the caller-identity requirement) follows the GPL-3
// reference implementation in CheekyFoveatedDLSS
// (https://github.com/ClarkCheekyKent/CheekyFoveatedDLSS).
//
// NVSDK_NGX_Parameter is a C++ interface with overloaded virtual methods. MSVC
// groups overloads and emits them in reverse declaration order, GCC does not,
// so this file talks to it through an explicit MSVC-ordered slot table (and
// verifies the layout at run time) instead of a C++ declaration.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <string>

namespace nvr::ngx {

using Result = uint32_t;
inline bool Ok(Result r) { return (r & 0xFFF00000u) != 0xBAD00000u; }
constexpr Result kSuccess = 0x1u;
constexpr Result kFail = 0xBAD00000u;

struct Handle;            // NVSDK_NGX_Handle (opaque)
struct Parameter;         // NVSDK_NGX_Parameter (opaque; accessed through Params)

// Thin wrapper that calls an NVSDK_NGX_Parameter through its vtable.
class Params {
public:
    explicit Params(Parameter* p = nullptr) : p_(p) {}
    Parameter* raw() const { return p_; }
    void SetU(const char* k, unsigned v) const;
    void SetI(const char* k, int v) const;
    void SetF(const char* k, float v) const;
    void SetULL(const char* k, unsigned long long v) const;
    void SetP(const char* k, void* v) const;
    void SetRes(const char* k, ID3D12Resource* v) const;
    Result GetU(const char* k, unsigned* v) const;
    Result GetF(const char* k, float* v) const;
private:
    Parameter* p_;
};

class Runtime {
public:
    // Load nvngx_dlssnr.dll and initialise NGX on `device`. `dll_path` may be
    // empty (searched next to the layer DLL and in %LOCALAPPDATA%\PSVR2 Clarity).
    bool Init(ID3D12Device* device, const std::wstring& dll_path, uint64_t app_id);
    // Another NGX feature DLL instead of DLSS-NR (DLSS Frame Generation: nvngx_dlssg.dll,
    // feature 11). Before Init. No architecture filter for those.
    void Configure(const wchar_t* dll_name, uint32_t feature) { dll_name_ = dll_name; feature_ = feature; is_nr_ = false; }
    // Let the NR runtime run on Turing / Ampere / Ada (see SetupArchGate). Before Init.
    void SetArchGate(bool on) { arch_gate_ = on; }
    // Did the NR runtime ask for the architecture and get the Blackwell answer?
    static bool ArchSpoofed();
    bool Ready() const { return ready_; }
    bool Missing() const { return missing_; }
    const std::string& Error() const { return error_; }
    const std::wstring& LoadedPath() const { return path_; }

    Params Allocate();
    void Destroy(Params p);
    Result Create(ID3D12GraphicsCommandList* list, Params p, Handle** out);
    Result Evaluate(ID3D12GraphicsCommandList* list, Handle* h, Params p);
    void Release(Handle* h);

private:
    bool arch_gate_ = true;
    const wchar_t* dll_name_ = L"nvngx_dlssnr.dll";
    uint32_t feature_ = 18;
    bool is_nr_ = true;
    bool ready_ = false, missing_ = false;
    std::string error_;
    std::wstring path_;
    HMODULE module_ = nullptr;
    using InitExtFn = Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, uint32_t, const void*);
    using AllocFn = Result (*)(Parameter**);
    using DestroyFn = Result (*)(Parameter*);
    using CreateFn = Result (*)(ID3D12GraphicsCommandList*, uint32_t, Parameter*, Handle**);
    using EvalFn = Result (*)(ID3D12GraphicsCommandList*, const Handle*, const Parameter*, void*);
    using ReleaseFn = Result (*)(Handle*);
    InitExtFn init_ = nullptr;
    AllocFn alloc_ = nullptr;
    DestroyFn destroy_ = nullptr;
    CreateFn create_ = nullptr;
    EvalFn eval_ = nullptr;
    ReleaseFn release_ = nullptr;
    bool own_params_ = false;
};

// Own NVSDK_NGX_Parameter implementation (MSVC vtable layout). Used when
// neither the NR runtime nor a loaded NGX core exports AllocateParameters.
Parameter* CreateOwnParameter();
void DestroyOwnParameter(Parameter* p);

// Slot layout probe: picks MSVC or declaration order for a foreign Parameter.
bool ProbeLayout(Parameter* p);

constexpr uint32_t kFeatureNR = 18;
constexpr uint32_t kFeatureFrameGeneration = 11; // DLSS Frame Generation (nvngx_dlssg.dll)
constexpr uint32_t kFeatureSuperSampling = 1;    // DLSS Super Resolution / DLAA (nvngx_dlss.dll)
constexpr uint32_t kFeatureVideoSuperRes = 16;     // RTX Video Super Resolution (nvngx_vsr.dll)
constexpr uint32_t kFeatureRayReconstruction = 13; // DLSS Ray Reconstruction (nvngx_dlssd.dll)

} // namespace nvr::ngx
