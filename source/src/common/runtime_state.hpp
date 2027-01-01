// Neural Rendering VR - GPL-3.0-or-later
// In-process runtime state shared by the OpenXR layer and the per-game hook:
// live settings, the in-headset hotkey, status reporting and the "claim"
// that stops two PSVR2 Clarity paths from processing the same frames (e.g. an
// OpenVR game running through OpenComposite on top of OpenXR).
#pragma once
#include <string>
#include <vector>
#include "anticheat.hpp"
#include "hotkeys.hpp"
#include "settings.hpp"
#include "status.hpp"
#include <windows.h>
#include <atomic>
#include <mutex>

namespace nvr {

enum class Api { OpenXR, OpenVR, Oculus };

class Runtime {
public:
    static Runtime& Get();
    // Poll settings (<= every 500 ms) and the hotkey. Returns current settings.
    const Settings& Tick();
    const Settings& Current() const { return *cur_.load(std::memory_order_acquire); }
    // The OpenXR layer: works only while the PSVR2 Clarity window is open. With neither "DLSS 5" nor "Without
    // DLSS 5" on, only post-processing is left (its own switch): no frame generation, depth, edge fill, eye size.
    void OnlyWithApp() { only_with_app_ = true; Gate(true); }
    // Read the settings file again now (a new OpenXR instance in a process that keeps the layer
    // loaded starts from the file as it is, like a freshly loaded layer)
    const Settings& Reload();
    // Is processing on for `api` right now (master or post-only + runtime toggle + claim)?
    bool Active(Api api);
    // 3D Strength x World Scale: factor for the eye distance the game renders
    // with (1 = unchanged; > 1 deeper / the world smaller, < 1 the world bigger).
    float StereoScale(Api api) const {
        const Settings& s = Current();
        const bool on = api == Api::OpenXR ? s.openxr : api == Api::OpenVR ? s.openvr : s.oculus;
        if (!on) return 1.f;
        float k = 1.f;
        // (3D Strength no longer widens the eye distance: it shifts the projection (a depth
        // boost) - see DepthShiftTan in the layers)
        // OpenXR Toolkit's world scale: eye distance / scale
        if (s.world_on) k /= s.world_scale < 0.25f ? 0.25f : s.world_scale > 2.5f ? 2.5f : s.world_scale;
        return k;
    }
    // Camera (VR panel): the game's centre moved by o (metres, tracking space). False = none.
    bool CameraOffset(Api api, float o[3]) const {
        const Settings& s = Current();
        const bool on = api == Api::OpenXR ? s.openxr : api == Api::OpenVR ? s.openvr : s.oculus;
        o[0] = s.cam_x; o[1] = s.cam_y; o[2] = s.cam_z;
        return on && (o[0] != 0.f || o[1] != 0.f || o[2] != 0.f);
    }
    // Mark that `api` processes this process' frames; other paths stand down.
    void Claim(Api api);
    StatusWriter& Status() { return status_; }
    // Per-frame status update (fps, engine state). `gfx`/`runtime` may be null.
    void FrameDone(Api api, const char* gfx, const char* runtime_name, bool gaze);
private:
    Runtime();
    Settings settings_; // as in config.ini (the engine, the VR panel and the hotkeys save these)
    Settings gated_[2]; // what the layer may do now (two: another thread may still read the last one)
    std::atomic<const Settings*> cur_{&settings_};
    int gate_ = -1, gated_i_ = 0;
    bool only_with_app_ = false;
    const Settings& Gate(bool changed);
    SettingsWatcher watcher_;
    StatusWriter status_;
    bool status_open_ = false;
    HotkeyService hotkeys_{"game"};
    int claimed_ = -1;
    bool other_nr_ = false;
    int why_off_[3] = {-1, -1, -1}; // last reason each path was off (logged when it changes)
    bool Off(Api api, int why);
    ULONGLONG other_nr_next_ = 0;
    uint32_t frames_ = 0;
    ULONGLONG fps_t0_ = 0;
    ULONGLONG next_status_ = 0;
    uint32_t fps_frames_ = 0;
    float fps_ = 0;
    // For the log: how the last seconds went, and what ran (a line every five seconds)
    void Trace(Api api, const StatusSlot& slot, bool gaze);
    bool dumped_ = false;
    Settings logged_;
    std::vector<float> frame_ms_;
    LONGLONG trace_last_ = 0, trace_at_ = 0;
    LONG out0_ = 0, gen0_ = 0, made0_ = 0;
    uint64_t vrs0_ = 0;
    uint32_t gaze_n_ = 0;
    std::string last_msg_, last_eye_;
};

const char* ApiName(Api a);
// The PSVR2 Clarity window is open (looked at twice a second)
bool AppOpen(bool now = false);

// The OpenXR layer marks every process it is loaded into (also apps with a
// statically linked OpenXR loader, which has no openxr_loader.dll). The
// OpenVR / LibOVR hook leaves such processes to the layer: Meta's OpenXR
// runtime lives in LibOVRRT*_1.dll and SteamVR's in vrclient*.dll, so their
// internal calls must never be mistaken for a native game's frames.
void MarkOpenXrProcess();
bool IsOpenXrProcess(DWORD pid = 0); // 0 = this process
// Name of a loaded anti-cheat client module in this process (empty if none):
// PSVR2 Clarity then stays out of the way (never processes frames there).
std::wstring AntiCheatInProcess();
// Full path of a DLSS-NR runtime loaded in this process by another mod
// (OFXR-Bridge's Neural Rendering, the OptiScaler DLSS-NR forks,
// CheekyFoveatedDLSS...), or empty. PSVR2 Clarity's own copy is ignored.
std::wstring OtherDlssNrInProcess();
void OpenXrMarkerName(DWORD pid, wchar_t* out, size_t n);

} // namespace nvr
