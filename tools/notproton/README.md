<!-- SPDX-License-Identifier: MIT -->
# HedgehogWSI for NotProton

Install once, then choose a graphics path per Steam game. All four plugins
start off. The installer leaves runners, Steam prefixes, game files and the
CrossOver application alone.

## Quickstart

Use a NotProton build with plugins, runner variants and `stage32` support.
You need Bash 3.2 or newer, Python 3.7+ and at least one patched build of
[MoltenVK](../../upstream/moltenvk/README.md) or
[DXMT v0.72](../../upstream/dxmt/README.md). Close running games and quit
Steam and NotProton before installing, updating or reverting.

From the repository root, run the command for the operation you want.

| Operation | Command |
| --- | --- |
| Install or update | `./tools/notproton/install_notproton.sh --apply` |
| Inspect without writing | `./tools/notproton/install_notproton.sh --status` |
| Remove the integration | `./tools/notproton/install_notproton.sh --revert` |

With no payload arguments, the installer looks beside the script for
`libMoltenVK.dylib` and `dxmt/{x64,x32}`, then checks
`out/moltenvk-build/` and `out/dxmt-build/`. It does not download or build
binaries. To select builds explicitly, pass one or more payload options.
For example, to add your own Gcenx DXVK-macOS build alongside MoltenVK, run

```bash
./tools/notproton/install_notproton.sh --apply \
  --dylib out/moltenvk-build/libMoltenVK.dylib \
  --dxvk-dir "$DXVK_DIR"
```

Set `DXVK_DIR` to the extracted build root. It needs `x64/d3d11.dll` and
`x64/d3d10core.dll`. Supply the same pair in `x32/` for 32-bit games.
If MoltenVK is already installed and verified, `--dxvk-dir` works alone.
For DXMT, use `--dxmt-dir out/dxmt-build`. Both architectures must contain
`dxgi.dll`, `d3d11.dll` and `d3d10core.dll`. Leave `winemetal.dll` out of
the input tree so the runner supplies its matching bridge.

## Choose a game and backend

Reopen NotProton and Steam. In the game's compatibility settings, select
the runner and graphics backend, then enable the matching toggle in the
**HedgehogWSI** group. Only compatible toggles with installed payloads are
available. Relaunch the game after changing a toggle.

| Toggle | Graphics backend | 26.3 Rosetta | Preview Rosetta | FEX ARM64 |
| --- | --- | --- | --- | --- |
| Vulkan via HedgehogWSI MoltenVK | `auto`, `wined3d`, `d3dmetal` or `dxmt` | Eligible | Eligible, unverified | Unsupported |
| DirectX 9/9Ex via WineD3D Vulkan | `wined3d` | Eligible | Eligible, unverified | Unsupported |
| DirectX 10/11 via DXMT v0.72 Async | `dxmt` | Eligible | Excluded | Unsupported |
| DirectX 10/11 via DXVK-macOS and MoltenVK | `wined3d` | Eligible | Eligible, unverified | Unsupported |

The DX9 and DXVK-macOS toggles already select the MoltenVK variant.
The Vulkan toggle affects Vulkan calls only. Selecting it alongside
D3DMetal does not change how D3DMetal presents DirectX frames.
DXMT is pinned to `notproton-26.3*` for the CrossOver 26.3 WineMetal ABI.
FEX uses an ARM64 Wine runtime outside this integration's scope.

**Keep built-in DXVK off.** CrossOver's bundled DXVK expects features
from its own MoltenVK fork. The separate DXVK-macOS toggle uses
`wined3d` to avoid loading that bundled DXVK. Its DLLs and the DXMT DLLs
are staged on mutually exclusive backends.

## What changes and how to undo it

Two descriptors go into `plugins/` and `variants/` under
`~/Library/Application Support/notproton/`. The payloads and SHA-256
`manifest.env` live under `~/Library/HedgehogWSI/notproton/`.
Use `--notproton-dir` and `--payload-dir` for alternate roots and repeat
those options on later commands. Custom payload locations are recorded
in the installed descriptors.

NotProton creates a separate runner variant for `hedgehogwsi-mvk` and
overlays only `lib64/libMoltenVK.dylib`. Manually replacing the base
runner library is unsupported. It would affect other games, including
ones that need the bundled DXVK stack, and a runner update could undo it.
NotProton manages the lifetime of the variant copies.

DXMT and DXVK use NotProton's per-prefix DLL staging. Each plugin has one
readiness check because NotProton accepts **any** matching `requires` entry.
The installer publishes the ready file only after the required binaries
are in place. Leave the payload directories free of extra files.

- Run `--status` to inspect runners, file hashes (`ok`, `MODIFIED` or
  `missing`) and stray files. Move strays out before updating.
- Explicit updates preserve other installed backends. An x64-only DXVK
  update removes a previously managed x32 pair.
- Back up local changes before using `--force`. It permits overwriting
  conflicting targets on apply or deleting modified tracked files on
  revert. It does not restore files you chose to overwrite.
- Disable a toggle to stop using it for one game. After a full revert,
  launch each affected game through NotProton once so it automatically
  restores prefix-staged DLLs. The installer never edits Steam launch options.

## Verification limits

The installer checks binary headers and uses available macOS tools to
check the install name, clear quarantine and ad-hoc sign the installed
dylib. Use builds you trust. A successful check cannot establish that a
binary contains the intended patches or works with a particular game.
The [CrossOver bottle benchmarks](../crossover/README.md) measure a
different setup. No NotProton performance results are claimed.

The two CTest cases use local descriptors and generated fixtures.
Set `NOTPROTON_SRC` to a trusted NotProton checkout to also compare
the descriptors against the AWK normalizer in `dylib/feats/compat_run.sh`.
