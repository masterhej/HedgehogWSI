// SPDX-License-Identifier: MIT
// Standalone native macOS Cocoa + CAMetalLayer + Google ANGLE OpenGL ES 3.0
// presentation benchmark for HedgehogWSI.
// Dynamically loads libEGL.dylib and libGLESv2.dylib from --egl-dir so the
// exact same binary tests stock (ANGLE_METAL_ASYNC_PRESENT=0) vs. patched
// (ANGLE_METAL_ASYNC_PRESENT=1) ANGLE Metal libraries side by side.

#import <Cocoa/Cocoa.h>
#import <QuartzCore/CAMetalLayer.h>

#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// Minimal EGL & GLES 3.0 types/constants so this compiles cleanly with only
// macOS system SDK headers (zero external include path required).
typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLDisplay;
typedef void *EGLSurface;
typedef void *EGLNativeWindowType;
typedef intptr_t EGLAttrib;

typedef unsigned int GLenum;
typedef unsigned int GLbitfield;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef float GLfloat;
typedef unsigned char GLubyte;
typedef char GLchar;

#define EGL_FALSE 0
#define EGL_TRUE 1
#define EGL_NONE 0x3038
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_RED_SIZE 0x3024
#define EGL_GREEN_SIZE 0x3023
#define EGL_BLUE_SIZE 0x3022
#define EGL_ALPHA_SIZE 0x3021
#define EGL_DEPTH_SIZE 0x3025
#define EGL_SURFACE_TYPE 0x3033
#define EGL_WINDOW_BIT 0x0004
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_OPENGL_ES3_BIT 0x0040
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_CONTEXT_MAJOR_VERSION 0x3098
#define EGL_CONTEXT_MINOR_VERSION 0x30FB
#define EGL_PLATFORM_ANGLE_ANGLE 0x3202
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#define EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE 0x3489

#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_COLOR_BUFFER_BIT 0x00004000
#define GL_TRIANGLES 0x0004
#define GL_FLOAT 0x1406
#define GL_RGBA 0x1908
#define GL_UNSIGNED_BYTE 0x1401
#define GL_BLEND 0x0BE2
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_ARRAY_BUFFER 0x8892
#define GL_STATIC_DRAW 0x88E4

namespace {

struct BenchConfig {
    std::string egl_dir;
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

struct EglApi {
    EGLDisplay (*GetPlatformDisplay)(EGLenum, void *, const EGLAttrib *);
    EGLDisplay (*GetDisplay)(void *);
    EGLBoolean (*Initialize)(EGLDisplay, EGLint *, EGLint *);
    EGLBoolean (*Terminate)(EGLDisplay);
    EGLBoolean (*BindAPI)(EGLenum);
    EGLBoolean (*ChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
    EGLSurface (*CreateWindowSurface)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *);
    EGLBoolean (*DestroySurface)(EGLDisplay, EGLSurface);
    EGLContext (*CreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
    EGLBoolean (*DestroyContext)(EGLDisplay, EGLContext);
    EGLBoolean (*MakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
    EGLBoolean (*SwapInterval)(EGLDisplay, EGLint);
    EGLBoolean (*SwapBuffers)(EGLDisplay, EGLSurface);
    EGLint (*GetError)(void);
};

struct GlApi {
    const GLubyte *(*GetString)(GLenum);
    void (*Viewport)(GLint, GLint, GLsizei, GLsizei);
    void (*ClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
    void (*Clear)(GLbitfield);
    void (*Enable)(GLenum);
    void (*Disable)(GLenum);
    void (*BlendFunc)(GLenum, GLenum);
    GLuint (*CreateShader)(GLenum);
    void (*ShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
    void (*CompileShader)(GLuint);
    void (*GetShaderiv)(GLuint, GLenum, GLint *);
    GLuint (*CreateProgram)(void);
    void (*AttachShader)(GLuint, GLuint);
    void (*LinkProgram)(GLuint);
    void (*GetProgramiv)(GLuint, GLenum, GLint *);
    void (*DeleteShader)(GLuint);
    void (*DeleteProgram)(GLuint);
    void (*UseProgram)(GLuint);
    GLint (*GetUniformLocation)(GLuint, const GLchar *);
    void (*Uniform4f)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
    void (*GenBuffers)(GLsizei, GLuint *);
    void (*DeleteBuffers)(GLsizei, const GLuint *);
    void (*BindBuffer)(GLenum, GLuint);
    void (*BufferData)(GLenum, ptrdiff_t, const void *, GLenum);
    void (*EnableVertexAttribArray)(GLuint);
    void (*VertexAttribPointer)(GLuint, GLint, GLenum, unsigned char, GLsizei, const void *);
    void (*DrawArrays)(GLenum, GLint, GLsizei);
    void (*Finish)(void);
    void (*ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
};

static bool load_sym(void *lib, const char *name, void **out) {
    *out = dlsym(lib, name);
    if (!*out) {
        std::fprintf(stderr, "Missing symbol %s: %s\n", name, dlerror());
        return false;
    }
    return true;
}

static bool load_apis(const std::string &dir, void **egl_lib, void **gles_lib,
                      EglApi *egl, GlApi *gl) {
    std::string egl_path = dir.empty() ? "libEGL.dylib" : (dir + "/libEGL.dylib");
    std::string gles_path = dir.empty() ? "libGLESv2.dylib" : (dir + "/libGLESv2.dylib");
    *gles_lib = dlopen(gles_path.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!*gles_lib) {
        std::fprintf(stderr, "dlopen(%s) failed: %s\n", gles_path.c_str(), dlerror());
        return false;
    }
    *egl_lib = dlopen(egl_path.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!*egl_lib) {
        std::fprintf(stderr, "dlopen(%s) failed: %s\n", egl_path.c_str(), dlerror());
        return false;
    }

#define LOAD_E(fn) if (!load_sym(*egl_lib, "egl" #fn, reinterpret_cast<void **>(&egl->fn))) return false
    LOAD_E(GetPlatformDisplay);
    LOAD_E(GetDisplay);
    LOAD_E(Initialize);
    LOAD_E(Terminate);
    LOAD_E(BindAPI);
    LOAD_E(ChooseConfig);
    LOAD_E(CreateWindowSurface);
    LOAD_E(DestroySurface);
    LOAD_E(CreateContext);
    LOAD_E(DestroyContext);
    LOAD_E(MakeCurrent);
    LOAD_E(SwapInterval);
    LOAD_E(SwapBuffers);
    LOAD_E(GetError);
#undef LOAD_E

#define LOAD_G(fn) if (!load_sym(*gles_lib, "gl" #fn, reinterpret_cast<void **>(&gl->fn))) return false
    LOAD_G(GetString);
    LOAD_G(Viewport);
    LOAD_G(ClearColor);
    LOAD_G(Clear);
    LOAD_G(Enable);
    LOAD_G(Disable);
    LOAD_G(BlendFunc);
    LOAD_G(CreateShader);
    LOAD_G(ShaderSource);
    LOAD_G(CompileShader);
    LOAD_G(GetShaderiv);
    LOAD_G(CreateProgram);
    LOAD_G(AttachShader);
    LOAD_G(LinkProgram);
    LOAD_G(GetProgramiv);
    LOAD_G(DeleteShader);
    LOAD_G(DeleteProgram);
    LOAD_G(UseProgram);
    LOAD_G(GetUniformLocation);
    LOAD_G(Uniform4f);
    LOAD_G(GenBuffers);
    LOAD_G(DeleteBuffers);
    LOAD_G(BindBuffer);
    LOAD_G(BufferData);
    LOAD_G(EnableVertexAttribArray);
    LOAD_G(VertexAttribPointer);
    LOAD_G(DrawArrays);
    LOAD_G(Finish);
    LOAD_G(ReadPixels);
#undef LOAD_G
    return true;
}

static bool parse_args(int argc, char **argv, BenchConfig *cfg) {
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        auto need = [&](const char *f) -> const char * {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for %s\n", f);
                return nullptr;
            }
            return argv[++i];
        };
        if (std::strcmp(a, "--egl-dir") == 0) {
            const char *v = need(a); if (!v) return false; cfg->egl_dir = v;
        } else if (std::strcmp(a, "--width") == 0) {
            const char *v = need(a); if (!v) return false; cfg->width = std::max(64, std::atoi(v));
        } else if (std::strcmp(a, "--height") == 0) {
            const char *v = need(a); if (!v) return false; cfg->height = std::max(64, std::atoi(v));
        } else if (std::strcmp(a, "--sync-interval") == 0) {
            const char *v = need(a); if (!v) return false; cfg->sync_interval = std::max(0, std::atoi(v));
        } else if (std::strcmp(a, "--fill-passes") == 0) {
            const char *v = need(a); if (!v) return false; cfg->fill_passes = std::max(1, std::atoi(v));
        } else if (std::strcmp(a, "--resize-stress") == 0) {
            const char *v = need(a); if (!v) return false; cfg->resize_stress = std::max(0, std::atoi(v));
        } else if (std::strcmp(a, "--verify-readback") == 0) {
            const char *v = need(a); if (!v) return false; cfg->verify_readback = std::atoi(v) != 0;
        } else if (std::strcmp(a, "--warmup-sec") == 0) {
            const char *v = need(a); if (!v) return false; cfg->warmup_sec = std::max(0.0, std::atof(v));
        } else if (std::strcmp(a, "--duration-sec") == 0) {
            const char *v = need(a); if (!v) return false; cfg->duration_sec = std::max(0.2, std::atof(v));
        } else if (std::strcmp(a, "--json") == 0) {
            cfg->json_output = true;
        } else {
            std::fprintf(stderr, "Unknown option: %s\n", a);
            return false;
        }
    }
    return true;
}

static GLuint build_program(const GlApi &gl) {
    const char *vs_src =
        "#version 300 es\n"
        "layout(location = 0) in vec2 aPos;\n"
        "void main() { gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const char *fs_src =
        "#version 300 es\n"
        "precision mediump float;\n"
        "uniform vec4 uColor;\n"
        "out vec4 oColor;\n"
        "void main() { oColor = uColor; }\n";

    auto compile = [&](GLenum type, const char *src) -> GLuint {
        GLuint s = gl.CreateShader(type);
        gl.ShaderSource(s, 1, &src, nullptr);
        gl.CompileShader(s);
        GLint ok = 0;
        gl.GetShaderiv(s, GL_COMPILE_STATUS, &ok);
        return ok ? s : 0;
    };
    GLuint vs = compile(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) return 0;
    GLuint prog = gl.CreateProgram();
    gl.AttachShader(prog, vs);
    gl.AttachShader(prog, fs);
    gl.LinkProgram(prog);
    gl.DeleteShader(vs);
    gl.DeleteShader(fs);
    GLint ok = 0;
    gl.GetProgramiv(prog, GL_LINK_STATUS, &ok);
    return ok ? prog : 0;
}

static std::string json_escape(const std::string &s) {
    std::string out;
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

static void crash_handler(int sig) {
    void *frames[32];
    int n = backtrace(frames, 32);
    const char *msg = "\n[macos_gles_bench] CRASH signal caught:\n";
    (void)write(STDERR_FILENO, msg, std::strlen(msg));
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    _exit(128 + sig);
}

static void pump_events() {
    NSEvent *ev = nil;
    while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                    untilDate:[NSDate distantPast]
                                       inMode:NSDefaultRunLoopMode
                                      dequeue:YES]) != nil) {
        [NSApp sendEvent:ev];
    }
}

}  // namespace

int main(int argc, char **argv) {
    signal(SIGSEGV, crash_handler);
    signal(SIGBUS, crash_handler);
    signal(SIGABRT, crash_handler);
    @autoreleasepool {
        BenchConfig cfg;
        if (!parse_args(argc, argv, &cfg)) {
            return 2;
        }

        void *egl_lib = nullptr;
        void *gles_lib = nullptr;
        EglApi egl = {};
        GlApi gl = {};
        if (!load_apis(cfg.egl_dir, &egl_lib, &gles_lib, &egl, &gl)) {
            return 1;
        }

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        [NSApp finishLaunching];

        NSRect rect = NSMakeRect(100, 100, cfg.width, cfg.height);
        NSWindow *window = [[NSWindow alloc]
            initWithContentRect:rect
                      styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                 NSWindowStyleMaskResizable)
                        backing:NSBackingStoreBuffered
                          defer:NO];
        [window setTitle:@"HedgehogWSI ANGLE Metal Benchmark"];
        [window setReleasedWhenClosed:NO];

        NSView *view = [window contentView];
        [view setWantsLayer:YES];
        CAMetalLayer *metalLayer = [CAMetalLayer layer];
        metalLayer.contentsScale = 1.0;
        metalLayer.bounds = view.bounds;
        metalLayer.drawableSize = CGSizeMake(cfg.width, cfg.height);
        [view setLayer:metalLayer];
        [window makeKeyAndOrderFront:nil];
        pump_events();

        const EGLAttrib display_attribs[] = {
            EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE,
            EGL_NONE
        };
        EGLDisplay dpy = egl.GetPlatformDisplay(EGL_PLATFORM_ANGLE_ANGLE, nullptr, display_attribs);
        if (dpy == EGL_NO_DISPLAY) {
            std::fprintf(stderr, "eglGetPlatformDisplay(METAL) failed (err=0x%x)\n", egl.GetError());
            return 1;
        }
        EGLint maj = 0, min = 0;
        if (!egl.Initialize(dpy, &maj, &min)) {
            std::fprintf(stderr, "eglInitialize failed (err=0x%x)\n", egl.GetError());
            return 1;
        }
        egl.BindAPI(EGL_OPENGL_ES_API);

        const EGLint cfg_attribs[] = {
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_DEPTH_SIZE, 24,
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
            EGL_NONE
        };
        EGLConfig egl_cfg = nullptr;
        EGLint num_cfg = 0;
        if (!egl.ChooseConfig(dpy, cfg_attribs, &egl_cfg, 1, &num_cfg) || num_cfg < 1) {
            std::fprintf(stderr, "eglChooseConfig failed (err=0x%x)\n", egl.GetError());
            return 1;
        }

        EGLSurface surf = egl.CreateWindowSurface(
            dpy, egl_cfg, (__bridge EGLNativeWindowType)metalLayer, nullptr);
        if (surf == EGL_NO_SURFACE) {
            std::fprintf(stderr, "eglCreateWindowSurface failed (err=0x%x)\n", egl.GetError());
            return 1;
        }

        const EGLint ctx_attribs[] = {
            EGL_CONTEXT_MAJOR_VERSION, 3,
            EGL_CONTEXT_MINOR_VERSION, 0,
            EGL_NONE
        };
        EGLContext ctx = egl.CreateContext(dpy, egl_cfg, EGL_NO_CONTEXT, ctx_attribs);
        if (ctx == EGL_NO_CONTEXT) {
            std::fprintf(stderr, "eglCreateContext(ES3.0) failed (err=0x%x)\n", egl.GetError());
            return 1;
        }
        if (!egl.MakeCurrent(dpy, surf, surf, ctx)) {
            std::fprintf(stderr, "eglMakeCurrent failed (err=0x%x)\n", egl.GetError());
            return 1;
        }
        egl.SwapInterval(dpy, cfg.sync_interval);

        const char *v_str = reinterpret_cast<const char *>(gl.GetString(GL_VENDOR));
        const char *r_str = reinterpret_cast<const char *>(gl.GetString(GL_RENDERER));
        const char *ver_str = reinterpret_cast<const char *>(gl.GetString(GL_VERSION));
        std::string vendor = v_str ? v_str : "unknown";
        std::string renderer = r_str ? r_str : "unknown";
        std::string version = ver_str ? ver_str : "unknown";

        GLuint prog = build_program(gl);
        if (!prog) {
            std::fprintf(stderr, "Failed to compile ES 3.0 shaders\n");
            return 1;
        }
        GLint u_color = gl.GetUniformLocation(prog, "uColor");

        const float verts[] = {
            -1.0f, -1.0f,  1.0f, -1.0f,  1.0f,  1.0f,
            -1.0f, -1.0f,  1.0f,  1.0f, -1.0f,  1.0f,
        };
        GLuint vbo = 0;
        gl.GenBuffers(1, &vbo);
        gl.BindBuffer(GL_ARRAY_BUFFER, vbo);
        gl.BufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        gl.EnableVertexAttribArray(0);
        gl.VertexAttribPointer(0, 2, GL_FLOAT, 0, 0, nullptr);

        auto now_sec = []() {
            using clk = std::chrono::steady_clock;
            return std::chrono::duration<double>(clk::now().time_since_epoch()).count();
        };

        int cur_w = cfg.width;
        int cur_h = cfg.height;
        auto draw_frame = [&](uint64_t idx, bool solid_readback) {
            gl.Viewport(0, 0, cur_w, cur_h);
            if (solid_readback) {
                gl.Disable(GL_BLEND);
                gl.ClearColor(0.25f, 0.50f, 0.75f, 1.0f);
                gl.Clear(GL_COLOR_BUFFER_BIT);
                return;
            }
            float phase = static_cast<float>(idx % 240) / 240.0f;
            gl.ClearColor(0.08f + 0.15f * phase, 0.12f, 0.24f, 1.0f);
            gl.Clear(GL_COLOR_BUFFER_BIT);
            gl.Enable(GL_BLEND);
            gl.BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            gl.UseProgram(prog);
            for (int p = 0; p < cfg.fill_passes; ++p) {
                float t = phase + static_cast<float>(p) * 0.031f;
                gl.Uniform4f(u_color,
                             0.5f + 0.45f * std::sin(t * 6.2831853f),
                             0.5f + 0.45f * std::sin(t * 6.2831853f + 2.094f),
                             0.5f + 0.45f * std::sin(t * 6.2831853f + 4.188f),
                             0.22f);
                gl.DrawArrays(GL_TRIANGLES, 0, 6);
            }
            gl.Disable(GL_BLEND);
        };

        uint64_t frame_idx = 0;
        double warm_t0 = now_sec();
        while ((now_sec() - warm_t0) < cfg.warmup_sec) {
            pump_events();
            draw_frame(frame_idx++, false);
            egl.SwapBuffers(dpy, surf);
        }

        bool readback_ok = true;
        uint32_t readback_rgba = 0;
        if (cfg.verify_readback) {
            draw_frame(0, true);
            gl.Finish();
            unsigned char px[4] = {0, 0, 0, 0};
            gl.ReadPixels(cur_w / 2, cur_h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            readback_rgba = (static_cast<uint32_t>(px[0]) << 24) |
                            (static_cast<uint32_t>(px[1]) << 16) |
                            (static_cast<uint32_t>(px[2]) << 8) |
                            static_cast<uint32_t>(px[3]);
            auto close_to = [](int got, int expect) { return std::abs(got - expect) <= 4; };
            readback_ok = close_to(px[0], 64) && close_to(px[1], 128) && close_to(px[2], 191);
            egl.SwapBuffers(dpy, surf);
        }

        std::vector<double> frame_ms;
        frame_ms.reserve(32768);
        double swap_ms_sum = 0.0;
        uint64_t frames = 0;
        int resize_step = 0;
        double t_start = now_sec();
        double t_prev = t_start;

        while (true) {
            pump_events();
            if (cfg.resize_stress > 0 && frames > 0 && (frames % cfg.resize_stress) == 0) {
                resize_step = (resize_step + 1) % 3;
                cur_w = cfg.width - resize_step * 96;
                cur_h = cfg.height - resize_step * 54;
                [window setContentSize:NSMakeSize(cur_w, cur_h)];
                metalLayer.bounds = CGRectMake(0, 0, cur_w, cur_h);
                metalLayer.drawableSize = CGSizeMake(cur_w, cur_h);
                pump_events();
            }

            draw_frame(frame_idx++, false);
            double ts0 = now_sec();
            egl.SwapBuffers(dpy, surf);
            double t_now = now_sec();

            frame_ms.push_back((t_now - t_prev) * 1000.0);
            swap_ms_sum += (t_now - ts0) * 1000.0;
            frames++;
            t_prev = t_now;

            if ((t_now - t_start) >= cfg.duration_sec) {
                break;
            }
        }

        double elapsed = std::max(1e-6, t_prev - t_start);
        double fps = static_cast<double>(frames) / elapsed;
        double avg_swap_ms = frames ? swap_ms_sum / static_cast<double>(frames) : 0.0;
        double p50 = 0.0, p99 = 0.0, low1_fps = 0.0;
        if (!frame_ms.empty()) {
            std::sort(frame_ms.begin(), frame_ms.end());
            p50 = frame_ms[frame_ms.size() / 2];
            p99 = frame_ms[std::min(frame_ms.size() - 1, (frame_ms.size() * 99) / 100)];
            size_t top1 = frame_ms.size() - std::max<size_t>(1, frame_ms.size() / 100);
            double slow_sum = 0.0;
            for (size_t i = top1; i < frame_ms.size(); ++i) slow_sum += frame_ms[i];
            double slow_avg = slow_sum / static_cast<double>(frame_ms.size() - top1);
            low1_fps = slow_avg > 1e-6 ? 1000.0 / slow_avg : 0.0;
        }

        gl.DeleteBuffers(1, &vbo);
        gl.DeleteProgram(prog);
        egl.MakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        egl.DestroyContext(dpy, ctx);
        egl.DestroySurface(dpy, surf);
        egl.Terminate(dpy);
        [window close];

        const char *async_env = std::getenv("ANGLE_METAL_ASYNC_PRESENT");
        if (cfg.json_output) {
            std::printf(
                "{\"vendor\":\"%s\",\"renderer\":\"%s\",\"version\":\"%s\","
                "\"async_env\":\"%s\",\"width\":%d,\"height\":%d,\"sync_interval\":%d,"
                "\"fill_passes\":%d,\"resize_stress\":%d,\"frames\":%llu,"
                "\"elapsed_sec\":%.4f,\"fps\":%.2f,\"p50_ms\":%.4f,\"p99_ms\":%.4f,"
                "\"low1_fps\":%.2f,\"avg_swap_ms\":%.4f,"
                "\"readback_checked\":%s,\"readback_ok\":%s,\"readback_rgba\":\"0x%08x\"}\n",
                json_escape(vendor).c_str(), json_escape(renderer).c_str(),
                json_escape(version).c_str(), async_env ? async_env : "0",
                cfg.width, cfg.height, cfg.sync_interval, cfg.fill_passes,
                cfg.resize_stress, static_cast<unsigned long long>(frames),
                elapsed, fps, p50, p99, low1_fps, avg_swap_ms,
                cfg.verify_readback ? "true" : "false",
                readback_ok ? "true" : "false", readback_rgba);
        } else {
            std::printf("GL_VENDOR=%s\nGL_RENDERER=%s\nGL_VERSION=%s\n",
                        vendor.c_str(), renderer.c_str(), version.c_str());
            std::printf("ANGLE_METAL_ASYNC_PRESENT=%s sync_interval=%d fill_passes=%d resize_stress=%d\n",
                        async_env ? async_env : "0", cfg.sync_interval, cfg.fill_passes, cfg.resize_stress);
            std::printf("frames=%llu elapsed=%.3fs fps=%.2f low1_fps=%.2f p50=%.3fms p99=%.3fms avg_swap=%.3fms\n",
                        static_cast<unsigned long long>(frames), elapsed, fps, low1_fps, p50, p99, avg_swap_ms);
        }

        return (cfg.verify_readback && !readback_ok) ? 3 : 0;
    }
}
