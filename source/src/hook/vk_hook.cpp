// Neural Rendering VR - GPL-3.0-or-later
//
// Vulkan games using OpenVR or LibOVR create their VkDevice themselves. The
// loader's vkCreateDevice is detoured to add the external memory/semaphore
// extensions the Vulkan bridge needs (only those the GPU supports), and to
// remember each device's physical device and queue family.
#include "hook.hpp"
#include "../bridge/bridge.hpp"
#include "../common/log.hpp"
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

using namespace nvr;

namespace {
PFN_vkCreateDevice g_real_create = nullptr;
PFN_vkEnumerateDeviceExtensionProperties g_enum_ext = nullptr;
std::mutex g_mutex;
std::map<VkDevice, uint32_t> g_family;

VkResult VKAPI_CALL HookCreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci,
                                     const VkAllocationCallbacks* alloc, VkDevice* out) {
    std::vector<const char*> ext(ci->ppEnabledExtensionNames, ci->ppEnabledExtensionNames + ci->enabledExtensionCount);
    std::vector<VkExtensionProperties> avail;
    uint32_t n = 0;
    if (g_enum_ext && g_enum_ext(phys, nullptr, &n, nullptr) == VK_SUCCESS && n) {
        avail.resize(n);
        g_enum_ext(phys, nullptr, &n, avail.data());
    }
    int added = 0;
    for (uint32_t i = 0; i < kVkRequiredDeviceExtensionCount; ++i) {
        const char* want = kVkRequiredDeviceExtensions[i];
        bool have = false, supported = false;
        for (const char* e : ext) have |= strcmp(e, want) == 0;
        for (auto& p : avail) supported |= strcmp(p.extensionName, want) == 0;
        if (!have && supported) { ext.push_back(want); ++added; }
    }
    VkDeviceCreateInfo copy = *ci;
    copy.enabledExtensionCount = (uint32_t)ext.size();
    copy.ppEnabledExtensionNames = ext.data();
    VkResult r = g_real_create(phys, &copy, alloc, out);
    if (r != VK_SUCCESS && added) {
        Log("vulkan: device creation with interop extensions failed (%d); retrying unchanged", (int)r);
        r = g_real_create(phys, ci, alloc, out);
    }
    if (r == VK_SUCCESS && out && *out) {
        VkRememberDevice(*out, phys);
        std::lock_guard<std::mutex> l(g_mutex);
        g_family[*out] = ci->queueCreateInfoCount ? ci->pQueueCreateInfos[0].queueFamilyIndex : 0;
        Log("vulkan: device created (+%d interop extensions)", added);
    }
    return r;
}
} // namespace

namespace nvr::hook {
void InstallVulkan(HMODULE m) {
    g_enum_ext = (PFN_vkEnumerateDeviceExtensionProperties)GetProcAddress(m, "vkEnumerateDeviceExtensionProperties");
    g_real_create = (PFN_vkCreateDevice)Install((void*)GetProcAddress(m, "vkCreateDevice"), (void*)&HookCreateDevice,
                                                "vkCreateDevice");
}
uint32_t VkQueueFamilyOf(VkDevice d) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto it = g_family.find(d);
    if (it != g_family.end()) return it->second;
    uint32_t family = 0;
    return VkLayerDeviceInfo(d, nullptr, &family) ? family : 0;
}
} // namespace nvr::hook
