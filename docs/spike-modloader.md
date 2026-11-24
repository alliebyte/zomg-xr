# Spike: running our code inside BTD6 on the Quest (2026-11-23): PASSED

Goal: prove a mod can run inside the user's own BTD6 Android build on a Quest 3, with no Ninja Kiwi files shipped.

## How it works
1. `tools/build_native.sh` builds four arm64 libraries with NDK r30:
   - `libmain.so`: our proxy ([native/proxy/libmain_proxy.c](../native/proxy/libmain_proxy.c))
   - `libzomg.so`: the mod ([native/zomg/zomg.cpp](../native/zomg/zomg.cpp))
   - `libshadowhook.so` and `libshadowhook_nothing.so`: [ShadowHook](https://github.com/bytedance/android-inline-hook) (MIT, vendored at `third_party/shadowhook`)
2. `tools/patch_apk.py <apk dir>` patches the user's APK set:
   - Only `split_config.arm64_v8a.apk` changes: the original `libmain.so` becomes `libmain_orig.so`, and our libraries are added.
   - Both splits are re-signed with a per-user key in `keys/`, which is git-ignored.
3. Unity's Java side loads `libmain.so`, which is now our proxy. The proxy:
   - `dlopen`s `libzomg.so`, then forwards `JNI_OnLoad` to `libmain_orig.so`.
   - If the mod fails to load, the game still starts.
4. `libzomg.so` then:
   - Initialises ShadowHook and queues a hook on `il2cpp_init` (libil2cpp isn't loaded yet).
   - After `il2cpp_init` returns, binds the IL2CPP API with `dlsym` and finds classes by name.
   - Hooks each method's `methodPointer` (the first field of `MethodInfo`) with a generic forwarder that passes through x0–x7.
5. `tools/push_assets.sh input/btd6-57.4/data` restores the 852 MB asset cache after a reinstall.

## Install loop
```bash
tools/build_native.sh && python3 tools/patch_apk.py input/btd6-57.4/apk
adb install-multiple -r build/patched/base.apk build/patched/split_config.arm64_v8a.apk
```
`-r` keeps game data once the patched build has been installed one time. Switching from the store-signed build needs one uninstall first.

### Fast loops (M1.4)
Measured on the Quest 3 on 2026-11-24. Times are wall clock and exclude the game's own startup.

| Loop | Command | Time |
|---|---|---|
| Full update install | `install-multiple -r base.apk split.apk` (adb uses an incremental install) | ~3.2 s, plus ~5 s to patch |
| Split only | `python3 tools/patch_apk.py --split-only input/btd6-57.4/apk` then `adb install-multiple -r -p com.ninjakiwi.bloonstd6 build/patched/split_config.arm64_v8a.apk` | ~4.7 s patch, plus ~4.9 s install |
| **Hot-load** (preferred) | `tools/build_native.sh && ANDROID_SERIAL=<quest> tools/hotload.sh` | ~0.5 s, no patch or install |

- **Hot-load only replaces `libzomg.so`.** Changes to the proxy, ShadowHook or the manifest still need a split or full install.
- **Manifest changes need a full install.** The manifest lives in `base.apk`, so `--split-only` and hot-load can't change it. `--split-only --immersive` only adds the OpenXR loader to the split.
- **Gates.** Hot-load needs both:
  - the compile-time CMake option `ZOMG_DEV_HOTLOAD`. `build_native.sh` reads it from an env var and defaults it to ON.
  - the runtime property `debug.zomg.hotload=1`. `hotload.sh` sets it. It survives reinstalls and is cleared on reboot.
- **What it does.**
  - Reads `/sdcard/Android/data/<pkg>/files/zomg/libzomg.so`.
  - Copies it to `/data/data/<pkg>/files/zomg/libzomg.so`, because external storage is mounted noexec.
  - Preloads `libshadowhook.so` from the APK, then `dlopen`s the copy.
  - SELinux grants `execute` on that `app_data_file`, and the linker namespace accepts the path.
- **Fallback.** Any failure (missing file, non-ELF file, copy error, dlopen error) logs a `zomg-proxy` WARN ending in `using bundled libzomg.so`. The game then starts with the APK's copy. Both copies are never loaded together.
- **Stale override.** While the property is set and the file exists, the pushed lib overrides a freshly installed APK. The success line is therefore a WARN: `hotload: loaded … HOT-LOADED lib overrides the APK's`. To revert, run `adb -s $ANDROID_SERIAL shell setprop debug.zomg.hotload 0`.
- **`hotload.sh` checks.**
  - It refuses to run without `ANDROID_SERIAL`.
  - It aborts if `ro.product.model` isn't a Quest.
  - On the device, its only write is to the one pushed file.
- **`--split-only` needs the existing key.** It needs the `keys/` keystore that signed the installed base, and refuses to create a new one.
- **The `-p` install can report failure and still succeed.** It can print `Failure [INSTALL_FAILED_MEDIA_UNAVAILABLE … IncFS … errno 17]` followed by `Success`, with the split still applied. A second run printed `INSTALL_FAILED_INSUFFICIENT_STORAGE … inherit existing install: Permission denied` and then `Success`, also applied. Verify by comparing the md5 of the `pm path` file with the local split, not by reading the output.
- **No `run-as`.** The build is not debuggable, so the private copy can only be inspected through the proxy's logs.
- **Player builds (M7)** must build with `ZOMG_DEV_HOTLOAD=OFF`. Check with `strings libmain.so | grep -ci "hotload\|sdcard"`, which must print `0`. The M7 patcher should enforce this.
- **Live in-process reload isn't planned.** Unhooking ShadowHook trampolines and static state is hard, and reloading per launch is cheap.

## Result
- The proxy, the mod and ShadowHook all load. `il2cpp_init` is hooked, and `Assembly-CSharp.dll` classes resolve by name.
- In a real round, `Simulation::StartRound()` fired, then `Simulation::RoundStart(int)`. Per-frame getters (`AreRoundsActive`, `GetCurrentRound`, `GetEndRound`, `CanSendNextRound`) fire continuously. No crashes.

## Gotchas found
- Bionic binds symbols at load time, so the IL2CPP API has to be bound with `dlsym` after `il2cpp_init`. Weak externs stay null.
- `shadowhook_init` fails with "Init linker mod failed" unless `libshadowhook_nothing.so` is bundled; it uses that helper to verify its linker hooks.
- NDK r30 vs upstream ShadowHook's build: needs `-Wno-error` and `-Wl,--undefined-version` (set in `native/CMakeLists.txt`).
- `adb push` can't create nested folders under `Android/data/<pkg>`. Push a tar to `/data/local/tmp` and unpack it on the device instead.

## Known limits (fine for a spike)
- ~~The generic forwarder and its 16 slots~~: replaced by typed hooks in M1.2 (`native/zomg/hook.h`, see `docs/il2cpp-layer.md`).
- ~~ShadowHook debug logging is on~~: opt-in via `debug.zomg.shdebug=1` since M1.3 (see `docs/il2cpp-layer.md`, Logging).
