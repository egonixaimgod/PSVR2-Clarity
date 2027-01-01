// Neural Rendering VR - GPL-3.0-or-later
//
// 32-bit side of the engine: forwards Plan/Submit/Status to a 64-bit
// PSVR2Clarity_Engine.exe started for this game process. The host duplicates
// the shared texture/fence handles into this process, so the bridges work
// unchanged.
// 32-bit games always use it; 64-bit games use it when the engine should not
// share the game's process (see AcquireEngine in engine.cpp).
#include "engine_api.hpp"
#include "ipc.hpp"
#include "../common/log.hpp"
#include <algorithm>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>

namespace nvr {

namespace {

std::wstring ModuleDir() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&ModuleDir, &self);
    wchar_t p[MAX_PATH * 2] = {};
    GetModuleFileNameW(self, p, MAX_PATH * 2);
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L"\\/"));
}

std::wstring FindHost() {
    std::wstring dirs[] = {
        ModuleDir(),
        ModuleDir() + L"\\..\\engine",
        ModuleDir() + L"\\..",
    };
    for (auto& d : dirs) {
        std::wstring p = d + L"\\" APP_ID_W L"_Engine.exe";
        DWORD a = GetFileAttributesW(p.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) return p;
    }
    return {};
}

class RemoteEngine final : public EngineApi {
public:
    bool Start() {
        if (started_) return ok_;
        started_ = true;
        const DWORD pid = GetCurrentProcessId();
        wchar_t name[96];
        ipc::Name(name, 96, L"lock", pid);
        lock_ = CreateMutexW(nullptr, FALSE, name); // shared with other PSVR2 Clarity modules in this process
        if (!lock_) return false;
        WaitForSingleObject(lock_, 5000);
        ipc::Name(name, 96, L"map", pid);
        map_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(ipc::Block), name);
        const bool existed = GetLastError() == ERROR_ALREADY_EXISTS;
        if (!map_) { ReleaseMutex(lock_); return false; }
        b_ = (ipc::Block*)MapViewOfFile(map_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(ipc::Block));
        ipc::Name(name, 96, L"req", pid);
        req_ = CreateEventW(nullptr, FALSE, FALSE, name);
        ipc::Name(name, 96, L"resp", pid);
        resp_ = CreateEventW(nullptr, FALSE, FALSE, name);
        if (!b_ || !req_ || !resp_) { ReleaseMutex(lock_); return false; }
        if (existed && b_->host_ready) {
            // the other PSVR2 Clarity module in this process already started the host
            ipc::Name(name, 96, L"host", pid);
            HANDLE ev = OpenEventW(SYNCHRONIZE, FALSE, name);
            host_ = ev ? ev : CreateEventW(nullptr, TRUE, FALSE, nullptr); // never signalled: no exit detection
            ok_ = true;
            ReleaseMutex(lock_);
            Log("remote: sharing the engine host started by another " APP_NAME " module");
            return true;
        }
        memset((void*)b_, 0, sizeof(ipc::Block));
        b_->magic = ipc::kMagic;
        b_->version = ipc::kVersion;

        std::wstring host = FindHost();
        if (host.empty()) {
            Log("remote: " APP_ID "_Engine.exe not found");
            ReleaseMutex(lock_);
            return false;
        }
        std::wstring cmd = L"\"" + host + L"\" " + std::to_wstring(pid);
        {   // the host names screenshots after this game
            // the game's own profile (post-processing, 3D Strength, World Scale, Camera...) is keyed
            // by its exe name - the game's, also when this process is a VR helper the game started
            // (XRBridge32's 64-bit host: its profile is the 32-bit game's, not xrbridge_host64.exe's)
            std::wstring n = ThisProcessGame();
            if (n.empty()) {
                wchar_t exe[MAX_PATH] = {};
                GetModuleFileNameW(nullptr, exe, MAX_PATH);
                n = exe;
                n = n.substr(n.find_last_of(L"\\/") + 1);
            }
            SetEnvironmentVariableW(L"NVR_GAME_EXE", n.c_str());
            if (n.size() > 4) n.resize(n.size() - 4);
            SetEnvironmentVariableW(L"NVR_GAME", n.c_str());
        }
        host_path_ = host;
        host_cmd_ = cmd;
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(host.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            Log("remote: starting the engine host failed (%lu)", GetLastError());
            ReleaseMutex(lock_);
            return false;
        }
        host_ = pi.hProcess;
        CloseHandle(pi.hThread);
        // (4.6.0) not waited for here: this runs in a game frame, and the host can need seconds to start (a
        // first start, a busy disk). Waiting froze the game's view for 5 s (Alan Wake Remastered through
        // XRBridge32) and tripped the stall guard, which then switched everything off for the session.
        // The game's frames pass through until the host says it is ready (Call); 15 s without: none.
        // (The lock above is now held only for a moment, so the other module's wait for it is short too.)
        ok_ = true;
        pending_ = true;
        pending_since_ = GetTickCount64();
        ReleaseMutex(lock_);
        Log("remote: 64-bit engine host starting - the game's frames pass through until it is ready");
        return ok_;
    }

    void Configure(const Settings&) override {} // the host reads config.ini itself

    bool Plan(const EyeInput& in, EyePlan& out) override {
        std::lock_guard<std::mutex> l(m_);
        out = EyePlan{};
        if (!Call(ipc::Plan, [&] { b_->in = in; b_->in.pair = 0; b_->luid = luid_; })) return false;
        if (in.fg_op == 4) return b_->result == 1;
        if (!b_->run) return false;
        out.run = true;
        out.skip_in = (b_->run & 2u) != 0;
        out.skip_out = (b_->run & 4u) != 0;
        out.rim_in = (b_->run & 8u) != 0;
        out.x = b_->x; out.y = b_->y; out.w = b_->w; out.h = b_->h;
        out.tex_in = (HANDLE)(uintptr_t)b_->tex_in;
        out.tex_out = (HANDLE)(uintptr_t)b_->tex_out;
        out.fence = (HANDLE)(uintptr_t)b_->fence;
        out.generation = b_->generation;
        out.wait_value = b_->wait_value;
        out.done_value = b_->done_value;
        out.engine_eye = (void*)(uintptr_t)b_->eye_id;
        return true;
    }

    bool Submit(const EyeInput& in, const EyePlan& plan) override {
        std::lock_guard<std::mutex> l(m_);
        return Call(ipc::Submit, [&] {
            b_->in = in;
            b_->in.pair = 0; // (the engine host processes each eye on its own: one request at a time)
            b_->eye_id = (uint64_t)(uintptr_t)plan.engine_eye;
            b_->wait_value = plan.wait_value;
            b_->done_value = plan.done_value;
        }) && b_->result == 1;
    }

    void FillStatus(StatusSlot* slot) const override {
        auto* self = const_cast<RemoteEngine*>(this);
        std::lock_guard<std::mutex> l(self->m_);
        if (!slot || !self->Call(ipc::Status, [] {})) return;
        const StatusSlot& s = b_->status;
        slot->state = s.state;
        slot->eye_w = s.eye_w; slot->eye_h = s.eye_h;
        slot->region_w = s.region_w; slot->region_h = s.region_h;
        slot->work_w = s.work_w; slot->work_h = s.work_h;
        slot->gpu_ms = s.gpu_ms;
        slot->passes = s.passes;
        memcpy(slot->message, s.message, sizeof slot->message);
        memcpy(slot->detail, s.detail, sizeof slot->detail);
    }

    void SetLuid(LUID l) { luid_ = l; }

private:
    // One request at a time, numbered. A slow answer (the host can need a few
    // seconds when DLSS-NR features are rebuilt) no longer turns DLSS 5 off
    // for the rest of the game: frames pass through untouched until the host
    // has finished that request, then processing resumes. Only a host that
    // exited ends it.
    // (4.6.1) The engine host ended (a driver crash in it: your Cyberpunk log) - started again,
    // 3 s later; until then the game's frames pass through. Before, DLSS 5, frame generation and edge fill stayed off
    // for the rest of the game.
    void HostExited() {
        ok_ = false;
        if (!exited_at_) exited_at_ = GetTickCount64();
        // (4.6.3) why it ended goes into the game's log too: the host's own log is one file for all games, written
        // over by the next game - the cause of your Cyberpunk host stop with DLSS Gen was gone from the logs sent.
        // Its exit code, and the last lines of its log (an exception is the last thing it writes).
        DWORD code = 0;
        if (host_ && GetExitCodeProcess(host_, &code)) Log("remote: the engine host's exit code: 0x%08lX", code);
        wchar_t la[MAX_PATH] = {};
        if (!GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH)) return;
        const std::wstring path = std::wstring(la) + L"\\" APP_ID_W L"\\logs\\host-" APP_ID_W L"_Engine.exe.log";
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
        LARGE_INTEGER size{};
        GetFileSizeEx(f, &size);
        const LONGLONG take = std::min<LONGLONG>(size.QuadPart, 1800);
        LARGE_INTEGER pos;
        pos.QuadPart = size.QuadPart - take;
        SetFilePointerEx(f, pos, nullptr, FILE_BEGIN);
        char buf[1801] = {};
        DWORD got = 0;
        ReadFile(f, buf, (DWORD)take, &got, nullptr);
        CloseHandle(f);
        buf[got] = 0;
        // the last three lines
        const char* start = buf;
        int lines = 0;
        for (const char* c = buf + got; c > buf; --c)
            if (c[-1] == '\n' && c < buf + got && ++lines == 3) { start = c; break; }
        for (const char* c = start; *c;) {
            const char* e = strchr(c, '\n');
            const std::string line(c, e ? (size_t)(e - c) : strlen(c));
            if (line.size() > 2) Log("remote: the engine host's log ended with: %.700s", line.c_str());
            if (!e) break;
            c = e + 1;
        }
    }
    bool Restart() {
        if (host_path_.empty() || !b_ || GetTickCount64() - exited_at_ < 3000) return false;
        ++restarts_;
        exited_at_ = 0;
        const DWORD lw = WaitForSingleObject(lock_, kHangMs);
        if (lw != WAIT_OBJECT_0 && lw != WAIT_ABANDONED) { exited_at_ = GetTickCount64(); return false; }
        memset((void*)b_, 0, sizeof(ipc::Block));
        b_->magic = ipc::kMagic;
        b_->version = ipc::kVersion;
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        std::wstring cmd = host_cmd_;
        const bool ok = CreateProcessW(host_path_.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0;
        if (ok) {
            if (host_) CloseHandle(host_);
            host_ = pi.hProcess;
            CloseHandle(pi.hThread);
            ok_ = true; busy_ = false; pending_ = true;
            pending_since_ = GetTickCount64();
            ResetEvent(resp_);
        }
        ReleaseMutex(lock_);
        Log(ok ? "remote: engine host started again (%d) - the game's frames pass through until it is ready"
               : "remote: starting the engine host again failed (%d)", restarts_);
        return ok;
    }
    template <class Fill>
    bool Call(uint32_t cmd, Fill fill) {
        if (!ok_ && exited_at_) Restart();
        if (!ok_ || !b_) return false;
        if (pending_) { // (the host starting: never waited for in a game frame)
            if (WaitForSingleObject(host_, 0) == WAIT_OBJECT_0) {
                Log("remote: 64-bit engine host did not start - tried again");
                HostExited();
                return false;
            }
            if (!b_->host_ready) {
                if (GetTickCount64() - pending_since_ > 60000) {
                    Log("remote: 64-bit engine host did not get ready in a minute - started again");
                    if (host_) TerminateProcess(host_, 1);
                    HostExited();
                }
                return false;
            }
            pending_ = false;
            Log("remote: 64-bit engine host connected (%.1f s after its start)", (GetTickCount64() - pending_since_) / 1000.0);
        }
        // (other PSVR2 Clarity modules in this process share the block; one of them busy: this frame
        // passes unchanged rather than wait - a game frame never waits long for us)
        const DWORD lw = WaitForSingleObject(lock_, kHangMs);
        if (lw != WAIT_OBJECT_0 && lw != WAIT_ABANDONED) return false;
        struct Unlock { HANDLE h; ~Unlock() { ReleaseMutex(h); } } unlock{lock_};
        if (WaitForSingleObject(host_, 0) == WAIT_OBJECT_0) {
            Log("remote: engine host exited - the game's frames pass through; it is started again in 3 s");
            HostExited();
            return false;
        }
        if (busy_) {
            if (b_->done_seq != b_->seq) return false; // still working on the late request: skip this frame
            busy_ = false;
            ResetEvent(resp_); // its late answer
            Log("remote: engine host caught up - DLSS 5 resumes");
        }
        fill();
        b_->cmd = cmd;
        b_->result = 0;
        MemoryBarrier(); // the request's fields before its number (the host may be watching it)
        b_->seq = b_->seq + 1;
        SetEvent(req_);
        // most answers take well under a millisecond: wait for them actively for a
        // moment (a sleeping thread can take up to a scheduler tick to wake up),
        // then block
        {
            LARGE_INTEGER f, t0, t;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&t0);
            const LONGLONG spin = f.QuadPart / 3000; // ~0.33 ms
            do {
                if (b_->done_seq == b_->seq) { MemoryBarrier(); ResetEvent(resp_); return true; }
                YieldProcessor();
                QueryPerformanceCounter(&t);
            } while (t.QuadPart - t0.QuadPart < spin);
        }
        HANDLE w[2] = {resp_, host_};
        for (;;) {
            // (a slow answer is waited for: every frame gets what is set in the window. Ten seconds: the helper is stuck
            // then, and frames pass unchanged until it has answered)
            DWORD r = WaitForMultipleObjects(2, w, FALSE, kHangMs);
            if (r == WAIT_OBJECT_0) {
                if (b_->done_seq == b_->seq) return true;
                continue; // a stale signal
            }
            if (r == WAIT_OBJECT_0 + 1) {
                Log("remote: engine host exited - the game's frames pass through; it is started again in 3 s");
                HostExited();
                return false;
            }
            busy_ = true;
            NVR_LOG_ONCE("remote: engine host is busy (over 10 s) - frames pass through until it catches up");
            return false;
        }
    }

    static constexpr DWORD kHangMs = 10000;
    std::mutex m_;
    bool started_ = false, ok_ = false, busy_ = false, pending_ = false;
    ULONGLONG pending_since_ = 0, exited_at_ = 0;
    int restarts_ = 0;
    std::wstring host_path_, host_cmd_;
    HANDLE map_ = nullptr, req_ = nullptr, resp_ = nullptr, host_ = nullptr, lock_ = nullptr;
    ipc::Block* b_ = nullptr;
    LUID luid_{};
};

RemoteEngine g_remote;

} // namespace

std::wstring FindEngineHost() { return FindHost(); }

EngineApi* AcquireRemoteEngine(LUID luid) {
    static std::mutex m;
    std::lock_guard<std::mutex> l(m);
    g_remote.SetLuid(luid);
    return g_remote.Start() ? &g_remote : nullptr;
}

#if !defined(_WIN64) || defined(NVR_FORCE_REMOTE) // NVR_FORCE_REMOTE: 64-bit protocol test only
EngineApi* AcquireEngine(LUID luid) { return AcquireRemoteEngine(luid); }
EngineApi* RenewEngine(EngineApi* e, LUID) { return e; } // (the engine host renews its own engine)
#endif

} // namespace nvr
