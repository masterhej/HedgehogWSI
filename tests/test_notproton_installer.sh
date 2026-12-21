#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
unset CDPATH
root="$(cd "$(dirname "$0")/.." && pwd -P)"
parent="${1:-$root/build/test-notproton-sandbox}"
mkdir -p "$parent"
sandbox="$(mktemp -d "$parent/run.XXXXXXXX")"
sandbox="$(cd "$sandbox" && pwd -P)"
trap 'rm -rf "$sandbox"' EXIT
export TMPDIR="$sandbox" HOME="$sandbox/test home" PYTHONDONTWRITEBYTECODE=1
np="$HOME/Library/Application Support/notproton"
store="$HOME/Library/HedgehogWSI/notproton"
plugin="$np/plugins/hedgehogwsi.conf"
variant="$np/variants/hedgehogwsi.conf"
mvk="$store/moltenvk/libMoltenVK.dylib"
runner="$np/runners/crossover-26.3/CrossOver"
installer="$root/tools/notproton/install_notproton.sh"
bottle="$root/tools/crossover/apply_crossover.sh"
fixtures="$sandbox/build inputs"
lib="$fixtures/libMoltenVK.dylib"
mt="$fixtures/dxmt"
vk="$fixtures/dxvk"
full=(--apply --dylib "$lib" --dxmt-dir "$mt" --dxvk-dir "$vk")

fail() {
    printf 'FAIL: %s\n' "$*" >&2
    exit 1
}

reject() {
    local message="$1" result
    shift
    if result="$("$@" 2>&1)"; then
        fail "unexpected success: $*"
    fi
    [[ "$result" == *"$message"* ]] || fail "expected '$message' from $*, got '$result'"
}

contains() {
    [[ "$1" == *"$2"* ]] || fail "missing '$2' in '$1'"
}

# Include dotfiles, directory entries, inode, file mtime and bytes. Ignore access times.
snapshot() {
    python3 - "$1" <<'PY'
from hashlib import sha256
from pathlib import Path
import sys

root = Path(sys.argv[1])
for path in sorted(root.rglob("*")):
    stat = path.lstat()
    data = sha256(path.read_bytes()).hexdigest() if path.is_file() else "-"
    print(path.relative_to(root), stat.st_ino, stat.st_mtime_ns if path.is_file() else "-", data)
PY
}

verify_manifest() {
    python3 - "$store" "$1" "$plugin" "$variant" <<'PY'
from hashlib import sha256
from pathlib import Path
import sys

store = Path(sys.argv[1])
lines = (store / "manifest.env").read_text().splitlines()
assert lines.pop(0) == "# HedgehogWSI NotProton state manifest v1"
assert len(lines) == int(sys.argv[2]), lines
files = set()
for row in lines:
    key, name = row.split(" ", 1)
    path = Path(name)
    assert path.is_absolute() and path not in files and path.name != "manifest.env"
    assert key == "FILE=" + sha256(path.read_bytes()).hexdigest()
    files.add(path)
expected = {p for p in store.rglob("*") if p.is_file() and p.name != "manifest.env"}
assert files == expected | {Path(p) for p in sys.argv[3:]}
PY
}

make_fixtures() {
    mkdir -p "$fixtures" "$runner/lib64" "$runner/lib/wine" \
        "$np/runners/crossover-26.3+hedgehogwsi-mvk@1234/CrossOver" "$HOME/Steam/compatdata/42"
    printf 'original library\n' > "$runner/lib64/libMoltenVK.dylib"
    printf 'original prefix\n' > "$HOME/Steam/compatdata/42/user.reg"
    python3 - "$fixtures" <<'PY'
from pathlib import Path
import struct
import sys

root = Path(sys.argv[1])
x86, arm = 0x01000007, 0x0100000c

def thin(cpu):
    return struct.pack("<8I", 0xfeedfacf, cpu, 3, 6, 0, 0, 0, 0)

(root / "arm.dylib").write_bytes(thin(arm))
(root / "intel.dylib").write_bytes(thin(x86))
fat = struct.pack(">II", 0xcafebabe, 2)
fat += struct.pack(">5I", x86, 3, 48, 32, 0) + struct.pack(">5I", arm, 3, 80, 32, 0)
(root / "libMoltenVK.dylib").write_bytes(fat + thin(x86) + thin(arm))
for arch, machine in (("x64", 0x8664), ("x32", 0x014c)):
    data = bytearray(256)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 60, 128)
    struct.pack_into("<4sH", data, 128, b"PE\0\0", machine)
    for key in ("dxmt", "dxvk"):
        folder = root / key / arch
        folder.mkdir(parents=True)
        for name in ("d3d11", "d3d10core", "dxgi"):
            if key == "dxmt" or name != "dxgi":
                (folder / (name + ".dll")).write_bytes(data + key.encode())
PY
    if [[ "$(uname -s)" == Darwin ]]; then
        # Exercise real lipo, otool and codesign with a loadable, dependency-free fixture.
        printf 'int fixture(void) { return 1; }\n' > "$fixtures/fixture.c"
        clang -dynamiclib -arch x86_64 -arch arm64 -install_name @rpath/libMoltenVK.dylib \
            "$fixtures/fixture.c" -o "$lib"
        lipo "$lib" -thin x86_64 -output "$fixtures/intel.dylib"
        lipo "$lib" -thin arm64 -output "$fixtures/arm.dylib"
    fi
}

test_guards() {
    local notice="tools/notproton/install_notproton.sh"
    mkdir -p "$sandbox/other/CrossOver/lib/wine"
    reject "$notice" bash "$bottle" --runner "$runner"
    reject "tools/notproton/README.md" bash "$bottle" --status --bottle "$np/runners/crossover-26.3"
    reject "$notice" bash "$bottle" --apply --bottle "$sandbox/other/CrossOver"
    reject "runners" "$installer" --apply --dylib "$lib" --payload-dir "$runner" --force
    reject "compatdata" "$installer" --apply --dylib "$lib" --notproton-dir "$HOME/Steam/compatdata"
    reject "Expected directory" "$installer" --apply --dylib "$lib" --notproton-dir "$lib/invalid"
    reject "one action" "$installer" --apply --revert
    reject "Missing value" "$installer" --apply --dylib
}

test_poison() {
    local bad="$mt/x32/d3d11.dll" saved="$fixtures/saved.dll"
    reject "x86_64" "$installer" --apply --dylib "$fixtures/arm.dylib"
    reject "requires" "$installer" --apply --dxvk-dir "$vk"
    touch "$mt/x64/winemetal.dll"
    reject "winemetal.dll" "$installer" "${full[@]}"
    rm "$mt/x64/winemetal.dll"
    cp "$bad" "$saved"
    printf 'Wine builtin DLL' | dd of="$bad" bs=1 seek=64 conv=notrunc 2>/dev/null
    reject "Wine builtin DLL" "$installer" "${full[@]}"
    cp "$mt/x64/d3d11.dll" "$bad"
    reject "x32 PE" "$installer" "${full[@]}"
    cp "$saved" "$bad"
    cp "$vk/x64/d3d11.dll" "$saved"
    cp "$vk/x32/d3d11.dll" "$vk/x64/d3d11.dll"
    reject "x64 PE" "$installer" "${full[@]}"
    printf 'broken' > "$vk/x64/d3d11.dll"
    reject "MZ" "$installer" "${full[@]}"
    cp "$saved" "$vk/x64/d3d11.dll"
    printf 'PX' | dd of="$vk/x64/d3d11.dll" bs=1 seek=128 conv=notrunc 2>/dev/null
    reject "PE header" "$installer" "${full[@]}"
    rm "$vk/x64/d3d11.dll"
    ln -s "$saved" "$vk/x64/d3d11.dll"
    reject "symlink" "$installer" "${full[@]}" --force
    rm "$vk/x64/d3d11.dll"
    mv "$saved" "$vk/x64/d3d11.dll"
    [[ ! -e "$store" && ! -e "$np/plugins" && ! -e "$np/variants" ]] || fail "preflight wrote files"
}

test_mvk() {
    local result before
    before="$(snapshot "$HOME")"
    result="$("$installer" --status)"
    contains "$result" "$np/plugins missing"
    contains "$result" "$np/variants missing"
    [[ "$(snapshot "$HOME")" == "$before" ]] || fail "status wrote files"
    result="$("$installer" --apply --dylib "$fixtures/intel.dylib" 2>&1)"
    contains "$result" "arm64"
    verify_manifest 3
    cmp "$root/tools/notproton/plugins/hedgehogwsi.conf" "$plugin"
    cmp "$root/tools/notproton/variants/hedgehogwsi.conf" "$variant"
    [[ ! -e "$store/dxmt.ready" && ! -e "$store/dxvk.ready" ]] || fail "premature sentinel"
    result="$("$installer" --status)"
    contains "$result" "MoltenVK installed"
    contains "$result" "DXMT not installed"
    contains "$result" "ok $mvk"
    contains "$result" "base runner: crossover-26.3"
    contains "$result" "variant runner: crossover-26.3+hedgehogwsi-mvk@1234"
    mkdir -p "$store/dxvk/x64"
    "$installer" --revert
    [[ -d "$store/dxvk/x64" ]] || fail "removed unrelated directory"
    rmdir "$store/dxvk/x64" "$store/dxvk" "$store"
    [[ ! -e "$store" && ! -e "$plugin" && ! -e "$variant" ]] || fail "incomplete revert"
    "$installer" --revert
}

test_linked_ancestors() {
    local home_alias="$sandbox/linked home" builds="$sandbox/linked builds"
    local linked=(env HOME="$home_alias" "$installer")
    ln -s "$HOME" "$home_alias"
    ln -s "$fixtures" "$builds"
    "${linked[@]}" --apply --dylib "$builds/libMoltenVK.dylib" \
        --dxmt-dir "$builds/dxmt" --dxvk-dir "$builds/dxvk"
    verify_manifest 15
    cmp "$root/tools/notproton/plugins/hedgehogwsi.conf" "$plugin"
    cmp "$root/tools/notproton/variants/hedgehogwsi.conf" "$variant"
    contains "$("${linked[@]}" --status)" "ok $mvk"
    contains "$("$installer" --status)" "ok $store/dxvk.ready"
    "${linked[@]}" --revert
    [[ ! -e "$store" && ! -e "$plugin" && ! -e "$variant" ]] || fail "linked home revert"

    ln -s "$runner" "$sandbox/linked runner"
    reject "runners" "${linked[@]}" --apply --dylib "$lib" --payload-dir "$sandbox/linked runner/data"
    ln -s "$lib" "$fixtures/linked.dylib"
    reject "regular dylib" "${linked[@]}" --apply --dylib "$builds/linked.dylib"
    mv "$mt/x32" "$fixtures/saved-x32"
    ln -s "$fixtures/saved-x32" "$mt/x32"
    reject "symlink" "${linked[@]}" --apply --dxmt-dir "$builds/dxmt" --force
    rm "$mt/x32"
    mv "$fixtures/saved-x32" "$mt/x32"
}

test_managed_links() {
    local subdir
    ln -s "$fixtures" "$store"
    reject "symlink" "$installer" "${full[@]}" --force
    rm "$store"
    mkdir "$store"
    ln -s "$mt" "$store/dxmt"
    reject "symlink" "$installer" --status
    reject "symlink" "$installer" "${full[@]}" --force
    rm "$store/dxmt"
    rmdir "$store"
    for subdir in plugins variants; do
        rmdir "$np/$subdir"
        ln -s "$fixtures" "$np/$subdir"
        reject "symlink" "$installer" "${full[@]}" --force
        rm "$np/$subdir"
        mkdir "$np/$subdir"
    done
    [[ ! -e "$store" && ! -e "$fixtures/hedgehogwsi.conf" ]] || fail "followed a managed link"
}

test_collisions() {
    local before
    mkdir -p "$np/plugins"
    printf 'user plugin\n' > "$plugin"
    before="$(snapshot "$HOME")"
    reject "collision" "$installer" "${full[@]}"
    [[ "$(snapshot "$HOME")" == "$before" ]] || fail "late collision partially installed"
    "$installer" "${full[@]}" --force
    verify_manifest 15
    "$installer" --revert
    mkdir -p "$store"
    ln -s "$runner/lib64" "$store/moltenvk"
    reject "symlink" "$installer" "${full[@]}" --force
    rm "$store/moltenvk"
    ln -s "$runner/lib64/libMoltenVK.dylib" "$store/manifest.env"
    reject "symlink" "$installer" --revert --force
    rm "$store/manifest.env"
}

test_full() {
    local inode before result
    "$installer" "${full[@]}"
    verify_manifest 15
    [[ -f "$store/dxmt.ready" && -f "$store/dxvk.ready" ]] || fail "missing sentinels"
    inode="$(python3 -c 'import os, sys; print(os.stat(sys.argv[1]).st_ino)' "$mvk")"
    "$installer" "${full[@]}"
    verify_manifest 15
    [[ "$(python3 -c 'import os, sys; print(os.stat(sys.argv[1]).st_ino)' "$mvk")" != "$inode" ]] ||
        fail "reused MoltenVK inode"
    touch "$store/dxmt/x32/.DS_Store" "$store/moltenvk/junk" "$store/dxvk/x64/foo.dll"
    before="$(snapshot "$HOME")"
    result="$("$installer" --status)"
    contains "$result" "DXMT installed"
    contains "$result" "DXVK installed"
    contains "$result" "stray: $store/dxmt/x32/.DS_Store"
    contains "$result" "stray: $store/moltenvk/junk"
    contains "$result" "stray: $store/dxvk/x64/foo.dll"
    reject "collision" "$installer" "${full[@]}" --force
    [[ "$(snapshot "$HOME")" == "$before" ]] || fail "stray files modified"
    rm "$store/dxmt/x32/.DS_Store" "$store/dxvk/x64/foo.dll"
    printf 'changed\n' >> "$mvk"
    rm "$store/dxmt/x64/d3d11.dll"
    result="$("$installer" --status)"
    contains "$result" "MODIFIED $mvk"
    contains "$result" "missing $store/dxmt/x64/d3d11.dll"
    before="$(snapshot "$HOME")"
    reject "MODIFIED" "$installer" --revert
    reject "MODIFIED" "$installer" "${full[@]}"
    [[ "$(snapshot "$HOME")" == "$before" ]] || fail "modified-file protection"
    result="$("$installer" --revert --force)"
    contains "$result" "automatically restores prefix-staged DLLs on the next game launch"
    [[ ! -e "$plugin" && ! -e "$variant" && ! -e "$store/manifest.env" &&
       ! -e "$store/dxmt" && ! -e "$store/dxvk" && ! -e "$mvk" &&
       -f "$store/moltenvk/junk" ]] || fail "forced revert removed unrelated files or left payloads"
    rm "$store/moltenvk/junk"
}

test_incremental() {
    "$installer" --apply --dxmt-dir "$mt"
    verify_manifest 9
    [[ ! -e "$mvk" && ! -e "$store/dxvk.ready" ]] || fail "unexpected MoltenVK or DXVK"
    "$installer" --apply --dylib "$lib"
    "$installer" --apply --dxvk-dir "$vk"
    verify_manifest 15
    cp "$store/manifest.env" "$fixtures/manifest"
    grep -v 'dxmt/x32/d3d11.dll' "$fixtures/manifest" > "$store/manifest.env"
    reject "Incomplete dxmt" "$installer" --apply --dylib "$lib"
    mv "$fixtures/manifest" "$store/manifest.env"
    printf 'changed\n' >> "$mvk"
    reject "MODIFIED" "$installer" --apply --dxvk-dir "$vk" --force
    "$installer" --apply --dylib "$lib" --force
    verify_manifest 15
    mv "$vk/x32" "$fixtures/optional"
    "$installer" --apply --dxvk-dir "$vk"
    verify_manifest 13
    [[ -d "$store/dxvk/x32" && ! -e "$store/dxvk/x32/d3d11.dll" ]] || fail "stale i386 DLLs"
    mv "$fixtures/optional" "$vk/x32"
    cp "$store/manifest.env" "$fixtures/manifest"
    printf 'FILE=%064d %s\n' 0 "$runner/lib64/libMoltenVK.dylib" >> "$store/manifest.env"
    reject "manifest path" "$installer" --revert --force
    mv "$fixtures/manifest" "$store/manifest.env"
    "$installer" --revert
}

test_failed_update() {
    local previous
    "$installer" "${full[@]}"
    previous="$(snapshot "$HOME")"
    # A signing error must not take down working descriptors or readiness gates.
    mkdir "$sandbox/fail-sign"
    printf '#!/bin/sh\nexit 1\n' > "$sandbox/fail-sign/codesign"
    chmod +x "$sandbox/fail-sign/codesign"
    reject "codesign" env PATH="$sandbox/fail-sign:$PATH" "$installer" "${full[@]}"
    verify_manifest 15
    python3 - "$store" "$installer" <<'PY'
import fcntl
import os
import subprocess
import sys

lock = os.open(sys.argv[1], os.O_RDONLY)
try:
    fcntl.flock(lock, fcntl.LOCK_EX)
    result = subprocess.run([sys.argv[2], "--revert"], timeout=10, capture_output=True)
    assert result.returncode != 0, "concurrent revert succeeded"
finally:
    os.close(lock)
PY
    [[ "$(snapshot "$HOME")" == "$previous" ]] || fail "failed update changed files"
    "$installer" --revert
}

test_discovery() {
    local copy="$sandbox/release/tools/notproton" out="$sandbox/release/out"
    local custom=("--notproton-dir" "$sandbox/custom np" "--payload-dir" "$sandbox/custom data")
    mkdir -p "$copy" "$out/moltenvk-build"
    cp -R "$root/tools/notproton/." "$copy/"
    # Neither a single architecture nor unrelated DLL directories identify DXMT.
    mkdir -p "$copy/dxmt-build/x64" "$copy/x64" "$copy/x32"
    cp "$mt/x64/dxgi.dll" "$copy/dxmt-build/x64/"
    cp "$vk/x64/d3d11.dll" "$copy/x64/"
    cp "$vk/x32/d3d11.dll" "$copy/x32/"
    reject "No payloads" "$copy/install_notproton.sh" --apply
    cp "$lib" "$copy/libMoltenVK.dylib"
    "$copy/install_notproton.sh" --apply
    verify_manifest 3
    "$installer" --revert
    cp -R "$mt" "$copy/dxmt"
    "$copy/install_notproton.sh" --apply
    verify_manifest 10
    "$installer" --revert
    mv "$copy/libMoltenVK.dylib" "$out/moltenvk-build/"
    mv "$copy/dxmt" "$out/dxmt-build"
    "$copy/install_notproton.sh" --apply "${custom[@]}"
    contains "$("$installer" --status "${custom[@]}")" "ok $sandbox/custom data/dxmt.ready"
    grep -Fq "$sandbox/custom data/moltenvk" "$sandbox/custom np/variants/hedgehogwsi.conf"
    "$installer" --revert "${custom[@]}"
    [[ ! -e "$sandbox/custom data" && ! -e "$store" ]] || fail "custom root not cleaned"
}

make_fixtures
runners_before="$(snapshot "$np/runners")"
prefix_before="$(snapshot "$HOME/Steam/compatdata")"
test_guards
test_poison
test_mvk
test_linked_ancestors
test_managed_links
test_collisions
test_full
test_incremental
test_failed_update
test_discovery
[[ "$(snapshot "$np/runners")" == "$runners_before" ]] || fail "changed base or variant runner"
[[ "$(snapshot "$HOME/Steam/compatdata")" == "$prefix_before" ]] || fail "changed Steam prefix"
printf 'NotProton installer tests passed\n'
