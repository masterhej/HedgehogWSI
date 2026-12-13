#!/usr/bin/env python3
"""Reproducible macOS Apple Silicon third-party open-source Vulkan game benchmarks.

Compares a stock Vulkan-on-Metal ICD, an identical-binary patched ICD with
decoupled presentation OFF, and the patched ICD with decoupled presentation ON
(e.g., MVK_CONFIG_DECOUPLED_PRESENTATION=1 or MESA_VK_WSI_METAL_DECOUPLED=1) across:
  1. vkQuake 1.37.0 + LibreQuake v0.09-beta (BSD-licensed Quake 1)
  2. Quake3e (arm64 Vulkan) + OpenArena 0.8.8 (GPLv2 Quake III Arena)
  3. SaschaWillems/Vulkan 3D scenes (deferred, instancing, shadowmapping, pbrtexture)
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import shutil
import stat
import subprocess
import sys
import zipfile


VKQ_RE = re.compile(r"(\d+)\s+frames\s+([\d.]+)\s+seconds\s+([\d.]+)\s+fps")
Q3_RE = re.compile(r"(\d+)\s+frames,\s+([\d.]+)\s+seconds:\s+([\d.]+)\s+fps")


def run_cmd(cmd: list[str], cwd: pathlib.Path | None = None, env: dict[str, str] | None = None) -> None:
    print(f"+ {' '.join(cmd)}", flush=True)
    subprocess.run(cmd, cwd=cwd, env=env, check=True)


def run_capture(
    cmd: list[str], env: dict[str, str], timeout_s: int = 90
) -> tuple[int, str]:
    try:
        proc = subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            env=env,
            timeout=timeout_s,
        )
        return proc.returncode, proc.stdout
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout if isinstance(exc.stdout, str) else (exc.stdout or b"").decode("utf-8", "replace")
        return -999, out


def make_env(
    icd: str,
    decoupled: int | None,
    extra_lib_dirs: list[str],
    decoupled_env: str = "MVK_CONFIG_DECOUPLED_PRESENTATION",
    layer_dir: pathlib.Path | None = None,
    telem_path: pathlib.Path | None = None,
) -> dict[str, str]:
    env = os.environ.copy()
    env["VK_DRIVER_FILES"] = icd
    prev = env.get("DYLD_FALLBACK_LIBRARY_PATH", "")
    env["DYLD_FALLBACK_LIBRARY_PATH"] = ":".join(extra_lib_dirs + ([prev] if prev else []))
    for key in ("MVK_CONFIG_DECOUPLED_PRESENTATION", "MESA_VK_WSI_METAL_DECOUPLED", decoupled_env):
        env.pop(key, None)
    if decoupled is not None:
        env[decoupled_env] = str(decoupled)
    if layer_dir is not None and telem_path is not None:
        env["VK_ADD_LAYER_PATH"] = str(layer_dir)
        env["VK_LOADER_LAYERS_ENABLE"] = "VK_LAYER_HEDGEHOG_macos_latency"
        env["HEDGEHOGWSI_LAYER_TELEMETRY"] = str(telem_path)
    else:
        env.pop("VK_LOADER_LAYERS_ENABLE", None)
        env.pop("HEDGEHOGWSI_LAYER_TELEMETRY", None)
    return env


def write_glslang_shim(shim_path: pathlib.Path) -> None:
    shim_path.write_text(
        """#!/usr/bin/env bash
set -euo pipefail
args=(); out=""; dep=""; src=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    -V|--quiet|-g) [[ "$1" == "-g" ]] && args+=(-g); shift ;;
    --target-env) args+=("--target-env=$2"); shift 2 ;;
    -o) out="$2"; shift 2 ;;
    --depfile) dep="$2"; shift 2 ;;
    -D*) args+=("$1"); shift ;;
    *) src="$1"; shift ;;
  esac
done
mkdir -p "$(dirname "$out")"
[[ -n "$dep" ]] && args+=(-MD -MF "$dep")
exec /opt/homebrew/bin/glslc "${args[@]}" -o "$out" "$src"
""",
        encoding="utf-8",
    )
    shim_path.chmod(shim_path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def build_sdl3_prefix(work: pathlib.Path) -> pathlib.Path:
    prefix = work / "prefix"
    if (prefix / "lib" / "pkgconfig" / "sdl3.pc").is_file():
        return prefix
    sdl_src = work / "SDL"
    if not sdl_src.is_dir():
        run_cmd(["git", "clone", "--depth", "1", "--branch", "release-3.4.22",
                 "https://github.com/libsdl-org/SDL.git", str(sdl_src)])
    sdl_build = work / "sdl-build"
    run_cmd([
        "cmake", "-S", str(sdl_src), "-B", str(sdl_build), "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_INSTALL_PREFIX={prefix}",
        "-DSDL_SHARED=ON", "-DSDL_STATIC=OFF", "-DSDL_TESTS=OFF",
        "-DSDL_TEST_LIBRARY=OFF", "-DSDL_EXAMPLES=OFF",
        "-DSDL_CAMERA=OFF", "-DSDL_DIALOG=OFF", "-DSDL_GPU=OFF",
        "-DSDL_HAPTIC=OFF", "-DSDL_HIDAPI=OFF", "-DSDL_JOYSTICK=OFF",
        "-DSDL_POWER=OFF", "-DSDL_SENSOR=OFF",
    ])
    run_cmd(["cmake", "--build", str(sdl_build)])
    run_cmd(["cmake", "--install", str(sdl_build)])
    return prefix


def patch_vkquake_vulkan_loader(vkq_dir: pathlib.Path) -> None:
    vid = vkq_dir / "Quake" / "gl_vidsdl.c"
    vtext = vid.read_text(encoding="utf-8")
    if "VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME" not in vtext:
        vtext = vtext.replace(
            "sizeof (const char *) * (sdl_extension_count + 4)",
            "sizeof (const char *) * (sdl_extension_count + 6)",
        )
        vtext = vtext.replace(
            "\tinstance_create_info.enabledExtensionCount = sdl_extension_count + additionalExtensionCount;",
            "#ifdef VK_KHR_portability_enumeration\n"
            "\tinstance_extensions[sdl_extension_count + additionalExtensionCount++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;\n"
            "\tinstance_create_info.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;\n"
            "#endif\n"
            "\tinstance_create_info.enabledExtensionCount = sdl_extension_count + additionalExtensionCount;",
            1,
        )
        vtext = vtext.replace(
            "\tqboolean present_wait = false;",
            "\tqboolean present_wait = false;\n\tqboolean portability_subset = false;",
            1,
        )
        vtext = vtext.replace(
            "\t\t\tif (strcmp (VK_KHR_SWAPCHAIN_EXTENSION_NAME, device_extensions[i].extensionName) == 0)\n\t\t\t\tfound_swapchain_extension = true;",
            "\t\t\tif (strcmp (VK_KHR_SWAPCHAIN_EXTENSION_NAME, device_extensions[i].extensionName) == 0)\n\t\t\t\tfound_swapchain_extension = true;\n"
            "\t\t\tif (strcmp (\"VK_KHR_portability_subset\", device_extensions[i].extensionName) == 0)\n\t\t\t\tportability_subset = true;",
            1,
        )
        vtext = vtext.replace(
            "\tconst char *device_extensions[32] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};\n\tuint32_t\tnumEnabledExtensions = 1;",
            "\tconst char *device_extensions[32] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};\n\tuint32_t\tnumEnabledExtensions = 1;\n"
            "#ifdef __APPLE__\n"
            "\tif (portability_subset)\n"
            "\t\tdevice_extensions[numEnabledExtensions++] = \"VK_KHR_portability_subset\";\n"
            "#endif",
            1,
        )
        vid.write_text(vtext, encoding="utf-8")
    sys_unix = vkq_dir / "Quake" / "sys_sdl_unix.c"
    stext = sys_unix.read_text(encoding="utf-8")
    sys_unix.write_text(stext.replace("PL_ErrorDialog (text);", "(void)text;"), encoding="utf-8")


def patch_vkquake_for_bench(vkq_dir: pathlib.Path) -> None:
    makefile = vkq_dir / "Quake" / "Makefile"
    makefile.write_text(makefile.read_text(encoding="utf-8").replace("-lMoltenVK", "-lvulkan"), encoding="utf-8")
    common_mk = vkq_dir / "Quake" / "common.make"
    common_mk.write_text(common_mk.read_text(encoding="utf-8").replace("-Werror", ""), encoding="utf-8")
    patch_vkquake_vulkan_loader(vkq_dir)
    cl_demo = vkq_dir / "Quake" / "cl_demo.c"
    text = cl_demo.read_text(encoding="utf-8")
    target = '\tCon_Printf ("%i frames %5.1f seconds %5.1f fps\\n", frames, time, frames / time);'
    if 'Cbuf_AddText ("quit\\n");' not in text:
        assert target in text, "vkQuake CL_FinishTimeDemo line not found"
        cl_demo.write_text(
            text.replace(
                target,
                target
                + '\n\tfprintf (stderr, "TIMEDEMO_RESULT %i frames %5.1f seconds %5.1f fps\\n", frames, time, frames / time);'
                + '\n\tfflush (stderr);'
                + '\n\tfflush (stdout);'
                + '\n\tCbuf_AddText ("quit\\n");',
                1,
            ),
            encoding="utf-8",
        )
    main_sdl = vkq_dir / "Quake" / "main_sdl.c"
    mtext = main_sdl.read_text(encoding="utf-8")
    if "setvbuf (stdout, NULL, _IONBF, 0);" not in mtext:
        mtext = mtext.replace(
            "\thost_parms = &parms;",
            "\tsetvbuf (stdout, NULL, _IONBF, 0);\n\thost_parms = &parms;",
            1,
        )
        mtext = mtext.replace(
            "if ((!listening && !VID_HasMouseOrInputFocus ()) || cl.paused)",
            "if (!cls.timedemo && ((!listening && !VID_HasMouseOrInputFocus ()) || cl.paused))",
            1,
        )
        mtext = mtext.replace(
            "if (!listening && VID_IsMinimized ())",
            "if (!cls.timedemo && !listening && VID_IsMinimized ())",
            1,
        )
        main_sdl.write_text(mtext, encoding="utf-8")


def build_vkquake_and_assets(work: pathlib.Path, sdl_prefix: pathlib.Path) -> tuple[pathlib.Path, pathlib.Path]:
    vkq_dir = work / "vkQuake"
    vkq_bin = vkq_dir / "Quake" / "vkquake"
    if not vkq_bin.is_file():
        if not vkq_dir.is_dir():
            run_cmd(["git", "clone", "--depth", "1", "--branch", "1.37.0",
                     "https://github.com/Novum/vkQuake.git", str(vkq_dir)])
        patch_vkquake_for_bench(vkq_dir)
        shim = work / "glslangValidator"
        write_glslang_shim(shim)
        (vkq_dir / "Shaders" / "Compiled" / "Release").mkdir(parents=True, exist_ok=True)
        env = os.environ.copy()
        prev_pc = env.get("PKG_CONFIG_PATH", "")
        env["PKG_CONFIG_PATH"] = f"{sdl_prefix}/lib/pkgconfig" + (f":{prev_pc}" if prev_pc else "")
        ncpu = str(os.cpu_count() or 8)
        run_cmd([
            "make", "-C", str(vkq_dir / "Quake"), f"-j{ncpu}",
            "CC=clang", "HOST_CC=clang", f"GLSLANG={shim}",
            "USE_CODEC_MP3=0", "USE_CODEC_VORBIS=0", "USE_SDL3=1",
            f"LDFLAGS=-Wl,-rpath,{sdl_prefix}/lib -Wl,-rpath,/opt/homebrew/lib",
        ], env=env)

    lq_base = work / "librequake" / "lite"
    if not (lq_base / "id1" / "pak0.pak").is_file():
        lq_zip = work / "librequake-lite.zip"
        run_cmd(["curl", "-fSL", "-o", str(lq_zip),
                 "https://github.com/lavenderdotpet/LibreQuake/releases/download/v0.09-beta/lite.zip"])
        with zipfile.ZipFile(lq_zip) as zf:
            zf.extractall(work / "librequake")
    return vkq_bin, lq_base


def run_vkquake_case(
    vkq_bin: pathlib.Path,
    basedir: pathlib.Path,
    out_dir: pathlib.Path,
    extra_libs: list[str],
    layer_dir: pathlib.Path,
    case: dict[str, object],
) -> dict[str, object]:
    label = str(case["label"])
    telem_path = out_dir / f"vkq_{label}_layer.json"
    use_layer = bool(case.get("with_layer", False))
    env = make_env(
        str(case["icd"]),
        case["decoupled"],  # type: ignore[arg-type]
        extra_libs,
        str(case["decoupled_env"]),
        layer_dir if use_layer else None,
        telem_path if use_layer else None,
    )
    # Pre-seed config.cfg (read during VID_Init) and autoexec.cfg (avoids short stuffcmds buffer).
    (basedir / "id1" / "config.cfg").write_text(
        f'vid_width "{case["width"]}"\n'
        f'vid_height "{case["height"]}"\n'
        f'vid_fullscreen "{case["fullscreen"]}"\n'
        f'vid_vsync "{case["vsync"]}"\n'
        f'host_maxfps "0"\n'
        f'cl_startdemos "0"\n'
        f'cl_startmenu "0"\n',
        encoding="utf-8",
    )
    autoexec = basedir / "id1" / "autoexec.cfg"
    autoexec.write_text(
        f"cl_startdemos 0\n"
        f"cl_startmenu 0\n"
        f"vid_vsync {case['vsync']}\n"
        f"host_maxfps 0\n"
        f"timedemo {case['demo']}\n",
        encoding="utf-8",
    )
    cmd = [
        str(vkq_bin), "-basedir", str(basedir), "-nosound", "-condebug",
        "-width", str(case["width"]), "-height", str(case["height"]),
    ]
    qconsole = basedir / "id1" / "qconsole.log"
    if qconsole.is_file():
        qconsole.unlink()
    print(f"--- vkQuake {label} ---", flush=True)
    rc, output = run_capture(cmd, env, timeout_s=180)
    if qconsole.is_file():
        output += "\n=== qconsole.log ===\n" + qconsole.read_text(encoding="utf-8", errors="replace")
    (out_dir / f"vkq_{label}.log").write_text(output, encoding="utf-8")
    res = dict(case)
    res["rc"] = rc
    match = VKQ_RE.search(output)
    if match:
        res["frames"] = int(match.group(1))
        res["seconds"] = float(match.group(2))
        res["fps"] = float(match.group(3))
        print(f"RESULT vkQuake {label}: {res['frames']} frames, {res['seconds']} s, {res['fps']} FPS", flush=True)
    else:
        res["error"] = "no timedemo line"
        print(f"WARN vkQuake {label} rc={rc} tail:\n" + "\n".join(output.splitlines()[-12:]), flush=True)
    if use_layer and telem_path.is_file():
        res["layer_telemetry"] = json.loads(telem_path.read_text(encoding="utf-8"))
        print(f"LAYER vkQuake {label}: {res['layer_telemetry']}", flush=True)
    return res


def bench_vkquake(
    work: pathlib.Path,
    out_dir: pathlib.Path,
    stock_icd: str,
    patched_icd: str,
    layer_dir: pathlib.Path,
    decoupled_env: str,
) -> None:
    sdl_prefix = build_sdl3_prefix(work)
    vkq_bin, lq_base = build_vkquake_and_assets(work, sdl_prefix)
    extra_libs = [str(sdl_prefix / "lib"), "/opt/homebrew/lib"]
    cases: list[dict[str, object]] = []
    for demo in ["demo3", "demo1", "demo2"]:
        cases.append({"label": f"stock_720p_{demo}", "demo": demo, "width": 1280, "height": 720,
                      "fullscreen": 0, "vsync": 0, "icd": stock_icd, "decoupled": None, "with_layer": demo == "demo1"})
        cases.append({"label": f"control_off_720p_{demo}", "demo": demo, "width": 1280, "height": 720,
                      "fullscreen": 0, "vsync": 0, "icd": patched_icd, "decoupled": 0})
        cases.append({"label": f"hedgehog_on_720p_{demo}", "demo": demo, "width": 1280, "height": 720,
                      "fullscreen": 0, "vsync": 0, "icd": patched_icd, "decoupled": 1, "with_layer": demo == "demo1"})
    cases.extend([
        {"label": "stock_1080p_fs_demo1", "demo": "demo1", "width": 1920, "height": 1080,
         "fullscreen": 1, "vsync": 0, "icd": stock_icd, "decoupled": None},
        {"label": "control_off_1080p_fs_demo1", "demo": "demo1", "width": 1920, "height": 1080,
         "fullscreen": 1, "vsync": 0, "icd": patched_icd, "decoupled": 0},
        {"label": "hedgehog_on_1080p_fs_demo1", "demo": "demo1", "width": 1920, "height": 1080,
         "fullscreen": 1, "vsync": 0, "icd": patched_icd, "decoupled": 1},
        {"label": "stock_720p_vsync_demo3", "demo": "demo3", "width": 1280, "height": 720,
         "fullscreen": 0, "vsync": 1, "icd": stock_icd, "decoupled": None},
        {"label": "hedgehog_on_720p_vsync_demo3", "demo": "demo3", "width": 1280, "height": 720,
         "fullscreen": 0, "vsync": 1, "icd": patched_icd, "decoupled": 1},
    ])
    for c in cases:
        c["decoupled_env"] = decoupled_env
    results = [run_vkquake_case(vkq_bin, lq_base, out_dir, extra_libs, layer_dir, c) for c in cases]
    (out_dir / "vkquake_results.json").write_text(json.dumps(results, indent=2), encoding="utf-8")


def fetch_quake3e_and_openarena(work: pathlib.Path) -> tuple[pathlib.Path, pathlib.Path, pathlib.Path]:
    q3_bin = work / "quake3e" / "quake3e-vulkan.aarch64"
    if not q3_bin.is_file():
        q3_zip = work / "quake3e-macos-aarch64.zip"
        run_cmd(["curl", "-fSL", "-o", str(q3_zip),
                 "https://github.com/ec-/Quake3e/releases/download/latest/quake3e-macos-aarch64.zip"])
        with zipfile.ZipFile(q3_zip) as zf:
            zf.extractall(work / "quake3e")
        q3_bin.chmod(q3_bin.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    oa_base = work / "openarena-0.8.8"
    if not (oa_base / "baseoa" / "pak0.pk3").is_file():
        oa_zip = work / "openarena-0.8.8.zip"
        run_cmd(["curl", "-fSL", "-o", str(oa_zip),
                 "https://sourceforge.net/projects/oarena/files/openarena-0.8.8.zip/download"])
        with zipfile.ZipFile(oa_zip) as zf:
            for member in zf.namelist():
                if member.startswith("openarena-0.8.8/baseoa/") and member.endswith(".pk3"):
                    zf.extract(member, work)
    q3_home = work / "q3home"
    q3_home.mkdir(parents=True, exist_ok=True)
    return q3_bin, oa_base, q3_home


def run_quake3e_case(
    q3_bin: pathlib.Path,
    oa_base: pathlib.Path,
    q3_home: pathlib.Path,
    out_dir: pathlib.Path,
    layer_dir: pathlib.Path,
    case: dict[str, object],
) -> dict[str, object]:
    label = str(case["label"])
    telem_path = out_dir / f"q3_{label}_layer.json"
    use_layer = bool(case.get("with_layer", False))
    env = make_env(
        str(case["icd"]),
        case["decoupled"],  # type: ignore[arg-type]
        ["/opt/homebrew/lib"],
        str(case["decoupled_env"]),
        layer_dir if use_layer else None,
        telem_path if use_layer else None,
    )
    cmd = [
        str(q3_bin),
        "+set", "fs_basepath", str(oa_base),
        "+set", "fs_homepath", str(q3_home),
        "+set", "fs_basegame", "baseoa",
        "+set", "protocol", str(case["proto"]),
        "+set", "s_initsound", "0",
        "+set", "r_mode", "-1",
        "+set", "r_customWidth", str(case["width"]),
        "+set", "r_customHeight", str(case["height"]),
        "+set", "r_fullscreen", str(case["fullscreen"]),
        "+set", "r_swapInterval", str(case["vsync"]),
        "+set", "com_maxfps", "0",
        "+set", "com_maxfpsUnfocused", "0",
        "+set", "timedemo", "1",
        "+set", "nextdemo", "quit",
        "+demo", str(case["demo"]),
    ]
    print(f"--- Quake3e {label} ---", flush=True)
    rc, output = run_capture(cmd, env, timeout_s=180)
    (out_dir / f"q3_{label}.log").write_text(output, encoding="utf-8")
    res = dict(case)
    res["rc"] = rc
    match = Q3_RE.search(output)
    if match:
        res["frames"] = int(match.group(1))
        res["seconds"] = float(match.group(2))
        res["fps"] = float(match.group(3))
        print(f"RESULT Quake3e {label}: {res['frames']} frames, {res['seconds']} s, {res['fps']} FPS", flush=True)
    else:
        res["error"] = "no timedemo line"
        print(f"WARN Quake3e {label} rc={rc} tail:\n" + "\n".join(output.splitlines()[-12:]), flush=True)
    if use_layer and telem_path.is_file():
        res["layer_telemetry"] = json.loads(telem_path.read_text(encoding="utf-8"))
        print(f"LAYER Quake3e {label}: {res['layer_telemetry']}", flush=True)
    return res


def bench_quake3e(
    work: pathlib.Path,
    out_dir: pathlib.Path,
    stock_icd: str,
    patched_icd: str,
    layer_dir: pathlib.Path,
    decoupled_env: str,
) -> None:
    q3_bin, oa_base, q3_home = fetch_quake3e_and_openarena(work)
    cases: list[dict[str, object]] = []
    for demo, proto in [("demo088-test1", "71-compat")]:
        cases.append({"label": f"stock_720p_{demo}", "demo": demo, "proto": proto, "width": 1280, "height": 720,
                      "fullscreen": 0, "vsync": 0, "icd": stock_icd, "decoupled": None, "with_layer": demo == "demo088-test1"})
        cases.append({"label": f"control_off_720p_{demo}", "demo": demo, "proto": proto, "width": 1280, "height": 720,
                      "fullscreen": 0, "vsync": 0, "icd": patched_icd, "decoupled": 0})
        cases.append({"label": f"hedgehog_on_720p_{demo}", "demo": demo, "proto": proto, "width": 1280, "height": 720,
                      "fullscreen": 0, "vsync": 0, "icd": patched_icd, "decoupled": 1, "with_layer": demo == "demo088-test1"})
    cases.extend([
        {"label": "stock_1080p_fs_demo088", "demo": "demo088-test1", "proto": "71-compat", "width": 1920, "height": 1080,
         "fullscreen": 1, "vsync": 0, "icd": stock_icd, "decoupled": None},
        {"label": "control_off_1080p_fs_demo088", "demo": "demo088-test1", "proto": "71-compat", "width": 1920, "height": 1080,
         "fullscreen": 1, "vsync": 0, "icd": patched_icd, "decoupled": 0},
        {"label": "hedgehog_on_1080p_fs_demo088", "demo": "demo088-test1", "proto": "71-compat", "width": 1920, "height": 1080,
         "fullscreen": 1, "vsync": 0, "icd": patched_icd, "decoupled": 1},
        {"label": "stock_720p_vsync_demo088", "demo": "demo088-test1", "proto": "71-compat", "width": 1280, "height": 720,
         "fullscreen": 0, "vsync": 1, "icd": stock_icd, "decoupled": None},
        {"label": "hedgehog_on_720p_vsync_demo088", "demo": "demo088-test1", "proto": "71-compat", "width": 1280, "height": 720,
         "fullscreen": 0, "vsync": 1, "icd": patched_icd, "decoupled": 1},
    ])
    for c in cases:
        c["decoupled_env"] = decoupled_env
    results = [run_quake3e_case(q3_bin, oa_base, q3_home, out_dir, layer_dir, c) for c in cases]
    (out_dir / "quake3e_results.json").write_text(json.dumps(results, indent=2), encoding="utf-8")


def resolve_sascha_bin(bin_dir: pathlib.Path, scene: str) -> pathlib.Path:
    direct = bin_dir / scene
    if direct.is_file():
        return direct
    return bin_dir / f"{scene}.app" / "Contents" / "MacOS" / scene


def bench_sascha(
    work: pathlib.Path,
    out_dir: pathlib.Path,
    stock_icd: str,
    patched_icd: str,
    decoupled_env: str,
) -> None:
    sascha_dir = work / "SaschaVulkan"
    if not sascha_dir.is_dir():
        run_cmd([
            "git", "clone", "--depth", "1",
            "--recurse-submodules", "--shallow-submodules",
            "https://github.com/SaschaWillems/Vulkan.git", str(sascha_dir),
        ])
    build_dir = work / "sascha-build"
    scenes = ["deferred", "instancing", "shadowmapping", "pbrtexture"]
    run_cmd([
        "cmake", "-S", str(sascha_dir), "-B", str(build_dir), "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_OSX_ARCHITECTURES=arm64",
        "-DUSE_RELATIVE_ASSET_PATH=OFF",
    ])
    run_cmd(["cmake", "--build", str(build_dir), "--target", *scenes])

    configs = [("stock", stock_icd, None), ("control_off", patched_icd, 0), ("hedgehog_on", patched_icd, 1)]
    results: list[dict[str, object]] = []
    for scene in scenes:
        exe = resolve_sascha_bin(build_dir / "bin", scene)
        for cname, icd, dec in configs:
            csv_out = out_dir / f"sascha_{scene}_{cname}.csv"
            env = make_env(icd, dec, ["/opt/homebrew/lib"], decoupled_env)
            cmd = [str(exe), "-b", "-bw", "2", "-br", "6", "-bt", "-bf", str(csv_out)]
            print(f"--- SaschaWillems {scene} ({cname}) ---", flush=True)
            rc, output = run_capture(cmd, env, timeout_s=60)
            entry: dict[str, object] = {"scene": scene, "config": cname, "rc": rc, "csv": csv_out.name}
            if csv_out.is_file():
                lines = csv_out.read_text(encoding="utf-8", errors="replace").splitlines()
                entry["summary"] = lines[:3]
                print("\n".join(lines[:3]), flush=True)
            else:
                entry["tail"] = output[-400:]
                print(f"WARN Sascha {scene}/{cname} rc={rc}: {output[-200:]}", flush=True)
            results.append(entry)
    (out_dir / "sascha_results.json").write_text(json.dumps(results, indent=2), encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser(description="Run third-party open-source Vulkan benchmarks on macOS")
    parser.add_argument("--stock-icd", required=True)
    parser.add_argument("--patched-icd", required=True)
    parser.add_argument("--layer-dir", required=True)
    parser.add_argument("--work-dir", required=True)
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--suites", default="vkquake,quake3e,sascha")
    parser.add_argument("--decoupled-env", default="MVK_CONFIG_DECOUPLED_PRESENTATION")
    args = parser.parse_args()

    work = pathlib.Path(args.work_dir).resolve()
    out_dir = pathlib.Path(args.out_dir).resolve()
    layer_dir = pathlib.Path(args.layer_dir).resolve()
    work.mkdir(parents=True, exist_ok=True)
    out_dir.mkdir(parents=True, exist_ok=True)

    suites = {s.strip() for s in args.suites.split(",") if s.strip()}
    if "vkquake" in suites:
        bench_vkquake(work, out_dir, args.stock_icd, args.patched_icd, layer_dir, args.decoupled_env)
    if "quake3e" in suites:
        bench_quake3e(work, out_dir, args.stock_icd, args.patched_icd, layer_dir, args.decoupled_env)
    if "sascha" in suites:
        bench_sascha(work, out_dir, args.stock_icd, args.patched_icd, args.decoupled_env)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
