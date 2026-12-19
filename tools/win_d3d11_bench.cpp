// SPDX-License-Identifier: MIT
// Standalone Win32 + D3D11 + DXGI WSI benchmark for CrossOver A/B testing
// (DXVK, DXMT, D3DMetal, and native Windows D3D11).
//
// Build (MSVC x64):
//   cl /O2 /EHsc /W4 /std:c++17 tools/win_d3d11_bench.cpp ^
//      d3d11.lib dxgi.lib d3dcompiler.lib user32.lib gdi32.lib

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#    define _CRT_SECURE_NO_WARNINGS
#endif

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {

struct Options {
    int sync_interval = 0;
    int width = 1280;
    int height = 720;
    double seconds = 5.0;
    double warmup = 1.0;
    std::string format = "bgra8";
    int flip_model = 1;
    int fill_passes = 1;
    int max_frame_latency = 0;
    std::string json_path;
    bool show_help = false;
};

struct alignas(16) ShaderParams {
    float time_s;
    float pass_idx;
    float width;
    float height;
};

struct D3D11Ctx {
    HWND hwnd = nullptr;
    HINSTANCE hinst = nullptr;
    IDXGIFactory1 *factory1 = nullptr;
    IDXGIAdapter1 *adapter1 = nullptr;
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
    IDXGISwapChain *swapchain = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    ID3D11Buffer *cbuf = nullptr;
    ID3D11RasterizerState *rs = nullptr;
    bool tearing_supported = false;
    bool tearing_used = false;
    std::string adapter_description;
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
    MetricStats present;
};

template <typename T>
void safe_release(T *&ptr) {
    if (ptr != nullptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

void print_usage() {
    std::fprintf(
        stderr,
        "Usage: win_d3d11_bench [options]\n"
        "  --sync-interval 0|1           DXGI Present sync interval (default: 0)\n"
        "  --width N                     Client width in pixels (default: 1280)\n"
        "  --height N                    Client height in pixels (default: 720)\n"
        "  --seconds F                   Measurement duration in seconds (default: 5.0)\n"
        "  --warmup F                    Warmup duration in seconds (default: 1.0)\n"
        "  --format bgra8|rgba16f|rgb10a2 Backbuffer DXGI format (default: bgra8)\n"
        "  --flip-model 0|1              1=FLIP_DISCARD(+ALLOW_TEARING), 0=DISCARD (default: 1)\n"
        "  --fill-passes N               Fullscreen triangle passes per frame (default: 1)\n"
        "  --max-frame-latency N         IDXGIDevice1::SetMaximumFrameLatency if >0 (default: 0)\n"
        "  --json <path>                 Write JSON summary to file in addition to stdout\n");
}

bool parse_int(const char *text, int *out) {
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    char *end = nullptr;
    const long v = std::strtol(text, &end, 10);
    if (end == text || end == nullptr || *end != '\0') {
        return false;
    }
    *out = static_cast<int>(v);
    return true;
}

bool parse_double(const char *text, double *out) {
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    char *end = nullptr;
    const double v = std::strtod(text, &end);
    if (end == text || end == nullptr || *end != '\0' || !std::isfinite(v)) {
        return false;
    }
    *out = v;
    return true;
}

bool parse_format(const std::string &name, DXGI_FORMAT *out) {
    if (name == "bgra8") {
        *out = DXGI_FORMAT_B8G8R8A8_UNORM;
        return true;
    }
    if (name == "rgba16f") {
        *out = DXGI_FORMAT_R16G16B16A16_FLOAT;
        return true;
    }
    if (name == "rgb10a2") {
        *out = DXGI_FORMAT_R10G10B10A2_UNORM;
        return true;
    }
    return false;
}

bool apply_int_option(Options *opt, const char *key, const char *val, bool *matched) {
    *matched = true;
    if (std::strcmp(key, "--sync-interval") == 0) return parse_int(val, &opt->sync_interval);
    if (std::strcmp(key, "--width") == 0) return parse_int(val, &opt->width);
    if (std::strcmp(key, "--height") == 0) return parse_int(val, &opt->height);
    if (std::strcmp(key, "--flip-model") == 0) return parse_int(val, &opt->flip_model);
    if (std::strcmp(key, "--fill-passes") == 0) return parse_int(val, &opt->fill_passes);
    if (std::strcmp(key, "--max-frame-latency") == 0) return parse_int(val, &opt->max_frame_latency);
    *matched = false;
    return true;
}

bool apply_option(Options *opt, const char *key, const char *val) {
    bool matched = false;
    const bool ok = apply_int_option(opt, key, val, &matched);
    if (matched) return ok;
    if (std::strcmp(key, "--seconds") == 0) return parse_double(val, &opt->seconds);
    if (std::strcmp(key, "--warmup") == 0) return parse_double(val, &opt->warmup);
    if (std::strcmp(key, "--format") == 0) {
        opt->format = val;
        return true;
    }
    if (std::strcmp(key, "--json") == 0) {
        opt->json_path = val;
        return true;
    }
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
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    if (!valid_size_and_time(opt)) return false;
    if (opt.sync_interval != 0 && opt.sync_interval != 1) return false;
    if (opt.flip_model != 0 && opt.flip_model != 1) return false;
    if (opt.fill_passes < 1 || opt.fill_passes > 1024) return false;
    if (opt.max_frame_latency < 0 || opt.max_frame_latency > 16) return false;
    return parse_format(opt.format, &fmt);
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
        std::fprintf(stderr, "Invalid option range or format.\n");
        return false;
    }
    return true;
}

LRESULT CALLBACK bench_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_CLOSE || msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

bool create_bench_window(D3D11Ctx *ctx, int width, int height) {
    ctx->hinst = GetModuleHandleA(nullptr);
    WNDCLASSA wc{};
    wc.lpfnWndProc = bench_wnd_proc;
    wc.hInstance = ctx->hinst;
    wc.lpszClassName = "HedgehogWSID3D11BenchWnd";
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    RegisterClassA(&wc);

    RECT rc{0, 0, width, height};
    const DWORD style = WS_OVERLAPPEDWINDOW;
    AdjustWindowRect(&rc, style, FALSE);

    ctx->hwnd = CreateWindowExA(
        0, wc.lpszClassName, "HedgehogWSI D3D11 Bench", style,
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
        if (msg.message == WM_QUIT) {
            return false;
        }
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return true;
}

std::string wide_to_utf8(const wchar_t *wstr) {
    if (wstr == nullptr || wstr[0] == L'\0') {
        return "";
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return "";
    }
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, &out[0], needed, nullptr, nullptr);
    return out;
}

bool query_tearing_support(IDXGIFactory1 *factory1) {
    IDXGIFactory5 *factory5 = nullptr;
    if (FAILED(factory1->QueryInterface(IID_PPV_ARGS(&factory5))) || factory5 == nullptr) {
        return false;
    }
    BOOL allow = FALSE;
    const HRESULT hr = factory5->CheckFeatureSupport(
        DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow));
    safe_release(factory5);
    return SUCCEEDED(hr) && (allow != FALSE);
}

bool init_device(D3D11Ctx *ctx, const Options &opt) {
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&ctx->factory1));
    if (FAILED(hr)) {
        std::fprintf(stderr, "CreateDXGIFactory1 failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    ctx->tearing_supported = query_tearing_support(ctx->factory1);
    ctx->factory1->EnumAdapters1(0, &ctx->adapter1);

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    const D3D_DRIVER_TYPE drv =
        (ctx->adapter1 != nullptr) ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
    hr = D3D11CreateDevice(
        ctx->adapter1, drv, nullptr, 0, levels, 3, D3D11_SDK_VERSION,
        &ctx->device, nullptr, &ctx->context);
    if (FAILED(hr)) {
        std::fprintf(stderr, "D3D11CreateDevice failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    if (ctx->adapter1 != nullptr) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(ctx->adapter1->GetDesc1(&desc))) {
            ctx->adapter_description = wide_to_utf8(desc.Description);
        }
    }
    if (opt.max_frame_latency > 0) {
        IDXGIDevice1 *dev1 = nullptr;
        if (SUCCEEDED(ctx->device->QueryInterface(IID_PPV_ARGS(&dev1))) && dev1 != nullptr) {
            dev1->SetMaximumFrameLatency(static_cast<UINT>(opt.max_frame_latency));
            safe_release(dev1);
        }
    }
    return true;
}

bool create_flip_swapchain(D3D11Ctx *ctx, const Options &opt, DXGI_FORMAT fmt) {
    IDXGIFactory2 *factory2 = nullptr;
    HRESULT hr = ctx->factory1->QueryInterface(IID_PPV_ARGS(&factory2));
    if (FAILED(hr) || factory2 == nullptr) {
        std::fprintf(stderr, "IDXGIFactory2 unavailable for flip model.\n");
        return false;
    }
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = static_cast<UINT>(opt.width);
    desc.Height = static_cast<UINT>(opt.height);
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 3;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = ctx->tearing_supported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;

    IDXGISwapChain1 *sc1 = nullptr;
    hr = factory2->CreateSwapChainForHwnd(ctx->device, ctx->hwnd, &desc, nullptr, nullptr, &sc1);
    if (FAILED(hr) && desc.Flags != 0u) {
        desc.Flags = 0u;
        hr = factory2->CreateSwapChainForHwnd(ctx->device, ctx->hwnd, &desc, nullptr, nullptr, &sc1);
    }
    safe_release(factory2);
    if (FAILED(hr) || sc1 == nullptr) {
        std::fprintf(stderr, "CreateSwapChainForHwnd(FLIP_DISCARD) failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        return false;
    }
    ctx->swapchain = sc1;
    ctx->tearing_used = (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0u;
    return true;
}

bool create_discard_swapchain(D3D11Ctx *ctx, const Options &opt, DXGI_FORMAT fmt) {
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferCount = 2;
    desc.BufferDesc.Width = static_cast<UINT>(opt.width);
    desc.BufferDesc.Height = static_cast<UINT>(opt.height);
    desc.BufferDesc.Format = fmt;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = ctx->hwnd;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const HRESULT hr = ctx->factory1->CreateSwapChain(ctx->device, &desc, &ctx->swapchain);
    if (FAILED(hr) || ctx->swapchain == nullptr) {
        std::fprintf(stderr, "CreateSwapChain(DISCARD) failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        return false;
    }
    ctx->tearing_used = false;
    return true;
}

bool init_swapchain_and_rtv(D3D11Ctx *ctx, const Options &opt) {
    DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    parse_format(opt.format, &fmt);
    const bool ok = (opt.flip_model != 0)
                        ? create_flip_swapchain(ctx, opt, fmt)
                        : create_discard_swapchain(ctx, opt, fmt);
    if (!ok) {
        return false;
    }
    ctx->factory1->MakeWindowAssociation(ctx->hwnd, DXGI_MWA_NO_ALT_ENTER);

    ID3D11Texture2D *backbuf = nullptr;
    HRESULT hr = ctx->swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuf));
    if (FAILED(hr) || backbuf == nullptr) {
        std::fprintf(stderr, "SwapChain::GetBuffer failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    hr = ctx->device->CreateRenderTargetView(backbuf, nullptr, &ctx->rtv);
    safe_release(backbuf);
    if (FAILED(hr)) {
        std::fprintf(stderr, "CreateRenderTargetView failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    return true;
}

bool compile_hlsl(const char *src, const char *entry, const char *target, ID3DBlob **out_blob) {
    ID3DBlob *err = nullptr;
    const HRESULT hr = D3DCompile(
        src, std::strlen(src), nullptr, nullptr, nullptr, entry, target,
        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out_blob, &err);
    if (FAILED(hr)) {
        if (err != nullptr) {
            std::fprintf(stderr, "D3DCompile(%s) error: %.*s\n", target,
                         static_cast<int>(err->GetBufferSize()),
                         static_cast<const char *>(err->GetBufferPointer()));
        }
        safe_release(err);
        return false;
    }
    safe_release(err);
    return true;
}

bool init_pipeline(D3D11Ctx *ctx) {
    static const char kVsSrc[] =
        "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "VSOut main(uint id : SV_VertexID) {\n"
        "  VSOut o;\n"
        "  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
        "  o.pos = float4(p, 0.0, 1.0);\n"
        "  o.uv = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);\n"
        "  return o;\n"
        "}\n";
    static const char kPsSrc[] =
        "cbuffer Params : register(b0) {\n"
        "  float time_s; float pass_idx; float width; float height;\n"
        "};\n"
        "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
        "  float t = time_s + pass_idx * 0.17;\n"
        "  float r = 0.5 + 0.5 * sin(uv.x * 12.0 + t * 2.5);\n"
        "  float g = 0.5 + 0.5 * cos(uv.y * 10.0 - t * 1.9);\n"
        "  float b = 0.5 + 0.5 * sin((uv.x + uv.y) * 8.0 + t * 3.1);\n"
        "  return float4(r, g, b, 1.0);\n"
        "}\n";

    ID3DBlob *vs_blob = nullptr;
    ID3DBlob *ps_blob = nullptr;
    if (!compile_hlsl(kVsSrc, "main", "vs_4_0", &vs_blob) ||
        !compile_hlsl(kPsSrc, "main", "ps_4_0", &ps_blob)) {
        safe_release(vs_blob);
        safe_release(ps_blob);
        return false;
    }
    const HRESULT hvs = ctx->device->CreateVertexShader(
        vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &ctx->vs);
    const HRESULT hps = ctx->device->CreatePixelShader(
        ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &ctx->ps);
    safe_release(vs_blob);
    safe_release(ps_blob);
    if (FAILED(hvs) || FAILED(hps)) {
        std::fprintf(stderr, "CreateVertexShader/CreatePixelShader failed.\n");
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(ShaderParams);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ctx->device->CreateBuffer(&cbd, nullptr, &ctx->cbuf))) {
        std::fprintf(stderr, "CreateBuffer(cbuf) failed.\n");
        return false;
    }

    D3D11_RASTERIZER_DESC rsd{};
    rsd.FillMode = D3D11_FILL_SOLID;
    rsd.CullMode = D3D11_CULL_NONE;
    rsd.DepthClipEnable = TRUE;
    if (FAILED(ctx->device->CreateRasterizerState(&rsd, &ctx->rs))) {
        std::fprintf(stderr, "CreateRasterizerState failed.\n");
        return false;
    }
    return true;
}

void destroy_ctx(D3D11Ctx *ctx) {
    if (ctx->context != nullptr) {
        ctx->context->ClearState();
        ctx->context->Flush();
    }
    safe_release(ctx->rs);
    safe_release(ctx->cbuf);
    safe_release(ctx->ps);
    safe_release(ctx->vs);
    safe_release(ctx->rtv);
    safe_release(ctx->swapchain);
    safe_release(ctx->context);
    safe_release(ctx->device);
    safe_release(ctx->adapter1);
    safe_release(ctx->factory1);
    if (ctx->hwnd != nullptr) {
        DestroyWindow(ctx->hwnd);
        ctx->hwnd = nullptr;
    }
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

bool draw_frame(D3D11Ctx *ctx, const Options &opt, float elapsed_s) {
    const float clear_col[4] = {0.05f, 0.05f, 0.08f, 1.0f};
    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(opt.width);
    vp.Height = static_cast<float>(opt.height);
    vp.MaxDepth = 1.0f;

    ctx->context->OMSetRenderTargets(1, &ctx->rtv, nullptr);
    ctx->context->ClearRenderTargetView(ctx->rtv, clear_col);
    ctx->context->RSSetViewports(1, &vp);
    ctx->context->RSSetState(ctx->rs);
    ctx->context->IASetInputLayout(nullptr);
    ctx->context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->context->VSSetShader(ctx->vs, nullptr, 0);
    ctx->context->PSSetShader(ctx->ps, nullptr, 0);
    ctx->context->PSSetConstantBuffers(0, 1, &ctx->cbuf);

    for (int pass = 0; pass < opt.fill_passes; ++pass) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->context->Map(ctx->cbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            return false;
        }
        auto *params = static_cast<ShaderParams *>(mapped.pData);
        params->time_s = elapsed_s;
        params->pass_idx = static_cast<float>(pass);
        params->width = static_cast<float>(opt.width);
        params->height = static_cast<float>(opt.height);
        ctx->context->Unmap(ctx->cbuf, 0);
        ctx->context->Draw(3, 0);
    }
    return true;
}

bool present_frame(D3D11Ctx *ctx, const Options &opt, double freq, double *out_present_ms) {
    const UINT flags = (ctx->tearing_used && opt.sync_interval == 0) ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    const int64_t t0 = qpc_now();
    const HRESULT hr = ctx->swapchain->Present(static_cast<UINT>(opt.sync_interval), flags);
    const int64_t t1 = qpc_now();
    if (out_present_ms != nullptr) {
        *out_present_ms = static_cast<double>(t1 - t0) * 1000.0 / freq;
    }
    if (FAILED(hr)) {
        std::fprintf(stderr, "IDXGISwapChain::Present failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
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

bool run_benchmark(D3D11Ctx *ctx, const Options &opt, Summary *out) {
    const double freq = qpc_freq();
    const int64_t origin = qpc_now();
    const int64_t warmup_end = origin + static_cast<int64_t>(opt.warmup * freq);

    while (qpc_now() < warmup_end) {
        if (!pump_messages()) return true;
        const float elapsed = static_cast<float>(static_cast<double>(qpc_now() - origin) / freq);
        if (!draw_frame(ctx, opt, elapsed) || !present_frame(ctx, opt, freq, nullptr)) return false;
    }

    const int64_t measure_start = qpc_now();
    const int64_t measure_end_target = measure_start + static_cast<int64_t>(opt.seconds * freq);
    int64_t prev_end = measure_start;
    std::vector<double> frame_ms;
    std::vector<double> present_ms;
    frame_ms.reserve(4096);
    present_ms.reserve(4096);

    while (qpc_now() < measure_end_target) {
        if (!pump_messages()) break;
        const float elapsed = static_cast<float>(static_cast<double>(qpc_now() - origin) / freq);
        double p_ms = 0.0;
        if (!draw_frame(ctx, opt, elapsed) || !present_frame(ctx, opt, freq, &p_ms)) return false;
        const int64_t now = qpc_now();
        frame_ms.push_back(static_cast<double>(now - prev_end) * 1000.0 / freq);
        present_ms.push_back(p_ms);
        prev_end = now;
    }

    out->frames = frame_ms.size();
    out->duration_s = static_cast<double>(prev_end - measure_start) / freq;
    out->fps = (out->duration_s > 0.0) ? (static_cast<double>(out->frames) / out->duration_s) : 0.0;
    out->low1_fps = compute_low1_fps(frame_ms);
    out->frame = compute_metric_stats(frame_ms);
    out->present = compute_metric_stats(present_ms);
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

std::string format_json(const Options &opt, const D3D11Ctx &ctx, const Summary &s) {
    char buf[2048];
    const char *swap_effect = (opt.flip_model != 0) ? "flip_discard" : "discard";
    const std::string adapter = json_escape(ctx.adapter_description);
    std::snprintf(
        buf, sizeof(buf),
        "{\n"
        "  \"api\": \"d3d11\",\n"
        "  \"adapter_description\": \"%s\",\n"
        "  \"width\": %d,\n"
        "  \"height\": %d,\n"
        "  \"format\": \"%s\",\n"
        "  \"sync_interval\": %d,\n"
        "  \"flip_model\": %s,\n"
        "  \"swap_effect\": \"%s\",\n"
        "  \"allow_tearing_supported\": %s,\n"
        "  \"allow_tearing_used\": %s,\n"
        "  \"fill_passes\": %d,\n"
        "  \"max_frame_latency\": %d,\n"
        "  \"frames\": %llu,\n"
        "  \"duration_s\": %.6f,\n"
        "  \"fps\": %.3f,\n"
        "  \"low1_fps\": %.3f,\n"
        "  \"frame_p50_ms\": %.4f,\n"
        "  \"frame_p95_ms\": %.4f,\n"
        "  \"frame_p99_ms\": %.4f,\n"
        "  \"present_mean_ms\": %.4f,\n"
        "  \"present_p95_ms\": %.4f,\n"
        "  \"present_p99_ms\": %.4f\n"
        "}\n",
        adapter.c_str(), opt.width, opt.height, opt.format.c_str(), opt.sync_interval,
        opt.flip_model != 0 ? "true" : "false", swap_effect,
        ctx.tearing_supported ? "true" : "false", ctx.tearing_used ? "true" : "false",
        opt.fill_passes, opt.max_frame_latency,
        static_cast<unsigned long long>(s.frames), s.duration_s, s.fps, s.low1_fps,
        s.frame.p50_ms, s.frame.p95_ms, s.frame.p99_ms,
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

    D3D11Ctx ctx;
    const bool ready = create_bench_window(&ctx, opt.width, opt.height) &&
                       init_device(&ctx, opt) &&
                       init_swapchain_and_rtv(&ctx, opt) &&
                       init_pipeline(&ctx);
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
