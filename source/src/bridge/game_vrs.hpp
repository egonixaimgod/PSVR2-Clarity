// Neural Rendering VR - GPL-3.0-or-later
// Game render foveation: variable rate shading (VRS) of the game's own eye
// rendering. The game shades the outside of the fovea at 1/4 or 1/16 of the
// rate - real GPU time saved (unlike DLSS 5's foveation, which only limits
// where DLSS 5 runs). Like fholger's openvr_foveated (whose approach is the
// reference: render targets at least as large as the eye images get the
// pattern), here for every runtime (OpenXR, OpenVR, LibOVR) and:
//  - Direct3D 12 games: D3D12 VRS tier 2 (shading-rate image; NVIDIA RTX /
//    GTX 16, AMD RX 6000+, Intel Arc);
//  - Direct3D 11 games: NVIDIA's NVAPI VRS extension (RTX / GTX 16).
// At the fovea's place and size set in the app (Foveated rendering card) - or
// following the eye tracker - per eye in side-by-side render targets. Off by default.
#pragma once
#include <cstdint>
#include "../common/vrmath.hpp"

struct ID3D11Device;
struct ID3D12Device;

namespace nvr {

// The eye images the game submits (size and field of view): what its eye render targets look like.
void VrsSetEye(int eye, uint32_t w, uint32_t h, const FovTan& fov);
// The game's device (call when it is known; repeated calls are cheap).
void VrsAttachD3D11(ID3D11Device* dev);
void VrsAttachD3D12(ID3D12Device* dev);
// Direct3D 12 tells a render target's size only when its view is made: noted from the game's start on, so that the
// foveation also works when it is switched on later (it changes nothing itself). Without a device: finds it.
void VrsWatchD3D12(ID3D12Device* dev);
// Eye tracking: where an eye looks in its image (0..1); the pattern follows it when the
// fovea is set to follow the eye tracker. Not called / invalid: the fixed fovea.
void VrsSetGaze(int eye, bool valid, float u, float v);
// Test / status: render target binds that got the pattern so far.
uint64_t VrsAppliedCount();

} // namespace nvr
