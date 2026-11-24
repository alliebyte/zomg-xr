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

namespace zomg::xr {

enum class Mode { Off, Probe, Session };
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
  X(xrGetDisplayRefreshRateFB)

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

}  // namespace zomg::xr
