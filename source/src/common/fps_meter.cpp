// Neural Rendering VR - GPL-3.0-or-later
#include "fps_meter.hpp"
#include <cstdio>
#include <mutex>

namespace nvr {

namespace {
FpsCounts* Open(DWORD pid, bool create) {
    wchar_t name[96];
    swprintf(name, 96, L"Local\\" APP_ID_W L"_fps_%lu", (unsigned long)pid);
    HANDLE m = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(FpsCounts), name)
                      : OpenFileMappingW(FILE_MAP_READ, FALSE, name);
    if (!m) return nullptr;
    void* p = MapViewOfFile(m, create ? FILE_MAP_ALL_ACCESS : FILE_MAP_READ, 0, 0, sizeof(FpsCounts));
    if (!p) { CloseHandle(m); return nullptr; }
    return reinterpret_cast<FpsCounts*>(p); // (kept for the process' lifetime)
}
std::mutex g_mx;
FpsCounts* g_own = nullptr;
bool g_own_tried = false;
DWORD g_source = 0;
FpsCounts* g_source_map = nullptr;
ULONGLONG g_source_retry = 0;
} // namespace

ULONGLONG Real100ns() {
    // KUSER_SHARED_DATA.InterruptTime (offset 8): High1Time / LowPart / High2Time
    const volatile ULONG* p = reinterpret_cast<const volatile ULONG*>(0x7FFE0008);
    for (;;) {
        const ULONG hi = p[1];
        const ULONG lo = p[0];
        if (hi == p[2]) return ((ULONGLONG)hi << 32) | lo;
    }
}
ULONGLONG RealMs() { return Real100ns() / 10000; }

FpsCounts* FpsThisProcess() {
    std::lock_guard<std::mutex> l(g_mx);
    if (!g_own_tried) {
        g_own_tried = true;
        g_own = Open(GetCurrentProcessId(), true);
    }
    return g_own;
}

void NoteFrameOut(bool generated) {
    FpsCounts* c = FpsThisProcess();
    if (!c) return;
    InterlockedIncrement(&c->frames);
    if (generated) InterlockedIncrement(&c->generated);
}

void NoteFrameMade() {
    if (FpsCounts* c = FpsThisProcess()) InterlockedIncrement(&c->fresh);
}

void SetFpsSource(DWORD pid) {
    std::lock_guard<std::mutex> l(g_mx);
    if (pid == g_source) return;
    g_source = pid;
    g_source_map = nullptr;
    g_source_retry = 0;
}

FpsCounts* FpsSource() {
    DWORD pid;
    {
        std::lock_guard<std::mutex> l(g_mx);
        pid = g_source;
        if (pid && pid != GetCurrentProcessId()) {
            if (!g_source_map && GetTickCount64() >= g_source_retry) {
                g_source_map = Open(pid, false);
                g_source_retry = GetTickCount64() + 2000;
            }
            return g_source_map;
        }
    }
    return FpsThisProcess();
}

void FpsRate::Update(const FpsCounts* c) {
    const ULONGLONG now = RealMs();
    if (!c) { fps = game = 0; gen = false; return; }
    const LONG f = c->frames, g = c->generated;
    if (!at) { at = now; last_frames = f; last_gen = g; return; }
    if (now - at < 1000) return;
    const float k = 1000.f / (float)(now - at);
    const LONG df = f - last_frames, dg = g - last_gen;
    fps = df * k;
    game = (df - dg) * k;
    gen = dg > 0;
    last_frames = f;
    last_gen = g;
    at = now;
}

} // namespace nvr
