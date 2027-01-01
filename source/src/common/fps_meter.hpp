// Neural Rendering VR - GPL-3.0-or-later
// The VR panel's FPS counter. Every frame the headset gets is counted where it
// is handed to the runtime (OpenXR xrEndFrame, SteamVR's second eye Submit,
// Oculus ovr_EndFrame / ovr_SubmitFrame): one count is one complete frame
// (both eyes). Frames made by frame generation are counted apart, so the panel
// can say how many of them the game drew itself.
//
// The counts live in a small shared memory block named after the game's
// process: the VR panel may be drawn in another process (the engine host,
// XRBridge32's 64-bit host) and reads the game's block from there.
#pragma once
#include <windows.h>
#include <cstdint>

namespace nvr {

struct FpsCounts {
    volatile LONG frames = 0;    // frames handed to the runtime (both eyes), game + generated
    volatile LONG generated = 0; // of them: made by frame generation
    volatile LONG fresh = 0;     // of those: a new picture (the rest repeats one; for the log)
};

// This process' block (created on first use; null if shared memory is unavailable)
FpsCounts* FpsThisProcess();
// One frame handed to the runtime
void NoteFrameOut(bool generated);
// One of them was a new picture made by frame generation
void NoteFrameMade();
// The counts of the game the VR panel belongs to (this process unless set)
void SetFpsSource(DWORD pid);
FpsCounts* FpsSource();

// Frames per second from two readings of the counts (once a second)
struct FpsRate {
    LONG last_frames = 0, last_gen = 0;
    ULONGLONG at = 0;            // real time (not a game's speed-hacked clock), ms
    float fps = 0, game = 0;     // headset frames per second, of them drawn by the game
    bool gen = false;            // frame generation made frames in the last second
    void Update(const FpsCounts* c);
};

// Milliseconds of real time: the kernel's interrupt time, read from the shared
// user page - not QueryPerformanceCounter / GetTickCount, which speed hacks
// (Cheat Engine) change for the game's process.
ULONGLONG RealMs();
// The same in 100 ns units
ULONGLONG Real100ns();

} // namespace nvr
