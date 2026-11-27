# XR rendering: routes, engine facts, camera map (v57.4)

Static findings from M2.2, from the IL2CPP name index and `strings`/`nm` on the user's libs, kept local. Only names are quoted here. Confidence is marked **H**/**M**/**L** for high, medium and low.

## Route decision (M2.2, in progress)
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
  - The user chose to proceed with these headers (option 1). Revisit before any public release (M7).
- **Don't use** Unity's `libUnityOpenXR.so`, which is under the Unity Package Distribution License.
- **Prior art** (both GPL-3.0; read them, don't copy code): uuvr (route A on PC) and UnityVRMod (route B, D3D11).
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
- **Unity's own Android layout puts manifests at `assets/bin/Data/UnitySubsystems/<Plugin>/UnitySubsystemsManifest.json` (M).** The only evidence is Unity's issue tracker.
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
