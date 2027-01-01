// Neural Rendering VR - GPL-3.0-or-later
//
// Bridges move one eye region of a game's image into the engine and back.
// Each call is made from the game's render thread right before the image is
// handed to the VR runtime (xrReleaseSwapchainImage, IVRCompositor::Submit,
// ovr_CommitTextureSwapChain).
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <cstdint>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>
#include "../engine/engine_api.hpp"

namespace nvr {

struct Viewport { uint32_t x = 0, y = 0, w = 0, h = 0; };

// ---- Direct3D 11 -------------------------------------------------------------
// `in.format`/`in.encoded` are filled from the texture if left Unknown.
// Several eyes of one texture (an eye pair in one image): copied in together,
// then processed back to back, then copied back. Returns how many were done.
struct D3D11EyeJob {
    uint32_t slice;
    Viewport vp;
    EyeInput* in;
    bool done;
};
int ProcessEyesD3D11(ID3D11Device* device, ID3D11Texture2D* tex, D3D11EyeJob* jobs, int n);
bool ProcessEyeD3D11(ID3D11Device* device, ID3D11Texture2D* texture, uint32_t array_slice, const Viewport& vp,
                     EyeInput& in);

// A legacy or NT shared texture handle from another device - OpenVR's
// TextureType_DXGISharedHandle, which Direct3D 9 / 10 games and VR mods
// submit (D3D9Ex shared surfaces). Opened on our own D3D11 device on the
// headset's adapter, processed there, flushed and waited for before return.
// `uv` = u0,u1,v0,v1 of the eye area (null = whole texture); `color_space` is
// OpenVR's EColorSpace (0 auto, 1 gamma, 2 linear).
bool ProcessEyeSharedHandle(HANDLE handle, uint32_t array_slice, const float* uv, int color_space, EyeInput& in);
// D3D11 device of our own on the headset's adapter (null if none); caller releases.
ID3D11Device* CreateOwnD3D11Device();
// Frame generation for Direct3D 9 / 10 games: an image of our own like the shared texture
// `like` (its format; the size of its eye area `uv` = u0,u1,v0,v1, null = whole), shareable
// with a legacy handle (*shared); *w / *h = its size. Made on the same device of our own
// that opens the games' shared handles. Free with FreeSharedEyeTexture.
bool MakeSharedEyeTexture(HANDLE like, const float* uv, HANDLE* shared, void** keep, uint32_t* w, uint32_t* h);
void FreeSharedEyeTexture(void* keep);

// ---- Direct3D 12 -------------------------------------------------------------
// `state` is the resource state the image is in when handed over.
bool ProcessEyeD3D12(ID3D12CommandQueue* queue, ID3D12Resource* texture, uint32_t array_slice, const Viewport& vp,
                     D3D12_RESOURCE_STATES state, EyeInput& in);
// Several eyes of one image (as ProcessEyesD3D11): copied in together, processed back to
// back, copied back. Returns how many were done.
struct D3D12EyeJob {
    uint32_t slice;
    Viewport vp;
    EyeInput* in;
    bool done;
};
int ProcessEyesD3D12(ID3D12CommandQueue* queue, ID3D12Resource* texture, D3D12EyeJob* jobs, int n, D3D12_RESOURCE_STATES state);

// ---- OpenGL ------------------------------------------------------------------
// `texture` is a GL texture name (GL_TEXTURE_2D or GL_TEXTURE_2D_ARRAY + layer)
// of the GL context current on this thread. `gl_format` is its internal format
// if known (0 = ask GL). The eye area is either `rect_gl` (pixels, GL
// convention: rows counted from the bottom; OpenXR imageRect) or, when it is
// null, the horizontal range u0..u1 over the full height (OpenVR bounds).
bool ProcessEyeGL(uint32_t texture, uint32_t target, uint32_t layer, int64_t gl_format, float u0, float u1,
                  const Viewport* rect_gl, EyeInput& in);

// ---- Vulkan ------------------------------------------------------------------
struct VkEye {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family = 0;
    VkImage image = VK_NULL_HANDLE;
    uint32_t array_layer = 0;
    int format = 0;                 // VkFormat of the image
    VkImageLayout layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
};
bool ProcessEyeVulkan(const VkEye& eye, const Viewport& vp, EyeInput& in);
// Frame generation for Vulkan games: an image of our own on the game's device, like the
// game's (eye.format, w x h), left in eye.layout (what the runtime expects at submit).
bool MakeVulkanEyeImage(const VkEye& eye, uint32_t w, uint32_t h, VkImage* image, VkDeviceMemory* memory);
void FreeVulkanEyeImage(VkDevice device, VkImage image, VkDeviceMemory memory);

// Device extensions a Vulkan app must enable for the Vulkan bridge.
extern const char* const kVkRequiredDeviceExtensions[];
extern const uint32_t kVkRequiredDeviceExtensionCount;
// Remember physical device of a VkDevice (filled by the vkCreateDevice hook).
void VkRememberDevice(VkDevice device, VkPhysicalDevice physical);
VkPhysicalDevice VkLookupPhysical(VkDevice device);
// What PSVR2 Clarity's Vulkan layer (PSVR2Clarity_VkLayer*.dll) knows about a device.
bool VkLayerDeviceInfo(VkDevice device, VkPhysicalDevice* physical, uint32_t* family);
// The only VkDevice in the process according to the layer (null if none or several).
VkDevice VkLayerSingleDevice();

// Drop every cached object for a device/queue that the game is about to destroy.
void ForgetD3D11Device(ID3D11Device* device);
void ForgetD3D12Queue(ID3D12CommandQueue* queue);
void ForgetVkDevice(VkDevice device);

// Last engine used by any bridge in this process (for status reporting).
EngineApi* LastEngine();
const char* LastGfxApi();

} // namespace nvr
