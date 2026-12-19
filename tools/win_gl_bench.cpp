// SPDX-License-Identifier: MIT
// Standalone Windows OpenGL (WGL) presentation benchmark for HedgehogWSI.
// Compiles with zero external dependencies (-lopengl32 -lgdi32 -luser32) for
// both x86_64 and x86 (32-bit WoW64) under llvm-mingw or MSVC.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <GL/gl.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

// Minimal WGL / OpenGL 2.0+ declarations so this compiles cleanly with only
// stock Windows <GL/gl.h> headers and zero third-party GL loader libraries.
typedef BOOL(WINAPI *PFNWGLSWAPINTERVALEXTPROC)(int interval);
typedef int(WINAPI *PFNWGLGETSWAPINTERVALEXTPROC)(void);
typedef HGLRC(WINAPI *PFNWGLCREATECONTEXTATTRIBSARBPROC)(HDC hDC,
                                                         HGLRC hShareContext,
                                                         const int *attribList);

#ifndef WGL_CONTEXT_MAJOR_VERSION_ARB
#define WGL_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB 0x2092
#define WGL_CONTEXT_PROFILE_MASK_ARB 0x9126
#define WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB 0x00000002
#endif

struct BenchConfig {
    int width = 1280;
    int height = 720;
    int sync_interval = 0;
    int fill_passes = 4;
    int resize_stress = 0;
    bool verify_readback = false;
    bool json_output = false;
    double warmup_sec = 0.5;
    double duration_sec = 3.0;
};

struct BenchStats {
    uint64_t frames = 0;
    double elapsed_sec = 0.0;
    double fps = 0.0;
    double avg_frame_ms = 0.0;
    double p50_ms = 0.0;
    double p99_ms = 0.0;
    double low1_fps = 0.0;
    double avg_swap_ms = 0.0;
    int actual_interval = -1;
    bool readback_checked = false;
    bool readback_ok = true;
    uint32_t readback_rgba = 0;
    std::string vendor;
    std::string renderer;
    std::string version;
};

static bool g_should_quit = false;
static int g_client_width = 1280;
static int g_client_height = 720;

static LRESULT CALLBACK bench_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CLOSE:
        case WM_DESTROY:
            g_should_quit = true;
            PostQuitMessage(0);
            return 0;
        case WM_SIZE:
            g_client_width = LOWORD(lp);
            g_client_height = HIWORD(lp);
            return 0;
        default:
            return DefWindowProcA(hwnd, msg, wp, lp);
    }
}

static void print_usage(const char *prog) {
    std::fprintf(stderr,
                 "Usage: %s [options]\n"
                 "  --width N            Window width (default 1280)\n"
                 "  --height N           Window height (default 720)\n"
                 "  --sync-interval 0|1  wglSwapIntervalEXT value (default 0)\n"
                 "  --fill-passes N      Fullscreen blended quad passes per frame (default 4)\n"
                 "  --resize-stress N    Resize window every N frames (default 0 = off)\n"
                 "  --verify-readback 0|1 Verify glReadPixels matches rendered frame (default 0)\n"
                 "  --warmup-sec F       Warmup seconds (default 0.5)\n"
                 "  --duration-sec F     Measured seconds (default 3.0)\n"
                 "  --json               Emit JSON summary on stdout\n",
                 prog);
}

static bool parse_args(int argc, char **argv, BenchConfig *cfg) {
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        auto need_val = [&](const char *flag) -> const char * {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for %s\n", flag);
                return nullptr;
            }
            return argv[++i];
        };
        if (std::strcmp(arg, "--width") == 0) {
            const char *v = need_val(arg);
            if (!v) return false;
            cfg->width = std::max(64, std::atoi(v));
        } else if (std::strcmp(arg, "--height") == 0) {
            const char *v = need_val(arg);
            if (!v) return false;
            cfg->height = std::max(64, std::atoi(v));
        } else if (std::strcmp(arg, "--sync-interval") == 0) {
            const char *v = need_val(arg);
            if (!v) return false;
            cfg->sync_interval = std::max(0, std::atoi(v));
        } else if (std::strcmp(arg, "--fill-passes") == 0) {
            const char *v = need_val(arg);
            if (!v) return false;
            cfg->fill_passes = std::max(1, std::atoi(v));
        } else if (std::strcmp(arg, "--resize-stress") == 0) {
            const char *v = need_val(arg);
            if (!v) return false;
            cfg->resize_stress = std::max(0, std::atoi(v));
        } else if (std::strcmp(arg, "--verify-readback") == 0) {
            const char *v = need_val(arg);
            if (!v) return false;
            cfg->verify_readback = std::atoi(v) != 0;
        } else if (std::strcmp(arg, "--warmup-sec") == 0) {
            const char *v = need_val(arg);
            if (!v) return false;
            cfg->warmup_sec = std::max(0.0, std::atof(v));
        } else if (std::strcmp(arg, "--duration-sec") == 0) {
            const char *v = need_val(arg);
            if (!v) return false;
            cfg->duration_sec = std::max(0.2, std::atof(v));
        } else if (std::strcmp(arg, "--json") == 0) {
            cfg->json_output = true;
        } else if (std::strcmp(arg, "-h") == 0 || std::strcmp(arg, "--help") == 0) {
            print_usage(argv[0]);
            std::exit(0);
        } else {
            std::fprintf(stderr, "Unknown option: %s\n", arg);
            return false;
        }
    }
    return true;
}

static double qpc_now_sec(double inv_freq) {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return static_cast<double>(li.QuadPart) * inv_freq;
}

static void pump_messages() {
    MSG msg;
    while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            g_should_quit = true;
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

static HWND create_bench_window(HINSTANCE inst, int width, int height) {
    WNDCLASSA wc = {};
    wc.style = CS_OWNDC | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = bench_wndproc;
    wc.hInstance = inst;
    wc.lpszClassName = "HedgehogWSIOpenGLBench";
    RegisterClassA(&wc);

    RECT rc = {0, 0, width, height};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowA(wc.lpszClassName, "HedgehogWSI OpenGL Benchmark",
                              WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              CW_USEDEFAULT, CW_USEDEFAULT,
                              rc.right - rc.left, rc.bottom - rc.top,
                              nullptr, nullptr, inst, nullptr);
    if (hwnd) {
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
    }
    return hwnd;
}

static HGLRC create_gl_context(HDC hdc) {
    PIXELFORMATDESCRIPTOR pfd = {};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    pfd.iLayerType = PFD_MAIN_PLANE;

    int pf = ChoosePixelFormat(hdc, &pfd);
    if (pf == 0 || !SetPixelFormat(hdc, pf, &pfd)) {
        std::fprintf(stderr, "Failed to set WGL pixel format (err=%lu)\n",
                     static_cast<unsigned long>(GetLastError()));
        return nullptr;
    }

    HGLRC legacy = wglCreateContext(hdc);
    if (!legacy || !wglMakeCurrent(hdc, legacy)) {
        std::fprintf(stderr, "Failed to create legacy WGL context (err=%lu)\n",
                     static_cast<unsigned long>(GetLastError()));
        if (legacy) wglDeleteContext(legacy);
        return nullptr;
    }

    // Upgrade to highest available Compatibility profile (e.g. OpenGL 4.6 under Zink)
    // while keeping compatibility drawing commands available across all GL versions.
    auto create_attribs = reinterpret_cast<PFNWGLCREATECONTEXTATTRIBSARBPROC>(
        wglGetProcAddress("wglCreateContextAttribsARB"));
    if (create_attribs) {
        const int versions[][2] = {{4, 6}, {4, 5}, {4, 1}, {3, 3}};
        for (const auto &v : versions) {
            const int attribs[] = {
                WGL_CONTEXT_MAJOR_VERSION_ARB, v[0],
                WGL_CONTEXT_MINOR_VERSION_ARB, v[1],
                WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB,
                0
            };
            HGLRC modern = create_attribs(hdc, nullptr, attribs);
            if (modern) {
                if (wglMakeCurrent(hdc, modern)) {
                    wglDeleteContext(legacy);
                    return modern;
                }
                wglDeleteContext(modern);
            }
        }
    }
    return legacy;
}

static void render_frame(uint64_t frame_idx, int fill_passes, bool solid_readback) {
    int w = std::max(1, g_client_width);
    int h = std::max(1, g_client_height);
    glViewport(0, 0, w, h);

    if (solid_readback) {
        glDisable(GL_BLEND);
        glClearColor(0.25f, 0.50f, 0.75f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        return;
    }

    float phase = static_cast<float>(frame_idx % 240) / 240.0f;
    glDisable(GL_DEPTH_TEST);
    glClearColor(0.08f + 0.15f * phase, 0.12f, 0.24f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    for (int p = 0; p < fill_passes; ++p) {
        float t = phase + static_cast<float>(p) * 0.031f;
        float r = 0.5f + 0.45f * std::sin(t * 6.2831853f);
        float g = 0.5f + 0.45f * std::sin(t * 6.2831853f + 2.094f);
        float b = 0.5f + 0.45f * std::sin(t * 6.2831853f + 4.188f);
        float inset = static_cast<float>(p % 8) * 0.015f;
        glBegin(GL_TRIANGLES);
        glColor4f(r, g, b, 0.22f);
        glVertex2f(-1.0f + inset, -1.0f + inset);
        glColor4f(g, b, r, 0.22f);
        glVertex2f(1.0f - inset, -1.0f + inset);
        glColor4f(b, r, g, 0.22f);
        glVertex2f(1.0f - inset, 1.0f - inset);

        glColor4f(r, g, b, 0.22f);
        glVertex2f(-1.0f + inset, -1.0f + inset);
        glColor4f(b, r, g, 0.22f);
        glVertex2f(1.0f - inset, 1.0f - inset);
        glColor4f(g, r, b, 0.22f);
        glVertex2f(-1.0f + inset, 1.0f - inset);
        glEnd();
    }
    glDisable(GL_BLEND);
}

static bool verify_pixel_readback(uint32_t *out_rgba) {
    render_frame(0, 1, true);
    glFinish();
    unsigned char px[4] = {0, 0, 0, 0};
    int cx = std::max(0, g_client_width / 2);
    int cy = std::max(0, g_client_height / 2);
    glReadPixels(cx, cy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    *out_rgba = (static_cast<uint32_t>(px[0]) << 24) |
                (static_cast<uint32_t>(px[1]) << 16) |
                (static_cast<uint32_t>(px[2]) << 8) |
                static_cast<uint32_t>(px[3]);
    auto close_to = [](int got, int expect) { return std::abs(got - expect) <= 4; };
    return close_to(px[0], 64) && close_to(px[1], 128) && close_to(px[2], 191);
}

static std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (static_cast<unsigned char>(c) >= 0x20) {
            out.push_back(c);
        }
    }
    return out;
}

static void print_results(const BenchConfig &cfg, const BenchStats &st) {
    if (cfg.json_output) {
        std::printf(
            "{\"vendor\":\"%s\",\"renderer\":\"%s\",\"version\":\"%s\","
            "\"arch\":\"%s\",\"width\":%d,\"height\":%d,\"sync_interval\":%d,"
            "\"actual_interval\":%d,\"fill_passes\":%d,\"resize_stress\":%d,"
            "\"frames\":%llu,\"elapsed_sec\":%.4f,\"fps\":%.2f,"
            "\"avg_frame_ms\":%.4f,\"p50_ms\":%.4f,\"p99_ms\":%.4f,"
            "\"low1_fps\":%.2f,\"avg_swap_ms\":%.4f,"
            "\"readback_checked\":%s,\"readback_ok\":%s,\"readback_rgba\":\"0x%08x\"}\n",
            json_escape(st.vendor).c_str(),
            json_escape(st.renderer).c_str(),
            json_escape(st.version).c_str(),
            sizeof(void *) == 8 ? "x64" : "x86",
            cfg.width, cfg.height, cfg.sync_interval, st.actual_interval,
            cfg.fill_passes, cfg.resize_stress,
            static_cast<unsigned long long>(st.frames),
            st.elapsed_sec, st.fps, st.avg_frame_ms, st.p50_ms, st.p99_ms,
            st.low1_fps, st.avg_swap_ms,
            st.readback_checked ? "true" : "false",
            st.readback_ok ? "true" : "false",
            st.readback_rgba);
        return;
    }

    std::printf("GL_VENDOR=%s\nGL_RENDERER=%s\nGL_VERSION=%s\n",
                st.vendor.c_str(), st.renderer.c_str(), st.version.c_str());
    std::printf("arch=%s size=%dx%d sync_interval=%d (actual=%d) fill_passes=%d resize_stress=%d\n",
                sizeof(void *) == 8 ? "x64" : "x86",
                cfg.width, cfg.height, cfg.sync_interval, st.actual_interval,
                cfg.fill_passes, cfg.resize_stress);
    std::printf("frames=%llu elapsed=%.3fs fps=%.2f low1_fps=%.2f p50=%.3fms p99=%.3fms avg_swap=%.3fms",
                static_cast<unsigned long long>(st.frames),
                st.elapsed_sec, st.fps, st.low1_fps, st.p50_ms, st.p99_ms, st.avg_swap_ms);
    if (st.readback_checked) {
        std::printf(" readback=%s (0x%08x)", st.readback_ok ? "PASS" : "FAIL", st.readback_rgba);
    }
    std::printf("\n");
}

}  // namespace

int main(int argc, char **argv) {
    BenchConfig cfg;
    if (!parse_args(argc, argv, &cfg)) {
        print_usage(argv[0]);
        return 2;
    }

    g_client_width = cfg.width;
    g_client_height = cfg.height;

    HINSTANCE inst = GetModuleHandleA(nullptr);
    HWND hwnd = create_bench_window(inst, cfg.width, cfg.height);
    if (!hwnd) {
        std::fprintf(stderr, "Failed to create Win32 window\n");
        return 1;
    }

    HDC hdc = GetDC(hwnd);
    HGLRC hglrc = create_gl_context(hdc);
    if (!hglrc) {
        ReleaseDC(hwnd, hdc);
        DestroyWindow(hwnd);
        return 1;
    }

    BenchStats st;
    const char *v = reinterpret_cast<const char *>(glGetString(GL_VENDOR));
    const char *r = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
    const char *ver = reinterpret_cast<const char *>(glGetString(GL_VERSION));
    st.vendor = v ? v : "unknown";
    st.renderer = r ? r : "unknown";
    st.version = ver ? ver : "unknown";

    auto set_swap_interval = reinterpret_cast<PFNWGLSWAPINTERVALEXTPROC>(
        wglGetProcAddress("wglSwapIntervalEXT"));
    auto get_swap_interval = reinterpret_cast<PFNWGLGETSWAPINTERVALEXTPROC>(
        wglGetProcAddress("wglGetSwapIntervalEXT"));
    if (set_swap_interval) {
        set_swap_interval(cfg.sync_interval);
    }
    if (get_swap_interval) {
        st.actual_interval = get_swap_interval();
    }

    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    double inv_freq = 1.0 / static_cast<double>(freq.QuadPart);

    // Warmup phase
    double start_warm = qpc_now_sec(inv_freq);
    uint64_t frame_idx = 0;
    while (!g_should_quit && (qpc_now_sec(inv_freq) - start_warm) < cfg.warmup_sec) {
        pump_messages();
        render_frame(frame_idx++, cfg.fill_passes, false);
        SwapBuffers(hdc);
    }

    if (cfg.verify_readback) {
        st.readback_checked = true;
        st.readback_ok = verify_pixel_readback(&st.readback_rgba);
        SwapBuffers(hdc);
    }

    // Measured phase
    std::vector<double> frame_ms;
    frame_ms.reserve(16384);
    double swap_ms_sum = 0.0;
    double measure_start = qpc_now_sec(inv_freq);
    double prev_t = measure_start;
    int resize_step = 0;

    while (!g_should_quit) {
        pump_messages();
        if (cfg.resize_stress > 0 && st.frames > 0 && (st.frames % cfg.resize_stress) == 0) {
            resize_step = (resize_step + 1) % 3;
            int rw = cfg.width - resize_step * 96;
            int rh = cfg.height - resize_step * 54;
            SetWindowPos(hwnd, nullptr, 0, 0, rw, rh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            pump_messages();
        }

        render_frame(frame_idx++, cfg.fill_passes, false);
        double t_swap0 = qpc_now_sec(inv_freq);
        SwapBuffers(hdc);
        double t_now = qpc_now_sec(inv_freq);

        double dt_ms = (t_now - prev_t) * 1000.0;
        swap_ms_sum += (t_now - t_swap0) * 1000.0;
        frame_ms.push_back(dt_ms);
        st.frames++;
        prev_t = t_now;

        if ((t_now - measure_start) >= cfg.duration_sec) {
            break;
        }
    }

    st.elapsed_sec = std::max(1e-6, prev_t - measure_start);
    st.fps = static_cast<double>(st.frames) / st.elapsed_sec;
    st.avg_frame_ms = st.frames ? (st.elapsed_sec * 1000.0) / static_cast<double>(st.frames) : 0.0;
    st.avg_swap_ms = st.frames ? swap_ms_sum / static_cast<double>(st.frames) : 0.0;

    if (!frame_ms.empty()) {
        std::sort(frame_ms.begin(), frame_ms.end());
        st.p50_ms = frame_ms[frame_ms.size() / 2];
        size_t p99_idx = std::min(frame_ms.size() - 1, (frame_ms.size() * 99) / 100);
        st.p99_ms = frame_ms[p99_idx];
        size_t top1_start = frame_ms.size() - std::max<size_t>(1, frame_ms.size() / 100);
        double slow_sum = 0.0;
        for (size_t i = top1_start; i < frame_ms.size(); ++i) slow_sum += frame_ms[i];
        double slow_avg = slow_sum / static_cast<double>(frame_ms.size() - top1_start);
        st.low1_fps = slow_avg > 1e-6 ? 1000.0 / slow_avg : 0.0;
    }

    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(hglrc);
    ReleaseDC(hwnd, hdc);
    DestroyWindow(hwnd);

    print_results(cfg, st);
    if (st.readback_checked && !st.readback_ok) {
        return 3;
    }
    return 0;
}
