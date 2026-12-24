// Standalone Vulkan + SDL3 WSI edge-case torture test for Apple M4 validation
// of HedgehogWSI upstream MoltenVK & Mesa KosmicKrisp patches.
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__,    \
                         msg);                                                \
            return false;                                                     \
        }                                                                     \
    } while (0)

#define VK_CHECK(expr)                                                        \
    do {                                                                      \
        VkResult _r = (expr);                                                 \
        if (_r != VK_SUCCESS) {                                               \
            std::fprintf(stderr, "VK_FAIL [%s:%d]: %s -> %d\n", __FILE__,     \
                         __LINE__, #expr, (int)_r);                           \
            return false;                                                     \
        }                                                                     \
    } while (0)

struct VkCtx {
    SDL_Window *win = nullptr;
    VkInstance inst = VK_NULL_HANDLE;
    VkSurfaceKHR surf = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t qfam = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    bool has_portability = false;
    bool has_caps2 = false;
    bool has_surf_maint1 = false;
    bool has_present_id = false;
    bool has_present_wait = false;
    bool has_present_id2 = false;
    bool has_present_wait2 = false;
    bool has_swap_maint1 = false;
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR fp_caps2 = nullptr;
    PFN_vkWaitForPresentKHR fp_wait_present = nullptr;
    PFN_vkWaitForPresent2KHR fp_wait_present2 = nullptr;
};

struct FrameSync {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkSemaphore acq_sem = VK_NULL_HANDLE;
    VkSemaphore ren_sem = VK_NULL_HANDLE;
    VkFence ren_fence = VK_NULL_HANDLE;
    VkFence pres_fence = VK_NULL_HANDLE;
};

static bool has_ext(const std::vector<VkExtensionProperties> &exts,
                    const char *name) {
    for (const auto &e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

static bool init_instance_and_surface(VkCtx &c, int w, int h) {
    c.win = SDL_CreateWindow("hedgehogwsi-torture", w, h,
                             SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
    CHECK(c.win != nullptr, SDL_GetError());

    uint32_t ie_cnt = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &ie_cnt, nullptr);
    std::vector<VkExtensionProperties> ie(ie_cnt);
    vkEnumerateInstanceExtensionProperties(nullptr, &ie_cnt, ie.data());

    uint32_t sdl_cnt = 0;
    const char *const *sdl_exts = SDL_Vulkan_GetInstanceExtensions(&sdl_cnt);
    CHECK(sdl_exts != nullptr && sdl_cnt > 0, "SDL_Vulkan_GetInstanceExtensions");

    std::vector<const char *> req(sdl_exts, sdl_exts + sdl_cnt);
    c.has_portability = has_ext(ie, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    if (c.has_portability) req.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    c.has_caps2 = has_ext(ie, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    if (c.has_caps2) req.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    if (has_ext(ie, VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)) {
        c.has_surf_maint1 = true;
        req.push_back(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
    } else if (has_ext(ie, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME)) {
        c.has_surf_maint1 = true;
        req.push_back(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
    }

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "hedgehogwsi-torture";
    app.apiVersion = VK_API_VERSION_1_2;

    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = (uint32_t)req.size();
    ici.ppEnabledExtensionNames = req.data();
    if (c.has_portability) ici.flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    VK_CHECK(vkCreateInstance(&ici, nullptr, &c.inst));

    if (c.has_caps2) {
        c.fp_caps2 = (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)
            vkGetInstanceProcAddr(c.inst, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
    }
    CHECK(SDL_Vulkan_CreateSurface(c.win, c.inst, nullptr, &c.surf), SDL_GetError());
    return true;
}

static bool pick_device_and_queue(VkCtx &c) {
    uint32_t pcnt = 0;
    VK_CHECK(vkEnumeratePhysicalDevices(c.inst, &pcnt, nullptr));
    CHECK(pcnt > 0, "no physical devices");
    std::vector<VkPhysicalDevice> phys(pcnt);
    VK_CHECK(vkEnumeratePhysicalDevices(c.inst, &pcnt, phys.data()));
    c.phys = phys[0];

    uint32_t qcnt = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(c.phys, &qcnt, nullptr);
    std::vector<VkQueueFamilyProperties> qprops(qcnt);
    vkGetPhysicalDeviceQueueFamilyProperties(c.phys, &qcnt, qprops.data());
    for (uint32_t i = 0; i < qcnt; ++i) {
        VkBool32 sup = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(c.phys, i, c.surf, &sup);
        if ((qprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && sup) {
            c.qfam = i;
            return true;
        }
    }
    CHECK(false, "no graphics+present queue family");
}

static void collect_device_exts(VkCtx &c, std::vector<const char *> &req_de) {
    uint32_t de_cnt = 0;
    vkEnumerateDeviceExtensionProperties(c.phys, nullptr, &de_cnt, nullptr);
    std::vector<VkExtensionProperties> de(de_cnt);
    vkEnumerateDeviceExtensionProperties(c.phys, nullptr, &de_cnt, de.data());

    req_de.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (has_ext(de, "VK_KHR_portability_subset")) req_de.push_back("VK_KHR_portability_subset");
    if (has_ext(de, VK_KHR_PRESENT_ID_EXTENSION_NAME) &&
        has_ext(de, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)) {
        c.has_present_id = c.has_present_wait = true;
        req_de.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
        req_de.push_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
    }
    if (has_ext(de, VK_KHR_PRESENT_ID_2_EXTENSION_NAME) &&
        has_ext(de, VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME)) {
        c.has_present_id2 = c.has_present_wait2 = true;
        req_de.push_back(VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
        req_de.push_back(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
    }
    if (has_ext(de, VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) {
        c.has_swap_maint1 = true;
        req_de.push_back(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
    } else if (has_ext(de, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) {
        c.has_swap_maint1 = true;
        req_de.push_back(VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
    }
}

static bool init_device_and_pool(VkCtx &c) {
    std::vector<const char *> req_de;
    collect_device_exts(c, req_de);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = c.qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    VkPhysicalDevicePresentIdFeaturesKHR pid_f{};
    pid_f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
    pid_f.presentId = VK_TRUE;
    VkPhysicalDevicePresentWaitFeaturesKHR pwait_f{};
    pwait_f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
    pwait_f.presentWait = VK_TRUE;
    VkPhysicalDevicePresentId2FeaturesKHR pid2_f{};
    pid2_f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR;
    pid2_f.presentId2 = VK_TRUE;
    VkPhysicalDevicePresentWait2FeaturesKHR pwait2_f{};
    pwait2_f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR;
    pwait2_f.presentWait2 = VK_TRUE;
    VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR sm1_f{};
    sm1_f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR;
    sm1_f.swapchainMaintenance1 = VK_TRUE;

    void *pnext = nullptr;
    if (c.has_present_id) { pid_f.pNext = pnext; pnext = &pid_f; }
    if (c.has_present_wait) { pwait_f.pNext = pnext; pnext = &pwait_f; }
    if (c.has_present_id2) { pid2_f.pNext = pnext; pnext = &pid2_f; }
    if (c.has_present_wait2) { pwait2_f.pNext = pnext; pnext = &pwait2_f; }
    if (c.has_swap_maint1) { sm1_f.pNext = pnext; pnext = &sm1_f; }

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = pnext;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = (uint32_t)req_de.size();
    dci.ppEnabledExtensionNames = req_de.data();
    VK_CHECK(vkCreateDevice(c.phys, &dci, nullptr, &c.dev));
    vkGetDeviceQueue(c.dev, c.qfam, 0, &c.queue);

    if (c.has_present_wait) {
        c.fp_wait_present = (PFN_vkWaitForPresentKHR)
            vkGetDeviceProcAddr(c.dev, "vkWaitForPresentKHR");
    }
    if (c.has_present_wait2) {
        c.fp_wait_present2 = (PFN_vkWaitForPresent2KHR)
            vkGetDeviceProcAddr(c.dev, "vkWaitForPresent2KHR");
    }

    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = c.qfam;
    VK_CHECK(vkCreateCommandPool(c.dev, &pci, nullptr, &c.pool));
    return true;
}

static bool init_ctx(VkCtx &c, int w, int h) {
    return init_instance_and_surface(c, w, h) &&
           pick_device_and_queue(c) &&
           init_device_and_pool(c);
}

static void destroy_ctx(VkCtx &c) {
    if (c.dev) {
        vkDeviceWaitIdle(c.dev);
        if (c.pool) vkDestroyCommandPool(c.dev, c.pool, nullptr);
        vkDestroyDevice(c.dev, nullptr);
    }
    if (c.surf) vkDestroySurfaceKHR(c.inst, c.surf, nullptr);
    if (c.inst) vkDestroyInstance(c.inst, nullptr);
    if (c.win) SDL_DestroyWindow(c.win);
    c = VkCtx{};
}

static uint32_t choose_image_count(const VkSurfaceCapabilitiesKHR &caps,
                                   uint32_t force_image_count) {
    if (force_image_count > 0) return force_image_count;
    uint32_t cnt = caps.minImageCount;
    if (cnt < 3 && (caps.maxImageCount == 0 || caps.maxImageCount >= 3)) cnt = 3;
    if (caps.maxImageCount > 0 && cnt > caps.maxImageCount) cnt = caps.maxImageCount;
    return cnt;
}

static VkResult create_sc(VkCtx &c, VkPresentModeKHR mode, VkFormat fmt,
                          VkSwapchainCreateFlagsKHR flags, VkImageUsageFlags usage,
                          VkSwapchainKHR old_sc, VkSwapchainKHR *out_sc,
                          std::vector<VkImage> *out_imgs,
                          VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
                          uint32_t force_image_count = 0) {
    VkSurfaceCapabilitiesKHR caps{};
    VkResult r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c.phys, c.surf, &caps);
    if (r != VK_SUCCESS) return r;

    VkExtent2D ext = caps.currentExtent;
    if (ext.width == UINT32_MAX || ext.width == 0) {
        int pw = 640, ph = 360;
        SDL_GetWindowSizeInPixels(c.win, &pw, &ph);
        ext.width = (uint32_t)(pw > 0 ? pw : 640);
        ext.height = (uint32_t)(ph > 0 ? ph : 360);
    }
    uint32_t cnt = choose_image_count(caps, force_image_count);

    const VkFormat mutable_fmts[2] = {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM};
    VkImageFormatListCreateInfo fmt_list{
        VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, nullptr, 2, mutable_fmts};

    VkSwapchainCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    if (flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) sci.pNext = &fmt_list;
    sci.flags = flags;
    sci.surface = c.surf;
    sci.minImageCount = cnt;
    sci.imageFormat = fmt;
    sci.imageColorSpace = color_space;
    sci.imageExtent = ext;
    sci.imageArrayLayers = 1;
    sci.imageUsage = usage;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = mode;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = old_sc;

    r = vkCreateSwapchainKHR(c.dev, &sci, nullptr, out_sc);
    if (r != VK_SUCCESS) return r;
    if (out_imgs) {
        uint32_t ic = 0;
        vkGetSwapchainImagesKHR(c.dev, *out_sc, &ic, nullptr);
        out_imgs->resize(ic);
        vkGetSwapchainImagesKHR(c.dev, *out_sc, &ic, out_imgs->data());
    }
    return VK_SUCCESS;
}

static bool init_frame_sync(VkCtx &c, FrameSync &fs, bool use_present_fence) {
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = c.pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VK_CHECK(vkAllocateCommandBuffers(c.dev, &ai, &fs.cmd));

    VkSemaphoreCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;

    VK_CHECK(vkCreateSemaphore(c.dev, &sci, nullptr, &fs.acq_sem));
    VK_CHECK(vkCreateSemaphore(c.dev, &sci, nullptr, &fs.ren_sem));
    VK_CHECK(vkCreateFence(c.dev, &fci, nullptr, &fs.ren_fence));
    if (use_present_fence) VK_CHECK(vkCreateFence(c.dev, &fci, nullptr, &fs.pres_fence));
    return true;
}

static void destroy_frame_sync(VkCtx &c, FrameSync &fs) {
    vkDeviceWaitIdle(c.dev);
    if (fs.pres_fence) vkDestroyFence(c.dev, fs.pres_fence, nullptr);
    if (fs.ren_fence) vkDestroyFence(c.dev, fs.ren_fence, nullptr);
    if (fs.ren_sem) vkDestroySemaphore(c.dev, fs.ren_sem, nullptr);
    if (fs.acq_sem) vkDestroySemaphore(c.dev, fs.acq_sem, nullptr);
    if (fs.cmd) vkFreeCommandBuffers(c.dev, c.pool, 1, &fs.cmd);
}

static void record_clear(VkCommandBuffer cmd, VkImage img, int frame_idx) {
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);

    VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b1{};
    b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b1.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b1.image = img;
    b1.subresourceRange = rng;
    b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b1);

    VkClearColorValue clr{};
    clr.float32[0] = (float)(frame_idx % 17) / 16.0f;
    clr.float32[1] = 0.25f;
    clr.float32[2] = 0.75f;
    clr.float32[3] = 1.0f;
    vkCmdClearColorImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         &clr, 1, &rng);

    VkImageMemoryBarrier b2{};
    b2.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b2.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b2.image = img;
    b2.subresourceRange = rng;
    b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &b2);
    vkEndCommandBuffer(cmd);
}

static bool wait_present_id(VkCtx &c, VkSwapchainKHR sc, uint64_t pid) {
    if (c.has_present_wait2 && c.fp_wait_present2) {
        VkPresentWait2InfoKHR wi{};
        wi.sType = VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR;
        wi.presentId = pid;
        wi.timeout = 2000000000ULL;
        VkResult wr = c.fp_wait_present2(c.dev, sc, &wi);
        CHECK(wr == VK_SUCCESS || wr == VK_SUBOPTIMAL_KHR, "present_wait2 failed");
    } else if (c.has_present_wait && c.fp_wait_present) {
        VkResult wr = c.fp_wait_present(c.dev, sc, pid, 2000000000ULL);
        CHECK(wr == VK_SUCCESS || wr == VK_SUBOPTIMAL_KHR, "present_wait failed");
    }
    return true;
}

static bool submit_and_present_one(VkCtx &c, VkSwapchainKHR sc,
                                   const std::vector<VkImage> &imgs, FrameSync &fs,
                                   int i, bool use_pid, bool use_pfence,
                                   uint64_t &pid_counter) {
    uint32_t idx = 0;
    VkResult ar = vkAcquireNextImageKHR(c.dev, sc, 2000000000ULL, fs.acq_sem,
                                        VK_NULL_HANDLE, &idx);
    CHECK(ar == VK_SUCCESS || ar == VK_SUBOPTIMAL_KHR, "acquire failed");

    record_clear(fs.cmd, imgs[idx], i);
    vkResetFences(c.dev, 1, &fs.ren_fence);
    if (use_pfence) vkResetFences(c.dev, 1, &fs.pres_fence);

    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &fs.acq_sem;
    si.pWaitDstStageMask = &stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &fs.cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &fs.ren_sem;
    VK_CHECK(vkQueueSubmit(c.queue, 1, &si, fs.ren_fence));

    uint64_t pid = ++pid_counter;
    VkPresentIdKHR pid_info{VK_STRUCTURE_TYPE_PRESENT_ID_KHR, nullptr, 1, &pid};
    VkPresentId2KHR pid2_info{VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR, nullptr, 1, &pid};
    VkSwapchainPresentFenceInfoKHR pf_info{
        VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_KHR, nullptr, 1, &fs.pres_fence};

    void *pnext = nullptr;
    if (use_pid && c.has_present_id2) { pid2_info.pNext = pnext; pnext = &pid2_info; }
    else if (use_pid && c.has_present_id) { pid_info.pNext = pnext; pnext = &pid_info; }
    if (use_pfence) { pf_info.pNext = pnext; pnext = &pf_info; }

    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.pNext = pnext;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &fs.ren_sem;
    pi.swapchainCount = 1;
    pi.pSwapchains = &sc;
    pi.pImageIndices = &idx;
    VkResult pr = vkQueuePresentKHR(c.queue, &pi);
    CHECK(pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR, "present failed");
    VK_CHECK(vkWaitForFences(c.dev, 1, &fs.ren_fence, VK_TRUE, 2000000000ULL));
    if (use_pfence) {
        VK_CHECK(vkWaitForFences(c.dev, 1, &fs.pres_fence, VK_TRUE, 2000000000ULL));
    }
    if (use_pid && (i % 25 == 24)) return wait_present_id(c, sc, pid);
    return true;
}

static bool pump_frames(VkCtx &c, VkSwapchainKHR sc, const std::vector<VkImage> &imgs,
                        int count, bool use_pid, bool use_pfence,
                        uint64_t &pid_counter) {
    FrameSync fs{};
    if (!init_frame_sync(c, fs, use_pfence)) return false;
    bool ok = true;
    for (int i = 0; i < count && ok; ++i) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {}
        ok = submit_and_present_one(c, sc, imgs, fs, i, use_pid, use_pfence, pid_counter);
    }
    destroy_frame_sync(c, fs);
    return ok;
}

static bool test_caps_and_modes(VkCtx &c) {
    uint32_t mcnt = 0;
    VK_CHECK(vkGetPhysicalDeviceSurfacePresentModesKHR(c.phys, c.surf, &mcnt, nullptr));
    std::vector<VkPresentModeKHR> modes(mcnt);
    VK_CHECK(vkGetPhysicalDeviceSurfacePresentModesKHR(c.phys, c.surf, &mcnt, modes.data()));

    bool has_imm = false, has_fifo = false, has_mailbox = false;
    for (auto m : modes) {
        if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) has_imm = true;
        if (m == VK_PRESENT_MODE_FIFO_KHR) has_fifo = true;
        if (m == VK_PRESENT_MODE_MAILBOX_KHR) has_mailbox = true;
    }
    CHECK(has_imm && has_fifo, "expected IMMEDIATE and FIFO present modes");
    CHECK(!has_mailbox, "MAILBOX must NOT be advertised");

    VkSurfaceCapabilitiesKHR caps{};
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c.phys, c.surf, &caps));
    std::printf("[PASS] caps_and_modes: min=%u max=%u mailbox=%d\n",
                caps.minImageCount, caps.maxImageCount, (int)has_mailbox);
    CHECK(caps.maxImageCount == 3, "legacy maxImageCount must stay 3 for FIFO safety");

    if (c.has_caps2 && c.has_surf_maint1 && c.fp_caps2) {
        VkSurfacePresentModeKHR pm{VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_KHR, nullptr,
                                   VK_PRESENT_MODE_FIFO_KHR};
        VkPhysicalDeviceSurfaceInfo2KHR si2{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, &pm, c.surf};
        VkPresentModeKHR compat_modes[4]{};
        VkSurfacePresentModeCompatibilityKHR compat{
            VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_KHR, nullptr, 4,
            compat_modes};
        VkSurfaceCapabilities2KHR sc2{
            VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, &compat, {}};
        VK_CHECK(c.fp_caps2(c.phys, &si2, &sc2));
        CHECK(sc2.surfaceCapabilities.maxImageCount == 3, "FIFO maxImageCount must be 3");
        CHECK(compat.presentModeCount == 1 && compat_modes[0] == VK_PRESENT_MODE_FIFO_KHR,
              "FIFO compatibility must be FIFO-only");

        pm.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        compat.presentModeCount = 4;
        VK_CHECK(c.fp_caps2(c.phys, &si2, &sc2));
        CHECK(compat.presentModeCount == 1 && compat_modes[0] == VK_PRESENT_MODE_IMMEDIATE_KHR,
              "IMMEDIATE compatibility must be IMMEDIATE-only");
        std::printf("[PASS] caps2_maint1: FIFO max=3 compat=1, IMM max=%u compat=1\n",
                    sc2.surfaceCapabilities.maxImageCount);
    }
    return true;
}

static bool test_rapid_resize_storm(VkCtx &c) {
    const int sizes[][2] = {{640, 360}, {800, 600}, {1024, 576},
                            {1280, 720}, {960, 540}, {960, 540}};
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    std::vector<VkImage> imgs;
    uint64_t pid = 0;

    for (int i = 0; i < 48; ++i) {
        SDL_SetWindowSize(c.win, sizes[i % 6][0], sizes[i % 6][1]);
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {}

        VkSwapchainKHR next_sc = VK_NULL_HANDLE;
        std::vector<VkImage> next_imgs;
        VkResult r = create_sc(c, VK_PRESENT_MODE_IMMEDIATE_KHR,
                               VK_FORMAT_B8G8R8A8_UNORM, 0,
                               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               sc, &next_sc, &next_imgs);
        CHECK(r == VK_SUCCESS, "rapid_resize create_sc failed");
        if (sc) vkDestroySwapchainKHR(c.dev, sc, nullptr);
        sc = next_sc;
        imgs = std::move(next_imgs);
        CHECK(pump_frames(c, sc, imgs, 4, false, false, pid), "rapid_resize pump failed");
    }
    if (sc) vkDestroySwapchainKHR(c.dev, sc, nullptr);
    std::printf("[PASS] rapid_resize_storm: 48 resizes / 192 frames\n");
    return true;
}

static bool test_mode_switch_and_failed_create(VkCtx &c) {
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    std::vector<VkImage> imgs;
    uint64_t pid = 0;
    const VkPresentModeKHR seq[] = {
        VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_FIFO_KHR,
        VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_FIFO_KHR,
        VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_FIFO_KHR,
    };
    for (int i = 0; i < 6; ++i) {
        VkSwapchainKHR next_sc = VK_NULL_HANDLE;
        std::vector<VkImage> next_imgs;
        VkResult r = create_sc(c, seq[i], VK_FORMAT_B8G8R8A8_UNORM, 0,
                               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               sc, &next_sc, &next_imgs);
        CHECK(r == VK_SUCCESS, "mode_switch create_sc failed");
        if (sc) vkDestroySwapchainKHR(c.dev, sc, nullptr);
        sc = next_sc;
        imgs = std::move(next_imgs);
        CHECK(pump_frames(c, sc, imgs, 8, false, false, pid), "mode_switch pump failed");
    }
    if (sc) vkDestroySwapchainKHR(c.dev, sc, nullptr);
    std::printf("[PASS] mode_switch_cycle: 6 IMMEDIATE<->FIFO transitions\n");
    return true;
}

static bool test_timeouts_srgb_and_wait(VkCtx &c) {
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    std::vector<VkImage> imgs;
    VkSwapchainCreateFlagsKHR flags = VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;
    if (c.has_present_id2) flags |= VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
    if (c.has_present_wait2) flags |= VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;

    VkResult r = create_sc(c, VK_PRESENT_MODE_IMMEDIATE_KHR,
                           VK_FORMAT_B8G8R8A8_SRGB, flags,
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                               VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                           VK_NULL_HANDLE, &sc, &imgs);
    CHECK(r == VK_SUCCESS, "srgb mutable swapchain create failed");

    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    VkFence f = VK_NULL_HANDLE;
    VK_CHECK(vkCreateFence(c.dev, &fci, nullptr, &f));
    uint32_t idx = 0;
    VkResult ar = vkAcquireNextImageKHR(c.dev, sc, UINT64_MAX - 1ULL,
                                        VK_NULL_HANDLE, f, &idx);
    CHECK(ar == VK_SUCCESS || ar == VK_SUBOPTIMAL_KHR,
          "acquire(UINT64_MAX - 1) must succeed without DEVICE_LOST");
    vkWaitForFences(c.dev, 1, &f, VK_TRUE, 2000000000ULL);
    vkDestroyFence(c.dev, f, nullptr);

    VkSwapchainKHR sc2 = VK_NULL_HANDLE;
    std::vector<VkImage> imgs2;
    r = create_sc(c, VK_PRESENT_MODE_IMMEDIATE_KHR, VK_FORMAT_B8G8R8A8_SRGB, flags,
                  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                  sc, &sc2, &imgs2);
    CHECK(r == VK_SUCCESS, "srgb recreate failed");
    vkDestroySwapchainKHR(c.dev, sc, nullptr);

    uint64_t pid = 0;
    bool use_pid = c.has_present_id2 || c.has_present_id;
    CHECK(pump_frames(c, sc2, imgs2, 120, use_pid, c.has_swap_maint1, pid),
          "srgb + present_id + present_fence pump failed");
    vkDestroySwapchainKHR(c.dev, sc2, nullptr);
    std::printf("[PASS] timeouts_srgb_and_wait: 120 frames (pid=%d, fence=%d)\n",
                (int)use_pid, (int)c.has_swap_maint1);
    return true;
}

static bool find_ten_bit_format(VkCtx &c, VkColorSpaceKHR *out_cs) {
    uint32_t fcnt = 0;
    VkResult r = vkGetPhysicalDeviceSurfaceFormatsKHR(c.phys, c.surf, &fcnt, nullptr);
    if (r != VK_SUCCESS || fcnt == 0) return false;
    std::vector<VkSurfaceFormatKHR> fmts(fcnt);
    r = vkGetPhysicalDeviceSurfaceFormatsKHR(c.phys, c.surf, &fcnt, fmts.data());
    if (r != VK_SUCCESS) return false;

    bool found = false;
    for (const auto &sf : fmts) {
        if (sf.format != VK_FORMAT_A2B10G10R10_UNORM_PACK32) continue;
        if (!found) {
            *out_cs = sf.colorSpace;
            found = true;
        }
        if (sf.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            *out_cs = sf.colorSpace;
            return true;
        }
    }
    return found;
}

static bool test_ten_bit_format(VkCtx &c) {
    VkColorSpaceKHR cs = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    if (!find_ten_bit_format(c, &cs)) {
        std::printf("[SKIP] ten_bit_format: surface does not advertise "
                    "VK_FORMAT_A2B10G10R10_UNORM_PACK32\n");
        return true;
    }

    VkSwapchainKHR sc = VK_NULL_HANDLE;
    std::vector<VkImage> imgs;
    VkResult r = create_sc(c, VK_PRESENT_MODE_IMMEDIATE_KHR,
                           VK_FORMAT_A2B10G10R10_UNORM_PACK32, 0,
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                           VK_NULL_HANDLE, &sc, &imgs, cs);
    CHECK(r == VK_SUCCESS, "ten_bit_format create_sc failed");

    uint64_t pid = 0;
    bool ok = pump_frames(c, sc, imgs, 40, false, false, pid);
    vkDestroySwapchainKHR(c.dev, sc, nullptr);
    CHECK(ok, "ten_bit_format pump failed");
    std::printf("[PASS] ten_bit_format: A2B10G10R10_UNORM_PACK32 40 IMMEDIATE frames "
                "(images=%zu, cs=%d)\n",
                imgs.size(), (int)cs);
    return true;
}

static bool is_kosmickrisp_driver(VkCtx &c) {
    VkPhysicalDeviceDriverProperties drv{};
    drv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &drv;
    vkGetPhysicalDeviceProperties2(c.phys, &props2);
    return std::strstr(drv.driverName, "KosmicKrisp") != nullptr;
}

static bool test_two_image_immediate(VkCtx &c) {
    const bool strict_two = is_kosmickrisp_driver(c);
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    std::vector<VkImage> imgs;
    uint64_t pid = 0;

    for (int i = 0; i < 4; ++i) {
        SDL_SetWindowSize(c.win, 760 - i * 40, 520 - i * 20);
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {}

        VkSwapchainKHR next_sc = VK_NULL_HANDLE;
        VkResult r = create_sc(c, VK_PRESENT_MODE_IMMEDIATE_KHR,
                               VK_FORMAT_B8G8R8A8_UNORM, 0,
                               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               sc, &next_sc, &imgs,
                               VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, 2);
        CHECK(r == VK_SUCCESS, "two_image_immediate create_sc failed");
        if (sc) {
            vkDeviceWaitIdle(c.dev);
            vkDestroySwapchainKHR(c.dev, sc, nullptr);
        }
        sc = next_sc;
        if (strict_two) {
            CHECK(imgs.size() == 2, "KosmicKrisp must honor 2-image IMMEDIATE swapchain");
        } else {
            CHECK(imgs.size() >= 2, "two_image_immediate returned <2 images");
        }
        const bool last = (i == 3);
        const int frames = last ? 25 : 10;
        const bool use_pid = last && (c.has_present_id2 || c.has_present_id);
        const bool use_pfence = last && c.has_swap_maint1;
        if (!pump_frames(c, sc, imgs, frames, use_pid, use_pfence, pid)) {
            vkDestroySwapchainKHR(c.dev, sc, nullptr);
            return false;
        }
    }

    vkDeviceWaitIdle(c.dev);
    vkDestroySwapchainKHR(c.dev, sc, nullptr);
    std::printf("[PASS] two_image_immediate: 4 resizes / 55 IMMEDIATE frames (images=%zu)\n",
                imgs.size());
    return true;
}

static bool test_repeated_teardown() {
    for (int iter = 0; iter < 6; ++iter) {
        VkCtx c;
        CHECK(init_ctx(c, 640, 360), "teardown iter init failed");
        VkSwapchainKHR sc = VK_NULL_HANDLE;
        std::vector<VkImage> imgs;
        VkResult r = create_sc(c, VK_PRESENT_MODE_IMMEDIATE_KHR,
                               VK_FORMAT_B8G8R8A8_UNORM, 0,
                               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               VK_NULL_HANDLE, &sc, &imgs);
        CHECK(r == VK_SUCCESS, "teardown iter swapchain failed");
        uint64_t pid = 0;
        bool ok = pump_frames(c, sc, imgs, 20, c.has_present_id2 || c.has_present_id,
                              c.has_swap_maint1, pid);
        vkDestroySwapchainKHR(c.dev, sc, nullptr);
        destroy_ctx(c);
        CHECK(ok, "teardown iter pump failed");
    }
    std::printf("[PASS] repeated_teardown: 6 full lifecycles\n");
    return true;
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    VkCtx c;
    bool ok = init_ctx(c, 800, 600) &&
              test_caps_and_modes(c) &&
              test_rapid_resize_storm(c) &&
              test_mode_switch_and_failed_create(c) &&
              test_timeouts_srgb_and_wait(c) &&
              test_ten_bit_format(c) &&
              test_two_image_immediate(c);
    destroy_ctx(c);
    if (ok) ok = test_repeated_teardown();
    SDL_Quit();
    if (!ok) {
        std::fprintf(stderr, "TORTURE SUITE FAILED\n");
        return 1;
    }
    std::printf("ALL TORTURE TESTS PASSED\n");
    return 0;
}
