// Neural Rendering VR - GPL-3.0-or-later
#include "../bridge/game_vrs.hpp"
#include "fps_meter.hpp"
#include "runtime_state.hpp"
#include "pvr_gaze.hpp"
#include "ofxr_compat.hpp"
#include <psapi.h>
#include <cwctype>
#include "log.hpp"
#include "secattr.hpp"
#include "../bridge/bridge.hpp"
#include <cstdio>
#include <cstring>
#include <mutex>
#include <algorithm>
#include <string>

namespace nvr {

const char* ApiName(Api a) {
    switch (a) {
    case Api::OpenXR: return "OpenXR";
    case Api::OpenVR: return "OpenVR";
    case Api::Oculus: return "Oculus";
    }
    return "?";
}

bool AppOpen(bool now) {
    static std::atomic<ULONGLONG> next{0};
    static std::atomic<bool> open{false};
    const ULONGLONG t = GetTickCount64();
    if (!now && t < next.load(std::memory_order_relaxed)) return open.load(std::memory_order_relaxed);
    next.store(t + 500, std::memory_order_relaxed);
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\" APP_ID_W L".ControlPanel");
    const bool on = m || GetLastError() == ERROR_ACCESS_DENIED; // (opened as administrator: it only shows that it exists)
    if (m) CloseHandle(m);
    open.store(on, std::memory_order_relaxed);
    return on;
}

const Settings& Runtime::Gate(bool changed) {
    const int want = !only_with_app_ ? 2 : !AppOpen() ? 0 : settings_.enabled ? 2 : 1;
    if (want == gate_ && !changed) return Current();
    if (!only_with_app_) cur_.store(&settings_, std::memory_order_release);
    else if (want == 2) {
        cur_.store(&settings_, std::memory_order_release);
    } else {
        Settings& s = gated_[gated_i_ ^= 1];
        s = settings_;
        s.enabled = false;
        s.fg_on = false;
        s.fill_mode = 0;
        s.vrs = false;
        s.depth_boost = false;
        s.world_on = false;
        s.cam_x = s.cam_y = s.cam_z = 0.f;
        s.eye_width = 0;
        if (want == 0) { s.openxr = false; s.post = false; }
        cur_.store(&s, std::memory_order_release);
    }
    if (want != gate_ && only_with_app_)
        Log("gate: %s", want == 0 ? "the " APP_NAME " window is closed - nothing runs"
                      : want == 1 ? "DLSS 5 and Without DLSS 5 are both off - only post-processing may run, on its own switch"
                      : settings_.dlss_only ? "Without DLSS 5 is on" : "DLSS 5 is on");
    gate_ = want;
    return Current();
}

void OpenXrMarkerName(DWORD pid, wchar_t* out, size_t n) { swprintf(out, n, L"Local\\" APP_ID_W L".XR.%lu", pid); }

void MarkOpenXrProcess() {
    static bool done = false;
    if (done) return;
    done = true;
    wchar_t name[64];
    OpenXrMarkerName(GetCurrentProcessId(), name, 64);
    CreateMutexW(OpenSecurity(), FALSE, name); // leaked on purpose: process lifetime
}

bool IsOpenXrProcess(DWORD pid) {
    wchar_t name[64];
    OpenXrMarkerName(pid ? pid : GetCurrentProcessId(), name, 64);
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, name);
    if (h) CloseHandle(h);
    return h != nullptr;
}

// Per-process claim block, shared by the PSVR2 Clarity modules loaded in this
// process (OpenXR layer, OpenVR/LibOVR hook): when each path last processed a
// frame. A claim expires 2 s after the last frame, so a process that switches
// from OpenVR to OpenXR (e.g. UEVR changing runtime) is not locked out.
struct ClaimBlock { volatile LONG64 tick[3]; };

static ClaimBlock* Claims() {
    static ClaimBlock* block = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        wchar_t name[64];
        swprintf(name, 64, L"Local\\" APP_ID_W L".Claim.%lu", GetCurrentProcessId());
        HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(ClaimBlock), name);
        if (m) block = (ClaimBlock*)MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(ClaimBlock)); // process lifetime
    }
    return block;
}

Runtime& Runtime::Get() {
    static Runtime* r = new Runtime(); // process lifetime
    return *r;
}

Runtime::Runtime() {
    LoadSettings(settings_);
    watcher_.Poll(settings_);
    LogEnable(settings_.log);
}

const Settings& Runtime::Reload() {
    Settings fresh;
    LoadSettings(fresh);
    UseProfile(fresh, ThisProcessGame()); // (Poll below sees no newer file: without this the game's own values were lost here)
    settings_ = fresh;
    watcher_.Poll(settings_); // (its file time: no second reload)
    LogEnable(settings_.log);
    if (EngineApi* e = LastEngine()) e->Configure(settings_);
    return Gate(true);
}

const Settings& Runtime::Tick() {
    bool changed = false;
    if (watcher_.Poll(settings_)) {
        changed = true;
        LogEnable(settings_.log);
        Log("settings reloaded: enabled=%d openxr=%d openvr=%d oculus=%d foveated=%d %.2fx%.2f scale=%.2f framegen=%d (method %d, mode %d) game_vrs=%d",
            settings_.enabled, settings_.openxr, settings_.openvr, settings_.oculus, settings_.foveated,
            settings_.fovea_width, settings_.fovea_height, settings_.working_scale, settings_.fg_on, settings_.fg_method, settings_.fg_mode, settings_.vrs);
        if (EngineApi* e = LastEngine()) e->Configure(settings_);
    }
    if (!dumped_) { dumped_ = true; LogSettings(settings_); logged_ = settings_; }
    else if (changed) { LogSettings(settings_, &logged_); logged_ = settings_; }
    // (4.6.9) eye-tracked fovea: the gaze feed is made ready before the first eye asks (no agent: this game publishes it)
    if (settings_.center == CenterMode::EyeTracking) EnsureGazeService();
    // Global hotkeys: normally the agent or the control panel handles them;
    // with neither running, the game process does (same keys, same effect).
    std::wstring msg;
    if ((!only_with_app_ || AppOpen()) && hotkeys_.Poll(settings_, &msg) >= 0) {
        changed = true;
        LogSettings(settings_, &logged_);
        logged_ = settings_;
        watcher_.Poll(settings_); // remember the new file time: no second reload
        LogEnable(settings_.log);
        if (EngineApi* e = LastEngine()) e->Configure(settings_);
        if (status_open_) status_.SetMessage("Hotkey: %ls", msg.c_str());
    }
    return Gate(changed);
}

void Runtime::Claim(Api api) {
    if (ClaimBlock* b = Claims()) InterlockedExchange64(&b->tick[(int)api], (LONG64)GetTickCount64());
    if (claimed_ != (int)api) {
        claimed_ = (int)api;
        Log("%s path processes this process' frames", ApiName(api));
    }
}

// Logs why a path does not process (once per change of reason) and returns false.
bool Runtime::Off(Api api, int why) {
    int& last = why_off_[(int)api];
    if (last != why) {
        last = why;
        static const char* kWhy[] = {"processing", "another DLSS-NR mod stands in this game",
                                     "DLSS 5 is switched off (hotkey / app)", "this runtime is switched off in the app",
                                     "the OpenVR / Oculus path processes this game's frames",
                                     "", "the " APP_NAME " window is closed"};
        if (why > 0) Log("%s path: not processing - %s", ApiName(api), kWhy[why]);
        else Log("%s path: processing", ApiName(api));
    }
    return why == 0;
}

bool Runtime::Active(Api api) {
    const Settings& s = Current();
    if (only_with_app_ && gate_ == 0) return Off(api, 6);
    // Another DLSS-NR mod in this game: running a second one would process the
    // image twice (double cost, and two temporal histories fighting).
    if (s.yield_to_other_nr) {
        const ULONGLONG now = GetTickCount64();
        if (now >= other_nr_next_) {
            other_nr_next_ = now + 2000;
            const std::wstring other = OtherDlssNrInProcess();
            if (!other.empty() && !other_nr_) {
                Log("another DLSS-NR mod runs in this game (%ls) - " APP_NAME " stands aside "
                    "([advanced] yield_to_other_nr=0 to run anyway)", other.c_str());
                if (status_open_) status_.SetMessage("!Ebben a játékban már fut egy másik DLSS 5 mod, ezért nem nyúlok a képhez.");
            }
            other_nr_ = !other.empty();
        }
        if (other_nr_) return Off(api, 1);
    }
    const bool shot = ScreenshotRecent();
    // DLSS 5 off: post-processing may still run on its own ("Run without DLSS 5")
    if (!shot && !s.enabled && !(s.post && s.post_without_nr)) return Off(api, 2);
    bool runtime_on = api == Api::OpenXR ? s.openxr : api == Api::OpenVR ? s.openvr : s.oculus;
    if (!runtime_on && !shot) return Off(api, 3);
    if (api == Api::OpenXR) {
        // OpenVR/LibOVR apps translated to OpenXR (OpenComposite, ReVive...)
        // are already handled by the higher-level hook.
        if (ClaimBlock* b = Claims()) {
            const LONG64 now = (LONG64)GetTickCount64();
            for (Api other : {Api::OpenVR, Api::Oculus}) {
                LONG64 t = b->tick[(int)other];
                if (t && now - t < 2000) return Off(api, 4);
            }
        }
    }
    return Off(api, 0);
}

void Runtime::FrameDone(Api api, const char* gfx, const char* runtime_name, bool gaze) {
    if (!status_open_) status_open_ = status_.Open(ApiName(api));
    StatusSlot* slot = status_.Slot();
    if (!slot) return;
    ++frames_;
    ++fps_frames_;
    ULONGLONG now = GetTickCount64();
    if (!fps_t0_) fps_t0_ = now;
    if (now - fps_t0_ >= 1000) {
        fps_ = fps_frames_ * 1000.f / (float)(now - fps_t0_);
        fps_t0_ = now;
        fps_frames_ = 0;
    }
    strncpy(slot->api, ApiName(api), sizeof slot->api - 1);
    if (gfx && *gfx) strncpy(slot->gfx, gfx, sizeof slot->gfx - 1);
    if (runtime_name && *runtime_name) strncpy(slot->runtime, runtime_name, sizeof slot->runtime - 1);
    slot->frames = frames_;
    slot->fps = fps_;
    slot->gaze = gaze ? 1 : 0;
    EngineApi* e = LastEngine();
    // The engine's numbers are for the app's display: four times a second is
    // plenty. Every frame they cost a turn on the engine's lock (held by DLSS 5's
    // submit on the render thread) and, for 32-bit games, a round trip to the
    // engine host - inside xrEndFrame / Submit, on the game's frame.
    if (e && now >= next_status_) {
        next_status_ = now + 250;
        char keep[sizeof slot->message];
        memcpy(keep, slot->message, sizeof keep);
        e->FillStatus(slot);
        if (!slot->message[0]) memcpy(slot->message, keep, sizeof keep);
    }
    if (!Active(api)) slot->state = (uint32_t)NrState::Bypassed;
    else if (!e) slot->state = (uint32_t)NrState::Idle;
    else if (!settings_.enabled)
        strncpy(slot->message, settings_.post && settings_.post_without_nr ? "Post-processing only (DLSS 5 off)" : "DLSS 5 off (VR panel open)",
                sizeof slot->message - 1);
    status_.Touch();
    Trace(api, *slot, gaze);
}

void Runtime::Trace(Api api, const StatusSlot& slot, bool gaze) {
    LARGE_INTEGER q, f;
    QueryPerformanceCounter(&q);
    QueryPerformanceFrequency(&f);
    if (slot.message[0] && last_msg_ != slot.message) { last_msg_ = slot.message; Log("message: %s", slot.message + (slot.message[0] == '!')); }
    const FpsCounts* c = FpsThisProcess();
    if (trace_last_) frame_ms_.push_back((float)((double)(q.QuadPart - trace_last_) * 1000.0 / (double)f.QuadPart));
    trace_last_ = q.QuadPart;
    gaze_n_ += gaze ? 1 : 0;
    if (!trace_at_) { trace_at_ = q.QuadPart; if (c) { out0_ = c->frames; gen0_ = c->generated; made0_ = c->fresh; } vrs0_ = VrsAppliedCount(); return; }
    const double sec = (double)(q.QuadPart - trace_at_) / (double)f.QuadPart;
    if (sec < 5.0 || frame_ms_.empty()) return;
    std::vector<float>& v = frame_ms_;
    std::sort(v.begin(), v.end());
    const float mid = v[v.size() / 2];
    size_t hitch = 0;
    for (float x : v) hitch += x > mid * 1.8f && x > mid + 4.f;
    const double out = c ? (double)(c->frames - out0_) / sec : 0, made = c ? (double)(c->fresh - made0_) / sec : 0;
    const double again = c ? std::max(0.0, (double)(c->generated - gen0_) / sec - made) : 0;
    const bool vrs = VrsAppliedCount() != vrs0_; // (the game itself drew less outside the sharp area)
    const bool on = Active(api);
    char size[40] = ""; // (only the engine knows it)
    if (slot.eye_w) snprintf(size, sizeof size, ", eye %ux%u", slot.eye_w, slot.eye_h);
    char eye[80] = "";
    const bool tracked = settings_.foveated && settings_.center == CenterMode::EyeTracking;
    if (on && tracked) snprintf(eye, sizeof eye, " | eye tracking: %s", SharedGazeAvailable() ? "data comes" : gaze_n_ ? "data comes (OpenXR)" : "NO DATA, the middle is sharp");
    Log("status: game %.1f fps (typical %.1f ms, slowest 1%% %.1f, longest %.1f, %u hitches) | headset gets %.1f: %.1f made, %.1f repeated | %s%s | %s%s | our GPU time %.1f ms%s",
        (double)v.size() / sec, mid, v[std::min(v.size() - 1, v.size() * 99 / 100)], v.back(), (unsigned)hitch, out, made, again,
        !on ? "ALL OFF" : gate_ == 1 ? "only post-processing" : settings_.dlss_only ? "Without DLSS 5" : "DLSS 5", size,
        on ? slot.detail : "the game's own picture", vrs ? ", foveated in the game's own drawing" : "", on ? slot.gpu_ms : 0.f, eye);
    v.clear();
    gaze_n_ = 0;
    trace_at_ = q.QuadPart;
    if (c) { out0_ = c->frames; gen0_ = c->generated; made0_ = c->fresh; }
    vrs0_ = VrsAppliedCount();
}


std::wstring OtherDlssNrInProcess() {
    // cheap check first (this runs every 2 s while VR frames flow)
    if (!GetModuleHandleW(L"nvngx_dlssnr.dll") && !GetModuleHandleW(L"nvngx.dll_dlssnr.dll") &&
        !GetModuleHandleW(L"nvngx.dll_dlssnr_d3d11probe.dll"))
        return {};
    wchar_t own[MAX_PATH * 2] = {};
    GetEnvironmentVariableW(L"NVR_OWN_NR", own, MAX_PATH * 2);
    HMODULE mods[1024];
    DWORD bytes = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &bytes)) return {};
    const DWORD n = std::min<DWORD>(bytes / sizeof(HMODULE), 1024);
    // Runs on the render thread (every 2 s): the module names are read again
    // only when the set of modules changed - a game with hundreds of modules
    // otherwise had a small hitch each time
    uint64_t sig = 1469598103934665603ull ^ n;
    for (DWORD i = 0; i < n; ++i) sig = (sig ^ (uint64_t)(uintptr_t)mods[i]) * 1099511628211ull;
    static std::mutex mu;
    static uint64_t last_sig = 0;
    static std::wstring last_own, last_found;
    std::lock_guard<std::mutex> l(mu);
    if (sig == last_sig && last_own == own) return last_found;
    std::wstring found;
    for (DWORD i = 0; i < n && found.empty(); ++i) {
        wchar_t path[MAX_PATH * 2] = {};
        if (!GetModuleFileNameW(mods[i], path, MAX_PATH * 2)) continue;
        const wchar_t* base = wcsrchr(path, L'\\');
        base = base ? base + 1 : path;
        // names used by NVIDIA's runtime and by the forwarders of OFXR / OptiScaler forks
        if (_wcsicmp(base, L"nvngx_dlssnr.dll") && _wcsnicmp(base, L"nvngx.dll_dlssnr", 16)) continue;
        if (own[0] && !_wcsicmp(path, own)) continue;
        // OFXR-Bridge's forwarder: its DLSS 5 step works on the game's flat
        // DLSS image (before the VR eye images exist), and the forwarder stays
        // loaded after that step is switched off. PSVR2 Clarity does the
        // eye images: it never stands aside for OFXR (that blocked DLSS 5 in
        // every game OFXR ran in). With OFXR's step on too, the log says so.
        if (IsOfxrModule(path)) {
            static bool told = false;
            if (!told && OfxrNeuralRenderingOn()) {
                told = true;
                Log("OFXR-Bridge's own DLSS 5 (Neural Rendering) is on for this game as well: both run (double GPU cost). "
                    "Switch it off in OFXR's settings - " APP_NAME " does DLSS 5 here.");
            }
            continue;
        }
        found = path;
    }
    last_sig = sig;
    last_own = own;
    last_found = found;
    return found;
}

std::wstring AntiCheatInProcess() {
    HMODULE mods[1024];
    DWORD bytes = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &bytes)) return {};
    for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < 1024; ++i) {
        wchar_t name[MAX_PATH] = {};
        if (!K32GetModuleBaseNameW(GetCurrentProcess(), mods[i], name, MAX_PATH)) continue;
        std::wstring n(name);
        for (auto& c : n) c = (wchar_t)towlower(c);
        if (IsAntiCheatModuleName(n)) return n;
    }
    return {};
}

} // namespace nvr
