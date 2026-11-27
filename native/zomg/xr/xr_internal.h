// Shared between the xr_*.cpp files. Not part of the mod's public surface (see xr.h).
#pragma once
#define XR_USE_PLATFORM_ANDROID 1
#define XR_USE_GRAPHICS_API_OPENGL_ES 1
#define XR_NO_PROTOTYPES 1  // every OpenXR entry point comes from xrGetInstanceProcAddr (never DT_NEEDED)
#include <EGL/egl.h>
#include <jni.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <atomic>
#include <cstdint>
#include <ctime>
#include <optional>

namespace zomg::xr {

// Session: prototype B (debug.zomg.xr=1). RouteA: prototype A (debug.zomg.xr=a), Unity's XR display subsystem
// driven by our display provider (xr_route_a.cpp); the swap hook then only counts.
enum class Mode { Off, Probe, Session, RouteA };
Mode mode();            // fixed after early_init()
bool call_orig_swap();  // debug.zomg.xr.origswap != "0"

inline int64_t now_ns() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

// ---- Swap census (xr_spike_b.cpp), readable from any thread.
extern std::atomic<uint64_t> g_unity_swaps;  // eglSwapBuffers calls from a UnityGfx* thread
extern std::atomic<uint64_t> g_other_swaps;  // from any other thread (HWUI RenderThread, ...)

// ---- JNI and loader (xr_loader.cpp)
// Finds the process JavaVM (JNI_GetCreatedJavaVMs) and, on the calling thread (which must be inside the
// proxy's JNI_OnLoad so FindClass sees the app class loader), a global ref to com.unity3d.player.UnityPlayer.
// Never leaves a pending Java exception. Returns false if there is no JavaVM.
bool capture_jni_early();
JavaVM *java_vm();
// Global ref to UnityPlayer captured by capture_jni_early(), or nullptr.
jclass unity_player_class();
// Makes Unity start on GLES3 (xr_forcegles.cpp). Call inside the proxy's JNI_OnLoad, after capture_jni_early().
void force_gles_early();
// New global ref to UnityPlayer.currentActivity, or nullptr (not set yet, or lookup failed).
// `env` must belong to the calling, attached thread. Never leaves a pending exception.
jobject activity_global_ref(JNIEnv *env);

// The OpenXR functions we use. Instance-independent ones are resolved with XR_NULL_HANDLE.
#define ZOMG_XR_GLOBAL_FNS(X)                  \
  X(xrEnumerateInstanceExtensionProperties)    \
  X(xrCreateInstance)
#define ZOMG_XR_INSTANCE_FNS(X)                \
  X(xrDestroyInstance)                         \
  X(xrGetInstanceProperties)                   \
  X(xrResultToString)                          \
  X(xrPollEvent)                               \
  X(xrGetSystem)                               \
  X(xrGetSystemProperties)                     \
  X(xrEnumerateViewConfigurations)             \
  X(xrEnumerateViewConfigurationViews)         \
  X(xrEnumerateEnvironmentBlendModes)          \
  X(xrCreateSession)                           \
  X(xrDestroySession)                          \
  X(xrBeginSession)                            \
  X(xrEndSession)                              \
  X(xrCreateReferenceSpace)                    \
  X(xrDestroySpace)                            \
  X(xrEnumerateSwapchainFormats)               \
  X(xrCreateSwapchain)                         \
  X(xrDestroySwapchain)                        \
  X(xrEnumerateSwapchainImages)                \
  X(xrAcquireSwapchainImage)                   \
  X(xrWaitSwapchainImage)                      \
  X(xrReleaseSwapchainImage)                   \
  X(xrWaitFrame)                               \
  X(xrBeginFrame)                              \
  X(xrEndFrame)                                \
  X(xrLocateViews)                             \
  X(xrGetOpenGLESGraphicsRequirementsKHR)
// Resolved only when the extension is enabled; may stay null.
#define ZOMG_XR_OPTIONAL_FNS(X)                \
  X(xrEnumerateDisplayRefreshRatesFB)          \
  X(xrGetDisplayRefreshRateFB)                 \
  X(xrCreatePassthroughFB)                     \
  X(xrDestroyPassthroughFB)                    \
  X(xrCreatePassthroughLayerFB)                \
  X(xrDestroyPassthroughLayerFB)               \
  X(xrRequestDisplayRefreshRateFB)             \
  X(xrPerfSettingsSetPerformanceLevelEXT)

struct Fns {
  PFN_xrGetInstanceProcAddr xrGetInstanceProcAddr = nullptr;
  PFN_xrInitializeLoaderKHR xrInitializeLoaderKHR = nullptr;
#define ZOMG_XR_FN_FIELD(name) PFN_##name name = nullptr;
  ZOMG_XR_GLOBAL_FNS(ZOMG_XR_FN_FIELD)
  ZOMG_XR_INSTANCE_FNS(ZOMG_XR_FN_FIELD)
  ZOMG_XR_OPTIONAL_FNS(ZOMG_XR_FN_FIELD)
#undef ZOMG_XR_FN_FIELD
};
extern Fns g_fn;

// dlopen("libopenxr_loader.so") lazily (never DT_NEEDED), resolve the global functions and call
// xrInitializeLoaderKHR(vm, activity). On failure writes a reason into `why` and returns false.
bool load_and_init_loader(JavaVM *vm, jobject activity, char *why, size_t why_len);
// Resolve ZOMG_XR_INSTANCE_FNS (all required) and ZOMG_XR_OPTIONAL_FNS for `inst`.
bool resolve_instance_fns(XrInstance inst, char *why, size_t why_len);
// Human-readable XrResult ("XR_ERROR_..." or the number). Thread-safe (thread-local buffer).
const char *res_str(XrInstance inst, XrResult r);

// ---- Session (xr_session.cpp)
// Starts the zomg-xr thread that waits for the activity and creates the instance. Session mode only.
void start_instance_thread();

// One eye's render target for the current frame, handed to the draw callback.
struct EyeTarget {
  int eye;            // 0 left, 1 right
  uint32_t gl_image;  // GL texture name owned by the runtime
  int32_t width, height;
  int64_t format;     // GL internal format of the swapchain
  XrView view;        // pose and fov in the LOCAL space for this frame
};
using DrawFn = void (*)(const EyeTarget &, void *user);
// Frees the draw callback's GL objects. Called once, on the render thread, only during a teardown that runs
// with our session's EGL context current (never on the leak path).
using ReleaseFn = void (*)(void *user);

struct FrameInfo {
  bool frame_done = false;   // a full wait/begin/end ran this call
  bool should_render = false;
  bool layer_submitted = false;
  int64_t wait_ns = 0;       // time blocked in xrWaitFrame
  int64_t wait_return_ns = 0;  // CLOCK_MONOTONIC when xrWaitFrame returned
  int64_t predicted_period_ns = 0;
  int64_t xr_work_ns = 0;    // everything except the wait (events, begin, acquire/draw/release, end)
};

// Called on Unity's render thread from the eglSwapBuffers hook, before the original swap, with Unity's
// context current. Creates the session on the first call after the instance is ready, then pumps events
// and runs one frame. Any failure disables XR (logged). It cleans up on this thread only while the session's
// own context is current; otherwise every XR object is leaked on purpose (see disable_leak in xr_session.cpp).
void render_thread_tick(EGLDisplay dpy, EGLSurface surf, DrawFn draw, ReleaseFn release, void *user,
                        FrameInfo *out);
// True once XR has been disabled or stopped; the hook then only forwards to the original swap.
bool xr_finished();

// ---- Split frame API for route A (xr_session.cpp). Unity's graphics thread only, with Unity's EGL context
// current (the XR display provider's graphics-thread callbacks). Shares the instance thread, session creation,
// event pump and teardown rules with prototype B; each call restores Unity's EGL binding before returning.
// Creates the session and swapchains with the current EGL context once the instance is ready. True if the
// session exists; false if the instance isn't ready yet (*not_yet = true) or XR is finished/disabled.
// `before_teardown` (may be null) runs once, right before the swapchains are destroyed, only on a teardown with
// the session's EGL context current (never on the leak path, where the swapchain images stay valid): route A
// destroys the Unity textures that wrap the swapchain images there, so Unity never holds a deleted GL name.
bool split_ensure_session(bool *not_yet, ReleaseFn before_teardown, void *user);
struct SwapchainInfo {
  int32_t width = 0, height = 0;
  int64_t format = 0;  // GL internal format
  uint32_t count = 0;  // images
  const XrSwapchainImageOpenGLESKHR *images = nullptr;
};
bool swapchain_info(int eye, SwapchainInfo *out);  // false before the session exists
// Swapchain colour format order: false (default) SRGB8_ALPHA8 then RGBA8; true RGBA8 (UNORM) then SRGB8_ALPHA8.
// Takes effect only if called before the session is created (read once there). Any thread.
void set_swapchain_prefer_unorm(bool unorm);
// Passthrough behind the projection layer (route A only; XR_FB_passthrough). Call before start_instance_thread():
// the instance thread enables the extension if `want` and the runtime offers it (Meta's runtime hides it unless the
// manifest has uses-feature com.oculus.feature.PASSTHROUGH: patch_apk.py --passthrough). The session then creates a
// running passthrough feature and a RECONSTRUCTION layer; split_frame_end submits it under the projection layer, and
// gives the projection layer XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT (premultiplied alpha). Any failure
// logs and leaves the frame opaque, as before.
void set_want_passthrough(bool want);
// True while the passthrough layer exists and is submitted each frame (no non-recoverable error reported). Any thread.
bool passthrough_active();
struct SplitFrame {
  bool open = false;  // xrBeginFrame succeeded; split_frame_end must be called
  bool should_render = false;
  bool tracked = false;  // views located with valid position and orientation
  bool ready[2] = {false, false};  // image acquired and waited: Unity may render into idx[eye]
  uint32_t idx[2] = {0, 0};
  XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};  // LOCAL space
  XrTime display_time = 0;
  int64_t wait_ns = 0, predicted_period_ns = 0;
  int64_t wait_return_ns = 0;  // CLOCK_MONOTONIC when xrWaitFrame returned (0: it did not run)
};
// Pumps events and, while the session runs, waits for and begins a frame; when it should render and tracking
// is valid, locates both views and acquires+waits both swapchain images. Any failure disables XR (logged).
// Returns f->open.
bool split_frame_begin(SplitFrame *f);
// Releases the acquired images and ends the frame: one projection layer if `submit_layer` and both eyes are
// ready, else none; with passthrough_active(), the passthrough layer first (also on frames without a projection
// layer). No-op if !f->open. Returns true if a projection layer was submitted.
bool split_frame_end(SplitFrame *f, bool submit_layer);
// Route A failed: end our use of OpenXR. Logs "xr: disabled: <reason>" and tears down like disable(): with the
// session's context current it destroys everything, so the runtime sees the session end (before_teardown runs
// first); otherwise it leaks everything and the session stays alive without frames. No frame may be open. Restores
// Unity's EGL binding. Returns true once XR is finished (now or before); false while the instance thread still
// owns the state (instance not ready yet), in which case the caller may retry later.
// Thread: Unity's graphics thread; or the game thread, but only while no display subsystem was ever created (no
// provider callback can run, so no session exists and nothing else touches the state: only the instance is
// destroyed).
bool split_disable(const char *reason);
// Route A, display subsystem Stop (an activity pause, A1n): end and destroy the session with its swapchains, space and
// passthrough objects, but keep the instance, so the next split_ensure_session creates a fresh session (and swapchains)
// after Start. before_teardown runs first. Only with the session's EGL context current; otherwise it leaks everything
// via disable_leak (XR finished) and returns false. True if there was nothing to reset (no session). No frame may be
// open. Restores Unity's EGL binding. Unity's graphics thread only.
bool split_reset_session(const char *reason);
// True if a session exists and its EGL context is the current one. Unity's graphics thread only.
bool split_context_current();
// How many times the session has left the running state (xrEndSession after STOPPING) since the instance was made.
// Route A re-wraps its Unity XR textures when this changes. Unity's graphics thread only.
uint32_t split_session_ends();

// Frame pacing (M2.3, A1r's half rate after wake). Call before start_instance_thread(); read when each session is made.
// `level`: an XrPerfSettingsLevelEXT for both the CPU and GPU domains (XR_EXT_performance_settings, enabled on the
// instance if the runtime offers it), or -1 to request nothing. `refresh_hz`: a display refresh rate to request with
// xrRequestDisplayRefreshRateFB (XR_FB_display_refresh_rate) if the runtime lists it, or 0 to leave it alone. Both are
// requested again on every new session (pause/resume makes one), and their results logged ("xr: perf: ...").
void set_pacing_request(int level, float refresh_hz);
const char *perf_level_name(int level);  // "power_savings", "sustained_low", "sustained_high", "boost", "off"
struct PacingInfo {
  int level = -1;                // requested level (-1 none)
  XrResult cpu_result = XR_SUCCESS, gpu_result = XR_SUCCESS;  // of the last requests (XR_SUCCESS if none made)
  bool perf_ext = false;         // XR_EXT_performance_settings enabled
  float refresh_hz = 0;          // current display refresh (xrGetDisplayRefreshRateFB), 0 if unknown
  uint32_t perf_events = 0;      // XrEventDataPerfSettingsEXT received since the instance was made
  int cpu_notif = -1, gpu_notif = -1;  // last notification level per domain (0 normal, 25 warning, 75 impaired; -1 none)
  uint32_t sessions = 0;         // sessions created so far
};
// Unity's graphics thread (route A), with a session: queries the refresh rate live. Without one, fields stay default.
PacingInfo split_pacing_info();

// ---- Pbuffer stand-in for Unity's EGL window surface (xr_egl.cpp)
// From early_init (probe and session modes). Reads debug.zomg.xr.pbuffer (auto|on|off, default auto) and
// hooks libEGL's eglCreateWindowSurface/eglDestroySurface, acting only on calls made from libunity.so.
// Any failure logs and leaves Unity's EGL calls untouched.
void install_egl_surface_hooks();
const char *pbuffer_mode_name();  // "auto", "on" or "off" (off also when the hooks failed)
// True if `s` is a live pbuffer we handed Unity instead of a window surface. Any thread; cheap (one atomic
// load) while there are none.
bool is_substitute_surface(EGLSurface s);
struct EglSurfaceCounts {
  uint64_t unity_calls;  // eglCreateWindowSurface calls from libunity.so (proves Unity is on GLES)
  uint64_t unity_failed;  // ... of which the original failed
  uint64_t substituted;   // pbuffers handed out instead
};
EglSurfaceCounts egl_surface_counts();

// ---- Probes (xr_probe.cpp)
void run_probes_once();
// SystemInfo.graphicsDeviceType (11 OpenGLES3, 21 Vulkan): Unity's native icall, or the managed getter only if
// SystemInfo is already initialised. Game thread only. nullopt if neither is available; *via says which ran.
std::optional<int32_t> unity_graphics_device_type(const char **via);

#if ZOMG_XR_A
// ---- Route A (xr_route_a.cpp; compiled only with ZOMG_XR_A)
// From early_init in mode a (Java main thread, before our threads exist): reads debug.zomg.xr.a.* and marks
// this copy of libzomg as the one Unity's UnityPluginLoad must reach.
void route_a_early_init();
// From the MainMenu::Update hook (game thread): finds, creates and starts our XR display subsystem, then logs
// its status every 5 s, and stops it after a failure.
void route_a_on_menu_update();
// True once UnityPluginLoad reached this copy's handler (any thread).
bool route_a_plugin_load_called();
// ---- Route A step-2 trace and plugin-path fix (xr_route_a_trace.cpp), mode a only. The trace is dev only
// (debug.zomg.xr.a.trace=1); the fix, a pinned hook on libunity's library-path Lookup, is on unless
// debug.zomg.xr.a.resolve=0. With both off all four return at once. Game thread, except early_init (from
// route_a_early_init), which reads both props.
void route_a_trace_early_init();
// Right before SubsystemDescriptorBindings::Create(desc): installs, once, the trace hooks (trace prop) and the
// Lookup hook (trace or fix; build-id and per-function signature hashes checked first), logs the state Create reads
// (trace), then opens the Create window: only this thread, only while it is open, gets the fix (and the dlopen
// hook's log_error forced off).
void route_a_trace_before_create(intptr_t desc, const void *create_fn);
// Right after Create returned `result`: closes the window; with the fix armed, warns if Unity never asked Lookup for
// "zomg" (FindPlugin cache); with the trace, logs the state again, the hook call counts and a verdict.
void route_a_trace_after_create(intptr_t desc, intptr_t result);
// Instead of after_create when Create threw: closes the window only.
void route_a_trace_create_threw();
// ---- Route A step-4 diagnostics (xr_route_a_diag.cpp), mode a only. Gate: debug.zomg.xr.a.diag (default 1;
// 0 = no hooks, no camera probe). All bounded; managed code only on the game (Unity main) thread.
// From route_a_early_init (Java main thread): reads the props.
void route_a_diag_early_init();
// From on_il2cpp_ready (inside the il2cpp_init hook, before the game runs managed code): installs the
// XRLayout.AddCamera/AddPass hooks and the Camera.set_targetTexture/_Injected hooks if the diag gate or
// debug.zomg.xr.a.notarget=1 is on and the IL2CPP API resolved. Logs and continues on failure.
void route_a_diag_install_hooks();
// Game thread, from the MainMenu::Update hook: QualitySettings.activeColorSpace, read once (cached).
// -1 unknown (getter missing or failed), 0 gamma, 1 linear.
int route_a_color_space();
// Game thread, Running phase: after step 3 OK, every 5 s for 30 s, logs Camera.allCameras, their URP data and
// the XRSystem state, and arms a bounded capture of URP's next XRLayout.AddCamera/AddPass calls; logs the scene
// probe (CommonBackgroundScreen, Screen, Stereoscope) at the start and end of that window. With notarget=1 it also
// drives that experiment: arm and one-shot null at step 3 OK, re-check every 5 s, restore once step3_ok turns
// false (route A failed).
void route_a_diag_tick(int64_t now_ns, bool step3_ok);
// Game thread: the game's main camera (CommonBackgroundScreen._camera, else notarget's camera, else the only enabled
// Game camera) with its world position, forward vector and clip planes, in game units. Independent of the diag gate.
// False if no camera or no position could be read (fields left zero).
struct MainCameraLens {
  float pos[3] = {0, 0, 0}, fwd[3] = {0, 0, 1};
  bool have_fwd = false, have_planes = false;
  float near_plane = 0, far_plane = 0;
  const char *source = "none";
};
bool route_a_main_camera_lens(MainCameraLens *out);
// Game thread: Application.targetFrameRate and QualitySettings.vSyncCount (-999 where unreadable). False if neither.
bool route_a_frame_settings(int32_t *target_fps, int32_t *vsync_count);
#endif

}  // namespace zomg::xr
