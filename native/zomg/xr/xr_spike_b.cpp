// Prototype B entry: the debug.zomg.xr gate, the eglSwapBuffers hook, the per-eye test pattern and the
// 5 s frame-pacing summary.
//
// The hook runs on every thread that calls eglSwapBuffers. Only the first thread named UnityGfx* to swap
// (Unity's GLES render thread, gfx-threading-mode=4) drives XR; that thread id is latched, and every other
// caller (HWUI's RenderThread, or a second UnityGfx* thread) is counted and forwarded untouched.
#include "xr.h"

#include <GLES3/gl3.h>
#include <pthread.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "../log.h"
#include "shadowhook.h"
#include "xr_internal.h"

namespace zomg::xr {

std::atomic<uint64_t> g_unity_swaps{0};
std::atomic<uint64_t> g_other_swaps{0};

namespace {

Mode g_mode = Mode::Off;
bool g_orig_swap_on = true;
bool g_swap_hooked = false;  // the eglSwapBuffers hook is installed or pending (set in early_init)

using SwapFn = EGLBoolean (*)(EGLDisplay, EGLSurface);
void *g_orig_swap = nullptr;

// ---- Thread classification (cached per thread) and a census of callers (first 8 distinct threads).
enum : int8_t { kUnknown = 0, kUnityGfx = 1, kOther = 2 };
thread_local int8_t t_kind = kUnknown;
std::atomic<int> g_census{0};
std::atomic<pid_t> g_unity_tid{0};  // the first UnityGfx* thread to swap; the only one that drives XR

int8_t classify_thread() {
  char name[32] = {};
  pthread_getname_np(pthread_self(), name, sizeof name);
  const pid_t tid = gettid();
  int8_t k = kOther;
  const char *why = "(not Unity's: pass-through)";
  if (strncmp(name, "UnityGfx", 8) == 0) {
    pid_t expected = 0;
    if (g_unity_tid.compare_exchange_strong(expected, tid, std::memory_order_acq_rel)) {
      k = kUnityGfx;
      why = "(Unity render thread: drives XR)";
    } else {
      why = "(a second UnityGfx thread: pass-through)";
      LOGW("xr: eglSwapBuffers from UnityGfx thread tid=%d, but tid=%d already drives XR; treated as other", tid,
           expected);
    }
  }
  if (g_census.fetch_add(1, std::memory_order_relaxed) < 8) {
    LOGI("xr: eglSwapBuffers caller tid=%d name='%s' %s", tid, name, why);
  }
  if (k == kUnityGfx) {  // render-thread side of the graphics API check; Unity's context is current here
    const auto *ver = reinterpret_cast<const char *>(glGetString(GL_VERSION));
    LOGI("xr: graphics: Unity renders with GLES through EGL (render thread tid=%d, context '%s')", tid,
         ver ? ver : "?");
  }
  return k;
}

// Log-only watchdog for the other case: Unity on Vulkan never calls eglSwapBuffers on a UnityGfx thread,
// so the hook alone can't say so. One short-lived thread, no JNI, no GL.
constexpr unsigned kGraphicsCheckSecs = 20;

void start_graphics_watchdog() {
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  int e = pthread_create(
      &t, &attr,
      [](void *) -> void * {
        pthread_setname_np(pthread_self(), "zomg-xr-wd");
        sleep(kGraphicsCheckSecs);
        uint64_t unity = g_unity_swaps.load(std::memory_order_relaxed);
        uint64_t other = g_other_swaps.load(std::memory_order_relaxed);
        if (!g_swap_hooked) {
          LOGW("xr: graphics check skipped: the eglSwapBuffers hook is not installed");
        } else if (unity == 0) {
          const EglSurfaceCounts c = egl_surface_counts();
          if (c.unity_calls > 0) {
            // libunity asked EGL for a window surface, so it is on GLES; it just never presented a frame.
            LOGW("xr: graphics check: Unity is on GLES (%llu eglCreateWindowSurface from libunity, %llu failed, "
                 "%llu pbuffer stand-ins) but never swapped in %u s (other swaps=%llu). Its player loop is "
                 "probably paused: activity stopped, screen off or headset doffed. Look for 'App backgrounded' "
                 "and 'Timeout (2000 ms) while trying to pause the Unity Engine'%s",
                 static_cast<unsigned long long>(c.unity_calls), static_cast<unsigned long long>(c.unity_failed),
                 static_cast<unsigned long long>(c.substituted), kGraphicsCheckSecs,
                 static_cast<unsigned long long>(other),
                 mode() == Mode::RouteA  ? ". Route A: expected once Unity's XR display runs with "
                                           "skipPresentToMainScreen; see the xr-a: lines"
                 : mode() != Mode::Probe ? "; no OpenXR session can be created"
                                         : "");
          } else {
            LOGW("xr: no UnityGfx eglSwapBuffers after %u s (other swaps=%llu) and no eglCreateWindowSurface from "
                 "libunity (pbuffer hook %s); Unity is probably on Vulkan (launch with -e unity -force-gles)%s",
                 kGraphicsCheckSecs, static_cast<unsigned long long>(other), pbuffer_mode_name(),
                 mode() != Mode::Probe ? "; no OpenXR session can be created" : "");
          }
        } else {
          LOGI("xr: graphics check: %llu UnityGfx eglSwapBuffers in the first %u s (GLES)",
               static_cast<unsigned long long>(unity), kGraphicsCheckSecs);
        }
        return nullptr;
      },
      nullptr);
  pthread_attr_destroy(&attr);
  if (e != 0) LOGW("xr: could not start the graphics watchdog thread (%d); continuing without it", e);
}

bool g_menu_hook = false;  // some MainMenu::Update hook calls on_menu_update() (set before on_il2cpp_ready)

// ---- Stats: render thread only. One summary every 5 s.
constexpr int64_t kWindowNs = 5'000'000'000LL;
constexpr int kMaxSamples = 1024;

struct Series {
  float v[kMaxSamples];
  int n = 0;
  double sum = 0;
  float max = 0;
  void add(float x) {
    if (n < kMaxSamples) v[n++] = x;
    sum += x;
    max = std::max(max, x);
  }
  float mean(uint64_t count) const { return count ? static_cast<float>(sum / static_cast<double>(count)) : 0.f; }
  float p95() {
    if (n == 0) return 0;
    int k = std::min(n - 1, static_cast<int>(std::ceil(0.95 * n)) - 1);
    std::nth_element(v, v + k, v + n);
    return v[k];
  }
  void reset() { n = 0, sum = 0, max = 0; }
};

struct Stats {
  int64_t window_start = 0;
  uint64_t swaps = 0, other_at_start = 0;
  uint64_t frames = 0, should_render = 0, layers = 0;
  int64_t last_wait_return = 0;
  float period_ms = 0;
  uint64_t wait_n = 0, interval_n = 0, work_n = 0;
  Series wait, interval, orig, work;
};
Stats s;

void log_stats(int64_t now) {
  double secs = static_cast<double>(now - s.window_start) / 1e9;
  uint64_t other = g_other_swaps.load(std::memory_order_relaxed);
  LOGI("xr: stats %.1fs: unity swaps=%llu (%.1f/s) other swaps=%llu | origSwap mean=%.2f max=%.2f ms%s | "
       "xr frames=%llu shouldRender=%llu/%llu layers=%llu | waitFrame block mean=%.2f p95=%.2f ms, "
       "interval mean=%.2f p95=%.2f ms, predicted period=%.2f ms | xr work mean=%.2f max=%.2f ms%s",
       secs, static_cast<unsigned long long>(s.swaps), static_cast<double>(s.swaps) / secs,
       static_cast<unsigned long long>(other - s.other_at_start), static_cast<double>(s.orig.mean(s.swaps)),
       static_cast<double>(s.orig.max), g_orig_swap_on ? "" : " (origswap=0: skipped on XR frames)",
       static_cast<unsigned long long>(s.frames), static_cast<unsigned long long>(s.should_render),
       static_cast<unsigned long long>(s.frames), static_cast<unsigned long long>(s.layers),
       static_cast<double>(s.wait.mean(s.wait_n)), static_cast<double>(s.wait.p95()),
       static_cast<double>(s.interval.mean(s.interval_n)), static_cast<double>(s.interval.p95()),
       static_cast<double>(s.period_ms), static_cast<double>(s.work.mean(s.work_n)),
       static_cast<double>(s.work.max),
       g_mode == Mode::Probe     ? " [probe mode: no OpenXR]"
       : g_mode == Mode::RouteA  ? " [route A: OpenXR frames come from Unity's XR display, see xr-a: lines]"
       : (xr_finished() ? " [xr off]" : ""));
  s.window_start = now;
  s.swaps = s.frames = s.should_render = s.layers = 0;
  s.wait_n = s.interval_n = s.work_n = 0;
  s.other_at_start = other;
  s.wait.reset(), s.interval.reset(), s.orig.reset(), s.work.reset();
}

void record(const FrameInfo &fi, int64_t orig_ns) {
  int64_t now = now_ns();
  if (s.window_start == 0) {
    s.window_start = now;
    s.other_at_start = g_other_swaps.load(std::memory_order_relaxed);
  }
  s.swaps++;
  s.orig.add(static_cast<float>(orig_ns) / 1e6f);
  if (fi.frame_done) {
    s.frames++;
    if (fi.should_render) s.should_render++;
    if (fi.layer_submitted) s.layers++;
    s.wait.add(static_cast<float>(fi.wait_ns) / 1e6f);
    s.wait_n++;
    if (s.last_wait_return != 0) {
      s.interval.add(static_cast<float>(fi.wait_return_ns - s.last_wait_return) / 1e6f);
      s.interval_n++;
    }
    s.last_wait_return = fi.wait_return_ns;
    s.period_ms = static_cast<float>(fi.predicted_period_ns) / 1e6f;
    s.work.add(static_cast<float>(fi.xr_work_ns) / 1e6f);
    s.work_n++;
  }
  if (now - s.window_start >= kWindowNs) log_stats(now);
}

// ---- Test pattern. Left eye red, right eye blue, and a white square (10 cm at 1 m) on a world point 1 m
// ahead of the head pose at the first tracked frame. If the square stays put while the head moves, poses,
// fov and the projection layer agree.
struct Vec3 {
  float x, y, z;
};
Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
// Rotates v by unit quaternion q.
Vec3 rotate(XrQuaternionf q, Vec3 v) {
  Vec3 u{q.x, q.y, q.z};
  Vec3 t = cross(u, v);
  t = {2 * t.x, 2 * t.y, 2 * t.z};
  Vec3 c = cross(u, t);
  return {v.x + q.w * t.x + c.x, v.y + q.w * t.y + c.y, v.z + q.w * t.z + c.z};
}

struct Pattern {
  bool anchored = false;
  Vec3 target{0, 0, -1};
  GLuint fbo = 0;
  bool fbo_checked = false;
  bool square_logged = false;
};
Pattern g_pat;

// Every GL state the pattern touches, saved and restored around each eye.
struct GlState {
  GLint draw_fbo = 0, read_fbo = 0;
  GLint viewport[4] = {}, scissor_box[4] = {};
  GLboolean scissor = GL_FALSE, discard = GL_FALSE;
  GLfloat clear[4] = {};
  GLboolean mask[4] = {};
  void save() {
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glGetIntegerv(GL_SCISSOR_BOX, scissor_box);
    scissor = glIsEnabled(GL_SCISSOR_TEST);
    discard = glIsEnabled(GL_RASTERIZER_DISCARD);  // glClear honours rasterizer discard
    glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
  }
  void restore() const {
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw_fbo));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(read_fbo));
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    glScissor(scissor_box[0], scissor_box[1], scissor_box[2], scissor_box[3]);
    scissor ? glEnable(GL_SCISSOR_TEST) : glDisable(GL_SCISSOR_TEST);
    discard ? glEnable(GL_RASTERIZER_DISCARD) : glDisable(GL_RASTERIZER_DISCARD);
    glClearColor(clear[0], clear[1], clear[2], clear[3]);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
  }
};

// ReleaseFn: only called with the session's context current (the one the FBO was created in).
void release_pattern(void *) {
  if (g_pat.fbo != 0) {
    glDeleteFramebuffers(1, &g_pat.fbo);
    LOGD("xr: test pattern FBO %u deleted", g_pat.fbo);
  }
  g_pat.fbo = 0;
  g_pat.fbo_checked = false;
}

void draw_eye(const EyeTarget &t, void *) {
  if (!g_pat.anchored) {  // first tracked frame: 1 m ahead of this eye's pose, level with it
    Vec3 p{t.view.pose.position.x, t.view.pose.position.y, t.view.pose.position.z};
    Vec3 f = rotate(t.view.pose.orientation, {0, 0, -1});
    float len = std::sqrt(f.x * f.x + f.z * f.z);
    if (len < 1e-3f) f = {0, 0, -1}, len = 1;  // looking straight up or down: use LOCAL forward
    g_pat.target = {p.x + f.x / len, p.y, p.z + f.z / len};
    g_pat.anchored = true;
    LOGI("xr: square anchored at LOCAL (%.2f, %.2f, %.2f)", static_cast<double>(g_pat.target.x),
         static_cast<double>(g_pat.target.y), static_cast<double>(g_pat.target.z));
  }
  GlState st;
  st.save();
  if (g_pat.fbo == 0) glGenFramebuffers(1, &g_pat.fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, g_pat.fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.gl_image, 0);
  if (!g_pat.fbo_checked) {
    g_pat.fbo_checked = true;
    GLenum fs = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (fs != GL_FRAMEBUFFER_COMPLETE) LOGW("xr: eye framebuffer incomplete (0x%x)", fs);
  }
  glDisable(GL_RASTERIZER_DISCARD);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glViewport(0, 0, t.width, t.height);
  glDisable(GL_SCISSOR_TEST);
  if (t.eye == 0) {
    glClearColor(1, 0, 0, 1);
  } else {
    glClearColor(0, 0, 1, 1);
  }
  glClear(GL_COLOR_BUFFER_BIT);

  // Project the anchor into this eye (OpenXR GL images: origin bottom-left).
  XrQuaternionf inv = t.view.pose.orientation;
  inv.x = -inv.x, inv.y = -inv.y, inv.z = -inv.z;
  Vec3 d = rotate(inv, sub(g_pat.target, {t.view.pose.position.x, t.view.pose.position.y, t.view.pose.position.z}));
  if (d.z < -0.05f) {
    float tl = std::tan(t.view.fov.angleLeft), tr = std::tan(t.view.fov.angleRight);
    float td = std::tan(t.view.fov.angleDown), tu = std::tan(t.view.fov.angleUp);
    float u = (d.x / -d.z - tl) / (tr - tl), v = (d.y / -d.z - td) / (tu - td);
    float half_px = 0.05f / -d.z / (tr - tl) * static_cast<float>(t.width);
    int x0 = static_cast<int>(u * static_cast<float>(t.width) - half_px);
    int y0 = static_cast<int>(v * static_cast<float>(t.height) - half_px);
    int sz = std::max(1, static_cast<int>(2 * half_px));
    if (!g_pat.square_logged) {
      g_pat.square_logged = true;
      LOGI("xr: square in eye %d at px (%d, %d) size %d of %dx%d", t.eye, x0, y0, sz, t.width, t.height);
    }
    glEnable(GL_SCISSOR_TEST);
    glScissor(x0, y0, sz, sz);  // GL clips a scissor box that is partly off the image
    glClearColor(1, 1, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
  }
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);  // don't hold runtime images
  st.restore();
}

// ---- First Unity swap: what Unity renders into, and at what size. Render thread only, once.
bool s_first_swap_logged = false;

void log_first_swap(EGLDisplay dpy, EGLSurface surf, bool pbuffer) {
  s_first_swap_logged = true;
  EGLint w = -1, h = -1;
  eglQuerySurface(dpy, surf, EGL_WIDTH, &w);
  eglQuerySurface(dpy, surf, EGL_HEIGHT, &h);
  GLint vp[4] = {-1, -1, -1, -1};
  glGetIntegerv(GL_VIEWPORT, vp);
  LOGI("xr: graphics: first Unity swap: surface %p is a %s, %dx%d; GL viewport (%d,%d) %dx%d; swap %s", surf,
       pbuffer ? "pbuffer stand-in" : "window surface", w, h, vp[0], vp[1], vp[2], vp[3],
       pbuffer ? "skipped (no-op)" : "forwarded");
}

// ---- The hook.
EGLBoolean hooked_swap(EGLDisplay dpy, EGLSurface surf) {
  auto orig = reinterpret_cast<SwapFn>(g_orig_swap);
  if (t_kind == kUnknown) t_kind = classify_thread();
  if (t_kind != kUnityGfx) {
    g_other_swaps.fetch_add(1, std::memory_order_relaxed);
    return orig(dpy, surf);
  }
  g_unity_swaps.fetch_add(1, std::memory_order_relaxed);
  const bool pbuffer = is_substitute_surface(surf);
  if (!s_first_swap_logged) log_first_swap(dpy, surf, pbuffer);
  FrameInfo fi;
  if (g_mode == Mode::Session && !xr_finished()) {
    render_thread_tick(dpy, surf, &draw_eye, &release_pattern, nullptr, &fi);
  }
  int64_t t0 = now_ns();
  EGLBoolean r = EGL_TRUE;
  // A pbuffer stand-in has nothing to present (EGL: swapping a pbuffer has no effect), so its swap is a
  // successful no-op. origswap=0 skips the game's swap only on calls that ran an XR frame; loading and
  // fallback swap as usual.
  if (!pbuffer && (g_orig_swap_on || !fi.frame_done)) r = orig(dpy, surf);
  record(fi, now_ns() - t0);
  return r;
}

std::string prop(const char *name) {
  char buf[PROP_VALUE_MAX] = {};
  __system_property_get(name, buf);
  return buf;
}

}  // namespace

Mode mode() { return g_mode; }
bool call_orig_swap() { return g_orig_swap_on; }

void early_init() {
  std::string v = prop("debug.zomg.xr");
  if (v == "1") {
    g_mode = Mode::Session;
  } else if (v == "probe") {
    g_mode = Mode::Probe;
  } else if (v == "a") {
#if ZOMG_XR_A
    g_mode = Mode::RouteA;
#else
    LOGW("xr: debug.zomg.xr=a, but route A is not compiled in (build with ZOMG_XR_A=ON); XR stays off");
    return;
#endif
  } else {
    if (!v.empty() && v != "0") LOGW("xr: unknown debug.zomg.xr='%s'; XR stays off (use 1, a or probe)", v.c_str());
    return;  // off: nothing installed, nothing else logged
  }
  g_orig_swap_on = prop("debug.zomg.xr.origswap") != "0";
  LOGI("xr: enabled: mode=%s origswap=%d (debug.zomg.xr='%s')",
       g_mode == Mode::Session ? "session" : g_mode == Mode::RouteA ? "route-a" : "probe", g_orig_swap_on ? 1 : 0,
       v.c_str());
  install_egl_surface_hooks();  // independent of the swap hook; logs its own outcome
  if ((g_mode == Mode::Session || g_mode == Mode::RouteA) && !capture_jni_early()) {
    LOGE("xr: disabled: no JavaVM; probes and swap stats only");
    g_mode = Mode::Probe;
  }
#if ZOMG_XR_A
  // Route A: the swap hook below only counts (Unity's XR display drives the frames); the provider is armed here.
  if (g_mode == Mode::RouteA) {
    force_gles_early();
    route_a_early_init();
  }
#endif
  // libEGL is already loaded (zygote preloads it for HWUI); if not, ShadowHook installs it on load.
  void *stub = shadowhook_hook_sym_name("libEGL.so", "eglSwapBuffers", reinterpret_cast<void *>(&hooked_swap),
                                        &g_orig_swap);
  int e = shadowhook_get_errno();
  if (stub == nullptr && e != SHADOWHOOK_ERRNO_PENDING) {
    if (g_mode == Mode::RouteA) {  // route A only uses the hook for swap counts
      LOGW("xr: hooking eglSwapBuffers failed: %s; route A continues without swap stats", shadowhook_to_errmsg(e));
      return;
    }
    LOGE("xr: disabled: hooking eglSwapBuffers failed: %s", shadowhook_to_errmsg(e));
    g_mode = Mode::Probe;  // the probes don't need the hook
    return;
  }
  g_swap_hooked = true;
  LOGI("xr: eglSwapBuffers hook %s", e == SHADOWHOOK_ERRNO_PENDING ? "pending (libEGL not loaded yet)" : "installed");
}

void note_menu_hook(bool installed) {
  if (installed) g_menu_hook = true;
}

void on_il2cpp_ready() {
  if (g_mode == Mode::Off) return;
  if (!g_menu_hook) {
    LOGW("xr-probe: no MainMenu::Update hook is installed (the self-test row and autoround's own hook are both "
         "absent or failed); the route-A probes won't run");
  }
  start_graphics_watchdog();
  if (g_mode == Mode::Session || g_mode == Mode::RouteA) start_instance_thread();
#if ZOMG_XR_A
  if (g_mode == Mode::RouteA) route_a_diag_install_hooks();  // inside the il2cpp_init hook; debug.zomg.xr.a.diag
#endif
}

void on_menu_update() {
  if (g_mode == Mode::Off) return;
  run_probes_once();
#if ZOMG_XR_A
  if (g_mode == Mode::RouteA) route_a_on_menu_update();
#endif
}

}  // namespace zomg::xr
