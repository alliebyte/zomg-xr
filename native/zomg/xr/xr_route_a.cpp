// Prototype A (M2.2): a Unity XR SDK display provider, backed by our OpenXR session, that lets Unity's own
// XRDisplaySubsystem (and URP's XRSystem) render the eyes. Dev only: debug.zomg.xr=a, compiled only with
// ZOMG_XR and ZOMG_XR_A. Every log line starts with "xr-a:"; "xr-a: step N" marks how far the spike got.
//
// How Unity finds us (Unity XR SDK provider model):
//  - patch_apk.py --immersive --xr-provider adds assets/bin/Data/UnitySubsystems/ZomgXR/UnitySubsystemsManifest.json
//    to base.apk: name "ZomgXR", libraryName "zomg", one display with id "zomg-display". At startup Unity's
//    subsystem discovery turns that into an XRDisplaySubsystemDescriptor (SubsystemDescriptorStore).
//  - Step 1, game thread (MainMenu::Update hook): find that descriptor.
//  - Step 2, game thread: SubsystemDescriptorBindings::Create (icall) makes Unity load libzomg.so as the plugin
//    and call our UnityPluginLoad, where we RegisterLifecycleProvider("ZomgXR", "zomg-display"). Unity then
//    calls lifecycle Initialize (we register the main-thread and graphics-thread providers). Then
//    IntegratedSubsystem::Start_Injected (icall) runs lifecycle Start, and graphics-thread Start.
//  - Step 3, Unity's graphics thread: PopulateNextFrameDesc before each frame, SubmitCurrentFrame after it.
//    On the game thread, XRDisplaySubsystem::GetRenderPassCount should become 2 once frames flow.
//  - Step 4: our OpenXR swapchain images are wrapped as Unity XR textures (CreateTexture with the GL texture
//    name as nativePtr) and handed out as the two render passes (multi-pass). PopulateNextFrameDesc begins
//    the OpenXR frame and acquires both images; SubmitCurrentFrame releases them and ends the frame with a
//    projection layer. A sampled frame is pre-cleared to magenta and its centre pixel read back after
//    Unity rendered: anything but magenta means Unity drew into our swapchain.
//
// Threads: the lifecycle and main-thread provider callbacks run on Unity's main thread (no OpenXR there); the
// graphics-thread provider runs on Unity's render thread with its EGL context current, where all session,
// swapchain and frame calls happen (xr_session.cpp's split API). Managed (IL2CPP) code and icalls are only
// called from the game thread hook. A failure logs "xr-a: FAILED ..."; then:
//  - on the graphics thread, the next PopulateNextFrameDesc hands Unity no render pass and calls split_disable,
//    which logs "xr: disabled: ..." and ends our OpenXR use: with Unity's context still the session's, it
//    destroys the Unity XR textures (DestroyTexture), then the swapchains, session and instance, so the runtime
//    sees the session end; otherwise (context changed) it leaks all of them and the session stays alive with no
//    frames. If the instance isn't ready yet, the next PopulateNextFrameDesc retries.
//  - on the game thread, the next MainMenu::Update stops the display subsystem (Stop_Injected), so URP renders
//    the flat camera again. The game keeps running either way.
// Every icall's managed signature is checked (first parameter System.IntPtr) before its first call.
//
// ABI: the Unity XR SDK headers are from 2020.3-2021.2 (tools/unity_xr_headers.py). Every struct we allocate and
// hand to Unity sits at the start of a zeroed 512-byte block (Zeroed<T>), so fields a newer Unity may have
// appended read as 0/null instead of past our allocation.
#include <GLES3/gl3.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <atomic>
#include <cinttypes>
#include <type_traits>
#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "../il2cpp_helpers.h"
#include "../log.h"
#include "../self_copy.h"
#include "IUnityGraphics.h"
#include "IUnityInterface.h"
#include "IUnityXRDisplay.h"
#include "xr_internal.h"

namespace zomg::xr {

namespace {

namespace il = zomg::il2cpp;

// Must match the manifest written by tools/patch_apk.py --xr-provider.
constexpr const char *kPluginName = "ZomgXR";
constexpr const char *kDisplayId = "zomg-display";
constexpr int kMaxImages = 8;
constexpr int64_t kLogEveryNs = 5'000'000'000LL;

// A T at the start of a zeroed 512-byte block (see "ABI" above).
template <typename T>
struct Zeroed {
  static_assert(std::is_trivially_copyable_v<T> && sizeof(T) <= 512);
  union {
    T v;
    uint8_t pad[512];
  };
  Zeroed() { std::memset(pad, 0, sizeof pad); }
};

std::string prop(const char *name) {
  char buf[PROP_VALUE_MAX] = {};
  __system_property_get(name, buf);
  return buf;
}

// ---- State shared between threads (atomics only), and per-thread state.
IUnityInterfaces *g_ifaces = nullptr;           // main thread, from UnityPluginLoad
IUnityXRDisplayInterface *g_display = nullptr;  // CreateTexture is documented as safe on the gfx thread
IUnityGraphics *g_graphics = nullptr;
std::atomic<UnitySubsystemHandle> g_handle{nullptr};
std::atomic<bool> g_plugin_loaded{false}, g_registered{false}, g_lc_init{false}, g_lc_start{false};
std::atomic<bool> g_gfx_started{false};
std::atomic<uint64_t> g_populate{0}, g_submit{0}, g_layers{0}, g_frames_out{0};
std::atomic<bool> g_failed{false};  // gfx thread asks the game thread to stop the subsystem
bool g_skip_present = true;         // debug.zomg.xr.a.skippresent (default 1)

void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void fail(const char *fmt, ...) {
  char why[384];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(why, sizeof why, fmt, ap);
  va_end(ap);
  bool was = g_failed.exchange(true);
  if (!was) LOGE("xr-a: FAILED: %s (the display subsystem will be stopped from the game thread)", why);
}

// ---- Pose and projection: OpenXR (right-handed, -Z forward) to Unity (left-handed, +Z forward).
UnityXRPose to_unity(const XrPosef &p) {
  UnityXRPose u{};
  u.position = {p.position.x, p.position.y, -p.position.z};
  u.rotation = {-p.orientation.x, -p.orientation.y, p.orientation.z, p.orientation.w};
  return u;
}

UnityXRProjection to_unity(const XrFovf &f) {
  UnityXRProjection pr{};
  pr.type = kUnityXRProjectionTypeHalfAngles;  // tangents of the half angles (UnityXRTypes.h)
  pr.data.halfAngles.left = std::tan(f.angleLeft);
  pr.data.halfAngles.right = std::tan(f.angleRight);
  pr.data.halfAngles.top = std::tan(f.angleUp);
  pr.data.halfAngles.bottom = std::tan(f.angleDown);
  return pr;
}

// ---- Graphics-thread state (Unity's render thread only).
struct Gfx {
  bool textures_made = false;
  uint32_t count[2] = {0, 0};
  UnityXRRenderTextureId tex[2][kMaxImages] = {};
  bool tex_ok[2][kMaxImages] = {};  // CreateTexture succeeded for tex[eye][i]
  GLuint img[2][kMaxImages] = {};  // copies of the swapchain's GL image names (never a pointer into xr_session)
  SwapchainInfo sc[2];             // sizes and format; .images is cleared after the copy
  bool split_disabled = false;     // split_disable has finished after a failure
  SplitFrame frame;
  bool first_populate_logged = false, first_submit_logged = false, first_passes_logged = false;
  bool waiting_logged = false;
  // Pixel check: on sampled frames the acquired images are cleared to magenta before Unity renders.
  GLuint fbo = 0;
  bool sample_this_frame = false;
  int samples_logged = 0;
  int64_t last_log_ns = 0;
  uint64_t passes_frames = 0;  // frames handed to Unity with 2 render passes
  double wait_ms_sum = 0;
  uint64_t wait_n = 0;
};
Gfx gx;

// Minimal GL state save/restore around our own clear/readback (Unity also re-applies its state, because we
// set invalidateRenderStateAfterEachCallback).
struct GlSave {
  GLint draw = 0, read = 0;
  GLboolean scissor = GL_FALSE, discard = GL_FALSE, mask[4] = {};
  GLfloat clear[4] = {};
  GLint pack = 4;
  GlSave() {
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    scissor = glIsEnabled(GL_SCISSOR_TEST);
    discard = glIsEnabled(GL_RASTERIZER_DISCARD);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
    glGetIntegerv(GL_PACK_ALIGNMENT, &pack);
  }
  ~GlSave() {
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(read));
    scissor ? glEnable(GL_SCISSOR_TEST) : glDisable(GL_SCISSOR_TEST);
    discard ? glEnable(GL_RASTERIZER_DISCARD) : glDisable(GL_RASTERIZER_DISCARD);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    glClearColor(clear[0], clear[1], clear[2], clear[3]);
    glPixelStorei(GL_PACK_ALIGNMENT, pack);
  }
};

void attach(GLuint tex) {
  if (gx.fbo == 0) glGenFramebuffers(1, &gx.fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, gx.fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
}

void detach() { glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0); }

void clear_magenta(int eye) {
  GlSave save;
  attach(gx.img[eye][gx.frame.idx[eye]]);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_RASTERIZER_DISCARD);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glClearColor(1, 0, 1, 1);
  glClear(GL_COLOR_BUFFER_BIT);
  detach();
}

void read_centre(int eye, uint8_t px[4]) {
  GlSave save;
  attach(gx.img[eye][gx.frame.idx[eye]]);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(gx.sc[eye].width / 2, gx.sc[eye].height / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
  detach();
}

bool make_textures() {
  for (int eye = 0; eye < 2; eye++) {
    if (!swapchain_info(eye, &gx.sc[eye]) || gx.sc[eye].count == 0) {
      fail("swapchain %d not available", eye);
      return false;
    }
    if (gx.sc[eye].count > kMaxImages) {
      fail("swapchain %d has %u images (max %d)", eye, gx.sc[eye].count, kMaxImages);
      return false;
    }
    for (uint32_t i = 0; i < gx.sc[eye].count; i++) gx.img[eye][i] = gx.sc[eye].images[i].image;
    gx.sc[eye].images = nullptr;  // points into xr_session's vector; only the copies above are used
    gx.count[eye] = gx.sc[eye].count;
  }
  for (int eye = 0; eye < 2; eye++) {
    const bool srgb = gx.sc[eye].format == GL_SRGB8_ALPHA8;
    for (uint32_t i = 0; i < gx.count[eye]; i++) {
      Zeroed<UnityXRRenderTextureDesc> zd;
      UnityXRRenderTextureDesc &d = zd.v;
      d.colorFormat = kUnityXRRenderTextureFormatRGBA32;  // with nativePtr set: wrap this native texture
      d.color.nativePtr = reinterpret_cast<void *>(static_cast<uintptr_t>(gx.img[eye][i]));
      d.depthFormat = kUnityXRDepthTextureFormat24bitOrGreater;  // Unity allocates the depth buffer
      d.depth.nativePtr = nullptr;
      d.width = static_cast<uint32_t>(gx.sc[eye].width);
      d.height = static_cast<uint32_t>(gx.sc[eye].height);
      d.textureArrayLength = 0;  // plain 2D texture (multi-pass)
      d.flags = kUnityXRRenderTextureFlagsAutoResolve | (srgb ? kUnityXRRenderTextureFlagsSRGB : 0);
      UnityXRRenderTextureId id = 0;
      UnitySubsystemErrorCode e = g_display->CreateTexture(g_handle.load(), &d, &id);
      if (e != kUnitySubsystemErrorCodeSuccess) {
        fail("CreateTexture(eye %d, image %u, GL %u) returned %d", eye, i, gx.img[eye][i], e);
        return false;  // the ids made so far are destroyed by before_teardown
      }
      gx.tex[eye][i] = id;
      gx.tex_ok[eye][i] = true;
    }
  }
  gx.textures_made = true;
  LOGI("xr-a: step 4: wrapped the swapchain images as Unity XR textures: eye0 %u x %dx%d, eye1 %u x %dx%d, "
       "format 0x%" PRIx64 "%s; ids eye0[0]=%u eye1[0]=%u",
       gx.count[0], gx.sc[0].width, gx.sc[0].height, gx.count[1], gx.sc[1].width, gx.sc[1].height, gx.sc[0].format,
       gx.sc[0].format == GL_SRGB8_ALPHA8 ? " (sRGB flag set)" : "", gx.tex[0][0], gx.tex[1][0]);
  return true;
}

// split_ensure_session's before_teardown: Unity's graphics thread, inside one of our provider callbacks, with
// the session's (= Unity's) EGL context current, right before xr_session destroys the swapchains and with them
// the GL images our Unity textures wrap. DestroyTexture is documented as safe on the gfx thread
// (IUnityXRDisplay.h). Not called on the leak path: the images then stay valid, and so do Unity's textures.
void destroy_unity_textures(void *) {
  int n = 0, bad = 0;
  for (int eye = 0; eye < 2; eye++) {
    for (int i = 0; i < kMaxImages; i++) {
      if (!gx.tex_ok[eye][i]) continue;
      gx.tex_ok[eye][i] = false;
      if (g_display != nullptr && g_display->DestroyTexture(g_handle.load(), gx.tex[eye][i]) == kUnitySubsystemErrorCodeSuccess) {
        n++;
      } else {
        bad++;
      }
    }
    gx.count[eye] = 0;
  }
  gx.textures_made = false;
  LOGI("xr-a: destroyed %d Unity XR texture(s) before the swapchains (%d failed)", n, bad);
}

void fill_passes(UnityXRNextFrameDesc *next) {
  for (int eye = 0; eye < 2; eye++) {
    auto &rp = next->renderPasses[eye];
    rp.textureId = gx.tex[eye][gx.frame.idx[eye]];
    rp.cullingPassIndex = static_cast<uint32_t>(eye);
    rp.renderParamsCount = 1;
    auto &p = rp.renderParams[0];
    // Documented as the eye pose in device-anchor (head) space, with head tracking applied through an input
    // subsystem. We have no input subsystem and the game camera is not tracked, so the spike folds the head
    // pose in: the eye pose in OpenXR LOCAL space, relative to the game camera.
    p.deviceAnchorToEyePose = to_unity(gx.frame.views[eye].pose);
    p.projection = to_unity(gx.frame.views[eye].fov);
    p.occlusionMeshId = 0;
    p.textureArraySlice = 0;
    p.viewportRect = {0, 0, 1, 1};
    auto &cp = next->cullingPasses[eye];
    cp.deviceAnchorToCullingPose = p.deviceAnchorToEyePose;
    cp.projection = p.projection;
    cp.separation = 0.064f;
  }
  next->renderPassesCount = 2;
}

// ---- Graphics-thread provider.
UnitySubsystemErrorCode UNITY_INTERFACE_API gfx_start(UnitySubsystemHandle, void *, UnityXRRenderingCapabilities *caps) {
  caps->noSinglePassRenderingSupport = true;  // multi-pass: one 2D texture per eye
  caps->invalidateRenderStateAfterEachCallback = true;  // the runtime and our pixel check touch GL state
  caps->skipPresentToMainScreen = g_skip_present;
  g_gfx_started = true;
  char name[32] = {};
  pthread_getname_np(pthread_self(), name, sizeof name);
  const auto *ver = reinterpret_cast<const char *>(glGetString(GL_VERSION));
  int renderer = g_graphics ? static_cast<int>(g_graphics->GetRenderer()) : -1;
  LOGI("xr-a: step 2: graphics-thread Start (tid=%d '%s', EGL context %p, GL '%s', renderer %d, skipPresent=%d)",
       gettid(), name, eglGetCurrentContext(), ver ? ver : "-", renderer, g_skip_present ? 1 : 0);
  if (renderer != kUnityGfxRendererOpenGLES30) {
    fail("Unity's renderer is %d, not GLES3 (11); this spike supports GLES only: launch with -e unity -force-gles",
         renderer);
  }
  return kUnitySubsystemErrorCodeSuccess;
}

void log_gfx_status(int64_t now) {
  if (now - gx.last_log_ns < kLogEveryNs) return;
  double secs = gx.last_log_ns ? static_cast<double>(now - gx.last_log_ns) / 1e9 : 0;
  gx.last_log_ns = now;
  if (secs == 0) return;
  LOGI("xr-a: gfx %.1fs: populate=%" PRIu64 " submit=%" PRIu64 " frames with 2 passes=%" PRIu64
       " layers=%" PRIu64 " (total) | xrWaitFrame mean %.2f ms | unity swaps=%" PRIu64 "%s",
       secs, g_populate.load(), g_submit.load(), gx.passes_frames, g_layers.load(),
       gx.wait_n ? gx.wait_ms_sum / static_cast<double>(gx.wait_n) : 0.0, g_unity_swaps.load(),
       g_failed.load() ? " [failed]" : (xr_finished() ? " [xr off]" : ""));
  gx.wait_ms_sum = 0;
  gx.wait_n = 0;
}

UnitySubsystemErrorCode UNITY_INTERFACE_API gfx_populate(UnitySubsystemHandle, void *, const UnityXRFrameSetupHints *hints,
                                                         UnityXRNextFrameDesc *next) {
  uint64_t n = g_populate.fetch_add(1) + 1;
  if (!gx.first_populate_logged) {
    gx.first_populate_logged = true;
    LOGI("xr-a: step 3: first PopulateNextFrameDesc (tid=%d; hints singlePass=%d sRGB=%d viewport=(%.2f,%.2f %.2fx%.2f) "
         "scale=%.2f zNear=%.3f zFar=%.1f)",
         gettid(), hints->appSetup.singlePassRendering, hints->appSetup.sRGB,
         static_cast<double>(hints->appSetup.renderViewport.x), static_cast<double>(hints->appSetup.renderViewport.y),
         static_cast<double>(hints->appSetup.renderViewport.width),
         static_cast<double>(hints->appSetup.renderViewport.height),
         static_cast<double>(hints->appSetup.textureResolutionScale), static_cast<double>(hints->appSetup.zNear),
         static_cast<double>(hints->appSetup.zFar));
  }
  next->renderPassesCount = 0;  // until a frame is open with both images: Unity renders no XR pass
  next->mirrorBlitMode = kUnityXRMirrorBlitNone;
  log_gfx_status(now_ns());
  // A frame Unity never submitted (it can skip SubmitCurrentFrame): end it with no layer first.
  if (gx.frame.open) split_frame_end(&gx.frame, false);
  if (g_failed.load()) {
    // End our OpenXR use here, where Unity's context is current and no frame is open; retried while the
    // instance thread still owns the state. split_disable restores Unity's EGL binding.
    if (!gx.split_disabled) gx.split_disabled = split_disable("route A failed (see the 'xr-a: FAILED' line)");
    return kUnitySubsystemErrorCodeSuccess;
  }
  if (xr_finished()) return kUnitySubsystemErrorCodeSuccess;

  bool not_yet = false;
  if (!split_ensure_session(&not_yet, &destroy_unity_textures, nullptr)) {
    if (not_yet) {
      if (!gx.waiting_logged) LOGI("xr-a: waiting for the OpenXR instance (populate #%" PRIu64 ")", n);
      gx.waiting_logged = true;
    } else {
      fail("no OpenXR session (see the 'xr: disabled' line above)");
    }
    return kUnitySubsystemErrorCodeSuccess;
  }
  if (!gx.textures_made && !make_textures()) return kUnitySubsystemErrorCodeSuccess;
  if (!split_frame_begin(&gx.frame)) {
    if (xr_finished()) fail("OpenXR stopped or failed (see the 'xr:' lines above)");
    return kUnitySubsystemErrorCodeSuccess;  // session not running yet (IDLE/READY): no XR pass
  }
  gx.wait_ms_sum += static_cast<double>(gx.frame.wait_ns) / 1e6;
  gx.wait_n++;
  if (!gx.frame.ready[0] || !gx.frame.ready[1]) return kUnitySubsystemErrorCodeSuccess;  // shouldRender off
  if (gx.frame.idx[0] >= gx.count[0] || gx.frame.idx[1] >= gx.count[1]) {
    fail("acquired image index out of range (%u, %u)", gx.frame.idx[0], gx.frame.idx[1]);
    return kUnitySubsystemErrorCodeSuccess;
  }
  const uint64_t f = gx.passes_frames + 1;
  gx.sample_this_frame = f <= 3 || f % 600 == 0;
  if (gx.sample_this_frame) {
    clear_magenta(0);
    clear_magenta(1);
  }
  fill_passes(next);
  gx.passes_frames = f;
  g_frames_out.store(f);
  if (!gx.first_passes_logged) {
    gx.first_passes_logged = true;
    const auto &v = gx.frame.views[0];
    LOGI("xr-a: step 4: first frame handed to Unity: 2 render passes, tex ids %u/%u (images %u/%u), eye0 pose "
         "(%.2f, %.2f, %.2f) fov L%.2f R%.2f U%.2f D%.2f rad, predicted period %.2f ms",
         next->renderPasses[0].textureId, next->renderPasses[1].textureId, gx.frame.idx[0], gx.frame.idx[1],
         static_cast<double>(v.pose.position.x), static_cast<double>(v.pose.position.y),
         static_cast<double>(v.pose.position.z), static_cast<double>(v.fov.angleLeft),
         static_cast<double>(v.fov.angleRight), static_cast<double>(v.fov.angleUp), static_cast<double>(v.fov.angleDown),
         static_cast<double>(gx.frame.predicted_period_ns) / 1e6);
  }
  return kUnitySubsystemErrorCodeSuccess;
}

UnitySubsystemErrorCode UNITY_INTERFACE_API gfx_submit(UnitySubsystemHandle, void *) {
  g_submit.fetch_add(1);
  if (!gx.first_submit_logged) {
    gx.first_submit_logged = true;
    LOGI("xr-a: step 3: first SubmitCurrentFrame (tid=%d, frame open=%d)", gettid(), gx.frame.open ? 1 : 0);
  }
  if (!gx.frame.open) return kUnitySubsystemErrorCodeSuccess;
  const bool both = gx.frame.ready[0] && gx.frame.ready[1];
  if (both && gx.sample_this_frame && gx.samples_logged < 64) {
    uint8_t px[2][4] = {};
    read_centre(0, px[0]);
    read_centre(1, px[1]);
    auto magenta = [](const uint8_t *p) { return p[0] > 240 && p[1] < 16 && p[2] > 240; };
    bool drawn = !magenta(px[0]) && !magenta(px[1]);
    gx.samples_logged++;
    LOGI("xr-a: %s centre pixels after Unity rendered (frame %" PRIu64 "): eye0 rgba(%u,%u,%u,%u) eye1 rgba(%u,%u,%u,%u)%s",
         drawn ? "step 4: PIXELS:" : "pixel check:", gx.passes_frames, px[0][0], px[0][1], px[0][2], px[0][3], px[1][0],
         px[1][1], px[1][2], px[1][3],
         drawn ? " (not our magenta: Unity drew into the swapchain images)"
               : " (still our magenta in at least one eye: Unity did not draw there)");
  }
  gx.sample_this_frame = false;
  if (split_frame_end(&gx.frame, both)) {
    if (g_layers.fetch_add(1) == 0) LOGI("xr-a: step 4: first projection layer from Unity-rendered textures submitted");
  } else if (xr_finished()) {
    fail("OpenXR stopped or failed while ending a frame (see the 'xr:' lines above)");
  }
  return kUnitySubsystemErrorCodeSuccess;
}

UnitySubsystemErrorCode UNITY_INTERFACE_API gfx_stop(UnitySubsystemHandle, void *) {
  LOGI("xr-a: graphics-thread Stop (populate=%" PRIu64 " submit=%" PRIu64 ")", g_populate.load(), g_submit.load());
  if (gx.frame.open) split_frame_end(&gx.frame, false);
  // The Unity textures still wrap the swapchain images; we keep both (the session may be leaked anyway). The
  // FBO is ours, in Unity's context, which is current here.
  if (gx.fbo != 0) glDeleteFramebuffers(1, &gx.fbo);
  gx.fbo = 0;
  return kUnitySubsystemErrorCodeSuccess;
}

UnitySubsystemErrorCode UNITY_INTERFACE_API gfx_mirror_blit(UnitySubsystemHandle, void *, const UnityXRMirrorViewBlitInfo) {
  return kUnitySubsystemErrorCodeSuccess;  // never asked for: QueryMirrorViewBlitDesc reports no native blit
}

// ---- Main-thread provider (no OpenXR calls here; atomics only).
UnitySubsystemErrorCode UNITY_INTERFACE_API main_update_state(UnitySubsystemHandle, void *, UnityXRDisplayState *st) {
  st->focusLost = false;
  st->displayIsTransparent = false;  // OPAQUE for now; passthrough (M3.1) would make this true
  st->contentProtectionEnabled = false;
  st->reprojectionMode = kUnityXRReprojectionModeUnspecified;
  return kUnitySubsystemErrorCodeSuccess;
}

UnitySubsystemErrorCode UNITY_INTERFACE_API main_query_mirror(UnitySubsystemHandle, void *, const UnityXRMirrorViewBlitInfo,
                                                              UnityXRMirrorViewBlitDesc *desc) {
  desc->nativeBlitAvailable = false;
  desc->nativeBlitInvalidStates = false;
  desc->blitParamsCount = 0;
  return kUnitySubsystemErrorCodeSuccess;  // answered: no native blit and no blit params (no mirror view)
}

// ---- Lifecycle (main thread).
UnitySubsystemErrorCode UNITY_INTERFACE_API lc_initialize(UnitySubsystemHandle handle, void *) {
  g_handle = handle;
  g_lc_init = true;
  static Zeroed<UnityXRDisplayGraphicsThreadProvider> zgfx;
  UnityXRDisplayGraphicsThreadProvider &gfx = zgfx.v;
  gfx.userData = nullptr;
  gfx.Start = &gfx_start;
  gfx.SubmitCurrentFrame = &gfx_submit;
  gfx.PopulateNextFrameDesc = &gfx_populate;
  gfx.Stop = &gfx_stop;
  gfx.BlitToMirrorViewRenderTarget = &gfx_mirror_blit;
  static Zeroed<UnityXRDisplayProvider> zmain;
  UnityXRDisplayProvider &main = zmain.v;
  main.userData = nullptr;
  main.UpdateDisplayState = &main_update_state;
  main.QueryMirrorViewBlitDesc = &main_query_mirror;
  UnitySubsystemErrorCode e1 = g_display->RegisterProviderForGraphicsThread(handle, &gfx);
  UnitySubsystemErrorCode e2 = g_display->RegisterProvider(handle, &main);
  LOGI("xr-a: step 2: lifecycle Initialize (handle %p, tid=%d): RegisterProviderForGraphicsThread=%d RegisterProvider=%d",
       handle, gettid(), e1, e2);
  return e1 == kUnitySubsystemErrorCodeSuccess && e2 == kUnitySubsystemErrorCodeSuccess ? kUnitySubsystemErrorCodeSuccess
                                                                                          : kUnitySubsystemErrorCodeFailure;
}

UnitySubsystemErrorCode UNITY_INTERFACE_API lc_start(UnitySubsystemHandle handle, void *) {
  g_lc_start = true;
  LOGI("xr-a: step 2: lifecycle Start (handle %p, tid=%d)", handle, gettid());
  return kUnitySubsystemErrorCodeSuccess;
}

void UNITY_INTERFACE_API lc_stop(UnitySubsystemHandle handle, void *) { LOGI("xr-a: lifecycle Stop (handle %p)", handle); }

void UNITY_INTERFACE_API lc_shutdown(UnitySubsystemHandle handle, void *) {
  LOGI("xr-a: lifecycle Shutdown (handle %p)", handle);
}

// The primary copy's handler for UnityPluginLoad.
void plugin_load(IUnityInterfaces *ifaces) {
  g_plugin_loaded = true;
  if (mode() != Mode::RouteA) {
    LOGW("xr-a: UnityPluginLoad called but debug.zomg.xr is not 'a'; registering nothing");
    return;
  }
  if (ifaces == nullptr) {
    fail("UnityPluginLoad got no IUnityInterfaces");
    return;
  }
  g_ifaces = ifaces;
  g_display = ifaces->Get<IUnityXRDisplayInterface>();
  g_graphics = ifaces->Get<IUnityGraphics>();
  int renderer = g_graphics ? static_cast<int>(g_graphics->GetRenderer()) : -1;
  LOGI("xr-a: step 2: UnityPluginLoad (tid=%d): IUnityXRDisplayInterface=%p IUnityGraphics=%p renderer=%d "
       "(11 GLES3, 21 Vulkan)",
       gettid(), static_cast<void *>(g_display), static_cast<void *>(g_graphics), renderer);
  if (g_display == nullptr) {
    fail("Unity has no IUnityXRDisplayInterface for this GUID");
    return;
  }
  static Zeroed<UnityLifecycleProvider> zlc;
  UnityLifecycleProvider &lc = zlc.v;
  lc.userData = nullptr;
  lc.Initialize = &lc_initialize;
  lc.Start = &lc_start;
  lc.Stop = &lc_stop;
  lc.Shutdown = &lc_shutdown;
  UnitySubsystemErrorCode e = g_display->RegisterLifecycleProvider(kPluginName, kDisplayId, &lc);
  g_registered = e == kUnitySubsystemErrorCodeSuccess;
  LOGI("xr-a: step 2: RegisterLifecycleProvider('%s', '%s') = %d", kPluginName, kDisplayId, e);
  if (!g_registered) fail("RegisterLifecycleProvider returned %d", e);
}

using PluginLoadFn = void (*)(IUnityInterfaces *);

// ---- Game-thread driver (MainMenu::Update hook).
enum class Phase { Find, Create, Start, Running, Stopped, Gave_up };
struct Game {
  Phase phase = Phase::Find;
  int scans = 0;
  int64_t next_scan_ns = 0;
  intptr_t desc_ptr = 0;   // IntegratedSubsystemDescriptor.m_Ptr (native descriptor)
  intptr_t subsystem = 0;  // native subsystem pointer from SubsystemDescriptorBindings::Create
  int64_t last_status_ns = 0;
  bool passes_logged = false;
  int status_lines = 0;
};
Game gm;

using ResolveIcall = void *(*)(const char *);
void *icall(const char *name) {
  static ResolveIcall resolve = [] {
    void *h = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD);
    auto r = h ? reinterpret_cast<ResolveIcall>(dlsym(h, "il2cpp_resolve_icall")) : nullptr;
    if (h) dlclose(h);
    return r;
  }();
  void *p = resolve ? resolve(name) : nullptr;
  if (p == nullptr) LOGW("xr-a: icall %s not found", name);
  return p;
}

// Our function-pointer casts assume each icall's managed declaration: exactly one parameter, System.IntPtr (the
// native object, "_unity_self" for the *_Injected bindings), and the given return type. Checked once per icall
// on the game thread before its first call; the verified signature is logged once at info level so it can be
// recorded in the docs. A mismatch or a failed lookup logs an error and returns false (the caller fails/skips).
bool verify_icall(const char *ns, const char *cls, const char *method, const char *want_ret) {
  Il2CppClass *k = il::find_class(ns, cls);
  // Prefer the one-parameter overload; any other one is only looked up to log what is there instead.
  const MethodInfo *m = k ? il::find_method(k, method, 1) : nullptr;
  if (k != nullptr && m == nullptr) m = il::find_method(k, method, -1);
  if (m == nullptr) {
    LOGE("xr-a: signature check: managed method %s.%s::%s not found%s", ns, cls, method, k ? "" : " (no such class)");
    return false;
  }
  const uint32_t n = il::api::il2cpp_method_get_param_count(m);
  std::string sig = il::type_name(il::api::il2cpp_method_get_return_type(m)) + " " + ns + "." + cls + "::" + method + "(";
  for (uint32_t i = 0; i < n && i < 8; i++) sig += (i ? ", " : "") + il::type_name(il::api::il2cpp_method_get_param(m, i));
  sig += n > 8 ? ", ...)" : ")";
  const bool ok = n == 1 && il::type_name(il::api::il2cpp_method_get_param(m, 0)) == "System.IntPtr" &&
                  il::type_name(il::api::il2cpp_method_get_return_type(m)) == want_ret;
  if (ok) {
    LOGI("xr-a: signature check: OK: %s", sig.c_str());
  } else {
    LOGE("xr-a: signature check: MISMATCH: %s; expected %s %s(System.IntPtr): not calling it", sig.c_str(), want_ret,
         method);
  }
  return ok;
}

constexpr size_t kArrayMaxLength = 0x18, kArrayData = 0x20;  // Il2CppArray on 64-bit

// Looks for our descriptor in SubsystemDescriptorStore.s_IntegratedDescriptors. Logs what is there.
bool find_descriptor(bool log_all) {
  Il2CppClass *store = il::find_class("UnityEngine.SubsystemsImplementation", "SubsystemDescriptorStore");
  FieldInfo *f = store ? il::find_field(store, "s_IntegratedDescriptors") : nullptr;
  auto list = f ? il::static_get<Il2CppObject *>(f, il::ClassInit::IfInited) : std::nullopt;
  if (!list || *list == nullptr) {
    if (log_all) LOGW("xr-a: step 1: SubsystemDescriptorStore.s_IntegratedDescriptors not readable yet");
    return false;
  }
  if (il::api::il2cpp_object_get_class == nullptr) return false;
  Il2CppClass *lk = il::api::il2cpp_object_get_class(*list);
  auto size_off = il::field_offset(lk, "_size");
  auto items_off = il::field_offset(lk, "_items");
  if (!size_off || !items_off) return false;
  int32_t n = il::read_field<int32_t>(*list, *size_off);
  auto *items = il::read_field<Il2CppObject *>(*list, *items_off);
  if (log_all) LOGI("xr-a: step 1: %d integrated subsystem descriptor(s) registered", n);
  if (items == nullptr || n <= 0) return false;
  auto cap = il::read_field<uint64_t>(items, kArrayMaxLength);
  for (int32_t i = 0; i < n && static_cast<uint64_t>(i) < cap && i < 32; i++) {
    auto *d = il::read_field<Il2CppObject *>(items, kArrayData + 8 * static_cast<size_t>(i));
    if (d == nullptr) continue;
    Il2CppClass *dk = il::api::il2cpp_object_get_class(d);
    const MethodInfo *get_id = dk ? il::find_method(dk, "get_id", 0) : nullptr;
    Il2CppObject *ret = nullptr;
    std::string id = get_id && il::invoke(get_id, d, nullptr, &ret) ? il::to_utf8(reinterpret_cast<Il2CppString *>(ret))
                                                                    : "?";
    auto ptr_off = il::field_offset(dk, "m_Ptr");
    intptr_t ptr = ptr_off ? il::read_field<intptr_t>(d, *ptr_off) : 0;
    const char *kn = dk && il::api::il2cpp_class_get_name ? il::api::il2cpp_class_get_name(dk) : "?";
    if (log_all) LOGI("xr-a: step 1:   [%d] %s id='%s' m_Ptr=%p", i, kn, id.c_str(), reinterpret_cast<void *>(ptr));
    if (id == kDisplayId && ptr != 0) {
      gm.desc_ptr = ptr;
      LOGI("xr-a: step 1: OK: our display descriptor exists (%s id='%s', native %p)", kn, id.c_str(),
           reinterpret_cast<void *>(ptr));
      return true;
    }
  }
  return false;
}

void do_create() {
  // SubsystemManager's static constructor builds the native->managed class map that native code uses to
  // create the XRDisplaySubsystem wrapper; make sure it has run (game thread, so running it is allowed).
  if (Il2CppClass *sm = il::find_class("UnityEngine", "SubsystemManager")) {
    if (il::api::il2cpp_runtime_class_init) {
      try {
        il::api::il2cpp_runtime_class_init(sm);
      } catch (...) {
        fail("SubsystemManager's static constructor threw");
        return;
      }
    }
  } else {
    LOGW("xr-a: class UnityEngine.SubsystemManager not found");
  }
  using CreateFn = intptr_t (*)(intptr_t);
  auto create = reinterpret_cast<CreateFn>(icall("UnityEngine.SubsystemDescriptorBindings::Create"));
  if (create == nullptr) {
    fail("SubsystemDescriptorBindings::Create icall missing");
    return;
  }
  if (!verify_icall("UnityEngine", "SubsystemDescriptorBindings", "Create", "System.IntPtr")) {
    fail("SubsystemDescriptorBindings::Create: managed signature not verified (see 'signature check' above)");
    return;
  }
  LOGI("xr-a: step 2: calling SubsystemDescriptorBindings::Create(%p); Unity should now load libzomg as plugin "
       "'%s' and call UnityPluginLoad",
       reinterpret_cast<void *>(gm.desc_ptr), kPluginName);
  intptr_t ptr = 0;
  try {
    ptr = create(gm.desc_ptr);
  } catch (...) {
    fail("SubsystemDescriptorBindings::Create threw");
    return;
  }
  LOGI("xr-a: step 2: Create -> %p (UnityPluginLoad called=%d, provider registered=%d, lifecycle Initialize=%d)",
       reinterpret_cast<void *>(ptr), g_plugin_loaded.load(), g_registered.load(), g_lc_init.load());
  if (ptr == 0) {
    fail("Create returned null: look for '[Subsystems]' lines from Unity (plugin not loaded or no lifecycle provider)");
    return;
  }
  gm.subsystem = ptr;
  // The managed wrapper Unity created for it (SubsystemManager.InitializeIntegratedSubsystem): URP finds the
  // display through SubsystemManager.GetSubsystems, so it must exist.
  if (Il2CppClass *sm = il::find_class("UnityEngine", "SubsystemManager")) {
    if (const MethodInfo *m = il::find_method(sm, "GetIntegratedSubsystemByPtr", 1)) {
      void *args[1] = {&ptr};
      Il2CppObject *wrapper = nullptr;
      if (il::invoke(m, nullptr, args, &wrapper) && wrapper != nullptr) {
        Il2CppClass *wk = il::api::il2cpp_object_get_class(wrapper);
        LOGI("xr-a: step 2: managed wrapper %p (%s)", static_cast<void *>(wrapper),
             wk && il::api::il2cpp_class_get_name ? il::api::il2cpp_class_get_name(wk) : "?");
      } else {
        LOGW("xr-a: step 2: no managed wrapper for %p in SubsystemManager; URP won't see the display",
             reinterpret_cast<void *>(ptr));
      }
    }
  }
  gm.phase = Phase::Start;
}

void do_start() {
  using SelfFn = void (*)(intptr_t);
  using IsRunningFn = bool (*)(intptr_t);
  auto start = reinterpret_cast<SelfFn>(icall("UnityEngine.IntegratedSubsystem::Start_Injected"));
  auto running = reinterpret_cast<IsRunningFn>(icall("UnityEngine.IntegratedSubsystem::IsRunning_Injected"));
  if (start == nullptr) {
    fail("IntegratedSubsystem::Start_Injected icall missing");
    return;
  }
  if (!verify_icall("UnityEngine", "IntegratedSubsystem", "Start_Injected", "System.Void")) {
    fail("IntegratedSubsystem::Start_Injected: managed signature not verified (see 'signature check' above)");
    return;
  }
  if (running == nullptr) {
    LOGW("xr-a: IsRunning_Injected icall missing; using lifecycle Start as the running state");
  } else if (!verify_icall("UnityEngine", "IntegratedSubsystem", "IsRunning_Injected", "System.Boolean")) {
    fail("IntegratedSubsystem::IsRunning_Injected: managed signature not verified (see 'signature check' above)");
    return;
  }
  try {
    start(gm.subsystem);
  } catch (...) {
    fail("IntegratedSubsystem::Start_Injected threw");
    return;
  }
  bool r = false;
  if (running == nullptr) {
    r = g_lc_start.load();
  } else {
    try {
      r = running(gm.subsystem);
    } catch (...) {
    }
  }
  LOGI("xr-a: step 2: %s: Start_Injected done; running=%d, lifecycle Start=%d",
       r && g_lc_start.load() ? "OK" : "INCOMPLETE", r ? 1 : 0, g_lc_start.load());
  if (!r) {
    fail("subsystem not running after Start (lifecycle Start=%d)", g_lc_start.load());
    return;
  }
  gm.phase = Phase::Running;
}

void do_stop() {
  using SelfFn = void (*)(intptr_t);
  auto stop = reinterpret_cast<SelfFn>(icall("UnityEngine.IntegratedSubsystem::Stop_Injected"));
  if (stop == nullptr) {
    LOGE("xr-a: cannot stop the display subsystem: Stop_Injected icall missing");
  } else if (!verify_icall("UnityEngine", "IntegratedSubsystem", "Stop_Injected", "System.Void")) {
    LOGE("xr-a: cannot stop the display subsystem: Stop_Injected's managed signature not verified");
  } else {
    try {
      stop(gm.subsystem);
      LOGW("xr-a: stopped the display subsystem after the failure; URP renders the flat camera again");
    } catch (...) {
      LOGE("xr-a: IntegratedSubsystem::Stop_Injected threw");
    }
  }
  gm.phase = Phase::Stopped;
}

void log_status(int64_t now) {
  if (gm.status_lines >= 200) return;  // after ~1000 s: no more lookups or reads
  if (now - gm.last_status_ns < kLogEveryNs) return;
  gm.last_status_ns = now;
  using CountFn = int32_t (*)(intptr_t);
  // Each lookup runs once; hits and misses are both cached (game thread only).
  static CountFn count = [] {
    auto c = reinterpret_cast<CountFn>(icall("UnityEngine.XR.XRDisplaySubsystem::GetRenderPassCount_Injected"));
    if (c != nullptr && !verify_icall("UnityEngine.XR", "XRDisplaySubsystem", "GetRenderPassCount_Injected", "System.Int32")) {
      fail("XRDisplaySubsystem::GetRenderPassCount_Injected: managed signature not verified (see 'signature check' above)");
      c = nullptr;
    }
    return c;
  }();
  static FieldInfo *s_display = [] {
    Il2CppClass *xs = il::find_class("UnityEngine.Experimental.Rendering", "XRSystem");
    FieldInfo *f = xs ? il::find_field(xs, "s_Display") : nullptr;
    if (f == nullptr) LOGW("xr-a: URP XRSystem.s_Display not found; status lines won't show whether URP sees a display");
    return f;
  }();
  int32_t passes = -1;
  if (count) {
    try {
      passes = count(gm.subsystem);
    } catch (...) {
    }
  }
  Il2CppObject *disp = nullptr;
  if (s_display) {
    if (auto v = il::static_get<Il2CppObject *>(s_display, il::ClassInit::IfInited)) disp = *v;
  }
  if (passes > 0 && !gm.passes_logged) {
    gm.passes_logged = true;
    LOGI("xr-a: step 3: OK: XRDisplaySubsystem.GetRenderPassCount = %d", passes);
  }
  if (gm.status_lines++ < 200) {
    LOGI("xr-a: status: GetRenderPassCount=%d populate=%" PRIu64 " submit=%" PRIu64 " frames-to-unity=%" PRIu64
         " layers=%" PRIu64 " gfxStart=%d | URP XRSystem.s_Display=%p (%s)",
         passes, g_populate.load(), g_submit.load(), g_frames_out.load(), g_layers.load(), g_gfx_started.load(),
         static_cast<void *>(disp), disp ? "URP sees a display" : "URP has no display");
  }
}

}  // namespace

void route_a_early_init() {
  g_skip_present = prop("debug.zomg.xr.a.skippresent") != "0";
  LOGI("xr-a: route A armed: plugin '%s', display '%s', skipPresentToMainScreen=%d; waiting for the main menu",
       kPluginName, kDisplayId, g_skip_present ? 1 : 0);
}

void route_a_on_menu_update() {
  int64_t now = now_ns();
  switch (gm.phase) {
    case Phase::Find:
      if (now < gm.next_scan_ns) return;
      gm.next_scan_ns = now + 1'000'000'000LL;  // once a second
      if (find_descriptor(gm.scans == 0 || gm.scans == 9)) {
        gm.phase = Phase::Create;
      } else if (++gm.scans >= 10) {
        LOGE("xr-a: step 1: FAILED: no '%s' descriptor after %d s. Was the APK patched with --immersive "
             "--xr-provider (assets/bin/Data/UnitySubsystems/ZomgXR/UnitySubsystemsManifest.json)? Look for Unity's "
             "'[Subsystems]' lines",
             kDisplayId, gm.scans);
        gm.phase = Phase::Gave_up;
      }
      return;
    case Phase::Create:
      do_create();
      if (g_failed.load()) gm.phase = gm.subsystem ? Phase::Running : Phase::Gave_up;
      return;
    case Phase::Start:
      do_start();
      if (g_failed.load() && gm.phase != Phase::Running) gm.phase = Phase::Running;  // stop it below
      return;
    case Phase::Running:
      log_status(now);
      if (g_failed.load()) do_stop();
      return;
    case Phase::Stopped:
    case Phase::Gave_up:
      return;
  }
}

}  // namespace zomg::xr

// Unity calls this when it loads libzomg.so as the "ZomgXR" subsystem plugin (libraryName "zomg"). If this is a
// second copy of libzomg (not the one the proxy loaded: self_copy.h), forward to the primary copy, which holds
// the state; this copy's constructor stayed inert. The primary may be a different build (hot-load), so its entry
// point is looked up by name in that object, never computed from our own layout.
extern "C" UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginLoad(IUnityInterfaces *ifaces) {
  zomg::self_copy::Primary p = zomg::self_copy::find_primary(reinterpret_cast<const void *>(&UnityPluginLoad));
  if (!p.found || p.is_self) {
    zomg::xr::plugin_load(ifaces);
    return;
  }
  // RTLD_NOLOAD with the primary's real path: returns the loaded object (matched by file), never loads one.
  void *h = dlopen(p.path, RTLD_NOW | RTLD_NOLOAD);
  auto fn = h ? reinterpret_cast<zomg::xr::PluginLoadFn>(dlsym(h, "UnityPluginLoad")) : nullptr;
  if (fn == nullptr || fn == &UnityPluginLoad) {
    LOGE("xr-a: UnityPluginLoad reached a second copy of libzomg, but the primary's (%s) could not be resolved "
         "(%s); registering nothing",
         p.path, h ? "no UnityPluginLoad" : "dlopen RTLD_NOLOAD failed");
    return;
  }
  LOGW("xr-a: UnityPluginLoad reached a second copy of libzomg; forwarding to the primary copy (%s)", p.path);
  fn(ifaces);  // the handle stays open: the primary is never unloaded anyway
}

extern "C" UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginUnload() { LOGI("xr-a: UnityPluginUnload"); }
