#include "layer/hwsi_layer_dispatch.hpp"

#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#if defined(__linux__)
#include <unistd.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace {

int g_failures = 0;

void check_condition(bool condition, const char *expression, int line) {
    if (!condition) {
        ++g_failures;
        std::cerr << "line " << line << ": check failed: " << expression << '\n';
    }
}

#define CHECK(expression) check_condition((expression), #expression, __LINE__)

class EnvGuard {
public:
    EnvGuard(const char *name, const char *value) : name_(name) {
        const char *existing = std::getenv(name);
        if (existing != nullptr) {
            had_ = true;
            old_ = existing;
        }
        if (value != nullptr) {
            ::setenv(name, value, 1);
        } else {
            ::unsetenv(name);
        }
    }

    EnvGuard(const EnvGuard &) = delete;
    EnvGuard &operator=(const EnvGuard &) = delete;

    ~EnvGuard() {
        if (had_) {
            ::setenv(name_, old_.c_str(), 1);
        } else {
            ::unsetenv(name_);
        }
    }

private:
    const char *name_;
    std::string old_;
    bool had_ = false;
};

std::string parent_dir(const std::string &path) {
    const std::size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return path.substr(0, slash);
}

std::string executable_dir() {
#if defined(__linux__)
    char buffer[4096];
    const ssize_t length = ::readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (length <= 0) {
        return ".";
    }
    buffer[length] = '\0';
    return parent_dir(buffer);
#elif defined(__APPLE__)
    char buffer[4096];
    std::uint32_t size = sizeof(buffer);
    if (_NSGetExecutablePath(buffer, &size) != 0) {
        return ".";
    }
    return parent_dir(buffer);
#else
    return ".";
#endif
}

bool file_readable(const std::string &path) {
    std::ifstream input(path);
    return static_cast<bool>(input);
}

std::string read_file(const std::string &path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

std::string json_string_field(const std::string &json, const char *key) {
    const std::string pattern = std::string("\"") + key + "\"";
    const std::size_t key_pos = json.find(pattern);
    if (key_pos == std::string::npos) {
        return {};
    }
    const std::size_t colon = json.find(':', key_pos + pattern.size());
    if (colon == std::string::npos) {
        return {};
    }
    const std::size_t open = json.find('"', colon + 1);
    if (open == std::string::npos) {
        return {};
    }
    const std::size_t close = json.find('"', open + 1);
    if (close == std::string::npos) {
        return {};
    }
    return json.substr(open + 1, close - open - 1);
}

std::string find_manifest() {
    const std::string name = "VK_LAYER_HEDGEHOG_macos_latency.json";
    const std::string candidates[] = {name, std::string("./") + name, executable_dir() + "/" + name};
    for (const std::string &path : candidates) {
        if (file_readable(path)) {
            return path;
        }
    }
    return {};
}

std::string resolve_library(const std::string &manifest, const std::string &library_path) {
    if (!library_path.empty() && library_path[0] == '/') {
        return library_path;
    }
    std::string relative = library_path;
    if (relative.rfind("./", 0) == 0) {
        relative = relative.substr(2);
    }
    return parent_dir(manifest) + "/" + relative;
}

using NegotiateFn = VkResult(VKAPI_PTR *)(VkNegotiateLayerInterface *);

namespace mock_driver {

// Related dispatchable handles share their first word (the dispatch key).
void *instance_key = nullptr;
void *device_key = nullptr;
VkGraphicsPipelineCreateInfo graphics_info{};
VkComputePipelineCreateInfo compute_info{};
VkAllocationCallbacks callbacks{};
VkPipeline output{};
VkResult pipeline_result = VK_SUCCESS;

VKAPI_ATTR VkResult VKAPI_CALL create_instance(const VkInstanceCreateInfo *, const VkAllocationCallbacks *,
                                              VkInstance *out) {
    *out = reinterpret_cast<VkInstance>(&instance_key);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL create_device(VkPhysicalDevice, const VkDeviceCreateInfo *,
                                            const VkAllocationCallbacks *, VkDevice *out) {
    *out = reinterpret_cast<VkDevice>(&device_key);
    return VK_SUCCESS;
}

template <typename Handle>
VKAPI_ATTR void VKAPI_CALL destroy(Handle, const VkAllocationCallbacks *) {}

VKAPI_ATTR VkResult VKAPI_CALL present(VkQueue, const VkPresentInfoKHR *) {
    return VK_SUCCESS;
}

template <typename Info, Info *Expected>
VKAPI_ATTR VkResult VKAPI_CALL create_pipelines(VkDevice device, VkPipelineCache cache, std::uint32_t count,
                                               const Info *infos, const VkAllocationCallbacks *allocator,
                                               VkPipeline *out) {
    CHECK(device == reinterpret_cast<VkDevice>(&device_key));
    CHECK(cache == VK_NULL_HANDLE);
    CHECK(count == 1);
    CHECK(infos == Expected);
    CHECK(allocator == &callbacks);
    CHECK(out == &output);
    hwsi_sleep_until_ns(hwsi_now_ns() + 12000000);
    return pipeline_result;
}

// Required dispatch slots that the pipeline test never calls.
VKAPI_ATTR void VKAPI_CALL unused() {
    CHECK(false);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL instance_proc(VkInstance, const char *name) {
    if (std::strcmp(name, "vkCreateInstance") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(create_instance);
    }
    if (std::strcmp(name, "vkCreateDevice") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(create_device);
    }
    if (std::strcmp(name, "vkDestroyInstance") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&destroy<VkInstance>);
    }
    return std::strcmp(name, "vkEnumerateDeviceExtensionProperties") == 0 ? unused : nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL device_proc(VkDevice, const char *name) {
    if (std::strcmp(name, "vkCreateGraphicsPipelines") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&create_pipelines<VkGraphicsPipelineCreateInfo, &graphics_info>);
    }
    if (std::strcmp(name, "vkCreateComputePipelines") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&create_pipelines<VkComputePipelineCreateInfo, &compute_info>);
    }
    if (std::strcmp(name, "vkQueuePresentKHR") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(present);
    }
    if (std::strcmp(name, "vkDestroyDevice") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(&destroy<VkDevice>);
    }
    if (std::strcmp(name, "vkGetDeviceQueue") == 0 || std::strcmp(name, "vkQueueSubmit") == 0) {
        return unused;
    }
    return nullptr;
}

VkInstance make_instance(PFN_vkGetInstanceProcAddr gipa) {
    VkLayerInstanceLink link{};
    link.pfnNextGetInstanceProcAddr = instance_proc;
    VkLayerInstanceCreateInfo chain{};
    chain.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO;
    chain.function = VK_LAYER_LINK_INFO;
    chain.u.pLayerInfo = &link;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pNext = &chain;
    VkInstance instance = VK_NULL_HANDLE;
    auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    CHECK(create && create(&info, nullptr, &instance) == VK_SUCCESS);
    return instance;
}

VkDevice make_device(PFN_vkGetInstanceProcAddr gipa, VkInstance instance) {
    VkLayerDeviceLink link{};
    link.pfnNextGetInstanceProcAddr = instance_proc;
    link.pfnNextGetDeviceProcAddr = device_proc;
    VkLayerDeviceCreateInfo chain{};
    chain.sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO;
    chain.function = VK_LAYER_LINK_INFO;
    chain.u.pLayerInfo = &link;
    VkDeviceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.pNext = &chain;
    VkDevice device = VK_NULL_HANDLE;
    auto create = reinterpret_cast<PFN_vkCreateDevice>(gipa(instance, "vkCreateDevice"));
    CHECK(create && create(reinterpret_cast<VkPhysicalDevice>(instance), &info, nullptr, &device) == VK_SUCCESS);
    return device;
}

void exercise_pipelines(VkInstance instance, VkDevice device, PFN_vkGetInstanceProcAddr gipa,
                        PFN_vkGetDeviceProcAddr gdpa) {
    auto graphics = gdpa(device, "vkCreateGraphicsPipelines");
    auto compute = gdpa(device, "vkCreateComputePipelines");
    auto submit_present = reinterpret_cast<PFN_vkQueuePresentKHR>(gdpa(device, "vkQueuePresentKHR"));
    CHECK(graphics == gipa(instance, "vkCreateGraphicsPipelines"));
    CHECK(compute == gipa(instance, "vkCreateComputePipelines"));
    CHECK(graphics && compute && submit_present);
    if (!graphics || !compute || !submit_present) {
        return;
    }
    VkPresentInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    auto queue = reinterpret_cast<VkQueue>(device);
    pipeline_result = VK_SUCCESS;
    CHECK(reinterpret_cast<PFN_vkCreateGraphicsPipelines>(graphics)(
              device, VK_NULL_HANDLE, 1, &graphics_info, &callbacks, &output) == VK_SUCCESS);
    CHECK(submit_present(queue, &info) == VK_SUCCESS);
    auto create = reinterpret_cast<PFN_vkCreateComputePipelines>(compute);
    for (VkResult result : {VK_INCOMPLETE, VK_PIPELINE_COMPILE_REQUIRED, VK_ERROR_DEVICE_LOST}) {
        pipeline_result = result;
        CHECK(create(device, VK_NULL_HANDLE, 1, &compute_info, &callbacks, &output) == result);
        CHECK(submit_present(queue, &info) == VK_SUCCESS);
    }
}

void test_pipeline_dispatch(PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa) {
    const char *path = "hwsi_layer_pipeline_telemetry.json";
    EnvGuard telemetry("HEDGEHOGWSI_LAYER_TELEMETRY", path);
    std::remove(path);
    VkInstance instance = make_instance(gipa);
    if (!instance) {
        return;
    }
    VkDevice device = make_device(gipa, instance);
    if (device) {
        exercise_pipelines(instance, device, gipa, gdpa);
        reinterpret_cast<PFN_vkDestroyDevice>(gdpa(device, "vkDestroyDevice"))(device, nullptr);
        const auto json = read_file(path);
        CHECK(json.find("\"compile_stall_frames\":3,") != std::string::npos);
        const std::string key = "\"pipeline_compile_total_ns\":";
        const auto pos = json.find(key);
        CHECK(pos != std::string::npos);
        if (pos != std::string::npos) {
            const auto total = std::strtoull(json.c_str() + pos + key.size(), nullptr, 10);
            CHECK(total >= 3 * 12000000ULL);
        }
        std::remove(path);
    }
    reinterpret_cast<PFN_vkDestroyInstance>(gipa(instance, "vkDestroyInstance"))(instance, nullptr);
}

} // namespace mock_driver

void check_negotiate_symbols(void *library) {
    auto *negotiate = reinterpret_cast<NegotiateFn>(dlsym(library, "hwsi_layer_NegotiateLoaderLayerInterfaceVersion"));
    auto *gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "hwsi_layer_GetInstanceProcAddr"));
    auto *gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(dlsym(library, "hwsi_layer_GetDeviceProcAddr"));
    CHECK(dlsym(library, "vkNegotiateLoaderLayerInterfaceVersion") != nullptr);
    CHECK(dlsym(library, "vkGetInstanceProcAddr") != nullptr);
    CHECK(dlsym(library, "vkGetDeviceProcAddr") != nullptr);
    CHECK(negotiate != nullptr);
    CHECK(gipa != nullptr);
    CHECK(gdpa != nullptr);
    if (negotiate == nullptr || gipa == nullptr || gdpa == nullptr) {
        return;
    }

    mock_driver::test_pipeline_dispatch(gipa, gdpa);

    VkNegotiateLayerInterface negotiated{};
    negotiated.sType = LAYER_NEGOTIATE_INTERFACE_STRUCT;
    negotiated.loaderLayerInterfaceVersion = 2;
    CHECK(negotiate(&negotiated) == VK_SUCCESS);
    CHECK(negotiated.loaderLayerInterfaceVersion == 2);
    CHECK(negotiated.pfnGetInstanceProcAddr == gipa);
    CHECK(negotiated.pfnGetDeviceProcAddr == gdpa);
    CHECK(negotiated.pfnGetPhysicalDeviceProcAddr == nullptr);

    VkNegotiateLayerInterface newer{};
    newer.sType = LAYER_NEGOTIATE_INTERFACE_STRUCT;
    newer.loaderLayerInterfaceVersion = 5;
    CHECK(negotiate(&newer) == VK_SUCCESS);
    CHECK(newer.loaderLayerInterfaceVersion == 2);
    CHECK(newer.pfnGetInstanceProcAddr == gipa);
    CHECK(newer.pfnGetDeviceProcAddr == gdpa);

    VkNegotiateLayerInterface older{};
    older.sType = LAYER_NEGOTIATE_INTERFACE_STRUCT;
    older.loaderLayerInterfaceVersion = 1;
    CHECK(negotiate(&older) == VK_SUCCESS);
    CHECK(older.loaderLayerInterfaceVersion == 1);
    CHECK(older.pfnGetInstanceProcAddr == gipa);

    VkNegotiateLayerInterface bad{};
    bad.sType = LAYER_NEGOTIATE_UNINTIALIZED;
    bad.loaderLayerInterfaceVersion = 2;
    CHECK(negotiate(&bad) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(negotiate(nullptr) == VK_ERROR_INITIALIZATION_FAILED);

    CHECK(gipa(VK_NULL_HANDLE, nullptr) == nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkGetInstanceProcAddr") == reinterpret_cast<PFN_vkVoidFunction>(gipa));
    CHECK(gipa(VK_NULL_HANDLE, "vkGetDeviceProcAddr") == reinterpret_cast<PFN_vkVoidFunction>(gdpa));
    CHECK(gipa(VK_NULL_HANDLE, "vkCreateInstance") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkDestroyInstance") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkCreateDevice") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkEnumerateDeviceExtensionProperties") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkGetDeviceQueue") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkGetDeviceQueue2") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkCreateSwapchainKHR") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkDestroySwapchainKHR") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkAcquireNextImageKHR") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkAcquireNextImage2KHR") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkQueueSubmit") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkQueueSubmit2") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkQueuePresentKHR") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkAntiLagUpdateAMD") != nullptr);
    CHECK(gipa(VK_NULL_HANDLE, "vkCmdDraw") == nullptr);
    CHECK(gdpa(VK_NULL_HANDLE, "vkQueueSubmit") == nullptr);
    CHECK(gdpa(VK_NULL_HANDLE, nullptr) == nullptr);
}

std::string test_manifest_and_negotiate() {
    const std::string manifest = find_manifest();
    CHECK(!manifest.empty());
    if (manifest.empty()) {
        std::cerr << "missing VK_LAYER_HEDGEHOG_macos_latency.json\n";
        return {};
    }
    const std::string json = read_file(manifest);
    CHECK(json_string_field(json, "file_format_version") == "1.2.0");
    CHECK(json_string_field(json, "name") == hwsi_layer::kLayerName);
    CHECK(json_string_field(json, "api_version") == "1.3.0");
    const std::string library_path = json_string_field(json, "library_path");
    CHECK(library_path.find("libVkLayer_hedgehog_macos_latency") != std::string::npos);
    CHECK(json.find("VK_AMD_anti_lag") != std::string::npos);
    CHECK(json.find("vkAntiLagUpdateAMD") != std::string::npos);
    CHECK(json.find("\"spec_version\": \"1\"") != std::string::npos);
    CHECK(json.find("vkNegotiateLoaderLayerInterfaceVersion") != std::string::npos);
    CHECK(json.find("vkGetInstanceProcAddr") != std::string::npos);
    CHECK(json.find("vkGetDeviceProcAddr") != std::string::npos);

    const std::string library = resolve_library(manifest, library_path);
    void *handle = ::dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    CHECK(handle != nullptr);
    if (handle == nullptr) {
        const char *error = ::dlerror();
        std::cerr << "dlopen " << library << " failed: " << (error != nullptr ? error : "") << '\n';
        return parent_dir(manifest);
    }
    check_negotiate_symbols(handle);
    ::dlclose(handle);
    return parent_dir(manifest);
}

void test_present_mode_tracking() {
    hwsi_layer::PacerSession session;
    CHECK(!session.is_fifo());
    CHECK(session.present_pace() == hwsi_layer::PresentPace::Immediate);

    session.set_present_mode(VK_PRESENT_MODE_FIFO_KHR);
    CHECK(session.is_fifo());
    CHECK(session.present_pace() == hwsi_layer::PresentPace::Fifo);
    CHECK(session.present_mode() == VK_PRESENT_MODE_FIFO_KHR);

    session.set_present_mode(VK_PRESENT_MODE_FIFO_RELAXED_KHR);
    CHECK(session.is_fifo());
    CHECK(session.present_pace() == hwsi_layer::PresentPace::Fifo);

    session.set_present_mode(VK_PRESENT_MODE_MAILBOX_KHR);
    CHECK(!session.is_fifo());
    CHECK(session.present_pace() == hwsi_layer::PresentPace::Mailbox);

    session.set_present_mode(VK_PRESENT_MODE_IMMEDIATE_KHR);
    CHECK(session.present_pace() == hwsi_layer::PresentPace::Immediate);
    session.note_acquire_wait_ns(14700000);
    session.note_submit_block_ns(14700000);
    session.note_present_block_ns(1000, false);
    const hwsi_layer::TelemetrySnapshot snap = session.snapshot();
    CHECK(snap.fifo_frame_count == 0);
    CHECK(snap.current_delay_ns == 0);
    CHECK(snap.acquire.count == 1);
    CHECK(snap.acquire.mean_ns == 14700000);
}

void test_timing_percentiles() {
    hwsi_layer::PacerSession session;
    const std::uint64_t samples[] = {10, 20, 30, 40, 50};
    for (std::uint64_t sample : samples) {
        session.note_acquire_wait_ns(sample);
        session.note_submit_block_ns(sample * 2);
        session.note_present_block_ns(sample * 3, true);
    }
    const hwsi_layer::TelemetrySnapshot snap = session.snapshot();
    CHECK(snap.acquire.count == 5);
    CHECK(snap.acquire.mean_ns == 30);
    CHECK(snap.acquire.p50_ns == 30);
    CHECK(snap.acquire.p99_ns == 50);
    CHECK(snap.submit.mean_ns == 60);
    CHECK(snap.submit.p50_ns == 60);
    CHECK(snap.submit.p99_ns == 100);
    CHECK(snap.present.mean_ns == 90);
    CHECK(snap.present.p50_ns == 90);
    CHECK(snap.present.p99_ns == 150);
    CHECK(snap.fifo_frame_count == 5);
    CHECK(snap.present.count == 5);
}

void test_present_block_feeds_pacer() {
    hwsi_layer::PacerSession session;
    session.set_present_mode(VK_PRESENT_MODE_FIFO_KHR);
    session.note_present_block_ns(14700000, true);
    const hwsi_layer::TelemetrySnapshot snap = session.snapshot();
    CHECK(snap.present.count == 1);
    CHECK(snap.present.mean_ns == 14700000);
    CHECK(snap.current_delay_ns == 1500000);
}

void test_anti_lag_registry_values() {
    CHECK(static_cast<std::uint32_t>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD) == 1000476000u);
    CHECK(static_cast<std::uint32_t>(VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD) == 1000476001u);
    CHECK(static_cast<std::uint32_t>(VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD) == 1000476002u);
}

void test_multi_submit_max_and_post_present_reset() {
    hwsi_layer::PacerSession session;
    session.set_present_mode(VK_PRESENT_MODE_FIFO_KHR);
    session.note_acquire_wait_ns(200000);
    session.note_submit_block_ns(1000000);
    session.note_submit_block_ns(14700000);
    session.note_submit_block_ns(2000000);
    session.note_present_block_ns(1000, true);
    CHECK(session.snapshot().current_delay_ns == 1500000);

    session.note_present_block_ns(1000, true);
    const hwsi_layer::TelemetrySnapshot snap = session.snapshot();
    CHECK(snap.current_delay_ns == 0);
    CHECK(snap.submit.count == 3);
    CHECK(snap.present.count == 2);
}

void test_ring_total_count_is_unbounded() {
    hwsi_layer::PacerSession session;
    hwsi_layer::TimingSamples ring;
    const std::uint64_t total = static_cast<std::uint64_t>(hwsi_layer::kMaxTimingSamples) + 17u;
    for (std::uint64_t i = 0; i < total; ++i) {
        session.note_acquire_wait_ns(i);
        ring.push(i);
    }
    const hwsi_layer::TelemetrySnapshot snap = session.snapshot();
    const std::vector<std::uint64_t> ordered = ring.ordered();
    CHECK(snap.acquire.count == total);
    CHECK(ring.total_count() == total);
    CHECK(ordered.size() == hwsi_layer::kMaxTimingSamples);
    CHECK(ordered.front() == total - static_cast<std::uint64_t>(hwsi_layer::kMaxTimingSamples));
    CHECK(ordered.back() == total - 1u);
}

VkAntiLagDataAMD make_anti_lag(VkAntiLagPresentationInfoAMD &info,
                               VkAntiLagModeAMD mode,
                               VkAntiLagStageAMD stage) {
    info = VkAntiLagPresentationInfoAMD{};
    info.sType = VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD;
    info.stage = stage;
    info.frameIndex = 7;
    VkAntiLagDataAMD data{};
    data.sType = VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD;
    data.mode = mode;
    data.maxFPS = 0;
    data.pPresentationInfo = &info;
    return data;
}

void seed_fifo_stall(hwsi_layer::PacerSession &session) {
    session.set_present_mode(VK_PRESENT_MODE_FIFO_KHR);
    session.note_acquire_wait_ns(14700000);
    session.note_submit_block_ns(14700000);
    session.note_present_block_ns(1000, true);
}

void test_pipeline_compile_feedback() {
    hwsi_layer::PacerSession session;
    seed_fifo_stall(session);
    const auto delay = session.snapshot().current_delay_ns;
    CHECK(delay > 0);
    session.note_pipeline_compile_ns(6000000);
    session.note_pipeline_compile_ns(7000000);
    CHECK(session.snapshot().pipeline_compile_total_ns == 0);
    session.note_present_block_ns(0, true);
    const auto spike = session.snapshot();
    CHECK(spike.fifo_frame_count == 2);
    CHECK(spike.current_delay_ns == delay);
    CHECK(spike.compile_stall_frames == 1);
    CHECK(spike.pipeline_compile_total_ns == 13000000);
    const auto json = hwsi_layer::format_telemetry_json(spike);
    CHECK(json.find("\"compile_stall_frames\":1,") != std::string::npos);
    CHECK(json.find("\"pipeline_compile_total_ns\":13000000") != std::string::npos);

    session.note_present_block_ns(0, true);
    const auto next = session.snapshot();
    CHECK(next.current_delay_ns < delay);
    CHECK(next.compile_stall_frames == 1);
    CHECK(next.pipeline_compile_total_ns == spike.pipeline_compile_total_ns);

    session.note_pipeline_compile_ns(50000000);
    session.set_present_mode(VK_PRESENT_MODE_IMMEDIATE_KHR);
    session.note_present_block_ns(0, false);
    CHECK(session.snapshot().pipeline_compile_total_ns == 0);
    session.note_pipeline_compile_ns(UINT64_MAX - 1);
    session.note_pipeline_compile_ns(2);
    session.note_present_block_ns(0, false);
    CHECK(session.snapshot().pipeline_compile_total_ns == UINT64_MAX);
}

void test_antilag_input_stage_paces() {
    hwsi_layer::PacerSession session;
    seed_fifo_stall(session);
    const hwsi_layer::TelemetrySnapshot seeded = session.snapshot();
    CHECK(seeded.fifo_frame_count == 1);
    CHECK(seeded.current_delay_ns == 1500000);
    CHECK(seeded.submit.count == 1);
    CHECK(seeded.present.p50_ns == 1000);

    VkAntiLagPresentationInfoAMD info{};
    const VkAntiLagDataAMD present_stage =
        make_anti_lag(info, VK_ANTI_LAG_MODE_ON_AMD, VK_ANTI_LAG_STAGE_PRESENT_AMD);
    CHECK(session.on_anti_lag_update(&present_stage) == 0);

    const VkAntiLagDataAMD disabled =
        make_anti_lag(info, VK_ANTI_LAG_MODE_OFF_AMD, VK_ANTI_LAG_STAGE_INPUT_AMD);
    CHECK(session.on_anti_lag_update(&disabled) == 0);
    CHECK(session.on_anti_lag_update(nullptr) == 0);

    VkAntiLagDataAMD missing_stage =
        make_anti_lag(info, VK_ANTI_LAG_MODE_ON_AMD, VK_ANTI_LAG_STAGE_INPUT_AMD);
    missing_stage.pPresentationInfo = nullptr;
    CHECK(session.on_anti_lag_update(&missing_stage) == 0);

    const VkAntiLagDataAMD input_stage =
        make_anti_lag(info, VK_ANTI_LAG_MODE_DRIVER_CONTROL_AMD, VK_ANTI_LAG_STAGE_INPUT_AMD);
    const std::uint64_t slept = session.on_anti_lag_update(&input_stage);
    CHECK(slept >= 500000ull);

    EnvGuard pacing_off("HEDGEHOGWSI_LAYER_PACING", "0");
    CHECK(session.on_anti_lag_update(&input_stage) == 0);
}

void test_acquire_pacing_is_opt_in() {
    hwsi_layer::PacerSession session;
    seed_fifo_stall(session);
    CHECK(session.snapshot().current_delay_ns == 1500000);
    CHECK(session.maybe_acquire_pace() == 0);

    EnvGuard acquire_on("HEDGEHOGWSI_LAYER_ACQUIRE_PACING", "1");
    const std::uint64_t slept = session.maybe_acquire_pace();
    CHECK(slept >= 500000ull);
}

void test_telemetry_json() {
    hwsi_layer::PacerSession session;
    session.note_acquire_wait_ns(10);
    session.note_acquire_wait_ns(30);
    session.note_submit_block_ns(5);
    session.note_present_block_ns(8, true);
    session.note_present_block_ns(12, false);
    const hwsi_layer::TelemetrySnapshot snap = session.snapshot();
    CHECK(snap.acquire.count == 2);
    CHECK(snap.acquire.mean_ns == 20);
    CHECK(snap.acquire.p50_ns == 10);
    CHECK(snap.acquire.p99_ns == 30);
    CHECK(snap.fifo_frame_count == 1);
    const std::string json = hwsi_layer::format_telemetry_json(snap);
    CHECK(json.find("\"acquire_mean_ns\":20") != std::string::npos);
    CHECK(json.find("\"acquire_p99_ns\":30") != std::string::npos);
    CHECK(json.find("\"submit_p50_ns\":5") != std::string::npos);
    CHECK(json.find("\"present_count\":2") != std::string::npos);
    CHECK(json.find("\"fifo_frame_count\":1") != std::string::npos);

    const char *path = "hwsi_layer_pacer_telemetry.json";
    std::remove(path);
    {
        EnvGuard telemetry("HEDGEHOGWSI_LAYER_TELEMETRY", path);
        CHECK(session.flush_telemetry_from_env());
    }
    CHECK(read_file(path) == json);
    std::remove(path);
    CHECK(!session.flush_telemetry_from_env());
}

bool extension_named(const std::vector<VkExtensionProperties> &properties, const char *name) {
    for (const VkExtensionProperties &property : properties) {
        if (std::strcmp(property.extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}

std::vector<VkExtensionProperties> instance_extensions() {
    std::uint32_t count = 0;
    std::vector<VkExtensionProperties> properties;
    if (vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr) != VK_SUCCESS) {
        return properties;
    }
    properties.resize(count);
    if (count == 0) {
        return properties;
    }
    if (vkEnumerateInstanceExtensionProperties(nullptr, &count, properties.data()) != VK_SUCCESS) {
        properties.clear();
    } else {
        properties.resize(count);
    }
    return properties;
}

bool layer_is_enumerated(const char *layer_name) {
    std::uint32_t count = 0;
    if (vkEnumerateInstanceLayerProperties(&count, nullptr) != VK_SUCCESS) {
        return false;
    }
    std::vector<VkLayerProperties> layers(count);
    if (count == 0) {
        return false;
    }
    const VkResult result = vkEnumerateInstanceLayerProperties(&count, layers.data());
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        return false;
    }
    layers.resize(count);
    for (const VkLayerProperties &layer : layers) {
        if (std::strcmp(layer.layerName, layer_name) == 0) {
            return true;
        }
    }
    return false;
}

VkResult create_bare_instance(VkInstance &instance) {
    const std::vector<VkExtensionProperties> extensions = instance_extensions();
    std::vector<const char *> enabled;
    VkInstanceCreateFlags flags = 0;
#ifdef VK_KHR_portability_enumeration
    if (extension_named(extensions, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        enabled.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
#else
    (void)extensions;
#endif
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    info.flags = flags;
    info.enabledExtensionCount = static_cast<std::uint32_t>(enabled.size());
    info.ppEnabledExtensionNames = enabled.empty() ? nullptr : enabled.data();
    return vkCreateInstance(&info, nullptr, &instance);
}

bool icd_available() {
    VkInstance instance = VK_NULL_HANDLE;
    const VkResult result = create_bare_instance(instance);
    if (result == VK_SUCCESS) {
        vkDestroyInstance(instance, nullptr);
        return true;
    }
    return false;
}

VkResult create_layered_instance(VkInstance &instance) {
    const std::vector<VkExtensionProperties> extensions = instance_extensions();
    std::vector<const char *> enabled;
    VkInstanceCreateFlags flags = 0;
#ifdef VK_KHR_portability_enumeration
    if (extension_named(extensions, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        enabled.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
#else
    (void)extensions;
#endif
    const char *layer = hwsi_layer::kLayerName;
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    info.flags = flags;
    info.enabledLayerCount = 1;
    info.ppEnabledLayerNames = &layer;
    info.enabledExtensionCount = static_cast<std::uint32_t>(enabled.size());
    info.ppEnabledExtensionNames = enabled.empty() ? nullptr : enabled.data();
    return vkCreateInstance(&info, nullptr, &instance);
}

bool device_extension_found(VkPhysicalDevice device, const char *layer_name, const char *extension_name) {
    std::uint32_t count = 0;
    VkResult result = vkEnumerateDeviceExtensionProperties(device, layer_name, &count, nullptr);
    if (result != VK_SUCCESS || count == 0) {
        return false;
    }
    std::vector<VkExtensionProperties> properties(count);
    result = vkEnumerateDeviceExtensionProperties(device, layer_name, &count, properties.data());
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        return false;
    }
    properties.resize(count);
    return extension_named(properties, extension_name);
}

bool pick_queue_family(VkPhysicalDevice device, std::uint32_t &family) {
    std::uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    if (count == 0) {
        return false;
    }
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());
    for (std::uint32_t index = 0; index < count; ++index) {
        if (families[index].queueCount > 0) {
            family = index;
            return true;
        }
    }
    return false;
}

VkResult create_smoke_device(VkPhysicalDevice physical_device, VkDevice &device, std::uint32_t &out_family) {
    if (!pick_queue_family(physical_device, out_family)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue{};
    queue.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue.queueFamilyIndex = out_family;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    std::vector<const char *> extensions{VK_AMD_ANTI_LAG_EXTENSION_NAME};
    if (device_extension_found(physical_device, nullptr, "VK_KHR_portability_subset")) {
        extensions.push_back("VK_KHR_portability_subset");
    }
    VkPhysicalDeviceAntiLagFeaturesAMD anti_lag{};
    anti_lag.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD;
    anti_lag.antiLag = VK_TRUE;
    VkDeviceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.pNext = &anti_lag;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue;
    info.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    return vkCreateDevice(physical_device, &info, nullptr, &device);
}

void check_anti_lag_feature_query_named(VkInstance instance,
                                        VkPhysicalDevice physical_device,
                                        const char *command,
                                        bool required) {
    auto *features2 =
        reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(vkGetInstanceProcAddr(instance, command));
    if (required) {
        CHECK(features2 != nullptr);
    }
    if (features2 == nullptr) {
        return;
    }
    VkPhysicalDeviceAntiLagFeaturesAMD anti_lag{};
    anti_lag.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD;
    anti_lag.antiLag = VK_FALSE;
    VkPhysicalDeviceFeatures2 features{};
    features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    features.pNext = &anti_lag;
    features2(physical_device, &features);
    CHECK(anti_lag.antiLag == VK_TRUE);
}

void check_anti_lag_feature_query(VkInstance instance, VkPhysicalDevice physical_device) {
    check_anti_lag_feature_query_named(instance, physical_device, "vkGetPhysicalDeviceFeatures2", true);
    check_anti_lag_feature_query_named(instance, physical_device, "vkGetPhysicalDeviceFeatures2KHR", false);
}

void call_antilag_input(VkDevice device) {
    auto *update = reinterpret_cast<PFN_vkAntiLagUpdateAMD>(vkGetDeviceProcAddr(device, "vkAntiLagUpdateAMD"));
    CHECK(update != nullptr);
    if (update == nullptr) {
        return;
    }
    VkAntiLagPresentationInfoAMD info{};
    const VkAntiLagDataAMD data = make_anti_lag(info, VK_ANTI_LAG_MODE_ON_AMD, VK_ANTI_LAG_STAGE_INPUT_AMD);
    update(device, &data);
}

bool submit_empty_workload(VkDevice device, std::uint32_t family) {
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, family, 0, &queue);
    CHECK(queue != VK_NULL_HANDLE);
    if (queue == VK_NULL_HANDLE) {
        return false;
    }
    auto *submit = reinterpret_cast<PFN_vkQueueSubmit>(vkGetDeviceProcAddr(device, "vkQueueSubmit"));
    CHECK(submit != nullptr);
    if (submit == nullptr) {
        return false;
    }
    const VkResult result = submit(queue, 0, nullptr, VK_NULL_HANDLE);
    CHECK(result == VK_SUCCESS);
    return result == VK_SUCCESS;
}

bool exercise_device(VkInstance instance) {
    std::uint32_t count = 0;
    VkResult result = vkEnumeratePhysicalDevices(instance, &count, nullptr);
    if (result != VK_SUCCESS || count == 0) {
        return false;
    }
    std::vector<VkPhysicalDevice> devices(count);
    result = vkEnumeratePhysicalDevices(instance, &count, devices.data());
    if ((result != VK_SUCCESS && result != VK_INCOMPLETE) || count == 0) {
        return false;
    }
    CHECK(device_extension_found(devices[0], nullptr, VK_AMD_ANTI_LAG_EXTENSION_NAME));
    CHECK(device_extension_found(devices[0], hwsi_layer::kLayerName, VK_AMD_ANTI_LAG_EXTENSION_NAME));
    check_anti_lag_feature_query(instance, devices[0]);

    VkDevice device = VK_NULL_HANDLE;
    std::uint32_t family = 0;
    const VkResult created = create_smoke_device(devices[0], device, family);
    CHECK(created == VK_SUCCESS);
    if (created != VK_SUCCESS) {
        std::cerr << "vkCreateDevice returned " << static_cast<int>(created) << '\n';
        return false;
    }
    call_antilag_input(device);
    CHECK(submit_empty_workload(device, family));
    vkDestroyDevice(device, nullptr);
    return true;
}

void test_live_vulkan(const std::string &manifest_dir) {
    EnvGuard add_path("VK_ADD_LAYER_PATH", manifest_dir.c_str());
    EnvGuard layer_path("VK_LAYER_PATH", manifest_dir.c_str());
    EnvGuard clear_enable("VK_LOADER_LAYERS_ENABLE", nullptr);
    EnvGuard telemetry("HEDGEHOGWSI_LAYER_TELEMETRY", "hwsi_layer_live_telemetry.json");
    std::remove("hwsi_layer_live_telemetry.json");

    CHECK(layer_is_enumerated(hwsi_layer::kLayerName));
    if (!icd_available()) {
        std::cout << "skip: no Vulkan ICD\n";
        return;
    }

    VkInstance instance = VK_NULL_HANDLE;
    const VkResult result = create_layered_instance(instance);
    CHECK(result == VK_SUCCESS);
    if (result != VK_SUCCESS) {
        std::cerr << "vkCreateInstance with " << hwsi_layer::kLayerName << " returned " << static_cast<int>(result)
                  << '\n';
        return;
    }
    if (exercise_device(instance)) {
        const std::string text = read_file("hwsi_layer_live_telemetry.json");
        CHECK(text.find("\"acquire_count\":") != std::string::npos);
        CHECK(text.find("\"submit_count\":1") != std::string::npos);
        CHECK(text.find("\"submit_p99_ns\":") != std::string::npos);
        CHECK(text.find("\"present_mean_ns\":") != std::string::npos);
        CHECK(text.find("\"fifo_frame_count\":") != std::string::npos);
        CHECK(text.find("\"current_delay_ns\":") != std::string::npos);
    }
    vkDestroyInstance(instance, nullptr);
    std::remove("hwsi_layer_live_telemetry.json");
}

} // namespace

int main() {
    EnvGuard pacing("HEDGEHOGWSI_LAYER_PACING", "1");
    EnvGuard acquire("HEDGEHOGWSI_LAYER_ACQUIRE_PACING", nullptr);
    EnvGuard telemetry("HEDGEHOGWSI_LAYER_TELEMETRY", nullptr);

    const std::string manifest_dir = test_manifest_and_negotiate();
    test_present_mode_tracking();
    test_timing_percentiles();
    test_present_block_feeds_pacer();
    test_pipeline_compile_feedback();
    test_anti_lag_registry_values();
    test_multi_submit_max_and_post_present_reset();
    test_ring_total_count_is_unbounded();
    test_antilag_input_stage_paces();
    test_acquire_pacing_is_opt_in();
    test_telemetry_json();
    if (!manifest_dir.empty()) {
        test_live_vulkan(manifest_dir);
    }

    if (g_failures != 0) {
        std::cerr << g_failures << " checks failed\n";
        return 1;
    }
    std::cout << "test_layer_pacer: ok\n";
    return 0;
}
