#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Install NotProton descriptors and their private payloads without editing a runner.
set -euo pipefail

usage() {
    printf '%s\n' 'Usage: install_notproton.sh (--apply | --revert | --status) [options]
  --apply                 Install or update selected payloads and both descriptors
  --revert                Remove the files tracked by manifest.env
  --status                Inspect runners, installed backends and SHA-256 hashes
  --dylib PATH            Patched libMoltenVK.dylib with an x86_64 slice
  --dxmt-dir DIR          DXMT build containing x64/ and x32/
  --dxvk-dir DIR          DXVK-macOS x64/ and optional x32/ (requires MoltenVK)
  --notproton-dir DIR     Default $HOME/Library/Application Support/notproton
  --payload-dir DIR       Default $HOME/Library/HedgehogWSI/notproton
  --force                 Replace conflicting targets or remove modified tracked files
  -h, --help              Show this help

With no payload options, --apply checks beside the installer and in out/{moltenvk,dxmt}-build.'
}

die() {
    printf 'ERROR: %s\n' "$*" >&2
    exit 1
}

action=
force=0
dylib=
dxmt=
dxvk=
np="$HOME/Library/Application Support/notproton"
store="$HOME/Library/HedgehogWSI/notproton"
while [[ $# -gt 0 ]]; do
    case "$1" in
        -h|--help) usage; exit 0 ;;
        --apply|--revert|--status)
            [[ -z "$action" ]] || die "Choose one action."
            action="$1"
            ;;
        --force) force=1 ;;
        --dylib|--dxmt-dir|--dxvk-dir|--notproton-dir|--payload-dir)
            [[ $# -ge 2 && -n "${2:-}" && "${2:-}" != --* ]] || die "Missing value for $1"
            case "$1" in
                --dylib) dylib="$2" ;;
                --dxmt-dir) dxmt="$2" ;;
                --dxvk-dir) dxvk="$2" ;;
                --notproton-dir) np="$2" ;;
                --payload-dir) store="$2" ;;
            esac
            shift
            ;;
        *) die "Unknown argument: $1" ;;
    esac
    shift
done
[[ -n "$action" ]] || { usage >&2; exit 1; }
command -v python3 >/dev/null || die "Python 3 is required."
here="$(CDPATH= cd -- "$(dirname "$0")" && pwd -P)"
if [[ "$action" == --apply && -z "$dylib$dxmt$dxvk" ]]; then
    for dir in "$here" "$here/moltenvk" "$here/moltenvk-build" "$here/../../out/moltenvk-build"; do
        if [[ -f "$dir/libMoltenVK.dylib" ]]; then
            dylib="$dir/libMoltenVK.dylib"
            break
        fi
    done
    for dir in "$here/dxmt" "$here/dxmt-build" "$here" "$here/../../out/dxmt-build"; do
        if [[ -f "$dir/x64/dxgi.dll" && -f "$dir/x32/dxgi.dll" ]]; then
            dxmt="$dir"
            break
        fi
    done
    [[ -n "$dylib$dxmt" ]] || die "No payloads found. Supply --dylib or --dxmt-dir."
fi

# Keep binary parsing, path checks and the transaction in one Python process.
# -c avoids a temporary here-document even on Bash 3.2 during read-only status.
exec python3 -B -c '
import fcntl
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from contextlib import ExitStack


def resolve_directory(path):
    try:
        return Path(path).resolve()
    except (OSError, RuntimeError) as error:
        sys.exit(f"ERROR: Cannot resolve directory {path}: {error}")


def resolve_parent(value):
    # Resolve aliases such as a linked home or build tree, but leave the
    # managed store and the input dylib themselves visible to is_symlink().
    path = Path(value)
    if path.name == "..":
        return resolve_directory(path)
    return resolve_directory(path.parent) / path.name


_, script, action, force, np_dir, payload_dir, dylib, dxmt, dxvk = sys.argv
here = Path(script)
np = resolve_directory(np_dir)
store = resolve_parent(payload_dir)
manifest = store / "manifest.env"
header = "# HedgehogWSI NotProton state manifest v1"
variant, plugin = (np / d / "hedgehogwsi.conf" for d in ("variants", "plugins"))
mvk = store / "moltenvk/libMoltenVK.dylib"
ready = {key: store / (key + ".ready") for key in ("dxmt", "dxvk")}
machines = {"x64": 0x8664, "x32": 0x014c}
names = {"dxmt": ("dxgi.dll", "d3d11.dll", "d3d10core.dll"),
         "dxvk": ("d3d11.dll", "d3d10core.dll")}
dlls = {(key, arch): [store / key / arch / name for name in files]
        for key, files in names.items() for arch in machines}
binaries = [mvk] + [path for paths in dlls.values() for path in paths]
leaves = sorted({path.parent for path in binaries})
# Insertion order is publication order. Revert walks the same list backwards.
targets = binaries + list(ready.values()) + [variant, plugin]


def require(ok, message):
    if not ok:
        sys.exit(f"ERROR: {message}")


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as src:
        for chunk in iter(lambda: src.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def check_directory(path):
    require(not path.is_symlink(), f"Refusing symlink: {path}")
    require(not path.exists() or path.is_dir(), f"Expected directory: {path}")


def check_targets():
    for root in (Path(np_dir), Path(payload_dir), np, store):
        require(not re.search(r"[\r\n\t]", str(root)), f"Invalid directory: {root!r}")
        require(not any(p.casefold() in ("runners", "compatdata") for p in root.parts),
                f"Refusing to manage files under runners or compatdata: {root}")
    require(not any(leaf == np or leaf in np.parents for leaf in leaves),
            "Keep NotProton descriptors outside payload leaves.")
    for base in (np, store.parent):
        for parent in (base, *base.parents):
            if parent.exists():
                require(parent.is_dir(), f"Expected directory: {parent}")
                break
    # Check each managed component from the top down, before inspecting files.
    for directory in (store, store / "dxmt", store / "dxvk", *leaves, plugin.parent, variant.parent):
        check_directory(directory)
    for path in targets + [manifest]:
        require(not path.is_symlink(), f"Refusing symlink: {path}")
        require(not path.exists() or path.is_file(), f"Expected regular file: {path}")


def read_manifest():
    if not manifest.exists():
        return {}
    lines = manifest.read_text(encoding="utf-8").rstrip("\n").split("\n")
    require(lines and lines[0] == header, f"Unrecognized manifest: {manifest}")
    tracked = {}
    for line in lines[1:]:
        match = re.fullmatch(r"FILE=([0-9a-f]{64}) (/.+)", line)
        require(match, f"Invalid entry in {manifest}")
        digest, name = match.groups()
        path = Path(name)
        require(path in targets and str(path) == name and path not in tracked,
                f"Unexpected or duplicate manifest path: {name}")
        tracked[path] = digest
    return tracked


def portable_archs(path):
    # Mach-O thin headers, FAT and FAT64, in either byte order.
    thin = {b"\xcf\xfa\xed\xfe": "<", b"\xfe\xed\xfa\xcf": ">"}
    fat = {b"\xca\xfe\xba\xbe": (">", "IIIII"), b"\xbe\xba\xfe\xca": ("<", "IIIII"),
           b"\xca\xfe\xba\xbf": (">", "IIQQII"), b"\xbf\xba\xfe\xca": ("<", "IIQQII")}
    with path.open("rb") as src:
        magic = src.read(4)
        if magic in thin:
            cpus = {struct.unpack(thin[magic] + "I", src.read(4))[0]}
        else:
            require(magic in fat, f"Invalid Mach-O header: {path}")
            order, fmt = fat[magic]
            count, = struct.unpack(order + "I", src.read(4))
            record = struct.Struct(order + fmt)
            require(0 < count <= 64, f"Invalid FAT count: {path}")
            cpus = set()
            for i in range(count):
                src.seek(8 + i * record.size)
                cpu, _, offset, size, *_ = record.unpack(src.read(record.size))
                require(size >= 8 and offset + size <= path.stat().st_size, f"Invalid FAT slice: {path}")
                src.seek(offset)
                kind = src.read(4)
                if kind in thin:
                    require(struct.unpack(thin[kind] + "I", src.read(4))[0] == cpu,
                            f"Mismatched FAT slice: {path}")
                    cpus.add(cpu)
    return {name for cpu, name in ((0x01000007, "x86_64"), (0x0100000c, "arm64")) if cpu in cpus}


def check_mvk(path):
    require(path.is_file() and not path.is_symlink(), f"Expected regular dylib: {path}")
    if shutil.which("lipo"):
        archs = subprocess.check_output(["lipo", "-archs", path], text=True).split()
    else:
        archs = portable_archs(path)
    require("x86_64" in archs, f"Missing x86_64 Mach-O slice: {path}")
    if "arm64" not in archs:
        print(f"WARNING: No arm64 slice in {path}", file=sys.stderr)
    if shutil.which("otool"):
        for arch in archs:
            ids = subprocess.check_output(["otool", "-arch", arch, "-D", path], text=True)
            require(ids.splitlines()[1:] == ["@rpath/libMoltenVK.dylib"],
                    f"Expected install name @rpath/libMoltenVK.dylib ({arch}): {path}")


def check_pe(path, arch):
    require(path.is_file() and not path.is_symlink(), f"Expected regular DLL: {path}")
    with path.open("rb") as src:
        head = src.read(4096)
        require(len(head) >= 64 and head.startswith(b"MZ"), f"Missing MZ header: {path}")
        require(b"Wine builtin DLL" not in head, f"Wine builtin DLL rejected: {path}")
        offset, = struct.unpack_from("<I", head, 60)
        src.seek(offset)
        require(offset >= 64 and src.read(4) == b"PE\0\0", f"Invalid PE header: {path}")
        require(src.read(2) == struct.pack("<H", machines[arch]), f"Expected {arch} PE machine: {path}")


def add_dlls(plan, key, root):
    require(root.is_dir(), f"Missing {key} directory: {root}")
    for entry in root.rglob("*"):
        require(not entry.is_symlink(), f"Refusing symlink: {entry}")
        require(key != "dxmt" or entry.name.lower() != "winemetal.dll",
                f"Use the runner-provided winemetal.dll, remove {entry}")
    for arch in machines:
        folder = root / arch
        if key == "dxvk" and arch == "x32" and not folder.exists():
            continue
        require(folder.is_dir(), f"Missing directory: {folder}")
        if key == "dxvk" and arch == "x32" and not any(folder.iterdir()):
            continue
        for dest in dlls[key, arch]:
            source = folder / dest.name
            check_pe(source, arch)
            plan[dest] = source
    plan[ready[key]] = b"ready\n"


def plan_apply(old):
    plan = {}
    if dylib:
        source = resolve_parent(dylib)
        check_mvk(source)
        plan[mvk] = source
    if dxmt:
        add_dlls(plan, "dxmt", resolve_directory(dxmt))
    if dxvk:
        require(dylib or mvk in old, "--dxvk-dir requires --dylib or installed MoltenVK.")
        add_dlls(plan, "dxvk", resolve_directory(dxvk))
    if mvk in plan and ready["dxvk"] in old:
        plan[ready["dxvk"]] = b"ready\n"
    # Explicitly selecting an x64-only build retires any previously managed i386 pair.
    retired = {p for p in dlls["dxvk", "x32"] if dxvk and p in old and p not in plan}
    for dest in (variant, plugin):
        source = here / dest.parent.name / dest.name
        require(source.is_file() and not source.is_symlink(), f"Missing descriptor: {source}")
        data = source.read_bytes()
        prefix = b"Library/HedgehogWSI/notproton"
        if store != resolve_parent(Path.home() / prefix.decode()):
            data = data.replace(prefix, str(store).encode("utf-8"))
        plan[dest] = data
    return plan, retired


def integrity(path, old):
    if not path.exists():
        return "missing"
    return "ok" if sha256(path) == old[path] else "MODIFIED"


def strays(old):
    return [entry for leaf in leaves if leaf.is_dir() for entry in leaf.iterdir()
            if entry not in old]


def complete(key, files):
    required = [ready[key], *dlls[key, "x64"]]
    if key == "dxvk":
        required.append(mvk)
    if key == "dxmt" or any(p in files for p in dlls[key, "x32"]):
        required.extend(dlls[key, "x32"])
    return all(p in files for p in required)


def status(old):
    for directory in (plugin.parent, variant.parent):
        print(directory, "exists" if directory.is_dir() else "missing")
    runners = np / "runners"
    found = False
    if runners.is_dir():
        for entry in sorted(runners.iterdir()):
            if entry.name.startswith("crossover-") and entry.is_dir():
                print("variant runner:" if "+" in entry.name else "base runner:", entry.name)
                found = True
    if not found:
        print("No NotProton runners detected.")
    print("Manifest SHA-256:", manifest if manifest.exists() else "not installed")
    states = {path: integrity(path, old) for path in old}
    for path, state in states.items():
        print(state, path)
    present = {p for p in old if states[p] != "missing"}
    print("MoltenVK", "installed" if mvk in present else "not installed")
    for key in ready:
        print(key.upper(), "installed" if complete(key, present) else "not installed")
    for path in sorted(strays(old)):
        print("stray:", path)
    for path in [variant, plugin, *ready.values()]:
        if path.exists() and path not in old:
            print("untracked:", path)


def preflight(old, plan, retired):
    for path in old:
        state = integrity(path, old)
        if state == "MODIFIED":
            require(force == "1" and (path in plan or path in retired),
                    f"MODIFIED: {path}. Back up edits before using --force with the affected payload.")
        if state == "missing" and path not in retired and path not in plan:
            sys.exit(f"ERROR: Missing managed file: {path}. Supply the affected payload again.")
    if action == "--revert":
        return
    files = (set(old) | set(plan)) - retired
    for key, gate in ready.items():
        if gate in files:
            require(complete(key, files), f"Incomplete {key} manifest. Supply --{key}-dir again.")
    for path in set(strays(old)) | {p for p in targets if p.exists() and p not in old}:
        require(path in plan and force == "1",
                f"Untracked collision: {path}. Move it aside or use --force for a replacement.")
    if dxvk and not dylib:
        check_mvk(mvk)


def prepare_binary(source, temp, dest):
    shutil.copyfile(source, temp)
    require(sha256(source) == sha256(temp), f"Failed copy: {source}")
    if shutil.which("xattr"):
        attrs = subprocess.check_output(["xattr", temp], text=True).splitlines()
        if "com.apple.quarantine" in attrs:
            subprocess.run(["xattr", "-d", "com.apple.quarantine", temp], check=True)
    if dest == mvk and shutil.which("codesign"):
        subprocess.run(["codesign", "--force", "--sign", "-", temp], check=True)
        subprocess.run(["codesign", "--verify", "--strict", temp], check=True)


def remove(path):
    if path.exists():
        path.unlink()


def publish(old, plan, retired):
    # Serialize writers without leaving lock files behind on interrupted runs.
    store.mkdir(parents=True, exist_ok=True)
    lock = os.open(store, os.O_RDONLY)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        require(read_manifest() == old, "Installation changed. Retry the command.")
        commit(old, plan, retired)
    finally:
        os.close(lock)


def commit(old, plan, retired):
    # Stage on the destination volumes, outside all overlay and staging leaves.
    # Keep backups until the manifest commits, including during a revert.
    with ExitStack() as work, ExitStack() as rollback:
        scratch = {}
        staged = {}
        hashes = {path: digest for path, digest in old.items() if path not in retired}
        for path in targets + [manifest]:
            if path not in plan and path not in retired and path != manifest:
                continue
            if path in retired and not path.exists():
                continue
            root = path.parent if path in (variant, plugin) else store
            if root not in scratch:
                root.mkdir(parents=True, exist_ok=True)
                scratch[root] = Path(work.enter_context(tempfile.TemporaryDirectory(
                    prefix=".hedgehogwsi-", dir=root)))
            temp = scratch[root] / (str(len(staged)) + ".tmp")
            staged[path] = temp
            if path == manifest and plan:
                rows = [f"FILE={hashes[p]} {p}" for p in targets if p in hashes]
                temp.write_text("\n".join([header] + rows) + "\n", encoding="utf-8")
            elif path in plan:
                if path in binaries:
                    prepare_binary(plan[path], temp, path)
                else:
                    temp.write_bytes(plan[path])
                hashes[path] = sha256(temp)

        if plan:
            for path in plan:
                path.parent.mkdir(parents=True, exist_ok=True)
            if ready["dxvk"] in hashes:
                (store / "dxvk/x32").mkdir(parents=True, exist_ok=True)

        # Save originals first. Unlink old gates before touching their DLLs.
        # Each binary gets a fresh vnode for Rosetta, even on identical updates.
        for path in reversed(list(staged)):
            if path.exists():
                backup = staged[path].with_suffix(".old")
                os.link(path, backup)
                rollback.callback(os.replace, backup, path)
            else:
                rollback.callback(remove, path)
        for path in reversed(targets):
            if path in retired or (path in plan and path in ready.values()):
                remove(path)
        for path, temp in staged.items():
            if path in plan or (path == manifest and plan):
                if path in binaries:
                    remove(path)
                os.replace(temp, path)
        if not plan:
            remove(manifest)
        rollback.pop_all()


def revert(old):
    if not manifest.exists():
        print("No HedgehogWSI manifest. Nothing to revert.")
        return
    preflight(old, {}, set(old))
    publish(old, {}, set(old))
    directories = {p.parent for p in old if p in binaries}
    for key, gate in ready.items():
        if gate in old:
            directories.update((store / key, store / key / "x32"))
    directories.add(store)
    for directory in sorted(directories, reverse=True):
        try:
            directory.rmdir()
        except OSError:
            pass  # Never recursively remove directories or delete unrelated files.
    print("Reverted HedgehogWSI NotProton integration.")
    if any(path in old for path in ready.values()):
        print("NotProton automatically restores prefix-staged DLLs on the next game launch.")


def main():
    check_targets()
    old = read_manifest()
    if action == "--status":
        status(old)
    elif action == "--revert":
        revert(old)
    else:
        plan, retired = plan_apply(old)
        preflight(old, plan, retired)
        publish(old, plan, retired)
        print(f"Installed HedgehogWSI for NotProton. SHA-256 manifest: {manifest}")


try:
    main()
except (OSError, ValueError, struct.error, subprocess.CalledProcessError) as error:
    sys.exit(f"ERROR: {error}")
' "$here" "$action" "$force" "$np" "$store" "$dylib" "$dxmt" "$dxvk"
