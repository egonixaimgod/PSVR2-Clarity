// Neural Rendering VR - GPL-3.0-or-later
//
// Live status from the VR layers to the control app: one shared-memory block
// ("Local\PSVR2Clarity.Status3": the number is the layout's) with a slot per running VR process.
#pragma once
#include <windows.h>
#include <cstdint>

namespace nvr {

constexpr uint32_t kStatusMagic = 0x5256524Eu; // "NVRV"
constexpr uint32_t kStatusVersion = 3;
constexpr int kStatusSlots = 8;

enum class NrState : uint32_t {
    Idle = 0,          // loaded, waiting for frames
    Running = 1,       // processing frames
    Bypassed = 2,      // turned off (master / runtime toggle / hotkey)
    MissingDll = 3,    // nvngx_dlssnr.dll not found
    InitFailed = 4,    // NGX init failed (driver / GPU / DLL version)
    FeatureFailed = 5, // feature creation failed
    EvalFailed = 6,    // evaluation failed
    Unsupported = 7,   // graphics API / format not supported
};

#pragma pack(push, 8)
struct StatusSlot {
    volatile LONG pid;          // 0 = free
    uint32_t heartbeat;         // GetTickCount() of the last update
    char exe[64];
    char api[16];               // "OpenXR", "OpenVR", "Oculus"
    char gfx[16];               // "D3D11", "D3D12", "Vulkan"
    char runtime[48];           // e.g. "SteamVR/OpenXR", "Oculus", "PimaxXR"
    uint32_t state;             // NrState
    uint32_t eye_w, eye_h;      // eye image size
    uint32_t region_w, region_h;// processed (foveal) region
    uint32_t work_w, work_h;    // NR working resolution
    float gpu_ms;               // NR GPU time per frame (both eyes)
    float fps;
    uint32_t frames;
    uint32_t gaze;              // 1 = eye tracking active
    uint32_t passes;            // DLSS-NR model passes actually running (1..2)
    char message[160];          // last notable event / error
    char detail[256];           // what ran on the last picture, for the log
};
struct StatusBlock {
    uint32_t magic;
    uint32_t version;
    StatusSlot slots[kStatusSlots];
};
#pragma pack(pop)

// Process side (layers)
class StatusWriter {
public:
    bool Open(const char* api);
    StatusSlot* Slot() { return slot_; }
    void SetMessage(const char* fmt, ...);
    void Touch();
    void Close();
    ~StatusWriter() { Close(); }
private:
    HANDLE map_ = nullptr;
    StatusBlock* block_ = nullptr;
    StatusSlot* slot_ = nullptr;
};

// Control-app side
class StatusReader {
public:
    const StatusBlock* Get(); // nullptr until any layer created the block
    ~StatusReader();
private:
    HANDLE map_ = nullptr;
    StatusBlock* block_ = nullptr;
};

const char* NrStateText(uint32_t s);

} // namespace nvr
