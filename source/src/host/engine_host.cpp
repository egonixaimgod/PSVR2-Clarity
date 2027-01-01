// Neural Rendering VR - GPL-3.0-or-later
//
// PSVR2Clarity_Engine.exe <game's process id>
// Runs DLSS 5 / DLSS / RR / frame generation for a game that uses NVIDIA's NGX itself (its own DLSS) or that has a
// graphics wrapper loaded: two NGX users in one process get in each other's way. Started by our DLL in the game, ends
// with the game.
#include "../engine/engine.hpp"
#include "../engine/ipc.hpp"
#include "../common/log.hpp"
#include "../common/fps_meter.hpp"
#include <cstdio>
#include <cwchar>
#include <map>
#include <shellapi.h>

using namespace nvr;

namespace {

struct EyeHandles {
    uint64_t generation = 0;
    HANDLE in = nullptr, out = nullptr, fence = nullptr; // valid in the client
    HANDLE src_fence = nullptr;
    EyePlan plan;                                         // host-side plan for Submit
    ULONGLONG last_used = 0;
};

HANDLE Dup(HANDLE client, HANDLE h) {
    HANDLE out = nullptr;
    if (h) DuplicateHandle(GetCurrentProcess(), h, client, &out, 0, FALSE, DUPLICATE_SAME_ACCESS);
    return out;
}

void CloseInClient(HANDLE client, HANDLE h) {
    if (h) DuplicateHandle(client, h, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
}

int Serve(DWORD pid) {
    LogInit("host");
    InstallCrashLog();
    HANDLE client = OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, pid);
    if (!client) { Log("host: cannot open client process %lu", pid); return 1; }
    wchar_t name[96];
    ipc::Name(name, 96, L"map", pid);
    HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
    ipc::Name(name, 96, L"req", pid);
    HANDLE req = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
    ipc::Name(name, 96, L"resp", pid);
    HANDLE resp = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
    auto* b = map ? (ipc::Block*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(ipc::Block)) : nullptr;
    if (!b || !req || !resp || b->magic != ipc::kMagic || b->version != ipc::kVersion) {
        Log("host: IPC setup failed for client %lu", pid);
        return 1;
    }
    Log("host: serving client %lu", pid);
    SetFpsSource(pid);
    SettingsWatcher watcher;
    Settings settings;
    std::map<uint64_t, EyeHandles> eyes;
    std::map<void*, uint32_t> eye_ids; // engine eye -> small id given to the game
    uint32_t next_eye_id = 0;
    Engine* engine = nullptr;
    ipc::Name(name, 96, L"host", pid);
    HANDLE alive = CreateEventW(nullptr, TRUE, FALSE, name); // set when the host exits
    b->host_ready = 1;
    // the game waits for each answer: answer fast (above-normal priority, and the
    // next request - a Submit follows its Plan within a millisecond - is watched
    // for actively for a moment before sleeping)
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    LARGE_INTEGER qf;
    QueryPerformanceFrequency(&qf);

    for (;;) {
        bool got = false;
        {
            LARGE_INTEGER t0, t;
            QueryPerformanceCounter(&t0);
            do {
                if (b->seq != b->done_seq) { got = true; break; }
                YieldProcessor();
                QueryPerformanceCounter(&t);
            } while (t.QuadPart - t0.QuadPart < qf.QuadPart / 2000); // ~0.5 ms
        }
        if (got) {
            ResetEvent(req); // (its signal, if already set)
            if (WaitForSingleObject(client, 0) == WAIT_OBJECT_0) break;
        } else {
            HANDLE w[2] = {req, client};
            DWORD r;
            while ((r = WaitForMultipleObjects(2, w, FALSE, 1000)) == WAIT_TIMEOUT) // (nothing asked for: switched off, perhaps)
                if (watcher.Poll(settings) && engine) engine->Configure(settings);
            if (r != WAIT_OBJECT_0) break; // client exited
            if (b->seq == b->done_seq) continue; // a stale signal (its request was taken while spinning)
        }
        MemoryBarrier(); // the request's fields after its number
        if (watcher.Poll(settings) && engine) engine->Configure(settings);
        b->result = 0;
        switch (b->cmd) {
        case ipc::Plan: {
            if (!engine || engine->Lost()) { // (after a lost GPU device: a new engine)
                Engine* n = Engine::ForAdapter(b->luid);
                if (n) engine = n;
            }
            EyePlan p;
            b->run = 0;
            if (b->in.fg_op == 4) { // (is a captured frame finished)
                b->result = engine && engine->Plan(b->in, p) ? 1 : 0;
                break;
            }
            if (engine && engine->Plan(b->in, p) && p.run) {
                // A small number per engine eye, not the 64-bit pointer: a 32-bit
                // game keeps it in a 32-bit pointer, and a cut-off pointer never
                // matched at Submit (no DLSS 5 in 32-bit games, depending on
                // where the host's heap happened to be)
                uint32_t& small = eye_ids[p.engine_eye];
                if (!small) small = ++next_eye_id;
                const uint64_t id = small;
                // Handles of eyes the engine has freed (unused for 30 s) kept the
                // textures alive in the game: close them there
                const ULONGLONG now = GetTickCount64();
                static ULONGLONG next_prune = 0;
                if (now > next_prune) {
                    next_prune = now + 10000;
                    for (auto it = eyes.begin(); it != eyes.end();) {
                        if (it->first != id && now - it->second.last_used > 45000) {
                            CloseInClient(client, it->second.in);
                            CloseInClient(client, it->second.out);
                            CloseInClient(client, it->second.fence);
                            it = eyes.erase(it);
                        } else ++it;
                    }
                }
                EyeHandles& e = eyes[id];
                e.last_used = now;
                const bool new_gen = e.generation != p.generation;
                if (new_gen) {
                    CloseInClient(client, e.in);
                    CloseInClient(client, e.out);
                    e.in = Dup(client, p.tex_in);
                    e.out = Dup(client, p.tex_out);
                    e.generation = p.generation;
                }
                if (new_gen || e.src_fence != p.fence) {
                    CloseInClient(client, e.fence);
                    e.fence = Dup(client, p.fence);
                    e.src_fence = p.fence;
                }
                e.plan = p;
                b->run = 1u | (p.skip_in ? 2u : 0u) | (p.skip_out ? 4u : 0u) | (p.rim_in ? 8u : 0u);
                b->x = p.x; b->y = p.y; b->w = p.w; b->h = p.h;
                b->tex_in = (uint64_t)(uintptr_t)e.in;
                b->tex_out = (uint64_t)(uintptr_t)e.out;
                b->fence = (uint64_t)(uintptr_t)e.fence;
                b->generation = p.generation;
                b->wait_value = p.wait_value;
                b->done_value = p.done_value;
                b->eye_id = id;
                b->result = 1;
            }
            break;
        }
        case ipc::Submit: {
            auto it = eyes.find(b->eye_id);
            if (engine && it != eyes.end() && it->second.plan.wait_value == b->wait_value)
                b->result = engine->Submit(b->in, it->second.plan) ? 1 : 0;
            else
                NVR_LOG_ONCE("host: a Submit did not match its Plan (eye %llu %s) - frame passed through",
                             (unsigned long long)b->eye_id, it == eyes.end() ? "unknown" : "plan changed");
            break;
        }
        case ipc::Status:
            if (engine) engine->FillStatus(&b->status);
            b->result = 1;
            break;
        default: break;
        }
        MemoryBarrier(); // the answer before its number
        b->done_seq = b->seq;
        SetEvent(resp);
    }
    if (alive) SetEvent(alive);
    Log("host: client %lu exited", pid);
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc < 2) return 2;
    return Serve((DWORD)_wtoi(argv[1]));
}
