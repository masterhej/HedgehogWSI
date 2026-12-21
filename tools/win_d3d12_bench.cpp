// SPDX-License-Identifier: MIT
// Standalone windowed D3D12 presentation benchmark.
// x86_64-w64-mingw32-g++ -O2 -std=c++20 -static tools/win_d3d12_bench.cpp -o bench.exe -luser32 -lgdi32

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
// Use the explicit COM return buffer for aggregate results on MinGW x64.
#if defined(__MINGW32__) && !defined(WIDL_EXPLICIT_AGGREGATE_RETURNS)
#define WIDL_EXPLICIT_AGGREGATE_RETURNS
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <climits>
#include <cstdint>
#include <iomanip>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
struct Options {
    UINT frames = 240, warmup = 30, width = 1280, height = 720, buffers = 3, sync = 0, passes = 0;
    bool waitable = false, tearing = false, resize = false, verify = false;
    std::string json;
};

void numeric(Options &o, std::string_view key, std::string_view value) {
    struct Field {
        std::string_view name;
        UINT &dest;
        UINT low, high;
    };
    const Field fields[] = {{"--frames", o.frames, 1, UINT_MAX},     {"--warmup", o.warmup, 0, UINT_MAX},
                            {"--width", o.width, 1, 16384},          {"--height", o.height, 1, 16384},
                            {"--buffers", o.buffers, 2, 8},          {"--sync-interval", o.sync, 0, 4},
                            {"--fill-passes", o.passes, 0, UINT_MAX}};
    for (auto &f : fields) {
        if (key != f.name)
            continue;
        auto end = value.data() + value.size();
        auto result = std::from_chars(value.data(), end, f.dest);
        if (result.ec == std::errc{} && result.ptr == end && f.dest >= f.low && f.dest <= f.high)
            return;
        break;
    }
    throw std::runtime_error("Invalid option or value: " + std::string(key));
}

bool parse(Options &o, int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        std::string_view k = argv[i];
        if (k == "--help") {
            std::cout << "win_d3d12_bench [--frames N (240)] [--warmup N (30)] [--width W (1280)] [--height "
                         "H (720)]\n"
                         "  [--buffers 2..8 (3)] [--sync-interval 0..4 (0)] [--fill-passes N (0)]\n"
                         "  [--waitable-object] [--allow-tearing] [--resize-stress] [--verify-pixels] "
                         "[--json-out PATH]\n";
            return false;
        }
        if (k == "--waitable-object")
            o.waitable = true;
        else if (k == "--allow-tearing")
            o.tearing = true;
        else if (k == "--resize-stress")
            o.resize = true;
        else if (k == "--verify-pixels")
            o.verify = true;
        else if (++i >= argc || !argv[i][0] || std::string_view(argv[i]).starts_with("--"))
            throw std::runtime_error("Missing value or unknown flag: " + std::string(k));
        else if (k == "--json-out")
            o.json = argv[i];
        else
            numeric(o, k, argv[i]);
    }
    return true;
}

void check(HRESULT hr, const char *op) {
    if (FAILED(hr)) {
        char code[32];
        std::snprintf(code, sizeof(code), " (0x%08lx)", static_cast<unsigned long>(hr));
        throw std::runtime_error(std::string(op) + code);
    }
}

struct Owner {
    Owner() = default;
    Owner(const Owner &) = delete;
    Owner &operator=(const Owner &) = delete;
};

template <class T> struct Com : Owner {
    T *ptr = nullptr;
    T *operator->() const { return ptr; }
    void reset() {
        if (ptr)
            ptr->Release();
        ptr = nullptr;
    }
    ~Com() { reset(); }
};

struct Module : Owner {
    HMODULE handle;
    explicit Module(const char *name) : handle(LoadLibraryA(name)) {
        if (!handle)
            throw std::runtime_error(std::string("Cannot load ") + name);
    }
    ~Module() { FreeLibrary(handle); }
    template <class T> T get(const char *name) const {
        auto proc = GetProcAddress(handle, name);
        if (!proc)
            throw std::runtime_error(std::string("Missing export ") + name);
        return std::bit_cast<T>(proc);
    }
};

struct Event : Owner {
    HANDLE handle = nullptr;
    ~Event() {
        if (handle)
            CloseHandle(handle);
    }
    void wait() const {
        if (WaitForSingleObject(handle, 30000) != WAIT_OBJECT_0)
            throw std::runtime_error("GPU or DXGI wait failed or timed out");
    }
};

struct Window : Owner {
    HWND hwnd = nullptr;
    ~Window() {
        if (hwnd)
            DestroyWindow(hwnd);
    }
    void open(UINT w, UINT h) {
        hwnd = CreateWindowExA(0, "STATIC", "D3D12 presentation benchmark", WS_POPUP | WS_VISIBLE, 0, 0, w, h,
                               nullptr, nullptr, GetModuleHandleA(nullptr), nullptr);
        if (!hwnd)
            throw std::runtime_error("CreateWindowExA failed");
    }
    void pump() {
        MSG msg{};
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT || msg.message == WM_CLOSE ||
                (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE))
                throw std::runtime_error("Benchmark cancelled");
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (!IsWindow(hwnd))
            throw std::runtime_error("Window closed");
    }
};

constexpr DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr float clearColor[] = {0, 0, 1, 1};

void compile(const Module &compiler, const char *entry, const char *target, Com<ID3DBlob> &out) {
    static constexpr char source[] = R"(
float4 vertex(uint id : SV_VertexID) : SV_Position {
    return float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0, 1);
}
float4 pixel(float4 position : SV_Position) : SV_Target {
    return float4(1, frac(position.x / 64.0), 0, 0.5);
}
)";
    Com<ID3DBlob> log;
    auto fn = compiler.get<decltype(&D3DCompile)>("D3DCompile");
    HRESULT hr =
        fn(source, sizeof(source) - 1, nullptr, nullptr, nullptr, entry, target, 0, 0, &out.ptr, &log.ptr);
    if (FAILED(hr) && log.ptr)
        std::cerr.write(static_cast<char *>(log->GetBufferPointer()), log->GetBufferSize());
    check(hr, "D3DCompile");
}

struct Pipeline {
    Com<ID3D12RootSignature> root;
    Com<ID3D12PipelineState> state;

    void create(ID3D12Device *device, const Module &runtime) {
        D3D12_ROOT_SIGNATURE_DESC desc{};
        Com<ID3DBlob> blob;
        auto serialize = runtime.get<decltype(&D3D12SerializeRootSignature)>("D3D12SerializeRootSignature");
        check(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob.ptr, nullptr), "SerializeRootSignature");
        check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                          IID_PPV_ARGS(&root.ptr)),
              "CreateRootSignature");
        Module compiler("d3dcompiler_47.dll");
        Com<ID3DBlob> vs, ps;
        compile(compiler, "vertex", "vs_5_0", vs);
        compile(compiler, "pixel", "ps_5_0", ps);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
        p.pRootSignature = root.ptr;
        p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        p.SampleMask = UINT_MAX;
        p.SampleDesc.Count = 1;
        p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        p.RasterizerState.DepthClipEnable = TRUE;
        p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        p.NumRenderTargets = 1;
        p.RTVFormats[0] = format;
        // Each pass depends on the previous destination color.
        p.BlendState.RenderTarget[0] = {TRUE,
                                        FALSE,
                                        D3D12_BLEND_SRC_ALPHA,
                                        D3D12_BLEND_INV_SRC_ALPHA,
                                        D3D12_BLEND_OP_ADD,
                                        D3D12_BLEND_ONE,
                                        D3D12_BLEND_ZERO,
                                        D3D12_BLEND_OP_ADD,
                                        D3D12_LOGIC_OP_NOOP,
                                        D3D12_COLOR_WRITE_ENABLE_ALL};
        check(device->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&state.ptr)),
              "CreateGraphicsPipelineState");
    }

    void draw(ID3D12GraphicsCommandList *list, UINT w, UINT h, UINT passes) {
        D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
        D3D12_RECT rect{0, 0, LONG(w), LONG(h)};
        list->SetGraphicsRootSignature(root.ptr);
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &rect);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        for (UINT i = 0; i < passes; ++i)
            list->DrawInstanced(3, 1, 0, 0);
    }
};

void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *buffer, D3D12_RESOURCE_STATES before,
                D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {buffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &b);
}

struct Probe {
    Com<ID3D12Resource> data;
    void create(ID3D12Device *device) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
        d.Height = d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                              nullptr, IID_PPV_ARGS(&data.ptr)),
              "Create readback buffer");
    }

    void copy(ID3D12GraphicsCommandList *list, ID3D12Resource *buffer) {
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = data.ptr;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = {format, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
        src.pResource = buffer;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_BOX pixel{0, 0, 0, 1, 1, 1};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, &pixel);
    }

    bool matches(UINT passes) {
        D3D12_RANGE read{0, 4}, written{0, 0};
        void *ptr = nullptr;
        check(data->Map(0, &read, &ptr), "Map readback");
        auto rgb = static_cast<const BYTE *>(ptr);
        double blue = std::exp2(-double(passes));
        double red = 1 - blue;
        // Pixel center x=0.5. Allow for intermediate UNORM quantization.
        bool ok = std::abs(rgb[0] - 255 * red) <= 2 && std::abs(rgb[1] - 255 * red / 128) <= 2 &&
                  std::abs(rgb[2] - 255 * blue) <= 2;
        if (!ok)
            std::fprintf(stderr, "Unexpected RGB: %d %d %d\n", rgb[0], rgb[1], rgb[2]);
        data->Unmap(0, &written);
        return ok;
    }
};

bool tearingAvailable(IDXGIFactory2 *factory) {
    Com<IDXGIFactory5> newer;
    BOOL supported = FALSE;
    return SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&newer.ptr))) &&
           SUCCEEDED(newer->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &supported,
                                                sizeof(supported))) &&
           supported;
}

// Some MinGW headers expose the hidden return pointer for this aggregate.
template <class Heap> D3D12_CPU_DESCRIPTOR_HANDLE firstHandle(Heap *heap) {
    D3D12_CPU_DESCRIPTOR_HANDLE result{};
    if constexpr (requires { heap->GetCPUDescriptorHandleForHeapStart(&result); }) {
        heap->GetCPUDescriptorHandleForHeapStart(&result);
        return result;
    } else {
        return heap->GetCPUDescriptorHandleForHeapStart();
    }
}

struct Slot {
    Com<ID3D12Resource> buffer;
    Com<ID3D12CommandAllocator> allocator;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    UINT64 completion = 0;
};

struct Bench {
    const Options &opt;
    Module dxgi{"dxgi.dll"}, runtime{"d3d12.dll"};
    Window window;
    Com<IDXGIFactory2> factory;
    Com<ID3D12Device> device;
    Com<ID3D12CommandQueue> queue;
    Com<IDXGISwapChain3> chain;
    Event latency, done;
    Com<ID3D12Fence> fence;
    Com<ID3D12DescriptorHeap> heap;
    Pipeline pipeline;
    Probe probe;
    Slot slots[8];
    Com<ID3D12GraphicsCommandList> list;
    UINT64 serial = 0;
    UINT flags = 0, presentFlags = 0, width, height, resizes = 0;
    bool supported = false, pending = false;

    explicit Bench(const Options &o) : opt(o), width(o.width), height(o.height) {}
    ~Bench() {
        if (pending) {
            try {
                drain();
            } catch (...) {
                std::fputs("GPU drain failed during cleanup\n", stderr);
            }
        }
    }

    void init() {
        window.open(width, height);
        auto createFactory = dxgi.get<decltype(&CreateDXGIFactory1)>("CreateDXGIFactory1");
        check(createFactory(IID_PPV_ARGS(&factory.ptr)), "CreateDXGIFactory1");
        auto createDevice = runtime.get<decltype(&D3D12CreateDevice)>("D3D12CreateDevice");
        check(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device.ptr)), "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC q{};
        q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        check(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue.ptr)), "CreateCommandQueue");
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence.ptr)), "CreateFence");
        done.handle = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        if (!done.handle)
            throw std::runtime_error("CreateEvent failed");
        createChain();
        createCommands();
        if (opt.passes)
            pipeline.create(device.ptr, runtime);
        if (opt.verify)
            probe.create(device.ptr);
    }

    void createChain() {
        supported = tearingAvailable(factory.ptr);
        if (opt.tearing && supported && opt.sync == 0) {
            flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
            presentFlags = DXGI_PRESENT_ALLOW_TEARING;
        }
        if (opt.waitable)
            flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = width;
        d.Height = height;
        d.Format = format;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = opt.buffers;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.Scaling = DXGI_SCALING_STRETCH;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        d.Flags = flags;
        Com<IDXGISwapChain1> base;
        check(factory->CreateSwapChainForHwnd(queue.ptr, window.hwnd, &d, nullptr, nullptr, &base.ptr),
              "CreateSwapChainForHwnd");
        check(factory->MakeWindowAssociation(window.hwnd, DXGI_MWA_NO_ALT_ENTER), "MakeWindowAssociation");
        check(base->QueryInterface(IID_PPV_ARGS(&chain.ptr)), "IDXGISwapChain3");
        if (opt.waitable) {
            check(chain->SetMaximumFrameLatency(1), "SetMaximumFrameLatency");
            latency.handle = chain->GetFrameLatencyWaitableObject();
            if (!latency.handle)
                throw std::runtime_error("No frame latency handle");
        }
    }

    void createCommands() {
        D3D12_DESCRIPTOR_HEAP_DESC d{};
        d.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        d.NumDescriptors = opt.buffers;
        check(device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&heap.ptr)), "CreateDescriptorHeap");
        auto handle = firstHandle(heap.ptr);
        for (UINT i = 0; i < opt.buffers; ++i) {
            slots[i].rtv = handle;
            handle.ptr += device->GetDescriptorHandleIncrementSize(d.Type);
            check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 IID_PPV_ARGS(&slots[i].allocator.ptr)),
                  "CreateCommandAllocator");
        }
        acquire();
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slots[0].allocator.ptr, nullptr,
                                        IID_PPV_ARGS(&list.ptr)),
              "CreateCommandList");
        check(list->Close(), "Close initial list");
    }

    void acquire() {
        for (UINT i = 0; i < opt.buffers; ++i) {
            auto &s = slots[i];
            check(chain->GetBuffer(i, IID_PPV_ARGS(&s.buffer.ptr)), "GetBuffer");
            device->CreateRenderTargetView(s.buffer.ptr, nullptr, s.rtv);
        }
    }

    void wait(UINT64 value) {
        while (fence->GetCompletedValue() < value) {
            check(fence->SetEventOnCompletion(value, done.handle), "SetEventOnCompletion");
            done.wait();
        }
        if (fence->GetCompletedValue() == UINT64_MAX)
            throw std::runtime_error("Device removed");
    }

    UINT64 signal() {
        check(queue->Signal(fence.ptr, ++serial), "Queue Signal");
        return serial;
    }

    void drain() {
        wait(signal());
        pending = false;
    }

    void resize() {
        drain();
        for (auto &s : slots)
            s.buffer.reset();
        bool reduced = (resizes % 2) == 0;
        width = reduced ? (opt.width == 1 ? 2 : opt.width / 2) : opt.width;
        height = reduced ? (opt.height == 1 ? 2 : opt.height / 2) : opt.height;
        if (!SetWindowPos(window.hwnd, nullptr, 0, 0, width, height,
                          SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE))
            throw std::runtime_error("SetWindowPos failed");
        check(chain->ResizeBuffers(opt.buffers, width, height, format, flags), "ResizeBuffers");
        acquire();
        ++resizes;
    }

    Slot &render(bool capture) {
        auto &s = slots[chain->GetCurrentBackBufferIndex()];
        wait(s.completion);
        check(s.allocator->Reset(), "Allocator Reset");
        check(list->Reset(s.allocator.ptr, pipeline.state.ptr), "List Reset");
        auto target = s.buffer.ptr;
        transition(list.ptr, target, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->OMSetRenderTargets(1, &s.rtv, FALSE, nullptr);
        list->ClearRenderTargetView(s.rtv, clearColor, 0, nullptr);
        if (opt.passes)
            pipeline.draw(list.ptr, width, height, opt.passes);
        auto state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (capture) {
            transition(list.ptr, target, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            state = D3D12_RESOURCE_STATE_COPY_SOURCE;
            probe.copy(list.ptr, target);
        }
        transition(list.ptr, target, state, D3D12_RESOURCE_STATE_PRESENT);
        check(list->Close(), "Close");
        ID3D12CommandList *commands[] = {list.ptr};
        queue->ExecuteCommandLists(1, commands);
        pending = true;
        return s;
    }
};

LONGLONG now() {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

struct Samples {
    std::vector<double> frame, present, wait;
    UINT occludedFrames = 0;
    double msPerTick;
    explicit Samples(UINT count) {
        LARGE_INTEGER freq{};
        if (!QueryPerformanceFrequency(&freq))
            throw std::runtime_error("QPC unavailable");
        msPerTick = 1000.0 / freq.QuadPart;
        frame.reserve(count);
        present.reserve(count);
        wait.reserve(count);
    }

    void runFrame(Bench &b, UINT index, bool measured) {
        auto start = now();
        b.window.pump();
        if (measured && b.opt.resize && index && index % 40 == 0)
            b.resize();
        double waitMs = 0;
        if (b.opt.waitable) {
            auto before = now();
            b.latency.wait();
            waitMs = (now() - before) * msPerTick;
        }
        auto &slot = b.render(measured && b.opt.verify && index == b.opt.frames - 1);
        auto before = now();
        HRESULT hr = b.chain->Present(b.opt.sync, b.presentFlags);
        auto after = now();
        check(hr, "Present");
        slot.completion = b.signal();
        if (measured) {
            if (hr == DXGI_STATUS_OCCLUDED)
                ++occludedFrames;
            frame.push_back((now() - start) * msPerTick);
            present.push_back((after - before) * msPerTick);
            if (b.opt.waitable)
                wait.push_back(waitMs);
        }
    }
};

struct Stats {
    double mean, p50, p95, p99, maximum;
    explicit Stats(std::vector<double> &v) {
        std::sort(v.begin(), v.end());
        auto percentile = [&](size_t p) { return v[(v.size() * p - 1) / 100]; };
        mean = std::accumulate(v.begin(), v.end(), 0.0) / v.size();
        p50 = percentile(50);
        p95 = percentile(95);
        p99 = percentile(99);
        maximum = v.back();
    }
    void print(const char *name) const {
        std::cout << name << " ms (mean/p50/p95/p99/max) " << mean << " / " << p50 << " / " << p95 << " / "
                  << p99 << " / " << maximum << '\n';
    }
    void json(std::ostream &out, const char *name) const {
        out << "  \"" << name << "_mean_ms\": " << mean << ",\n"
            << "  \"" << name << "_p50_ms\": " << p50 << ",\n"
            << "  \"" << name << "_p95_ms\": " << p95 << ",\n"
            << "  \"" << name << "_p99_ms\": " << p99 << ",\n"
            << "  \"" << name << "_max_ms\": " << maximum << ",\n";
    }
};

void report(const Bench &b, Samples &samples, double seconds, const char *pixels) {
    const auto &o = b.opt;
    Stats frame(samples.frame), present(samples.present);
    double fps = o.frames / seconds;
    std::cout << std::fixed << std::setprecision(4) << "D3D12 " << o.width << "x" << o.height
              << " buffers=" << o.buffers << " sync=" << o.sync << " passes=" << o.passes
              << " tearing=" << (b.presentFlags != 0) << " waitable=" << o.waitable << " frames=" << o.frames
              << " fps=" << fps << " resizes=" << b.resizes << " occluded=" << samples.occludedFrames
              << " pixels=" << pixels << '\n';
    frame.print("Frame");
    present.print("Present");
    std::ofstream out;
    if (!o.json.empty()) {
        const std::filesystem::path path(o.json);
        if (auto parent = path.parent_path(); !parent.empty())
            std::filesystem::create_directories(parent);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out.open(path);
        out << std::boolalpha << std::setprecision(10) << "{\n  \"api\": \"d3d12\",\n"
            << "  \"width\": " << o.width << ",\n"
            << "  \"height\": " << o.height << ",\n"
            << "  \"buffers\": " << o.buffers << ",\n"
            << "  \"sync_interval\": " << o.sync << ",\n"
            << "  \"fill_passes\": " << o.passes << ",\n"
            << "  \"allow_tearing_requested\": " << o.tearing << ",\n"
            << "  \"allow_tearing_supported\": " << b.supported << ",\n"
            << "  \"allow_tearing_used\": " << (b.presentFlags != 0) << ",\n"
            << "  \"waitable_used\": " << o.waitable << ",\n"
            << "  \"resize_stress\": " << o.resize << ",\n"
            << "  \"resize_count\": " << b.resizes << ",\n"
            << "  \"warmup\": " << o.warmup << ",\n"
            << "  \"frames\": " << o.frames << ",\n"
            << "  \"occluded_frames\": " << samples.occludedFrames << ",\n"
            << "  \"duration_s\": " << seconds << ",\n"
            << "  \"fps\": " << fps << ",\n";
        frame.json(out, "frame");
        present.json(out, "present");
    }
    if (o.waitable) {
        Stats wait(samples.wait);
        wait.print("Wait");
        if (out.is_open())
            wait.json(out, "wait");
    }
    if (out.is_open()) {
        out << "  \"pixel_verification\": \"" << pixels << "\"\n}\n";
        out.close();
    }
}

int run(const Options &o) {
    Bench b(o);
    b.init();
    Samples samples(o.frames);
    for (UINT i = 0; i < o.warmup; ++i)
        samples.runFrame(b, i, false);
    auto start = now();
    for (UINT i = 0; i < o.frames; ++i)
        samples.runFrame(b, i, true);
    double seconds = (now() - start) * samples.msPerTick / 1000;
    b.drain();
    if (seconds <= 0)
        throw std::runtime_error("No elapsed time");
    bool ok = !o.verify || b.probe.matches(o.passes);
    report(b, samples, seconds, !o.verify ? "skipped" : ok ? "passed" : "failed");
    return ok ? 0 : 2;
}
} // namespace

int main(int argc, char **argv) {
    try {
        Options o;
        return parse(o, argc, argv) ? run(o) : 0;
    } catch (const std::exception &e) {
        std::cerr << "D3D12 benchmark: " << e.what() << '\n';
        return 1;
    }
}
