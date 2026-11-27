# zomg-xr

Play **Bloons TD 6** in mixed reality on a **Meta Quest 3**, standalone, using your **own** copy of the Android game.

A user-side patcher injects a native mod into your APK. The mod hooks the game's IL2CPP code, creates an OpenXR session, and renders the game's camera in stereo. This repository contains no Ninja Kiwi files and never will.

> **Status: early development.** Not usable by players yet. The target is BTD6 **v57.4** only (Unity 6000.3.23f1, IL2CPP arm64).

## What works today

- **Modloader:** a proxy `libmain.so` loads our `libzomg.so`, then hands over to the game's original library.
- **Hooking toolkit:** lookup of IL2CPP classes, methods and fields by name; typed hooks.
- **XR bring-up (M2):** the game launches as an immersive app and renders per eye, tracking the head. It holds 72 Hz and sits in the room with passthrough, using our own display provider on GLES3.

## What's next

See [`docs/roadmap.md`](docs/roadmap.md).

| Milestone | Goal |
|---|---|
| M3 | Mixed-reality diorama: map on a real table, passthrough |
| M4 | Hand or controller input |
| M5 | UI as world-space panels |
| M6 | Comfort and polish |
| M7 | One-command patcher for players |
| M8 | Track newer game versions |

## Requirements

- Meta Quest 3 with developer mode and `adb` access
- A legitimate copy of BTD6 v57.4 for Android (APK and asset data), placed in `input/btd6-57.4/{apk,data}`
- Android NDK and CMake for the native build
- Python 3.13 (uv-managed) for the patcher
- A local signing key in `keys/` (used by the patcher)

## Build, patch, install

```bash
tools/build_native.sh
python3 tools/patch_apk.py --immersive input/btd6-57.4/apk
adb -s <quest-serial> install-multiple -r --no-incremental \
    build/patched/base.apk build/patched/split_config.arm64_v8a.apk
tools/push_assets.sh input/btd6-57.4/data     # only after a fresh install
```

- Always pass `--no-incremental`. Incremental installs have wiped the game's data before.
- Find the Quest's serial with `adb devices -l` (`model:Quest_3`), and always pass it.
- For quick native-only changes after one install: `tools/build_native.sh && tools/hotload.sh`.

Details are in [`CLAUDE.md`](CLAUDE.md) and the docs below.

## Repository layout

| Path | What |
|---|---|
| `native/proxy/` | Proxy `libmain.so` |
| `native/zomg/` | The mod: IL2CPP binding, hooks, XR |
| `third_party/shadowhook/` | Vendored [ShadowHook](https://github.com/bytedance/android-inline-hook) (MIT) |
| `tools/` | Build, patcher, asset push, device test scripts |
| `docs/` | Findings, roadmap, progress notes |
| `input/`, `keys/`, `build/` | Git-ignored: your game files, your signing key, build output |

## Docs

- [`docs/roadmap.md`](docs/roadmap.md): milestones and status
- [`docs/apk-findings.md`](docs/apk-findings.md): how the APK is put together
- [`docs/spike-modloader.md`](docs/spike-modloader.md): the loader design and fast dev loops
- [`docs/il2cpp-layer.md`](docs/il2cpp-layer.md): the hooking and lookup layer
- [`docs/xr-rendering.md`](docs/xr-rendering.md): the XR rendering path
- [`docs/progress/`](docs/progress/): dated notes per sub-milestone

## Ground rules

- **No game files in git.** Nothing from `input/`, and nothing extracted or decompiled from it, is committed or shared.
- **No DRM, licence or integrity bypass.** You need a legitimate copy.
- **Offline, single-player only.** Modded clients can get Ninja Kiwi accounts flagged, so don't use your main account.
- **A mod failure never stops the game from starting.** Hooks log and continue.

## Disclaimer

This is an unofficial fan project. It is not affiliated with or endorsed by Ninja Kiwi or Meta. Bloons TD 6 belongs to Ninja Kiwi.
