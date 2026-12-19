// SPDX-License-Identifier: MIT
// Standalone Win32 + VK_KHR_win32_surface Vulkan WSI benchmark for CrossOver
// A/B testing and native Windows Vulkan validation.
// Dynamically loads vulkan-1.dll via LoadLibraryA + vkGetInstanceProcAddr
// (VK_NO_PROTOTYPES; no SDL3, no vulkan-1.lib needed).
//
// Build (MSVC x64):
//   cl /O2 /EHsc /W4 /std:c++17 /I .cache/vulkan-headers/include ^
//      tools/win_vk_bench.cpp user32.lib gdi32.lib

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#    define _CRT_SECURE_NO_WARNINGS
#endif

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR

#include <windows.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifndef VK_API_VERSION_1_2
#    define VK_API_VERSION_1_2 VK_MAKE_VERSION(1, 2, 0)
#endif
#ifndef VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME
#    define VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME "VK_KHR_portability_enumeration"
#endif
#ifndef VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR
#    define VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR 0x00000001u
#endif

namespace {

constexpr uint32_t kFramesInFlight = 2;

struct Options {
    std::string mode = "immediate";
    int width = 1280;
    int height = 720;
    double seconds = 5.0;
    double warmup = 1.0;
    std::string format = "bgra8";
    int mixed_modes = 0;
    std::string json_path;
    bool show_help = false;
};

struct VkFns {
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties enum_inst_exts = nullptr;
    PFN_vkCreateInstance create_instance = nullptr;
    PFN_vkDestroyInstance destroy_instance = nullptr;
    PFN_vkCreateWin32SurfaceKHR create_win32_surface = nullptr;
    PFN_vkDestroySurfaceKHR destroy_surface = nullptr;
    PFN_vkEnumeratePhysicalDevices enum_phys = nullptr;
    PFN_vkGetPhysicalDeviceProperties get_phys_props = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_qfam_props = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties enum_dev_exts = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR get_surf_support = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR get_surf_caps = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR get_surf_caps2 = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR get_surf_formats = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR get_surf_modes = nullptr;
    PFN_vkCreateDevice create_device = nullptr;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;

    PFN_vkDestroyDevice destroy_device = nullptr;
    PFN_vkDeviceWaitIdle device_wait_idle = nullptr;
    PFN_vkGetDeviceQueue get_device_queue = nullptr;
    PFN_vkCreateSwapchainKHR create_swapchain = nullptr;
    PFN_vkDestroySwapchainKHR destroy_swapchain = nullptr;
    PFN_vkGetSwapchainImagesKHR get_swapchain_images = nullptr;
    PFN_vkAcquireNextImageKHR acquire_next_image = nullptr;
    PFN_vkQueuePresentKHR queue_present = nullptr;
    PFN_vkCreateCommandPool create_cmd_pool = nullptr;
    PFN_vkDestroyCommandPool destroy_cmd_pool = nullptr;
    PFN_vkAllocateCommandBuffers alloc_cmd_bufs = nullptr;
    PFN_vkResetCommandBuffer reset_cmd_buf = nullptr;
    PFN_vkBeginCommandBuffer begin_cmd_buf = nullptr;
    PFN_vkEndCommandBuffer end_cmd_buf = nullptr;
    PFN_vkCmdPipelineBarrier cmd_pipeline_barrier = nullptr;
    PFN_vkCmdClearColorImage cmd_clear_color = nullptr;
    PFN_vkCreateSemaphore create_semaphore = nullptr;
    PFN_vkDestroySemaphore destroy_semaphore = nullptr;
    PFN_vkCreateFence create_fence = nullptr;
    PFN_vkDestroyFence destroy_fence = nullptr;
    PFN_vkWaitForFences wait_for_fences = nullptr;
    PFN_vkResetFences reset_fences = nullptr;
    PFN_vkQueueSubmit queue_submit = nullptr;
};

struct FrameSlot {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkSemaphore acq_sem = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
};

struct VkCtx {
    HMODULE vk_lib = nullptr;
    HWND hwnd = nullptr;
    HINSTANCE hinst = nullptr;
    VkFns fn{};
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t qfam = 0;
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::vector<VkImage> images;
    std::vector<VkSemaphore> present_sems;
    FrameSlot slots[kFramesInFlight]{};

    bool has_surf_maint1 = false;
    bool has_swap_maint1 = false;
    bool mixed_modes_active = false;
    uint32_t compatible_mode_count = 1;
    std::string device_name;
    uint32_t driver_version = 0;
};

struct FrameSample {
    double acquire_ms = 0.0;
    double submit_ms = 0.0;
    double present_ms = 0.0;
    int64_t end_qpc = 0;
};

struct MetricStats {
    double mean_ms = 0.0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
};

struct Summary {
    uint64_t frames = 0;
    double duration_s = 0.0;
    double fps = 0.0;
    double low1_fps = 0.0;
    MetricStats frame;
    MetricStats acquire;
    MetricStats submit;
    MetricStats present;
};

void print_usage() {
    std::fprintf(
        stderr,
        "Usage: win_vk_bench [options]\n"
        "  --mode immediate|fifo            Vulkan present mode (default: immediate)\n"
        "  --width N                        Client width in pixels (default: 1280)\n"
        "  --height N                       Client height in pixels (default: 720)\n"
        "  --seconds F                      Measurement duration in seconds (default: 5.0)\n"
        "  --warmup F                       Warmup duration in seconds (default: 1.0)\n"
        "  --format bgra8|bgra8_srgb|rgb10a2 Swapchain VkFormat (default: bgra8)\n"
        "  --mixed-modes 0|1                Optional VkSwapchainPresentModesCreateInfoEXT (default: 0)\n"
        "  --json <path>                    Write JSON summary to file in addition to stdout\n");
}

bool parse_int(const char *text, int *out) {
    if (text == nullptr || text[0] == '\0') return false;
    char *end = nullptr;
    const long v = std::strtol(text, &end, 10);
    if (end == text || end == nullptr || *end != '\0') return false;
    *out = static_cast<int>(v);
    return true;
}

bool parse_double(const char *text, double *out) {
    if (text == nullptr || text[0] == '\0') return false;
    char *end = nullptr;
    const double v = std::strtod(text, &end);
    if (end == text || end == nullptr || *end != '\0' || !std::isfinite(v)) return false;
    *out = v;
    return true;
}

bool parse_mode(const std::string &name, VkPresentModeKHR *out) {
    if (name == "immediate") {
        *out = VK_PRESENT_MODE_IMMEDIATE_KHR;
        return true;
    }
    if (name == "fifo") {
        *out = VK_PRESENT_MODE_FIFO_KHR;
        return true;
    }
    return false;
}

bool parse_format(const std::string &name, VkFormat *out) {
    if (name == "bgra8") {
        *out = VK_FORMAT_B8G8R8A8_UNORM;
        return true;
    }
    if (name == "bgra8_srgb") {
        *out = VK_FORMAT_B8G8R8A8_SRGB;
        return true;
    }
    if (name == "rgb10a2") {
        *out = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        return true;
    }
    return false;
}

bool apply_option(Options *opt, const char *key, const char *val) {
    if (std::strcmp(key, "--mode") == 0) { opt->mode = val; return true; }
    if (std::strcmp(key, "--format") == 0) { opt->format = val; return true; }
    if (std::strcmp(key, "--json") == 0) { opt->json_path = val; return true; }
    if (std::strcmp(key, "--width") == 0) return parse_int(val, &opt->width);
    if (std::strcmp(key, "--height") == 0) return parse_int(val, &opt->height);
    if (std::strcmp(key, "--mixed-modes") == 0) return parse_int(val, &opt->mixed_modes);
    if (std::strcmp(key, "--seconds") == 0) return parse_double(val, &opt->seconds);
    if (std::strcmp(key, "--warmup") == 0) return parse_double(val, &opt->warmup);
    return false;
}

bool valid_size_and_time(const Options &opt) {
    if (opt.width < 1 || opt.width > 16384) return false;
    if (opt.height < 1 || opt.height > 16384) return false;
    if (!(opt.seconds > 0.0) || opt.seconds > 3600.0) return false;
    if (opt.warmup < 0.0 || opt.warmup > 3600.0) return false;
    return true;
}

bool validate_options(const Options &opt) {
    VkPresentModeKHR mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    if (!valid_size_and_time(opt)) return false;
    if (opt.mixed_modes != 0 && opt.mixed_modes != 1) return false;
    return parse_mode(opt.mode, &mode) && parse_format(opt.format, &fmt);
}

bool parse_args(int argc, char **argv, Options *opt) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            opt->show_help = true;
            return true;
        }
        if (i + 1 >= argc) {
            std::fprintf(stderr, "Missing value for %s\n", argv[i]);
            return false;
        }
        if (!apply_option(opt, argv[i], argv[i + 1])) {
            std::fprintf(stderr, "Invalid option or value: %s %s\n", argv[i], argv[i + 1]);
            return false;
        }
        ++i;
    }
    if (!validate_options(*opt)) {
        std::fprintf(stderr, "Invalid option range, mode, or format.\n");
        return false;
    }
    return true;
}

template <typename Fn>
void load_inst_fn(VkInstance inst, PFN_vkGetInstanceProcAddr gipa,
                  const char *name, Fn *out, bool *ok) {
    *out = reinterpret_cast<Fn>(gipa(inst, name));
    if (*out == nullptr) {
        std::fprintf(stderr, "Missing Vulkan instance symbol: %s\n", name);
        *ok = false;
    }
}

template <typename Fn>
void load_dev_fn(VkDevice dev, PFN_vkGetDeviceProcAddr gdpa,
                 const char *name, Fn *out, bool *ok) {
    *out = reinterpret_cast<Fn>(gdpa(dev, name));
    if (*out == nullptr) {
        std::fprintf(stderr, "Missing Vulkan device symbol: %s\n", name);
        *ok = false;
    }
}

bool load_vulkan_loader(VkCtx *ctx) {
    ctx->vk_lib = LoadLibraryA("vulkan-1.dll");
    if (ctx->vk_lib == nullptr) {
        std::fprintf(stderr, "LoadLibraryA(vulkan-1.dll) failed: %lu\n", GetLastError());
        return false;
    }
    ctx->fn.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(ctx->vk_lib, "vkGetInstanceProcAddr"));
    if (ctx->fn.gipa == nullptr) {
        std::fprintf(stderr, "GetProcAddress(vkGetInstanceProcAddr) failed.\n");
        return false;
    }
    bool ok = true;
    load_inst_fn(VK_NULL_HANDLE, ctx->fn.gipa, "vkEnumerateInstanceExtensionProperties",
                 &ctx->fn.enum_inst_exts, &ok);
    load_inst_fn(VK_NULL_HANDLE, ctx->fn.gipa, "vkCreateInstance",
                 &ctx->fn.create_instance, &ok);
    return ok;
}

bool load_instance_fns(VkCtx *ctx) {
    bool ok = true;
    VkInstance inst = ctx->instance;
    PFN_vkGetInstanceProcAddr g = ctx->fn.gipa;
    load_inst_fn(inst, g, "vkDestroyInstance", &ctx->fn.destroy_instance, &ok);
    load_inst_fn(inst, g, "vkCreateWin32SurfaceKHR", &ctx->fn.create_win32_surface, &ok);
    load_inst_fn(inst, g, "vkDestroySurfaceKHR", &ctx->fn.destroy_surface, &ok);
    load_inst_fn(inst, g, "vkEnumeratePhysicalDevices", &ctx->fn.enum_phys, &ok);
    load_inst_fn(inst, g, "vkGetPhysicalDeviceProperties", &ctx->fn.get_phys_props, &ok);
    load_inst_fn(inst, g, "vkGetPhysicalDeviceQueueFamilyProperties", &ctx->fn.get_qfam_props, &ok);
    load_inst_fn(inst, g, "vkEnumerateDeviceExtensionProperties", &ctx->fn.enum_dev_exts, &ok);
    load_inst_fn(inst, g, "vkGetPhysicalDeviceSurfaceSupportKHR", &ctx->fn.get_surf_support, &ok);
    load_inst_fn(inst, g, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR", &ctx->fn.get_surf_caps, &ok);
    load_inst_fn(inst, g, "vkGetPhysicalDeviceSurfaceFormatsKHR", &ctx->fn.get_surf_formats, &ok);
    load_inst_fn(inst, g, "vkGetPhysicalDeviceSurfacePresentModesKHR", &ctx->fn.get_surf_modes, &ok);
    load_inst_fn(inst, g, "vkCreateDevice", &ctx->fn.create_device, &ok);
    load_inst_fn(inst, g, "vkGetDeviceProcAddr", &ctx->fn.gdpa, &ok);
    ctx->fn.get_surf_caps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR>(
        g(inst, "vkGetPhysicalDeviceSurfaceCapabilities2KHR"));
    return ok;
}

bool load_device_fns(VkCtx *ctx) {
    bool ok = true;
    VkDevice dev = ctx->device;
    PFN_vkGetDeviceProcAddr g = ctx->fn.gdpa;
    load_dev_fn(dev, g, "vkDestroyDevice", &ctx->fn.destroy_device, &ok);
    load_dev_fn(dev, g, "vkDeviceWaitIdle", &ctx->fn.device_wait_idle, &ok);
    load_dev_fn(dev, g, "vkGetDeviceQueue", &ctx->fn.get_device_queue, &ok);
    load_dev_fn(dev, g, "vkCreateSwapchainKHR", &ctx->fn.create_swapchain, &ok);
    load_dev_fn(dev, g, "vkDestroySwapchainKHR", &ctx->fn.destroy_swapchain, &ok);
    load_dev_fn(dev, g, "vkGetSwapchainImagesKHR", &ctx->fn.get_swapchain_images, &ok);
    load_dev_fn(dev, g, "vkAcquireNextImageKHR", &ctx->fn.acquire_next_image, &ok);
    load_dev_fn(dev, g, "vkQueuePresentKHR", &ctx->fn.queue_present, &ok);
    load_dev_fn(dev, g, "vkCreateCommandPool", &ctx->fn.create_cmd_pool, &ok);
    load_dev_fn(dev, g, "vkDestroyCommandPool", &ctx->fn.destroy_cmd_pool, &ok);
    load_dev_fn(dev, g, "vkAllocateCommandBuffers", &ctx->fn.alloc_cmd_bufs, &ok);
    load_dev_fn(dev, g, "vkResetCommandBuffer", &ctx->fn.reset_cmd_buf, &ok);
    load_dev_fn(dev, g, "vkBeginCommandBuffer", &ctx->fn.begin_cmd_buf, &ok);
    load_dev_fn(dev, g, "vkEndCommandBuffer", &ctx->fn.end_cmd_buf, &ok);
    load_dev_fn(dev, g, "vkCmdPipelineBarrier", &ctx->fn.cmd_pipeline_barrier, &ok);
    load_dev_fn(dev, g, "vkCmdClearColorImage", &ctx->fn.cmd_clear_color, &ok);
    load_dev_fn(dev, g, "vkCreateSemaphore", &ctx->fn.create_semaphore, &ok);
    load_dev_fn(dev, g, "vkDestroySemaphore", &ctx->fn.destroy_semaphore, &ok);
    load_dev_fn(dev, g, "vkCreateFence", &ctx->fn.create_fence, &ok);
    load_dev_fn(dev, g, "vkDestroyFence", &ctx->fn.destroy_fence, &ok);
    load_dev_fn(dev, g, "vkWaitForFences", &ctx->fn.wait_for_fences, &ok);
    load_dev_fn(dev, g, "vkResetFences", &ctx->fn.reset_fences, &ok);
    load_dev_fn(dev, g, "vkQueueSubmit", &ctx->fn.queue_submit, &ok);
    return ok;
}

bool has_ext(const std::vector<VkExtensionProperties> &exts, const char *name) {
    for (const auto &e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

LRESULT CALLBACK bench_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_CLOSE || msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

bool create_bench_window(VkCtx *ctx, int width, int height) {
    ctx->hinst = GetModuleHandleA(nullptr);
    WNDCLASSA wc{};
    wc.lpfnWndProc = bench_wnd_proc;
    wc.hInstance = ctx->hinst;
    wc.lpszClassName = "HedgehogWSIVkBenchWnd";
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    RegisterClassA(&wc);

    RECT rc{0, 0, width, height};
    const DWORD style = WS_OVERLAPPEDWINDOW;
    AdjustWindowRect(&rc, style, FALSE);

    ctx->hwnd = CreateWindowExA(
        0, wc.lpszClassName, "HedgehogWSI Vulkan Bench", style,
        CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, ctx->hinst, nullptr);
    if (ctx->hwnd == nullptr) {
        std::fprintf(stderr, "CreateWindowExA failed: %lu\n", GetLastError());
        return false;
    }
    ShowWindow(ctx->hwnd, SW_SHOW);
    UpdateWindow(ctx->hwnd);
    return true;
}

bool pump_messages() {
    MSG msg{};
    while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) return false;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return true;
}

bool init_instance_and_surface(VkCtx *ctx) {
    uint32_t ext_cnt = 0;
    ctx->fn.enum_inst_exts(nullptr, &ext_cnt, nullptr);
    std::vector<VkExtensionProperties> avail(ext_cnt);
    if (ext_cnt > 0) ctx->fn.enum_inst_exts(nullptr, &ext_cnt, avail.data());

    std::vector<const char *> req = {
        VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    const bool has_portability = has_ext(avail, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    if (has_portability) req.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
#ifdef VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME
    if (has_ext(avail, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&
        has_ext(avail, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME)) {
        req.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
        req.push_back(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
        ctx->has_surf_maint1 = true;
    }
#endif

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "win_vk_bench";
    app.apiVersion = VK_API_VERSION_1_2;

    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = static_cast<uint32_t>(req.size());
    ici.ppEnabledExtensionNames = req.data();
    if (has_portability) ici.flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;

    VkResult r = ctx->fn.create_instance(&ici, nullptr, &ctx->instance);
    if (r != VK_SUCCESS || !load_instance_fns(ctx)) {
        std::fprintf(stderr, "vkCreateInstance failed: %d\n", static_cast<int>(r));
        return false;
    }

    VkWin32SurfaceCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    sci.hinstance = ctx->hinst;
    sci.hwnd = ctx->hwnd;
    r = ctx->fn.create_win32_surface(ctx->instance, &sci, nullptr, &ctx->surface);
    if (r != VK_SUCCESS) {
        std::fprintf(stderr, "vkCreateWin32SurfaceKHR failed: %d\n", static_cast<int>(r));
        return false;
    }
    return true;
}

bool pick_device_and_queue(VkCtx *ctx) {
    uint32_t pcnt = 0;
    if (ctx->fn.enum_phys(ctx->instance, &pcnt, nullptr) != VK_SUCCESS || pcnt == 0) {
        std::fprintf(stderr, "No Vulkan physical devices found.\n");
        return false;
    }
    std::vector<VkPhysicalDevice> phys(pcnt);
    ctx->fn.enum_phys(ctx->instance, &pcnt, phys.data());
    ctx->phys = phys[0];

    VkPhysicalDeviceProperties props{};
    ctx->fn.get_phys_props(ctx->phys, &props);
    ctx->device_name = props.deviceName;
    ctx->driver_version = props.driverVersion;

    uint32_t qcnt = 0;
    ctx->fn.get_qfam_props(ctx->phys, &qcnt, nullptr);
    std::vector<VkQueueFamilyProperties> qprops(qcnt);
    ctx->fn.get_qfam_props(ctx->phys, &qcnt, qprops.data());
    for (uint32_t i = 0; i < qcnt; ++i) {
        VkBool32 sup = VK_FALSE;
        ctx->fn.get_surf_support(ctx->phys, i, ctx->surface, &sup);
        if ((qprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 && sup == VK_TRUE) {
            ctx->qfam = i;
            return true;
        }
    }
    std::fprintf(stderr, "No graphics+present Vulkan queue family found.\n");
    return false;
}

bool init_device_and_pool(VkCtx *ctx) {
    uint32_t de_cnt = 0;
    ctx->fn.enum_dev_exts(ctx->phys, nullptr, &de_cnt, nullptr);
    std::vector<VkExtensionProperties> avail(de_cnt);
    if (de_cnt > 0) ctx->fn.enum_dev_exts(ctx->phys, nullptr, &de_cnt, avail.data());

    std::vector<const char *> req = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    if (has_ext(avail, "VK_KHR_portability_subset")) req.push_back("VK_KHR_portability_subset");
    void *pnext = nullptr;
#ifdef VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT sm1_feat{};
    sm1_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT;
    sm1_feat.swapchainMaintenance1 = VK_TRUE;
    if (ctx->has_surf_maint1 && has_ext(avail, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) {
        req.push_back(VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
        pnext = &sm1_feat;
        ctx->has_swap_maint1 = true;
    }
#endif

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = ctx->qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = pnext;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(req.size());
    dci.ppEnabledExtensionNames = req.data();

    const VkResult r = ctx->fn.create_device(ctx->phys, &dci, nullptr, &ctx->device);
    if (r != VK_SUCCESS || !load_device_fns(ctx)) {
        std::fprintf(stderr, "vkCreateDevice failed: %d\n", static_cast<int>(r));
        return false;
    }
    ctx->fn.get_device_queue(ctx->device, ctx->qfam, 0, &ctx->queue);

    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = ctx->qfam;
    if (ctx->fn.create_cmd_pool(ctx->device, &pci, nullptr, &ctx->cmd_pool) != VK_SUCCESS) {
        std::fprintf(stderr, "vkCreateCommandPool failed.\n");
        return false;
    }
    return true;
}

bool pick_surface_format(const VkCtx &ctx, VkFormat desired, VkSurfaceFormatKHR *out) {
    uint32_t fcnt = 0;
    if (ctx.fn.get_surf_formats(ctx.phys, ctx.surface, &fcnt, nullptr) != VK_SUCCESS || fcnt == 0) {
        return false;
    }
    std::vector<VkSurfaceFormatKHR> fmts(fcnt);
    ctx.fn.get_surf_formats(ctx.phys, ctx.surface, &fcnt, fmts.data());
    bool found = false;
    for (const auto &sf : fmts) {
        if (sf.format != desired) continue;
        if (!found) {
            *out = sf;
            found = true;
        }
        if (sf.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            *out = sf;
            return true;
        }
    }
    return found;
}

bool surface_supports_mode(const VkCtx &ctx, VkPresentModeKHR desired) {
    uint32_t mcnt = 0;
    if (ctx.fn.get_surf_modes(ctx.phys, ctx.surface, &mcnt, nullptr) != VK_SUCCESS || mcnt == 0) {
        return false;
    }
    std::vector<VkPresentModeKHR> modes(mcnt);
    ctx.fn.get_surf_modes(ctx.phys, ctx.surface, &mcnt, modes.data());
    for (VkPresentModeKHR m : modes) {
        if (m == desired) return true;
    }
    return false;
}

void query_compatible_modes(VkCtx *ctx, VkPresentModeKHR mode,
                            std::vector<VkPresentModeKHR> *out_modes) {
    out_modes->clear();
    out_modes->push_back(mode);
#ifdef VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME
    if (!ctx->has_swap_maint1 || ctx->fn.get_surf_caps2 == nullptr) return;
    VkSurfacePresentModeEXT pm{};
    pm.sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_EXT;
    pm.presentMode = mode;
    VkPhysicalDeviceSurfaceInfo2KHR si2{};
    si2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR;
    si2.pNext = &pm;
    si2.surface = ctx->surface;

    VkPresentModeKHR buf[8]{};
    VkSurfacePresentModeCompatibilityEXT compat{};
    compat.sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_EXT;
    compat.presentModeCount = 8;
    compat.pPresentModes = buf;

    VkSurfaceCapabilities2KHR sc2{};
    sc2.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR;
    sc2.pNext = &compat;
    if (ctx->fn.get_surf_caps2(ctx->phys, &si2, &sc2) != VK_SUCCESS) return;

    const uint32_t cnt = std::min<uint32_t>(compat.presentModeCount, 8u);
    for (uint32_t i = 0; i < cnt; ++i) {
        const VkPresentModeKHR m = buf[i];
        if ((m == VK_PRESENT_MODE_IMMEDIATE_KHR || m == VK_PRESENT_MODE_FIFO_KHR) && m != mode) {
            out_modes->push_back(m);
        }
    }
#else
    (void)ctx;
#endif
}

bool init_swapchain(VkCtx *ctx, const Options &opt) {
    VkFormat desired_fmt = VK_FORMAT_B8G8R8A8_UNORM;
    VkPresentModeKHR desired_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    parse_format(opt.format, &desired_fmt);
    parse_mode(opt.mode, &desired_mode);

    VkSurfaceFormatKHR sf{};
    if (!pick_surface_format(*ctx, desired_fmt, &sf)) {
        std::fprintf(stderr, "Surface does not support requested format: %s\n", opt.format.c_str());
        return false;
    }
    if (!surface_supports_mode(*ctx, desired_mode)) {
        std::fprintf(stderr, "Surface does not support requested mode: %s\n", opt.mode.c_str());
        return false;
    }

    VkSurfaceCapabilitiesKHR caps{};
    if (ctx->fn.get_surf_caps(ctx->phys, ctx->surface, &caps) != VK_SUCCESS) return false;
    VkExtent2D ext = caps.currentExtent;
    if (ext.width == UINT32_MAX || ext.width == 0) {
        ext.width = static_cast<uint32_t>(opt.width);
        ext.height = static_cast<uint32_t>(opt.height);
    }
    uint32_t img_cnt = std::max<uint32_t>(caps.minImageCount, 3u);
    if (caps.maxImageCount > 0 && img_cnt > caps.maxImageCount) img_cnt = caps.maxImageCount;

    void *pnext = nullptr;
#ifdef VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME
    std::vector<VkPresentModeKHR> compat_modes;
    VkSwapchainPresentModesCreateInfoEXT pm_ci{};
    if (opt.mixed_modes != 0 && ctx->has_swap_maint1) {
        query_compatible_modes(ctx, desired_mode, &compat_modes);
        pm_ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT;
        pm_ci.presentModeCount = static_cast<uint32_t>(compat_modes.size());
        pm_ci.pPresentModes = compat_modes.data();
        pnext = &pm_ci;
        ctx->compatible_mode_count = static_cast<uint32_t>(compat_modes.size());
        ctx->mixed_modes_active = compat_modes.size() > 1;
    }
#endif

    VkSwapchainCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.pNext = pnext;
    sci.surface = ctx->surface;
    sci.minImageCount = img_cnt;
    sci.imageFormat = sf.format;
    sci.imageColorSpace = sf.colorSpace;
    sci.imageExtent = ext;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = desired_mode;
    sci.clipped = VK_TRUE;

    const VkResult r = ctx->fn.create_swapchain(ctx->device, &sci, nullptr, &ctx->swapchain);
    if (r != VK_SUCCESS) {
        std::fprintf(stderr, "vkCreateSwapchainKHR failed: %d\n", static_cast<int>(r));
        return false;
    }
    uint32_t actual = 0;
    ctx->fn.get_swapchain_images(ctx->device, ctx->swapchain, &actual, nullptr);
    ctx->images.resize(actual);
    ctx->fn.get_swapchain_images(ctx->device, ctx->swapchain, &actual, ctx->images.data());
    return !ctx->images.empty();
}

bool init_sync_objects(VkCtx *ctx) {
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = ctx->cmd_pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;

    VkSemaphoreCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;

    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
        if (ctx->fn.alloc_cmd_bufs(ctx->device, &ai, &ctx->slots[i].cmd) != VK_SUCCESS ||
            ctx->fn.create_semaphore(ctx->device, &sci, nullptr, &ctx->slots[i].acq_sem) != VK_SUCCESS ||
            ctx->fn.create_fence(ctx->device, &fci, nullptr, &ctx->slots[i].fence) != VK_SUCCESS) {
            return false;
        }
    }
    ctx->present_sems.resize(ctx->images.size(), VK_NULL_HANDLE);
    for (size_t i = 0; i < ctx->images.size(); ++i) {
        if (ctx->fn.create_semaphore(ctx->device, &sci, nullptr, &ctx->present_sems[i]) != VK_SUCCESS) {
            return false;
        }
    }
    return true;
}

void destroy_ctx(VkCtx *ctx) {
    if (ctx->device != VK_NULL_HANDLE) {
        ctx->fn.device_wait_idle(ctx->device);
        for (VkSemaphore s : ctx->present_sems) {
            if (s != VK_NULL_HANDLE) ctx->fn.destroy_semaphore(ctx->device, s, nullptr);
        }
        for (uint32_t i = 0; i < kFramesInFlight; ++i) {
            if (ctx->slots[i].fence != VK_NULL_HANDLE) {
                ctx->fn.destroy_fence(ctx->device, ctx->slots[i].fence, nullptr);
            }
            if (ctx->slots[i].acq_sem != VK_NULL_HANDLE) {
                ctx->fn.destroy_semaphore(ctx->device, ctx->slots[i].acq_sem, nullptr);
            }
        }
        if (ctx->swapchain != VK_NULL_HANDLE) ctx->fn.destroy_swapchain(ctx->device, ctx->swapchain, nullptr);
        if (ctx->cmd_pool != VK_NULL_HANDLE) ctx->fn.destroy_cmd_pool(ctx->device, ctx->cmd_pool, nullptr);
        ctx->fn.destroy_device(ctx->device, nullptr);
    }
    if (ctx->surface != VK_NULL_HANDLE) ctx->fn.destroy_surface(ctx->instance, ctx->surface, nullptr);
    if (ctx->instance != VK_NULL_HANDLE) ctx->fn.destroy_instance(ctx->instance, nullptr);
    if (ctx->hwnd != nullptr) DestroyWindow(ctx->hwnd);
    if (ctx->vk_lib != nullptr) FreeLibrary(ctx->vk_lib);
}

int64_t qpc_now() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

double qpc_freq() {
    LARGE_INTEGER li{};
    QueryPerformanceFrequency(&li);
    return static_cast<double>(li.QuadPart);
}

void record_clear(const VkCtx &ctx, VkCommandBuffer cmd, VkImage img, uint64_t frame_idx) {
    ctx.fn.reset_cmd_buf(cmd, 0);
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    ctx.fn.begin_cmd_buf(cmd, &bi);

    VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b1{};
    b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b1.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.image = img;
    b1.subresourceRange = rng;
    b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ctx.fn.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                0, nullptr, 1, &b1);

    const float phase = static_cast<float>(frame_idx % 3600) * 0.05f;
    VkClearColorValue clr{};
    clr.float32[0] = 0.5f + 0.5f * std::sin(phase);
    clr.float32[1] = 0.5f + 0.5f * std::cos(phase * 0.7f);
    clr.float32[2] = 0.5f + 0.5f * std::sin(phase * 1.3f + 1.0f);
    clr.float32[3] = 1.0f;
    ctx.fn.cmd_clear_color(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clr, 1, &rng);

    VkImageMemoryBarrier b2{};
    b2.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b2.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b2.image = img;
    b2.subresourceRange = rng;
    b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ctx.fn.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr,
                                0, nullptr, 1, &b2);
    ctx.fn.end_cmd_buf(cmd);
}

bool step_frame(VkCtx *ctx, uint64_t frame_idx, double freq, FrameSample *sample) {
    FrameSlot &slot = ctx->slots[frame_idx % kFramesInFlight];
    if (ctx->fn.wait_for_fences(ctx->device, 1, &slot.fence, VK_TRUE, 5000000000ULL) != VK_SUCCESS) {
        return false;
    }

    uint32_t img_idx = 0;
    const int64_t t0 = qpc_now();
    const VkResult ar = ctx->fn.acquire_next_image(
        ctx->device, ctx->swapchain, 5000000000ULL, slot.acq_sem, VK_NULL_HANDLE, &img_idx);
    const int64_t t1 = qpc_now();
    if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) {
        std::fprintf(stderr, "vkAcquireNextImageKHR failed: %d\n", static_cast<int>(ar));
        return false;
    }

    record_clear(*ctx, slot.cmd, ctx->images[img_idx], frame_idx);
    ctx->fn.reset_fences(ctx->device, 1, &slot.fence);

    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSemaphore present_sem = ctx->present_sems[img_idx];
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &slot.acq_sem;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &slot.cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &present_sem;

    const int64_t t2 = qpc_now();
    const VkResult sr = ctx->fn.queue_submit(ctx->queue, 1, &si, slot.fence);
    const int64_t t3 = qpc_now();
    if (sr != VK_SUCCESS) {
        std::fprintf(stderr, "vkQueueSubmit failed: %d\n", static_cast<int>(sr));
        return false;
    }

    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &present_sem;
    pi.swapchainCount = 1;
    pi.pSwapchains = &ctx->swapchain;
    pi.pImageIndices = &img_idx;

    const int64_t t4 = qpc_now();
    const VkResult pr = ctx->fn.queue_present(ctx->queue, &pi);
    const int64_t t5 = qpc_now();
    if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) {
        std::fprintf(stderr, "vkQueuePresentKHR failed: %d\n", static_cast<int>(pr));
        return false;
    }

    if (sample != nullptr) {
        sample->acquire_ms = static_cast<double>(t1 - t0) * 1000.0 / freq;
        sample->submit_ms = static_cast<double>(t3 - t2) * 1000.0 / freq;
        sample->present_ms = static_cast<double>(t5 - t4) * 1000.0 / freq;
        sample->end_qpc = t5;
    }
    return true;
}

double percentile_sorted(const std::vector<double> &sorted, double pct) {
    if (sorted.empty()) return 0.0;
    if (sorted.size() == 1) return sorted[0];
    const double rank = (pct / 100.0) * static_cast<double>(sorted.size() - 1);
    const size_t idx = std::min(sorted.size() - 1, static_cast<size_t>(rank + 0.5));
    return sorted[idx];
}

MetricStats compute_metric_stats(const std::vector<double> &samples) {
    MetricStats out{};
    if (samples.empty()) return out;
    double sum = 0.0;
    for (double v : samples) sum += v;
    out.mean_ms = sum / static_cast<double>(samples.size());
    std::vector<double> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    out.p50_ms = percentile_sorted(sorted, 50.0);
    out.p95_ms = percentile_sorted(sorted, 95.0);
    out.p99_ms = percentile_sorted(sorted, 99.0);
    return out;
}

double compute_low1_fps(const std::vector<double> &frame_ms) {
    if (frame_ms.empty()) return 0.0;
    std::vector<double> sorted = frame_ms;
    std::sort(sorted.begin(), sorted.end());
    size_t tail = static_cast<size_t>(std::ceil(static_cast<double>(sorted.size()) * 0.01));
    tail = std::max<size_t>(1, std::min(tail, sorted.size()));
    double sum = 0.0;
    for (size_t i = sorted.size() - tail; i < sorted.size(); ++i) sum += sorted[i];
    const double mean = sum / static_cast<double>(tail);
    return (mean > 0.0) ? (1000.0 / mean) : 0.0;
}

bool run_benchmark(VkCtx *ctx, const Options &opt, Summary *out) {
    const double freq = qpc_freq();
    const int64_t origin = qpc_now();
    const int64_t warmup_end = origin + static_cast<int64_t>(opt.warmup * freq);
    uint64_t frame_idx = 0;

    while (qpc_now() < warmup_end) {
        if (!pump_messages()) return true;
        if (!step_frame(ctx, frame_idx++, freq, nullptr)) return false;
    }

    const int64_t measure_start = qpc_now();
    const int64_t measure_target = measure_start + static_cast<int64_t>(opt.seconds * freq);
    int64_t prev_end = measure_start;
    std::vector<double> frame_ms, acq_ms, sub_ms, pres_ms;
    frame_ms.reserve(4096);
    acq_ms.reserve(4096);
    sub_ms.reserve(4096);
    pres_ms.reserve(4096);

    while (qpc_now() < measure_target) {
        if (!pump_messages()) break;
        FrameSample sample{};
        if (!step_frame(ctx, frame_idx++, freq, &sample)) return false;
        frame_ms.push_back(static_cast<double>(sample.end_qpc - prev_end) * 1000.0 / freq);
        acq_ms.push_back(sample.acquire_ms);
        sub_ms.push_back(sample.submit_ms);
        pres_ms.push_back(sample.present_ms);
        prev_end = sample.end_qpc;
    }

    out->frames = frame_ms.size();
    out->duration_s = static_cast<double>(prev_end - measure_start) / freq;
    out->fps = (out->duration_s > 0.0) ? (static_cast<double>(out->frames) / out->duration_s) : 0.0;
    out->low1_fps = compute_low1_fps(frame_ms);
    out->frame = compute_metric_stats(frame_ms);
    out->acquire = compute_metric_stats(acq_ms);
    out->submit = compute_metric_stats(sub_ms);
    out->present = compute_metric_stats(pres_ms);
    return out->frames > 0;
}

std::string json_escape(const std::string &input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (unsigned char c : input) {
        if (c == '\\' || c == '"') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
            out.append(buf);
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string format_json(const Options &opt, const VkCtx &ctx, const Summary &s) {
    char buf[2048];
    const std::string dev = json_escape(ctx.device_name);
    std::snprintf(
        buf, sizeof(buf),
        "{\n"
        "  \"api\": \"vulkan\",\n"
        "  \"device_name\": \"%s\",\n"
        "  \"driver_version\": %u,\n"
        "  \"swapchain_image_count\": %llu,\n"
        "  \"width\": %d,\n"
        "  \"height\": %d,\n"
        "  \"format\": \"%s\",\n"
        "  \"mode\": \"%s\",\n"
        "  \"mixed_modes_requested\": %s,\n"
        "  \"mixed_modes_active\": %s,\n"
        "  \"compatible_present_mode_count\": %u,\n"
        "  \"frames\": %llu,\n"
        "  \"duration_s\": %.6f,\n"
        "  \"fps\": %.3f,\n"
        "  \"low1_fps\": %.3f,\n"
        "  \"frame_p50_ms\": %.4f,\n"
        "  \"frame_p95_ms\": %.4f,\n"
        "  \"frame_p99_ms\": %.4f,\n"
        "  \"acquire_mean_ms\": %.4f,\n"
        "  \"acquire_p95_ms\": %.4f,\n"
        "  \"acquire_p99_ms\": %.4f,\n"
        "  \"submit_mean_ms\": %.4f,\n"
        "  \"submit_p95_ms\": %.4f,\n"
        "  \"submit_p99_ms\": %.4f,\n"
        "  \"present_mean_ms\": %.4f,\n"
        "  \"present_p95_ms\": %.4f,\n"
        "  \"present_p99_ms\": %.4f\n"
        "}\n",
        dev.c_str(), ctx.driver_version, static_cast<unsigned long long>(ctx.images.size()),
        opt.width, opt.height,
        opt.format.c_str(), opt.mode.c_str(),
        opt.mixed_modes != 0 ? "true" : "false",
        ctx.mixed_modes_active ? "true" : "false",
        ctx.compatible_mode_count,
        static_cast<unsigned long long>(s.frames), s.duration_s, s.fps, s.low1_fps,
        s.frame.p50_ms, s.frame.p95_ms, s.frame.p99_ms,
        s.acquire.mean_ms, s.acquire.p95_ms, s.acquire.p99_ms,
        s.submit.mean_ms, s.submit.p95_ms, s.submit.p99_ms,
        s.present.mean_ms, s.present.p95_ms, s.present.p99_ms);
    return std::string(buf);
}

bool write_json_file(const std::string &path, const std::string &payload) {
    const std::filesystem::path parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
    }
    FILE *fp = std::fopen(path.c_str(), "wb");
    if (fp == nullptr) {
        std::fprintf(stderr, "Failed to open JSON output path: %s\n", path.c_str());
        return false;
    }
    const size_t wrote = std::fwrite(payload.data(), 1, payload.size(), fp);
    const int closed = std::fclose(fp);
    return wrote == payload.size() && closed == 0;
}

} // namespace

int main(int argc, char **argv) {
    Options opt;
    if (!parse_args(argc, argv, &opt)) {
        print_usage();
        return 1;
    }
    if (opt.show_help) {
        print_usage();
        return 0;
    }

    VkCtx ctx;
    const bool ready = load_vulkan_loader(&ctx) &&
                       create_bench_window(&ctx, opt.width, opt.height) &&
                       init_instance_and_surface(&ctx) &&
                       pick_device_and_queue(&ctx) &&
                       init_device_and_pool(&ctx) &&
                       init_swapchain(&ctx, opt) &&
                       init_sync_objects(&ctx);
    Summary summary{};
    const bool ran = ready && run_benchmark(&ctx, opt, &summary);
    const std::string json = ran ? format_json(opt, ctx, summary) : std::string{};
    destroy_ctx(&ctx);

    if (!ran) {
        return 1;
    }
    std::fputs(json.c_str(), stdout);
    std::fflush(stdout);
    if (!opt.json_path.empty() && !write_json_file(opt.json_path, json)) {
        return 1;
    }
    return 0;
}
