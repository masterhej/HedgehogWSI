#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check NotProton descriptor syntax and the stricter HedgehogWSI launch contract."""

import os
from pathlib import Path
import re
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[1] / "tools/notproton"
PLUGIN = ROOT / "plugins/hedgehogwsi.conf"
VARIANT = ROOT / "variants/hedgehogwsi.conf"
BASE = "Library/HedgehogWSI/notproton"
MVK = BASE + "/moltenvk/libMoltenVK.dylib"
PRESENT = "MVK_CONFIG_DECOUPLED_PRESENTATION=1"
OVERLAY = "hedgehogwsi-mvk"
PREFIX = "NOTPROTON_HEDGEHOGWSI_"
IDS = {"plugin": r"NOTPROTON_[A-Z0-9_]{1,181}", "variant": r"[A-Za-z0-9][A-Za-z0-9._-]{0,63}"}

# conf.c and compat_run.sh count repeated fields, including repeated env lines.
LIMITS = {
    "variant": dict(label=1, variant=1, src=1, dst=1, build=8, remove=32, apps=16),
    "plugin": dict(
        label=1, description=1, description_on=16, section=1, on=1, off=1, depends=1,
        requires=4, inject=1, env=16, overrides=1, stage=1, stage32=1, tools=8,
        type=1, choice=16, min=1, max=1, step=1, default=1, suffix=1, hide_crossover=1,
        apps=128, patch=16, variants=8, group=1, improves=128, needed_for=128,
        launcher=1, launch=16, present=16, prelaunch=1, postexit=1, compatible_with=8,
        name=1, graphics_backends=1, processes=8, open=4, run=4, button=4, missing=4,
    ),
}
REQUIRED = {"plugin": {"label"}, "variant": {"src", "dst"}}
RESERVED = set(
    "PATH HOME CX_ROOT CX_HOME CX_APPLEGPTK_LIBD3DSHARED_PATH STEAM_DYLD_INSERT_LIBRARIES "
    "WINEPREFIX WINELOADER WINESERVER WINEDLLPATH WINEDLLOVERRIDES WINEMSYNC UID EUID "
    "PPID SHELLOPTS BASHOPTS".split()
)


def check(condition, message):
    if not condition:
        raise ValueError(message)


def parse(text, kind):
    records, rows = {}, []
    record = None
    size = 0
    for raw in text.split("\n"):
        check(len(raw.encode()) < 2048, "line-too-long")
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("["):
            check(line.endswith("]"), "bad header")
            name = line[1:-1].strip()
            check(re.fullmatch(IDS[kind], name), "bad-id")
            check(name not in records and len(records) < 512, "duplicate-id or limit")
            record = records[name] = {}
            size = 0
            continue
        check(record is not None, "no-header")
        field, _, value = (part.strip() for part in line.partition("="))
        check(field in LIMITS[kind], f"unknown-field: {field}")
        check(value and "\t" not in value and "\0" not in value, "bad value")
        entries = record.setdefault(field, [])
        check(len(entries) < LIMITS[kind][field], f"field limit: {field}")
        size += len(field) + len(value.encode()) + 2
        check(size <= 65536, "row-too-long")
        entries.append(value)
        rows.append((name, field, value))
    for name, record in records.items():
        check(REQUIRED[kind] <= record.keys(), f"missing-required: {name}")
    return records, rows


def home_path(path):
    # Use only the plain home-relative form of np_home_path in shipped descriptors.
    check(path.startswith(BASE + "/") and ".." not in path, f"unsafe home path: {path}")


def check_variant(variants):
    check(set(variants) == {OVERLAY}, "variant ID")
    record = variants[OVERLAY]
    home_path(record["src"][0])
    dst = record["dst"][0]
    check(not dst.startswith("/") and ".." not in dst, "unsafe dst")
    # np_variant_wine_hit includes files below these roots, not lib64 itself.
    wine_hit = re.match(r"^(bin|share/wine|lib/wine|lib64/wine)/", dst.lower() + "/")
    check(not wine_hit or "build" in record, "Wine overlay needs a build pin")
    values = {key: v for key, v in record.items() if key != "label"}
    check(values == dict(variant=["moltenvk"], src=[BASE + "/moltenvk"], dst=["lib64"]),
          "unexpected overlay")


def check_toggle(record):
    # np_feat_default_ok for Windows requires a plain switch with distinct values.
    check(not record.keys() & {"type", "launch"}, "expected a toggle")
    check(record.get("on", ["1"]) != record.get("off", ["0"]), "identical switch values")
    check(not record.keys() & {"default", "on", "off", "apps", "needed_for"}, "opt-in only")
    # np_feat_portable would also allow activation through inherited env settings.
    nonportable = {"stage", "stage32", "overrides", "patch", "variants", "launcher", "prelaunch", "postexit"}
    check(record.keys() & nonportable, "unexpected portable plugin")


def check_plugin(record, variants):
    check_toggle(record)
    check(record.get("group") == ["HedgehogWSI"], "wrong group")
    check(len(record.get("requires", [])) == 1, "requires is OR")
    for field in ("requires", "stage", "stage32"):
        for path in record.get(field, []):
            home_path(path)
    for ref in record.get("variants", []):
        check(ref in variants, "unknown variant")
    for env in record.get("env", []):
        key, sep, _ = env.partition("=")
        check(sep and re.fullmatch(r"[A-Z_][A-Z0-9_]*", key), "invalid env")
        # np_env_reserved protects Wine loader variables. WINE_D3D_CONFIG is legal.
        check(key not in RESERVED and not key.startswith(("DYLD_", "NOTPROTON_", "STEAM_COMPAT_")),
              "reserved env")
    backends = record.get("graphics_backends", [""])[0].split()
    check(backends and len(backends) == len(set(backends)), "empty or duplicate backend")
    check(set(backends) <= {"auto", "wined3d", "dxmt", "dxvk", "d3dmetal"}, "unknown backend")
    check("dxvk" not in backends, "built-in dxvk")
    return set(backends)


def expected(key):
    base = dict(group=["HedgehogWSI"], variants=[OVERLAY], compatible_with=["rosetta"],
                requires=[MVK], graphics_backends=["wined3d"], env=[PRESENT])
    if key == "MVK":
        base.update(graphics_backends=["auto wined3d d3dmetal dxmt"])
    elif key == "DX9":
        base.update(env=["WINE_D3D_CONFIG=renderer=vulkan", PRESENT], overrides=["d3d9=b"])
    else:
        path = BASE + "/" + key.lower()
        base.update(requires=[path + ".ready"], stage=[path + "/x64"], stage32=[path + "/x32"])
        if key == "DXMT":
            del base["variants"]
            base.update(compatible_with=["notproton-26.3*"], graphics_backends=["dxmt"],
                        overrides=["dxgi=n;d3d11=n;d3d10core=n;winemetal=b"],
                        env=["DXMT_ASYNC_PRESENT=1"])
        else:
            base.update(overrides=["d3d11=n;d3d10core=n"])
    return base


def validate(plugins, variants):
    plugin, _ = parse(plugins, "plugin")
    variant, _ = parse(variants, "variant")
    check_variant(variant)
    keys = ("MVK", "DX9", "DXMT", "DXVK")
    check(set(plugin) == {PREFIX + key for key in keys}, "plugin IDs")
    staging = set()
    for key in keys:
        record = plugin[PREFIX + key]
        backends = check_plugin(record, variant)
        if "stage" in record or "stage32" in record:
            check(staging.isdisjoint(backends), "overlapping DLL staging")
            staging.update(backends)
    for key in keys:
        actual = {k: v for k, v in plugin[PREFIX + key].items() if k not in ("label", "description")}
        check(actual == expected(key), f"{key} launch contract: {actual}")


class Descriptors(unittest.TestCase):
    plugins = PLUGIN.read_text(encoding="utf-8")
    variants = VARIANT.read_text(encoding="utf-8")

    def test_shipped(self):
        validate(self.plugins, self.variants)

    def test_plugin_mutations(self):
        mutations = [
            (PREFIX + "MVK", "NOTPROTON_mvk", "bad-id"),
            (PREFIX + "MVK", "NOTPROTON_" + "A" * 182, "bad-id"),
            (PREFIX + "DX9", PREFIX + "MVK", "duplicate-id"),
            ("group =", "foo =", "unknown-field"),
            ("group =", "group = x\ngroup =", "field limit"),
            ("group =", "default = 1\ngroup =", "opt-in"),
            ("group =", "type = button\ngroup =", "expected a toggle"),
            ("group =", "off = 1\ngroup =", "identical switch values"),
            ("group =", "open = x\n" * 5 + "group =", "field limit"),
            ("variants = " + OVERLAY, "", "portable plugin"),
            ("group =", "env = X=1\n" * 17 + "group =", "field limit"),
            ("group =", f"requires = {MVK}\ngroup =", "requires is OR"),
            ("group =", "description = a\tb\ngroup =", "bad value"),
            ("group =", "#" * 2048 + "\ngroup =", "line-too-long"),
            ("label = Vulkan via HedgehogWSI MoltenVK", "", "missing-required"),
            (OVERLAY, "no-such-overlay", "unknown variant"),
            (BASE, "/" + BASE, "home path"),
            ("auto wined3d", "auto auto", "duplicate backend"),
            ("auto wined3d", "dxvk wined3d", "built-in dxvk"),
            ("graphics_backends = dxmt", "graphics_backends = wined3d", "overlapping"),
            ("dxmt/x32", "dxmt/../x64", "home path"),
            ("dxmt/x32", "dxmt/x64", "launch contract"),
            ("winemetal=b", "winemetal=n", "launch contract"),
            ("notproton-26.3*", "rosetta", "launch contract"),
            ("dxvk.ready", "dxmt.ready", "launch contract"),
        ]
        for before, after, message in mutations:
            with self.subTest(before=before, after=after), self.assertRaisesRegex(ValueError, message):
                validate(self.plugins.replace(before, after, 1), self.variants)

    def test_reserved_env(self):
        for name in RESERVED | {"DYLD_LIBRARY_PATH", "NOTPROTON_TEST", "STEAM_COMPAT_DATA_PATH"}:
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "reserved env"):
                validate(self.plugins.replace(PRESENT, name + "=1", 1), self.variants)

    def test_variant_mutations(self):
        for before, after, message in [
            (OVERLAY, "_bad", "bad-id"),
            (OVERLAY, "a" * 65, "bad-id"),
            ("dst = lib64", "", "missing-required"),
            ("lib64", "LiB64/Wine", "build pin"),
            ("lib64", "../lib64", "unsafe dst"),
            (BASE, "../other", "home path"),
            ("dst =", "build = 26.3\n" * 9 + "dst =", "field limit"),
            ("lib64", "lib", "unexpected overlay"),
        ]:
            with self.subTest(after=after), self.assertRaisesRegex(ValueError, message):
                validate(self.plugins, self.variants.replace(before, after))

    @unittest.skipUnless(os.getenv("NOTPROTON_SRC"), "set NOTPROTON_SRC for upstream comparison")
    def test_upstream_normalizer(self):
        source = Path(os.environ["NOTPROTON_SRC"]) / "dylib/feats/compat_run.sh"
        # Extract only the quoted AWK program. Never source the launch script.
        match = re.search(
            r"""awk\s+-v kind="\$np_conf_kind"\s+-v shown="\$np_conf_shown"\s+'(.*?)'\s+"\$@"\s""",
            source.read_text(encoding="utf-8"), re.S,
        )
        self.assertIsNotNone(match, "could not locate NotProton AWK normalizer")
        for kind, path in (("plugin", PLUGIN), ("variant", VARIANT)):
            with self.subTest(kind=kind):
                _, expected_rows = parse(path.read_text(encoding="utf-8"), kind)
                output = subprocess.check_output(
                    ["awk", "-v", "kind=" + kind, "-v", "shown=", match.group(1), str(path)],
                    env=dict(os.environ, LC_ALL="C"), text=True,
                )
                rows = [tuple(line.split("\t")) for line in output.splitlines()
                        if not line.startswith("== ")]
                self.assertEqual(rows, expected_rows)


if __name__ == "__main__":
    unittest.main()
