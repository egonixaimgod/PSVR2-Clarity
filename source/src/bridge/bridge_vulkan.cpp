// Neural Rendering VR - GPL-3.0-or-later
//
// Vulkan bridge: the engine's D3D12 shared textures are imported as VkImages
// (VK_KHR_external_memory_win32, D3D12_RESOURCE handle type) and its shared
// fences as VkSemaphores (VK_KHR_external_semaphore_win32, D3D12_FENCE handle
// type, values passed with VkD3D12FenceSubmitInfoKHR).
#include "bridge.hpp"
#include "../common/log.hpp"
#include <map>
#include <mutex>
#include <vector>

namespace nvr {

void SetLastEngine(EngineApi* e, const char* api);

const char* const kVkRequiredDeviceExtensions[] = {
    "VK_KHR_external_memory",
    "VK_KHR_external_memory_win32",
    "VK_KHR_external_semaphore",
    "VK_KHR_external_semaphore_win32",
    "VK_KHR_dedicated_allocation",
    "VK_KHR_get_memory_requirements2",
};
const uint32_t kVkRequiredDeviceExtensionCount = 6;

static std::mutex g_phys_mutex;
static std::map<VkDevice, VkPhysicalDevice> g_phys;
void VkRememberDevice(VkDevice d, VkPhysicalDevice p) {
    std::lock_guard<std::mutex> l(g_phys_mutex);
    g_phys[d] = p;
}
// Devices created before the hook arrived: PSVR2 Clarity's Vulkan layer saw them.
bool VkLayerDeviceInfo(VkDevice d, VkPhysicalDevice* physical, uint32_t* family) {
    HMODULE m = GetModuleHandleW(sizeof(void*) == 8 ? APP_ID_W L"_VkLayer.dll" : APP_ID_W L"_VkLayer32.dll");
    using InfoFn = int (*)(VkDevice, VkPhysicalDevice*, uint32_t*);
    auto info = m ? (InfoFn)GetProcAddress(m, "Nvr_VkDeviceInfo") : nullptr;
    return info && info(d, physical, family) == 1;
}
VkDevice VkLayerSingleDevice() {
    HMODULE m = GetModuleHandleW(sizeof(void*) == 8 ? APP_ID_W L"_VkLayer.dll" : APP_ID_W L"_VkLayer32.dll");
    using DevicesFn = int (*)(VkDevice*, int);
    auto devices = m ? (DevicesFn)GetProcAddress(m, "Nvr_VkDevices") : nullptr;
    VkDevice d = VK_NULL_HANDLE;
    return devices && devices(&d, 1) == 1 ? d : VK_NULL_HANDLE;
}
VkPhysicalDevice VkLookupPhysical(VkDevice d) {
    {
        std::lock_guard<std::mutex> l(g_phys_mutex);
        auto it = g_phys.find(d);
        if (it != g_phys.end()) return it->second;
    }
    VkPhysicalDevice p = VK_NULL_HANDLE;
    return VkLayerDeviceInfo(d, &p, nullptr) ? p : VK_NULL_HANDLE;
}

namespace {

struct Fns {
#define F(n) PFN_##n n = nullptr;
    F(vkCreateImage) F(vkDestroyImage) F(vkGetImageMemoryRequirements) F(vkAllocateMemory) F(vkFreeMemory)
    F(vkBindImageMemory) F(vkGetMemoryWin32HandlePropertiesKHR) F(vkCreateSemaphore) F(vkDestroySemaphore)
    F(vkImportSemaphoreWin32HandleKHR) F(vkCreateCommandPool) F(vkAllocateCommandBuffers) F(vkBeginCommandBuffer)
    F(vkEndCommandBuffer) F(vkCmdPipelineBarrier) F(vkCmdCopyImage) F(vkQueueSubmit) F(vkCreateFence)
    F(vkWaitForFences) F(vkResetFences) F(vkResetCommandBuffer)
#undef F
};

struct Opened {
    uint64_t generation = 0;
    VkImage in = VK_NULL_HANDLE, out = VK_NULL_HANDLE;
    VkDeviceMemory in_mem = VK_NULL_HANDLE, out_mem = VK_NULL_HANDLE;
    bool out_initialized = false;
    VkSemaphore sem = VK_NULL_HANDLE;
    HANDLE sem_handle = nullptr;
    ULONGLONG last_used = 0;
};

constexpr int kRing = 16;

struct DevCtx {
    bool failed = false;
    Fns f;
    EngineApi* engine = nullptr;
    LUID luid{};
    VkPhysicalDeviceMemoryProperties mem{};
    uint32_t family = UINT32_MAX;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd[kRing] = {};
    VkFence fence[kRing] = {};
    bool fence_pending[kRing] = {};
    int pos = 0;
    std::map<void*, Opened> eyes;
    ULONGLONG next_prune = 0;
};

std::mutex g_mutex;
std::map<VkDevice, DevCtx> g_devs;

HMODULE VulkanModule() {
    HMODULE m = GetModuleHandleW(L"vulkan-1.dll");
    return m ? m : LoadLibraryW(L"vulkan-1.dll");
}

DevCtx* GetCtx(const VkEye& e) {
    auto it = g_devs.find(e.device);
    if (it != g_devs.end()) return it->second.failed ? nullptr : &it->second;
    DevCtx& c = g_devs[e.device];
    c.failed = true;
    HMODULE vk = VulkanModule();
    if (!vk) return nullptr;
    auto gdpa = (PFN_vkGetDeviceProcAddr)GetProcAddress(vk, "vkGetDeviceProcAddr");
    auto mem_props = (PFN_vkGetPhysicalDeviceMemoryProperties)GetProcAddress(vk, "vkGetPhysicalDeviceMemoryProperties");
    auto props2 = (PFN_vkGetPhysicalDeviceProperties2)GetProcAddress(vk, "vkGetPhysicalDeviceProperties2");
    if (!gdpa || !mem_props) return nullptr;
#define F(n) c.f.n = (PFN_##n)gdpa(e.device, #n);
    F(vkCreateImage) F(vkDestroyImage) F(vkGetImageMemoryRequirements) F(vkAllocateMemory) F(vkFreeMemory)
    F(vkBindImageMemory) F(vkGetMemoryWin32HandlePropertiesKHR) F(vkCreateSemaphore) F(vkDestroySemaphore)
    F(vkImportSemaphoreWin32HandleKHR) F(vkCreateCommandPool) F(vkAllocateCommandBuffers) F(vkBeginCommandBuffer)
    F(vkEndCommandBuffer) F(vkCmdPipelineBarrier) F(vkCmdCopyImage) F(vkQueueSubmit) F(vkCreateFence)
    F(vkWaitForFences) F(vkResetFences) F(vkResetCommandBuffer)
#undef F
    if (!c.f.vkGetMemoryWin32HandlePropertiesKHR || !c.f.vkImportSemaphoreWin32HandleKHR) {
        Log("vulkan: the app's VkDevice lacks VK_KHR_external_memory_win32 / external_semaphore_win32 - it was created "
            "before " APP_NAME " arrived. Install the Vulkan helper layer (" APP_ID "-LayerInstaller) and restart the game.");
        return nullptr;
    }
    VkPhysicalDevice phys = e.physical ? e.physical : VkLookupPhysical(e.device);
    if (!phys) { Log("vulkan: physical device unknown"); return nullptr; }
    mem_props(phys, &c.mem);

    LUID luid{};
    bool luid_ok = false;
    if (props2) {
        VkPhysicalDeviceIDProperties idp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &idp};
        props2(phys, &p2);
        if (idp.deviceLUIDValid) { memcpy(&luid, idp.deviceLUID, sizeof luid); luid_ok = true; }
    }
    if (!luid_ok) {
        // Vulkan 1.0 instance: no LUID query. Fall back to the NVIDIA adapter.
        if (!DefaultAdapterLuid(luid)) { Log("vulkan: no device LUID"); return nullptr; }
        Log("vulkan: device LUID unavailable, using the primary NVIDIA adapter");
    }
    c.engine = AcquireEngine(luid);
    c.luid = luid;
    if (!c.engine) { Log("vulkan: engine unavailable"); return nullptr; }

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = e.queue_family;
    if (c.f.vkCreateCommandPool(e.device, &pci, nullptr, &c.pool) != VK_SUCCESS) return nullptr;
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = c.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = kRing;
    if (c.f.vkAllocateCommandBuffers(e.device, &cai, c.cmd) != VK_SUCCESS) return nullptr;
    for (int i = 0; i < kRing; ++i) {
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (c.f.vkCreateFence(e.device, &fci, nullptr, &c.fence[i]) != VK_SUCCESS) return nullptr;
    }
    c.family = e.queue_family;
    c.failed = false;
    Log("vulkan: bridge ready for device %p", (void*)e.device);
    return &c;
}

VkFormat CanonicalVk(PixelFormat f) {
    switch (f) {
    case PixelFormat::RGBA8: return VK_FORMAT_R8G8B8A8_UNORM;
    case PixelFormat::BGRA8: return VK_FORMAT_B8G8R8A8_UNORM;
    case PixelFormat::RGB10A2: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case PixelFormat::RGBA16F: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case PixelFormat::RG11B10F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    default: return VK_FORMAT_UNDEFINED;
    }
}

bool ImportImage(DevCtx& c, VkDevice dev, HANDLE h, uint32_t w, uint32_t hgt, VkFormat fmt, VkImage& img,
                 VkDeviceMemory& mem) {
    VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ext};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, hgt, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (c.f.vkCreateImage(dev, &ici, nullptr, &img) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    c.f.vkGetImageMemoryRequirements(dev, img, &req);
    VkMemoryWin32HandlePropertiesKHR hp{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    c.f.vkGetMemoryWin32HandlePropertiesKHR(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, h, &hp);
    uint32_t bits = req.memoryTypeBits & (hp.memoryTypeBits ? hp.memoryTypeBits : ~0u);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < c.mem.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (c.mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
    if (type == UINT32_MAX)
        for (uint32_t i = 0; i < c.mem.memoryTypeCount; ++i)
            if (bits & (1u << i)) { type = i; break; }
    if (type == UINT32_MAX) { c.f.vkDestroyImage(dev, img, nullptr); img = VK_NULL_HANDLE; return false; }
    VkImportMemoryWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    imp.handle = h;
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &imp};
    ded.image = img;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ded};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    if (c.f.vkAllocateMemory(dev, &mai, nullptr, &mem) != VK_SUCCESS ||
        c.f.vkBindImageMemory(dev, img, mem, 0) != VK_SUCCESS) {
        if (mem) c.f.vkFreeMemory(dev, mem, nullptr);
        c.f.vkDestroyImage(dev, img, nullptr);
        img = VK_NULL_HANDLE;
        mem = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

void ReleaseImages(DevCtx& c, VkDevice dev, Opened& o) {
    if (o.in) c.f.vkDestroyImage(dev, o.in, nullptr);
    if (o.out) c.f.vkDestroyImage(dev, o.out, nullptr);
    if (o.in_mem) c.f.vkFreeMemory(dev, o.in_mem, nullptr);
    if (o.out_mem) c.f.vkFreeMemory(dev, o.out_mem, nullptr);
    o.in = o.out = VK_NULL_HANDLE;
    o.in_mem = o.out_mem = VK_NULL_HANDLE;
    o.out_initialized = false;
}

VkCommandBuffer Begin(DevCtx& c, VkDevice dev, int& slot) {
    slot = c.pos;
    c.pos = (c.pos + 1) % kRing;
    if (c.fence_pending[slot]) {
        c.f.vkWaitForFences(dev, 1, &c.fence[slot], VK_TRUE, 10000000000ull);
        c.f.vkResetFences(dev, 1, &c.fence[slot]);
        c.fence_pending[slot] = false;
    }
    c.f.vkResetCommandBuffer(c.cmd[slot], 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    c.f.vkBeginCommandBuffer(c.cmd[slot], &bi);
    return c.cmd[slot];
}

void ImageBarrier(DevCtx& c, VkCommandBuffer cb, VkImage img, uint32_t layer, VkImageLayout from, VkImageLayout to,
                  VkAccessFlags src_access, VkAccessFlags dst_access, uint32_t src_family = VK_QUEUE_FAMILY_IGNORED,
                  uint32_t dst_family = VK_QUEUE_FAMILY_IGNORED) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = src_family;
    b.dstQueueFamilyIndex = dst_family;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
    c.f.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &b);
}

bool SubmitWith(DevCtx& c, VkQueue q, int slot, VkSemaphore sem, uint64_t value, bool signal) {
    VkD3D12FenceSubmitInfoKHR fi{VK_STRUCTURE_TYPE_D3D12_FENCE_SUBMIT_INFO_KHR};
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, &fi};
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (signal) {
        fi.signalSemaphoreValuesCount = 1;
        fi.pSignalSemaphoreValues = &value;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &sem;
    } else {
        fi.waitSemaphoreValuesCount = 1;
        fi.pWaitSemaphoreValues = &value;
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &sem;
        si.pWaitDstStageMask = &stage;
    }
    si.commandBufferCount = 1;
    si.pCommandBuffers = &c.cmd[slot];
    VkResult r = c.f.vkQueueSubmit(q, 1, &si, c.fence[slot]);
    c.fence_pending[slot] = r == VK_SUCCESS;
    return r == VK_SUCCESS;
}

} // namespace

bool ProcessEyeVulkan(const VkEye& e, const Viewport& vp, EyeInput& in) {
    if (!e.device || !e.queue || !e.image) return false;
    std::lock_guard<std::mutex> l(g_mutex);
    DevCtx* c = GetCtx(e);
    if (!c) return false;
    if (e.queue_family != c->family) { NVR_LOG_ONCE("vulkan: frames submitted on a second queue family are skipped"); return false; }
    if (c->engine->Lost()) c->engine = RenewEngine(c->engine, c->luid); // after a lost GPU device: the new engine
    SetLastEngine(c->engine, "Vulkan");

    if (in.format == PixelFormat::Unknown) {
        bool srgb = false;
        in.format = FromVk(e.format, &srgb);
        if (srgb) in.encoded = true;
    }
    if (in.format == PixelFormat::Unknown) { NVR_LOG_ONCE("vulkan: unsupported image format %d", e.format); return false; }
    if (vp.w == 0 || vp.h == 0) return false;
    in.eye_w = vp.w;
    in.eye_h = vp.h;

    EyePlan plan;
    if (!c->engine->Plan(in, plan)) return false;
    const VkFormat fmt = CanonicalVk(in.format);

    // close imports of engine eyes freed by the engine (unused for 30 s)
    const ULONGLONG now = GetTickCount64();
    if (now > c->next_prune) {
        c->next_prune = now + 10000;
        for (auto it = c->eyes.begin(); it != c->eyes.end();) {
            if (now - it->second.last_used > 45000) {
                ReleaseImages(*c, e.device, it->second);
                if (it->second.sem) c->f.vkDestroySemaphore(e.device, it->second.sem, nullptr);
                it = c->eyes.erase(it);
            } else ++it;
        }
    }
    Opened& o = c->eyes[plan.engine_eye];
    o.last_used = now;
    if (o.generation != plan.generation) {
        ReleaseImages(*c, e.device, o);
        if (o.sem) c->f.vkDestroySemaphore(e.device, o.sem, nullptr); // re-import with the new generation
        o.sem = VK_NULL_HANDLE;
        o.sem_handle = nullptr;
        if (!ImportImage(*c, e.device, plan.tex_in, plan.w, plan.h, fmt, o.in, o.in_mem) ||
            !ImportImage(*c, e.device, plan.tex_out, plan.w, plan.h, fmt, o.out, o.out_mem)) {
            ReleaseImages(*c, e.device, o);
            Log("vulkan: importing the engine textures failed");
            return false;
        }
        o.generation = plan.generation;
    }
    if (o.sem_handle != plan.fence) {
        if (o.sem) c->f.vkDestroySemaphore(e.device, o.sem, nullptr);
        o.sem = VK_NULL_HANDLE;
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkImportSemaphoreWin32HandleInfoKHR isi{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
        if (c->f.vkCreateSemaphore(e.device, &sci, nullptr, &o.sem) != VK_SUCCESS) return false;
        isi.semaphore = o.sem;
        isi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
        isi.handle = plan.fence;
        if (c->f.vkImportSemaphoreWin32HandleKHR(e.device, &isi) != VK_SUCCESS) {
            c->f.vkDestroySemaphore(e.device, o.sem, nullptr);
            o.sem = VK_NULL_HANDLE;
            Log("vulkan: importing the engine fence failed");
            return false;
        }
        o.sem_handle = plan.fence;
    }

    const int32_t x = (int32_t)(vp.x + plan.x), y = (int32_t)(vp.y + plan.y);
    const VkImageLayout L = e.layout;
    const uint32_t fam = c->family;

    // ---- app image -> shared "in" ------------------------------------------
    int slot;
    VkCommandBuffer cb = Begin(*c, e.device, slot);
    ImageBarrier(*c, cb, e.image, e.array_layer, L, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    ImageBarrier(*c, cb, o.in, 0, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                 VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy cp{};
    cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, e.array_layer, 1};
    cp.srcOffset = {x, y, 0};
    cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.extent = {plan.w, plan.h, 1};
    if (!plan.skip_in)
        c->f.vkCmdCopyImage(cb, e.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, o.in, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    // hand "in" to the engine (external queue family)
    ImageBarrier(*c, cb, o.in, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                 VK_ACCESS_TRANSFER_WRITE_BIT, 0, fam, VK_QUEUE_FAMILY_EXTERNAL);
    ImageBarrier(*c, cb, e.image, e.array_layer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, L, VK_ACCESS_TRANSFER_READ_BIT,
                 VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    c->f.vkEndCommandBuffer(cb);
    if (!SubmitWith(*c, e.queue, slot, o.sem, plan.wait_value, true)) {
        Log("vulkan: submit (copy in) failed");
        return false;
    }

    const bool engine_ok = c->engine->Submit(in, plan);

    // ---- shared "out" -> app image -----------------------------------------
    // The wait half is submitted even if the engine refused the frame, so the
    // semaphore's signal/wait pairs always stay balanced.
    cb = Begin(*c, e.device, slot);
    if (!engine_ok) {
        c->f.vkEndCommandBuffer(cb);
        SubmitWith(*c, e.queue, slot, o.sem, plan.wait_value, false); // already signalled by us: no stall
        return false;
    }
    ImageBarrier(*c, cb, o.out, 0, o.out_initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT, VK_QUEUE_FAMILY_EXTERNAL, fam);
    ImageBarrier(*c, cb, e.image, e.array_layer, L, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy back{};
    back.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    back.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, e.array_layer, 1};
    back.dstOffset = {x, y, 0};
    back.extent = {plan.w, plan.h, 1};
    if (!plan.skip_out)
        c->f.vkCmdCopyImage(cb, o.out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, e.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &back);
    ImageBarrier(*c, cb, e.image, e.array_layer, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, L, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    ImageBarrier(*c, cb, o.out, 0, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                 VK_ACCESS_TRANSFER_READ_BIT, 0, fam, VK_QUEUE_FAMILY_EXTERNAL);
    c->f.vkEndCommandBuffer(cb);
    o.out_initialized = true;
    if (!SubmitWith(*c, e.queue, slot, o.sem, plan.done_value, false)) {
        Log("vulkan: submit (copy back) failed");
        return false;
    }
    return true;
}

void ForgetVkDevice(VkDevice device) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto it = g_devs.find(device);
    if (it == g_devs.end()) return;
    DevCtx& c = it->second;
    if (!c.failed) {
        for (int i = 0; i < kRing; ++i)
            if (c.fence_pending[i]) c.f.vkWaitForFences(device, 1, &c.fence[i], VK_TRUE, 2000000000ull);
        for (auto& [k, o] : c.eyes) {
            ReleaseImages(c, device, o);
            if (o.sem) c.f.vkDestroySemaphore(device, o.sem, nullptr);
        }
        auto gdpa = (PFN_vkGetDeviceProcAddr)GetProcAddress(VulkanModule(), "vkGetDeviceProcAddr");
        auto destroy_fence = gdpa ? (PFN_vkDestroyFence)gdpa(device, "vkDestroyFence") : nullptr;
        auto destroy_pool = gdpa ? (PFN_vkDestroyCommandPool)gdpa(device, "vkDestroyCommandPool") : nullptr;
        for (int i = 0; i < kRing; ++i)
            if (c.fence[i] && destroy_fence) destroy_fence(device, c.fence[i], nullptr);
        if (c.pool && destroy_pool) destroy_pool(device, c.pool, nullptr);
    }
    g_devs.erase(it);
}

bool MakeVulkanEyeImage(const VkEye& e, uint32_t w, uint32_t h, VkImage* image, VkDeviceMemory* memory) {
    *image = VK_NULL_HANDLE;
    *memory = VK_NULL_HANDLE;
    if (!e.device || !e.queue || !e.format || !w || !h) return false;
    std::lock_guard<std::mutex> l(g_mutex);
    DevCtx* c = GetCtx(e);
    if (!c || e.queue_family != c->family) return false;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = (VkFormat)e.format;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage img = VK_NULL_HANDLE;
    if (c->f.vkCreateImage(e.device, &ici, nullptr, &img) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    c->f.vkGetImageMemoryRequirements(e.device, img, &req);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < c->mem.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (c->mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    if (type == UINT32_MAX || c->f.vkAllocateMemory(e.device, &mai, nullptr, &mem) != VK_SUCCESS ||
        c->f.vkBindImageMemory(e.device, img, mem, 0) != VK_SUCCESS) {
        if (mem) c->f.vkFreeMemory(e.device, mem, nullptr);
        c->f.vkDestroyImage(e.device, img, nullptr);
        return false;
    }
    // into the layout the bridge (and the runtime) expect it in
    int slot;
    VkCommandBuffer cb = Begin(*c, e.device, slot);
    ImageBarrier(*c, cb, img, 0, VK_IMAGE_LAYOUT_UNDEFINED, e.layout, 0, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    c->f.vkEndCommandBuffer(cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &c->cmd[slot];
    const bool ok = c->f.vkQueueSubmit(e.queue, 1, &si, c->fence[slot]) == VK_SUCCESS;
    c->fence_pending[slot] = ok;
    if (!ok) {
        c->f.vkFreeMemory(e.device, mem, nullptr);
        c->f.vkDestroyImage(e.device, img, nullptr);
        return false;
    }
    *image = img;
    *memory = mem;
    return true;
}

void FreeVulkanEyeImage(VkDevice device, VkImage image, VkDeviceMemory memory) {
    std::lock_guard<std::mutex> l(g_mutex);
    auto it = g_devs.find(device);
    if (it == g_devs.end() || it->second.failed) return;
    DevCtx& c = it->second;
    for (int i = 0; i < kRing; ++i) // (the image may still be in use by earlier work)
        if (c.fence_pending[i]) c.f.vkWaitForFences(device, 1, &c.fence[i], VK_TRUE, 2000000000ull);
    if (image) c.f.vkDestroyImage(device, image, nullptr);
    if (memory) c.f.vkFreeMemory(device, memory, nullptr);
}

} // namespace nvr
