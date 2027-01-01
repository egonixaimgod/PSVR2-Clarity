// Neural Rendering VR - GPL-3.0-or-later
// OpenXR API layer order next to frame-generation layers (OFXR-Bridge, both
// forks). The loader chains implicit layers in registry order: HKLM before
// HKCU, and within one key in the order the values were written - the first
// is nearest the game. PSVR2 Clarity has to be above a frame generator,
// so DLSS 5 runs once per frame the game draws and the generator makes its
// frames from the DLSS 5 image; below it, DLSS 5 would also process every
// generated frame (double cost) and OFXR's virtual frame loop would hide the
// game's own images from it.
#pragma once
#include <string>

namespace nvr {

// True for a frame-generation layer's manifest path (OFXR-Bridge: XRFrameBridge / OFXRBridge).
bool IsFrameGenLayerManifest(const std::wstring& path);
// Moves frame-generation layers that are registered before Neural Rendering
// VR's in the same key after it (their values are written again, unchanged).
// HKLM, both registry views; HKCU always comes after HKLM. Needs write access
// to HKLM (installer / elevated agent). Returns how many were moved; `log`
// receives a line per move.
int EnsureLayerOrder(std::wstring* log = nullptr);

// What the OpenXR loader will chain for a 64-bit game (HKLM, then HKCU; in each
// key the order the values were written - the first is nearest the game).
struct LayerOrderInfo {
    bool ours = false;        // PSVR2 Clarity's layer is registered and enabled
    bool ofxr = false;        // OFXR-Bridge's layer is registered
    bool ofxr_on = false;     // ... and enabled (value 0)
    bool ofxr_above = false;  // enabled and nearer the game than PSVR2 Clarity (it should be below)
    bool ofxr_hkcu = false;   // OFXR registered for this user only
};
LayerOrderInfo ReadLayerOrder();

} // namespace nvr
