// Neural Rendering VR - GPL-3.0-or-later
//
// VK_LAYER_PSVR2CLARITY_interop: a tiny implicit Vulkan layer.
//
// PSVR2 Clarity's Vulkan bridge shares images and fences with its D3D12 engine, so
// the game's VkDevice needs VK_KHR_external_memory_win32 and
// VK_KHR_external_semaphore_win32. The hook can add them at vkCreateDevice only
// if it is already in the process; for SteamVR / Oculus games the hook usually
// arrives a moment later (the agent injects it after the VR runtime DLL loads),
// after the device exists. This layer is loaded by the Vulkan loader itself
// when the game creates its instance, so it is always in time.
//
// It changes nothing unless a VR runtime (OpenVR / SteamVR client / LibOVR) is
// loaded in the process when the device is created, and then only appends the
// interop extensions the GPU supports (retrying unchanged if that fails). It
// also remembers each device's physical device and queue family, which the
// hook reads through Nvr_VkDeviceInfo when it arrives late.
//
// Disable with the environment variable DISABLE_PSVR2CLARITY_VK_LAYER=1.
#include <windows.h>
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <cstring>
#include "../common/leftover.hpp"
#include <cwctype>
#include <map>
#include <mutex>
#include <vector>

namespace {

const char* const kInterop[] = {
    "VK_KHR_external_memory",
    "VK_KHR_external_memory_win32",
    "VK_KHR_external_semaphore",
    "VK_KHR_external_semaphore_win32",
    "VK_KHR_dedicated_allocation",
    "VK_KHR_get_memory_requirements2",
};

using Key = void*;
template <class T> Key KeyOf(T h) { return *(void**)h; } // loader dispatch table pointer

struct InstanceData {
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vkDestroyInstance destroy = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties enum_ext = nullptr;
};
struct DeviceData {
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    PFN_vkDestroyDevice destroy = nullptr;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    uint32_t family = 0;
};

std::mutex g_mutex;
std::map<Key, InstanceData> g_instances; // physical devices share their instance's key
std::map<Key, DeviceData> g_devices;
std::map<VkDevice, Key> g_device_keys;   // for Nvr_VkDeviceInfo (handle -> data)

// The VR runtimes' own programs (SteamVR's compositor, server, monitor and web
// helper, Steam, Pimax / Oculus / Virtual Desktop services) load vrclient and
// create Vulkan devices too: they are never touched.
bool RuntimeProcess() {
    wchar_t exe[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    for (wchar_t* c = exe; *c; ++c) *c = (wchar_t)towlower(*c);
    static const wchar_t* const kDirs[] = {L"\\steamvr\\", L"\\steam\\bin\\", L"\\pimax\\", L"\\oculus\\support\\",
                                           L"\\virtual desktop streamer\\", L"\\alvr\\"};
    for (const wchar_t* d : kDirs)
        if (wcsstr(exe, d)) return true;
    const wchar_t* base = wcsrchr(exe, L'\\');
    base = base ? base + 1 : exe;
    static const wchar_t* const kExes[] = {L"steam.exe", L"steamwebhelper.exe", L"vrcompositor.exe", L"vrserver.exe",
                                           L"vrmonitor.exe", L"vrdashboard.exe", L"vrwebhelper.exe", L"vrstartup.exe",
                                           L"ovrserver_x64.exe", L"oculusdash.exe", L"virtualdesktop.streamer.exe"};
    for (const wchar_t* e : kExes)
        if (!wcscmp(base, e)) return true;
    return false;
}

// A game talking to SteamVR (openvr_api.dll) or the Oculus runtime (LibOVR).
// vrclient alone is not enough: it is also loaded by SteamVR's own programs
// and by SteamVR's OpenXR runtime (OpenXR apps don't need this layer).
bool VrProcess() {
    if (RuntimeProcess()) return false;
    for (const wchar_t* m : {L"openvr_api.dll", L"LibOVRRT64_1.dll", L"LibOVRRT32_1.dll", APP_ID_W L"_Hook.dll",
                             APP_ID_W L"_Hook32.dll"})
        if (GetModuleHandleW(m)) return true;
    return false;
}

template <class Info, class Link>
Info* FindLink(const void* chain, VkStructureType type) {
    auto* p = (Info*)chain;
    while (p && !(p->sType == type && p->function == VK_LAYER_LINK_INFO)) p = (Info*)p->pNext;
    return p;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* alloc,
                                              VkInstance* out) {
    auto* link = FindLink<VkLayerInstanceCreateInfo, VkLayerInstanceLink>(ci->pNext, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO);
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr next = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext; // for the next layer
    auto create = (PFN_vkCreateInstance)next(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = create(ci, alloc, out);
    if (r != VK_SUCCESS) return r;
    InstanceData d;
    d.instance = *out;
    d.gipa = next;
    d.destroy = (PFN_vkDestroyInstance)next(*out, "vkDestroyInstance");
    d.enum_ext = (PFN_vkEnumerateDeviceExtensionProperties)next(*out, "vkEnumerateDeviceExtensionProperties");
    std::lock_guard<std::mutex> l(g_mutex);
    g_instances[KeyOf(*out)] = d;
    return r;
}

VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance instance, const VkAllocationCallbacks* alloc) {
    if (!instance) return;
    PFN_vkDestroyInstance destroy = nullptr;
    {
        std::lock_guard<std::mutex> l(g_mutex);
        auto it = g_instances.find(KeyOf(instance));
        if (it == g_instances.end()) return;
        destroy = it->second.destroy;
        g_instances.erase(it);
    }
    if (destroy) destroy(instance, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci,
                                            const VkAllocationCallbacks* alloc, VkDevice* out) {
    auto* link = FindLink<VkLayerDeviceCreateInfo, VkLayerDeviceLink>(ci->pNext, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO);
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    InstanceData inst;
    {
        std::lock_guard<std::mutex> l(g_mutex);
        auto it = g_instances.find(KeyOf(phys));
        if (it != g_instances.end()) inst = it->second;
    }
    auto create = (PFN_vkCreateDevice)next_gipa(inst.instance, "vkCreateDevice");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;

    std::vector<const char*> ext(ci->ppEnabledExtensionNames, ci->ppEnabledExtensionNames + ci->enabledExtensionCount);
    int added = 0;
    if (VrProcess() && inst.enum_ext) {
        uint32_t n = 0;
        std::vector<VkExtensionProperties> avail;
        if (inst.enum_ext(phys, nullptr, &n, nullptr) == VK_SUCCESS && n) {
            avail.resize(n);
            if (inst.enum_ext(phys, nullptr, &n, avail.data()) != VK_SUCCESS) avail.clear();
            avail.resize(n);
        }
        for (const char* want : kInterop) {
            bool have = false, supported = false;
            for (const char* e : ext) have |= strcmp(e, want) == 0;
            for (auto& p : avail) supported |= strcmp(p.extensionName, want) == 0;
            if (!have && supported) { ext.push_back(want); ++added; }
        }
    }
    VkResult r;
    if (added) {
        VkDeviceCreateInfo copy = *ci;
        copy.enabledExtensionCount = (uint32_t)ext.size();
        copy.ppEnabledExtensionNames = ext.data();
        r = create(phys, &copy, alloc, out);
        if (r != VK_SUCCESS) r = create(phys, ci, alloc, out); // never make device creation fail
    } else {
        r = create(phys, ci, alloc, out);
    }
    if (r == VK_ERROR_EXTENSION_NOT_PRESENT && inst.enum_ext) {
        // The game asked for an extension this GPU lacks. OpenXR games (xrGetVulkanDeviceExtensionsKHR)
        // get PSVR2 Clarity's interop extensions on their list: one the GPU / driver doesn't have
        // must never stop the game from starting - taken out again (only those), and tried once more.
        uint32_t n = 0;
        std::vector<VkExtensionProperties> avail;
        if (inst.enum_ext(phys, nullptr, &n, nullptr) == VK_SUCCESS && n) {
            avail.resize(n);
            if (inst.enum_ext(phys, nullptr, &n, avail.data()) != VK_SUCCESS) avail.clear();
            avail.resize(n);
        }
        std::vector<const char*> keep;
        int dropped = 0;
        for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i) {
            const char* e = ci->ppEnabledExtensionNames[i];
            bool ours = false, supported = false;
            for (const char* x : kInterop) ours |= strcmp(e, x) == 0;
            for (auto& p : avail) supported |= strcmp(p.extensionName, e) == 0;
            if (ours && !supported && !avail.empty()) { ++dropped; continue; }
            keep.push_back(e);
        }
        if (dropped) {
            VkDeviceCreateInfo copy = *ci;
            copy.enabledExtensionCount = (uint32_t)keep.size();
            copy.ppEnabledExtensionNames = keep.data();
            r = create(phys, &copy, alloc, out);
        }
    }
    if (r != VK_SUCCESS) return r;
    DeviceData d;
    d.gdpa = next_gdpa;
    d.destroy = (PFN_vkDestroyDevice)next_gdpa(*out, "vkDestroyDevice");
    d.physical = phys;
    d.family = ci->queueCreateInfoCount ? ci->pQueueCreateInfos[0].queueFamilyIndex : 0;
    std::lock_guard<std::mutex> l(g_mutex);
    g_devices[KeyOf(*out)] = d;
    g_device_keys[*out] = KeyOf(*out);
    return r;
}

VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks* alloc) {
    if (!device) return;
    PFN_vkDestroyDevice destroy = nullptr;
    {
        std::lock_guard<std::mutex> l(g_mutex);
        auto it = g_devices.find(KeyOf(device));
        if (it == g_devices.end()) return;
        destroy = it->second.destroy;
        g_devices.erase(it);
        g_device_keys.erase(device);
    }
    if (destroy) destroy(device, alloc);
}

PFN_vkVoidFunction Own(const char* name) {
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)&CreateInstance;
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)&DestroyInstance;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)&CreateDevice;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)&DestroyDevice;
    return nullptr;
}

} // namespace

extern "C" {

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* name) {
    if (!name) return nullptr;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)&vkGetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)&vkGetDeviceProcAddr;
    if (PFN_vkVoidFunction f = Own(name)) return f;
    if (!instance) return nullptr;
    PFN_vkGetInstanceProcAddr next = nullptr;
    {
        std::lock_guard<std::mutex> l(g_mutex);
        auto it = g_instances.find(KeyOf(instance));
        if (it != g_instances.end()) next = it->second.gipa;
    }
    return next ? next(instance, name) : nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* name) {
    if (!name || !device) return nullptr;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)&vkGetDeviceProcAddr;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)&DestroyDevice;
    PFN_vkGetDeviceProcAddr next = nullptr;
    {
        std::lock_guard<std::mutex> l(g_mutex);
        auto it = g_devices.find(KeyOf(device));
        if (it != g_devices.end()) next = it->second.gdpa;
    }
    return next ? next(device, name) : nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* v) {
    if (!v || v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    nvr::DropLeftoverLayers((const void*)&vkNegotiateLoaderLayerInterfaceVersion);
    { // stays loaded: PSVR2 Clarity's hook keeps pointers into this DLL (Nvr_VkDeviceInfo)
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&vkNegotiateLoaderLayerInterfaceVersion, &self);
    }
    if (v->loaderLayerInterfaceVersion >= 2) {
        v->pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
        v->pfnGetDeviceProcAddr = &vkGetDeviceProcAddr;
        v->pfnGetPhysicalDeviceProcAddr = nullptr;
        v->loaderLayerInterfaceVersion = 2;
    }
    return VK_SUCCESS;
}

// For PSVR2 Clarity's hook: physical device and queue family of a device the game
// created before the hook arrived. Returns 1 if the device is known.
__declspec(dllexport) int Nvr_VkDeviceInfo(VkDevice device, VkPhysicalDevice* physical, uint32_t* family) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto k = g_device_keys.find(device);
    if (k == g_device_keys.end()) return 0;
    auto it = g_devices.find(k->second);
    if (it == g_devices.end()) return 0;
    if (physical) *physical = it->second.physical;
    if (family) *family = it->second.family;
    return 1;
}

// The devices alive in this process (for a LibOVR Vulkan swap chain created
// before the hook arrived: with one device, it is that one). Returns the count.
__declspec(dllexport) int Nvr_VkDevices(VkDevice* out, int max) {
    std::lock_guard<std::mutex> l(g_mutex);
    int n = 0;
    for (auto& [dev, key] : g_device_keys) {
        if (out && n < max) out[n] = dev;
        ++n;
    }
    return n;
}

} // extern "C"
