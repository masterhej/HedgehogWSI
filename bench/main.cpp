#include "hedgehogwsi/hwsi_common.h"
#include "hedgehogwsi/hwsi_input.h"
#include "hedgehogwsi/hwsi_pacer.h"

#include "quad_frag_spv.h"
#include "quad_vert_spv.h"

#include <vulkan/vulkan.h>

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

#ifndef VK_API_VERSION_1_2
#    define VK_API_VERSION_1_2 VK_MAKE_VERSION(1, 2, 0)
#endif
#ifndef VK_MAKE_API_VERSION
#    define VK_MAKE_API_VERSION(variant, major, minor, patch) VK_MAKE_VERSION(major, minor, patch)
#endif
#ifndef VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR
#    define VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR 0x00000001u
#endif
#ifndef VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME
#    define VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME "VK_KHR_portability_enumeration"
#endif

namespace {

constexpr uint32_t kMaxExts = 32;
constexpr int kMaxRebuilds = 8;

enum class BenchMode {
    Offscreen,
    Windowed,
    Fullscreen,
    VsyncInputFirst,
    VsyncAcquireFirst
};

enum class FrameStatus { Ok, Stop, Retry, Fail };

struct Options {
    const char *mode = "windowed";
    int width = 1280;
    int height = 720;
    double seconds = 5.0;
    double warmup = 1.0;
    int transfer_dst = 1;
    int fill_scale = 1;
    int qos = 0;
    int pacer = 0;
    const char *json_path = nullptr;
};

struct PushConstants {
    float time_s;
    float fill_scale;
    float width;
    float height;
};

struct FrameTimings {
    uint64_t acquire_ns = 0;
    uint64_t submit_ns = 0;
    uint64_t present_ns = 0;
    uint64_t jit_ns = 0;
    uint64_t cpu_build_ns = 0;
    uint64_t frame_ns = 0;
};

struct Acc {
    std::vector<double> frame_ms;
    uint64_t present_calls = 0;
    double acquire_ms = 0.0;
    double submit_ms = 0.0;
    double present_ms = 0.0;
    double jit_ms = 0.0;
};

struct Summary {
    double fps = 0.0;
    double low1_fps = 0.0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double max_ms = 0.0;
    double acquire_mean_ms = 0.0;
    double submit_mean_ms = 0.0;
    double present_mean_ms = 0.0;
    double jit_sleep_mean_ms = 0.0;
    uint64_t frames = 0;
    uint64_t present_calls = 0;
    bool display_timing_supported = false;
    double refresh_hz = 0.0;
    uint64_t displayed_frames = 0;
    uint64_t unshown_or_dropped_frames = 0;
    double displayed_fps = 0.0;
    double displayed_interval_mean_ms = 0.0;
    double displayed_interval_p50_ms = 0.0;
    double displayed_interval_p95_ms = 0.0;
    double displayed_interval_p99_ms = 0.0;
    double displayed_interval_max_ms = 0.0;
};

struct DisplayTiming {
    bool supported = false;
    double refresh_hz = 0.0;
    uint64_t displayed_frames = 0;
    std::vector<double> intervals_ms;
    uint64_t base_id = 0;
    std::vector<uint64_t> actual_ns;
#ifdef VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME
    PFN_vkGetRefreshCycleDurationGOOGLE get_refresh = nullptr;
    PFN_vkGetPastPresentationTimingGOOGLE get_past = nullptr;
#endif
};

struct NameList {
    const char *data[kMaxExts] = {};
    uint32_t count = 0;
};

struct SyncSet {
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore image_available = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
};

struct SurfaceInfo {
    VkSurfaceCapabilitiesKHR caps{};
    std::vector<VkSurfaceFormatKHR> formats;
    std::vector<VkPresentModeKHR> modes;
};

struct SwapRequest {
    VkExtent2D extent{};
    VkSurfaceFormatKHR format{};
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    uint32_t image_count = 0;
    VkImageUsageFlags usage = 0;
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    VkSurfaceTransformFlagBitsKHR pre_transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
};

struct Gpu {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    uint64_t present_calls = 0;
    DisplayTiming display;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D extent{};
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    std::vector<VkFramebuffer> framebuffers;
    std::vector<VkFence> image_fences;
    std::vector<VkSemaphore> render_finished;
    VkRenderPass render_pass = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    std::vector<SyncSet> frames;
    VkImage offscreen = VK_NULL_HANDLE;
    VkDeviceMemory offscreen_mem = VK_NULL_HANDLE;
    VkImageView offscreen_view = VK_NULL_HANDLE;
    VkFramebuffer offscreen_fb = VK_NULL_HANDLE;
    SDL_Window *window = nullptr;
    HwsiPacer *pacer = nullptr;
    HwsiActivityToken *qos_token = nullptr;
    char device_name[256] = {};
    char driver_name[256] = {};
    uint64_t frame_index = 0;
    int rebuilds = 0;
    bool sdl_inited = false;
    bool vsync = false;
    bool query_driver = false;
};

bool vk_check(VkResult result, const char *what) {
    if (result == VK_SUCCESS) {
        return true;
    }
    std::fprintf(stderr, "hedgehogwsi-bench: %s (%d)\n", what, static_cast<int>(result));
    return false;
}

void print_usage(FILE *out) {
    std::fputs(
        "hedgehogwsi-bench --mode offscreen|windowed|fullscreen|vsync-input-first|vsync-acquire-first\n"
        "  --width N --height N --seconds N --warmup N --transfer-dst 0|1\n"
        "  --fill-scale 1..8 --qos 0|1 --pacer 0|1 --json path.json\n",
        out);
}

bool assign_int(const char *val, int *dest) {
    char *end = nullptr;
    const long parsed = std::strtol(val, &end, 10);
    if (end == val) {
        return false;
    }
    if (end == nullptr) {
        return false;
    }
    if (*end != '\0') {
        return false;
    }
    if (parsed < -1000000000L) {
        return false;
    }
    if (parsed > 1000000000L) {
        return false;
    }
    *dest = static_cast<int>(parsed);
    return true;
}

bool assign_double(const char *val, double *dest) {
    char *end = nullptr;
    const double parsed = std::strtod(val, &end);
    if (end == val) {
        return false;
    }
    if (end == nullptr) {
        return false;
    }
    if (*end != '\0') {
        return false;
    }
    if (!std::isfinite(parsed)) {
        return false;
    }
    *dest = parsed;
    return true;
}

bool mode_from_string(const char *text, BenchMode *out) {
    if (std::strcmp(text, "offscreen") == 0) {
        *out = BenchMode::Offscreen;
        return true;
    }
    if (std::strcmp(text, "windowed") == 0) {
        *out = BenchMode::Windowed;
        return true;
    }
    if (std::strcmp(text, "fullscreen") == 0) {
        *out = BenchMode::Fullscreen;
        return true;
    }
    if (std::strcmp(text, "vsync-input-first") == 0) {
        *out = BenchMode::VsyncInputFirst;
        return true;
    }
    if (std::strcmp(text, "vsync-acquire-first") == 0) {
        *out = BenchMode::VsyncAcquireFirst;
        return true;
    }
    return false;
}

bool apply_option(Options *opt, const char *key, const char *val) {
    if (std::strcmp(key, "--mode") == 0) {
        opt->mode = val;
        return true;
    }
    if (std::strcmp(key, "--json") == 0) {
        opt->json_path = val;
        return true;
    }
    if (std::strcmp(key, "--width") == 0) {
        return assign_int(val, &opt->width);
    }
    if (std::strcmp(key, "--height") == 0) {
        return assign_int(val, &opt->height);
    }
    if (std::strcmp(key, "--seconds") == 0) {
        return assign_double(val, &opt->seconds);
    }
    if (std::strcmp(key, "--warmup") == 0) {
        return assign_double(val, &opt->warmup);
    }
    if (std::strcmp(key, "--transfer-dst") == 0) {
        return assign_int(val, &opt->transfer_dst);
    }
    if (std::strcmp(key, "--fill-scale") == 0) {
        return assign_int(val, &opt->fill_scale);
    }
    if (std::strcmp(key, "--qos") == 0) {
        return assign_int(val, &opt->qos);
    }
    if (std::strcmp(key, "--pacer") == 0) {
        return assign_int(val, &opt->pacer);
    }
    return false;
}

bool valid_resolution(const Options *opt) {
    if (opt->width < 1) {
        return false;
    }
    if (opt->width > 16384) {
        return false;
    }
    if (opt->height < 1) {
        return false;
    }
    if (opt->height > 16384) {
        return false;
    }
    return true;
}

bool valid_timing(const Options *opt) {
    if (!(opt->seconds > 0.0)) {
        return false;
    }
    if (opt->seconds > 3600.0) {
        return false;
    }
    if (opt->warmup < 0.0) {
        return false;
    }
    if (opt->warmup > 3600.0) {
        return false;
    }
    return true;
}

bool valid_switches(const Options *opt) {
    if (opt->transfer_dst != 0) {
        if (opt->transfer_dst != 1) {
            return false;
        }
    }
    if (opt->fill_scale < 1) {
        return false;
    }
    if (opt->fill_scale > 8) {
        return false;
    }
    if (opt->qos != 0) {
        if (opt->qos != 1) {
            return false;
        }
    }
    if (opt->pacer != 0) {
        if (opt->pacer != 1) {
            return false;
        }
    }
    return true;
}

bool validate_options(const Options *opt) {
    BenchMode mode = BenchMode::Offscreen;
    if (!mode_from_string(opt->mode, &mode)) {
        return false;
    }
    if (!valid_resolution(opt)) {
        return false;
    }
    if (!valid_timing(opt)) {
        return false;
    }
    return valid_switches(opt);
}

int parse_cli(int argc, char **argv, Options *opt) {
    int i = 1;
    while (i < argc) {
        if (std::strcmp(argv[i], "--help") == 0) {
            return 1;
        }
        if (std::strcmp(argv[i], "-h") == 0) {
            return 1;
        }
        if (i + 1 >= argc) {
            return -1;
        }
        if (!apply_option(opt, argv[i], argv[i + 1])) {
            return -1;
        }
        i += 2;
    }
    if (!validate_options(opt)) {
        return -1;
    }
    return 0;
}

bool ext_in_list(const VkExtensionProperties *props, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; ++i) {
        if (std::strcmp(props[i].extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}

bool instance_ext_supported(const char *name) {
    uint32_t count = 0;
    if (vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr) != VK_SUCCESS) {
        return false;
    }
    std::vector<VkExtensionProperties> props(count);
    if (count == 0) {
        return false;
    }
    if (vkEnumerateInstanceExtensionProperties(nullptr, &count, props.data()) != VK_SUCCESS) {
        return false;
    }
    return ext_in_list(props.data(), count, name);
}

bool device_ext_supported(VkPhysicalDevice dev, const char *name) {
    uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(dev, nullptr, &count, nullptr) != VK_SUCCESS) {
        return false;
    }
    std::vector<VkExtensionProperties> props(count);
    if (count == 0) {
        return false;
    }
    if (vkEnumerateDeviceExtensionProperties(dev, nullptr, &count, props.data()) != VK_SUCCESS) {
        return false;
    }
    return ext_in_list(props.data(), count, name);
}

bool name_contains(const NameList *list, const char *name) {
    for (uint32_t i = 0; i < list->count; ++i) {
        if (std::strcmp(list->data[i], name) == 0) {
            return true;
        }
    }
    return false;
}

bool name_push(NameList *list, const char *name) {
    if (list->count >= kMaxExts) {
        return false;
    }
    list->data[list->count] = name;
    list->count += 1;
    return true;
}

bool name_push_unique(NameList *list, const char *name) {
    if (name_contains(list, name)) {
        return true;
    }
    return name_push(list, name);
}

bool append_sdl_extensions(NameList *list) {
    Uint32 count = 0;
    const char *const *exts = SDL_Vulkan_GetInstanceExtensions(&count);
    if (exts == nullptr) {
        return false;
    }
    for (Uint32 i = 0; i < count; ++i) {
        if (!name_push_unique(list, exts[i])) {
            return false;
        }
    }
    return count > 0;
}

bool enable_portability(NameList *list, VkInstanceCreateFlags *flags) {
    if (!instance_ext_supported(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        return true;
    }
    if (!name_push_unique(list, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        return false;
    }
    *flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    return true;
}

bool create_instance(Gpu *gpu, bool wsi) {
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "hedgehogwsi-bench";
    app.applicationVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    app.pEngineName = "hedgehogwsi";
    app.engineVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    app.apiVersion = VK_API_VERSION_1_1;

    NameList exts;
    VkInstanceCreateFlags flags = 0;
    if (wsi) {
        if (!append_sdl_extensions(&exts)) {
            std::fprintf(stderr, "hedgehogwsi-bench: SDL Vulkan instance extensions unavailable\n");
            return false;
        }
    }
    if (!enable_portability(&exts, &flags)) {
        return false;
    }

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;
    ci.flags = flags;
    ci.enabledExtensionCount = exts.count;
    ci.ppEnabledExtensionNames = exts.data;
    return vk_check(vkCreateInstance(&ci, nullptr, &gpu->instance), "vkCreateInstance");
}

bool family_presents(VkPhysicalDevice dev, VkSurfaceKHR surface, uint32_t family) {
    if (surface == VK_NULL_HANDLE) {
        return true;
    }
    VkBool32 present = VK_FALSE;
    const VkResult result = vkGetPhysicalDeviceSurfaceSupportKHR(dev, family, surface, &present);
    if (result != VK_SUCCESS) {
        return false;
    }
    return present == VK_TRUE;
}

bool find_queue_family(VkPhysicalDevice dev, VkSurfaceKHR surface, uint32_t *out_family) {
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(dev, &count, nullptr);
    std::vector<VkQueueFamilyProperties> props(count);
    if (count > 0) {
        vkGetPhysicalDeviceQueueFamilyProperties(dev, &count, props.data());
    }
    for (uint32_t i = 0; i < count; ++i) {
        if ((props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0) {
            continue;
        }
        if (!family_presents(dev, surface, i)) {
            continue;
        }
        *out_family = i;
        return true;
    }
    return false;
}

int device_score(VkPhysicalDevice dev) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(dev, &props);
    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
        return 3;
    }
    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
        return 2;
    }
    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU) {
        return 1;
    }
    return 0;
}

void copy_cstr(char *dst, size_t dst_n, const char *src) {
    if (dst == nullptr) {
        return;
    }
    if (dst_n == 0) {
        return;
    }
    if (src == nullptr) {
        src = "";
    }
    std::snprintf(dst, dst_n, "%s", src);
}

bool can_query_driver(VkPhysicalDevice dev) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(dev, &props);
    if (props.apiVersion >= VK_API_VERSION_1_2) {
        return true;
    }
    return device_ext_supported(dev, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME);
}

void query_driver_name(VkPhysicalDevice dev, char *driver, size_t driver_n) {
    VkPhysicalDeviceDriverPropertiesKHR drv{};
    drv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES_KHR;
    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &drv;
    vkGetPhysicalDeviceProperties2(dev, &props2);
    if (drv.driverName[0] != '\0') {
        copy_cstr(driver, driver_n, drv.driverName);
        return;
    }
    copy_cstr(driver, driver_n, "unknown");
}

void query_names(Gpu *gpu) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(gpu->physical, &props);
    copy_cstr(gpu->device_name, sizeof(gpu->device_name), props.deviceName);
    if (!gpu->query_driver) {
        std::snprintf(gpu->driver_name, sizeof(gpu->driver_name), "Vulkan %u.%u",
                      VK_VERSION_MAJOR(props.driverVersion), VK_VERSION_MINOR(props.driverVersion));
        return;
    }
    query_driver_name(gpu->physical, gpu->driver_name, sizeof(gpu->driver_name));
}

bool device_usable_for_surface(VkPhysicalDevice dev, VkSurfaceKHR surface, uint32_t *out_family) {
    if (!find_queue_family(dev, surface, out_family)) {
        return false;
    }
    if (surface == VK_NULL_HANDLE) {
        return true;
    }
    return device_ext_supported(dev, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
}

bool select_device(Gpu *gpu, VkSurfaceKHR surface) {
    uint32_t count = 0;
    if (!vk_check(vkEnumeratePhysicalDevices(gpu->instance, &count, nullptr), "vkEnumeratePhysicalDevices")) {
        return false;
    }
    if (count == 0) {
        std::fprintf(stderr, "hedgehogwsi-bench: no Vulkan physical devices\n");
        return false;
    }
    std::vector<VkPhysicalDevice> devs(count);
    if (!vk_check(vkEnumeratePhysicalDevices(gpu->instance, &count, devs.data()), "vkEnumeratePhysicalDevices")) {
        return false;
    }
    int best = -1;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t family = 0;
        if (!device_usable_for_surface(devs[i], surface, &family)) {
            continue;
        }
        const int score = device_score(devs[i]);
        if (score > best) {
            best = score;
            gpu->physical = devs[i];
            gpu->family = family;
        }
    }
    if (gpu->physical == VK_NULL_HANDLE) {
        std::fprintf(stderr, "hedgehogwsi-bench: no graphics queue\n");
        return false;
    }
    gpu->query_driver = can_query_driver(gpu->physical);
    query_names(gpu);
    return true;
}

bool fill_device_extensions(VkPhysicalDevice dev, bool wsi, NameList *exts) {
    if (wsi) {
        if (!name_push_unique(exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
            return false;
        }
#ifdef VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME
        if (device_ext_supported(dev, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME) &&
            !name_push_unique(exts, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) {
            return false;
        }
#endif
    }
    if (device_ext_supported(dev, "VK_KHR_portability_subset")) {
        if (!name_push_unique(exts, "VK_KHR_portability_subset")) {
            return false;
        }
    }
    if (device_ext_supported(dev, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME)) {
        if (!name_push_unique(exts, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME)) {
            return false;
        }
    }
    return true;
}

bool create_device(Gpu *gpu, bool wsi) {
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info{};
    queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue_info.queueFamilyIndex = gpu->family;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;

    NameList exts;
    if (!fill_device_extensions(gpu->physical, wsi, &exts)) {
        return false;
    }
    VkDeviceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    ci.queueCreateInfoCount = 1;
    ci.pQueueCreateInfos = &queue_info;
    ci.enabledExtensionCount = exts.count;
    ci.ppEnabledExtensionNames = exts.data;
    if (!vk_check(vkCreateDevice(gpu->physical, &ci, nullptr, &gpu->device), "vkCreateDevice")) {
        return false;
    }
#ifdef VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME
    if (name_contains(&exts, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) {
        DisplayTiming &display = gpu->display;
        display.get_refresh = reinterpret_cast<PFN_vkGetRefreshCycleDurationGOOGLE>(
            vkGetDeviceProcAddr(gpu->device, "vkGetRefreshCycleDurationGOOGLE"));
        display.get_past = reinterpret_cast<PFN_vkGetPastPresentationTimingGOOGLE>(
            vkGetDeviceProcAddr(gpu->device, "vkGetPastPresentationTimingGOOGLE"));
        display.supported = display.get_refresh != nullptr && display.get_past != nullptr;
    }
#endif
    vkGetDeviceQueue(gpu->device, gpu->family, 0, &gpu->queue);
    return gpu->queue != VK_NULL_HANDLE;
}

bool make_shader(VkDevice dev, const uint32_t *code, uint32_t words, VkShaderModule *out) {
    VkShaderModuleCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = sizeof(uint32_t) * static_cast<size_t>(words);
    ci.pCode = code;
    return vk_check(vkCreateShaderModule(dev, &ci, nullptr, out), "vkCreateShaderModule");
}

void destroy_shader(VkDevice dev, VkShaderModule module) {
    if (dev == VK_NULL_HANDLE) {
        return;
    }
    if (module == VK_NULL_HANDLE) {
        return;
    }
    vkDestroyShaderModule(dev, module, nullptr);
}

bool create_render_pass(Gpu *gpu, VkImageLayout final_layout) {
    VkAttachmentDescription att{};
    att.format = gpu->format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = final_layout;

    VkAttachmentReference ref{};
    ref.attachment = 0;
    ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;

    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    ci.attachmentCount = 1;
    ci.pAttachments = &att;
    ci.subpassCount = 1;
    ci.pSubpasses = &sub;
    ci.dependencyCount = 1;
    ci.pDependencies = &dep;
    return vk_check(vkCreateRenderPass(gpu->device, &ci, nullptr, &gpu->render_pass), "vkCreateRenderPass");
}

bool create_layout_and_pipeline(Gpu *gpu, VkShaderModule vert, VkShaderModule frag) {
    VkPushConstantRange range{};
    range.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    range.offset = 0;
    range.size = sizeof(PushConstants);

    VkPipelineLayoutCreateInfo layout_info{};
    layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &range;
    if (!vk_check(vkCreatePipelineLayout(gpu->device, &layout_info, nullptr, &gpu->pipeline_layout),
                  "vkCreatePipelineLayout")) {
        return false;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vertex{};
    vertex.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo assembly{};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo viewport{};
    viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multi{};
    multi.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multi.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState blend_att{};
    blend_att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                               VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1;
    blend.pAttachments = &blend_att;

    const VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dyn_states;

    VkGraphicsPipelineCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pi.stageCount = 2;
    pi.pStages = stages;
    pi.pVertexInputState = &vertex;
    pi.pInputAssemblyState = &assembly;
    pi.pViewportState = &viewport;
    pi.pRasterizationState = &raster;
    pi.pMultisampleState = &multi;
    pi.pColorBlendState = &blend;
    pi.pDynamicState = &dynamic;
    pi.layout = gpu->pipeline_layout;
    pi.renderPass = gpu->render_pass;
    pi.subpass = 0;
    return vk_check(vkCreateGraphicsPipelines(gpu->device, VK_NULL_HANDLE, 1, &pi, nullptr, &gpu->pipeline),
                    "vkCreateGraphicsPipelines");
}

bool create_pipeline(Gpu *gpu) {
    VkShaderModule vert = VK_NULL_HANDLE;
    VkShaderModule frag = VK_NULL_HANDLE;
    const bool shaders_ok = make_shader(gpu->device, quad_vert_spv, quad_vert_spv_count, &vert) &&
                            make_shader(gpu->device, quad_frag_spv, quad_frag_spv_count, &frag);
    bool ok = false;
    if (shaders_ok) {
        ok = create_layout_and_pipeline(gpu, vert, frag);
    }
    destroy_shader(gpu->device, vert);
    destroy_shader(gpu->device, frag);
    return ok;
}

bool create_image_view(VkDevice dev, VkImage image, VkFormat format, VkImageView *out) {
    VkImageViewCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ci.image = image;
    ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ci.format = format;
    ci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ci.subresourceRange.levelCount = 1;
    ci.subresourceRange.layerCount = 1;
    return vk_check(vkCreateImageView(dev, &ci, nullptr, out), "vkCreateImageView");
}

bool create_framebuffer(Gpu *gpu, VkImageView view, VkFramebuffer *out) {
    VkFramebufferCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    ci.renderPass = gpu->render_pass;
    ci.attachmentCount = 1;
    ci.pAttachments = &view;
    ci.width = gpu->extent.width;
    ci.height = gpu->extent.height;
    ci.layers = 1;
    return vk_check(vkCreateFramebuffer(gpu->device, &ci, nullptr, out), "vkCreateFramebuffer");
}

bool find_memory_type(VkPhysicalDevice dev, uint32_t type_bits, VkMemoryPropertyFlags flags, uint32_t *out) {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(dev, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        const bool type_ok = (type_bits & (1u << i)) != 0;
        const bool flags_ok = (props.memoryTypes[i].propertyFlags & flags) == flags;
        if (type_ok && flags_ok) {
            *out = i;
            return true;
        }
    }
    return false;
}

bool create_offscreen_image(Gpu *gpu, const Options &opt) {
    gpu->format = VK_FORMAT_B8G8R8A8_UNORM;
    gpu->extent.width = static_cast<uint32_t>(opt.width);
    gpu->extent.height = static_cast<uint32_t>(opt.height);

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = gpu->format;
    ici.extent.width = gpu->extent.width;
    ici.extent.height = gpu->extent.height;
    ici.extent.depth = 1;
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!vk_check(vkCreateImage(gpu->device, &ici, nullptr, &gpu->offscreen), "vkCreateImage")) {
        return false;
    }

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(gpu->device, gpu->offscreen, &req);
    uint32_t type_index = 0;
    if (!find_memory_type(gpu->physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type_index)) {
        std::fprintf(stderr, "hedgehogwsi-bench: no device-local memory for offscreen image\n");
        return false;
    }
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type_index;
    if (!vk_check(vkAllocateMemory(gpu->device, &ai, nullptr, &gpu->offscreen_mem), "vkAllocateMemory")) {
        return false;
    }
    if (!vk_check(vkBindImageMemory(gpu->device, gpu->offscreen, gpu->offscreen_mem, 0), "vkBindImageMemory")) {
        return false;
    }
    return create_image_view(gpu->device, gpu->offscreen, gpu->format, &gpu->offscreen_view);
}

bool create_semaphore(VkDevice dev, VkSemaphore *out) {
    VkSemaphoreCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    return vk_check(vkCreateSemaphore(dev, &ci, nullptr, out), "vkCreateSemaphore");
}

bool create_fence_signaled(VkDevice dev, VkFence *out) {
    VkFenceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    ci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    return vk_check(vkCreateFence(dev, &ci, nullptr, out), "vkCreateFence");
}

bool create_one_frame(Gpu *gpu, VkCommandBuffer cmd, SyncSet *slot) {
    slot->cmd = cmd;
    if (!create_fence_signaled(gpu->device, &slot->fence)) {
        return false;
    }
    return create_semaphore(gpu->device, &slot->image_available);
}

bool create_frames(Gpu *gpu, uint32_t count) {
    VkCommandPoolCreateInfo pool_info{};
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = gpu->family;
    if (!vk_check(vkCreateCommandPool(gpu->device, &pool_info, nullptr, &gpu->pool), "vkCreateCommandPool")) {
        return false;
    }
    std::vector<VkCommandBuffer> cmds(count);
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = gpu->pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = count;
    if (!vk_check(vkAllocateCommandBuffers(gpu->device, &ai, cmds.data()), "vkAllocateCommandBuffers")) {
        return false;
    }
    gpu->frames.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (!create_one_frame(gpu, cmds[i], &gpu->frames[i])) {
            return false;
        }
    }
    return true;
}

bool init_pacer(Gpu *gpu, const Options &opt) {
    if (opt.pacer == 0) {
        return true;
    }
    HwsiPacerConfig cfg{};
    hwsi_pacer_default_config(&cfg);
    cfg.mode = HWSI_PACER_MODE_VSYNC_JIT;
    return hwsi_pacer_create(&cfg, &gpu->pacer) == HWSI_OK;
}

bool init_qos(Gpu *gpu, const Options &opt) {
    if (opt.qos == 0) {
        return true;
    }
    const HwsiResult result = hwsi_qos_set_current_thread(HWSI_THREAD_ROLE_RENDER_WORKER);
    if (result == HWSI_ERROR_UNSUPPORTED) {
        std::fprintf(stderr, "hedgehogwsi-bench: thread QoS unavailable, continuing without it\n");
        return true;
    }
    if (result != HWSI_OK && result != HWSI_SUBOPTIMAL) {
        return false;
    }
    gpu->qos_token = hwsi_qos_begin_latency_critical("hedgehogwsi-bench");
    return true;
}

bool init_offscreen(Gpu *gpu, const Options &opt) {
    if (!create_instance(gpu, false)) {
        return false;
    }
    if (!select_device(gpu, VK_NULL_HANDLE)) {
        return false;
    }
    if (!create_device(gpu, false)) {
        return false;
    }
    if (!create_offscreen_image(gpu, opt)) {
        return false;
    }
    if (!create_render_pass(gpu, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)) {
        return false;
    }
    if (!create_pipeline(gpu)) {
        return false;
    }
    if (!create_framebuffer(gpu, gpu->offscreen_view, &gpu->offscreen_fb)) {
        return false;
    }
    if (!create_frames(gpu, 1)) {
        return false;
    }
    if (!init_pacer(gpu, opt)) {
        return false;
    }
    return init_qos(gpu, opt);
}

bool query_surface(VkPhysicalDevice dev, VkSurfaceKHR surface, SurfaceInfo *info) {
    if (!vk_check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(dev, surface, &info->caps), "surface caps")) {
        return false;
    }
    uint32_t format_count = 0;
    if (!vk_check(vkGetPhysicalDeviceSurfaceFormatsKHR(dev, surface, &format_count, nullptr), "surface formats")) {
        return false;
    }
    info->formats.resize(format_count);
    if (format_count > 0) {
        if (!vk_check(vkGetPhysicalDeviceSurfaceFormatsKHR(dev, surface, &format_count, info->formats.data()),
                      "surface formats")) {
            return false;
        }
    }
    uint32_t mode_count = 0;
    if (!vk_check(vkGetPhysicalDeviceSurfacePresentModesKHR(dev, surface, &mode_count, nullptr), "present modes")) {
        return false;
    }
    info->modes.resize(mode_count);
    if (mode_count > 0) {
        if (!vk_check(vkGetPhysicalDeviceSurfacePresentModesKHR(dev, surface, &mode_count, info->modes.data()),
                      "present modes")) {
            return false;
        }
    }
    if (format_count == 0) {
        return false;
    }
    return mode_count > 0;
}

VkSurfaceFormatKHR choose_format(const std::vector<VkSurfaceFormatKHR> &formats) {
    if (formats.size() == 1) {
        if (formats[0].format == VK_FORMAT_UNDEFINED) {
            VkSurfaceFormatKHR flexible{};
            flexible.format = VK_FORMAT_B8G8R8A8_UNORM;
            flexible.colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
            return flexible;
        }
    }
    for (size_t i = 0; i < formats.size(); ++i) {
        const bool bgra = formats[i].format == VK_FORMAT_B8G8R8A8_UNORM;
        const bool srgb = formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        if (bgra && srgb) {
            return formats[i];
        }
    }
    return formats[0];
}

bool mode_in_list(const std::vector<VkPresentModeKHR> &modes, VkPresentModeKHR want) {
    for (size_t i = 0; i < modes.size(); ++i) {
        if (modes[i] == want) {
            return true;
        }
    }
    return false;
}

VkPresentModeKHR choose_present_mode(bool vsync, const std::vector<VkPresentModeKHR> &modes) {
    if (vsync) {
        return VK_PRESENT_MODE_FIFO_KHR;
    }
    if (mode_in_list(modes, VK_PRESENT_MODE_IMMEDIATE_KHR)) {
        return VK_PRESENT_MODE_IMMEDIATE_KHR;
    }
    if (mode_in_list(modes, VK_PRESENT_MODE_MAILBOX_KHR)) {
        return VK_PRESENT_MODE_MAILBOX_KHR;
    }
    return VK_PRESENT_MODE_FIFO_KHR;
}

uint32_t clamp_u32(uint32_t value, uint32_t lo, uint32_t hi) {
    if (value < lo) {
        return lo;
    }
    if (value > hi) {
        return hi;
    }
    return value;
}

VkExtent2D choose_extent(const VkSurfaceCapabilitiesKHR &caps, int width, int height) {
    if (caps.currentExtent.width != UINT32_MAX) {
        return caps.currentExtent;
    }
    VkExtent2D extent{};
    extent.width = clamp_u32(static_cast<uint32_t>(width), caps.minImageExtent.width, caps.maxImageExtent.width);
    extent.height = clamp_u32(static_cast<uint32_t>(height), caps.minImageExtent.height, caps.maxImageExtent.height);
    return extent;
}

uint32_t choose_image_count(const VkSurfaceCapabilitiesKHR &caps, bool vsync) {
    uint32_t want = caps.minImageCount;
    if (!vsync) {
        want = 3u;
    }
    if (want < caps.minImageCount) {
        want = caps.minImageCount;
    }
    if (caps.maxImageCount > 0) {
        if (want > caps.maxImageCount) {
            want = caps.maxImageCount;
        }
    }
    return want;
}

VkCompositeAlphaFlagBitsKHR choose_alpha(VkCompositeAlphaFlagsKHR bits) {
    const VkCompositeAlphaFlagBitsKHR order[4] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR};
    for (VkCompositeAlphaFlagBitsKHR candidate : order) {
        if ((bits & candidate) != 0) {
            return candidate;
        }
    }
    return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
}

void window_pixels(SDL_Window *window, int *width, int *height) {
    SDL_GetWindowSizeInPixels(window, width, height);
    if (*width < 1) {
        *width = 1;
    }
    if (*height < 1) {
        *height = 1;
    }
}

bool build_swap_request(Gpu *gpu, const Options &opt, bool vsync, const SurfaceInfo *info, SwapRequest *req) {
    int width = opt.width;
    int height = opt.height;
    if (gpu->window != nullptr) {
        window_pixels(gpu->window, &width, &height);
    }
    req->extent = choose_extent(info->caps, width, height);
    if (req->extent.width == 0) {
        return false;
    }
    if (req->extent.height == 0) {
        return false;
    }
    req->format = choose_format(info->formats);
    req->mode = choose_present_mode(vsync, info->modes);
    req->image_count = choose_image_count(info->caps, vsync);
    req->usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    // transfer-dst 1 requests TRANSFER_DST so MoltenVK clears framebufferOnly.
    if (opt.transfer_dst != 0) {
        if ((info->caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0) {
            req->usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        }
    }
    req->alpha = choose_alpha(info->caps.supportedCompositeAlpha);
    req->pre_transform = info->caps.currentTransform;
    return true;
}

void fill_swap_ci(VkSwapchainCreateInfoKHR *ci, Gpu *gpu, const SwapRequest &req) {
    ci->sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    ci->surface = gpu->surface;
    ci->minImageCount = req.image_count;
    ci->imageFormat = req.format.format;
    ci->imageColorSpace = req.format.colorSpace;
    ci->imageExtent = req.extent;
    ci->imageArrayLayers = 1;
    ci->imageUsage = req.usage;
    ci->imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci->preTransform = req.pre_transform;
    ci->compositeAlpha = req.alpha;
    ci->presentMode = req.mode;
    ci->clipped = VK_TRUE;
}

bool fetch_swap_images(Gpu *gpu) {
    uint32_t count = 0;
    if (!vk_check(vkGetSwapchainImagesKHR(gpu->device, gpu->swapchain, &count, nullptr), "vkGetSwapchainImagesKHR")) {
        return false;
    }
    if (count == 0) {
        return false;
    }
    gpu->images.resize(count);
    return vk_check(vkGetSwapchainImagesKHR(gpu->device, gpu->swapchain, &count, gpu->images.data()),
                    "vkGetSwapchainImagesKHR");
}

bool create_swapchain_images(Gpu *gpu, const Options &opt, bool vsync) {
    SurfaceInfo info;
    if (!query_surface(gpu->physical, gpu->surface, &info)) {
        return false;
    }
    SwapRequest req{};
    if (!build_swap_request(gpu, opt, vsync, &info, &req)) {
        std::fprintf(stderr, "hedgehogwsi-bench: swapchain extent is zero\n");
        return false;
    }
    VkSwapchainCreateInfoKHR ci{};
    fill_swap_ci(&ci, gpu, req);
    if (!vk_check(vkCreateSwapchainKHR(gpu->device, &ci, nullptr, &gpu->swapchain), "vkCreateSwapchainKHR")) {
        return false;
    }
    if (!fetch_swap_images(gpu)) {
        return false;
    }
#ifdef VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME
    if (gpu->display.supported) {
        VkRefreshCycleDurationGOOGLE cycle{};
        gpu->display.refresh_hz = 0.0;
        const VkResult result = gpu->display.get_refresh(gpu->device, gpu->swapchain, &cycle);
        if (result == VK_SUCCESS && cycle.refreshDuration > 0) {
            gpu->display.refresh_hz = 1.0e9 / static_cast<double>(cycle.refreshDuration);
        }
    }
#endif
    gpu->format = req.format.format;
    gpu->extent = req.extent;
    return true;
}

bool create_views_and_fbs(Gpu *gpu) {
    gpu->views.assign(gpu->images.size(), VK_NULL_HANDLE);
    gpu->framebuffers.assign(gpu->images.size(), VK_NULL_HANDLE);
    gpu->image_fences.assign(gpu->images.size(), VK_NULL_HANDLE);
    gpu->render_finished.assign(gpu->images.size(), VK_NULL_HANDLE);
    for (size_t i = 0; i < gpu->images.size(); ++i) {
        if (!create_image_view(gpu->device, gpu->images[i], gpu->format, &gpu->views[i])) {
            return false;
        }
        if (!create_framebuffer(gpu, gpu->views[i], &gpu->framebuffers[i])) {
            return false;
        }
        if (!create_semaphore(gpu->device, &gpu->render_finished[i])) {
            return false;
        }
    }
    return true;
}

bool set_fullscreen(SDL_Window *window, int width, int height) {
    SDL_DisplayID display = SDL_GetDisplayForWindow(window);
    if (display == 0) {
        display = SDL_GetPrimaryDisplay();
    }
    SDL_DisplayMode mode{};
    if (SDL_GetClosestFullscreenDisplayMode(display, width, height, 0.0f, false, &mode)) {
        SDL_SetWindowFullscreenMode(window, &mode);
    }
    if (!SDL_SetWindowFullscreen(window, true)) {
        std::fprintf(stderr, "hedgehogwsi-bench: fullscreen failed: %s\n", SDL_GetError());
        return false;
    }
    return true;
}

bool create_sdl_window(Gpu *gpu, const Options &opt, bool fullscreen) {
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "hedgehogwsi-bench: SDL_Init failed: %s\n", SDL_GetError());
        return false;
    }
    gpu->sdl_inited = true;
    gpu->window = SDL_CreateWindow("hedgehogwsi-bench", opt.width, opt.height, SDL_WINDOW_VULKAN);
    if (gpu->window == nullptr) {
        std::fprintf(stderr, "hedgehogwsi-bench: SDL_CreateWindow failed: %s\n", SDL_GetError());
        return false;
    }
    if (!fullscreen) {
        return true;
    }
    if (!set_fullscreen(gpu->window, opt.width, opt.height)) {
        return false;
    }
    if (!SDL_SyncWindow(gpu->window)) {
        std::fprintf(stderr, "hedgehogwsi-bench: SDL_SyncWindow failed: %s\n", SDL_GetError());
        return false;
    }
    return true;
}

bool create_surface(Gpu *gpu) {
    if (!SDL_Vulkan_CreateSurface(gpu->window, gpu->instance, nullptr, &gpu->surface)) {
        std::fprintf(stderr, "hedgehogwsi-bench: SDL_Vulkan_CreateSurface failed: %s\n", SDL_GetError());
        return false;
    }
    return gpu->surface != VK_NULL_HANDLE;
}

bool mode_uses_vsync(BenchMode mode) {
    if (mode == BenchMode::VsyncInputFirst) {
        return true;
    }
    return mode == BenchMode::VsyncAcquireFirst;
}

bool init_wsi_device(Gpu *gpu, const Options &opt, BenchMode mode) {
    const bool fullscreen = mode == BenchMode::Fullscreen;
    gpu->vsync = mode_uses_vsync(mode);
    if (!create_sdl_window(gpu, opt, fullscreen)) {
        return false;
    }
    if (!create_instance(gpu, true)) {
        return false;
    }
    if (!create_surface(gpu)) {
        return false;
    }
    if (!select_device(gpu, gpu->surface)) {
        return false;
    }
    return create_device(gpu, true);
}

uint32_t wsi_frames_in_flight(const Gpu *gpu) {
    if (gpu->vsync) {
        return 1;
    }
    return 2;
}

bool init_wsi_resources(Gpu *gpu, const Options &opt) {
    if (!create_swapchain_images(gpu, opt, gpu->vsync)) {
        return false;
    }
    if (!create_render_pass(gpu, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)) {
        return false;
    }
    if (!create_pipeline(gpu)) {
        return false;
    }
    if (!create_views_and_fbs(gpu)) {
        return false;
    }
    if (!create_frames(gpu, wsi_frames_in_flight(gpu))) {
        return false;
    }
    if (!init_pacer(gpu, opt)) {
        return false;
    }
    return init_qos(gpu, opt);
}

bool init_wsi(Gpu *gpu, const Options &opt, BenchMode mode) {
    if (!init_wsi_device(gpu, opt, mode)) {
        return false;
    }
    return init_wsi_resources(gpu, opt);
}

void destroy_sync(Gpu *gpu) {
    if (gpu->device == VK_NULL_HANDLE) {
        return;
    }
    for (size_t i = 0; i < gpu->frames.size(); ++i) {
        SyncSet &slot = gpu->frames[i];
        if (slot.fence != VK_NULL_HANDLE) {
            vkDestroyFence(gpu->device, slot.fence, nullptr);
        }
        if (slot.image_available != VK_NULL_HANDLE) {
            vkDestroySemaphore(gpu->device, slot.image_available, nullptr);
        }
    }
    gpu->frames.clear();
    if (gpu->pool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(gpu->device, gpu->pool, nullptr);
        gpu->pool = VK_NULL_HANDLE;
    }
}

void destroy_swapchain_views(Gpu *gpu) {
    if (gpu->device == VK_NULL_HANDLE) {
        return;
    }
    for (size_t i = 0; i < gpu->render_finished.size(); ++i) {
        if (gpu->render_finished[i] != VK_NULL_HANDLE) {
            vkDestroySemaphore(gpu->device, gpu->render_finished[i], nullptr);
        }
    }
    for (size_t i = 0; i < gpu->framebuffers.size(); ++i) {
        if (gpu->framebuffers[i] != VK_NULL_HANDLE) {
            vkDestroyFramebuffer(gpu->device, gpu->framebuffers[i], nullptr);
        }
    }
    for (size_t i = 0; i < gpu->views.size(); ++i) {
        if (gpu->views[i] != VK_NULL_HANDLE) {
            vkDestroyImageView(gpu->device, gpu->views[i], nullptr);
        }
    }
    gpu->framebuffers.clear();
    gpu->views.clear();
    gpu->images.clear();
    gpu->image_fences.clear();
    gpu->render_finished.clear();
    if (gpu->swapchain != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(gpu->device, gpu->swapchain, nullptr);
        gpu->swapchain = VK_NULL_HANDLE;
    }
}

void destroy_offscreen(Gpu *gpu) {
    if (gpu->device == VK_NULL_HANDLE) {
        return;
    }
    if (gpu->offscreen_fb != VK_NULL_HANDLE) {
        vkDestroyFramebuffer(gpu->device, gpu->offscreen_fb, nullptr);
        gpu->offscreen_fb = VK_NULL_HANDLE;
    }
    if (gpu->offscreen_view != VK_NULL_HANDLE) {
        vkDestroyImageView(gpu->device, gpu->offscreen_view, nullptr);
        gpu->offscreen_view = VK_NULL_HANDLE;
    }
    if (gpu->offscreen != VK_NULL_HANDLE) {
        vkDestroyImage(gpu->device, gpu->offscreen, nullptr);
        gpu->offscreen = VK_NULL_HANDLE;
    }
    if (gpu->offscreen_mem != VK_NULL_HANDLE) {
        vkFreeMemory(gpu->device, gpu->offscreen_mem, nullptr);
        gpu->offscreen_mem = VK_NULL_HANDLE;
    }
}

void destroy_pipeline(Gpu *gpu) {
    if (gpu->device == VK_NULL_HANDLE) {
        return;
    }
    if (gpu->pipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(gpu->device, gpu->pipeline, nullptr);
        gpu->pipeline = VK_NULL_HANDLE;
    }
    if (gpu->pipeline_layout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(gpu->device, gpu->pipeline_layout, nullptr);
        gpu->pipeline_layout = VK_NULL_HANDLE;
    }
    if (gpu->render_pass != VK_NULL_HANDLE) {
        vkDestroyRenderPass(gpu->device, gpu->render_pass, nullptr);
        gpu->render_pass = VK_NULL_HANDLE;
    }
}

void destroy_instance(Gpu *gpu) {
    if (gpu->surface != VK_NULL_HANDLE) {
        if (gpu->instance != VK_NULL_HANDLE) {
            SDL_Vulkan_DestroySurface(gpu->instance, gpu->surface, nullptr);
        }
        gpu->surface = VK_NULL_HANDLE;
    }
    if (gpu->instance != VK_NULL_HANDLE) {
        vkDestroyInstance(gpu->instance, nullptr);
        gpu->instance = VK_NULL_HANDLE;
    }
    if (gpu->window != nullptr) {
        SDL_DestroyWindow(gpu->window);
        gpu->window = nullptr;
    }
    if (gpu->sdl_inited) {
        SDL_Quit();
        gpu->sdl_inited = false;
    }
    if (gpu->pacer != nullptr) {
        hwsi_pacer_destroy(gpu->pacer);
        gpu->pacer = nullptr;
    }
}

void destroy_gpu(Gpu *gpu) {
    if (gpu->device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(gpu->device);
    }
    destroy_sync(gpu);
    destroy_swapchain_views(gpu);
    destroy_offscreen(gpu);
    destroy_pipeline(gpu);
    if (gpu->device != VK_NULL_HANDLE) {
        vkDestroyDevice(gpu->device, nullptr);
        gpu->device = VK_NULL_HANDLE;
    }
    destroy_instance(gpu);
}

bool record_color(Gpu *gpu, VkCommandBuffer cmd, VkFramebuffer fb, float time_s, int fill_scale) {
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!vk_check(vkBeginCommandBuffer(cmd, &begin), "vkBeginCommandBuffer")) {
        return false;
    }

    VkClearValue clear{};
    clear.color.float32[0] = 0.02f;
    clear.color.float32[1] = 0.03f;
    clear.color.float32[2] = 0.05f;
    clear.color.float32[3] = 1.0f;

    VkRenderPassBeginInfo rp{};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = gpu->render_pass;
    rp.framebuffer = fb;
    rp.renderArea.extent = gpu->extent;
    rp.clearValueCount = 1;
    rp.pClearValues = &clear;
    vkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gpu->pipeline);

    VkViewport viewport{};
    viewport.width = static_cast<float>(gpu->extent.width);
    viewport.height = static_cast<float>(gpu->extent.height);
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    VkRect2D scissor{};
    scissor.extent = gpu->extent;
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    PushConstants pc{};
    pc.time_s = time_s;
    pc.fill_scale = static_cast<float>(fill_scale);
    pc.width = viewport.width;
    pc.height = viewport.height;
    vkCmdPushConstants(cmd, gpu->pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
    return vk_check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
}

bool wait_slot_fence(Gpu *gpu, uint32_t slot) {
    VkFence fence = gpu->frames[slot].fence;
    return vk_check(vkWaitForFences(gpu->device, 1, &fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
}

bool reset_slot(Gpu *gpu, uint32_t slot) {
    VkFence fence = gpu->frames[slot].fence;
    if (!vk_check(vkResetFences(gpu->device, 1, &fence), "vkResetFences")) {
        return false;
    }
    return vk_check(vkResetCommandBuffer(gpu->frames[slot].cmd, 0), "vkResetCommandBuffer");
}

bool submit_offscreen(Gpu *gpu, FrameTimings *local) {
    VkCommandBuffer cmd = gpu->frames[0].cmd;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    const uint64_t t0 = hwsi_now_ns();
    const VkResult result = vkQueueSubmit(gpu->queue, 1, &si, gpu->frames[0].fence);
    local->submit_ns = hwsi_now_ns() - t0;
    return vk_check(result, "vkQueueSubmit");
}

void observe_pacer(Gpu *gpu, BenchMode mode, const FrameTimings &timings, uint64_t frame_id) {
    if (gpu->pacer == nullptr) {
        return;
    }
    HwsiFrameFeedback feedback{};
    feedback.struct_size = static_cast<uint32_t>(sizeof(feedback));
    feedback.frame_id = frame_id;
    feedback.acquire_wait_ns = timings.acquire_ns;
    feedback.submit_block_ns = timings.submit_ns + timings.present_ns;
    feedback.cpu_build_ns = timings.cpu_build_ns;
    feedback.is_fifo = false;
    if (mode == BenchMode::VsyncInputFirst) {
        feedback.is_fifo = true;
    }
    if (mode == BenchMode::VsyncAcquireFirst) {
        feedback.is_fifo = true;
    }
    hwsi_pacer_observe_frame(gpu->pacer, &feedback);
}

FrameStatus frame_offscreen(Gpu *gpu, const Options &opt, uint64_t origin, FrameTimings *out) {
    FrameTimings local{};
    const uint64_t t0 = hwsi_now_ns();
    if (!wait_slot_fence(gpu, 0)) {
        return FrameStatus::Fail;
    }
    if (!reset_slot(gpu, 0)) {
        return FrameStatus::Fail;
    }
    const float time_s = static_cast<float>(static_cast<double>(hwsi_now_ns() - origin) / 1.0e9);
    const uint64_t rec0 = hwsi_now_ns();
    if (!record_color(gpu, gpu->frames[0].cmd, gpu->offscreen_fb, time_s, opt.fill_scale)) {
        return FrameStatus::Fail;
    }
    local.cpu_build_ns = hwsi_now_ns() - rec0;
    if (!submit_offscreen(gpu, &local)) {
        return FrameStatus::Fail;
    }
    local.frame_ns = hwsi_now_ns() - t0;
    observe_pacer(gpu, BenchMode::Offscreen, local, gpu->frame_index);
    gpu->frame_index += 1;
    *out = local;
    return FrameStatus::Ok;
}

bool poll_input(bool *quit) {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_EVENT_QUIT) {
            *quit = true;
        } else if (event.type == SDL_EVENT_KEY_DOWN) {
            if (event.key.key == SDLK_ESCAPE) {
                *quit = true;
            }
        }
    }
    return true;
}

bool maybe_jit(Gpu *gpu, BenchMode mode, FrameTimings *timings) {
    if (mode != BenchMode::VsyncInputFirst) {
        return true;
    }
    if (gpu->pacer == nullptr) {
        return true;
    }
    uint64_t slept_ns = 0;
    const uint64_t t0 = hwsi_now_ns();
    // Pre-input seam: VSYNC_JIT sleeps before SDL_PollEvent in input-first mode.
    const HwsiResult result = hwsi_pacer_wait_before_input(gpu->pacer, &slept_ns);
    timings->jit_ns = hwsi_now_ns() - t0;
    (void)slept_ns;
    return result == HWSI_OK;
}

bool prepare_input(Gpu *gpu, BenchMode mode, FrameTimings *timings, bool *quit) {
    if (!maybe_jit(gpu, mode, timings)) {
        return false;
    }
    if (mode == BenchMode::VsyncAcquireFirst) {
        return true;
    }
    return poll_input(quit);
}

FrameStatus finish_stopped(FrameTimings *local, uint64_t t0, FrameTimings *out) {
    local->frame_ns = hwsi_now_ns() - t0;
    *out = *local;
    return FrameStatus::Stop;
}

void poll_display_timing(Gpu *gpu) {
#ifdef VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME
    DisplayTiming &display = gpu->display;
    constexpr uint32_t batch_size = 64;
    VkPastPresentationTimingGOOGLE history[batch_size]{};
    VkResult result;
    uint32_t count;
    uint64_t records_read = 0;
    do {
        count = batch_size;
        result = display.get_past(gpu->device, gpu->swapchain, &count, history);
        if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) {
            // A resize can invalidate this swapchain's history without disabling device timing.
            return;
        }
        if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
            vk_check(result, "vkGetPastPresentationTimingGOOGLE");
            display.supported = false;
            return;
        }
        for (uint32_t i = 0; i < count; ++i) {
            const auto &sample = history[i];
            if (sample.actualPresentTime == 0 || sample.presentID <= display.base_id) {
                continue;
            }
            // Only successful measured presents get slots. Late warmup and retry IDs have none.
            const auto index = static_cast<size_t>(sample.presentID - display.base_id - 1);
            if (index < display.actual_ns.size()) {
                display.actual_ns[index] = sample.actualPresentTime;
            }
        }
        records_read += count;
    } while (result == VK_INCOMPLETE && count > 0 && records_read < gpu->present_calls);
#else
    (void)gpu;
#endif
}

void finish_display_segment(Gpu *gpu) {
    DisplayTiming &display = gpu->display;
    if (!display.supported) {
        return;
    }
    poll_display_timing(gpu);
    // Derive intervals in display order, never across a swapchain rebuild.
    std::erase(display.actual_ns, uint64_t{0});
    std::sort(display.actual_ns.begin(), display.actual_ns.end());
    display.displayed_frames += display.actual_ns.size();
    for (size_t i = 1; i < display.actual_ns.size(); ++i) {
        const uint64_t delta_ns = display.actual_ns[i] - display.actual_ns[i - 1];
        if (delta_ns > 0) {
            display.intervals_ms.push_back(static_cast<double>(delta_ns) / 1.0e6);
        }
    }
    display.actual_ns.clear();
    display.base_id = gpu->present_calls;
}

void drain_display_timing(Gpu *gpu) {
    if (!gpu->display.supported) {
        return;
    }
    if (!vk_check(vkDeviceWaitIdle(gpu->device), "vkDeviceWaitIdle")) {
        gpu->display.supported = false;
        return;
    }
    // Presentation feedback may arrive after the queue goes idle.
    SDL_Delay(80);
    finish_display_segment(gpu);
}

bool rebuild_swapchain(Gpu *gpu, const Options &opt) {
    if (gpu->device == VK_NULL_HANDLE) {
        return false;
    }
    if (!vk_check(vkDeviceWaitIdle(gpu->device), "vkDeviceWaitIdle")) {
        return false;
    }
    finish_display_segment(gpu);
    const VkFormat old_format = gpu->format;
    destroy_swapchain_views(gpu);
    if (!create_swapchain_images(gpu, opt, gpu->vsync)) {
        return false;
    }
    if (gpu->format != old_format) {
        std::fprintf(stderr, "hedgehogwsi-bench: swapchain format changed\n");
        return false;
    }
    if (!create_views_and_fbs(gpu)) {
        return false;
    }
    if (gpu->pacer != nullptr) {
        hwsi_pacer_reset(gpu->pacer);
    }
    return true;
}

FrameStatus recover_swapchain(Gpu *gpu, const Options &opt) {
    gpu->rebuilds += 1;
    if (gpu->rebuilds > kMaxRebuilds) {
        return FrameStatus::Fail;
    }
    if (!rebuild_swapchain(gpu, opt)) {
        return FrameStatus::Fail;
    }
    return FrameStatus::Retry;
}

FrameStatus acquire_image(Gpu *gpu, const Options &opt, uint32_t slot, uint32_t *image, FrameTimings *local) {
    VkSemaphore sem = gpu->frames[slot].image_available;
    const uint64_t t0 = hwsi_now_ns();
    const VkResult result =
        vkAcquireNextImageKHR(gpu->device, gpu->swapchain, UINT64_MAX, sem, VK_NULL_HANDLE, image);
    local->acquire_ns = hwsi_now_ns() - t0;
    if (result == VK_SUCCESS) {
        return FrameStatus::Ok;
    }
    if (result == VK_SUBOPTIMAL_KHR) {
        return FrameStatus::Ok;
    }
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        return recover_swapchain(gpu, opt);
    }
    std::fprintf(stderr, "hedgehogwsi-bench: vkAcquireNextImageKHR (%d)\n", static_cast<int>(result));
    return FrameStatus::Fail;
}

bool wait_image_fence(Gpu *gpu, uint32_t image, VkFence slot_fence) {
    if (image >= gpu->image_fences.size()) {
        return false;
    }
    VkFence in_flight = gpu->image_fences[image];
    if (in_flight == VK_NULL_HANDLE) {
        return true;
    }
    if (in_flight == slot_fence) {
        return true;
    }
    return vk_check(vkWaitForFences(gpu->device, 1, &in_flight, VK_TRUE, UINT64_MAX), "vkWaitForFences(image)");
}

bool submit_timed(Gpu *gpu, uint32_t slot, uint32_t image, FrameTimings *local) {
    VkSemaphore wait_sem = gpu->frames[slot].image_available;
    VkSemaphore signal_sem = gpu->render_finished[image];
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkCommandBuffer cmd = gpu->frames[slot].cmd;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &wait_sem;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &signal_sem;
    const uint64_t t0 = hwsi_now_ns();
    const VkResult result = vkQueueSubmit(gpu->queue, 1, &si, gpu->frames[slot].fence);
    local->submit_ns = hwsi_now_ns() - t0;
    return vk_check(result, "vkQueueSubmit");
}

FrameStatus present_timed(Gpu *gpu, const Options &opt, uint32_t image, FrameTimings *local) {
    VkSemaphore wait_sem = gpu->render_finished[image];
    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &wait_sem;
    pi.swapchainCount = 1;
    pi.pSwapchains = &gpu->swapchain;
    pi.pImageIndices = &image;
    ++gpu->present_calls;
#ifdef VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME
    VkPresentTimeGOOGLE time{};
    VkPresentTimesInfoGOOGLE times{};
    if (gpu->present_calls > UINT32_MAX) {
        gpu->display.supported = false;
    }
    if (gpu->display.supported) {
        time.presentID = static_cast<uint32_t>(gpu->present_calls);
        time.desiredPresentTime = 0; // Collect feedback without scheduling the present.
        times.sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE;
        times.swapchainCount = pi.swapchainCount;
        times.pTimes = &time;
        pi.pNext = &times;
    }
#endif
    const uint64_t t0 = hwsi_now_ns();
    const VkResult result = vkQueuePresentKHR(gpu->queue, &pi);
    local->present_ns = hwsi_now_ns() - t0;
    if (result == VK_SUCCESS) {
        return FrameStatus::Ok;
    }
    if (result == VK_SUBOPTIMAL_KHR) {
        return recover_swapchain(gpu, opt);
    }
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        return recover_swapchain(gpu, opt);
    }
    std::fprintf(stderr, "hedgehogwsi-bench: vkQueuePresentKHR (%d)\n", static_cast<int>(result));
    return FrameStatus::Fail;
}

FrameStatus submit_and_present(Gpu *gpu, const Options &opt, uint64_t origin, uint32_t slot, uint32_t image,
                               FrameTimings *local) {
    if (!wait_image_fence(gpu, image, gpu->frames[slot].fence)) {
        return FrameStatus::Fail;
    }
    gpu->image_fences[image] = gpu->frames[slot].fence;
    if (!reset_slot(gpu, slot)) {
        return FrameStatus::Fail;
    }
    const float time_s = static_cast<float>(static_cast<double>(hwsi_now_ns() - origin) / 1.0e9);
    const uint64_t rec0 = hwsi_now_ns();
    if (!record_color(gpu, gpu->frames[slot].cmd, gpu->framebuffers[image], time_s, opt.fill_scale)) {
        return FrameStatus::Fail;
    }
    local->cpu_build_ns = hwsi_now_ns() - rec0;
    if (!submit_timed(gpu, slot, image, local)) {
        return FrameStatus::Fail;
    }
    return present_timed(gpu, opt, image, local);
}

FrameStatus after_acquire(Gpu *gpu, const Options &opt, BenchMode mode, uint64_t origin, uint64_t t0, uint32_t slot,
                          uint32_t image, FrameTimings *local, FrameTimings *out) {
    bool quit = false;
    if (mode == BenchMode::VsyncAcquireFirst) {
        if (!poll_input(&quit)) {
            return FrameStatus::Fail;
        }
        if (quit) {
            return finish_stopped(local, t0, out);
        }
    }
    const FrameStatus submitted = submit_and_present(gpu, opt, origin, slot, image, local);
    if (submitted != FrameStatus::Ok) {
        return submitted;
    }
    local->frame_ns = hwsi_now_ns() - t0;
    observe_pacer(gpu, mode, *local, gpu->frame_index);
    gpu->frame_index += 1;
    *out = *local;
    return FrameStatus::Ok;
}

FrameStatus frame_wsi(Gpu *gpu, const Options &opt, BenchMode mode, uint64_t origin, FrameTimings *out) {
    FrameTimings local{};
    const uint64_t t0 = hwsi_now_ns();
    bool quit = false;
    if (!prepare_input(gpu, mode, &local, &quit)) {
        return FrameStatus::Fail;
    }
    if (quit) {
        return finish_stopped(&local, t0, out);
    }
    const uint32_t slot = static_cast<uint32_t>(gpu->frame_index % gpu->frames.size());
    if (!wait_slot_fence(gpu, slot)) {
        return FrameStatus::Fail;
    }
    uint32_t image = 0;
    const FrameStatus acquired = acquire_image(gpu, opt, slot, &image, &local);
    if (acquired != FrameStatus::Ok) {
        return acquired;
    }
    return after_acquire(gpu, opt, mode, origin, t0, slot, image, &local, out);
}

FrameStatus dispatch_frame(Gpu *gpu, const Options &opt, BenchMode mode, uint64_t origin, FrameTimings *out) {
    if (mode == BenchMode::Offscreen) {
        return frame_offscreen(gpu, opt, origin, out);
    }
    return frame_wsi(gpu, opt, mode, origin, out);
}

void acc_add(Acc *acc, const FrameTimings &timings) {
    acc->frame_ms.push_back(static_cast<double>(timings.frame_ns) / 1.0e6);
    acc->acquire_ms += static_cast<double>(timings.acquire_ns) / 1.0e6;
    acc->submit_ms += static_cast<double>(timings.submit_ns) / 1.0e6;
    acc->present_ms += static_cast<double>(timings.present_ns) / 1.0e6;
    acc->jit_ms += static_cast<double>(timings.jit_ns) / 1.0e6;
}

uint64_t seconds_to_ns(double seconds) {
    if (!(seconds > 0.0)) {
        return 0;
    }
    const double ns = seconds * 1.0e9;
    if (ns >= static_cast<double>(UINT64_MAX)) {
        return UINT64_MAX;
    }
    return static_cast<uint64_t>(ns);
}

FrameStatus warmup_frames(Gpu *gpu, const Options &opt, BenchMode mode, uint64_t origin) {
    if (!(opt.warmup > 0.0)) {
        return FrameStatus::Ok;
    }
    const uint64_t budget = seconds_to_ns(opt.warmup);
    const uint64_t start = hwsi_now_ns();
    while (hwsi_now_ns() - start < budget) {
        FrameTimings timings{};
        const FrameStatus status = dispatch_frame(gpu, opt, mode, origin, &timings);
        if (status == FrameStatus::Fail) {
            return FrameStatus::Fail;
        }
        if (status == FrameStatus::Stop) {
            return FrameStatus::Stop;
        }
    }
    return FrameStatus::Ok;
}

bool measure_frames(Gpu *gpu, const Options &opt, BenchMode mode, uint64_t origin, Acc *acc) {
    // Drain warmup history before starting the measurement clock.
    finish_display_segment(gpu);
    const uint64_t warmup_calls = gpu->present_calls;
    const uint64_t budget = seconds_to_ns(opt.seconds);
    const uint64_t start = hwsi_now_ns();
    for (;;) {
        FrameTimings timings{};
        const FrameStatus status = dispatch_frame(gpu, opt, mode, origin, &timings);
        if (status == FrameStatus::Fail) {
            return false;
        }
        if (status == FrameStatus::Stop) {
            break;
        }
        if (status == FrameStatus::Ok) {
            acc_add(acc, timings);
            if (gpu->display.supported) {
                gpu->display.actual_ns.push_back(0);
                if (gpu->display.actual_ns.size() % 16 == 0) {
                    poll_display_timing(gpu);
                }
            }
        }
        if (hwsi_now_ns() - start >= budget) {
            break;
        }
    }
    acc->present_calls = gpu->present_calls - warmup_calls;
    if (!acc->frame_ms.empty()) {
        return true;
    }
    std::fprintf(stderr, "hedgehogwsi-bench: no measured frames\n");
    return false;
}

double average_fps(const std::vector<double> &frame_ms) {
    double sum = 0.0;
    for (size_t i = 0; i < frame_ms.size(); ++i) {
        sum += frame_ms[i];
    }
    if (!(sum > 0.0)) {
        return 0.0;
    }
    return 1000.0 * static_cast<double>(frame_ms.size()) / sum;
}

double percentile_sorted(const std::vector<double> &sorted, double pct) {
    const size_t count = sorted.size();
    if (count == 0) {
        return 0.0;
    }
    if (count == 1) {
        return sorted[0];
    }
    const double rank = (pct / 100.0) * static_cast<double>(count - 1);
    size_t index = static_cast<size_t>(rank + 0.5);
    if (index >= count) {
        index = count - 1;
    }
    return sorted[index];
}

double low1_fps_from_sorted(const std::vector<double> &sorted) {
    const size_t count = sorted.size();
    if (count == 0) {
        return 0.0;
    }
    size_t tail = static_cast<size_t>(std::ceil(static_cast<double>(count) * 0.01));
    if (tail < 1) {
        tail = 1;
    }
    if (tail > count) {
        tail = count;
    }
    double sum = 0.0;
    const size_t begin = count - tail;
    for (size_t i = begin; i < count; ++i) {
        sum += sorted[i];
    }
    const double mean = sum / static_cast<double>(tail);
    if (!(mean > 0.0)) {
        return 0.0;
    }
    return 1000.0 / mean;
}

void summarize_display(const DisplayTiming &display, Summary *summary) {
    if (!display.supported) {
        return;
    }
    summary->display_timing_supported = true;
    summary->refresh_hz = display.refresh_hz;
    summary->displayed_frames = display.displayed_frames;
    if (summary->frames > display.displayed_frames) {
        summary->unshown_or_dropped_frames = summary->frames - display.displayed_frames;
    }
    if (display.intervals_ms.empty()) {
        return;
    }
    std::vector<double> sorted = display.intervals_ms;
    std::sort(sorted.begin(), sorted.end());
    summary->displayed_fps = average_fps(sorted);
    summary->displayed_interval_mean_ms = 1000.0 / summary->displayed_fps;
    summary->displayed_interval_p50_ms = percentile_sorted(sorted, 50.0);
    summary->displayed_interval_p95_ms = percentile_sorted(sorted, 95.0);
    summary->displayed_interval_p99_ms = percentile_sorted(sorted, 99.0);
    summary->displayed_interval_max_ms = sorted.back();
}

Summary summarize(const Acc &acc, const DisplayTiming &display) {
    Summary summary{};
    summary.frames = acc.frame_ms.size();
    summary.present_calls = acc.present_calls;
    if (summary.frames == 0) {
        return summary;
    }
    const double count = static_cast<double>(summary.frames);
    std::vector<double> sorted = acc.frame_ms;
    std::sort(sorted.begin(), sorted.end());
    summary.fps = average_fps(sorted);
    summary.low1_fps = low1_fps_from_sorted(sorted);
    summary.p50_ms = percentile_sorted(sorted, 50.0);
    summary.p95_ms = percentile_sorted(sorted, 95.0);
    summary.p99_ms = percentile_sorted(sorted, 99.0);
    summary.max_ms = sorted.back();
    summary.acquire_mean_ms = acc.acquire_ms / count;
    summary.submit_mean_ms = acc.submit_ms / count;
    summary.present_mean_ms = acc.present_ms / count;
    summary.jit_sleep_mean_ms = acc.jit_ms / count;
    summarize_display(display, &summary);
    return summary;
}

void print_summary(const Options &opt, const Gpu *gpu, const Summary &summary) {
    std::printf(
        "mode=%s frames=%llu fps=%.3f low1_fps=%.3f p50_ms=%.3f p95_ms=%.3f p99_ms=%.3f "
        "max_ms=%.3f acquire_mean_ms=%.3f submit_mean_ms=%.3f present_mean_ms=%.3f "
        "jit_sleep_mean_ms=%.3f present_calls=%llu submit_fps=%.3f display_timing_supported=%s "
        "refresh_hz=%.3f displayed_frames=%llu unshown_or_dropped_frames=%llu displayed_fps=%.3f "
        "displayed_interval_mean_ms=%.3f displayed_interval_p50_ms=%.3f displayed_interval_p95_ms=%.3f "
        "displayed_interval_p99_ms=%.3f displayed_interval_max_ms=%.3f device=%s driver=%s\n",
        opt.mode, static_cast<unsigned long long>(summary.frames), summary.fps, summary.low1_fps, summary.p50_ms,
        summary.p95_ms, summary.p99_ms, summary.max_ms, summary.acquire_mean_ms, summary.submit_mean_ms,
        summary.present_mean_ms, summary.jit_sleep_mean_ms, static_cast<unsigned long long>(summary.present_calls),
        summary.fps, summary.display_timing_supported ? "true" : "false", summary.refresh_hz,
        static_cast<unsigned long long>(summary.displayed_frames),
        static_cast<unsigned long long>(summary.unshown_or_dropped_frames), summary.displayed_fps,
        summary.displayed_interval_mean_ms, summary.displayed_interval_p50_ms, summary.displayed_interval_p95_ms,
        summary.displayed_interval_p99_ms, summary.displayed_interval_max_ms, gpu->device_name, gpu->driver_name);
}

void fprint_json_string(FILE *file, const char *text) {
    std::fputc('"', file);
    const unsigned char *cursor = reinterpret_cast<const unsigned char *>(text != nullptr ? text : "");
    for (; *cursor != 0; ++cursor) {
        const unsigned char c = *cursor;
        if (c == '\\' || c == '"') {
            std::fputc('\\', file);
            std::fputc(static_cast<int>(c), file);
        } else if (c < 0x20) {
            std::fprintf(file, "\\u%04x", c);
        } else {
            std::fputc(static_cast<int>(c), file);
        }
    }
    std::fputc('"', file);
}

void write_num(FILE *file, const char *key, double value) {
    std::fprintf(file, "  \"%s\": %.6f,\n", key, value);
}

void write_u64(FILE *file, const char *key, uint64_t value) {
    std::fprintf(file, "  \"%s\": %llu,\n", key, static_cast<unsigned long long>(value));
}

void write_str(FILE *file, const char *key, const char *value, bool comma) {
    std::fprintf(file, "  \"%s\": ", key);
    fprint_json_string(file, value);
    if (comma) {
        std::fputs(",\n", file);
        return;
    }
    std::fputc('\n', file);
}

void ensure_parent_dir(const char *path) {
    if (path == nullptr || path[0] == '\0') {
        return;
    }
    const std::filesystem::path parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
    }
}

bool write_json(const char *path, const Options &opt, const Gpu *gpu, const Summary &summary) {
    ensure_parent_dir(path);
    FILE *file = std::fopen(path, "w");
    if (file == nullptr) {
        std::fprintf(stderr, "hedgehogwsi-bench: cannot write %s\n", path);
        return false;
    }
    std::fputs("{\n", file);
    write_num(file, "fps", summary.fps);
    write_num(file, "low1_fps", summary.low1_fps);
    write_num(file, "p50_ms", summary.p50_ms);
    write_num(file, "p95_ms", summary.p95_ms);
    write_num(file, "p99_ms", summary.p99_ms);
    write_num(file, "max_ms", summary.max_ms);
    write_num(file, "acquire_mean_ms", summary.acquire_mean_ms);
    write_num(file, "submit_mean_ms", summary.submit_mean_ms);
    write_num(file, "present_mean_ms", summary.present_mean_ms);
    write_num(file, "jit_sleep_mean_ms", summary.jit_sleep_mean_ms);
    write_u64(file, "frames", summary.frames);
    write_u64(file, "present_calls", summary.present_calls);
    write_num(file, "submit_fps", summary.fps);
    std::fprintf(file, "  \"display_timing_supported\": %s,\n", summary.display_timing_supported ? "true" : "false");
    write_num(file, "refresh_hz", summary.refresh_hz);
    write_u64(file, "displayed_frames", summary.displayed_frames);
    write_u64(file, "unshown_or_dropped_frames", summary.unshown_or_dropped_frames);
    write_num(file, "displayed_fps", summary.displayed_fps);
    write_num(file, "displayed_interval_mean_ms", summary.displayed_interval_mean_ms);
    write_num(file, "displayed_interval_p50_ms", summary.displayed_interval_p50_ms);
    write_num(file, "displayed_interval_p95_ms", summary.displayed_interval_p95_ms);
    write_num(file, "displayed_interval_p99_ms", summary.displayed_interval_p99_ms);
    write_num(file, "displayed_interval_max_ms", summary.displayed_interval_max_ms);
    write_str(file, "device_name", gpu->device_name, true);
    write_str(file, "driver_name", gpu->driver_name, true);
    write_str(file, "mode", opt.mode, false);
    std::fputs("}\n", file);
    const int ferr = std::ferror(file);
    const int closed = std::fclose(file);
    if (ferr != 0) {
        return false;
    }
    return closed == 0;
}

bool emit_results(const Options &opt, const Gpu *gpu, const Acc &acc) {
    const Summary summary = summarize(acc, gpu->display);
    print_summary(opt, gpu, summary);
    if (opt.json_path == nullptr) {
        return true;
    }
    return write_json(opt.json_path, opt, gpu, summary);
}

bool run_bench(Gpu *gpu, const Options &opt, BenchMode mode) {
    bool ready = false;
    if (mode == BenchMode::Offscreen) {
        ready = init_offscreen(gpu, opt);
    } else {
        ready = init_wsi(gpu, opt, mode);
    }
    if (!ready) {
        return false;
    }
    const uint64_t origin = hwsi_now_ns();
    const FrameStatus warmup = warmup_frames(gpu, opt, mode, origin);
    if (warmup == FrameStatus::Fail) {
        return false;
    }
    if (warmup == FrameStatus::Stop) {
        return true;
    }
    Acc acc;
    if (!measure_frames(gpu, opt, mode, origin, &acc)) {
        return false;
    }
    drain_display_timing(gpu);
    return emit_results(opt, gpu, acc);
}

} // namespace

int main(int argc, char **argv) {
    Options opt;
    const int parsed = parse_cli(argc, argv, &opt);
    if (parsed > 0) {
        print_usage(stdout);
        return 0;
    }
    if (parsed < 0) {
        print_usage(stderr);
        return 2;
    }
    BenchMode mode = BenchMode::Offscreen;
    mode_from_string(opt.mode, &mode);
    Gpu gpu;
    const bool ok = run_bench(&gpu, opt, mode);
    hwsi_qos_end_latency_critical(gpu.qos_token);
    gpu.qos_token = nullptr;
    destroy_gpu(&gpu);
    if (ok) {
        return 0;
    }
    return 1;
}
