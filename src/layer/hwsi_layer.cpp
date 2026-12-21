#include "layer/hwsi_layer_dispatch.hpp"

#include <cstddef>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#define HWSI_LAYER_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define HWSI_LAYER_EXPORT __attribute__((visibility("default")))
#else
#define HWSI_LAYER_EXPORT
#endif

extern "C" {
HWSI_LAYER_EXPORT VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *pVersionStruct);
HWSI_LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr(VkInstance instance, const char *pName);
HWSI_LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetDeviceProcAddr(VkDevice device, const char *pName);
HWSI_LAYER_EXPORT VKAPI_ATTR VkResult VKAPI_CALL
hwsi_layer_NegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *pVersionStruct);
HWSI_LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
hwsi_layer_GetInstanceProcAddr(VkInstance instance, const char *pName);
HWSI_LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
hwsi_layer_GetDeviceProcAddr(VkDevice device, const char *pName);
}

namespace {

struct InstanceData {
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr next_gipa = nullptr;
    PFN_vkDestroyInstance destroy_instance = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties enum_device_extensions = nullptr;
    PFN_vkEnumeratePhysicalDevices enum_physical_devices = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 get_physical_device_features2 = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2KHR get_physical_device_features2_khr = nullptr;
};

struct DeviceData {
    VkDevice device = VK_NULL_HANDLE;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr next_gdpa = nullptr;
    PFN_vkDestroyDevice destroy_device = nullptr;
    PFN_vkGetDeviceQueue get_device_queue = nullptr;
    PFN_vkGetDeviceQueue2 get_device_queue2 = nullptr;
    PFN_vkCreateSwapchainKHR create_swapchain = nullptr;
    PFN_vkDestroySwapchainKHR destroy_swapchain = nullptr;
    PFN_vkAcquireNextImageKHR acquire = nullptr;
    PFN_vkAcquireNextImage2KHR acquire2 = nullptr;
    PFN_vkCreateGraphicsPipelines create_graphics_pipelines = nullptr;
    PFN_vkCreateComputePipelines create_compute_pipelines = nullptr;
    PFN_vkQueueSubmit queue_submit = nullptr;
    PFN_vkQueueSubmit2 queue_submit2 = nullptr;
    PFN_vkQueuePresentKHR queue_present = nullptr;
    bool anti_lag_enabled = false;
    bool pacing_enabled = false;
    hwsi_layer::PacerSession session;
};

struct SwapchainRecord {
    DeviceData *device = nullptr;
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    hwsi_layer::PresentPace pace = hwsi_layer::PresentPace::Other;
};

struct ProcEntry {
    const char *name;
    PFN_vkVoidFunction fn;
};

struct DeviceLinkFns {
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
};

std::shared_mutex g_instance_mu;
std::unordered_map<void *, std::shared_ptr<InstanceData>> g_instances;
std::shared_mutex g_device_mu;
std::unordered_map<void *, std::shared_ptr<DeviceData>> g_devices;
std::mutex g_swapchain_mu;
std::unordered_map<VkSwapchainKHR, SwapchainRecord> g_swapchains;

std::uint64_t elapsed_since(std::uint64_t start_ns) {
    const std::uint64_t now = hwsi_now_ns();
    if (now < start_ns) {
        return 0;
    }
    return now - start_ns;
}

PFN_vkVoidFunction find_named(const ProcEntry *table, std::size_t count, const char *name) {
    for (std::size_t i = 0; i < count; ++i) {
        if (std::strcmp(table[i].name, name) == 0) {
            return table[i].fn;
        }
    }
    return nullptr;
}

bool is_anti_lag_name(const char *name) {
    return name != nullptr && std::strcmp(name, VK_AMD_ANTI_LAG_EXTENSION_NAME) == 0;
}

bool is_our_layer_name(const char *name) {
    return name != nullptr && std::strcmp(name, hwsi_layer::kLayerName) == 0;
}

VkExtensionProperties anti_lag_properties() {
    VkExtensionProperties prop{};
    const char *name = VK_AMD_ANTI_LAG_EXTENSION_NAME;
    std::size_t index = 0;
    while (name[index] != '\0' && index + 1 < VK_MAX_EXTENSION_NAME_SIZE) {
        prop.extensionName[index] = name[index];
        ++index;
    }
    prop.specVersion = VK_AMD_ANTI_LAG_SPEC_VERSION;
    return prop;
}

bool list_has_anti_lag(const std::vector<VkExtensionProperties> &props) {
    for (const VkExtensionProperties &prop : props) {
        if (is_anti_lag_name(prop.extensionName)) {
            return true;
        }
    }
    return false;
}

void append_anti_lag_if_missing(std::vector<VkExtensionProperties> &props) {
    if (list_has_anti_lag(props)) {
        return;
    }
    props.push_back(anti_lag_properties());
}

VkResult write_extension_list(std::uint32_t *pCount,
                              VkExtensionProperties *pProps,
                              const std::vector<VkExtensionProperties> &props) {
    if (pCount == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pProps == nullptr) {
        *pCount = static_cast<std::uint32_t>(props.size());
        return VK_SUCCESS;
    }
    const std::uint32_t capacity = *pCount;
    const std::uint32_t total = static_cast<std::uint32_t>(props.size());
    const std::uint32_t count = capacity < total ? capacity : total;
    for (std::uint32_t i = 0; i < count; ++i) {
        pProps[i] = props[i];
    }
    *pCount = count;
    if (count < total) {
        return VK_INCOMPLETE;
    }
    return VK_SUCCESS;
}

VkResult enum_only_anti_lag(std::uint32_t *pCount, VkExtensionProperties *pProps) {
    std::vector<VkExtensionProperties> props;
    props.push_back(anti_lag_properties());
    return write_extension_list(pCount, pProps, props);
}

std::shared_ptr<InstanceData> find_instance(const void *object) {
    void *key = hwsi_layer::dispatch_key(object);
    if (key == nullptr) {
        return nullptr;
    }
    std::shared_lock<std::shared_mutex> lock(g_instance_mu);
    const auto it = g_instances.find(key);
    if (it == g_instances.end()) {
        return nullptr;
    }
    return it->second;
}

void remember_instance_object(const std::shared_ptr<InstanceData> &data, const void *object) {
    void *key = hwsi_layer::dispatch_key(object);
    if (key == nullptr || !data) {
        return;
    }
    std::unique_lock<std::shared_mutex> lock(g_instance_mu);
    g_instances[key] = data;
}

std::shared_ptr<InstanceData> take_instance(VkInstance instance) {
    void *key = hwsi_layer::dispatch_key(instance);
    std::unique_lock<std::shared_mutex> lock(g_instance_mu);
    const auto it = g_instances.find(key);
    if (it == g_instances.end()) {
        return nullptr;
    }
    std::shared_ptr<InstanceData> data = it->second;
    for (auto iter = g_instances.begin(); iter != g_instances.end();) {
        if (iter->second == data) {
            iter = g_instances.erase(iter);
        } else {
            ++iter;
        }
    }
    return data;
}

std::shared_ptr<DeviceData> find_device(const void *object) {
    void *key = hwsi_layer::dispatch_key(object);
    if (key == nullptr) {
        return nullptr;
    }
    std::shared_lock<std::shared_mutex> lock(g_device_mu);
    const auto it = g_devices.find(key);
    if (it == g_devices.end()) {
        return nullptr;
    }
    return it->second;
}

void remember_device_object(const std::shared_ptr<DeviceData> &data, const void *object) {
    void *key = hwsi_layer::dispatch_key(object);
    if (key == nullptr || !data) {
        return;
    }
    std::unique_lock<std::shared_mutex> lock(g_device_mu);
    g_devices[key] = data;
}

std::shared_ptr<DeviceData> take_device(VkDevice device) {
    void *key = hwsi_layer::dispatch_key(device);
    std::unique_lock<std::shared_mutex> lock(g_device_mu);
    const auto it = g_devices.find(key);
    if (it == g_devices.end()) {
        return nullptr;
    }
    std::shared_ptr<DeviceData> data = it->second;
    for (auto iter = g_devices.begin(); iter != g_devices.end();) {
        if (iter->second == data) {
            iter = g_devices.erase(iter);
        } else {
            ++iter;
        }
    }
    return data;
}

bool instance_link_node(const VkBaseInStructure *node) {
    if (node == nullptr || node->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO) {
        return false;
    }
    const auto *info = reinterpret_cast<const VkLayerInstanceCreateInfo *>(node);
    return info->function == VK_LAYER_LINK_INFO;
}

bool device_link_node(const VkBaseInStructure *node) {
    if (node == nullptr || node->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO) {
        return false;
    }
    const auto *info = reinterpret_cast<const VkLayerDeviceCreateInfo *>(node);
    return info->function == VK_LAYER_LINK_INFO;
}

VkLayerInstanceCreateInfo *find_instance_link(const void *p_next) {
    const auto *node = reinterpret_cast<const VkBaseInStructure *>(p_next);
    while (node != nullptr) {
        if (instance_link_node(node)) {
            return reinterpret_cast<VkLayerInstanceCreateInfo *>(const_cast<VkBaseInStructure *>(node));
        }
        node = node->pNext;
    }
    return nullptr;
}

VkLayerDeviceCreateInfo *find_device_link(const void *p_next) {
    const auto *node = reinterpret_cast<const VkBaseInStructure *>(p_next);
    while (node != nullptr) {
        if (device_link_node(node)) {
            return reinterpret_cast<VkLayerDeviceCreateInfo *>(const_cast<VkBaseInStructure *>(node));
        }
        node = node->pNext;
    }
    return nullptr;
}

bool advance_device_link(const VkDeviceCreateInfo *create_info, DeviceLinkFns &out) {
    if (create_info == nullptr) {
        return false;
    }
    VkLayerDeviceCreateInfo *link = find_device_link(create_info->pNext);
    if (link == nullptr || link->u.pLayerInfo == nullptr) {
        return false;
    }
    out.gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    out.gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    return out.gipa != nullptr && out.gdpa != nullptr;
}

bool load_instance_functions(InstanceData &data, VkInstance instance) {
    if (data.next_gipa == nullptr) {
        return false;
    }
    data.destroy_instance = reinterpret_cast<PFN_vkDestroyInstance>(data.next_gipa(instance, "vkDestroyInstance"));
    data.enum_device_extensions = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        data.next_gipa(instance, "vkEnumerateDeviceExtensionProperties"));
    data.enum_physical_devices =
        reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(data.next_gipa(instance, "vkEnumeratePhysicalDevices"));
    data.get_physical_device_features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
        data.next_gipa(instance, "vkGetPhysicalDeviceFeatures2"));
    data.get_physical_device_features2_khr = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2KHR>(
        data.next_gipa(instance, "vkGetPhysicalDeviceFeatures2KHR"));
    return data.destroy_instance != nullptr && data.enum_device_extensions != nullptr;
}

bool load_device_functions(DeviceData &data, VkDevice device) {
    if (data.next_gdpa == nullptr) {
        return false;
    }
    data.destroy_device = reinterpret_cast<PFN_vkDestroyDevice>(data.next_gdpa(device, "vkDestroyDevice"));
    data.get_device_queue = reinterpret_cast<PFN_vkGetDeviceQueue>(data.next_gdpa(device, "vkGetDeviceQueue"));
    data.get_device_queue2 = reinterpret_cast<PFN_vkGetDeviceQueue2>(data.next_gdpa(device, "vkGetDeviceQueue2"));
    data.create_swapchain =
        reinterpret_cast<PFN_vkCreateSwapchainKHR>(data.next_gdpa(device, "vkCreateSwapchainKHR"));
    data.destroy_swapchain =
        reinterpret_cast<PFN_vkDestroySwapchainKHR>(data.next_gdpa(device, "vkDestroySwapchainKHR"));
    data.acquire = reinterpret_cast<PFN_vkAcquireNextImageKHR>(data.next_gdpa(device, "vkAcquireNextImageKHR"));
    data.acquire2 = reinterpret_cast<PFN_vkAcquireNextImage2KHR>(data.next_gdpa(device, "vkAcquireNextImage2KHR"));
    data.create_graphics_pipelines =
        reinterpret_cast<PFN_vkCreateGraphicsPipelines>(data.next_gdpa(device, "vkCreateGraphicsPipelines"));
    data.create_compute_pipelines =
        reinterpret_cast<PFN_vkCreateComputePipelines>(data.next_gdpa(device, "vkCreateComputePipelines"));
    data.queue_submit = reinterpret_cast<PFN_vkQueueSubmit>(data.next_gdpa(device, "vkQueueSubmit"));
    data.queue_submit2 = reinterpret_cast<PFN_vkQueueSubmit2>(data.next_gdpa(device, "vkQueueSubmit2"));
    data.queue_present = reinterpret_cast<PFN_vkQueuePresentKHR>(data.next_gdpa(device, "vkQueuePresentKHR"));
    return data.destroy_device != nullptr && data.get_device_queue != nullptr && data.queue_submit != nullptr;
}

void destroy_with(PFN_vkDestroyInstance destroy, VkInstance instance, const VkAllocationCallbacks *allocator) {
    if (destroy != nullptr && instance != VK_NULL_HANDLE) {
        destroy(instance, allocator);
    }
}

void destroy_with(PFN_vkDestroyDevice destroy, VkDevice device, const VkAllocationCallbacks *allocator) {
    if (destroy != nullptr && device != VK_NULL_HANDLE) {
        destroy(device, allocator);
    }
}

VkBaseOutStructure *mutable_base(const VkBaseInStructure *node) {
    return reinterpret_cast<VkBaseOutStructure *>(const_cast<VkBaseInStructure *>(node));
}

struct AntiLagBypass {
    const void *head = nullptr;
    VkBaseOutStructure *predecessor = nullptr;
    VkBaseOutStructure *original_next = nullptr;
};

AntiLagBypass bypass_anti_lag_feature(const void *chain) {
    AntiLagBypass bypass{};
    bypass.head = chain;
    const auto *node = reinterpret_cast<const VkBaseInStructure *>(chain);
    const VkBaseInStructure *previous = nullptr;
    while (node != nullptr) {
        if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD) {
            if (previous == nullptr) {
                bypass.head = node->pNext;
            } else {
                bypass.predecessor = mutable_base(previous);
                bypass.original_next = bypass.predecessor->pNext;
                bypass.predecessor->pNext = mutable_base(node->pNext);
            }
            return bypass;
        }
        previous = node;
        node = node->pNext;
    }
    return bypass;
}

void restore_anti_lag_bypass(AntiLagBypass &bypass) {
    if (bypass.predecessor != nullptr) {
        bypass.predecessor->pNext = bypass.original_next;
    }
    bypass.predecessor = nullptr;
    bypass.original_next = nullptr;
}

void enable_anti_lag_feature(void *chain) {
    auto *node = reinterpret_cast<VkBaseOutStructure *>(chain);
    while (node != nullptr) {
        if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD) {
            reinterpret_cast<VkPhysicalDeviceAntiLagFeaturesAMD *>(node)->antiLag = VK_TRUE;
            return;
        }
        node = node->pNext;
    }
}

bool has_enabled_extension(const VkDeviceCreateInfo *create_info, const char *extension_name) {
    if (create_info == nullptr || create_info->ppEnabledExtensionNames == nullptr) {
        return false;
    }
    for (std::uint32_t i = 0; i < create_info->enabledExtensionCount; ++i) {
        if (std::strcmp(create_info->ppEnabledExtensionNames[i], extension_name) == 0) {
            return true;
        }
    }
    return false;
}

bool feeds_timing(VkResult result) {
    return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
}

void copy_filtered_extensions(const VkDeviceCreateInfo *create_info,
                              std::vector<const char *> &names,
                              bool &removed_anti_lag) {
    removed_anti_lag = false;
    names.clear();
    if (create_info == nullptr || create_info->ppEnabledExtensionNames == nullptr) {
        return;
    }
    names.reserve(create_info->enabledExtensionCount);
    for (std::uint32_t i = 0; i < create_info->enabledExtensionCount; ++i) {
        const char *name = create_info->ppEnabledExtensionNames[i];
        if (is_anti_lag_name(name)) {
            removed_anti_lag = true;
        } else {
            names.push_back(name);
        }
    }
}

VkResult invoke_create_device(PFN_vkCreateDevice create_device,
                              VkPhysicalDevice physical_device,
                              const VkDeviceCreateInfo *create_info,
                              const VkAllocationCallbacks *allocator,
                              VkDevice *out_device,
                              bool strip_anti_lag) {
    if (create_device == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!strip_anti_lag || create_info == nullptr) {
        return create_device(physical_device, create_info, allocator, out_device);
    }
    std::vector<const char *> names;
    bool removed_anti_lag = false;
    copy_filtered_extensions(create_info, names, removed_anti_lag);
    VkDeviceCreateInfo filtered = *create_info;
    if (removed_anti_lag) {
        filtered.enabledExtensionCount = static_cast<std::uint32_t>(names.size());
        filtered.ppEnabledExtensionNames = names.empty() ? nullptr : names.data();
    }
    AntiLagBypass bypass = bypass_anti_lag_feature(filtered.pNext);
    filtered.pNext = bypass.head;
    const VkResult result = create_device(physical_device, &filtered, allocator, out_device);
    restore_anti_lag_bypass(bypass);
    return result;
}

bool query_device_extensions(InstanceData &instance,
                             VkPhysicalDevice physical_device,
                             const char *layer_name,
                             std::vector<VkExtensionProperties> &out,
                             VkResult &result) {
    std::uint32_t count = 0;
    result = instance.enum_device_extensions(physical_device, layer_name, &count, nullptr);
    if (result != VK_SUCCESS) {
        return false;
    }
    out.assign(count, VkExtensionProperties{});
    if (count == 0) {
        return true;
    }
    result = instance.enum_device_extensions(physical_device, layer_name, &count, out.data());
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        return false;
    }
    out.resize(count);
    return true;
}

bool enumeration_usable(VkResult result) {
    return result == VK_SUCCESS || result == VK_INCOMPLETE;
}

void remember_physical_devices(const std::shared_ptr<InstanceData> &instance,
                               const std::uint32_t *count,
                               VkPhysicalDevice *devices) {
    if (count == nullptr || devices == nullptr) {
        return;
    }
    for (std::uint32_t i = 0; i < *count; ++i) {
        remember_instance_object(instance, devices[i]);
    }
}

void remember_swapchain(DeviceData *device, VkSwapchainKHR swapchain, const VkSwapchainCreateInfoKHR *create_info) {
    if (device == nullptr || swapchain == VK_NULL_HANDLE) {
        return;
    }
    SwapchainRecord record;
    record.device = device;
    if (create_info != nullptr) {
        record.present_mode = create_info->presentMode;
    }
    record.pace = hwsi_layer::classify_present_mode(record.present_mode);
    {
        std::lock_guard<std::mutex> lock(g_swapchain_mu);
        g_swapchains[swapchain] = record;
    }
    device->session.set_present_mode(record.present_mode);
}

void forget_swapchain(VkSwapchainKHR swapchain) {
    std::lock_guard<std::mutex> lock(g_swapchain_mu);
    g_swapchains.erase(swapchain);
}

void forget_swapchains_for(DeviceData *device) {
    std::lock_guard<std::mutex> lock(g_swapchain_mu);
    for (auto it = g_swapchains.begin(); it != g_swapchains.end();) {
        if (it->second.device == device) {
            it = g_swapchains.erase(it);
        } else {
            ++it;
        }
    }
}

bool swapchain_is_fifo(VkSwapchainKHR swapchain) {
    std::lock_guard<std::mutex> lock(g_swapchain_mu);
    const auto it = g_swapchains.find(swapchain);
    if (it == g_swapchains.end()) {
        return false;
    }
    return it->second.pace == hwsi_layer::PresentPace::Fifo;
}

bool present_targets_fifo(const VkPresentInfoKHR *info) {
    if (info == nullptr || info->swapchainCount == 0 || info->pSwapchains == nullptr) {
        return false;
    }
    for (std::uint32_t i = 0; i < info->swapchainCount; ++i) {
        if (swapchain_is_fifo(info->pSwapchains[i])) {
            return true;
        }
    }
    return false;
}

VKAPI_ATTR VkResult VKAPI_CALL layer_create_instance(const VkInstanceCreateInfo *pCreateInfo,
                                                     const VkAllocationCallbacks *pAllocator,
                                                     VkInstance *pInstance) {
    if (pInstance == nullptr || pCreateInfo == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkLayerInstanceCreateInfo *link = find_instance_link(pCreateInfo->pNext);
    if (link == nullptr || link->u.pLayerInfo == nullptr ||
        link->u.pLayerInfo->pfnNextGetInstanceProcAddr == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    auto *next_create = reinterpret_cast<PFN_vkCreateInstance>(next_gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (next_create == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const VkResult result = next_create(pCreateInfo, pAllocator, pInstance);
    if (result != VK_SUCCESS) {
        return result;
    }

    auto data = std::make_shared<InstanceData>();
    data->instance = *pInstance;
    data->next_gipa = next_gipa;
    if (!load_instance_functions(*data, *pInstance)) {
        destroy_with(data->destroy_instance, *pInstance, pAllocator);
        *pInstance = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    remember_instance_object(data, *pInstance);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL layer_destroy_instance(VkInstance instance, const VkAllocationCallbacks *pAllocator) {
    std::shared_ptr<InstanceData> data = take_instance(instance);
    if (!data) {
        return;
    }
    destroy_with(data->destroy_instance, instance, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL layer_enum_physical_devices(VkInstance instance,
                                                           std::uint32_t *pPhysicalDeviceCount,
                                                           VkPhysicalDevice *pPhysicalDevices) {
    std::shared_ptr<InstanceData> data = find_instance(instance);
    if (!data || data->enum_physical_devices == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const VkResult result = data->enum_physical_devices(instance, pPhysicalDeviceCount, pPhysicalDevices);
    if (!enumeration_usable(result)) {
        return result;
    }
    remember_physical_devices(data, pPhysicalDeviceCount, pPhysicalDevices);
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL layer_enum_device_extensions(VkPhysicalDevice physicalDevice,
                                                            const char *pLayerName,
                                                            std::uint32_t *pPropertyCount,
                                                            VkExtensionProperties *pProperties) {
    if (is_our_layer_name(pLayerName)) {
        return enum_only_anti_lag(pPropertyCount, pProperties);
    }
    std::shared_ptr<InstanceData> data = find_instance(physicalDevice);
    if (!data || data->enum_device_extensions == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pLayerName != nullptr) {
        return data->enum_device_extensions(physicalDevice, pLayerName, pPropertyCount, pProperties);
    }
    std::vector<VkExtensionProperties> props;
    VkResult downstream = VK_SUCCESS;
    if (!query_device_extensions(*data, physicalDevice, nullptr, props, downstream)) {
        return downstream;
    }
    append_anti_lag_if_missing(props);
    return write_extension_list(pPropertyCount, pProperties, props);
}

void call_features2_downstream(InstanceData &data,
                               VkPhysicalDevice physical_device,
                               VkPhysicalDeviceFeatures2 *features,
                               bool prefer_khr) {
    if (prefer_khr && data.get_physical_device_features2_khr != nullptr) {
        data.get_physical_device_features2_khr(physical_device, features);
        return;
    }
    if (data.get_physical_device_features2 != nullptr) {
        data.get_physical_device_features2(physical_device, features);
        return;
    }
    if (data.get_physical_device_features2_khr != nullptr) {
        data.get_physical_device_features2_khr(physical_device, features);
    }
}

void layer_features2_impl(VkPhysicalDevice physical_device, VkPhysicalDeviceFeatures2 *features, bool prefer_khr) {
    if (features == nullptr) {
        return;
    }
    std::shared_ptr<InstanceData> data = find_instance(physical_device);
    if (!data) {
        return;
    }
    VkPhysicalDeviceFeatures2 downstream_features = *features;
    downstream_features.features = VkPhysicalDeviceFeatures{};
    AntiLagBypass bypass = bypass_anti_lag_feature(downstream_features.pNext);
    downstream_features.pNext = const_cast<void *>(bypass.head);
    call_features2_downstream(*data, physical_device, &downstream_features, prefer_khr);
    restore_anti_lag_bypass(bypass);
    features->features = downstream_features.features;
    enable_anti_lag_feature(features->pNext);
}

VKAPI_ATTR void VKAPI_CALL layer_get_physical_device_features2(VkPhysicalDevice physicalDevice,
                                                               VkPhysicalDeviceFeatures2 *pFeatures) {
    layer_features2_impl(physicalDevice, pFeatures, false);
}

VKAPI_ATTR void VKAPI_CALL layer_get_physical_device_features2_khr(VkPhysicalDevice physicalDevice,
                                                                   VkPhysicalDeviceFeatures2 *pFeatures) {
    layer_features2_impl(physicalDevice, pFeatures, true);
}

VKAPI_ATTR VkResult VKAPI_CALL layer_create_device(VkPhysicalDevice physicalDevice,
                                                   const VkDeviceCreateInfo *pCreateInfo,
                                                   const VkAllocationCallbacks *pAllocator,
                                                   VkDevice *pDevice) {
    if (pDevice == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::shared_ptr<InstanceData> instance = find_instance(physicalDevice);
    if (!instance) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    DeviceLinkFns link;
    if (!advance_device_link(pCreateInfo, link)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto *next_create_device =
        reinterpret_cast<PFN_vkCreateDevice>(link.gipa(instance->instance, "vkCreateDevice"));
    if (next_create_device == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const VkResult result =
        invoke_create_device(next_create_device, physicalDevice, pCreateInfo, pAllocator, pDevice, true);
    if (result != VK_SUCCESS) {
        return result;
    }
    const VkDevice device = *pDevice;

    auto data = std::make_shared<DeviceData>();
    data->device = device;
    data->instance = instance->instance;
    data->physical_device = physicalDevice;
    data->next_gdpa = link.gdpa;
    data->anti_lag_enabled = has_enabled_extension(pCreateInfo, VK_AMD_ANTI_LAG_EXTENSION_NAME);
    data->pacing_enabled = hwsi_layer::pacing_enabled();
    if (!load_device_functions(*data, device)) {
        destroy_with(data->destroy_device, device, pAllocator);
        *pDevice = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    remember_device_object(data, device);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL layer_destroy_device(VkDevice device, const VkAllocationCallbacks *pAllocator) {
    std::shared_ptr<DeviceData> data = take_device(device);
    if (!data) {
        return;
    }
    forget_swapchains_for(data.get());
    data->session.flush_telemetry_from_env();
    destroy_with(data->destroy_device, device, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL layer_get_device_queue(VkDevice device,
                                                  std::uint32_t queueFamilyIndex,
                                                  std::uint32_t queueIndex,
                                                  VkQueue *pQueue) {
    std::shared_ptr<DeviceData> data = find_device(device);
    if (!data || data->get_device_queue == nullptr || pQueue == nullptr) {
        return;
    }
    data->get_device_queue(device, queueFamilyIndex, queueIndex, pQueue);
    if (pQueue != nullptr && *pQueue != VK_NULL_HANDLE) {
        remember_device_object(data, *pQueue);
    }
}

VKAPI_ATTR void VKAPI_CALL layer_get_device_queue2(VkDevice device,
                                                   const VkDeviceQueueInfo2 *pQueueInfo,
                                                   VkQueue *pQueue) {
    std::shared_ptr<DeviceData> data = find_device(device);
    if (!data || data->get_device_queue2 == nullptr || pQueue == nullptr) {
        return;
    }
    data->get_device_queue2(device, pQueueInfo, pQueue);
    if (pQueue != nullptr && *pQueue != VK_NULL_HANDLE) {
        remember_device_object(data, *pQueue);
    }
}

bool records_pipeline_time(VkResult result) {
#if defined(VK_VERSION_1_3)
    if (result == VK_PIPELINE_COMPILE_REQUIRED) {
        return true;
    }
#elif defined(VK_EXT_pipeline_creation_cache_control)
    if (result == VK_PIPELINE_COMPILE_REQUIRED_EXT) {
        return true;
    }
#endif
    return result == VK_SUCCESS || result == VK_INCOMPLETE;
}

VKAPI_ATTR VkResult VKAPI_CALL layer_create_graphics_pipelines(
    VkDevice device, VkPipelineCache cache, std::uint32_t count, const VkGraphicsPipelineCreateInfo *infos,
    const VkAllocationCallbacks *allocator, VkPipeline *pipelines) {
    const auto data = find_device(device);
    if (!data || data->create_graphics_pipelines == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const auto started = hwsi_now_ns();
    const VkResult result = data->create_graphics_pipelines(device, cache, count, infos, allocator, pipelines);
    if (records_pipeline_time(result)) {
        data->session.note_pipeline_compile_ns(elapsed_since(started));
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL layer_create_compute_pipelines(
    VkDevice device, VkPipelineCache cache, std::uint32_t count, const VkComputePipelineCreateInfo *infos,
    const VkAllocationCallbacks *allocator, VkPipeline *pipelines) {
    const auto data = find_device(device);
    if (!data || data->create_compute_pipelines == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const auto started = hwsi_now_ns();
    const VkResult result = data->create_compute_pipelines(device, cache, count, infos, allocator, pipelines);
    if (records_pipeline_time(result)) {
        data->session.note_pipeline_compile_ns(elapsed_since(started));
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL layer_create_swapchain(VkDevice device,
                                                      const VkSwapchainCreateInfoKHR *pCreateInfo,
                                                      const VkAllocationCallbacks *pAllocator,
                                                      VkSwapchainKHR *pSwapchain) {
    std::shared_ptr<DeviceData> data = find_device(device);
    if (!data || data->create_swapchain == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const VkResult result = data->create_swapchain(device, pCreateInfo, pAllocator, pSwapchain);
    if (result != VK_SUCCESS || pSwapchain == nullptr || *pSwapchain == VK_NULL_HANDLE) {
        return result;
    }
    remember_swapchain(data.get(), *pSwapchain, pCreateInfo);
    return result;
}

VKAPI_ATTR void VKAPI_CALL layer_destroy_swapchain(VkDevice device,
                                                   VkSwapchainKHR swapchain,
                                                   const VkAllocationCallbacks *pAllocator) {
    std::shared_ptr<DeviceData> data = find_device(device);
    forget_swapchain(swapchain);
    if (data) {
        data->session.flush_telemetry_from_env();
    }
    if (data && data->destroy_swapchain != nullptr) {
        data->destroy_swapchain(device, swapchain, pAllocator);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL layer_acquire(VkDevice device,
                                             VkSwapchainKHR swapchain,
                                             std::uint64_t timeout,
                                             VkSemaphore semaphore,
                                             VkFence fence,
                                             std::uint32_t *pImageIndex) {
    std::shared_ptr<DeviceData> data = find_device(device);
    if (!data || data->acquire == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    data->session.maybe_acquire_pace();
    const std::uint64_t started = hwsi_now_ns();
    const VkResult result = data->acquire(device, swapchain, timeout, semaphore, fence, pImageIndex);
    if (feeds_timing(result)) {
        data->session.note_acquire_wait_ns(elapsed_since(started));
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL layer_acquire2(VkDevice device,
                                              const VkAcquireNextImageInfoKHR *pAcquireInfo,
                                              std::uint32_t *pImageIndex) {
    std::shared_ptr<DeviceData> data = find_device(device);
    if (!data || data->acquire2 == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    data->session.maybe_acquire_pace();
    const std::uint64_t started = hwsi_now_ns();
    const VkResult result = data->acquire2(device, pAcquireInfo, pImageIndex);
    if (feeds_timing(result)) {
        data->session.note_acquire_wait_ns(elapsed_since(started));
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL layer_queue_submit(VkQueue queue,
                                                  std::uint32_t submitCount,
                                                  const VkSubmitInfo *pSubmits,
                                                  VkFence fence) {
    std::shared_ptr<DeviceData> data = find_device(queue);
    if (!data || data->queue_submit == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const std::uint64_t started = hwsi_now_ns();
    const VkResult result = data->queue_submit(queue, submitCount, pSubmits, fence);
    if (feeds_timing(result)) {
        data->session.note_submit_block_ns(elapsed_since(started));
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL layer_queue_submit2(VkQueue queue,
                                                   std::uint32_t submitCount,
                                                   const VkSubmitInfo2 *pSubmits,
                                                   VkFence fence) {
    std::shared_ptr<DeviceData> data = find_device(queue);
    if (!data || data->queue_submit2 == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const std::uint64_t started = hwsi_now_ns();
    const VkResult result = data->queue_submit2(queue, submitCount, pSubmits, fence);
    if (feeds_timing(result)) {
        data->session.note_submit_block_ns(elapsed_since(started));
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL layer_queue_present(VkQueue queue, const VkPresentInfoKHR *pPresentInfo) {
    std::shared_ptr<DeviceData> data = find_device(queue);
    if (!data || data->queue_present == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const bool fifo = present_targets_fifo(pPresentInfo);
    const std::uint64_t started = hwsi_now_ns();
    const VkResult result = data->queue_present(queue, pPresentInfo);
    if (feeds_timing(result)) {
        data->session.note_present_block_ns(elapsed_since(started), fifo);
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL layer_anti_lag(VkDevice device, const VkAntiLagDataAMD *pData) {
    std::shared_ptr<DeviceData> data = find_device(device);
    if (!data) {
        return;
    }
    // The layer owns VK_AMD_anti_lag. The extension is stripped before the ICD
    // so a driver without it still accepts device creation.
    data->session.on_anti_lag_update(pData);
}

const ProcEntry *instance_proc_table(std::size_t &count) {
    static const ProcEntry kTable[] = {
        {"vkGetInstanceProcAddr", reinterpret_cast<PFN_vkVoidFunction>(hwsi_layer_GetInstanceProcAddr)},
        {"vkGetDeviceProcAddr", reinterpret_cast<PFN_vkVoidFunction>(hwsi_layer_GetDeviceProcAddr)},
        {"vkCreateInstance", reinterpret_cast<PFN_vkVoidFunction>(layer_create_instance)},
        {"vkDestroyInstance", reinterpret_cast<PFN_vkVoidFunction>(layer_destroy_instance)},
        {"vkEnumeratePhysicalDevices", reinterpret_cast<PFN_vkVoidFunction>(layer_enum_physical_devices)},
        {"vkEnumerateDeviceExtensionProperties",
         reinterpret_cast<PFN_vkVoidFunction>(layer_enum_device_extensions)},
        {"vkGetPhysicalDeviceFeatures2", reinterpret_cast<PFN_vkVoidFunction>(layer_get_physical_device_features2)},
        {"vkGetPhysicalDeviceFeatures2KHR",
         reinterpret_cast<PFN_vkVoidFunction>(layer_get_physical_device_features2_khr)},
        {"vkCreateDevice", reinterpret_cast<PFN_vkVoidFunction>(layer_create_device)},
    };
    count = sizeof(kTable) / sizeof(kTable[0]);
    return kTable;
}

const ProcEntry *device_proc_table(std::size_t &count) {
    static const ProcEntry kTable[] = {
        {"vkGetDeviceProcAddr", reinterpret_cast<PFN_vkVoidFunction>(hwsi_layer_GetDeviceProcAddr)},
        {"vkDestroyDevice", reinterpret_cast<PFN_vkVoidFunction>(layer_destroy_device)},
        {"vkGetDeviceQueue", reinterpret_cast<PFN_vkVoidFunction>(layer_get_device_queue)},
        {"vkGetDeviceQueue2", reinterpret_cast<PFN_vkVoidFunction>(layer_get_device_queue2)},
        {"vkCreateSwapchainKHR", reinterpret_cast<PFN_vkVoidFunction>(layer_create_swapchain)},
        {"vkDestroySwapchainKHR", reinterpret_cast<PFN_vkVoidFunction>(layer_destroy_swapchain)},
        {"vkAcquireNextImageKHR", reinterpret_cast<PFN_vkVoidFunction>(layer_acquire)},
        {"vkAcquireNextImage2KHR", reinterpret_cast<PFN_vkVoidFunction>(layer_acquire2)},
        {"vkCreateGraphicsPipelines", reinterpret_cast<PFN_vkVoidFunction>(layer_create_graphics_pipelines)},
        {"vkCreateComputePipelines", reinterpret_cast<PFN_vkVoidFunction>(layer_create_compute_pipelines)},
        {"vkQueueSubmit", reinterpret_cast<PFN_vkVoidFunction>(layer_queue_submit)},
        {"vkQueueSubmit2", reinterpret_cast<PFN_vkVoidFunction>(layer_queue_submit2)},
        {"vkQueuePresentKHR", reinterpret_cast<PFN_vkVoidFunction>(layer_queue_present)},
        {"vkAntiLagUpdateAMD", reinterpret_cast<PFN_vkVoidFunction>(layer_anti_lag)},
    };
    count = sizeof(kTable) / sizeof(kTable[0]);
    return kTable;
}

PFN_vkVoidFunction find_instance_proc(const char *name) {
    std::size_t count = 0;
    const ProcEntry *table = instance_proc_table(count);
    return find_named(table, count, name);
}

PFN_vkVoidFunction find_device_proc(const char *name) {
    std::size_t count = 0;
    const ProcEntry *table = device_proc_table(count);
    return find_named(table, count, name);
}

bool optional_device_proc_available(const DeviceData &data, const char *name) {
    if (std::strcmp(name, "vkGetDeviceQueue2") == 0) {
        return data.get_device_queue2 != nullptr;
    }
    if (std::strcmp(name, "vkCreateSwapchainKHR") == 0) {
        return data.create_swapchain != nullptr;
    }
    if (std::strcmp(name, "vkDestroySwapchainKHR") == 0) {
        return data.destroy_swapchain != nullptr;
    }
    if (std::strcmp(name, "vkAcquireNextImageKHR") == 0) {
        return data.acquire != nullptr;
    }
    if (std::strcmp(name, "vkAcquireNextImage2KHR") == 0) {
        return data.acquire2 != nullptr;
    }
    if (std::strcmp(name, "vkCreateGraphicsPipelines") == 0) {
        return data.create_graphics_pipelines != nullptr;
    }
    if (std::strcmp(name, "vkCreateComputePipelines") == 0) {
        return data.create_compute_pipelines != nullptr;
    }
    if (std::strcmp(name, "vkQueueSubmit2") == 0) {
        return data.queue_submit2 != nullptr;
    }
    if (std::strcmp(name, "vkQueuePresentKHR") == 0) {
        return data.queue_present != nullptr;
    }
    return true;
}

bool device_proc_available(const DeviceData &data, const char *name) {
    if (std::strcmp(name, "vkAntiLagUpdateAMD") == 0) {
        return data.anti_lag_enabled || data.pacing_enabled;
    }
    return optional_device_proc_available(data, name);
}

PFN_vkVoidFunction lookup_instance_proc(VkInstance instance, const char *name) {
    if (name == nullptr) {
        return nullptr;
    }
    PFN_vkVoidFunction hit = find_instance_proc(name);
    if (hit == nullptr) {
        hit = find_device_proc(name);
    }
    if (instance == VK_NULL_HANDLE || hit != nullptr) {
        return hit;
    }
    std::shared_ptr<InstanceData> data = find_instance(instance);
    if (!data || data->next_gipa == nullptr) {
        return nullptr;
    }
    return data->next_gipa(instance, name);
}

PFN_vkVoidFunction lookup_device_proc(VkDevice device, const char *name) {
    if (device == VK_NULL_HANDLE || name == nullptr) {
        return nullptr;
    }
    std::shared_ptr<DeviceData> data = find_device(device);
    if (!data) {
        return nullptr;
    }
    PFN_vkVoidFunction hit = find_device_proc(name);
    if (hit != nullptr) {
        if (!device_proc_available(*data, name)) {
            return nullptr;
        }
        return hit;
    }
    if (data->next_gdpa == nullptr) {
        return nullptr;
    }
    return data->next_gdpa(device, name);
}

void fill_negotiate_procs(VkNegotiateLayerInterface *iface) {
    iface->pfnGetInstanceProcAddr = hwsi_layer_GetInstanceProcAddr;
    iface->pfnGetDeviceProcAddr = hwsi_layer_GetDeviceProcAddr;
}

VkResult negotiate_interface(VkNegotiateLayerInterface *iface) {
    if (iface == nullptr || iface->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (iface->loaderLayerInterfaceVersion < 2u) {
        fill_negotiate_procs(iface);
        return VK_SUCCESS;
    }
    if (iface->loaderLayerInterfaceVersion > 2u) {
        iface->loaderLayerInterfaceVersion = 2u;
    }
    fill_negotiate_procs(iface);
    iface->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}

} // namespace

extern "C" {

HWSI_LAYER_EXPORT VKAPI_ATTR VkResult VKAPI_CALL
hwsi_layer_NegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *pVersionStruct) {
    return negotiate_interface(pVersionStruct);
}

HWSI_LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
hwsi_layer_GetInstanceProcAddr(VkInstance instance, const char *pName) {
    return lookup_instance_proc(instance, pName);
}

HWSI_LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
hwsi_layer_GetDeviceProcAddr(VkDevice device, const char *pName) {
    return lookup_device_proc(device, pName);
}

HWSI_LAYER_EXPORT VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *pVersionStruct) {
    return negotiate_interface(pVersionStruct);
}

HWSI_LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance,
                                                                                const char *pName) {
    return lookup_instance_proc(instance, pName);
}

HWSI_LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *pName) {
    return lookup_device_proc(device, pName);
}

} // extern "C"
