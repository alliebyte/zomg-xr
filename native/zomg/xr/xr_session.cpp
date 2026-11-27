// Prototype B core: our own OpenXR instance (zomg-xr thread) and session (Unity's GLES render thread).
//
// Threads:
//  - zomg-xr: attached to the JavaVM for its whole body (one scope guard detaches it on every exit path).
//    Waits for UnityPlayer.currentActivity, initialises the loader, creates the instance, picks the system,
//    reads the view configuration and the GLES requirements, publishes kInstanceReady and exits. (The
//    "is Unity on GLES at all?" watchdog lives in xr_spike_b.cpp and runs in probe mode too.)
//  - Unity's render thread (UnityGfx*), from the eglSwapBuffers hook: creates the session with Unity's own
//    EGL display/config/context on its first swap after kInstanceReady, then owns every XR object. All
//    session, swapchain and frame calls happen there, with Unity's context current (XR_KHR_opengl_es_enable
//    leaves "context current" unspecified, so we follow the stricter XR_KHR_opengl_enable rule).
// Teardown destroys XR objects only while the session's own EGL context is current on the render thread.
// In any other situation (Unity switched contexts, or its binding could not be restored) it leaks them
// instead: see teardown().
// No managed (IL2CPP) code is ever called from either thread.
#include <GLES3/gl3.h>
#include <pthread.h>
#include <unistd.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../log.h"
#include "xr_internal.h"

namespace zomg::xr {

// Swapchain colour format preference (set_swapchain_prefer_unorm). Read once, when the session is created.
static std::atomic<bool> g_prefer_unorm{false};
void set_swapchain_prefer_unorm(bool unorm) { g_prefer_unorm.store(unorm); }
// Passthrough (set_want_passthrough, route A): asked for before the instance thread starts; active once the session's
// passthrough layer exists, until a non-recoverable passthrough error.
static std::atomic<bool> g_want_passthrough{false};
static std::atomic<bool> g_pt_active{false};
void set_want_passthrough(bool want) { g_want_passthrough.store(want); }
bool passthrough_active() { return g_pt_active.load(std::memory_order_acquire); }
// Frame pacing requests (set_pacing_request), read when each session is created.
static std::atomic<int> g_perf_level{-1};
static std::atomic<float> g_refresh_req{0.0f};
void set_pacing_request(int level, float refresh_hz) {
  g_perf_level.store(level);
  g_refresh_req.store(refresh_hz);
}
const char *perf_level_name(int level) {
  switch (level) {
    case XR_PERF_SETTINGS_LEVEL_POWER_SAVINGS_EXT: return "power_savings";
    case XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT: return "sustained_low";
    case XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT: return "sustained_high";
    case XR_PERF_SETTINGS_LEVEL_BOOST_EXT: return "boost";
    default: return "off";
  }
}

namespace {

enum Phase : int {
  kIdle = 0,
  kInstanceStarting = 1,
  kInstanceReady = 2,   // instance thread done; render thread may create the session
  kSessionCreated = 3,  // render thread owns everything
  kDisabled = -1,       // a failure; "xr: disabled: <reason>" was logged
  kStopped = -2,        // the session ended normally (EXITING)
};

constexpr XrViewConfigurationType kViewConfig = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
constexpr XrDuration kImageWaitTimeout = 100'000'000;  // 100 ms per xrWaitSwapchainImage attempt
constexpr int kImageWaitAttempts = 10;

struct Swapchain {
  XrSwapchain handle = XR_NULL_HANDLE;
  int32_t width = 0, height = 0;
  std::vector<XrSwapchainImageOpenGLESKHR> images;
};

struct State {
  std::atomic<int> phase{kIdle};

  // Written by the instance thread before kInstanceReady (release), read-only afterwards.
  XrInstance instance = XR_NULL_HANDLE;
  XrSystemId system = XR_NULL_SYSTEM_ID;
  XrVersion gles_min = 0, gles_max = 0;
  XrViewConfigurationView views[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
  bool has_opaque = false;
  bool pt_ext = false;  // XR_FB_passthrough enabled on the instance and the system supports it
  bool perf_ext = false;  // XR_EXT_performance_settings enabled on the instance
  int64_t ready_ns = 0;

  // Render thread only.
  EGLDisplay dpy = EGL_NO_DISPLAY;
  EGLContext ctx = EGL_NO_CONTEXT;
  XrSession session = XR_NULL_HANDLE;
  XrSpace space = XR_NULL_HANDLE;
  Swapchain sc[2];
  XrPassthroughFB pt = XR_NULL_HANDLE;              // children of the session (XR_FB_passthrough)
  XrPassthroughLayerFB pt_layer = XR_NULL_HANDLE;
  int64_t format = 0;
  XrSessionState sstate = XR_SESSION_STATE_UNKNOWN;
  bool running = false;
  uint64_t frames = 0;
  bool first_layer_logged = false;
  uint32_t ends = 0;    // xrEndSession calls after STOPPING (split_session_ends)
  uint32_t resets = 0;  // split_reset_session calls that destroyed a session
  uint32_t sessions = 0;  // sessions created
  XrResult cpu_result = XR_SUCCESS, gpu_result = XR_SUCCESS;  // last perf level requests
  uint32_t perf_events = 0;
  int cpu_notif = -1, gpu_notif = -1;
  ReleaseFn release = nullptr;  // frees the draw callback's GL objects on a safe teardown
  void *release_user = nullptr;
};

State g;

const char *state_name(XrSessionState s) {
  switch (s) {
    case XR_SESSION_STATE_UNKNOWN: return "UNKNOWN";
    case XR_SESSION_STATE_IDLE: return "IDLE";
    case XR_SESSION_STATE_READY: return "READY";
    case XR_SESSION_STATE_SYNCHRONIZED: return "SYNCHRONIZED";
    case XR_SESSION_STATE_VISIBLE: return "VISIBLE";
    case XR_SESSION_STATE_FOCUSED: return "FOCUSED";
    case XR_SESSION_STATE_STOPPING: return "STOPPING";
    case XR_SESSION_STATE_LOSS_PENDING: return "LOSS_PENDING";
    case XR_SESSION_STATE_EXITING: return "EXITING";
    default: return "?";
  }
}

const char *rs(XrResult r) { return res_str(g.instance, r); }

// ---- Cleanup.
// Session objects belong to the EGL context the session was created with (g.ctx). Destroying a swapchain
// lets the runtime delete its GL textures in whatever context is current at that moment; if that is a
// different, non-shared context of Unity's, the names it deletes are Unity's. So we destroy only while g.ctx
// is current on the render thread, and leak otherwise.
bool session_ctx_current() { return g.ctx != EGL_NO_CONTEXT && eglGetCurrentContext() == g.ctx; }

bool has_session_objects() {
  if (g.session != XR_NULL_HANDLE || g.space != XR_NULL_HANDLE) return true;
  for (const Swapchain &s : g.sc)
    if (s.handle != XR_NULL_HANDLE) return true;
  return false;
}

// Render thread, with session_ctx_current().
void destroy_session_objects() {
  if (g.release != nullptr) {
    g.release(g.release_user);  // our FBO lives in g.ctx too
    g.release = nullptr;
  }
  if (g.running && g.session != XR_NULL_HANDLE) {
    // Spec: xrEndSession succeeds only in STOPPING (XR_ERROR_SESSION_NOT_STOPPING otherwise), and
    // xrDestroySession is valid in any state. Ask anyway, so a STOPPING session ends cleanly.
    XrResult r = g_fn.xrEndSession(g.session);
    LOGD("xr: xrEndSession before teardown (state %s): %s", state_name(g.sstate), rs(r));
  }
  g_pt_active.store(false, std::memory_order_release);
  if (g.pt_layer != XR_NULL_HANDLE && g_fn.xrDestroyPassthroughLayerFB) g_fn.xrDestroyPassthroughLayerFB(g.pt_layer);
  g.pt_layer = XR_NULL_HANDLE;
  if (g.pt != XR_NULL_HANDLE && g_fn.xrDestroyPassthroughFB) g_fn.xrDestroyPassthroughFB(g.pt);
  g.pt = XR_NULL_HANDLE;
  for (Swapchain &s : g.sc) {
    if (s.handle != XR_NULL_HANDLE && g_fn.xrDestroySwapchain) g_fn.xrDestroySwapchain(s.handle);
    s = Swapchain{};
  }
  if (g.space != XR_NULL_HANDLE && g_fn.xrDestroySpace) g_fn.xrDestroySpace(g.space);
  g.space = XR_NULL_HANDLE;
  if (g.session != XR_NULL_HANDLE && g_fn.xrDestroySession) g_fn.xrDestroySession(g.session);
  g.session = XR_NULL_HANDLE;
  g.running = false;
}

void destroy_instance() {
  if (g.instance != XR_NULL_HANDLE && g_fn.xrDestroyInstance) g_fn.xrDestroyInstance(g.instance);
  g.instance = XR_NULL_HANDLE;
}

// Destroys every XR object if that is safe, otherwise leaks all of them (the instance too: destroying it
// would destroy the session and its swapchains implicitly). `safe_ctx` is false when the caller already
// knows the current binding isn't ours; when true it is still checked. Returns false if it leaked.
//
// Why leak rather than unbind (eglMakeCurrent(NO_CONTEXT)) and destroy: with no context current the
// runtime's glDeleteTextures calls are dropped, so the textures leak anyway, and whether the runtime copes
// with being called with no current context, or with a session whose context Unity may already have
// destroyed, is undocumented. Making g.ctx current again can fail (destroyed, or current on another thread)
// and would still have to put Unity's binding back. A one-time leak of two swapchains is predictable.
bool teardown(bool safe_ctx) {
  if (has_session_objects()) {
    if (!safe_ctx || !session_ctx_current()) {
      LOGW("xr: leaking the XR session, swapchains and instance on purpose: current EGL context %p, session's %p "
           "(destroying them now could free GL names in Unity's context)",
           eglGetCurrentContext(), g.ctx);
      return false;
    }
    destroy_session_objects();
  }
  destroy_instance();
  return true;
}

void disable_v(bool safe_ctx, const char *fmt, va_list ap) {
  char why[384];
  vsnprintf(why, sizeof why, fmt, ap);
  LOGE("xr: disabled: %s", why);
  g_pt_active.store(false, std::memory_order_release);  // also on the leak path, where teardown returns early
  teardown(safe_ctx);
  g.phase.store(kDisabled, std::memory_order_release);
}

// Logs "xr: disabled: <reason>", tears down (if the session's context is current) and leaves the hook in
// pass-through. The instance thread calls it before any session exists, so only the instance is destroyed.
__attribute__((format(printf, 1, 2))) void disable(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  disable_v(true, fmt, ap);
  va_end(ap);
}

// Same, for paths where Unity's binding is not ours (its context changed, or restoring it failed): never
// destroys anything.
__attribute__((format(printf, 1, 2))) void disable_leak(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  disable_v(false, fmt, ap);
  va_end(ap);
}

// ---- Instance thread -------------------------------------------------------------------------------
bool has_ext(const std::vector<XrExtensionProperties> &exts, const char *name) {
  for (const auto &e : exts)
    if (strcmp(e.extensionName, name) == 0) return true;
  return false;
}

// Detaches the calling thread from ART exactly once, when the thread body returns, on every path. It asks
// GetEnv rather than remembering our own attach: the loader and runtime may attach (or detach) this thread
// themselves inside xr* calls, and ART aborts a thread that exits while still attached.
struct DetachOnExit {
  JavaVM *vm;
  ~DetachOnExit() {
    JNIEnv *e = nullptr;
    if (vm->GetEnv(reinterpret_cast<void **>(&e), JNI_VERSION_1_6) != JNI_OK) return;  // not attached
    jint r = vm->DetachCurrentThread();
    if (r == JNI_OK) {
      LOGD("xr: zomg-xr thread detached from the JavaVM");
    } else {
      LOGW("xr: DetachCurrentThread failed (%d)", static_cast<int>(r));
    }
  }
};

void instance_thread_body() {
  char why[256] = "";
  JavaVM *vm = java_vm();
  if (vm == nullptr) return disable("no JavaVM");
  DetachOnExit detach{vm};  // declared before the attach, so it covers every return below
  JNIEnv *env = nullptr;
  JavaVMAttachArgs aa{JNI_VERSION_1_6, "zomg-xr", nullptr};
  if (vm->AttachCurrentThread(&env, &aa) != JNI_OK || env == nullptr) return disable("AttachCurrentThread failed");

  // UnityPlayer.currentActivity is set by the activity before the player starts; poll briefly anyway.
  jobject activity = nullptr;
  for (int i = 0; i < 300 && activity == nullptr; i++) {
    activity = activity_global_ref(env);
    if (activity == nullptr) usleep(100'000);
  }
  if (activity == nullptr) return disable("UnityPlayer.currentActivity not available after 30 s");
  // The activity global ref is kept for the life of the process: the instance refers to it.

  if (!load_and_init_loader(vm, activity, why, sizeof why)) return disable("%s", why);

  uint32_t n = 0;
  XrResult r = g_fn.xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr);
  std::vector<XrExtensionProperties> exts(n, {XR_TYPE_EXTENSION_PROPERTIES});
  if (XR_SUCCEEDED(r) && n > 0) r = g_fn.xrEnumerateInstanceExtensionProperties(nullptr, n, &n, exts.data());
  if (XR_FAILED(r)) return disable("xrEnumerateInstanceExtensionProperties: %s", rs(r));
  exts.resize(n);
  for (const auto &e : exts) LOGD("xr: runtime extension %s v%u", e.extensionName, e.extensionVersion);
  const char *interesting[] = {XR_FB_PASSTHROUGH_EXTENSION_NAME,      XR_EXT_HAND_TRACKING_EXTENSION_NAME,
                               XR_FB_SPATIAL_ENTITY_EXTENSION_NAME,   XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME,
                               "XR_KHR_vulkan_enable2",               XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME,
                               XR_META_ENVIRONMENT_DEPTH_EXTENSION_NAME, XR_FB_SCENE_EXTENSION_NAME};
  std::string have;
  for (const char *x : interesting) {
    have += has_ext(exts, x) ? " +" : " -";
    have += x;
  }
  LOGI("xr: runtime offers %u extensions;%s", n, have.c_str());

  std::vector<const char *> enable;
  for (const char *req : {XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME, XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME}) {
    if (!has_ext(exts, req)) return disable("runtime lacks %s", req);
    enable.push_back(req);
  }
  bool refresh = has_ext(exts, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
  if (refresh) enable.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);  // log the rates; request one if asked
  // CPU/GPU performance levels (set_pacing_request), requested on every new session. Enabled only when asked for.
  if (g_perf_level.load() >= 0 && has_ext(exts, XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME)) {
    enable.push_back(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);
    g.perf_ext = true;
  } else if (g_perf_level.load() >= 0) {
    LOGW("xr: perf: %s not offered by the runtime; CPU/GPU levels stay the system's", XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);
  }
  uint32_t pt_version = 0;
  if (g_want_passthrough.load()) {
    for (const auto &e : exts)
      if (strcmp(e.extensionName, XR_FB_PASSTHROUGH_EXTENSION_NAME) == 0) pt_version = e.extensionVersion;
    if (pt_version != 0) {
      enable.push_back(XR_FB_PASSTHROUGH_EXTENSION_NAME);
      g.pt_ext = true;
      LOGI("xr: passthrough: enabling %s v%u", XR_FB_PASSTHROUGH_EXTENSION_NAME, pt_version);
    } else {
      LOGW("xr: passthrough: wanted, but the runtime does not offer %s (Meta's runtime hides it without uses-feature "
           "com.oculus.feature.PASSTHROUGH: patch with --immersive --passthrough); staying opaque",
           XR_FB_PASSTHROUGH_EXTENSION_NAME);
    }
  }

  XrInstanceCreateInfoAndroidKHR android{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
  android.applicationVM = vm;
  android.applicationActivity = activity;
  XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
  ci.next = &android;
  snprintf(ci.applicationInfo.applicationName, sizeof ci.applicationInfo.applicationName, "zomg-xr");
  ci.applicationInfo.applicationVersion = 1;
  snprintf(ci.applicationInfo.engineName, sizeof ci.applicationInfo.engineName, "zomg");
  ci.applicationInfo.engineVersion = 1;
  ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
  ci.enabledExtensionCount = static_cast<uint32_t>(enable.size());
  ci.enabledExtensionNames = enable.data();
  XrInstance inst = XR_NULL_HANDLE;
  r = g_fn.xrCreateInstance(&ci, &inst);
  if (XR_FAILED(r)) return disable("xrCreateInstance: %s", rs(r));
  g.instance = inst;
  if (!resolve_instance_fns(inst, why, sizeof why)) return disable("%s", why);

  XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
  if (XR_SUCCEEDED(g_fn.xrGetInstanceProperties(inst, &ip))) {
    LOGI("xr: instance created: runtime '%s' %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion),
         XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));
  }

  // The HMD can be briefly unavailable (e.g. while the compositor brings the app up): retry for 10 s.
  XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
  sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  for (int i = 0; i < 100; i++) {
    r = g_fn.xrGetSystem(inst, &sgi, &g.system);
    if (r != XR_ERROR_FORM_FACTOR_UNAVAILABLE) break;
    usleep(100'000);
  }
  if (XR_FAILED(r)) return disable("xrGetSystem: %s", rs(r));
  XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
  // XR_FB_passthrough: XrSystemPassthroughProperties2FB from spec version 3, the original struct before.
  XrSystemPassthroughProperties2FB pt2{XR_TYPE_SYSTEM_PASSTHROUGH_PROPERTIES2_FB};
  XrSystemPassthroughPropertiesFB pt1{XR_TYPE_SYSTEM_PASSTHROUGH_PROPERTIES_FB};
  if (g.pt_ext) sp.next = pt_version >= 3 ? static_cast<void *>(&pt2) : static_cast<void *>(&pt1);
  r = g_fn.xrGetSystemProperties(inst, g.system, &sp);
  if (g.pt_ext) {
    const bool sup = XR_SUCCEEDED(r) && (pt_version >= 3 ? (pt2.capabilities & XR_PASSTHROUGH_CAPABILITY_BIT_FB) != 0
                                                         : pt1.supportsPassthrough == XR_TRUE);
    LOGI("xr: passthrough: system %s passthrough (%s 0x%llx)", sup ? "supports" : "does NOT support",
         pt_version >= 3 ? "capabilities" : "supportsPassthrough",
         static_cast<unsigned long long>(pt_version >= 3 ? pt2.capabilities : pt1.supportsPassthrough));
    if (!sup) g.pt_ext = false;  // the extension stays enabled, unused: opaque frames as before
  }
  if (XR_SUCCEEDED(r)) {
    LOGI("xr: system '%s' vendor=0x%x max swapchain %ux%u layers=%u tracking orient=%d pos=%d", sp.systemName,
         sp.vendorId, sp.graphicsProperties.maxSwapchainImageWidth, sp.graphicsProperties.maxSwapchainImageHeight,
         sp.graphicsProperties.maxLayerCount, sp.trackingProperties.orientationTracking,
         sp.trackingProperties.positionTracking);
  }

  uint32_t nv = 0;
  r = g_fn.xrEnumerateViewConfigurationViews(inst, g.system, kViewConfig, 2, &nv, g.views);
  if (XR_FAILED(r) || nv != 2) return disable("xrEnumerateViewConfigurationViews: %s (views=%u)", rs(r), nv);
  LOGI("xr: stereo views recommended %ux%u (max %ux%u) samples=%u", g.views[0].recommendedImageRectWidth,
       g.views[0].recommendedImageRectHeight, g.views[0].maxImageRectWidth, g.views[0].maxImageRectHeight,
       g.views[0].recommendedSwapchainSampleCount);

  uint32_t nb = 0;
  XrEnvironmentBlendMode modes[8];
  r = g_fn.xrEnumerateEnvironmentBlendModes(inst, g.system, kViewConfig, 8, &nb, modes);
  std::string ms;
  for (uint32_t i = 0; XR_SUCCEEDED(r) && i < nb; i++) {
    ms += ' ';
    ms += modes[i] == XR_ENVIRONMENT_BLEND_MODE_OPAQUE ? "OPAQUE"
          : modes[i] == XR_ENVIRONMENT_BLEND_MODE_ADDITIVE ? "ADDITIVE"
          : modes[i] == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND ? "ALPHA_BLEND" : "?";
    if (modes[i] == XR_ENVIRONMENT_BLEND_MODE_OPAQUE) g.has_opaque = true;
  }
  LOGI("xr: environment blend modes:%s", ms.c_str());
  if (!g.has_opaque) return disable("runtime has no OPAQUE blend mode");

  XrGraphicsRequirementsOpenGLESKHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
  r = g_fn.xrGetOpenGLESGraphicsRequirementsKHR(inst, g.system, &req);  // must precede xrCreateSession
  if (XR_FAILED(r)) return disable("xrGetOpenGLESGraphicsRequirementsKHR: %s", rs(r));
  g.gles_min = req.minApiVersionSupported;
  g.gles_max = req.maxApiVersionSupported;
  LOGI("xr: GLES requirements min %u.%u max %u.%u", XR_VERSION_MAJOR(g.gles_min), XR_VERSION_MINOR(g.gles_min),
       XR_VERSION_MAJOR(g.gles_max), XR_VERSION_MINOR(g.gles_max));

  if (refresh && g_fn.xrEnumerateDisplayRefreshRatesFB) {
    LOGD("xr: XR_FB_display_refresh_rate enabled; rates are read once the session exists");
  }

  g.ready_ns = now_ns();
  g.phase.store(kInstanceReady, std::memory_order_release);
  LOGI("xr: instance ready; waiting for Unity's render thread to swap");
  // Returning runs DetachOnExit. From here on only the render thread touches g (after its acquire load).
}

// ---- Render thread ---------------------------------------------------------------------------------
// Restores Unity's EGL binding if a runtime call changed it. Returns false if it could not.
struct EglBinding {
  EGLDisplay dpy;
  EGLSurface draw, read;
  EGLContext ctx;
  void save() {
    dpy = eglGetCurrentDisplay();
    draw = eglGetCurrentSurface(EGL_DRAW);
    read = eglGetCurrentSurface(EGL_READ);
    ctx = eglGetCurrentContext();
  }
  bool ensure(const char *after) const {
    if (eglGetCurrentContext() == ctx && eglGetCurrentSurface(EGL_DRAW) == draw &&
        eglGetCurrentSurface(EGL_READ) == read)
      return true;
    LOGW("xr: %s changed the current EGL binding; restoring Unity's", after);
    return eglMakeCurrent(dpy, draw, read, ctx) == EGL_TRUE;
  }
};

const char *gl_fmt_name(int64_t f) {
  switch (f) {
    case GL_SRGB8_ALPHA8: return "SRGB8_ALPHA8";
    case GL_RGBA8: return "RGBA8";
    case GL_RGB10_A2: return "RGB10_A2";
    case GL_RGBA16F: return "RGBA16F";
    default: return "other";
  }
}

// XR_FB_passthrough, render thread, right after the swapchains: one passthrough feature and one RECONSTRUCTION layer
// (the full-view camera feed), both running from creation (Meta: "Passthrough" in the native OpenXR docs). Neither
// touches GL. Any failure destroys what was made and leaves the session opaque.
void create_passthrough() {
  if (!g_fn.xrCreatePassthroughFB || !g_fn.xrDestroyPassthroughFB || !g_fn.xrCreatePassthroughLayerFB ||
      !g_fn.xrDestroyPassthroughLayerFB) {
    LOGW("xr: passthrough: functions not resolved; staying opaque");
    return;
  }
  XrPassthroughCreateInfoFB pci{XR_TYPE_PASSTHROUGH_CREATE_INFO_FB};
  pci.flags = XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB;
  XrPassthroughFB pt = XR_NULL_HANDLE;
  XrResult r = g_fn.xrCreatePassthroughFB(g.session, &pci, &pt);
  if (XR_FAILED(r)) {
    LOGW("xr: passthrough: xrCreatePassthroughFB: %s; staying opaque", rs(r));
    return;
  }
  g.pt = pt;
  XrPassthroughLayerCreateInfoFB lci{XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB};
  lci.passthrough = pt;
  lci.flags = XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB;
  lci.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
  XrPassthroughLayerFB layer = XR_NULL_HANDLE;
  r = g_fn.xrCreatePassthroughLayerFB(g.session, &lci, &layer);
  if (XR_FAILED(r)) {
    LOGW("xr: passthrough: xrCreatePassthroughLayerFB(RECONSTRUCTION): %s; staying opaque", rs(r));
    g_fn.xrDestroyPassthroughFB(g.pt);
    g.pt = XR_NULL_HANDLE;
    return;
  }
  g.pt_layer = layer;
  g_pt_active.store(true, std::memory_order_release);
  LOGI("xr: passthrough: ON: feature and RECONSTRUCTION layer running; submitted under the projection layer, which "
       "now blends by its alpha (XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT, premultiplied)");
}

// XR_EXT_performance_settings: the requested level for both domains, on each new session (levels are per session, so
// a resume's new session starts from the system default again). Logs the results; never fails the session.
void apply_perf_levels() {
  const int level = g_perf_level.load();
  if (level < 0 || !g.perf_ext || !g_fn.xrPerfSettingsSetPerformanceLevelEXT) {
    if (level >= 0) LOGI("xr: perf: session #%u: no CPU/GPU level requested (extension unavailable)", g.sessions);
    return;
  }
  const auto lv = static_cast<XrPerfSettingsLevelEXT>(level);
  g.cpu_result = g_fn.xrPerfSettingsSetPerformanceLevelEXT(g.session, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, lv);
  g.gpu_result = g_fn.xrPerfSettingsSetPerformanceLevelEXT(g.session, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, lv);
  LOGI("xr: perf: session #%u: requested CPU %s (%s), GPU %s (%s)", g.sessions, perf_level_name(level),
       rs(g.cpu_result), perf_level_name(level), rs(g.gpu_result));
}

bool create_session(EGLDisplay dpy, EGLSurface surf) {
  EglBinding eb;
  eb.save();
  EGLContext ctx = eb.ctx;
  if (ctx == EGL_NO_CONTEXT || dpy == EGL_NO_DISPLAY) {
    disable("no current EGL context on the render thread");
    return false;
  }
  GLint major = 0, minor = 0;
  glGetIntegerv(GL_MAJOR_VERSION, &major);
  glGetIntegerv(GL_MINOR_VERSION, &minor);
  XrVersion have = XR_MAKE_VERSION(major, minor, 0);
  LOGI("xr: Unity GL context: %s (%d.%d)", reinterpret_cast<const char *>(glGetString(GL_VERSION)), major, minor);
  if (have < g.gles_min) {
    disable("context is GLES %d.%d, runtime needs at least %u.%u", major, minor, XR_VERSION_MAJOR(g.gles_min),
            XR_VERSION_MINOR(g.gles_min));
    return false;
  }
  // The max is the newest version the runtime was tested with. A newer major is a different API; a newer
  // minor of the same major is backward compatible, so only log it (xrCreateSession has the final say).
  const auto max_major = static_cast<int>(XR_VERSION_MAJOR(g.gles_max));
  const auto max_minor = static_cast<int>(XR_VERSION_MINOR(g.gles_max));
  if (g.gles_max != 0 && major > max_major) {
    disable("context is GLES %d.%d, runtime supports at most %d.%d", major, minor, max_major, max_minor);
    return false;
  }
  if (g.gles_max != 0 && major == max_major && minor > max_minor) {
    LOGW("xr: context GLES %d.%d is newer than the runtime's max %d.%d (same major); trying anyway", major, minor,
         max_major, max_minor);
  }

  // The config Unity's context was created with; fall back to the window surface's config.
  EGLint cfg_id = 0;
  eglQueryContext(dpy, ctx, EGL_CONFIG_ID, &cfg_id);
  if (cfg_id <= 0) eglQuerySurface(dpy, surf, EGL_CONFIG_ID, &cfg_id);
  EGLConfig cfg = nullptr;
  EGLint ncfg = 0;
  if (cfg_id > 0) {
    const EGLint attrs[] = {EGL_CONFIG_ID, cfg_id, EGL_NONE};
    if (eglChooseConfig(dpy, attrs, &cfg, 1, &ncfg) != EGL_TRUE || ncfg < 1) cfg = nullptr;
  }
  if (cfg == nullptr) {
    disable("no EGLConfig for Unity's context (config id %d, egl error 0x%x)", cfg_id, eglGetError());
    return false;
  }

  XrGraphicsBindingOpenGLESAndroidKHR gb{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
  gb.display = dpy;
  gb.config = cfg;
  gb.context = ctx;
  XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
  sci.next = &gb;
  sci.systemId = g.system;
  XrSession session = XR_NULL_HANDLE;
  XrResult r = g_fn.xrCreateSession(g.instance, &sci, &session);
  if (XR_SUCCEEDED(r)) {  // from here on g owns it; g.ctx is the context teardown must have current
    g.session = session;
    g.dpy = dpy;
    g.ctx = ctx;
  }
  if (!eb.ensure("xrCreateSession")) {
    disable_leak("could not restore Unity's EGL binding after xrCreateSession (egl error 0x%x)", eglGetError());
    return false;
  }
  if (XR_FAILED(r)) {
    disable("xrCreateSession: %s", rs(r));
    return false;
  }
  LOGI("xr: session created (EGL display=%p context=%p config id=%d)", dpy, ctx, cfg_id);

  XrReferenceSpaceCreateInfo rci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  rci.poseInReferenceSpace.orientation.w = 1.0f;
  XrSpace space = XR_NULL_HANDLE;  // g.space only ever holds a handle the runtime actually returned
  r = g_fn.xrCreateReferenceSpace(g.session, &rci, &space);
  if (XR_FAILED(r)) {
    disable("xrCreateReferenceSpace(LOCAL): %s", rs(r));
    return false;
  }
  g.space = space;

  uint32_t nf = 0;
  r = g_fn.xrEnumerateSwapchainFormats(g.session, 0, &nf, nullptr);
  std::vector<int64_t> fmts(nf);
  if (XR_SUCCEEDED(r) && nf > 0) r = g_fn.xrEnumerateSwapchainFormats(g.session, nf, &nf, fmts.data());
  if (XR_FAILED(r) || nf == 0) {
    disable("xrEnumerateSwapchainFormats: %s (n=%u)", rs(r), nf);
    return false;
  }
  std::string fl;
  for (uint32_t i = 0; i < nf; i++) {
    char b[24];
    snprintf(b, sizeof b, " 0x%llx", static_cast<unsigned long long>(fmts[i]));
    fl += b;
  }
  LOGD("xr: swapchain formats:%s", fl.c_str());
  g.format = 0;
  // Default (prototype B, and route A in linear projects): sRGB first. Route A asks for UNORM first in gamma
  // projects (set_swapchain_prefer_unorm, from the game thread before the session exists).
  const bool unorm_first = g_prefer_unorm.load();
  const int64_t order[2] = {unorm_first ? static_cast<int64_t>(GL_RGBA8) : static_cast<int64_t>(GL_SRGB8_ALPHA8),
                            unorm_first ? static_cast<int64_t>(GL_SRGB8_ALPHA8) : static_cast<int64_t>(GL_RGBA8)};
  for (int64_t want : order) {
    for (int64_t f : fmts)
      if (f == want && g.format == 0) g.format = f;
  }
  if (g.format == 0) g.format = fmts[0];
  LOGI("xr: swapchain format 0x%llx (%s; preferred %s first)", static_cast<unsigned long long>(g.format),
       gl_fmt_name(g.format), unorm_first ? "RGBA8 (UNORM)" : "SRGB8_ALPHA8");

  for (int eye = 0; eye < 2; eye++) {
    Swapchain &s = g.sc[eye];
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    ci.format = g.format;
    ci.sampleCount = 1;
    ci.width = g.views[eye].recommendedImageRectWidth;
    ci.height = g.views[eye].recommendedImageRectHeight;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XrSwapchain handle = XR_NULL_HANDLE;
    r = g_fn.xrCreateSwapchain(g.session, &ci, &handle);
    if (XR_SUCCEEDED(r)) s.handle = handle;
    if (!eb.ensure("xrCreateSwapchain")) {
      disable_leak("could not restore Unity's EGL binding after xrCreateSwapchain (egl error 0x%x)", eglGetError());
      return false;
    }
    if (XR_FAILED(r)) {
      disable("xrCreateSwapchain(eye %d, %ux%u): %s", eye, ci.width, ci.height, rs(r));
      return false;
    }
    s.width = static_cast<int32_t>(ci.width);
    s.height = static_cast<int32_t>(ci.height);
    uint32_t ni = 0;
    r = g_fn.xrEnumerateSwapchainImages(s.handle, 0, &ni, nullptr);
    if (XR_SUCCEEDED(r) && ni > 0) {
      s.images.assign(ni, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
      r = g_fn.xrEnumerateSwapchainImages(s.handle, ni, &ni,
                                          reinterpret_cast<XrSwapchainImageBaseHeader *>(s.images.data()));
    }
    if (XR_FAILED(r) || ni == 0) {
      disable("xrEnumerateSwapchainImages(eye %d): %s (n=%u)", eye, rs(r), ni);
      return false;
    }
    LOGI("xr: swapchain eye %d: %dx%d, %u images", eye, s.width, s.height, ni);
  }

  if (g.pt_ext) create_passthrough();  // logs and continues opaque on any failure

  if (g_fn.xrEnumerateDisplayRefreshRatesFB && g_fn.xrGetDisplayRefreshRateFB) {
    float rates[16];
    uint32_t nr = 0;
    float cur = 0;
    std::string rl;
    if (XR_SUCCEEDED(g_fn.xrEnumerateDisplayRefreshRatesFB(g.session, 16, &nr, rates))) {
      for (uint32_t i = 0; i < nr; i++) {
        char b[16];
        snprintf(b, sizeof b, " %.0f", static_cast<double>(rates[i]));
        rl += b;
      }
    }
    g_fn.xrGetDisplayRefreshRateFB(g.session, &cur);
    LOGI("xr: display refresh %.1f Hz (supported:%s)", static_cast<double>(cur), rl.c_str());
    const float want = g_refresh_req.load();
    if (want > 0 && g_fn.xrRequestDisplayRefreshRateFB) {
      bool listed = false;
      for (uint32_t i = 0; i < nr && i < 16; i++) listed = listed || std::fabs(rates[i] - want) < 0.5f;
      if (!listed) {
        LOGW("xr: display refresh: %.1f Hz requested but not supported; left at %.1f Hz", static_cast<double>(want),
             static_cast<double>(cur));
      } else {
        const XrResult rr = g_fn.xrRequestDisplayRefreshRateFB(g.session, want);
        LOGI("xr: display refresh: requested %.1f Hz: %s", static_cast<double>(want), rs(rr));
      }
    }
  }
  g.sessions++;
  apply_perf_levels();
  g.phase.store(kSessionCreated, std::memory_order_release);
  return true;
}

// Drains the event queue. Returns false if XR was disabled or stopped.
bool pump_events() {
  for (int guard = 0; guard < 64; guard++) {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    XrResult r = g_fn.xrPollEvent(g.instance, &ev);
    if (r == XR_EVENT_UNAVAILABLE) return true;
    if (XR_FAILED(r)) {
      disable("xrPollEvent: %s", rs(r));
      return false;
    }
    switch (ev.type) {
      case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
        const auto &e = *reinterpret_cast<const XrEventDataSessionStateChanged *>(&ev);
        if (e.session != g.session) {  // queued for a session split_reset_session already destroyed
          LOGI("xr: ignoring a state change to %s for an earlier session", state_name(e.state));
          break;
        }
        if (e.state == XR_SESSION_STATE_READY && g.sstate != XR_SESSION_STATE_IDLE) {  // e.g. a reused handle value
          LOGI("xr: ignoring READY while in %s", state_name(g.sstate));
          break;
        }
        LOGI("xr: session state %s -> %s (frames=%llu)", state_name(g.sstate), state_name(e.state),
             static_cast<unsigned long long>(g.frames));
        g.sstate = e.state;
        if (e.state == XR_SESSION_STATE_READY) {
          XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
          bi.primaryViewConfigurationType = kViewConfig;
          XrResult br = g_fn.xrBeginSession(g.session, &bi);
          if (XR_FAILED(br)) {
            disable("xrBeginSession: %s", rs(br));
            return false;
          }
          g.running = true;
          LOGI("xr: session begun");
        } else if (e.state == XR_SESSION_STATE_STOPPING) {
          XrResult er = g_fn.xrEndSession(g.session);
          g.running = false;
          g.ends++;
          LOGI("xr: session ended (%s; end #%u)", rs(er), g.ends);
        } else if (e.state == XR_SESSION_STATE_LOSS_PENDING) {
          disable("session loss pending");
          return false;
        } else if (e.state == XR_SESSION_STATE_EXITING) {
          LOGI("xr: stopped: session EXITING; tearing down, the game continues");
          teardown(true);  // the tick checked that g.ctx is current before pumping events
          g.phase.store(kStopped, std::memory_order_release);
          return false;
        }
        break;
      }
      case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
        disable("instance loss pending");
        return false;
      case XR_TYPE_EVENT_DATA_EVENTS_LOST:
        LOGW("xr: %u events lost", reinterpret_cast<const XrEventDataEventsLost *>(&ev)->lostEventCount);
        break;
      case XR_TYPE_EVENT_DATA_PERF_SETTINGS_EXT: {
        const auto &e = *reinterpret_cast<const XrEventDataPerfSettingsEXT *>(&ev);
        g.perf_events++;
        if (e.domain == XR_PERF_SETTINGS_DOMAIN_CPU_EXT) g.cpu_notif = static_cast<int>(e.toLevel);
        if (e.domain == XR_PERF_SETTINGS_DOMAIN_GPU_EXT) g.gpu_notif = static_cast<int>(e.toLevel);
        auto nl = [](XrPerfSettingsNotificationLevelEXT l) {
          return l == XR_PERF_SETTINGS_NOTIF_LEVEL_NORMAL_EXT    ? "normal"
                 : l == XR_PERF_SETTINGS_NOTIF_LEVEL_WARNING_EXT ? "warning"
                 : l == XR_PERF_SETTINGS_NOTIF_LEVEL_IMPAIRED_EXT ? "impaired"
                                                                  : "?";
        };
        LOGW("xr: perf: notification #%u: %s %s %s -> %s", g.perf_events,
             e.domain == XR_PERF_SETTINGS_DOMAIN_CPU_EXT ? "CPU" : e.domain == XR_PERF_SETTINGS_DOMAIN_GPU_EXT ? "GPU" : "?",
             e.subDomain == XR_PERF_SETTINGS_SUB_DOMAIN_COMPOSITING_EXT ? "compositing"
             : e.subDomain == XR_PERF_SETTINGS_SUB_DOMAIN_RENDERING_EXT ? "rendering"
             : e.subDomain == XR_PERF_SETTINGS_SUB_DOMAIN_THERMAL_EXT   ? "thermal"
                                                                         : "?",
             nl(e.fromLevel), nl(e.toLevel));
        break;
      }
      case XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB: {
        const auto &e = *reinterpret_cast<const XrEventDataDisplayRefreshRateChangedFB *>(&ev);
        LOGI("xr: display refresh changed: %.1f -> %.1f Hz", static_cast<double>(e.fromDisplayRefreshRate),
             static_cast<double>(e.toDisplayRefreshRate));
        break;
      }
      case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING:
        LOGI("xr: reference space change pending (recenter?)");
        break;
      case XR_TYPE_EVENT_DATA_PASSTHROUGH_STATE_CHANGED_FB: {
        const XrPassthroughStateChangedFlagsFB f =
            reinterpret_cast<const XrEventDataPassthroughStateChangedFB *>(&ev)->flags;
        const bool fatal = (f & (XR_PASSTHROUGH_STATE_CHANGED_NON_RECOVERABLE_ERROR_BIT_FB |
                                 XR_PASSTHROUGH_STATE_CHANGED_REINIT_REQUIRED_BIT_FB)) != 0;
        LOGW("xr: passthrough: state changed, flags 0x%llx (%s%s%s%s)", static_cast<unsigned long long>(f),
             f & XR_PASSTHROUGH_STATE_CHANGED_REINIT_REQUIRED_BIT_FB ? " reinit-required" : "",
             f & XR_PASSTHROUGH_STATE_CHANGED_NON_RECOVERABLE_ERROR_BIT_FB ? " non-recoverable" : "",
             f & XR_PASSTHROUGH_STATE_CHANGED_RECOVERABLE_ERROR_BIT_FB ? " recoverable" : "",
             f & XR_PASSTHROUGH_STATE_CHANGED_RESTORED_ERROR_BIT_FB ? " restored" : "");
        if (fatal && g_pt_active.exchange(false)) {
          LOGW("xr: passthrough: OFF after that error; frames are opaque again (the layer is kept until teardown)");
        }
        break;
      }
      default:
        LOGD("xr: event type %d", ev.type);
        break;
    }
  }
  return true;
}

// Acquire, wait, draw, release one eye. On failure writes the reason into `why` and returns false; the
// caller still ends the frame (with no layers) before disabling.
bool render_eye(int eye, const XrView &view, DrawFn draw, void *user, char *why, size_t why_len) {
  Swapchain &s = g.sc[eye];
  uint32_t idx = 0;
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  XrResult r = g_fn.xrAcquireSwapchainImage(s.handle, &ai, &idx);
  if (XR_FAILED(r) || idx >= s.images.size()) {
    snprintf(why, why_len, "xrAcquireSwapchainImage(eye %d): %s idx=%u", eye, rs(r), idx);
    return false;
  }
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = kImageWaitTimeout;
  for (int a = 0; a < kImageWaitAttempts; a++) {
    r = g_fn.xrWaitSwapchainImage(s.handle, &wi);
    if (r != XR_TIMEOUT_EXPIRED) break;
  }
  if (r != XR_SUCCESS) {  // a timed-out image must not be released (spec); give up
    snprintf(why, why_len, "xrWaitSwapchainImage(eye %d): %s", eye, rs(r));
    return false;
  }
  EyeTarget t{eye, s.images[idx].image, s.width, s.height, g.format, view};
  draw(t, user);
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  r = g_fn.xrReleaseSwapchainImage(s.handle, &ri);
  if (XR_FAILED(r)) {
    snprintf(why, why_len, "xrReleaseSwapchainImage(eye %d): %s", eye, rs(r));
    return false;
  }
  return true;
}

void run_frame(DrawFn draw, void *user, FrameInfo *out) {
  XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
  XrFrameState fs{XR_TYPE_FRAME_STATE};
  int64_t t0 = now_ns();
  XrResult r = g_fn.xrWaitFrame(g.session, &fwi, &fs);
  int64_t t1 = now_ns();
  out->wait_ns = t1 - t0;
  out->wait_return_ns = t1;
  if (XR_FAILED(r)) return disable("xrWaitFrame: %s", rs(r));
  out->predicted_period_ns = fs.predictedDisplayPeriod;
  out->should_render = fs.shouldRender == XR_TRUE;

  XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
  r = g_fn.xrBeginFrame(g.session, &fbi);  // XR_FRAME_DISCARDED is a success code: carry on
  if (XR_FAILED(r)) return disable("xrBeginFrame: %s", rs(r));

  // From here on the frame is begun: every path goes through xrEndFrame, with 0 layers on a failure.
  XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                            {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
  XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  const XrCompositionLayerBaseHeader *layers[1] = {reinterpret_cast<const XrCompositionLayerBaseHeader *>(&layer)};
  uint32_t layer_count = 0;
  char why[256] = "";
  bool failed = false;

  if (out->should_render) {
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = kViewConfig;
    li.displayTime = fs.predictedDisplayTime;
    li.space = g.space;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t nv = 0;
    r = g_fn.xrLocateViews(g.session, &li, &vs, 2, &nv, views);
    if (XR_FAILED(r)) {
      snprintf(why, sizeof why, "xrLocateViews: %s", rs(r));
      failed = true;
    }
    bool tracked = !failed && nv == 2 && (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) &&
                   (vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT);
    if (tracked) {
      for (int eye = 0; eye < 2 && !failed; eye++) {
        if (!render_eye(eye, views[eye], draw, user, why, sizeof why)) {
          failed = true;
          break;
        }
        pv[eye].pose = views[eye].pose;
        pv[eye].fov = views[eye].fov;
        pv[eye].subImage.swapchain = g.sc[eye].handle;
        pv[eye].subImage.imageRect.offset = {0, 0};
        pv[eye].subImage.imageRect.extent = {g.sc[eye].width, g.sc[eye].height};
        pv[eye].subImage.imageArrayIndex = 0;
      }
      if (!failed) {
        layer.space = g.space;
        layer.viewCount = 2;
        layer.views = pv;
        layer_count = 1;
      }
    }
  }

  XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
  fei.displayTime = fs.predictedDisplayTime;
  fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
  fei.layerCount = layer_count;  // 0 when shouldRender is false, tracking is not valid, or a call failed
  fei.layers = layer_count ? layers : nullptr;
  r = g_fn.xrEndFrame(g.session, &fei);
  if (failed) {
    if (XR_FAILED(r)) LOGW("xr: xrEndFrame (0 layers) after the failure below also failed: %s", rs(r));
    return disable("%s", why);
  }
  if (XR_FAILED(r)) return disable("xrEndFrame: %s", rs(r));
  out->frame_done = true;
  out->layer_submitted = layer_count == 1;
  out->xr_work_ns = now_ns() - t1;
  g.frames++;
  if (out->layer_submitted && !g.first_layer_logged) {
    g.first_layer_logged = true;
    LOGI("xr: first projection layer submitted (frame %llu, %dx%d per eye)", static_cast<unsigned long long>(g.frames),
         g.sc[0].width, g.sc[0].height);
  }
}

}  // namespace

void start_instance_thread() {
  int expected = kIdle;
  if (!g.phase.compare_exchange_strong(expected, kInstanceStarting)) return;
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  int e = pthread_create(
      &t, &attr,
      [](void *) -> void * {
        pthread_setname_np(pthread_self(), "zomg-xr");
        instance_thread_body();
        return nullptr;
      },
      nullptr);
  pthread_attr_destroy(&attr);
  if (e != 0) {
    LOGE("xr: disabled: could not start the zomg-xr thread (%d)", e);
    g.phase.store(kDisabled, std::memory_order_release);
  }
}

bool xr_finished() {
  int ph = g.phase.load(std::memory_order_acquire);
  return ph == kDisabled || ph == kStopped;
}

void render_thread_tick(EGLDisplay dpy, EGLSurface surf, DrawFn draw, ReleaseFn release, void *user,
                        FrameInfo *out) {
  int ph = g.phase.load(std::memory_order_acquire);
  if (ph != kInstanceReady && ph != kSessionCreated) return;  // no XR or EGL call has been made
  // Unity's binding, saved before any runtime call and checked on every exit below (the guard), including
  // the create_session-failed and context-changed returns: Unity's own swap must run with the binding it had.
  // Cheap: three eglGetCurrent* calls when nothing changed.
  EglBinding eb;
  eb.save();
  struct RestoreOnExit {
    const EglBinding &eb;
    ~RestoreOnExit() {
      if (eb.ensure("the XR tick")) return;
      if (!xr_finished()) {
        disable_leak("could not restore Unity's EGL binding after the XR tick (egl error 0x%x)", eglGetError());
      } else {
        LOGE("xr: could not restore Unity's EGL binding after XR teardown (egl error 0x%x)", eglGetError());
      }
    }
  } restore{eb};

  if (ph == kInstanceReady) {
    g.release = release;
    g.release_user = user;
    if (!create_session(dpy, surf)) return;
    ph = kSessionCreated;
  }
  // Unity can recreate its context (e.g. after a pause); our session and swapchains are bound to the old
  // one, which may no longer exist. Leak rather than destroy them in Unity's new context.
  EGLContext cur = eglGetCurrentContext();
  if (cur != g.ctx) return disable_leak("Unity's EGL context changed (%p -> %p)", g.ctx, cur);
  int64_t t0 = now_ns();
  bool go = pump_events();
  int64_t ev_ns = now_ns() - t0;
  if (go && g.running) {  // not running: IDLE/READY before begin, or STOPPING: no frame
    run_frame(draw, user, out);
    out->xr_work_ns += ev_ns;
  }
}

// ---- Split frame API (route A) -----------------------------------------------------------------------
// The same objects and rules as render_thread_tick, cut at the point where Unity renders: begin (wait, begin,
// locate, acquire) in the display provider's PopulateNextFrameDesc, end (release, xrEndFrame) in its
// SubmitCurrentFrame. Prototype B's tick is untouched.
namespace {

// Unity's binding, saved on entry and restored on every return (as render_thread_tick does).
struct SplitGuard {
  EglBinding eb;
  SplitGuard() { eb.save(); }
  ~SplitGuard() {
    if (eb.ensure("an XR call (route A)")) return;
    if (!xr_finished()) {
      disable_leak("could not restore Unity's EGL binding after an XR call (egl error 0x%x)", eglGetError());
    } else {
      LOGE("xr: could not restore Unity's EGL binding after XR teardown (egl error 0x%x)", eglGetError());
    }
  }
};

// Releases a waited image. Returns false and fills `why` on failure.
bool release_image(int eye, char *why, size_t why_len) {
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  XrResult r = g_fn.xrReleaseSwapchainImage(g.sc[eye].handle, &ri);
  if (XR_FAILED(r)) {
    snprintf(why, why_len, "xrReleaseSwapchainImage(eye %d): %s", eye, rs(r));
    return false;
  }
  return true;
}

// Acquire + wait. On a failure the image is not usable; a timed-out image must not be released (spec).
bool acquire_image(int eye, uint32_t *idx, char *why, size_t why_len) {
  Swapchain &s = g.sc[eye];
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  XrResult r = g_fn.xrAcquireSwapchainImage(s.handle, &ai, idx);
  if (XR_FAILED(r) || *idx >= s.images.size()) {
    snprintf(why, why_len, "xrAcquireSwapchainImage(eye %d): %s idx=%u", eye, rs(r), *idx);
    return false;
  }
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = kImageWaitTimeout;
  for (int a = 0; a < kImageWaitAttempts; a++) {
    r = g_fn.xrWaitSwapchainImage(s.handle, &wi);
    if (r != XR_TIMEOUT_EXPIRED) break;
  }
  if (r != XR_SUCCESS) {
    snprintf(why, why_len, "xrWaitSwapchainImage(eye %d): %s", eye, rs(r));
    return false;
  }
  return true;
}

// Ends an open frame. Caller holds a SplitGuard and has checked the context.
bool end_frame_locked(SplitFrame *f, bool submit_layer) {
  f->open = false;
  char why[256] = "";
  bool failed = false;
  for (int eye = 0; eye < 2; eye++) {
    if (f->ready[eye] && !release_image(eye, why, sizeof why)) failed = true;
  }
  XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                            {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
  XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  // Passthrough first: layers are composited in array order, so it sits under the projection layer (Meta: "submit a
  // passthrough layer before the application's projection layer"). It carries no image, hence no space.
  XrCompositionLayerPassthroughFB pt_layer{XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};
  const XrCompositionLayerBaseHeader *layers[2] = {};
  uint32_t n_layers = 0;
  const bool pt = !failed && g.pt_layer != XR_NULL_HANDLE && passthrough_active();
  if (pt) {
    pt_layer.flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    pt_layer.space = XR_NULL_HANDLE;
    pt_layer.layerHandle = g.pt_layer;
    layers[n_layers++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&pt_layer);
  }
  uint32_t layer_count = 0;  // projection layers (0 or 1)
  if (submit_layer && !failed && f->ready[0] && f->ready[1]) {
    for (int eye = 0; eye < 2; eye++) {
      pv[eye].pose = f->views[eye].pose;
      pv[eye].fov = f->views[eye].fov;
      pv[eye].subImage.swapchain = g.sc[eye].handle;
      pv[eye].subImage.imageRect.offset = {0, 0};
      pv[eye].subImage.imageRect.extent = {g.sc[eye].width, g.sc[eye].height};
      pv[eye].subImage.imageArrayIndex = 0;
    }
    layer.space = g.space;
    layer.viewCount = 2;
    layer.views = pv;
    // Spec: without SOURCE_ALPHA the layer's alpha is ignored (treated as 1). Without UNPREMULTIPLIED the colour is
    // taken as premultiplied: Unity's blending onto an alpha-0 clear yields premultiplied colour, and route A's colour
    // key leaves RGB untouched where it lowers alpha (near-black pixels), so premultiplied is the right reading.
    if (pt) layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    layers[n_layers++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&layer);
    layer_count = 1;
  }
  f->ready[0] = f->ready[1] = false;
  XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
  fei.displayTime = f->display_time;
  // Meta's runtime requires OPAQUE here even with passthrough: the passthrough layer does the blending.
  fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
  fei.layerCount = n_layers;
  fei.layers = n_layers ? layers : nullptr;
  XrResult r = g_fn.xrEndFrame(g.session, &fei);
  if (failed) {
    if (XR_FAILED(r)) LOGW("xr: xrEndFrame after the failure below also failed: %s", rs(r));
    disable("%s", why);
    return false;
  }
  if (XR_FAILED(r)) {
    disable("xrEndFrame: %s", rs(r));
    return false;
  }
  g.frames++;
  if (layer_count == 1 && !g.first_layer_logged) {
    g.first_layer_logged = true;
    LOGI("xr: first projection layer submitted (route A, frame %llu, %dx%d per eye%s)",
         static_cast<unsigned long long>(g.frames), g.sc[0].width, g.sc[0].height,
         pt ? ", over the passthrough layer, alpha-blended" : ", opaque");
  }
  return layer_count == 1;
}

}  // namespace

bool split_ensure_session(bool *not_yet, ReleaseFn before_teardown, void *user) {
  *not_yet = false;
  int ph = g.phase.load(std::memory_order_acquire);
  if (ph == kSessionCreated) return true;
  if (ph != kInstanceReady) {
    *not_yet = ph == kIdle || ph == kInstanceStarting;
    return false;
  }
  SplitGuard guard;
  // destroy_session_objects() calls g.release before it destroys the swapchains, and only on a safe teardown.
  g.release = before_teardown;
  g.release_user = user;
  return create_session(eglGetCurrentDisplay(), eglGetCurrentSurface(EGL_DRAW));
}

bool split_disable(const char *reason) {
  int ph = g.phase.load(std::memory_order_acquire);
  if (ph == kDisabled || ph == kStopped) return true;
  if (ph != kInstanceReady && ph != kSessionCreated) return false;  // the instance thread still owns g
  SplitGuard guard;
  if (ph == kSessionCreated && eglGetCurrentContext() != g.ctx) {
    disable_leak("%s (and Unity's EGL context changed: %p -> %p)", reason, g.ctx, eglGetCurrentContext());
  } else {
    disable("%s", reason);  // kInstanceReady: no session objects, only the instance is destroyed
  }
  return true;
}

bool split_reset_session(const char *reason) {
  int ph = g.phase.load(std::memory_order_acquire);
  // No session yet (instance still starting, or ready): nothing to reset; never touch g while the instance thread owns it.
  if (ph == kIdle || ph == kInstanceStarting || ph == kInstanceReady) return true;
  if (ph != kSessionCreated) return false;  // finished, or the instance thread still owns g
  SplitGuard guard;
  if (!session_ctx_current()) {
    disable_leak("%s: cannot reset the session, Unity's EGL context is not the session's (%p -> %p)", reason, g.ctx,
                 eglGetCurrentContext());
    return false;
  }
  LOGI("xr: resetting the session (%s): state %s, running=%d, frames=%llu; destroying the session, swapchains, space "
       "and passthrough, keeping the instance",
       reason, state_name(g.sstate), g.running ? 1 : 0, static_cast<unsigned long long>(g.frames));
  destroy_session_objects();  // g.release (route A's before_teardown) first; xrEndSession only if still running
  g.dpy = EGL_NO_DISPLAY;
  g.ctx = EGL_NO_CONTEXT;
  g.sstate = XR_SESSION_STATE_UNKNOWN;
  g.format = 0;
  g.first_layer_logged = false;
  g.resets++;
  // The instance stays ready: the next split_ensure_session creates a new session with the then-current context.
  g.phase.store(kInstanceReady, std::memory_order_release);
  LOGI("xr: session reset #%u done; a new session is created on the next frame after Start", g.resets);
  return true;
}

bool split_context_current() {
  return g.phase.load(std::memory_order_acquire) == kSessionCreated && session_ctx_current();
}

uint32_t split_session_ends() { return g.ends; }

PacingInfo split_pacing_info() {
  PacingInfo p;
  p.level = g_perf_level.load();
  if (g.phase.load(std::memory_order_acquire) != kSessionCreated) return p;
  p.perf_ext = g.perf_ext;
  p.cpu_result = g.cpu_result;
  p.gpu_result = g.gpu_result;
  p.perf_events = g.perf_events;
  p.cpu_notif = g.cpu_notif;
  p.gpu_notif = g.gpu_notif;
  p.sessions = g.sessions;
  if (g_fn.xrGetDisplayRefreshRateFB && g.session != XR_NULL_HANDLE) {
    float hz = 0;
    if (XR_SUCCEEDED(g_fn.xrGetDisplayRefreshRateFB(g.session, &hz))) p.refresh_hz = hz;
  }
  return p;
}

bool swapchain_info(int eye, SwapchainInfo *out) {
  if (eye < 0 || eye > 1 || g.phase.load(std::memory_order_acquire) != kSessionCreated) return false;
  const Swapchain &s = g.sc[eye];
  *out = SwapchainInfo{s.width, s.height, g.format, static_cast<uint32_t>(s.images.size()), s.images.data()};
  return true;
}

bool split_frame_begin(SplitFrame *f) {
  *f = SplitFrame{};
  if (g.phase.load(std::memory_order_acquire) != kSessionCreated) return false;
  SplitGuard guard;
  EGLContext cur = eglGetCurrentContext();
  if (cur != g.ctx) {
    disable_leak("Unity's EGL context changed (%p -> %p)", g.ctx, cur);
    return false;
  }
  if (!pump_events() || !g.running) return false;

  XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
  XrFrameState fs{XR_TYPE_FRAME_STATE};
  int64_t t0 = now_ns();
  XrResult r = g_fn.xrWaitFrame(g.session, &fwi, &fs);
  f->wait_return_ns = now_ns();
  f->wait_ns = f->wait_return_ns - t0;
  if (XR_FAILED(r)) {
    disable("xrWaitFrame: %s", rs(r));
    return false;
  }
  f->predicted_period_ns = fs.predictedDisplayPeriod;
  f->display_time = fs.predictedDisplayTime;
  f->should_render = fs.shouldRender == XR_TRUE;
  XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
  r = g_fn.xrBeginFrame(g.session, &fbi);  // XR_FRAME_DISCARDED is a success code
  if (XR_FAILED(r)) {
    disable("xrBeginFrame: %s", rs(r));
    return false;
  }
  f->open = true;
  if (!f->should_render) return true;

  XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
  li.viewConfigurationType = kViewConfig;
  li.displayTime = fs.predictedDisplayTime;
  li.space = g.space;
  XrViewState vs{XR_TYPE_VIEW_STATE};
  uint32_t nv = 0;
  r = g_fn.xrLocateViews(g.session, &li, &vs, 2, &nv, f->views);
  char why[256] = "";
  bool failed = false;
  if (XR_FAILED(r)) {
    snprintf(why, sizeof why, "xrLocateViews: %s", rs(r));
    failed = true;
  }
  f->tracked = !failed && nv == 2 && (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) &&
               (vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT);
  for (int eye = 0; eye < 2 && f->tracked && !failed; eye++) {
    if (acquire_image(eye, &f->idx[eye], why, sizeof why)) {
      f->ready[eye] = true;
    } else {
      failed = true;
    }
  }
  if (failed) {
    // Log the root cause first: if ending the frame fails too, end_frame_locked disables XR with its own reason.
    LOGE("xr: route A frame failed: %s; ending the frame with no layers", why);
    end_frame_locked(f, false);  // releases what was waited, ends with 0 layers
    if (!xr_finished()) disable("%s", why);
    return false;
  }
  return true;
}

bool split_frame_end(SplitFrame *f, bool submit_layer) {
  if (!f->open) return false;
  SplitGuard guard;
  EGLContext cur = eglGetCurrentContext();
  if (cur != g.ctx) {
    f->open = false;
    disable_leak("Unity's EGL context changed (%p -> %p)", g.ctx, cur);
    return false;
  }
  return end_frame_locked(f, submit_layer);
}

}  // namespace zomg::xr
