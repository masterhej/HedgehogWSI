// SPDX-License-Identifier: MIT
// Standalone Win32 + Direct3D 9 / Direct3D 9Ex WSI benchmark for CrossOver A/B
// testing (DXVK, WineD3D, and native Windows D3D9 / D3D9Ex).
//
// Build (MSVC x64 / x86):
//   cl /O2 /EHsc /W4 /std:c++17 tools/win_d3d9_bench.cpp ^
//      d3d9.lib user32.lib gdi32.lib

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#    define _CRT_SECURE_NO_WARNINGS
#endif

#include <d3d9.h>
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
    int ex_mode = 0;
    int width = 1280;
    int height = 720;
    double seconds = 5.0;
    double warmup = 1.0;
    int fill_passes = 1;
    int reset_stress = 0;
    std::string json_path;
    bool show_help = false;
};

struct ScreenVertex {
    float x;
    float y;
    float z;
    float rhw;
    D3DCOLOR color;
};

constexpr DWORD kScreenVertexFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;

struct D3D9Ctx {
    HWND hwnd = nullptr;
    HINSTANCE hinst = nullptr;
    IDirect3D9 *d3d9 = nullptr;
    IDirect3D9Ex *d3d9ex = nullptr;
    IDirect3DDevice9 *device = nullptr;
    IDirect3DDevice9Ex *device_ex = nullptr;
    D3DPRESENT_PARAMETERS pp{};
    UINT cur_width = 0;
    UINT cur_height = 0;
    bool using_ex = false;
    bool using_flipex = false;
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
    uint64_t reset_count = 0;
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

IDirect3DDevice9 *active_device(const D3D9Ctx &ctx) {
    if (ctx.device_ex != nullptr) {
        return static_cast<IDirect3DDevice9 *>(ctx.device_ex);
    }
    return ctx.device;
}

void print_usage() {
    std::fprintf(
        stderr,
        "Usage: win_d3d9_bench [options]\n"
        "  --sync-interval 0|1  Present interval: 0=IMMEDIATE, 1=ONE (default: 0)\n"
        "  --ex 0|1             0=D3D9(DISCARD), 1=D3D9Ex(FLIPEX->DISCARD) (default: 0)\n"
        "  --width N            Client width in pixels (default: 1280)\n"
        "  --height N           Client height in pixels (default: 720)\n"
        "  --seconds F          Measurement duration in seconds (default: 5.0)\n"
        "  --warmup F           Warmup duration in seconds (default: 1.0)\n"
        "  --fill-passes N      Fullscreen quad passes per frame (default: 1)\n"
        "  --reset-stress N     Mid-run Reset/ResetEx resize cycles (default: 0)\n"
        "  --json <path>        Write JSON summary to file in addition to stdout\n"
        "  --help               Show this help text\n");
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

bool apply_int_option(Options *opt, const char *key, const char *val, bool *matched) {
    *matched = true;
    if (std::strcmp(key, "--sync-interval") == 0) return parse_int(val, &opt->sync_interval);
    if (std::strcmp(key, "--ex") == 0) return parse_int(val, &opt->ex_mode);
    if (std::strcmp(key, "--width") == 0) return parse_int(val, &opt->width);
    if (std::strcmp(key, "--height") == 0) return parse_int(val, &opt->height);
    if (std::strcmp(key, "--fill-passes") == 0) return parse_int(val, &opt->fill_passes);
    if (std::strcmp(key, "--reset-stress") == 0) return parse_int(val, &opt->reset_stress);
    *matched = false;
    return true;
}

bool apply_option(Options *opt, const char *key, const char *val) {
    bool matched = false;
    const bool ok = apply_int_option(opt, key, val, &matched);
    if (matched) return ok;
    if (std::strcmp(key, "--seconds") == 0) return parse_double(val, &opt->seconds);
    if (std::strcmp(key, "--warmup") == 0) return parse_double(val, &opt->warmup);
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
    if (!valid_size_and_time(opt)) return false;
    if (opt.sync_interval != 0 && opt.sync_interval != 1) return false;
    if (opt.ex_mode != 0 && opt.ex_mode != 1) return false;
    if (opt.fill_passes < 1 || opt.fill_passes > 1024) return false;
    if (opt.reset_stress < 0 || opt.reset_stress > 10000) return false;
    return true;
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
        std::fprintf(stderr, "Invalid option range.\n");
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

bool create_bench_window(D3D9Ctx *ctx, int width, int height) {
    ctx->hinst = GetModuleHandleA(nullptr);
    WNDCLASSA wc{};
    wc.lpfnWndProc = bench_wnd_proc;
    wc.hInstance = ctx->hinst;
    wc.lpszClassName = "HedgehogWSID3D9BenchWnd";
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    RegisterClassA(&wc);

    RECT rc{0, 0, width, height};
    const DWORD style = WS_OVERLAPPEDWINDOW;
    AdjustWindowRect(&rc, style, FALSE);

    ctx->hwnd = CreateWindowExA(
        0, wc.lpszClassName, "HedgehogWSI D3D9 Bench", style,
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

D3DPRESENT_PARAMETERS make_present_params(
    HWND hwnd, UINT width, UINT height, int sync_interval, D3DSWAPEFFECT swap_effect) {
    D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferWidth = width;
    pp.BackBufferHeight = height;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferCount = (swap_effect == D3DSWAPEFFECT_FLIPEX) ? 2u : 1u;
    pp.MultiSampleType = D3DMULTISAMPLE_NONE;
    pp.MultiSampleQuality = 0;
    pp.SwapEffect = swap_effect;
    pp.hDeviceWindow = hwnd;
    pp.Windowed = TRUE;
    pp.EnableAutoDepthStencil = FALSE;
    pp.Flags = 0;
    pp.FullScreen_RefreshRateInHz = 0;
    pp.PresentationInterval =
        (sync_interval != 0) ? D3DPRESENT_INTERVAL_ONE : D3DPRESENT_INTERVAL_IMMEDIATE;
    return pp;
}

void configure_render_state(IDirect3DDevice9 *dev) {
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetTexture(0, nullptr);
    dev->SetFVF(kScreenVertexFvf);
}

void query_adapter_description(IDirect3D9 *d3d9, std::string *out) {
    D3DADAPTER_IDENTIFIER9 ident{};
    if (SUCCEEDED(d3d9->GetAdapterIdentifier(D3DADAPTER_DEFAULT, 0, &ident))) {
        ident.Description[MAX_DEVICE_IDENTIFIER_STRING - 1] = '\0';
        *out = ident.Description;
    }
}

HRESULT try_create_device_std(IDirect3D9 *d3d9, HWND hwnd, D3DPRESENT_PARAMETERS *pp,
                              IDirect3DDevice9 **out_dev) {
    const DWORD hw = D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE;
    HRESULT hr = d3d9->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, hw, pp, out_dev);
    if (FAILED(hr)) {
        const DWORD sw = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE;
        hr = d3d9->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, sw, pp, out_dev);
    }
    return hr;
}

HRESULT try_create_device_ex(IDirect3D9Ex *d3d9ex, HWND hwnd, D3DPRESENT_PARAMETERS *pp,
                             IDirect3DDevice9Ex **out_dev) {
    const DWORD hw = D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE;
    HRESULT hr = d3d9ex->CreateDeviceEx(
        D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, hw, pp, nullptr, out_dev);
    if (FAILED(hr)) {
        const DWORD sw = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE;
        hr = d3d9ex->CreateDeviceEx(
            D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, sw, pp, nullptr, out_dev);
    }
    return hr;
}

bool init_d3d9_standard(D3D9Ctx *ctx, const Options &opt) {
    ctx->d3d9 = Direct3DCreate9(D3D_SDK_VERSION);
    if (ctx->d3d9 == nullptr) {
        std::fprintf(stderr, "Direct3DCreate9 failed.\n");
        return false;
    }
    query_adapter_description(ctx->d3d9, &ctx->adapter_description);
    ctx->pp = make_present_params(
        ctx->hwnd, static_cast<UINT>(opt.width), static_cast<UINT>(opt.height),
        opt.sync_interval, D3DSWAPEFFECT_DISCARD);
    const HRESULT hr = try_create_device_std(ctx->d3d9, ctx->hwnd, &ctx->pp, &ctx->device);
    if (FAILED(hr) || ctx->device == nullptr) {
        std::fprintf(stderr, "IDirect3D9::CreateDevice failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        return false;
    }
    ctx->using_ex = false;
    ctx->using_flipex = false;
    return true;
}

bool init_d3d9_ex(D3D9Ctx *ctx, const Options &opt) {
    HRESULT hr = Direct3DCreate9Ex(D3D_SDK_VERSION, &ctx->d3d9ex);
    if (FAILED(hr) || ctx->d3d9ex == nullptr) {
        std::fprintf(stderr, "Direct3DCreate9Ex failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    query_adapter_description(ctx->d3d9ex, &ctx->adapter_description);

    ctx->pp = make_present_params(
        ctx->hwnd, static_cast<UINT>(opt.width), static_cast<UINT>(opt.height),
        opt.sync_interval, D3DSWAPEFFECT_FLIPEX);
    hr = try_create_device_ex(ctx->d3d9ex, ctx->hwnd, &ctx->pp, &ctx->device_ex);
    if (SUCCEEDED(hr) && ctx->device_ex != nullptr) {
        ctx->using_ex = true;
        ctx->using_flipex = true;
        return true;
    }

    ctx->pp = make_present_params(
        ctx->hwnd, static_cast<UINT>(opt.width), static_cast<UINT>(opt.height),
        opt.sync_interval, D3DSWAPEFFECT_DISCARD);
    hr = try_create_device_ex(ctx->d3d9ex, ctx->hwnd, &ctx->pp, &ctx->device_ex);
    if (FAILED(hr) || ctx->device_ex == nullptr) {
        std::fprintf(stderr, "IDirect3D9Ex::CreateDeviceEx failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        return false;
    }
    ctx->using_ex = true;
    ctx->using_flipex = false;
    return true;
}

bool init_device(D3D9Ctx *ctx, const Options &opt) {
    const bool ok = (opt.ex_mode != 0) ? init_d3d9_ex(ctx, opt) : init_d3d9_standard(ctx, opt);
    if (!ok) {
        return false;
    }
    ctx->cur_width = ctx->pp.BackBufferWidth;
    ctx->cur_height = ctx->pp.BackBufferHeight;
    configure_render_state(active_device(*ctx));
    return true;
}

void destroy_ctx(D3D9Ctx *ctx) {
    safe_release(ctx->device_ex);
    safe_release(ctx->device);
    safe_release(ctx->d3d9ex);
    safe_release(ctx->d3d9);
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

D3DCOLOR make_animated_color(float t, float phase) {
    const float r = 0.5f + 0.5f * std::sin(t * 2.5f + phase);
    const float g = 0.5f + 0.5f * std::cos(t * 1.9f - phase * 0.7f);
    const float b = 0.5f + 0.5f * std::sin(t * 3.1f + phase * 1.3f);
    const int ri = std::clamp(static_cast<int>(r * 255.0f), 0, 255);
    const int gi = std::clamp(static_cast<int>(g * 255.0f), 0, 255);
    const int bi = std::clamp(static_cast<int>(b * 255.0f), 0, 255);
    return D3DCOLOR_XRGB(ri, gi, bi);
}

bool draw_frame(D3D9Ctx *ctx, const Options &opt, float elapsed_s) {
    IDirect3DDevice9 *dev = active_device(*ctx);
    const float w = static_cast<float>(ctx->cur_width);
    const float h = static_cast<float>(ctx->cur_height);

    if (FAILED(dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB(12, 12, 20), 1.0f, 0))) {
        return false;
    }
    if (FAILED(dev->BeginScene())) {
        return false;
    }
    dev->SetFVF(kScreenVertexFvf);

    bool ok = true;
    for (int pass = 0; pass < opt.fill_passes; ++pass) {
        const float t = elapsed_s + static_cast<float>(pass) * 0.17f;
        const ScreenVertex quad[4] = {
            {-0.5f, -0.5f, 0.0f, 1.0f, make_animated_color(t, 0.0f)},
            {w - 0.5f, -0.5f, 0.0f, 1.0f, make_animated_color(t, 1.5f)},
            {-0.5f, h - 0.5f, 0.0f, 1.0f, make_animated_color(t, 3.0f)},
            {w - 0.5f, h - 0.5f, 0.0f, 1.0f, make_animated_color(t, 4.5f)},
        };
        if (FAILED(dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(ScreenVertex)))) {
            ok = false;
            break;
        }
    }
    const HRESULT end_hr = dev->EndScene();
    return ok && SUCCEEDED(end_hr);
}

bool perform_reset(D3D9Ctx *ctx, UINT target_w, UINT target_h) {
    ctx->pp.BackBufferWidth = target_w;
    ctx->pp.BackBufferHeight = target_h;
    HRESULT hr = E_FAIL;
    for (int attempt = 0; attempt < 20; ++attempt) {
        hr = (ctx->device_ex != nullptr)
                 ? ctx->device_ex->ResetEx(&ctx->pp, nullptr)
                 : ctx->device->Reset(&ctx->pp);
        if (SUCCEEDED(hr)) {
            ctx->cur_width = ctx->pp.BackBufferWidth;
            ctx->cur_height = ctx->pp.BackBufferHeight;
            configure_render_state(active_device(*ctx));
            return true;
        }
        if (hr != D3DERR_DEVICELOST) {
            break;
        }
        Sleep(10);
        if (!pump_messages()) {
            return false;
        }
    }
    std::fprintf(stderr, "D3D9 Reset/ResetEx failed: 0x%08lx\n", static_cast<unsigned long>(hr));
    return false;
}

bool present_frame(D3D9Ctx *ctx, double freq, double *out_present_ms) {
    const int64_t t0 = qpc_now();
    const HRESULT hr = (ctx->device_ex != nullptr)
                           ? ctx->device_ex->PresentEx(nullptr, nullptr, nullptr, nullptr, 0)
                           : ctx->device->Present(nullptr, nullptr, nullptr, nullptr);
    const int64_t t1 = qpc_now();
    if (out_present_ms != nullptr) {
        *out_present_ms = static_cast<double>(t1 - t0) * 1000.0 / freq;
    }
    if (hr == D3DERR_DEVICELOST) {
        return perform_reset(ctx, ctx->cur_width, ctx->cur_height);
    }
    if (FAILED(hr)) {
        std::fprintf(stderr, "D3D9 Present failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    return true;
}

bool maybe_run_stress_reset(D3D9Ctx *ctx, const Options &opt, int64_t now, int64_t measure_start,
                            double freq, uint64_t *reset_count) {
    if (opt.reset_stress <= 0 || *reset_count >= static_cast<uint64_t>(opt.reset_stress)) {
        return true;
    }
    const double step_s = opt.seconds / static_cast<double>(opt.reset_stress + 1);
    const int64_t next_target =
        measure_start + static_cast<int64_t>(static_cast<double>(*reset_count + 1) * step_s * freq);
    if (now < next_target) {
        return true;
    }
    const bool use_alt = ((*reset_count % 2) == 0);
    const UINT alt_w = static_cast<UINT>((opt.width > 64) ? (opt.width - 16) : (opt.width + 16));
    const UINT alt_h = static_cast<UINT>((opt.height > 64) ? (opt.height - 16) : (opt.height + 16));
    const UINT target_w = use_alt ? alt_w : static_cast<UINT>(opt.width);
    const UINT target_h = use_alt ? alt_h : static_cast<UINT>(opt.height);
    if (!perform_reset(ctx, target_w, target_h)) {
        return false;
    }
    ++(*reset_count);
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

bool run_warmup(D3D9Ctx *ctx, const Options &opt, int64_t origin, double freq, bool *quit) {
    const int64_t warmup_end = origin + static_cast<int64_t>(opt.warmup * freq);
    while (qpc_now() < warmup_end) {
        if (!pump_messages()) {
            *quit = true;
            return true;
        }
        const float elapsed = static_cast<float>(static_cast<double>(qpc_now() - origin) / freq);
        if (!draw_frame(ctx, opt, elapsed) || !present_frame(ctx, freq, nullptr)) {
            return false;
        }
    }
    return true;
}

bool run_benchmark(D3D9Ctx *ctx, const Options &opt, Summary *out) {
    const double freq = qpc_freq();
    const int64_t origin = qpc_now();
    bool quit = false;
    if (!run_warmup(ctx, opt, origin, freq, &quit)) return false;
    if (quit) return true;

    const int64_t measure_start = qpc_now();
    const int64_t measure_end_target = measure_start + static_cast<int64_t>(opt.seconds * freq);
    int64_t prev_end = measure_start;
    std::vector<double> frame_ms;
    std::vector<double> present_ms;
    frame_ms.reserve(4096);
    present_ms.reserve(4096);

    while (qpc_now() < measure_end_target) {
        if (!pump_messages()) break;
        const int64_t loop_now = qpc_now();
        if (!maybe_run_stress_reset(ctx, opt, loop_now, measure_start, freq, &out->reset_count)) {
            return false;
        }
        const float elapsed = static_cast<float>(static_cast<double>(qpc_now() - origin) / freq);
        double p_ms = 0.0;
        if (!draw_frame(ctx, opt, elapsed) || !present_frame(ctx, freq, &p_ms)) return false;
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

std::string format_json(const Options &opt, const D3D9Ctx &ctx, const Summary &s) {
    char buf[2048];
    const char *api = ctx.using_ex ? "d3d9ex" : "d3d9";
    const char *swap_effect = ctx.using_flipex ? "flipex" : "discard";
    const std::string adapter = json_escape(ctx.adapter_description);
    std::snprintf(
        buf, sizeof(buf),
        "{\n"
        "  \"api\": \"%s\",\n"
        "  \"adapter_description\": \"%s\",\n"
        "  \"width\": %d,\n"
        "  \"height\": %d,\n"
        "  \"sync_interval\": %d,\n"
        "  \"ex_mode\": %s,\n"
        "  \"swap_effect\": \"%s\",\n"
        "  \"fill_passes\": %d,\n"
        "  \"reset_stress\": %d,\n"
        "  \"reset_count\": %llu,\n"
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
        api, adapter.c_str(), opt.width, opt.height, opt.sync_interval,
        ctx.using_ex ? "true" : "false", swap_effect, opt.fill_passes, opt.reset_stress,
        static_cast<unsigned long long>(s.reset_count),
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

    D3D9Ctx ctx;
    const bool ready = create_bench_window(&ctx, opt.width, opt.height) &&
                       init_device(&ctx, opt);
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
