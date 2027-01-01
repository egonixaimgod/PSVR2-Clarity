// Neural Rendering VR - GPL-3.0-or-later
// Per-game hook DLL (installed next to a game as dxgi.dll or version.dll).
#pragma once
#include <string>
#include <vector>
#include <windows.h>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

namespace nvr::hook {

// A runtime call the game made: an error inside PSVR2 Clarity (out of memory, a thread that can't
// start) is logged and the call goes on to the runtime as it is - never a C++ exception into
// the game or the runtime (that would end the game)
void GuardFailed(const char* fn, const char* what);

// Create + enable an inline hook on `target` (MinHook). Returns the trampoline.
void* Install(void* target, void* detour, const char* what);
// Number of exports of `m` that point at `target` (more than 1: the linker
// folded identical functions, typically "not supported" stubs, into one), and
// whether `target` is a trivial stub (return a constant).
int ExportsAt(HMODULE m, void* target);
// Names of the exports of `m` at `target`.
std::vector<std::string> ExportNamesAt(HMODULE m, void* target);
bool IsTrivialStub(void* target);
// Patch one pointer slot (vtable / function table). Returns the previous value.
void* PatchSlot(void** slot, void* value);

void InstallOpenVR(HMODULE openvr_api);
// SteamVR client (vrclient[_x64].dll): catches games that link OpenVR statically.
void InstallVrClient(HMODULE vrclient);
// Run `fn` on a worker thread, outside the loader lock (DllMain / LoadLibrary).
void Defer(void (*fn)());
// Is `ret` (a return address) inside a VR runtime module (vrclient, LibOVRRT,
// vrcompositor...)? Such calls are a runtime's internal use of its own API
// (e.g. Meta's or SteamVR's OpenXR runtime), not a game submitting frames.
bool FromRuntimeModule(void* ret);
// (4.6.6) A mod in this process that talks to OpenXR without the OpenXR loader was handed the loader: its frames
// go through the OpenXR layer (a LibOVR runtime that answers with OpenXR, like Dying Light VR's - the LibOVR hook
// stands aside from the start, before the layer's session exists, so nothing is done twice).
bool XrRouted();
void InstallLibOVR(HMODULE libovr_rt);
// Learns the game's D3D12 direct queues (for LibOVR swap chains created before PSVR2 Clarity arrived).
void InstallD3D12QueueCapture();
void InstallVulkan(HMODULE vulkan1);
// Queue family of the first queue a VkDevice was created with (0 if unknown).
uint32_t VkQueueFamilyOf(VkDevice device);

} // namespace nvr::hook
