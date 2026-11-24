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

## Result
- The proxy, the mod and ShadowHook all load. `il2cpp_init` is hooked, and `Assembly-CSharp.dll` classes resolve by name.
- In a real round, `Simulation::StartRound()` fired, then `Simulation::RoundStart(int)`. Per-frame getters (`AreRoundsActive`, `GetCurrentRound`, `GetEndRound`, `CanSendNextRound`) fire continuously. No crashes.

## Gotchas found
- Bionic binds symbols at load time, so the IL2CPP API has to be bound with `dlsym` after `il2cpp_init`. Weak externs stay null.
- `shadowhook_init` fails with "Init linker mod failed" unless `libshadowhook_nothing.so` is bundled; it uses that helper to verify its linker hooks.
- NDK r30 vs upstream ShadowHook's build: needs `-Wno-error` and `-Wl,--undefined-version` (set in `native/CMakeLists.txt`).
- `adb push` can't create nested folders under `Android/data/<pkg>`. Push a tar to `/data/local/tmp` and unpack it on the device instead.

## Known limits (fine for a spike)
- The generic forwarder skips float, value-type and generic-instance arguments or returns, and methods with more than 6 parameters. Real hooks should use typed signatures.
- There are 16 hook slots. Those all went to `Simulation`, so `InGame`'s round methods are listed but not hooked.
- ShadowHook debug logging is on (`shadowhook_init(..., true)`).
