// Neural Rendering VR - GPL-3.0-or-later
//
// Eye gaze for the paths that have no OpenXR eye-gaze extension to ask: SteamVR
// (OpenVR) and Oculus (LibOVR) games, and OpenXR runtimes that do not offer
// XR_EXT_eye_gaze_interaction.
//
// The 64-bit agent reads Pimax's eye tracker through Pimax's own client
// library (libPVRClient64.dll, the same source PimaxXR uses) and publishes the
// latest sample in a small shared-memory block. Games only read that block:
// nothing of Pimax's client is ever loaded into a game, it costs a few
// nanoseconds per frame, and 32-bit games get the same gaze as 64-bit ones.
#pragma once
#include <windows.h>
#include "vrmath.hpp"

namespace nvr {

// Agent side: reads the eye tracker while some setting asks for eye-tracked
// foveation, and publishes it. Runs until `quit` is signalled.
DWORD WINAPI PvrGazeServiceThread(void* quit_event);

// (4.6.9) Game side, no agent running: this process publishes the gaze itself (once; cheap to call often)
void EnsureGazeService();

// Game side. The gaze direction in the head (view) frame, -Z forward, +Y up,
// held through blinks for `hold_ms`. False when there is no fresh sample (no
// Pimax eye tracker, the agent is not running, or the gaze was lost for longer).
bool SharedGaze(float hold_ms, Vec3& dir_in_head);

// True while the agent publishes and an eye tracker answers. Cheap; for logs
// and for choosing this source over none.
bool SharedGazeAvailable();

// Projects a head-frame gaze onto one eye's image: `eye_in_head` is the eye's
// orientation relative to the head (canted displays), `fov` its tangents.
bool GazeToEyeUV(const Vec3& dir_in_head, const Quat& eye_in_head, const FovTan& fov, float& u, float& v);

} // namespace nvr
