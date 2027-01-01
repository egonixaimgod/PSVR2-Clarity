// Neural Rendering VR - GPL-3.0-or-later
// Two editions are built from this one source tree:
//   - the full edition (./build.sh): everything, frame generation included;
//   - the "no frame generation" edition (EDITION=nofg ./build.sh, which defines
//     NVR_NO_FRAMEGEN): frame generation is taken out - no switch in the app or
//     the VR panel, no hotkey, no DLSS Gen download, and the layer and hooks never
//     start it (no shader warm-up, no presenter thread, no pacing). It is made to
//     sit beside OFXR-Bridge, which then does the frame generation: Neural
//     Rendering VR does DLSS 5, post-processing and edge fill on the eye images,
//     OFXR makes the extra frames from that output.
#pragma once

namespace nvr {

#ifdef NVR_NO_FRAMEGEN
inline constexpr bool kFrameGen = false;
inline constexpr const wchar_t* kEditionName = L"No frame generation edition";
inline constexpr const char* kEditionNameA = "no frame generation edition";
#else
inline constexpr bool kFrameGen = true;
inline constexpr const wchar_t* kEditionName = L"";
inline constexpr const char* kEditionNameA = "full edition";
#endif

} // namespace nvr
