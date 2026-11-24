# BTD6 Android build: static analysis (v57.4)

Source: the user's own Play install, pulled from BlueStacks Air (arm64-v8a, Android 13) on 2026-11-23.
Local copy (git-ignored): `input/btd6-57.4/`
- `apk/base.apk`, `apk/split_config.arm64_v8a.apk`: the only two splits Play delivered.
- `data/UnityCache/`: about 850 MB of downloaded Addressables bundles (121 entries).
- `data/il2cpp/`: `global-metadata.dat` as extracted at runtime.
- Not pulled on purpose: `files/kvs`, `files/link` (probably account and session data).

## Build
| | |
|---|---|
| Package / version | `com.ninjakiwi.bloonstd6` 57.4 (versionCode 12224) |
| SDK | minSdk 32, targetSdk 36 (the Quest 3 runs a 32+ base, so fine) |
| Unity | **6000.3.23f1** (09d2ecc7fb28) |
| Scripting | IL2CPP, arm64; `libil2cpp.so` is 149 MB |
| Metadata | `global-metadata.dat` uses the standard magic `AF1BB1FA`, version 39, and is **not encrypted** |
| Render pipeline | **URP** (Universal.Runtime, with Core and GPUDriven) |
| Graphics | GLES 3.0 required, Vulkan optional (BlueStacks wrote a Vulkan PSO cache) |
| Engine code stripping | `unity.strip-engine-code = false` |
| Signing | v2 and v3, cert `O=Ninja Kiwi, L=Auckland`, SHA-256 `3405d708…78349fda` |

## XR-relevant
- `libunity.so` contains the native XR display subsystem.
- The managed `UnityEngine.XRModule.dll` (XRDisplaySubsystem, InputDevices) is compiled into the build.
- URP's `XRSystem`, `XRPass` and `XRLayout` types are present, so URP's stereo rendering path exists in the game's code.
- Missing: `Unity.XR.Management` and the OpenXR package's C# side. We would have to supply loader and provider registration ourselves, for example a native Unity XR SDK provider plus mod code that creates the subsystems.
- So the realistic target is **driving Unity's own XR stack**, not a hand-rolled per-eye blit, though that blit remains the fallback.

## Store / licensing (risk for the Quest)
- Permissions include `com.android.vending.CHECK_LICENSE` and `BILLING`. The Dex code includes Google Play licensing (LVL), Play Integrity, Play Games v2 and Play asset packs.
- Managed names include `CanCheckLicense`, `GP_CanCheckLicense`, `OnLicenseChecked` and `CreateLicensingErrorAnalytic`. This hints that the license result goes to analytics, which would make it a soft check, but **unverified**.
- A Huawei AppGallery permission is also present, so the build is multi-store.
- `com.android.vending.splits.required = true`: install both splits together.
- Decides go/no-go: whether it launches on a Quest (no Google Play Services) when installed with `adb install-multiple`. **We will not bypass a license check if it turns out to block startup.**

## Quest 3 launch test (2026-11-23): PASSED
- Installed with `adb install-multiple base.apk split_config.arm64_v8a.apk` on a Quest 3 (Android 14, API 34). The Quest has no Play Store or Play Services.
- All Play calls fail without stopping the game: Play Services missing, Play Games auto sign-in skipped, Integrity says "Phonesky is not installed". The game keeps running, downloads its content and **plays (tutorial confirmed)** as a flat panel. The GPU driver loaded is Adreno OpenGL ES.
- Asset cache on the Quest: `/sdcard/Android/data/com.ninjakiwi.bloonstd6/files/UnityCache/Shared/<hash>/<hash>/{__data,__info}`. It's the same layout and the same bytes as the BlueStacks copy, so the bundles can be pushed with `adb push` instead of downloaded.
- Not yet checked: starting fully offline with a pushed cache.
