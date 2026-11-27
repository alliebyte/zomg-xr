// Pbuffer fallback for Unity's EGL window surface (M2.2, prototype B). Dev only, behind debug.zomg.xr.
//
// Unity's GLES backend (libunity.so imports eglCreateWindowSurface from libEGL directly) creates its window
// surface from the SurfaceView's ANativeWindow. If that window is unusable (abandoned BufferQueue, e.g.
// after the activity was stopped), the call fails and Unity has no surface to render to. For prototype B the
// window's contents are never shown anyway (the eyes come from our OpenXR swapchains), so a pbuffer of a
// fixed size can stand in for it.
//
// debug.zomg.xr.pbuffer (read once in early_init, only when debug.zomg.xr is 1 or probe):
//   'auto' (default): call the original; substitute a pbuffer only if it fails.
//   'on':  always give Unity a pbuffer instead of a window surface (falls back to the original on failure).
//   'off': no EGL surface hooks at all.
// debug.zomg.xr.pbuffer.size=WxH overrides the pbuffer size used when the window's own size is unreadable.
//
// Only calls whose return address is inside libunity.so are touched; HWUI, Swappy and the OpenXR runtime
// pass straight through. ShadowHook runs in UNIQUE mode (zomg.cpp), where the hooked entry branches straight
// to our function, so __builtin_return_address(0) is the real caller.
//
// EGL facts this relies on (EGL 1.5, Khronos man pages):
//  - eglCreatePbufferSurface needs a config whose EGL_SURFACE_TYPE has EGL_PBUFFER_BIT (else EGL_BAD_MATCH).
//  - eglSwapBuffers on a pbuffer "has no effect"; we skip the call entirely (xr_spike_b.cpp).
//  - eglQuerySurface(EGL_WIDTH/HEIGHT) and eglDestroySurface work on pbuffers unchanged, so neither needs
//    faking; we hook eglDestroySurface only to forget the handle before EGL can reuse it.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "../log.h"
#include "shadowhook.h"
#include "xr_internal.h"

namespace zomg::xr {

namespace {

enum class Pb { Off, Auto, On };
Pb g_pb = Pb::Off;
int32_t g_default_w = 1920, g_default_h = 1080;  // landscape, like the game's own userLandscape activity

using CreateWinFn = EGLSurface (*)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *);
using DestroyFn = EGLBoolean (*)(EGLDisplay, EGLSurface);
void *g_orig_create = nullptr;
void *g_orig_destroy = nullptr;

// Live substitute surfaces. Unity holds one window surface at a time, so a few slots are plenty; if they're
// ever full we stop substituting (and log it) rather than lose track of a handle.
constexpr int kSlots = 8;
std::atomic<EGLSurface> g_subs[kSlots];
std::atomic<int> g_live{0};

std::atomic<uint64_t> g_unity_calls{0}, g_unity_failed{0}, g_substituted{0};
std::atomic<const void *> g_unity_base{nullptr};  // libunity's load base once dladdr has seen it

const char *egl_err_name(EGLint e) {
  switch (e) {
    case EGL_SUCCESS: return "EGL_SUCCESS";
    case EGL_NOT_INITIALIZED: return "EGL_NOT_INITIALIZED";
    case EGL_BAD_ACCESS: return "EGL_BAD_ACCESS";
    case EGL_BAD_ALLOC: return "EGL_BAD_ALLOC";
    case EGL_BAD_ATTRIBUTE: return "EGL_BAD_ATTRIBUTE";
    case EGL_BAD_CONFIG: return "EGL_BAD_CONFIG";
    case EGL_BAD_CONTEXT: return "EGL_BAD_CONTEXT";
    case EGL_BAD_CURRENT_SURFACE: return "EGL_BAD_CURRENT_SURFACE";
    case EGL_BAD_DISPLAY: return "EGL_BAD_DISPLAY";
    case EGL_BAD_MATCH: return "EGL_BAD_MATCH";
    case EGL_BAD_NATIVE_PIXMAP: return "EGL_BAD_NATIVE_PIXMAP";
    case EGL_BAD_NATIVE_WINDOW: return "EGL_BAD_NATIVE_WINDOW";
    case EGL_BAD_PARAMETER: return "EGL_BAD_PARAMETER";
    case EGL_BAD_SURFACE: return "EGL_BAD_SURFACE";
    case EGL_CONTEXT_LOST: return "EGL_CONTEXT_LOST";
    default: return "EGL_?";
  }
}

bool from_libunity(const void *ret) {
  Dl_info info{};
  if (dladdr(ret, &info) == 0 || info.dli_fbase == nullptr) return false;
  if (info.dli_fbase == g_unity_base.load(std::memory_order_relaxed)) return true;
  if (info.dli_fname == nullptr) return false;
  const char *base = strrchr(info.dli_fname, '/');
  base = base ? base + 1 : info.dli_fname;
  if (strcmp(base, "libunity.so") != 0) return false;
  g_unity_base.store(info.dli_fbase, std::memory_order_relaxed);
  return true;
}

bool track(EGLSurface s) {
  for (auto &slot : g_subs) {
    EGLSurface expected = EGL_NO_SURFACE;
    if (slot.compare_exchange_strong(expected, s, std::memory_order_acq_rel)) {
      g_live.fetch_add(1, std::memory_order_release);
      return true;
    }
  }
  return false;
}

bool untrack(EGLSurface s) {
  for (auto &slot : g_subs) {
    EGLSurface expected = s;
    if (slot.compare_exchange_strong(expected, EGL_NO_SURFACE, std::memory_order_acq_rel)) {
      g_live.fetch_sub(1, std::memory_order_release);
      return true;
    }
  }
  return false;
}

// The colour space Unity asked for on the window (sRGB or linear), so the pbuffer matches it.
bool requested_colorspace(const EGLint *attrs, EGLint *out) {
  for (const EGLint *a = attrs; a != nullptr && a[0] != EGL_NONE; a += 2) {
    if (a[0] == EGL_GL_COLORSPACE_KHR) {
      *out = a[1];
      return true;
    }
  }
  return false;
}

// Creates the stand-in pbuffer. Every EGL call here resets the thread's EGL error; on failure the caller
// returns EGL_NO_SURFACE with whatever error the last call left (logged).
EGLSurface make_pbuffer(EGLDisplay dpy, EGLConfig cfg, EGLNativeWindowType win, const EGLint *attrs,
                        const char *why) {
  EGLint stype = 0;
  if (eglGetConfigAttrib(dpy, cfg, EGL_SURFACE_TYPE, &stype) != EGL_TRUE) {
    LOGW("xr: pbuffer: eglGetConfigAttrib(EGL_SURFACE_TYPE) failed (%s); not substituting",
         egl_err_name(eglGetError()));
    return EGL_NO_SURFACE;
  }
  if ((stype & EGL_PBUFFER_BIT) == 0) {
    LOGW("xr: pbuffer: Unity's config has no EGL_PBUFFER_BIT (surface type 0x%x); not substituting", stype);
    return EGL_NO_SURFACE;
  }
  int32_t w = -1, h = -1;
  const char *size_src = "window";
  if (win != nullptr) {
    w = ANativeWindow_getWidth(win);  // negative (an error code) when the BufferQueue is abandoned
    h = ANativeWindow_getHeight(win);
  }
  if (w <= 0 || h <= 0) {
    w = g_default_w;
    h = g_default_h;
    size_src = "default (window size unreadable)";
  }
  EGLint cs = 0;
  const bool has_cs = requested_colorspace(attrs, &cs);
  EGLint pa[] = {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE, EGL_NONE, EGL_NONE};
  if (has_cs) pa[4] = EGL_GL_COLORSPACE_KHR, pa[5] = cs;
  EGLSurface s = eglCreatePbufferSurface(dpy, cfg, pa);
  if (s == EGL_NO_SURFACE && has_cs) {
    LOGW("xr: pbuffer: with colorspace 0x%x failed (%s); retrying without it", cs, egl_err_name(eglGetError()));
    pa[4] = EGL_NONE;
    s = eglCreatePbufferSurface(dpy, cfg, pa);
  }
  if (s == EGL_NO_SURFACE) {
    LOGW("xr: pbuffer: eglCreatePbufferSurface %dx%d failed (%s); not substituting", w, h,
         egl_err_name(eglGetError()));
    return EGL_NO_SURFACE;
  }
  if (!track(s)) {
    LOGW("xr: pbuffer: %d substitute surfaces already live; destroying the new one, not substituting", kSlots);
    eglDestroySurface(dpy, s);  // our hook: not tracked, so it just forwards
    return EGL_NO_SURFACE;
  }
  g_substituted.fetch_add(1, std::memory_order_relaxed);
  char name[32] = {};
  pthread_getname_np(pthread_self(), name, sizeof name);
  LOGW("xr: %s; substituting pbuffer %dx%d (%s), surface %p, tid=%d '%s'", why, w, h, size_src, s, gettid(),
       name);
  return s;
}

EGLSurface hooked_create(EGLDisplay dpy, EGLConfig cfg, EGLNativeWindowType win, const EGLint *attrs) {
  auto orig = reinterpret_cast<CreateWinFn>(g_orig_create);
  if (!from_libunity(__builtin_return_address(0))) return orig(dpy, cfg, win, attrs);
  g_unity_calls.fetch_add(1, std::memory_order_relaxed);

  if (g_pb == Pb::On) {
    EGLSurface s = make_pbuffer(dpy, cfg, win, attrs, "eglCreateWindowSurface replaced (pbuffer=on)");
    if (s != EGL_NO_SURFACE) return s;
    LOGW("xr: pbuffer=on could not substitute; calling Unity's original eglCreateWindowSurface");
    return orig(dpy, cfg, win, attrs);
  }

  EGLSurface s = orig(dpy, cfg, win, attrs);
  if (s != EGL_NO_SURFACE) {
    EGLint w = 0, h = 0;
    eglQuerySurface(dpy, s, EGL_WIDTH, &w);
    eglQuerySurface(dpy, s, EGL_HEIGHT, &h);
    LOGI("xr: graphics: Unity created its EGL window surface %p (%dx%d) on tid=%d", s, w, h, gettid());
    return s;
  }
  const EGLint err = eglGetError();  // read it once: the log needs it, and the pbuffer calls would reset it
  g_unity_failed.fetch_add(1, std::memory_order_relaxed);
  char why[96];
  snprintf(why, sizeof why, "eglCreateWindowSurface failed (%s)", egl_err_name(err));
  EGLSurface p = make_pbuffer(dpy, cfg, win, attrs, why);
  if (p != EGL_NO_SURFACE) return p;
  // Unity now sees EGL_NO_SURFACE as before; its own error log may name the pbuffer attempt's error instead.
  LOGW("xr: %s and no pbuffer stand-in; Unity keeps its original failure", why);
  return EGL_NO_SURFACE;
}

EGLBoolean hooked_destroy(EGLDisplay dpy, EGLSurface surf) {
  auto orig = reinterpret_cast<DestroyFn>(g_orig_destroy);
  if (surf != EGL_NO_SURFACE && g_live.load(std::memory_order_acquire) > 0 && untrack(surf)) {
    LOGI("xr: pbuffer stand-in %p destroyed by tid=%d", surf, gettid());
  }
  return orig(dpy, surf);
}

std::string prop(const char *name) {
  char buf[PROP_VALUE_MAX] = {};
  __system_property_get(name, buf);
  return buf;
}

}  // namespace

bool is_substitute_surface(EGLSurface s) {
  if (s == EGL_NO_SURFACE || g_live.load(std::memory_order_acquire) == 0) return false;
  for (const auto &slot : g_subs)
    if (slot.load(std::memory_order_acquire) == s) return true;
  return false;
}

EglSurfaceCounts egl_surface_counts() {
  return {g_unity_calls.load(std::memory_order_relaxed), g_unity_failed.load(std::memory_order_relaxed),
          g_substituted.load(std::memory_order_relaxed)};
}

const char *pbuffer_mode_name() {
  switch (g_pb) {
    case Pb::Auto: return "auto";
    case Pb::On: return "on";
    default: return "off";
  }
}

void install_egl_surface_hooks() {
  const std::string v = prop("debug.zomg.xr.pbuffer");
  if (v.empty() || v == "auto") {
    g_pb = Pb::Auto;
  } else if (v == "on" || v == "1") {
    g_pb = Pb::On;
  } else if (v == "off" || v == "0") {
    LOGI("xr: pbuffer fallback off (debug.zomg.xr.pbuffer='%s'); Unity's EGL surfaces are untouched", v.c_str());
    return;
  } else {
    LOGW("xr: unknown debug.zomg.xr.pbuffer='%s' (use auto, on or off); using auto", v.c_str());
    g_pb = Pb::Auto;
  }
  const std::string sz = prop("debug.zomg.xr.pbuffer.size");
  if (!sz.empty()) {
    int w = 0, h = 0;
    if (sscanf(sz.c_str(), "%dx%d", &w, &h) == 2 && w >= 16 && h >= 16 && w <= 8192 && h <= 8192) {
      g_default_w = w, g_default_h = h;
    } else {
      LOGW("xr: bad debug.zomg.xr.pbuffer.size='%s' (want WxH, 16..8192); using %dx%d", sz.c_str(), g_default_w,
           g_default_h);
    }
  }
  // Destroy first: a substitute must never exist without the hook that forgets it.
  void *stub = shadowhook_hook_sym_name("libEGL.so", "eglDestroySurface", reinterpret_cast<void *>(&hooked_destroy),
                                        &g_orig_destroy);
  int e = shadowhook_get_errno();
  if (stub == nullptr && e != SHADOWHOOK_ERRNO_PENDING) {
    LOGE("xr: pbuffer fallback off: hooking eglDestroySurface failed: %s", shadowhook_to_errmsg(e));
    g_pb = Pb::Off;
    return;
  }
  stub = shadowhook_hook_sym_name("libEGL.so", "eglCreateWindowSurface", reinterpret_cast<void *>(&hooked_create),
                                  &g_orig_create);
  e = shadowhook_get_errno();
  if (stub == nullptr && e != SHADOWHOOK_ERRNO_PENDING) {
    // The destroy hook stays: it only forwards while nothing is tracked.
    LOGE("xr: pbuffer fallback off: hooking eglCreateWindowSurface failed: %s", shadowhook_to_errmsg(e));
    g_pb = Pb::Off;
    return;
  }
  LOGI("xr: pbuffer fallback %s (debug.zomg.xr.pbuffer='%s', default size %dx%d): eglCreateWindowSurface hook %s",
       pbuffer_mode_name(), v.c_str(), g_default_w, g_default_h,
       e == SHADOWHOOK_ERRNO_PENDING ? "pending (libEGL not loaded yet)" : "installed");
}

}  // namespace zomg::xr
