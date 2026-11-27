# zomg-xr

Goal: play Bloons TD 6 in mixed reality on a Meta Quest 3, standalone, using the player's **own** copy of the Android game. A user-side patcher injects our native mod into their APK. We never ship Ninja Kiwi files.

Plain `claude` in this repo starts as the **maintainer** agent (`.claude/settings.json`), which delegates to the subagents in `.claude/agents/`. Use `claude --agent <name>` for anything else.

## Guardrails (all agents, no exceptions)
- **No game files in git or anywhere shared.** Never commit, paste or upload anything from `input/` (APKs, asset bundles, metadata), or anything extracted or decompiled from them. Method and class *names* in docs are fine; dumped code or assets are not.
- **Never read or print `keys/`.** It holds the user's local signing key and its password. The patcher reads them; agents don't.
- **No DRM, license or integrity bypass.** If something only works by defeating Play licensing, Integrity or a signature check, stop and tell the user.
- **Offline, single-player only.** Don't touch online, competitive or account features. Modded clients can get Ninja Kiwi accounts flagged.
- **Python:** use `python3` (3.13, uv-managed at `~/.local/bin/python3`). Install packages with `uv pip` into a 3.13 venv. Never use `/usr/bin/python3`, `pip` or `pip3`.

## Layout
| Path | What |
|---|---|
| `native/proxy/` | Proxy `libmain.so`: loads `libzomg.so`, then forwards `JNI_OnLoad` to the game's `libmain_orig.so` |
| `native/zomg/` | The mod: hooks `il2cpp_init`, binds the IL2CPP API with `dlsym`, hooks game methods |
| `third_party/shadowhook/` | Vendored ShadowHook (MIT). Don't edit; work around it in `native/CMakeLists.txt` |
| `tools/` | `build_native.sh`, `patch_apk.py`, `push_assets.sh` |
| `docs/` | Source of truth: findings, `roadmap.md`, `progress/` notes |
| `input/` (ignored) | The user's game files, e.g. `input/btd6-57.4/{apk,data}` |
| `keys/`, `build/` (ignored) | Signing key and build output |

## Build → patch → install loop
```bash
tools/build_native.sh
python3 tools/patch_apk.py input/btd6-57.4/apk
adb install-multiple -r --no-incremental build/patched/base.apk build/patched/split_config.arm64_v8a.apk
tools/push_assets.sh input/btd6-57.4/data     # only after a fresh install
```
- **Always pass `--no-incremental`.** adb's default incremental install streams the APK on demand. After adb drops on 2026-11-26, the app was found freshly installed, with its data and asset cache gone (likely cause). After any install, check `dumpsys package com.ninjakiwi.bloonstd6 | grep firstInstallTime`. If it changed, the data was wiped: run `push_assets.sh` and tell the user.
- **Device test runs:** `tools/quest_run.sh --name <run> [--headset off|worn] [--prop K=V ...] [--extras "..."] [--secs N] [--grep re]` does a whole run in one call: keep-awake, props, one logcat capture, cleanup, and a VALID/INVALID summary. Exit codes: 0 valid, 1 error, 2 invalid, 3 data wiped. Keep `--secs` at 480 or less, and give the calling tool a 600000 ms timeout.
- XR runs (route A): props `debug.zomg.xr=a`, `debug.zomg.xr.a.notarget=1`, `debug.zomg.autoround=menu` (without it the mod waits at the title); no `-force-gles` extra needed since M2.3 (the mod patches the launch Intent). Make sure `debug.zomg.hotload` is 0 unless hot-loading on purpose, and check the log for `HOT-LOADED`.
- `--immersive` (opt-in, M2.1) adds the VR manifest edits and the pinned OpenXR loader: `python3 tools/patch_apk.py --immersive input/btd6-57.4/apk`. Manifest changes need the full `install-multiple`, not `--split-only`.
- For libzomg-only changes after one install, use `tools/build_native.sh && tools/hotload.sh` (needs `ANDROID_SERIAL`). Revert with `adb shell setprop debug.zomg.hotload 0`. See `docs/spike-modloader.md`, Fast loops.
- The Quest is the only test device. Find its serial with `adb devices -l` (`model:Quest_3`) and set `ANDROID_SERIAL`. BlueStacks is also attached, so never run `adb` without a serial.
- Mod logs use the tags `zomg`, `zomg-proxy` and `shadowhook_tag`.
- The package is `com.ninjakiwi.bloonstd6`, and the activity is `com.unity3d.player.UnityPlayerActivity`.

## Target
BTD6 **v57.4** (versionCode 12224), Unity 6000.3.23f1, IL2CPP arm64, URP, GLES3/Vulkan. We stay on v57.4 until the project is stable and feature-complete, then start tracking the latest version. Details are in `docs/apk-findings.md` and `docs/spike-modloader.md`.

## Conventions
- **Branches:** each milestone gets `mN-<slug>`, and each sub-milestone `mN.K-<slug>` branched from it. Sub-milestone branches merge into their milestone branch. Milestone → `main` needs the user's approval as a GitHub PR.
- **Commits:** end messages with `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`. Pull request descriptions end with `🤖 Generated with [Claude Code](https://claude.com/claude-code)`.
- **Hooks:** a mod failure must never stop the game from starting. Log and continue.
