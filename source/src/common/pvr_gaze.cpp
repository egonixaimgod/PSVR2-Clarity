// Neural Rendering VR - GPL-3.0-or-later
// Shared eye gaze: Pimax's eye tracker read once by the agent, published for
// every game. See pvr_gaze.hpp.
#include "pvr_gaze.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <cstring>
#include <cstddef>
#include <cmath>
#include <algorithm>
#include "log.hpp"
#include "secattr.hpp"
#include "settings.hpp"
#include <cstdio>
#include <string>

namespace nvr {
namespace {

constexpr wchar_t kName[] = L"Local\\" APP_ID_W L".Gaze";
constexpr LONG kVersion = 1;
constexpr ULONGLONG kFreshMs = 100;   // a sample older than this is not used
constexpr ULONGLONG kAliveMs = 1500;  // the agent's heartbeat

// Written by one thread of the agent, read by any game. `seq` is odd while the
// agent writes; a reader that sees the same even value before and after its
// copy has a consistent sample (a seqlock: no locks, no waiting).
struct Block {
    volatile LONG seq;
    LONG version;
    volatile LONG tracker;          // 1: Pimax's client answers with an eye tracker
    LONG pad;
    volatile ULONGLONG heartbeat;   // GetTickCount64 of the agent's last pass
    ULONGLONG sample_tick;          // GetTickCount64 of the last valid sample
    float tan[2][2];                // per eye: tangent of the gaze, x right, y down (Pimax convention)
};

// ---- Pimax client ABI (interoperability declarations) ----------------------
// libPVRClient exports getPvrInterface(major, minor), which returns a table of
// plain C function pointers. Only the five entries used here are named; the
// others keep their places. Interface 1.32, as PimaxXR uses it.
using PvrResult = int; // 0 = success
struct PvrVec2 { float x, y; };
struct alignas(8) PvrEyeTrackingInfo {
    PvrVec2 gaze_tan[2];
    double time_in_seconds; // 0: no valid gaze (Pimax's rule, as PimaxXR applies it)
    float convergence_distance;
    float blink[2];
    char spare[24];         // room for a newer client's additions
};
struct PvrInterface {
    PvrResult (*initialise)();                     // 0
    void (*shutdown)();                            // 1
    PvrResult (*create_hmd)(void** hmd);           // 2
    void (*destroy_hmd)(void* hmd);                // 3
    const char* (*get_version_string)();           // 4
    double (*get_time_seconds)();                  // 5 (4.6.9: the gaze is asked for now - see Read)
    void* slots_6_to_64[59];                       // 6..64
    PvrResult (*get_eye_tracking_info)(void* hmd, double abs_time, PvrEyeTrackingInfo* out); // 65
};
static_assert(offsetof(PvrInterface, get_time_seconds) == 5 * sizeof(void*), "PVR interface slot 5");
static_assert(offsetof(PvrInterface, get_eye_tracking_info) == 65 * sizeof(void*), "PVR interface slot 65");
using GetPvrInterfaceFn = PvrInterface* (*)(unsigned major, unsigned minor);

// ---- writer ------------------------------------------------------------------
Block* CreateBlock() {
    HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, OpenSecurity(), PAGE_READWRITE, 0, sizeof(Block), kName);
    if (!m) return nullptr;
    auto* b = (Block*)MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Block));
    if (!b) { CloseHandle(m); return nullptr; }
    b->version = kVersion; // the mapping stays open for the agent's lifetime
    return b;
}

void Publish(Block* b, bool tracker, const PvrEyeTrackingInfo* info) {
    InterlockedIncrement(&b->seq); // odd: writing
    MemoryBarrier();
    b->tracker = tracker ? 1 : 0;
    if (info) {
        for (int e = 0; e < 2; ++e) { b->tan[e][0] = info->gaze_tan[e].x; b->tan[e][1] = info->gaze_tan[e].y; }
        b->sample_tick = GetTickCount64();
    }
    b->heartbeat = GetTickCount64();
    MemoryBarrier();
    InterlockedIncrement(&b->seq); // even: done
}

struct Pvr {
    HMODULE dll = nullptr;
    PvrInterface* api = nullptr;
    void* hmd = nullptr;
    bool logged_missing = false, logged_no_hmd = false, logged_no_tracker = false, logged_ok = false;

    bool Open() {
        if (hmd) return true;
        if (!dll) {
            // Installed with Pimax Play; nothing to do on other headsets.
            dll = LoadLibraryW(sizeof(void*) == 8 ? L"libPVRClient64.dll" : L"libPVRClient32.dll");
            if (!dll) {
                if (!logged_missing) { logged_missing = true; Log("gaze: Pimax's client (libPVRClient) not found - eye tracking comes only from OpenXR runtimes"); }
                return false;
            }
            auto get = (GetPvrInterfaceFn)(void*)GetProcAddress(dll, "getPvrInterface");
            api = get ? get(1, 32) : nullptr;
            if (!api || !api->initialise || api->initialise() != 0) {
                Log("gaze: Pimax's client did not start (interface 1.32 %s)", api ? "found" : "missing");
                api = nullptr;
                FreeLibrary(dll);
                dll = nullptr;
                logged_missing = true; // do not try LoadLibrary every few seconds
                return false;
            }
        }
        if (api->create_hmd(&hmd) != 0 || !hmd) {
            hmd = nullptr;
            if (!logged_no_hmd) { logged_no_hmd = true; Log("gaze: no Pimax headset yet (Pimax Play running, headset on?) - retrying"); }
            return false;
        }
        logged_no_hmd = false;
        return true;
    }
    void Close() {
        if (hmd && api) api->destroy_hmd(hmd);
        hmd = nullptr;
    }
    // True when the tracker answered; `valid` when it sees an eye.
    bool Read(PvrEyeTrackingInfo& out, bool& valid) {
        valid = false;
        if (!Open()) return false;
        out = {};
        // (4.6.9) The gaze at this moment, on Pimax's clock - as PimaxXR and the SBoys3 driver ask for it. Asked for
        // at time 0 (before 4.6.9), newer Pimax software answered with no valid sample (TimeInSeconds 0): the
        // eye-tracked fovea stayed in the lens centre.
        const double now = api->get_time_seconds ? api->get_time_seconds() : 0.0;
        if (api->get_eye_tracking_info(hmd, now, &out) != 0) {
            if (!logged_no_tracker) { logged_no_tracker = true; Log("gaze: this Pimax headset reports no eye tracker"); }
            return false;
        }
        valid = out.time_in_seconds != 0 && std::isfinite(out.gaze_tan[0].x) && std::isfinite(out.gaze_tan[1].x) &&
                std::fabs(out.gaze_tan[0].x) < 4 && std::fabs(out.gaze_tan[0].y) < 4 &&
                std::fabs(out.gaze_tan[1].x) < 4 && std::fabs(out.gaze_tan[1].y) < 4;
        if (valid && !logged_ok) { logged_ok = true; Log("gaze: Pimax eye tracker ready - eye-tracked foveation for every game"); }
        return true;
    }
};

// ---- PlayStation VR2: PSVR2 Toolkit's C API (interoperability declarations) ----------
// The toolkit (an open-source mod of Sony's SteamVR driver) publishes the folder of its psvr2_toolkit_capi.dll in
// %TEMP%\psvr2tk_capi_path.txt; psvr2_toolkit_gaze_status fills a fixed 0x148-byte status. Only the combined gaze
// of the "wearable" part is used, turned into the head frame as the toolkit itself hands it to SteamVR (-x, y, -z).
struct Psvr2Gaze {
    using InitFn = int (*)();
    using StatusFn = bool (*)(void* status, uint32_t timeout_ms);
    HMODULE dll = nullptr;
    StatusFn status = nullptr;
    bool tried = false, logged_ok = false;
    ULONGLONG next_try = 0;
    bool Open() {
        if (status) return true;
        const ULONGLONG now = GetTickCount64();
        if (tried && now < next_try) return false;
        tried = true;
        next_try = now + 10000;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        FILE* f = _wfopen((std::wstring(tmp) + L"psvr2tk_capi_path.txt").c_str(), L"rb");
        if (!f) return false;
        char line[1024] = {};
        const size_t n = fread(line, 1, sizeof line - 1, f);
        fclose(f);
        std::string dir(line, n);
        while (!dir.empty() && (dir.back() == '\r' || dir.back() == '\n' || dir.back() == ' ')) dir.pop_back();
        if (dir.empty()) return false;
        const int wn = MultiByteToWideChar(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0);
        std::wstring wdir(wn > 0 ? wn - 1 : 0, L'\0');
        if (wn > 0) MultiByteToWideChar(CP_UTF8, 0, dir.c_str(), -1, wdir.data(), wn);
        if (!wdir.empty() && wdir.back() != L'\\') wdir += L'\\';
        dll = LoadLibraryExW((wdir + L"psvr2_toolkit_capi.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!dll) return false;
        auto init = (InitFn)(void*)GetProcAddress(dll, "psvr2_toolkit_init");
        status = (StatusFn)(void*)GetProcAddress(dll, "psvr2_toolkit_gaze_status");
        if (!init || !status || init() < 0) { status = nullptr; FreeLibrary(dll); dll = nullptr; return false; }
        Log("gaze: PlayStation VR2 Toolkit found - its eye tracker is a gaze source");
        return true;
    }
    // the gaze in the head frame (-Z forward, +Y up)
    bool Read(Vec3& dir) {
        if (!Open()) return false;
        alignas(8) uint8_t st[0x148 + 64] = {};
        if (!status(st, 0)) return false;
        // hmd2_gaze_status_t (0x148 bytes): wearable.is_gaze_dir_combined_valid at 0xFC, gaze_dir_combined_norm at
        // 0x100 (offsets taken from the toolkit's own header)
        constexpr size_t kCombinedValid = 0xFC;
        uint32_t valid = 0;
        float d[3];
        memcpy(&valid, st + kCombinedValid, 4);
        memcpy(d, st + kCombinedValid + 4, 12);
        if (valid != 1 || !std::isfinite(d[0]) || !std::isfinite(d[1]) || !std::isfinite(d[2])) return false;
        const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (len < 0.5f || len > 1.5f) return false;
        dir = Vec3{-d[0] / len, d[1] / len, -d[2] / len};
        if (dir.z > -0.2f) return false; // (behind or far to the side: not a usable gaze)
        if (!logged_ok) { logged_ok = true; Log("gaze: PlayStation VR2 eye tracker ready"); }
        return true;
    }
};

// ---- PlayStation VR2: PSVR2 Toolkit 0.2.x (before its C API) --------------------------
// It answers gaze requests on this computer's port 3364 (its ipc_protocol.h, protocol version 2): a handshake with
// our process id, then one request per sample. ws2_32 is loaded only when eye tracking is asked for.
struct Psvr2Ipc {
    struct Header { uint16_t type; uint16_t pad; int32_t len; };
    static_assert(sizeof(Header) == 8);
    HMODULE ws = nullptr;
    SOCKET sk = INVALID_SOCKET;
    bool logged = false, logged_ok = false;
    ULONGLONG next_try = 0;
#define NVR_WS(f) decltype(&::f) p_##f = nullptr
    NVR_WS(WSAStartup); NVR_WS(socket); NVR_WS(closesocket); NVR_WS(connect); NVR_WS(select); NVR_WS(ioctlsocket);
    NVR_WS(setsockopt); NVR_WS(getsockopt); NVR_WS(send); NVR_WS(recv);
#undef NVR_WS
    bool Load() {
        if (ws) return p_recv != nullptr;
        ws = LoadLibraryExW(L"ws2_32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!ws) return false;
#define NVR_WS(f) p_##f = (decltype(p_##f))(void*)GetProcAddress(ws, #f)
        NVR_WS(WSAStartup); NVR_WS(socket); NVR_WS(closesocket); NVR_WS(connect); NVR_WS(select); NVR_WS(ioctlsocket);
        NVR_WS(setsockopt); NVR_WS(getsockopt); NVR_WS(send); NVR_WS(recv);
#undef NVR_WS
        WSADATA wd;
        if (!p_WSAStartup || p_WSAStartup(MAKEWORD(2, 2), &wd) != 0) p_recv = nullptr;
        return p_recv != nullptr;
    }
    void Close() {
        if (sk != INVALID_SOCKET) p_closesocket(sk);
        sk = INVALID_SOCKET;
        next_try = GetTickCount64() + 3000;
    }
    bool Send(uint16_t type, const void* data, int len) {
        char b[64] = {};
        const Header h{type, 0, len};
        memcpy(b, &h, 8);
        if (len) memcpy(b + 8, data, len);
        return p_send(sk, b, 8 + len, 0) == 8 + len;
    }
    bool All(char* b, int n) {
        for (int got = 0; got < n;) {
            const int r = p_recv(sk, b + got, n - got, 0);
            if (r <= 0) return false;
            got += r;
        }
        return true;
    }
    int Reply(uint16_t type, char* data, int cap) { // its length, -1: not the answer
        Header h;
        if (!All((char*)&h, 8) || h.type != type || h.len < 0 || h.len > cap) return -1;
        return All(data, h.len) ? h.len : -1;
    }
    bool Open() {
        if (sk != INVALID_SOCKET) return true;
        if (GetTickCount64() < next_try || !Load()) return false;
        sk = p_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sk == INVALID_SOCKET) { Close(); return false; }
        u_long on = 1, off = 0;
        p_ioctlsocket(sk, FIONBIO, &on);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = (u_short)((3364 & 0xff) << 8 | 3364 >> 8);
        a.sin_addr.s_addr = 0x0100007F; // 127.0.0.1
        p_connect(sk, (sockaddr*)&a, sizeof a);
        fd_set w;
        w.fd_count = 1;
        w.fd_array[0] = sk;
        timeval tv{0, 100000};
        if (p_select(0, nullptr, &w, nullptr, &tv) != 1) { Close(); return false; } // (no toolkit, or SteamVR is not running)
        p_ioctlsocket(sk, FIONBIO, &off);
        DWORD ms = 200;
        p_setsockopt(sk, SOL_SOCKET, SO_RCVTIMEO, (const char*)&ms, sizeof ms);
        p_setsockopt(sk, SOL_SOCKET, SO_SNDTIMEO, (const char*)&ms, sizeof ms);
        BOOL nd = TRUE;
        p_setsockopt(sk, IPPROTO_TCP, TCP_NODELAY, (const char*)&nd, sizeof nd);
        struct { uint16_t version, pad; uint32_t pid; } hs{2, 0, GetCurrentProcessId()};
        char r[64];
        if (!Send(2, &hs, sizeof hs) || Reply(3, r, sizeof r) < 1 || r[0] != 1) { Close(); return false; }
        if (!logged) { logged = true; Log("gaze: PlayStation VR2 Toolkit 0.2 answers - its eye tracker is a gaze source"); }
        return true;
    }
    // the gaze in the head frame (-Z forward, +Y up); `there`: the toolkit answers, whether it sees the eyes or not
    bool Read(Vec3& dir, bool& there) {
        there = false;
        if (!Open()) return false;
        char d[256];
        const int n = Send(4, nullptr, 0) ? Reply(5, d, sizeof d) : -1;
        if (n < 0) { Close(); return false; }
        there = true;
        constexpr int kEye = 38; // packed: origin 1+12, direction 1+12, pupil 1+4, blink 1+1, openness 1+4
        if (n < 2 * kEye) return false;
        float sum[3] = {};
        int eyes = 0;
        for (int e = 0; e < 2; ++e) {
            const char* p = d + e * kEye;
            if (p[13] != 1 || (p[31] == 1 && p[32] == 1)) continue; // (no direction, or the eye is shut)
            float v[3];
            memcpy(v, p + 14, 12);
            const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (!std::isfinite(len) || len < 0.5f || len > 1.5f) continue;
            for (int k = 0; k < 3; ++k) sum[k] += v[k] / len;
            ++eyes;
        }
        const float len = std::sqrt(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]);
        if (!eyes || len < 0.5f) return false;
        dir = Vec3{-sum[0] / len, sum[1] / len, -sum[2] / len}; // (as the toolkit hands it to SteamVR)
        if (dir.z > -0.2f) return false;
        if (!logged_ok) { logged_ok = true; Log("gaze: PlayStation VR2 eye tracker ready"); }
        return true;
    }
};

// ---- reader ------------------------------------------------------------------
Block* ReaderBlock() {
    static Block* b = nullptr;
    static ULONGLONG next_try = 0;
    if (b) return b;
    const ULONGLONG now = GetTickCount64();
    if (now < next_try) return nullptr;
    next_try = now + 2000; // the agent may start later; opening is cheap but not per frame
    HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, kName);
    if (!m) return nullptr;
    auto* v = (Block*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(Block));
    CloseHandle(m); // the view keeps the section alive
    if (v && v->version != kVersion) { UnmapViewOfFile(v); v = nullptr; }
    b = v;
    return b;
}

struct Snapshot { bool tracker; ULONGLONG heartbeat, sample_tick; float tan[2][2]; };
bool Read(Snapshot& s) {
    Block* b = ReaderBlock();
    if (!b) return false;
    for (int tries = 0; tries < 4; ++tries) {
        const LONG s1 = b->seq;
        if (s1 & 1) { YieldProcessor(); continue; }
        MemoryBarrier();
        s.tracker = b->tracker != 0;
        s.heartbeat = b->heartbeat;
        s.sample_tick = b->sample_tick;
        memcpy(s.tan, b->tan, sizeof s.tan);
        MemoryBarrier();
        if (b->seq == s1) return true;
    }
    return false; // the agent was writing four times in a row: use the last result
}

} // namespace

bool SharedGazeAvailable() {
    EnsureGazeService();
    Snapshot s;
    return Read(s) && s.tracker && GetTickCount64() - s.heartbeat <= kAliveMs;
}

bool SharedGaze(float hold_ms, Vec3& dir) {
    EnsureGazeService();
    // Per process: the last good direction, held through blinks. Hooks may
    // submit eyes from more than one thread; the lock is uncontended in practice.
    static SRWLOCK lock = SRWLOCK_INIT;
    static Vec3 last{0, 0, -1};
    static ULONGLONG last_ok = 0;
    struct Guard { Guard() { AcquireSRWLockExclusive(&lock); } ~Guard() { ReleaseSRWLockExclusive(&lock); } } guard;
    Snapshot s;
    const ULONGLONG now = GetTickCount64();
    if (Read(s) && s.tracker && now - s.heartbeat <= kAliveMs && now - s.sample_tick <= kFreshMs) {
        // Both eyes averaged into one head-frame direction, as PimaxXR does for
        // XR_EXT_eye_gaze_interaction: Pimax's tangents have +y looking down.
        const float h = std::atan((s.tan[0][0] + s.tan[1][0]) * 0.5f);
        const float vt = std::atan((s.tan[0][1] + s.tan[1][1]) * 0.5f);
        last = {std::sin(h) * std::cos(vt), -std::sin(vt), -std::cos(h) * std::cos(vt)};
        last_ok = now;
        dir = last;
        return true;
    }
    if (last_ok && now - last_ok <= (ULONGLONG)std::max(0.f, hold_ms)) { dir = last; return true; }
    return false;
}

bool GazeToEyeUV(const Vec3& dir, const Quat& eye_in_head, const FovTan& fov, float& u, float& v) {
    const Vec3 d = Rotate(Conj(eye_in_head), dir);
    if (!ProjectToUV(fov, d, u, v) || !(u > -0.2f && u < 1.2f && v > -0.2f && v < 1.2f)) return false;
    u = std::clamp(u, 0.f, 1.f);
    v = std::clamp(v, 0.f, 1.f);
    return true;
}

DWORD WINAPI PvrGazeServiceThread(void* quit_event) {
    HANDLE quit = (HANDLE)quit_event;
    // (4.6.9) one publisher at a time: the agent, or - with no agent running - one game (EnsureGazeService)
    HANDLE pub = CreateMutexW(OpenSecurity(), FALSE, L"Local\\" APP_ID_W L".GazePublisher");
    if (pub) {
        for (;;) {
            const DWORD w = WaitForSingleObject(pub, 1000);
            if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) break;
            if (quit && WaitForSingleObject(quit, 0) == WAIT_OBJECT_0) { CloseHandle(pub); return 0; }
        }
    }
    Block* b = CreateBlock();
    if (!b) { Log("gaze: shared gaze block could not be created (%lu)", GetLastError()); return 1; }
    // A 4 ms period, kept by a high-resolution timer: Sleep(4) would wake
    // every 15.6 ms on a default system clock, and gaze would lag a frame.
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    LARGE_INTEGER due{};
    due.QuadPart = -40000; // 4 ms, relative
    SetWaitableTimer(timer, &due, 4, nullptr, nullptr, FALSE);
    Pvr pvr;
    Psvr2Gaze psvr2;
    Psvr2Ipc psvr2_ipc;
    SettingsWatcher watcher;
    Settings st;
    ULONGLONG next_open = 0;
    bool wanted_before = false;
    for (;;) {
        HANDLE waits[2] = {quit, timer};
        const DWORD nw = quit ? 2 : 1;
        if (WaitForMultipleObjects(nw, quit ? waits : waits + 1, FALSE, 1000) == WAIT_OBJECT_0 && quit) break;
        watcher.Poll(st);
        const bool wanted = st.center == CenterMode::EyeTracking;
        if (!wanted) {
            // Nobody asked for eye tracking: release Pimax's session, keep a slow heartbeat
            if (wanted_before) { pvr.Close(); if (psvr2_ipc.sk != INVALID_SOCKET) psvr2_ipc.Close(); }
            wanted_before = false;
            Publish(b, false, nullptr);
            if (quit) WaitForSingleObject(quit, 500); else Sleep(500);
            continue;
        }
        wanted_before = true;
        const ULONGLONG now = GetTickCount64();
        // Pimax (every Pimax eye tracker through Pimax's client: Crystal, Crystal Super / Light, Dream Air - also
        // while the SBoys3 driver runs the headset in SteamVR, which reads the same client)
        bool tracker = false, valid = false;
        PvrEyeTrackingInfo info{};
        if (pvr.hmd || now >= next_open) {
            tracker = pvr.Read(info, valid);
            if (!tracker) { pvr.Close(); next_open = now + 5000; } // Pimax Play may come later; do not hammer it
        }
        // (4.6.9) PlayStation VR2 (PSVR2 Toolkit), as tangents like Pimax's
        if (!valid) {
            Vec3 d;
            bool there = false;
            if (psvr2.Read(d) || psvr2_ipc.Read(d, there)) {
                tracker = valid = true;
                const float tx = d.x / -d.z, ty = -d.y / -d.z;
                for (int e = 0; e < 2; ++e) { info.gaze_tan[e].x = tx; info.gaze_tan[e].y = ty; }
                info.time_in_seconds = 1.0;
            } else if (psvr2.status || there) tracker = true;
        }
        Publish(b, tracker, valid ? &info : nullptr);
    }
    pvr.Close();
    if (timer) CloseHandle(timer);
    if (pub) { ReleaseMutex(pub); CloseHandle(pub); }
    return 0;
}

// (4.6.9) No agent running (it is optional): the first game that wants eye tracking publishes the gaze itself, on a
// thread of its own. Cheap to call every frame.
void EnsureGazeService() {
    static LONG started = 0;
    if (started) return;
    static ULONGLONG next = 0;
    const ULONGLONG now = GetTickCount64();
    if (now < next) return;
    next = now + 3000;
    Snapshot sn;
    if (Read(sn) && now - sn.heartbeat <= kAliveMs) return; // someone publishes
    if (InterlockedExchange(&started, 1)) return;
    HANDLE t = CreateThread(nullptr, 0, &PvrGazeServiceThread, nullptr, 0, nullptr);
    if (t) { CloseHandle(t); Log("gaze: no gaze publisher running (the agent is off) - this game reads the eye tracker itself"); }
}

} // namespace nvr
