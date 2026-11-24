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
- Route choice (Unity XR display subsystem vs our own per-eye rendering) is tracked in `docs/xr-rendering.md` (M2.2).

## Store / licensing (risk for the Quest)
- Permissions include `com.android.vending.CHECK_LICENSE` and `BILLING`. The Dex code includes Google Play licensing (LVL), Play Integrity, Play Games v2 and Play asset packs.
- Managed names include `CanCheckLicense`, `GP_CanCheckLicense`, `OnLicenseChecked` and `CreateLicensingErrorAnalytic`. This hints that the license result goes to analytics, which would make it a soft check, but **unverified**.
- A Huawei AppGallery permission is also present, so the build is multi-store.
- `com.android.vending.splits.required = true`: install both splits together.
- Decides go/no-go: whether it launches on a Quest (no Google Play Services) when installed with `adb install-multiple`. **We will not bypass a license check if it turns out to block startup.**

## Quest 3 launch test (2026-11-23): PASSED
- Installed with `adb install-multiple base.apk split_config.arm64_v8a.apk` on a Quest 3 (Android 14, API 34). The Quest has no Play Store or Play Services.
- All Play calls fail without stopping the game: Play Services missing, Play Games auto sign-in skipped, Integrity says "Phonesky is not installed". The game keeps running, downloads its content and **plays (tutorial confirmed)** as a flat panel. (Correction, M2.2: the Adreno GLES driver seen at launch belongs to Android's HWUI `RenderThread`. Unity itself renders with **Vulkan** by default on the Quest (`SystemInfo.graphicsDeviceType = 21`, `vulkan.adreno.so` loaded on `UnityMain`). Launching with `-e unity -force-gles` switches it to GLES3, and the game plays normally that way. See `docs/xr-rendering.md`.)
- Asset cache on the Quest: `/sdcard/Android/data/com.ninjakiwi.bloonstd6/files/UnityCache/Shared/<hash>/<hash>/{__data,__info}`. It's the same layout and the same bytes as the BlueStacks copy, so the bundles can be pushed with `adb push` instead of downloaded.
- Not yet checked: starting fully offline with a pushed cache.

## Immersive launch (M2.1, 2026-11-24)
- **The game has no XR stack of its own.** Neither APK ships an OpenXR loader, `libUnityOpenXR.so` or OVRPlugin, and there is no `UnitySubsystemsManifest.json`. Managed code has no `Unity.XR.Management`, no OpenXR assembly and no `XRSettings` class. It does have `XRDisplaySubsystem` (+ descriptor and nested pass types), `SubsystemManager`, `InputDevices`/`InputTracking`, and Input System layouts for Oculus devices. So XR must come from native code plus a loader we add.
- **Original launcher activity:** `UnityPlayerActivity`, `singleTask`, `userLandscape` (11), `resizeableActivity=false`, `configChanges=0x40003fff` (covers Meta's set). It has a MAIN/LAUNCHER filter plus a VIEW deep-link filter (`btd6://`, `join.btd6.com`). It stays the activity: `UnityPlayerGameActivity` isn't in the build, and Unity's GameActivity rule for Quest is only a warning.
- **Manifest format:** only `base.apk` carries the full manifest (binary AXML, UTF-16 pool, 227 strings, 51 resource-mapped, 30,688 bytes). The split manifest is minimal (`splitTypes=base__abi`). `resources.arsc` and the dex files are Stored and must stay so. The original is signed v2/v3 only.
- **What `patch_apk.py --immersive` changes** (`tools/axml.py` editor, edits in `tools/immersive_manifest.py`):
  - launcher filter: categories `com.oculus.intent.category.VR` and `org.khronos.openxr.intent.category.IMMERSIVE_HMD`;
  - activity: `screenOrientation` landscape (0), meta-data `com.oculus.vr.focusaware=true`;
  - application meta-data `com.oculus.supportedDevices=quest3|quest3s`;
  - `uses-feature android.hardware.vr.headtracking` (required, version 1);
  - Khronos loader needs (normally merged in by Gradle): permissions `org.khronos.openxr.permission.OPENXR` / `OPENXR_SYSTEM`, and `<queries>` for provider `org.khronos.openxr.runtime_broker;org.khronos.openxr.system_runtime_broker` plus intents `org.khronos.openxr.OpenXRRuntimeService` / `OpenXRApiLayerService`.
- **Later milestones will need:** passthrough `uses-feature com.oculus.feature.PASSTHROUGH` (required) for M3.1; `com.oculus.permission.USE_ANCHOR_API` and `USE_SCENE` (runtime permission) for M3.3; and for hands in M4, `com.oculus.permission.HAND_TRACKING`, `uses-feature oculus.software.handtracking` (required=false) and `com.oculus.handtracking.frequency=HIGH`. `com.oculus.ossplash` plus `assets/vr_splash.png` is optional.
- **OpenXR loader:** Khronos `org.khronos.openxr:openxr_loader_for_android` **1.1.53** (Meta's samples pin it; Meta supports the Khronos loader from 1.0.34 and has no loader of its own). It is **Apache-2.0**, downloaded from Maven Central at patch time, checked against a pinned SHA-256, cached in `build/cache/openxr-1.1.53/` (`libopenxr_loader.so`, `LICENSE`, `include/openxr/*.h`) and never committed. Don't vendor anything from Meta's OpenXR Mobile SDK (Oculus SDK License). In 2.3, `dlopen` it lazily and call `xrInitializeLoaderKHR` with the JavaVM and activity before `xrCreateInstance`.
- **Device result:** see `docs/progress/2026-11-24-m2.1-immersive-manifest.md`. Horizon logs `Placing immersive activity into new volumetric window` and `XrPerformanceManager ... -> ImmersiveAppVr`. The flat build instead logs `PanelAppLaunchInfo`. `dumpsys activity`'s `immersive=false` is not a reliable signal. With nothing submitting frames, the headset shows the loading dots while the game runs behind them.
- **Unity boot.config keys** written by Unity's Meta feature (`xr-require-backbuffer-textures`, `xr-mvpvv-enabled`, `xr-latelatching-enabled`, `xr-vulkan-extension-fragment-density-map-enabled`, …) may matter if 2.2 picks Unity's XR display subsystem.
