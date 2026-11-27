# XR rendering: routes, engine facts, camera map (v57.4)

Static findings from M2.2, from the IL2CPP name index and `strings`/`nm` on the user's libs, kept local. Only names are quoted here. Confidence is marked **H**/**M**/**L** for high, medium and low.

## Route decision (M2.2): route A chosen, 2026-11-27
- **A: drive Unity's XR display subsystem.** We supply a native Unity XR SDK display provider backed by our OpenXR session, and URP renders its own per-eye passes into our swapchains. This is the target, pending the A spike.
- **B: our own OpenXR session in libzomg.** We render the game camera per eye and copy it into the swapchain. This is the fallback. Its instance and session code is shared with A.
- **Hybrid B+** (if A fails): our session, with URP's XR passes driven through `XRSystem.SetLayoutOverride` / `XRLayout.AddCamera` and our own `XRView` matrices. It needs no manifest and no XR SDK headers.
- **User decisions, 2026-11-24:**
  - Route A may **add** `assets/bin/Data/UnitySubsystems/ZomgXR/UnitySubsystemsManifest.json` to `base.apk`. That's a new file of our own; no game asset is modified.
  - The Unity XR SDK headers (Unity Companion License) are **downloaded at build time into `build/cache/` and never committed**.
  - Any `boot.config` change still needs a separate approval.
- **Header source (2026-11-26):** `tools/unity_xr_headers.py` fetches 8 headers plus Unity's LICENSE from `googlevr/cardboard@8bd424da7f1e` `third_party/unity_plugin_api/`, pinned by SHA-256, into `build/cache/unity-xr-sdk-8bd424da7f1e/`.
  - These are Unity 2020.3–2021.2 layouts under fixed GUIDs. Our own structs are zero-padded (`Zeroed<T>`); structs Unity allocates must still match 6000.3.
  - **Licence caveat:** Unity Companion License v1.3, clause 1, permits use "in connection with" content under a valid Unity Engine License. A mod of someone else's Unity game doesn't obviously fit that wording. We redistribute nothing.
  - **Checked against the Unity 6000.3.23f1 Editor (2026-11-26):** the Editor's `PluginAPI/` ships **no** XR SDK headers (`IUnityXRDisplay.h`, `UnitySubsystemTypes.h` and the rest are absent), so a local Editor install can't replace Cardboard as the source. `IUnityInterface.h` is identical. `IUnityGraphics.h` differs only in renderer enum values (GLES2 removed; Switch2 added), with no struct changes.
  - The user chose to proceed with these headers (option 1). Revisit before any public release (M7).
- **Don't use** Unity's `libUnityOpenXR.so`, which is under the Unity Package Distribution License.
- **Prior art** (both GPL-3.0; read them, don't copy code): uuvr (route A on PC) and UnityVRMod (route B, D3D11).
- **Prior art, research of 2026-11-26** (sources are in the research report; read only, don't copy code):
  - **Project06-VR** (no licence, so read-only) is **route A on Quest 3**, injected into a flat Android Unity 2022.3 IL2CPP APK (H).
    - Packaging: the same manifest path (`assets/bin/Data/UnitySubsystems/<Name>/`), the Khronos loader, and the same VR categories.
    - Provider: GLES only, two passes, `xrWaitFrame` in `PopulateNextFrameDesc`, 72 Hz.
    - Start-up lessons:
      - run the `SubsystemManager` `.cctor` before reading `s_IntegratedDescriptors`;
      - set `m_SubsystemDescriptor` on the managed wrapper;
      - start on the main thread from a game callback;
      - `EGL_CONFIG_ID` can be 0 under `EGL_KHR_no_config_context`;
      - the `IsRunning` icall lies, so judge success by the provider's own state;
      - global `dlopen` interceptors and pre-managed IL2CPP lookups caused silent start-up failures.
    - That game used `gfx-disable-mt-rendering=1`; ours uses `gfx-threading-mode=4`.
  - **uuvr and LCVR** (GPL-3.0, PC) take route A through Unity's own OpenXR plugin, with an added manifest. uuvr has an open "Unity 6 doesn't work" issue.
  - **UnityVRMod** (GPL-3.0) is route B: per-eye `Camera.Render` plus a copy. Multi-camera games break.
  - **UEVR** is B+ in Unreal terms: it hijacks the engine's fake-stereo path.
  - **No injected-mod precedent uses Vulkan.** Every Quest injection forces GLES.
  - **Common pitfalls:**
    - Screen Space Overlay canvases go missing or show in one eye only. Hook the render-mode setter, and see BTD6's VisionOS `MoveCanvasIntoWorldSpace`.
    - The game keeps resetting the camera FOV.
    - The game overwrites XR settings.
  - **AppSW** (`XR_FB_space_warp`) is the only sanctioned half-rate path. It needs motion vectors and has artifacts on alpha, which BTD6 uses heavily. Prefer 72 Hz with a lower render scale.
- **Persistent GLES (M2.3, solved).** `-e unity -force-gles` is an intent extra, and a launch from the Quest library sends none.
  - `force-gles=1` in `boot.config` is **ignored** (A3a stayed on Vulkan).
  - Working fix: at libzomg early init (route A, `debug.zomg.forcegles=0` disables), JNI `UnityPlayer.currentActivity` → `getIntent()` → `putExtra("unity", old + " -force-gles")`. libunity reads the extra itself over JNI after its own `JNI_OnLoad`, which runs after ours. A3d: `forcegles: via currentActivity: old extra '' -> new extra '-force-gles'` → `renderer 11 (GLES3)`. `currentActivity` was non-null; the `initJni` RegisterNatives fallback (`xr_forcegles.cpp`) has not been exercised.
  - libunity exports no `Java_*` symbols; natives are registered via RegisterNatives (`initJni(Landroid/content/Context;ILjava/lang/String;)V`). Unity's `CommandLine:` log line does not appear in logcat.
  - Interim only: the target is a Vulkan display provider (roadmap 3.5, user 2026-11-27).
- **Vulkan:** the `xrsdk-pre-init-library` boot.config key still works. After CVE-2025-59489 the command-line or intent form probably doesn't, on 6000.3 (M).
- **Stereo will be multi-pass in either route.** The multiview/instancing shader variants were probably stripped from a non-XR build (L, to verify). That doubles draw calls, which matters for M3.4.

## Engine facts
- **Graphics API on Quest (H, measured in run B0):**
  - Unity uses **Vulkan** by default, and `eglSwapBuffers` is never called by Unity.
  - With `am start … -e unity -force-gles`, it uses GLES3 (`graphicsDeviceType = 11`). `UnityGfxDeviceW` then swaps at about 42–45/s, with the original swap at about 0.23 ms.
  - Prototype B's GLES path therefore needs forced GLES, unless Vulkan is added through `XR_KHR_vulkan_enable2`. Which to do is an open design choice.
- **libunity has the XR SDK plumbing (H):**
  - the subsystem manifest loader (`UnitySubsystems`, `UnitySubsystemsManifest.json`, `libraryName`, and `[Subsystems] Discovering subsystems at path …` log lines);
  - the `UnityPluginLoad` path;
  - XR pre-init (`xrsdk-pre-init-library`);
  - the `IUnityXRDisplayInterface` GUID. The ABI is append-only under a fixed GUID.
- **Unity's own Android layout puts manifests at `assets/bin/Data/UnitySubsystems/<Plugin>/UnitySubsystemsManifest.json` (H).** It was **verified on 6000.3** in run A2d (2026-11-26): Unity registered our `zomg-display` descriptor from the added manifest (`xr-a: step 1: OK`). Project06-VR also uses this path, on 2022.3.
- **Managed wrappers stripped, icalls kept (H).**
  - Stripped wrappers: `IntegratedSubsystemDescriptor.Create`, `IntegratedSubsystem.Start/Stop`, `GL.IssuePluginEvent` and `Texture.GetNativeTexturePtr`.
  - Their icalls survive, e.g. `SubsystemDescriptorBindings::Create`, `IntegratedSubsystem::Start_Injected` and `GL::GLIssuePluginEvent`. Call them through `il2cpp_resolve_icall`.
  - These survive as managed code: `SubsystemManager.GetIntegratedSubsystemByPtr`, `SubsystemDescriptorStore.s_IntegratedDescriptors`, `Camera.Render`, the `Camera` matrix and target setters, the `CommandBuffer.IssuePluginEvent` family, `QualitySettings.set_vSyncCount` and `Application.set_targetFrameRate`.
- **URP 17's XR code is compiled in (H):**
  - `XRSystem`, with `NewLayout`, `CreateDefaultLayout(Camera, XRLayout)`, `SetLayoutOverride`, `RefreshDeviceInfo`, `XRSystemInit`, `Initialize`, `get_displayActive`, `BuildPass`, `CanUseSinglePass`, `SetRenderScale` and `SetMirrorViewMode`;
  - `XRLayout.AddCamera/AddPass`;
  - `XRPassUniversal.Create`;
  - `UniversalRenderPipeline.UpdateCameraStereoMatrices(Camera, XRPass)`;
  - `UniversalRenderPipelineRuntimeXRResources`.
  - Not yet known: whether `XRSystem.Initialize` ran. The B spike probes this.
- **Threading:** `boot.config` has `gfx-threading-mode=4` and no `xr-*` keys. A separate render thread owns the EGL context (M), so all GL and swapchain work goes on that thread, and managed code must never be called from it.
- **Frame pacing:** `libswappywrapper.so` (Android frame pacing) is present.

## Game camera and render map
- **Scene camera (M):**
  - `Assets.Scripts.Unity.Game` is the singleton (`instance`). It has a `sceneCamera` field, and `SetUpCameras()` is the best candidate for where that camera is set up.
  - `InGame.sceneCamera` is the in-match reference.
  - `GestureSystem.RaycastingDetector.cam` handles input raycasts, which matters for M4.
  - The match camera seems to have no pan/zoom class of its own; it may be fixed per map.
- **Menu world map (M):**
  - `WorldMenu.LateUpdate` drives `WorldCameraController.LateUpdate`, a plain class.
  - `WorldCameraController` reads its bounds from `WorldConfig` (fixed `yPos`/`xRotation`, so a tilted, ortho-like camera) and has `GetOrthographicBounds()`.
  - Camera tweens are done by `CameraMove`.
- **Custom URP feature (H, names):**
  - `OnTilePostProcessFeature`/`OnTilePostProcessPass` is already XR-aware (`IsRuntimePlatformUntetheredXR`, `XRPass`, `useXRVisibilityMesh`).
  - `RenderFeatureManager` toggles renderer features by name.
- **Alpha clear for M3.1 (M):**
  - `Assets.Scripts.Unity.Display.ScreenClear` subscribes to `RenderPipelineManager.beginContextRendering` and owns `clearColour`. `Main::InitializeScreenClear()` creates it.
- **Existing Vision Pro stereo (M):**
  - `Stereoscope` (left/right eye RTTs on a quad, `PupillaryDistance`) and `RegisterCameraWithStereoscope`. This is flat-quad stereo, not HMD rendering, so don't enable it.
  - `Assets.Scripts.Unity.VisionOS.*` has `MoveCanvasIntoWorldSpace(Canvas)`, which matters for M5.
  - `RatioCanvasScaler.visionOSRenderMode`.
- **Frame-rate controls (M/L):**
  - `Main.TargetFrameRate`;
  - the 60 fps cap setting (`ScreenSizeDropDown.capFPSPref`);
  - `AdaptivePerformance` types are present.
- **Not known statically:**
  - the camera stack (Base/Overlay);
  - canvas render modes;
  - whether the match camera is orthographic;
  - whether `ScreenClear` is the only clear.
  - A runtime probe that enumerates `Camera.allCameras` and the active canvases would answer these.

## libunity plugin-load path (v57.4, stripped; il2cpp-scout, 2026-11-26)
File VAs in `libunity.so`, found by string xrefs (M/H). These are version-specific; re-derive them on any game update.
- **`Create`:** the icall `SubsystemDescriptorBindings::Create` (`+0x736ff0`) is a thunk to `CreateSubsystem` (`+0xbdead4`). In order it:
  1. returns an existing instance if one is already present;
  2. takes the managed-provider path if `desc+0x98` is non-empty;
  3. on the native path, takes the plugin object at `desc+0x38`, with its name at `+0x50` and a loaded flag at `+0xd0`, and calls `LoadPlugin` (`+0x90ee54`);
  4. then calls `desc->vtable[0x18]` (CreateImpl: lifecycle-provider lookup) and `inst->vtable[0x10]` (Initialize).
  - No XR-enabled or `boot.config` check sits in this path.
- **`LoadPlugin` → `FindPlugin` (`+0x90e848`):**
  - caches results;
  - strips the extension;
  - resolves the path through JNI `findLibrary` (`+0xabf0d4`), also retrying without `lib`;
  - calls `dlopen(path, RTLD_NOW)` (`+0xb5d768`);
  - dlsyms 8 plugin exports;
  - calls `RegisterPlugin` (`+0x90e358`).
- **`RegisterPlugin`** calls `UnityPluginLoad`, but returns early with no call if the dlopen handle is already in the plugin list (`+0x1bc0100`).
- **Discovery** only registers descriptors. The plugin is loaded lazily, at `Create`. The exception is `boot.config` `xrsdk-pre-init-library`, which loads it at startup (not traced).
- **Open (A1e):** `Create` returned 0 with no Unity log line at all, although every failure path should log. Diagnostic hooks are gated on `debug.zomg.xr.a.trace=1`.
- **Corrections from xr-engineer's disassembly (M/H):**
  - **Strings:** these are Unity `core::string`, not libc++. Each is 32 B with a tag in byte 31: below 0x40 the string is inline, with length 31−tag; otherwise there is a pointer at +0 and a length at +0x10.
  - **Descriptor fields:** the id is at `desc+0x08`; `desc+0x70` is the provider library on the managed path only; `desc+0x98`/`+0xa8` hold the managed path and its length.
  - **Native path, in order:**
    1. log `Loading plugin…`;
    2. extension check (`a`, `lib` or `cpp` means static: skip `LoadPlugin`);
    3. `loaded` flag at `+0xd0`;
    4. `LoadPlugin(name, plugin+0xd8, 1, 0)`;
    5. CreateImpl;
    6. Initialize.
  - **Instances:** an existing instance returns non-null, so it can't explain a result of 0.
  - **`dlopen`:** `LoadPlugin` calls the dlopen wrapper `(path, log_error, failed_out)` itself. If the resolved path equals the name, it returns without calling `dlopen`.
  - **`RegisterPlugin`:**
    - it also skips `UnityPluginLoad` when table[3] is null;
    - it skips it off the main thread too, logging `Plugin loading is only allowed on main thread`;
    - the plugin list is guarded by a mutex at `+0x1bc0200`.
  - **Logging:** `[Subsystems]` messages use log type 5, which is probably filtered in this release player. So A1e's silence is not evidence that no failure path ran.
- **Prototypes (verified in disassembly by xr-engineer):**
  - `FindPlugin(const char*)` returns a `core::string*` and is never null in v57.4.
  - `LoadPlugin(name, void **handle_out, bool log_error, bool *failed_out) -> const char*`. `CreateSubsystem` calls it as `(name, plugin+0xd8, 1, nullptr)`. It skips `dlopen` when FindPlugin's path is empty or equals the name.
  - The dlopen wrapper reads `dlerror` only when `log_error` is set.
  - `RegisterPlugin(handle, table)` returns void.
- **Signature policy for libunity hooks:** pin the build-id plus an FNV-1a-64 hash of N bytes at each offset. **Never put raw game bytes in source or logs.** Hashing scripts stay in the scratchpad.
- **Plugin path resolution (il2cpp-scout, static, H unless noted):**
  - **`ResolvePath` (`+0xabf0d4`):**
    - `"unity"` returns libunity's own path;
    - otherwise it calls `Lookup(name, &out, log=false)` (`+0xabf26c`);
    - on failure, if the name starts with `lib`, it calls `Lookup(name+3, &out, log=true)`;
    - otherwise it returns the name unchanged, which means **not found**.
  - **`Lookup`** calls `global.getClass().getClassLoader().findLibrary(name)`. The global jobject is at `+0x1bd3480` (M: the UnityPlayer object).
  - **`FindPlugin` caches misses for the life of the process** (map at `+0x1bc0280`). It strips `.dll`/`.so`/`.lib`/`.dylib`/`.bundle` and retries.
  - **An absolute-path `libraryName` can never work.** `libzomg` and `libzomg.so` both end up as the same `zomg` lookup.
  - **A1f:** `findLibrary("zomg")` failed, cause unknown. xr-engineer is adding a probe, plus a pinned fallback hook on `Lookup` (`debug.zomg.xr.a.resolve`, default on in mode `a`).

## Route A step 4 notes (A1g, 2026-11-26)
- **Colour space and swapchain format:**
  - BTD6 v57.4 uses **gamma colour space** (H). Unity refused our sRGB XR texture descriptions with 6 `sRGB formats are not supported in gamma mode` warnings at the first frame, one per image. That is the prime suspect for the magenta eyes.
  - Route A now picks RGBA8 (`0x8058`) for gamma projects; override with `debug.zomg.xr.a.format=auto|unorm|srgb|srgb-noflag`.
  - OpenXR treats non-sRGB formats as linear, so expect a washed-out image until sRGB-without-encode is solved.
- **Runtime swapchain formats (Quest 3, 210.137):** `0x8fbe` first, then `0x8c43` and `0x8058`. The only blend mode without passthrough is OPAQUE.
- **Frame pacing:** with skipPresent, Unity frames follow `xrWaitFrame` (mean about 10.3 ms against an 11.11 ms predicted period), and Unity's own `eglSwapBuffers` stops.
- **URP 17 XR gate (Graphics master; M for 17.3):** URP renders XR only for a **Base** camera that meets all of these:
  - type Game or VR;
  - `targetTexture == null`;
  - `allowXRRendering`;
  - `XRSystem.displayActive` (`s_Display.running`).
  - Otherwise it uses `emptyPass`.
- **Probes:** `XRLayout.AddCamera/AddPass` survive as managed code, and route A hooks them (`debug.zomg.xr.a.diag`, default 1). `UnityEngine.XR.XRSettings` is stripped entirely. Avoid `CameraExtensions.GetUniversalAdditionalCameraData` in probes: it adds the component when it's missing.
- **The game camera renders into an RT (A1i/A1j, H).** The only camera, `'Camera'`, has `targetTexture` set to a 4128x2208 RT, so URP's XR gate sends every pass to `emptyPass`.
  - Leading suspect (M, name-based): `Assets.Scripts.Unity.UI_New.CommonBackgroundScreen`, with `SetCamera`/`_SetCamera`, `ScreenResized(int,int,bool)`, `CreateRenderTarget`, `mainRTT`, `mainRawImg` (RawImage) and `TakeSnapshotWithBlurCB`. Its RT is probably `Screen`-sized, and the RawImage probably puts it on screen.
  - Single managed funnel: `Camera::set_targetTexture_Injected(IntPtr, IntPtr)`.
  - Not the main camera: `Stereoscope` (Vision Pro) and the `RendererToUI` previews.

## M2.3 notes (A3c–A3e, 2026-11-27)
- **World scale** `debug.zomg.xr.a.worldscale` defaults to `auto`: camera distance to the world origin / 1 m, or the middle of the clip range when the origin is off-axis. On the v57.4 menu the origin is 54.3° off the view axis, so it picks 700 units/m (near 100 → 0.143 m, far 1300 → 1.857 m). With that, content is world-locked when the user leans or walks (A3e, user). At scale 1 it looked head-locked: about 0.1 game units of head motion against a camera 890 units away.
- **Clip cutoff:** leaning moves parts of the scene past the near and far planes (user, A3e). This is for M3.2: set the near and far planes from the diorama bounds.
- **FBO cache:** one FBO per texture we touch, deleted at graphics-thread Stop and at texture teardown. Survives sleep/wake (A3c `FBO cache: deleted 6 FBO(s) (made 6, freed 6 in total)`).
- **Half rate after wake is the runtime's doing:** in A3c, for 15 s after Start #2 we had `late 0` with `wait` about 21.7 ms of a 27.8 ms interval, while VrApi showed `FPS=36/72 VSnc=2`. Then `72/72 VSnc=1`. vrshell (pid 3368) runs its own session at 36/72 in the same window. `XR_EXT_performance_settings` sustained_high (`debug.zomg.xr.a.perf`, default) returns XR_SUCCESS but doesn't change this. Steady state is 72/72.
- **Test props:** a session run needs `debug.zomg.autoround=menu` along with `debug.zomg.xr=a`, or the mod waits at the title. Leftover `debug.zomg.hotload=1` loads a stale libzomg from /sdcard (A3a/A3b were invalid because of this). Check for `HOT-LOADED` in every run.
