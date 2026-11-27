// Prototype A (M2.2): a Unity XR SDK display provider, backed by our OpenXR session, that lets Unity's own
// XRDisplaySubsystem (and URP's XRSystem) render the eyes. Dev only: debug.zomg.xr=a, compiled only with
// ZOMG_XR and ZOMG_XR_A. Every log line starts with "xr-a:"; "xr-a: step N" marks how far the spike got.
//
// How Unity finds us (Unity XR SDK provider model):
//  - patch_apk.py --immersive --xr-provider adds assets/bin/Data/UnitySubsystems/ZomgXR/UnitySubsystemsManifest.json
//    to base.apk: name "ZomgXR", libraryName "zomg", one display with id "zomg-display". At startup Unity's
//    subsystem discovery turns that into an XRDisplaySubsystemDescriptor (SubsystemDescriptorStore).
//  - Step 1, game thread (MainMenu::Update hook, i.e. Unity's main thread): run SubsystemManager's static
//    constructor, then find that descriptor in SubsystemDescriptorStore.s_IntegratedDescriptors. Then check the
//    graphics API (SystemInfo.graphicsDeviceType): anything but GLES3 fails here, before Unity loads our plugin.
//  - Step 2, game thread: SubsystemDescriptorBindings::Create (icall) makes Unity load libzomg.so as the plugin
//    and call our UnityPluginLoad, where we RegisterLifecycleProvider("ZomgXR", "zomg-display"). Unity then
//    calls lifecycle Initialize (we register the main-thread and graphics-thread providers). We then do what
//    the stripped managed IntegratedSubsystemDescriptor<T>.Create() does after the icall: if the managed
//    wrapper's m_SubsystemDescriptor is null, set it to our descriptor. Then IntegratedSubsystem::Start_Injected
//    (icall) runs lifecycle Start, and later graphics-thread Start. Success is judged by our own provider state
//    (lifecycle Start, then graphics-thread Start); IsRunning_Injected is logged but not trusted.
//  - Step 3, Unity's graphics thread: PopulateNextFrameDesc before each frame, SubmitCurrentFrame after it.
//    On the game thread, XRDisplaySubsystem::GetRenderPassCount should become 2 once frames flow.
//  - Step 4: our OpenXR swapchain images are wrapped as Unity XR textures (CreateTexture with the GL texture
//    name as nativePtr) and handed out as the two render passes (multi-pass). PopulateNextFrameDesc begins
//    the OpenXR frame and acquires both images; SubmitCurrentFrame releases them and ends the frame with a
//    projection layer. A sampled frame is pre-cleared to magenta and a 5x5 pixel grid per eye read back after
//    Unity rendered: anything but magenta means Unity drew into our swapchain. The swapchain colour format follows
//    the project's colour space (choose_swapchain_format; debug.zomg.xr.a.format). xr_route_a_diag.cpp logs the
//    cameras and URP's XR layout decisions (debug.zomg.xr.a.diag). The pixel check gives a verdict per eye and flags an
//    eye whose 25 samples match its previous check (redrawn identically: not head-tracked).
//  - UI sink (debug.zomg.xr.a.uisink, default on): a third, last render pass into a small texture of ours, so the
//    engine's Screen Space Overlay UI pass, which draws into whatever the last XR pass left bound, misses eye 1 (A1m).
//  - World scale (debug.zomg.xr.a.worldscale, default auto: camera distance / 1 m, M2.3): game units per metre for the
//    head pose we hand Unity.
//  - Frame pacing (M2.3): CPU/GPU levels via XR_EXT_performance_settings on every new session (debug.zomg.xr.a.perf,
//    default sustained_high), an optional refresh request (debug.zomg.xr.a.refresh), and "xr-a: pacing" lines once a
//    second for 20 s after each graphics-thread Start (graphics and game thread).
//  - Passthrough (debug.zomg.xr.a.passthrough, default 1; needs an APK patched with --passthrough, else the runtime
//    doesn't offer XR_FB_passthrough and frames stay opaque): xr_session.cpp submits a passthrough layer under the
//    projection layer, which then blends by its alpha. Unity's eye images come out opaque where nothing is drawn (A1m
//    samples: rgba(0,0,0,255)), so by default (debug.zomg.xr.a.passthrough.alpha=key) SubmitCurrentFrame runs a colour
//    key over each eye image after Unity rendered: one full-screen triangle, alpha-only writes, reading the pixel with
//    GL_EXT_shader_framebuffer_fetch: alpha = smoothstep(k, k + 8/255, max(r, g, b)) with k from
//    debug.zomg.xr.a.passthrough.key (0-200, default 4, in 1/255). Near-black becomes see-through. alpha=unity skips
//    the key and trusts Unity's alpha (to test whether the game's clear can be made alpha 0 instead).
//  - Pause/resume (A1n): Unity stops the display subsystem on an activity pause (graphics-thread Stop, lifecycle Stop)
//    and starts it again on resume, keeping its EGL context. gfx_stop tears down everything GL-side (the Unity XR
//    textures via DestroyTexture, the UI sink, the passthrough key, the cached FBOs) and, by default
//    (debug.zomg.xr.a.restart=session), the OpenXR session and swapchains (the instance stays). The first
//    PopulateNextFrameDesc after Start makes a new session and wraps its images again. A context that changed across
//    the pause ends route A (flat game). An OpenXR session that ends and restarts without a Stop (STOPPING, then READY)
//    gets its images wrapped again too.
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
//    the flat camera again; graphics-thread Stop then ends our OpenXR use if PopulateNextFrameDesc didn't.
//  - if no display subsystem was ever created (a failure in step 1 or in Create), no provider callback can run,
//    so the game thread ends our OpenXR use itself (the instance only) and route A stops there.
//  The game keeps running either way.
// Icall signatures (verify_icall): only called if il2cpp_resolve_icall found the icall. If the managed declaration
// survived stripping it must match (one System.IntPtr parameter, the expected return type); if it was stripped
// (as in v57.4), we log a warning and rely on the UnityCsReference 6000.3 declaration instead.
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
std::atomic<int> g_gfx_start_count{0};  // graphics-thread Start calls; the game thread opens a pacing window on each
std::atomic<uint64_t> g_populate{0}, g_submit{0}, g_layers{0}, g_frames_out{0};
std::atomic<bool> g_failed{false};  // gfx thread asks the game thread to stop the subsystem
std::atomic<bool> g_created{false};  // SubsystemDescriptorBindings::Create returned a subsystem
bool g_skip_present = true;         // debug.zomg.xr.a.skippresent (default 1)
// debug.zomg.xr.a.format: auto (default: UNORM swapchain in gamma projects or when the colour space is unknown,
// sRGB in linear ones), unorm, srgb, or srgb-noflag (sRGB swapchain, but the Unity XR textures are created without
// kUnityXRRenderTextureFlagsSRGB). Decided on the game thread before Create; read on the graphics thread later.
enum class FormatMode { Auto, Unorm, Srgb, SrgbNoFlag };
FormatMode g_format_mode = FormatMode::Auto;  // set in route_a_early_init, before our threads exist
std::atomic<bool> g_srgb_flag_off{false};      // set before Create; read in make_textures (graphics thread)
// debug.zomg.xr.a.uisink (default 1): hand Unity a third, last render pass into a small texture of ours that nothing
// displays. With an XR display active, URP leaves Screen Space Overlay UI to the engine (AdjustUIOverlayOwnership:
// "the overlay should not be visible in HMD eyes, only when mirroring"), and URP's mirror view is compiled out on
// Android (XRMirrorView.RenderMirrorView returns early there). The engine then draws that UI into whatever target the
// last XR pass left bound: with two passes, eye 1's swapchain image (A1m: a full-screen, head-locked freeze-frame of
// CommonBackgroundScreen's 'BG' overlay canvas, whose RawImage still shows the mainRTT that notarget stopped
// updating). The sink pass becomes that last target. Its culling and view pose sit far outside the world with a tiny
// frustum, so it draws (almost) nothing itself. Unity XR SDK: up to kUnityXRMaxNumRenderPasses = 4 passes; an extra
// pass for an "external view" is a documented use (IUnityXRDisplay.h).
bool g_ui_sink = true;  // set in route_a_early_init
// debug.zomg.xr.a.worldscale (default auto): game units per real metre. Multiplies the eye positions (head motion and
// IPD alike) we give Unity, so the game world is seen as a model at 1/scale size. A number in [0.01, 10000] is used as
// is (1 = the M2.2 behaviour: metres applied 1:1, content ~900 m away and head-locked in feel). auto (M2.3): once, on
// the game thread, scale = (main camera to world origin distance in game units) / kAutoViewM, so the board appears
// about 1 m away and walking or leaning gives real parallax and stereo (A1n: camera at (0,-510,-726) -> ~887). Until
// then, and if the camera can't be read, kAutoScaleFallback (the v57.4 main-menu value) is used. Written on the game
// thread, read on the graphics thread: atomic.
constexpr float kAutoViewM = 1.0f;
constexpr float kAutoScaleFallback = 887.0f;  // |(0, -510, -726)|, A1n main-menu camera
std::atomic<float> g_world_scale{kAutoScaleFallback};  // set in route_a_early_init, then by resolve_auto_world_scale
bool g_world_scale_auto = true;                        // set in route_a_early_init
constexpr int kSinkSize = 256;
// debug.zomg.xr.a.passthrough (default 1) and its alpha source; all set in route_a_early_init.
bool g_passthrough = true;
bool g_pt_key = true;      // debug.zomg.xr.a.passthrough.alpha: key (default) or unity
int g_pt_key_level = 4;    // debug.zomg.xr.a.passthrough.key, in 1/255
// debug.zomg.xr.a.restart: what graphics-thread Stop (activity pause) tears down. session (default): the Unity XR
// textures, our GL objects, and the OpenXR session with its swapchains (split_reset_session; the instance is kept), so
// the first PopulateNextFrameDesc after Start makes a new session and wraps its new images. textures: the Unity XR
// textures and our GL objects only; the session and swapchains survive and their images are wrapped again (to bisect).
enum class RestartMode { Session, Textures };
RestartMode g_restart = RestartMode::Session;  // set in route_a_early_init
// debug.zomg.xr.a.pixelcheck (default 0; 1 re-enables it, suspected trigger of the A1n/A1q driver crash): the sampled magenta pre-clear and 5x5 readback. 0 = never touch the eye
// images except for the passthrough key (to bisect a crash that follows a sampled frame).
bool g_pixel_check = false;  // set in route_a_early_init

void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void fail(const char *fmt, ...) {
  char why[384];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(why, sizeof why, fmt, ap);
  va_end(ap);
  bool was = g_failed.exchange(true);
  if (!was) {
    LOGE("xr-a: FAILED: %s %s", why,
         g_created.load() ? "(the display subsystem will be stopped from the game thread)"
                          : "(no display subsystem was created; route A stops here)");
  }
}

// ---- Pose and projection: OpenXR (right-handed, -Z forward) to Unity (left-handed, +Z forward).
// `scale`: game units per metre (debug.zomg.xr.a.worldscale), applied to the position only.
UnityXRPose to_unity(const XrPosef &p, float scale) {
  UnityXRPose u{};
  u.position = {p.position.x * scale, p.position.y * scale, -p.position.z * scale};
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
  bool sample_this_frame = false;
  int samples_logged = 0;
  // Per-eye staleness: FNV-1a of the 25 samples at the previous check, that check's frame, and the first frame
  // the current samples were seen (0 = none yet).
  uint64_t prev_hash[2] = {0, 0};
  uint64_t prev_frame[2] = {0, 0}, same_since[2] = {0, 0};
  // UI sink pass (debug.zomg.xr.a.uisink): our own GL texture, wrapped as a Unity XR texture.
  GLuint sink_gl = 0;
  UnityXRRenderTextureId sink_tex = 0;
  bool sink_ok = false;
  // Passthrough colour key (debug.zomg.xr.a.passthrough.alpha=key): program and empty VAO in Unity's context.
  GLuint key_prog = 0, key_vao = 0;
  GLint key_uniform = -1;
  bool key_tried = false, key_ok = false, key_logged = false;
  uint64_t keyed_frames = 0;
  // Pause/resume (A1n). The EGL context our own GL objects (sink texture, key program and VAO) were made in: they are
  // deleted only while it is current, and forgotten otherwise. The FBO cache (fbo_for) follows the same rule.
  EGLContext gl_ctx = EGL_NO_CONTEXT;
  int starts = 0;           // graphics-thread Start calls (2+ = restarts after a Stop)
  int stops = 0;            // graphics-thread Stop calls
  int wraps = 0;            // make_textures calls that succeeded
  uint32_t wrap_ends = 0;   // split_session_ends() when the textures were wrapped
  uint64_t epoch_frames = 0;  // frames handed to Unity since the last graphics-thread Start
  int64_t last_log_ns = 0;
  uint64_t passes_frames = 0;  // frames handed to Unity with the eye render passes (2, + the UI sink)
  double wait_ms_sum = 0;
  uint64_t wait_n = 0;
  // Pacing window (M2.3): one line a second for kPaceSecs after each graphics-thread Start (see log_pacing).
  int64_t pace_start_ns = 0, pace_next_ns = 0;
  int pace_secs = 0;  // lines logged in this window
  int64_t last_wait_return_ns = 0;
  uint64_t pace_frames = 0, pace_late = 0;  // frames; intervals > 1.5 x the predicted period
  double pace_iv_sum_ms = 0, pace_iv_max_ms = 0, pace_wait_sum_ms = 0;
  uint64_t pace_iv_n = 0;
  double pace_pp_min_ms = 0, pace_pp_max_ms = 0;
};
Gfx gx;
constexpr int kPaceSecs = 20;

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

// FBO cache (M2.3): one FBO of ours per texture we touch (each wrapped swapchain image, and the UI sink), made lazily
// on first use with that texture as its only attachment, then reused every frame (A1r: the old per-use
// glGen/glDeleteFramebuffers ran twice per frame for the passthrough key). All of them are deleted together in
// free_fbos(), which runs wherever the textures they point at go away: destroy_unity_textures (graphics-thread Stop,
// before_teardown right before the swapchains are destroyed, and the re-wrap after a session end). So no FBO of ours
// survives a pause/resume or outlives its texture (an FBO still attached to a deleted texture would keep it alive).
// They are made in Unity's context and deleted only while it is current (note_gl_ctx / gl_ctx_current), else forgotten.
constexpr int kMaxFbos = 2 * kMaxImages + 1;
struct FboSlot {
  GLuint tex = 0, fbo = 0;
};
FboSlot g_fbos[kMaxFbos];  // graphics thread only
int g_fbo_count = 0;
uint64_t g_fbo_made = 0, g_fbo_freed = 0;  // totals, for the Stop log line
bool g_fbo_full_logged = false;

void note_gl_ctx();
bool gl_ctx_current();

// The cached FBO for `tex`, made on first use; 0 if it could not be made (the caller then skips its GL work).
GLuint fbo_for(GLuint tex) {
  for (int i = 0; i < g_fbo_count; i++)
    if (g_fbos[i].tex == tex) return g_fbos[i].fbo;
  if (g_fbo_count >= kMaxFbos) {
    if (!g_fbo_full_logged) LOGW("xr-a: FBO cache full (%d); texture %u is skipped", kMaxFbos, tex);
    g_fbo_full_logged = true;
    return 0;
  }
  GLuint fbo = 0;
  glGenFramebuffers(1, &fbo);
  if (fbo == 0) return 0;
  note_gl_ctx();
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  const GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);  // the caller's GlSave rebinds Unity's FBOs
  if (st != GL_FRAMEBUFFER_COMPLETE) {
    LOGW("xr-a: FBO for texture %u is incomplete (0x%x); not cached, that texture is skipped", tex, st);
    glDeleteFramebuffers(1, &fbo);
    return 0;
  }
  g_fbos[g_fbo_count++] = {tex, fbo};
  g_fbo_made++;
  if (g_fbo_count == 1) {  // once per wrap
    LOGI("xr-a: FBO cache: first FBO made (%u for texture %u); one per texture, reused until the textures go", fbo, tex);
  }
  return fbo;
}

// Deletes every cached FBO (only in the context they were made in; otherwise forgets them). Idempotent.
void free_fbos() {
  if (g_fbo_count == 0) return;
  const bool ours = gl_ctx_current();
  if (!ours) {
    LOGW("xr-a: FBO cache: EGL context changed (%p -> %p); forgetting %d FBO name(s)", gx.gl_ctx,
         eglGetCurrentContext(), g_fbo_count);
  }
  for (int i = 0; i < g_fbo_count; i++) {
    if (ours && g_fbos[i].fbo != 0) glDeleteFramebuffers(1, &g_fbos[i].fbo);
    g_fbos[i] = FboSlot{};
  }
  g_fbo_freed += static_cast<uint64_t>(g_fbo_count);
  LOGI("xr-a: FBO cache: %s %d FBO(s) (made %" PRIu64 ", freed %" PRIu64 " in total)", ours ? "deleted" : "forgot",
       g_fbo_count, g_fbo_made, g_fbo_freed);
  g_fbo_count = 0;
}

// Binds the cached FBO for `tex` as GL_FRAMEBUFFER for one use (inside a GlSave, which restores Unity's bindings
// afterwards). ok() is false if there is no usable FBO: the caller then does nothing.
struct BoundFbo {
  GLuint fbo = 0;
  explicit BoundFbo(GLuint tex) {
    fbo = fbo_for(tex);
    if (fbo != 0) glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  }
  ~BoundFbo() {
    if (fbo != 0) glBindFramebuffer(GL_FRAMEBUFFER, 0);  // GlSave's destructor (outer scope) then rebinds Unity's
  }
  bool ok() const { return fbo != 0; }
  BoundFbo(const BoundFbo &) = delete;
  BoundFbo &operator=(const BoundFbo &) = delete;
};

// Records the context our long-lived GL objects belong to (all are made on Unity's graphics thread, in its context).
void note_gl_ctx() {
  const EGLContext cur = eglGetCurrentContext();
  if (gx.gl_ctx == EGL_NO_CONTEXT) {
    gx.gl_ctx = cur;
  } else if (gx.gl_ctx != cur) {
    LOGW("xr-a: GL objects made in two EGL contexts (%p, now %p); the older ones are forgotten at the next Stop",
         gx.gl_ctx, cur);
    gx.gl_ctx = cur;
  }
}
bool gl_ctx_current() { return gx.gl_ctx != EGL_NO_CONTEXT && eglGetCurrentContext() == gx.gl_ctx; }

void clear_magenta_tex(GLuint tex) {
  GlSave save;
  BoundFbo fbo(tex);
  if (!fbo.ok()) return;
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_RASTERIZER_DISCARD);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glClearColor(1, 0, 1, 1);
  glClear(GL_COLOR_BUFFER_BIT);
}
void clear_magenta(int eye) { clear_magenta_tex(gx.img[eye][gx.frame.idx[eye]]); }

// Pixel check: a kGrid x kGrid grid of single pixels at the cell centres of one eye's image (row 0 at the bottom,
// GL convention). 25 1x1 reads on a sampled frame only; the first one waits for Unity's rendering to finish.
constexpr int kGrid = 5;
struct Grid {
  uint8_t px[kGrid * kGrid][4] = {};
  bool gl_error = false;
};
void read_grid_tex(GLuint tex, int w, int h, Grid *g) {
  GlSave save;
  for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; ++i) {
  }  // bounded: a lost/robust context can return errors forever
  BoundFbo fbo(tex);
  if (!fbo.ok()) {
    g->gl_error = true;
    return;
  }
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  for (int gy = 0; gy < kGrid; gy++) {
    for (int gxi = 0; gxi < kGrid; gxi++) {
      const int x = (2 * gxi + 1) * w / (2 * kGrid), y = (2 * gy + 1) * h / (2 * kGrid);
      glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, g->px[gy * kGrid + gxi]);
    }
  }
  g->gl_error = glGetError() != GL_NO_ERROR;
}
void read_grid(int eye, Grid *g) {
  read_grid_tex(gx.img[eye][gx.frame.idx[eye]], gx.sc[eye].width, gx.sc[eye].height, g);
}
// FNV-1a 64 over the 25 RGBA samples: tells "same pixels as the last check" apart from "redrawn".
uint64_t grid_hash(const Grid &g) {
  uint64_t h = 1469598103934665603ULL;
  for (const auto &px : g.px) {
    for (uint8_t b : px) {
      h ^= b;
      h *= 1099511628211ULL;
    }
  }
  return h;
}
bool is_magenta(const uint8_t *p) { return p[0] > 240 && p[1] < 16 && p[2] > 240; }

// ---- Passthrough colour key (graphics thread, Unity's context current). See the header comment.
bool gl_has_ext(const char *name) {
  GLint n = 0;
  glGetIntegerv(GL_NUM_EXTENSIONS, &n);
  for (GLint i = 0; i < n; i++) {
    const auto *e = reinterpret_cast<const char *>(glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
    if (e != nullptr && std::strcmp(e, name) == 0) return true;
  }
  return false;
}

GLuint compile(GLenum type, const char *src, const char *what) {
  GLuint sh = glCreateShader(type);
  glShaderSource(sh, 1, &src, nullptr);
  glCompileShader(sh);
  GLint ok = GL_FALSE;
  glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
  if (ok != GL_TRUE) {
    char info[256] = {};
    glGetShaderInfoLog(sh, sizeof info, nullptr, info);
    LOGW("xr-a: passthrough key: %s shader failed to compile: %s", what, info);
    glDeleteShader(sh);
    return 0;
  }
  return sh;
}

// Lazily, once. On any failure the key stays off (passthrough then shows only where Unity's alpha is below 1).
void make_key() {
  gx.key_tried = true;
  if (!gl_has_ext("GL_EXT_shader_framebuffer_fetch")) {
    LOGW("xr-a: passthrough key: GL_EXT_shader_framebuffer_fetch missing; no colour key, Unity's alpha is used as is");
    return;
  }
  // Full-screen triangle from gl_VertexID; no attributes.
  static const char *kVs =
      "#version 300 es\n"
      "void main() {\n"
      "  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
      "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
      "}\n";
  static const char *kFs =
      "#version 300 es\n"
      "#extension GL_EXT_shader_framebuffer_fetch : require\n"
      "precision mediump float;\n"
      "uniform vec2 u_key;\n"
      "inout vec4 o_col;\n"
      "void main() {\n"
      "  float m = max(o_col.r, max(o_col.g, o_col.b));\n"
      "  o_col = vec4(o_col.rgb, smoothstep(u_key.x, u_key.y, m));\n"
      "}\n";
  GLint prev_prog = 0, prev_vao = 0;
  glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
  glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prev_vao);
  GLuint vs = compile(GL_VERTEX_SHADER, kVs, "vertex"), fs = vs ? compile(GL_FRAGMENT_SHADER, kFs, "fragment") : 0;
  if (vs == 0 || fs == 0) {
    if (vs) glDeleteShader(vs);
    return;
  }
  GLuint prog = glCreateProgram();
  glAttachShader(prog, vs);
  glAttachShader(prog, fs);
  glLinkProgram(prog);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint ok = GL_FALSE;
  glGetProgramiv(prog, GL_LINK_STATUS, &ok);
  if (ok != GL_TRUE) {
    char info[256] = {};
    glGetProgramInfoLog(prog, sizeof info, nullptr, info);
    LOGW("xr-a: passthrough key: program failed to link: %s", info);
    glDeleteProgram(prog);
    return;
  }
  note_gl_ctx();
  gx.key_prog = prog;
  gx.key_uniform = glGetUniformLocation(prog, "u_key");
  glGenVertexArrays(1, &gx.key_vao);
  const float lo = static_cast<float>(g_pt_key_level) / 255.0f, hi = static_cast<float>(g_pt_key_level + 8) / 255.0f;
  glUseProgram(prog);
  glUniform2f(gx.key_uniform, lo, hi);  // program state: set once
  glUseProgram(static_cast<GLuint>(prev_prog));
  glBindVertexArray(static_cast<GLuint>(prev_vao));
  gx.key_ok = gx.key_uniform >= 0 && gx.key_vao != 0;
  LOGI("xr-a: passthrough key: %s (framebuffer fetch; alpha = smoothstep(%d/255, %d/255, max(r,g,b)), alpha-only "
       "writes)",
       gx.key_ok ? "ready" : "FAILED (no u_key uniform or VAO)", g_pt_key_level, g_pt_key_level + 8);
}

// Only in the context the key was made in; otherwise the names are forgotten (deleting them in another context could
// free that context's objects). Always leaves the key off and ready to be made again (key_tried = false).
void free_key() {
  if (gl_ctx_current()) {
    if (gx.key_prog != 0) glDeleteProgram(gx.key_prog);
    if (gx.key_vao != 0) glDeleteVertexArrays(1, &gx.key_vao);
  } else if (gx.key_prog != 0 || gx.key_vao != 0) {
    LOGW("xr-a: passthrough key: EGL context changed (%p -> %p); forgetting program %u and VAO %u", gx.gl_ctx,
         eglGetCurrentContext(), gx.key_prog, gx.key_vao);
  }
  gx.key_prog = gx.key_vao = 0;
  gx.key_uniform = -1;
  gx.key_ok = false;
  gx.key_tried = false;
}

// One full-screen, alpha-only pass over a texture (after Unity rendered it, before it is released).
void key_tex(GLuint tex, int w, int h) {
  GlSave save;
  BoundFbo fbo(tex);
  if (!fbo.ok()) return;
  GLint prog = 0, vao = 0, vp[4] = {};
  glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
  glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
  glGetIntegerv(GL_VIEWPORT, vp);
  const GLboolean blend = glIsEnabled(GL_BLEND), depth = glIsEnabled(GL_DEPTH_TEST),
                  stencil = glIsEnabled(GL_STENCIL_TEST), cull = glIsEnabled(GL_CULL_FACE),
                  a2c = glIsEnabled(GL_SAMPLE_ALPHA_TO_COVERAGE);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_RASTERIZER_DISCARD);
  glDisable(GL_BLEND);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_STENCIL_TEST);
  glDisable(GL_CULL_FACE);
  glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
  glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
  glViewport(0, 0, w, h);
  glUseProgram(gx.key_prog);
  glBindVertexArray(gx.key_vao);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glBindVertexArray(static_cast<GLuint>(vao));
  glUseProgram(static_cast<GLuint>(prog));
  glViewport(vp[0], vp[1], vp[2], vp[3]);
  blend ? glEnable(GL_BLEND) : glDisable(GL_BLEND);
  depth ? glEnable(GL_DEPTH_TEST) : glDisable(GL_DEPTH_TEST);
  stencil ? glEnable(GL_STENCIL_TEST) : glDisable(GL_STENCIL_TEST);
  cull ? glEnable(GL_CULL_FACE) : glDisable(GL_CULL_FACE);
  a2c ? glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE) : glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
}

// The UI sink (debug.zomg.xr.a.uisink): a kSinkSize^2 RGBA8 GL texture of ours in Unity's context (current here),
// wrapped like the eye images. Any failure only turns the sink off (2 passes, as before).
void make_sink() {
  GLint prev = 0;
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
  for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; ++i) {
  }
  glGenTextures(1, &gx.sink_gl);
  note_gl_ctx();
  glBindTexture(GL_TEXTURE_2D, gx.sink_gl);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, kSinkSize, kSinkSize);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  const GLenum err = glGetError();
  glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev));
  if (gx.sink_gl == 0 || err != GL_NO_ERROR) {
    LOGW("xr-a: UI sink: GL texture failed (GL error 0x%x); 2 render passes only, overlay UI stays in eye 1", err);
    if (gx.sink_gl != 0) glDeleteTextures(1, &gx.sink_gl);
    gx.sink_gl = 0;
    return;
  }
  Zeroed<UnityXRRenderTextureDesc> zd;
  UnityXRRenderTextureDesc &d = zd.v;
  d.colorFormat = kUnityXRRenderTextureFormatRGBA32;
  d.color.nativePtr = reinterpret_cast<void *>(static_cast<uintptr_t>(gx.sink_gl));
  d.depthFormat = kUnityXRDepthTextureFormat24bitOrGreater;
  d.width = kSinkSize;
  d.height = kSinkSize;
  d.textureArrayLength = 0;
  d.flags = kUnityXRRenderTextureFlagsAutoResolve;
  UnityXRRenderTextureId id = 0;
  const UnitySubsystemErrorCode e = g_display->CreateTexture(g_handle.load(), &d, &id);
  if (e != kUnitySubsystemErrorCodeSuccess) {
    LOGW("xr-a: UI sink: CreateTexture returned %d; 2 render passes only, overlay UI stays in eye 1", e);
    glDeleteTextures(1, &gx.sink_gl);
    gx.sink_gl = 0;
    return;
  }
  gx.sink_tex = id;
  gx.sink_ok = true;
  LOGI("xr-a: UI sink: on: render pass 2 -> Unity XR texture %u (GL %u, %dx%d), posed outside the world; Screen Space "
       "Overlay UI should land there instead of eye 1 (debug.zomg.xr.a.uisink=0 turns it off)",
       id, gx.sink_gl, kSinkSize, kSinkSize);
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
    // Only with an sRGB swapchain, and not in srgb-noflag mode. In a gamma project Unity refuses sRGB
    // RenderTextures ("sRGB formats are not supported in gamma mode, fallback to a UNorm format", run A1g).
    const bool srgb = gx.sc[eye].format == GL_SRGB8_ALPHA8 && !g_srgb_flag_off.load();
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
  gx.wraps++;
  gx.wrap_ends = split_session_ends();
  if (g_ui_sink) make_sink();
  LOGI("xr-a: step 4: wrapped the swapchain images as Unity XR textures (wrap #%d, graphics-thread Start #%d): eye0 "
       "%u x %dx%d, eye1 %u x %dx%d, format 0x%" PRIx64 "%s; ids eye0[0]=%u eye1[0]=%u",
       gx.wraps, gx.starts, gx.count[0], gx.sc[0].width, gx.sc[0].height, gx.count[1], gx.sc[1].width, gx.sc[1].height,
       gx.sc[0].format,
       gx.sc[0].format != GL_SRGB8_ALPHA8 ? " (UNORM; sRGB flag off)"
       : g_srgb_flag_off.load()           ? " (sRGB swapchain; sRGB flag OFF: srgb-noflag)"
                                          : " (sRGB flag set)",
       gx.tex[0][0], gx.tex[1][0]);
  return true;
}

// Ends the texture handshake with Unity: DestroyTexture for every Unity XR texture we made (eye images and the UI
// sink), then our sink GL texture (only in the context it was made in). Idempotent; textures_made = false, so the next
// PopulateNextFrameDesc wraps the swapchain images again. Unity's graphics thread, inside one of our provider callbacks
// (DestroyTexture is documented as safe on the gfx thread, IUnityXRDisplay.h). Called:
//  - as split_ensure_session's before_teardown, right before xr_session destroys the swapchains (and with them the GL
//    images our Unity textures wrap), with the session's (= Unity's) context current. Not on the leak path: the images
//    then stay valid, and so do Unity's textures;
//  - from graphics-thread Stop ("Do tear down here", IUnityXRDisplay.h), so nothing Unity built for our textures
//    survives a Stop/Start (pause/resume, A1n);
//  - from PopulateNextFrameDesc when the session ended and restarted since the wrap (split_session_ends changed).
void destroy_unity_textures(void *) {
  free_fbos();  // before the textures they are attached to (swapchain images, the sink) go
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
  if (gx.sink_ok) {
    gx.sink_ok = false;
    if (g_display != nullptr && g_display->DestroyTexture(g_handle.load(), gx.sink_tex) == kUnitySubsystemErrorCodeSuccess) {
      n++;
    } else {
      bad++;
    }
  }
  if (gx.sink_gl != 0) {
    if (gl_ctx_current()) {
      glDeleteTextures(1, &gx.sink_gl);  // ours, in Unity's (= the session's) context
    } else {
      LOGW("xr-a: UI sink: EGL context changed (%p -> %p); forgetting GL texture %u", gx.gl_ctx, eglGetCurrentContext(),
           gx.sink_gl);
    }
  }
  gx.sink_gl = 0;
  gx.textures_made = false;
  if (n + bad > 0) LOGI("xr-a: destroyed %d Unity XR texture(s) (%d failed); they are wrapped again before the next "
                        "frame with XR passes", n, bad);
}

void fill_passes(UnityXRNextFrameDesc *next) {
  const float scale = g_world_scale.load(std::memory_order_relaxed);  // one value for both eyes of a frame
  for (int eye = 0; eye < 2; eye++) {
    auto &rp = next->renderPasses[eye];
    rp.textureId = gx.tex[eye][gx.frame.idx[eye]];
    rp.cullingPassIndex = static_cast<uint32_t>(eye);
    rp.renderParamsCount = 1;
    auto &p = rp.renderParams[0];
    // Documented as the eye pose in device-anchor (head) space, with head tracking applied through an input
    // subsystem. We have no input subsystem and the game camera is not tracked, so the spike folds the head
    // pose in: the eye pose in OpenXR LOCAL space, relative to the game camera (rotation and translation; Unity
    // computes the view from camera transform x this pose). The translation is in metres, the game's units are
    // not (A1m: walking moved nothing visibly), hence debug.zomg.xr.a.worldscale.
    p.deviceAnchorToEyePose = to_unity(gx.frame.views[eye].pose, scale);
    p.projection = to_unity(gx.frame.views[eye].fov);
    p.occlusionMeshId = 0;
    p.textureArraySlice = 0;
    p.viewportRect = {0, 0, 1, 1};
    auto &cp = next->cullingPasses[eye];
    cp.deviceAnchorToCullingPose = p.deviceAnchorToEyePose;
    cp.projection = p.projection;
    cp.separation = 0.064f * scale;
  }
  next->renderPassesCount = 2;
  if (!gx.sink_ok) return;
  // UI sink: the last pass, so the engine's Screen Space Overlay UI (drawn after all XR passes into the last bound
  // target) lands here. Posed 100 km below the camera with a ~1 degree frustum: it culls and draws (almost) nothing.
  auto &rp = next->renderPasses[2];
  rp.textureId = gx.sink_tex;
  rp.cullingPassIndex = 2;
  rp.renderParamsCount = 1;
  auto &p = rp.renderParams[0];
  p.deviceAnchorToEyePose = UnityXRPose{};
  p.deviceAnchorToEyePose.position = {0.0f, -100000.0f, 0.0f};
  p.deviceAnchorToEyePose.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
  p.projection.type = kUnityXRProjectionTypeHalfAngles;
  p.projection.data.halfAngles.left = -0.01f;
  p.projection.data.halfAngles.right = 0.01f;
  p.projection.data.halfAngles.top = 0.01f;
  p.projection.data.halfAngles.bottom = -0.01f;
  p.occlusionMeshId = 0;
  p.textureArraySlice = 0;
  p.viewportRect = {0, 0, 1, 1};
  auto &cp = next->cullingPasses[2];
  cp.deviceAnchorToCullingPose = p.deviceAnchorToEyePose;
  cp.projection = p.projection;
  cp.separation = 0.0f;
  next->renderPassesCount = 3;
}

// ---- Graphics-thread provider.
UnitySubsystemErrorCode UNITY_INTERFACE_API gfx_start(UnitySubsystemHandle, void *, UnityXRRenderingCapabilities *caps) {
  caps->noSinglePassRenderingSupport = true;  // multi-pass: one 2D texture per eye
  caps->invalidateRenderStateAfterEachCallback = true;  // the runtime and our pixel check touch GL state
  caps->skipPresentToMainScreen = g_skip_present;
  g_gfx_started = true;
  gx.starts++;
  // A new epoch: per-Start sampling (frames 1-3 again) and staleness checks restart, so a resume logs pixel checks
  // and the "first frame handed to Unity" line again.
  gx.epoch_frames = 0;
  gx.samples_logged = 0;  // each epoch gets its own pixel-check log budget
  gx.pace_start_ns = gx.pace_next_ns = now_ns();
  gx.pace_next_ns += 1'000'000'000LL;
  gx.pace_secs = 0;
  gx.last_wait_return_ns = 0;
  gx.pace_frames = gx.pace_late = gx.pace_iv_n = 0;
  gx.pace_iv_sum_ms = gx.pace_iv_max_ms = gx.pace_wait_sum_ms = gx.pace_pp_min_ms = gx.pace_pp_max_ms = 0;
  g_gfx_start_count.fetch_add(1);
  gx.first_passes_logged = false;
  for (int eye = 0; eye < 2; eye++) gx.prev_hash[eye] = gx.prev_frame[eye] = gx.same_since[eye] = 0;
  if (gx.starts > 1) {
    LOGI("xr-a: graphics-thread Start #%d (restart after Stop #%d; restart mode %s): textures wrapped=%d, session "
         "context current=%d",
         gx.starts, gx.stops, g_restart == RestartMode::Session ? "session" : "textures", gx.textures_made ? 1 : 0,
         split_context_current() ? 1 : 0);
  }
  char name[32] = {};
  pthread_getname_np(pthread_self(), name, sizeof name);
  const auto *ver = reinterpret_cast<const char *>(glGetString(GL_VERSION));
  int renderer = g_graphics ? static_cast<int>(g_graphics->GetRenderer()) : -1;
  LOGI("xr-a: step 2: graphics-thread Start (tid=%d '%s', EGL context %p, GL '%s', renderer %d, skipPresent=%d)",
       gettid(), name, eglGetCurrentContext(), ver ? ver : "-", renderer, g_skip_present ? 1 : 0);
  if (renderer != kUnityGfxRendererOpenGLES30) {  // unreachable after the step-1 and UnityPluginLoad checks
    fail("renderer %d, not GLES3 (11): this spike supports GLES only; launch with -e unity -force-gles", renderer);
  }
  return kUnitySubsystemErrorCodeSuccess;
}

void log_gfx_status(int64_t now) {
  if (now - gx.last_log_ns < kLogEveryNs) return;
  double secs = gx.last_log_ns ? static_cast<double>(now - gx.last_log_ns) / 1e9 : 0;
  gx.last_log_ns = now;
  if (secs == 0) return;
  LOGI("xr-a: gfx %.1fs: populate=%" PRIu64 " submit=%" PRIu64 " frames with XR passes=%" PRIu64
       " layers=%" PRIu64 " (total) | xrWaitFrame mean %.2f ms | unity swaps=%" PRIu64 "%s",
       secs, g_populate.load(), g_submit.load(), gx.passes_frames, g_layers.load(),
       gx.wait_n ? gx.wait_ms_sum / static_cast<double>(gx.wait_n) : 0.0, g_unity_swaps.load(),
       g_failed.load() ? " [failed]" : (xr_finished() ? " [xr off]" : ""));
  gx.wait_ms_sum = 0;
  gx.wait_n = 0;
}

// Pacing window, graphics thread. Per frame: the interval between successive xrWaitFrame returns (the frame cadence
// the runtime gives us), the time blocked in xrWaitFrame and the predicted display period. Once a second for kPaceSecs
// after each graphics-thread Start, one "xr-a: pacing" line with those, the display refresh and the perf levels.
// A1r (wake): VrApi FPS=36/72 VSnc=2 for ~16 s, our xrWaitFrame mean 21 ms instead of 7.7 ms. Interval ~27.8 ms with a
// predicted period of ~13.9 ms means we deliver late (the runtime then halves us); a predicted period of ~27.8 ms means
// the runtime itself chose every other vsync.
void pace_frame(const SplitFrame &f) {
  if (gx.pace_secs >= kPaceSecs || f.wait_return_ns == 0) return;
  const double pp = static_cast<double>(f.predicted_period_ns) / 1e6;
  gx.pace_frames++;
  gx.pace_wait_sum_ms += static_cast<double>(f.wait_ns) / 1e6;
  if (gx.pace_pp_min_ms == 0 || pp < gx.pace_pp_min_ms) gx.pace_pp_min_ms = pp;
  if (pp > gx.pace_pp_max_ms) gx.pace_pp_max_ms = pp;
  if (gx.last_wait_return_ns != 0) {
    const double iv = static_cast<double>(f.wait_return_ns - gx.last_wait_return_ns) / 1e6;
    gx.pace_iv_sum_ms += iv;
    gx.pace_iv_n++;
    if (iv > gx.pace_iv_max_ms) gx.pace_iv_max_ms = iv;
    if (pp > 0 && iv > 1.5 * pp) gx.pace_late++;
  }
  gx.last_wait_return_ns = f.wait_return_ns;
}

void log_pacing(int64_t now) {
  if (gx.pace_secs >= kPaceSecs || gx.pace_start_ns == 0 || now < gx.pace_next_ns) return;
  gx.pace_next_ns += 1'000'000'000LL;
  if (gx.pace_next_ns < now) gx.pace_next_ns = now + 1'000'000'000LL;  // after a stall, no burst of lines
  gx.pace_secs++;
  const PacingInfo pi = split_pacing_info();
  LOGI("xr-a: pacing: Start #%d t+%ds: frames %" PRIu64 ", xrWaitFrame interval mean %.2f max %.2f ms, late %" PRIu64
       " (>1.5x period), wait mean %.2f ms, predicted period %.2f..%.2f ms | refresh %.1f Hz | perf CPU/GPU %s "
       "(%s/%s; ext %s, session #%u), notifications %u (last CPU %d GPU %d)",
       gx.starts, gx.pace_secs, gx.pace_frames, gx.pace_iv_n ? gx.pace_iv_sum_ms / static_cast<double>(gx.pace_iv_n) : 0.0,
       gx.pace_iv_max_ms, gx.pace_late, gx.pace_frames ? gx.pace_wait_sum_ms / static_cast<double>(gx.pace_frames) : 0.0,
       gx.pace_pp_min_ms, gx.pace_pp_max_ms, static_cast<double>(pi.refresh_hz), perf_level_name(pi.level),
       res_str(XR_NULL_HANDLE, pi.cpu_result), res_str(XR_NULL_HANDLE, pi.gpu_result), pi.perf_ext ? "on" : "off",
       pi.sessions, pi.perf_events, pi.cpu_notif, pi.gpu_notif);
  gx.pace_frames = gx.pace_late = gx.pace_iv_n = 0;
  gx.pace_iv_sum_ms = gx.pace_iv_max_ms = gx.pace_wait_sum_ms = gx.pace_pp_min_ms = gx.pace_pp_max_ms = 0;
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
  const int64_t now = now_ns();
  log_gfx_status(now);
  log_pacing(now);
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
  // After a Stop/Start (pause/resume) Unity may have made a new EGL context: never wrap the session's GL images (names
  // of the old context) in it. Route A then fails cleanly (flat game): split_disable leaks the old objects.
  if (!split_context_current()) {
    fail("Unity's EGL context %p is not the OpenXR session's (changed across a pause/resume?)", eglGetCurrentContext());
    return kUnitySubsystemErrorCodeSuccess;
  }
  // The session ended and restarted (STOPPING, later READY) without a Stop/Start of the display subsystem (e.g. the
  // headset was taken off): hand Unity freshly wrapped textures rather than ones from before the session ended.
  if (gx.textures_made && gx.wrap_ends != split_session_ends()) {
    LOGI("xr-a: the OpenXR session ended (end #%u) since wrap #%d; wrapping the swapchain images again",
         split_session_ends(), gx.wraps);
    destroy_unity_textures(nullptr);
  }
  if (!gx.textures_made && !make_textures()) return kUnitySubsystemErrorCodeSuccess;
  if (!split_frame_begin(&gx.frame)) {
    if (xr_finished()) fail("OpenXR stopped or failed (see the 'xr:' lines above)");
    return kUnitySubsystemErrorCodeSuccess;  // session not running yet (IDLE/READY): no XR pass
  }
  gx.wait_ms_sum += static_cast<double>(gx.frame.wait_ns) / 1e6;
  gx.wait_n++;
  pace_frame(gx.frame);
  if (!gx.frame.ready[0] || !gx.frame.ready[1]) return kUnitySubsystemErrorCodeSuccess;  // shouldRender off
  if (gx.frame.idx[0] >= gx.count[0] || gx.frame.idx[1] >= gx.count[1]) {
    fail("acquired image index out of range (%u, %u)", gx.frame.idx[0], gx.frame.idx[1]);
    return kUnitySubsystemErrorCodeSuccess;
  }
  const uint64_t f = gx.passes_frames + 1;
  gx.epoch_frames++;
  // Frames 1-3 after each graphics-thread Start, then two consecutive frames every 600 (f % 600 == 0 and 1). With 3
  // images per swapchain a lone f % 600 == 0 sample always hits the same image index (A1m: image 2 every time); the
  // pair covers two indices. No magenta pre-clear after the cap, or with debug.zomg.xr.a.pixelcheck=0.
  gx.sample_this_frame =
      g_pixel_check && gx.samples_logged < 64 && (gx.epoch_frames <= 3 || f % 600 == 0 || f % 600 == 1);
  if (gx.sample_this_frame) {
    clear_magenta(0);
    clear_magenta(1);
    if (gx.sink_ok) clear_magenta_tex(gx.sink_gl);
  }
  fill_passes(next);
  gx.passes_frames = f;
  g_frames_out.store(f);
  if (!gx.first_passes_logged) {
    gx.first_passes_logged = true;
    const auto &v = gx.frame.views[0];
    LOGI("xr-a: step 4: first frame handed to Unity: %d render passes, tex ids %u/%u%s (images %u/%u), eye0 pose "
         "(%.2f, %.2f, %.2f) fov L%.2f R%.2f U%.2f D%.2f rad, predicted period %.2f ms, world scale %.3f",
         next->renderPassesCount, next->renderPasses[0].textureId, next->renderPasses[1].textureId,
         next->renderPassesCount > 2 ? " + UI sink" : "", gx.frame.idx[0], gx.frame.idx[1],
         static_cast<double>(v.pose.position.x), static_cast<double>(v.pose.position.y),
         static_cast<double>(v.pose.position.z), static_cast<double>(v.fov.angleLeft),
         static_cast<double>(v.fov.angleRight), static_cast<double>(v.fov.angleUp), static_cast<double>(v.fov.angleDown),
         static_cast<double>(gx.frame.predicted_period_ns) / 1e6, static_cast<double>(g_world_scale.load()));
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
    gx.samples_logged++;
    const uint64_t frame = gx.passes_frames;
    bool drawn[2] = {false, false}, fresh[2] = {false, false}, uniform[2] = {false, false};
    uint64_t stale_since[2] = {0, 0};
    for (int eye = 0; eye < 2; eye++) {
      Grid g;
      read_grid(eye, &g);
      constexpr int kN = kGrid * kGrid, kCentre = kN / 2;
      int other = 0, first = -1, second = -1;
      for (int i = 0; i < kN; i++) {
        if (is_magenta(g.px[i])) continue;
        other++;
        if (first < 0) {
          first = i;
        } else if (second < 0) {
          second = i;
        }
      }
      drawn[eye] = other > 0;
      uniform[eye] = true;  // one colour in all 25 cells (e.g. A1m eye0's black): staleness can't be judged
      for (int i = 1; i < kN; i++) uniform[eye] = uniform[eye] && std::memcmp(g.px[i], g.px[0], 4) == 0;
      // Staleness, per eye: the same 25 samples as at this eye's previous check (after our magenta pre-clear, so
      // Unity redrew them) means content that does not follow the head, e.g. screen-locked overlay UI.
      const uint64_t h = grid_hash(g);
      const bool same = drawn[eye] && gx.prev_frame[eye] != 0 && h == gx.prev_hash[eye];
      if (!same) gx.same_since[eye] = frame;
      fresh[eye] = drawn[eye] && !same;
      if (same) stale_since[eye] = gx.same_since[eye];
      char tag[96] = "";
      if (gx.prev_frame[eye] == 0 || !drawn[eye]) {
        snprintf(tag, sizeof tag, "%s", drawn[eye] ? " [first drawn check]" : "");
      } else if (same && uniform[eye]) {
        snprintf(tag, sizeof tag, " [uniform colour, same as frame %" PRIu64 "]", gx.prev_frame[eye]);
      } else if (same) {
        snprintf(tag, sizeof tag, " [UNCHANGED since frame %" PRIu64 "]", gx.same_since[eye]);
      } else {
        snprintf(tag, sizeof tag, " [changed since frame %" PRIu64 "]", gx.prev_frame[eye]);
      }
      gx.prev_hash[eye] = h;
      gx.prev_frame[eye] = frame;
      // Three samples: the centre, then the first two non-magenta cells (or, if none, the bottom-left and
      // top-right corners). Cell (cx,cy) with cy=0 at the bottom.
      const int s1 = first >= 0 && first != kCentre ? first : first >= 0 && second >= 0 ? second : 0;
      const int s2 = second >= 0 && second != kCentre && second != s1 ? second : kN - 1;
      auto c = [&](int i, int k) { return static_cast<unsigned>(g.px[i][k]); };
      const auto &pp = gx.frame.views[eye].pose.position;
      LOGI("xr-a: %s eye%d grid %dx%d after Unity rendered (frame %" PRIu64 ", image %u): %d/%d not magenta | "
           "centre rgba(%u,%u,%u,%u) cell(%d,%d) rgba(%u,%u,%u,%u) cell(%d,%d) rgba(%u,%u,%u,%u) | hash %016" PRIx64
           "%s | LOCAL eye pos (%.3f, %.3f, %.3f) m%s",
           other > 0 ? "step 4: PIXELS:" : "pixel check:", eye, kGrid, kGrid, frame, gx.frame.idx[eye], other,
           kN, c(kCentre, 0), c(kCentre, 1), c(kCentre, 2), c(kCentre, 3), s1 % kGrid, s1 / kGrid, c(s1, 0), c(s1, 1),
           c(s1, 2), c(s1, 3), s2 % kGrid, s2 / kGrid, c(s2, 0), c(s2, 1), c(s2, 2), c(s2, 3), h, tag,
           static_cast<double>(pp.x), static_cast<double>(pp.y), static_cast<double>(pp.z),
           g.gl_error ? " [GL error during readback]" : "");
    }
    int sink_other = -1;
    bool sink_varied = false;
    if (gx.sink_ok) {
      Grid g;
      read_grid_tex(gx.sink_gl, kSinkSize, kSinkSize, &g);
      sink_other = 0;
      int distinct = 1;  // colours among the 25 samples (capped count, O(25^2))
      for (int i = 0; i < kGrid * kGrid; i++) {
        sink_other += is_magenta(g.px[i]) ? 0 : 1;
        bool seen = false;
        for (int j = 0; j < i && !seen; j++) seen = std::memcmp(g.px[i], g.px[j], 4) == 0;
        if (i > 0 && !seen) distinct++;
      }
      sink_varied = distinct > 1;
      // URP's own camera clear fills the sink with one colour; varied samples mean something was drawn on top (the
      // overlay UI, as its frustum sees nothing of the world).
      LOGI("xr-a: UI sink grid after Unity rendered (frame %" PRIu64 "): %d/25 not magenta, %d distinct colour(s) "
           "(%s) | centre rgba(%u,%u,%u,%u) | hash %016" PRIx64 "%s",
           frame, sink_other, distinct,
           sink_other == 0 ? "not rendered" : sink_varied ? "content on top of the clear: overlay UI landed here" : "camera clear only",
           g.px[12][0], g.px[12][1], g.px[12][2], g.px[12][3], grid_hash(g), g.gl_error ? " [GL error during readback]" : "");
    }
    auto verdict = [&](int eye) -> std::string {
      char b[96];
      if (!drawn[eye]) return "still magenta (not drawn)";
      if (fresh[eye]) return "drawn, new content";
      if (uniform[eye]) return "drawn, one uniform colour (staleness not judged)";
      snprintf(b, sizeof b, "drawn, but the SAME samples since frame %" PRIu64 " (static or head-locked)", stale_since[eye]);
      return b;
    };
    LOGI("xr-a: pixel check frame %" PRIu64 ": eye0 %s; eye1 %s%s", frame, verdict(0).c_str(), verdict(1).c_str(),
         sink_other < 0 ? "" : sink_other == 0 ? "; UI sink not rendered" : sink_varied ? "; UI sink has content (overlay UI)"
                                                                                       : "; UI sink: camera clear only");
  }
  if (both && g_pt_key && passthrough_active()) {
    if (!gx.key_tried) make_key();
    if (gx.key_ok) {
      for (int eye = 0; eye < 2; eye++) key_tex(gx.img[eye][gx.frame.idx[eye]], gx.sc[eye].width, gx.sc[eye].height);
      gx.keyed_frames++;
      // Sampled frames: what the compositor gets after the key (the grid lines above show Unity's own alpha).
      if (gx.sample_this_frame || !gx.key_logged) {
        gx.key_logged = true;
        int clear[2] = {0, 0};
        unsigned centre_a[2] = {0, 0};
        for (int eye = 0; eye < 2; eye++) {
          Grid g;
          read_grid(eye, &g);
          for (const auto &px : g.px) clear[eye] += px[3] < 128 ? 1 : 0;
          centre_a[eye] = g.px[kGrid * kGrid / 2][3];
        }
        LOGI("xr-a: passthrough key: frame %" PRIu64 " (keyed frames %" PRIu64 "): see-through cells eye0 %d/25, eye1 "
             "%d/25; centre alpha %u/%u",
             gx.passes_frames, gx.keyed_frames, clear[0], clear[1], centre_a[0], centre_a[1]);
      }
    }
  }
  gx.sample_this_frame = false;
  if (split_frame_end(&gx.frame, both)) {
    if (g_layers.fetch_add(1) == 0) LOGI("xr-a: step 4: first projection layer from Unity-rendered textures submitted");
  } else if (xr_finished()) {
    fail("OpenXR stopped or failed while ending a frame (see the 'xr:' lines above)");
  }
  return kUnitySubsystemErrorCodeSuccess;
}

// Unity calls this on an activity pause (A1n: Guardian's ClearActivity) and again Start on resume, with the subsystem
// otherwise unchanged; IUnityXRDisplay.h: "PopulateNextFrameDesc won't be called again until after Start. Do tear down
// here." So everything Unity or we built on the GL side goes now, and is rebuilt by the first PopulateNextFrameDesc
// after Start: the Unity XR textures (and with them whatever Unity allocated for them: depth buffers, FBOs, render
// pass descriptors), the UI sink, the passthrough key, and (restart mode session, the default) the OpenXR session and
// swapchains. Any failure here ends route A cleanly (flat game), never a crash.
UnitySubsystemErrorCode UNITY_INTERFACE_API gfx_stop(UnitySubsystemHandle, void *) {
  gx.stops++;
  const EGLContext cur = eglGetCurrentContext();
  LOGI("xr-a: graphics-thread Stop #%d (populate=%" PRIu64 " submit=%" PRIu64 ", EGL context %p, session context "
       "current=%d)",
       gx.stops, g_populate.load(), g_submit.load(), cur, split_context_current() ? 1 : 0);
  if (gx.frame.open) split_frame_end(&gx.frame, false);
  gx.sample_this_frame = false;
  // After a failure the game thread stops the subsystem, so PopulateNextFrameDesc may never run again to end our
  // OpenXR use: do it here (no frame is open). That destroys the Unity textures first (destroy_unity_textures), then
  // the swapchains, session and instance, or leaks them if the context changed.
  if (g_failed.load() && !gx.split_disabled) {
    gx.split_disabled = split_disable("route A failed (see the 'xr-a: FAILED' line); graphics-thread Stop");
  }
  destroy_unity_textures(nullptr);  // idempotent: a no-op if split_disable already ran it
  free_key();
  if (!g_failed.load() && !xr_finished() && g_restart == RestartMode::Session) {
    if (!split_reset_session("display subsystem graphics-thread Stop")) {
      // Leaked (context not the session's), so XR is finished: the game thread stops the subsystem, flat game.
      fail("could not reset the OpenXR session at graphics-thread Stop (see the 'xr: disabled' line)");
      gx.split_disabled = true;  // split_reset_session already ended our OpenXR use
    }
  }
  gx.gl_ctx = EGL_NO_CONTEXT;  // every GL object of ours is gone or forgotten
  LOGI("xr-a: graphics-thread Stop #%d done: Unity XR textures and our GL objects released; %s", gx.stops,
       g_failed.load() || xr_finished() ? "XR is off"
       : g_restart == RestartMode::Session ? "OpenXR session reset (instance kept); rebuilt after Start"
                                           : "OpenXR session and swapchains kept; images wrapped again after Start");
  return kUnitySubsystemErrorCodeSuccess;
}

UnitySubsystemErrorCode UNITY_INTERFACE_API gfx_mirror_blit(UnitySubsystemHandle, void *, const UnityXRMirrorViewBlitInfo) {
  return kUnitySubsystemErrorCodeSuccess;  // never asked for: QueryMirrorViewBlitDesc reports no native blit
}

// ---- Main-thread provider (no OpenXR calls here; atomics only).
UnitySubsystemErrorCode UNITY_INTERFACE_API main_update_state(UnitySubsystemHandle, void *, UnityXRDisplayState *st) {
  st->focusLost = false;
  st->displayIsTransparent = passthrough_active();  // see-through where our alpha is below 1 (passthrough layer)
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
  // Backstop for the step-1 graphics API check: register nothing unless Unity is on GLES3, so Create finds no
  // lifecycle provider and returns null instead of starting a display we can't drive.
  if (renderer != kUnityGfxRendererOpenGLES30) {
    fail("renderer %d (%s), not GLES3 (11): this spike supports GLES only; launch with -e unity -force-gles; "
         "registering no lifecycle provider",
         renderer, renderer == kUnityGfxRendererVulkan ? "Vulkan" : "other");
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
  bool cctor_done = false;
  intptr_t desc_ptr = 0;            // IntegratedSubsystemDescriptor.m_Ptr (native descriptor)
  Il2CppObject *desc_obj = nullptr;  // the managed descriptor; kept alive by s_IntegratedDescriptors
  intptr_t subsystem = 0;           // native subsystem pointer from SubsystemDescriptorBindings::Create
  int64_t started_ns = 0;           // when Start_Injected returned
  int updates_since_start = 0;
  bool gfx_start_seen = false;
  bool xr_released = false;          // Gave_up: our OpenXR use has ended (split_disable returned true)
  int64_t last_status_ns = 0;
  bool passes_logged = false;
  int status_lines = 0;
};
Game gm;

// Graphics-thread Start must follow Start_Injected within this long (and this many game frames, so a paused
// player loop doesn't count).
constexpr int64_t kGfxStartTimeoutNs = 10'000'000'000LL;
constexpr int kGfxStartMinUpdates = 300;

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

// find_method without its "method not found" error line: a stripped wrapper is expected here.
const MethodInfo *find_method_quiet(Il2CppClass *k, const char *name, int params) {
  for (int depth = 0; k != nullptr && depth < 32; depth++) {
    void *iter = nullptr;
    while (const MethodInfo *m = il::api::il2cpp_class_get_methods(k, &iter)) {
      const char *n = il::api::il2cpp_method_get_name(m);
      if (n == nullptr || std::strcmp(n, name) != 0) continue;
      if (params >= 0 && il::api::il2cpp_method_get_param_count(m) != static_cast<uint32_t>(params)) continue;
      return m;
    }
    if (il::api::il2cpp_class_get_parent == nullptr) break;
    k = il::api::il2cpp_class_get_parent(k);
  }
  return nullptr;
}

// Our function-pointer casts assume each icall's declaration: exactly one parameter, System.IntPtr (the native
// object, "_unity_self" for the *_Injected bindings), and the given return type. Checked once per icall on the
// game thread before its first call, and only for an icall il2cpp_resolve_icall found (`fn`):
//  - managed declaration present: it must match; the verified signature is logged once at info level. A
//    mismatch logs an error and returns false (the caller fails or skips).
//  - managed declaration absent (stripped; v57.4 keeps only the icalls, docs/xr-rendering.md): warn and use
//    `ref_sig`, the declaration in UnityCsReference 6000.3 (for *_Injected, the bindings generator's form of the
//    instance extern there).
bool verify_icall(const void *fn, const char *ns, const char *cls, const char *method, const char *want_ret,
                  const char *ref_sig) {
  if (fn == nullptr) {
    LOGE("xr-a: signature check: %s.%s::%s: no icall resolved; not calling it", ns, cls, method);
    return false;
  }
  Il2CppClass *k = il::find_class(ns, cls);
  // Prefer the one-parameter overload; any other one is only looked up to log what is there instead.
  const MethodInfo *m = k ? find_method_quiet(k, method, 1) : nullptr;
  if (k != nullptr && m == nullptr) m = find_method_quiet(k, method, -1);
  if (m == nullptr) {
    LOGW("xr-a: signature check: %s.%s::%s: managed method stripped%s; using the UnityCsReference 6000.3 "
         "signature %s",
         ns, cls, method, k ? "" : " (with its class)", ref_sig);
    return true;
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

// The UnityCsReference 6000.3 declarations (Modules/Subsystems/*.bindings.cs, Modules/XR/Subsystems/Display/
// XRDisplaySubsystem.bindings.cs) the icalls come from.
constexpr const char *kSigCreate =
    "System.IntPtr UnityEngine.SubsystemDescriptorBindings::Create(System.IntPtr descriptorPtr)";
constexpr const char *kSigStart =
    "System.Void UnityEngine.IntegratedSubsystem::Start_Injected(System.IntPtr _unity_self) (from 'extern public void Start()')";
constexpr const char *kSigStop =
    "System.Void UnityEngine.IntegratedSubsystem::Stop_Injected(System.IntPtr _unity_self) (from 'extern public void Stop()')";
constexpr const char *kSigIsRunning =
    "System.Boolean UnityEngine.IntegratedSubsystem::IsRunning_Injected(System.IntPtr _unity_self) (from 'extern internal bool IsRunning()')";
constexpr const char *kSigPassCount =
    "System.Int32 UnityEngine.XR.XRDisplaySubsystem::GetRenderPassCount_Injected(System.IntPtr _unity_self) (from 'extern public int GetRenderPassCount()')";

constexpr size_t kArrayMaxLength = 0x18, kArrayData = 0x20;  // Il2CppArray on 64-bit

// SubsystemManager's static constructor (StaticConstructScriptingClassMap) builds the native->managed class map
// that native code uses to create the XRDisplaySubsystem wrapper. Run it before the descriptors are read (as
// Project06-VR found necessary); game thread, so running it is allowed. Idempotent.
bool run_subsystem_manager_cctor() {
  if (gm.cctor_done) return true;
  gm.cctor_done = true;
  Il2CppClass *sm = il::find_class("UnityEngine", "SubsystemManager");
  if (sm == nullptr) {
    LOGW("xr-a: step 1: class UnityEngine.SubsystemManager not found; continuing without its static constructor");
    return true;
  }
  if (il::api::il2cpp_runtime_class_init == nullptr) {
    LOGW("xr-a: step 1: il2cpp_runtime_class_init missing; SubsystemManager's static constructor not run");
    return true;
  }
  try {
    il::api::il2cpp_runtime_class_init(sm);
  } catch (...) {
    fail("SubsystemManager's static constructor threw");
    return false;
  }
  LOGI("xr-a: step 1: SubsystemManager static constructor run (tid=%d)", gettid());
  return true;
}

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
      gm.desc_obj = d;
      LOGI("xr-a: step 1: OK: our display descriptor exists (%s id='%s', native %p)", kn, id.c_str(),
           reinterpret_cast<void *>(ptr));
      return true;
    }
  }
  return false;
}

// Step 1, after the descriptor: this spike's provider is GLES only. Fail before Create, so Unity never loads our
// plugin or creates a display subsystem on another API. Returns false (after fail()) if not GLES3.
bool check_graphics_api() {
  const char *via = "?";
  std::optional<int32_t> t = unity_graphics_device_type(&via);
  if (!t) {
    LOGW("xr-a: step 1: graphics API unknown (SystemInfo.graphicsDeviceType unavailable); relying on the "
         "UnityPluginLoad check");
    return true;
  }
  if (*t != kUnityGfxRendererOpenGLES30) {  // GraphicsDeviceType and UnityGfxRenderer agree: 11 GLES3, 21 Vulkan
    fail("renderer %d (%s, SystemInfo.graphicsDeviceType via %s), not GLES3 (11): this spike supports GLES only; "
         "launch with -e unity -force-gles",
         *t, *t == kUnityGfxRendererVulkan ? "Vulkan" : "other", via);
    return false;
  }
  LOGI("xr-a: step 1: OK: renderer 11 (GLES3, via %s)", via);
  return true;
}

// Step 1, game thread, before Create: pick the swapchain colour format from the project's colour space
// (QualitySettings.activeColorSpace) and debug.zomg.xr.a.format. Gamma projects store gamma-encoded values, and Unity
// won't create sRGB RenderTextures there (A1g), so auto picks RGBA8 (UNORM); a linear project gets SRGB8_ALPHA8.
// Unknown colour space: assume gamma, as A1g's Unity warning showed for v57.4.
void choose_swapchain_format() {
  const int cs = route_a_color_space();
  bool unorm = false, flag_off = false;
  const char *why = "";
  switch (g_format_mode) {
    case FormatMode::Auto:
      unorm = cs != 1;
      why = cs == 0 ? "auto: gamma project" : cs == 1 ? "auto: linear project" : "auto: colour space unknown, assuming gamma (A1g)";
      break;
    case FormatMode::Unorm: unorm = true; why = "forced: debug.zomg.xr.a.format=unorm"; break;
    case FormatMode::Srgb: why = "forced: debug.zomg.xr.a.format=srgb"; break;
    case FormatMode::SrgbNoFlag:
      flag_off = true;
      why = "forced: debug.zomg.xr.a.format=srgb-noflag";
      break;
  }
  set_swapchain_prefer_unorm(unorm);
  g_srgb_flag_off = flag_off;
  LOGI("xr-a: step 1: swapchain format: %s first, Unity XR texture sRGB flag %s (%s; colour space %s)",
       unorm ? "RGBA8 (UNORM, 0x8058)" : "SRGB8_ALPHA8 (0x8c43)", unorm || flag_off ? "off" : "on", why,
       cs == 0 ? "Gamma" : cs == 1 ? "Linear" : "unknown");
}

// What the stripped managed IntegratedSubsystemDescriptor<T>.Create() does after the icall (UnityCsReference
// 6000.3): `if (subsystem != null) subsystem.m_SubsystemDescriptor = this;`. Without it, the wrapper's
// subsystemDescriptor is null for anyone who reads it (Project06-VR's lesson).
void set_wrapper_descriptor(Il2CppObject *wrapper) {
  Il2CppClass *wk = il::api::il2cpp_object_get_class(wrapper);
  FieldInfo *f = wk ? il::find_field(wk, "m_SubsystemDescriptor") : nullptr;
  auto off = wk ? il::field_offset(wk, "m_SubsystemDescriptor") : std::nullopt;
  if (f == nullptr || !off) {
    LOGW("xr-a: step 2: IntegratedSubsystem.m_SubsystemDescriptor not found (stripped?); wrapper left as is");
    return;
  }
  std::string ftype = il::api::il2cpp_field_get_type ? il::type_name(il::api::il2cpp_field_get_type(f)) : "?";
  if (ftype != "UnityEngine.ISubsystemDescriptor") {
    LOGW("xr-a: step 2: m_SubsystemDescriptor has type %s, not UnityEngine.ISubsystemDescriptor; not writing it",
         ftype.c_str());
    return;
  }
  auto *cur = il::read_field<Il2CppObject *>(wrapper, *off);
  if (cur != nullptr) {
    LOGI("xr-a: step 2: wrapper's m_SubsystemDescriptor already set (%p%s)", static_cast<void *>(cur),
         cur == gm.desc_obj ? ", our descriptor" : ", NOT our descriptor");
    return;
  }
  if (gm.desc_obj == nullptr || !il::write_ref_field(wrapper, *off, gm.desc_obj)) {
    LOGW("xr-a: step 2: could not set the wrapper's m_SubsystemDescriptor; continuing");
    return;
  }
  LOGI("xr-a: step 2: set the wrapper's m_SubsystemDescriptor to our descriptor %p (it was null)",
       static_cast<void *>(gm.desc_obj));
}

void do_create() {
  using CreateFn = intptr_t (*)(intptr_t);
  auto create = reinterpret_cast<CreateFn>(icall("UnityEngine.SubsystemDescriptorBindings::Create"));
  if (create == nullptr) {
    fail("SubsystemDescriptorBindings::Create icall missing");
    return;
  }
  if (!verify_icall(reinterpret_cast<const void *>(create), "UnityEngine", "SubsystemDescriptorBindings", "Create",
                    "System.IntPtr", kSigCreate)) {
    fail("SubsystemDescriptorBindings::Create: managed signature does not match (see 'signature check' above)");
    return;
  }
  if (gm.desc_ptr == 0) {  // never call the icall with a null descriptor
    fail("SubsystemDescriptorBindings::Create: no native descriptor pointer");
    return;
  }
  char tname[32] = {};
  pthread_getname_np(pthread_self(), tname, sizeof tname);
  LOGI("xr-a: step 2: calling SubsystemDescriptorBindings::Create(%p) on tid=%d '%s'; Unity should now load libzomg "
       "as plugin '%s' and call UnityPluginLoad",
       reinterpret_cast<void *>(gm.desc_ptr), gettid(), tname, kPluginName);
  route_a_trace_before_create(gm.desc_ptr, reinterpret_cast<const void *>(create));  // no-op without the prop
  intptr_t ptr = 0;
  try {
    ptr = create(gm.desc_ptr);
  } catch (...) {
    route_a_trace_create_threw();  // no-op without the prop
    fail("SubsystemDescriptorBindings::Create threw");
    return;
  }
  route_a_trace_after_create(gm.desc_ptr, ptr);
  LOGI("xr-a: step 2: Create -> %p (UnityPluginLoad called=%d, provider registered=%d, lifecycle Initialize=%d)",
       reinterpret_cast<void *>(ptr), g_plugin_loaded.load(), g_registered.load(), g_lc_init.load());
  if (ptr == 0) {
    fail("Create returned null: look for '[Subsystems]' lines from Unity (plugin not loaded or no lifecycle provider)");
    return;
  }
  gm.subsystem = ptr;
  g_created = true;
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
        set_wrapper_descriptor(wrapper);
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
  if (!verify_icall(reinterpret_cast<const void *>(start), "UnityEngine", "IntegratedSubsystem", "Start_Injected",
                    "System.Void", kSigStart)) {
    fail("IntegratedSubsystem::Start_Injected: managed signature does not match (see 'signature check' above)");
    return;
  }
  // IsRunning is only logged (Project06-VR found it unreliable), so a missing or mismatched one is skipped.
  if (running != nullptr && !verify_icall(reinterpret_cast<const void *>(running), "UnityEngine",
                                          "IntegratedSubsystem", "IsRunning_Injected", "System.Boolean",
                                          kSigIsRunning)) {
    running = nullptr;
  }
  try {
    start(gm.subsystem);
  } catch (...) {
    fail("IntegratedSubsystem::Start_Injected threw");
    return;
  }
  int is_running = -1;
  if (running != nullptr) {
    try {
      is_running = running(gm.subsystem) ? 1 : 0;
    } catch (...) {
    }
  }
  // Judged by our provider's own state, not by IsRunning.
  const bool ok = g_lc_start.load();
  LOGI("xr-a: step 2: %s: Start_Injected done; lifecycle Start=%d, graphics-thread Start=%d (may follow on the next "
       "frame), IsRunning=%d (logged only, not trusted)",
       ok ? "OK" : "INCOMPLETE", ok ? 1 : 0, g_gfx_started.load() ? 1 : 0, is_running);
  if (!ok) {
    fail("lifecycle Start was not called by Start_Injected (IsRunning=%d)", is_running);
    return;
  }
  gm.started_ns = now_ns();
  gm.phase = Phase::Running;
}

// Running, game thread: graphics-thread Start must follow lifecycle Start.
void check_gfx_start(int64_t now) {
  if (gm.gfx_start_seen || gm.started_ns == 0) return;
  gm.updates_since_start++;
  if (g_gfx_started.load()) {
    gm.gfx_start_seen = true;
    LOGI("xr-a: step 2: OK: graphics-thread Start seen %.1f s after Start_Injected",
         static_cast<double>(now - gm.started_ns) / 1e9);
    return;
  }
  if (now - gm.started_ns >= kGfxStartTimeoutNs && gm.updates_since_start >= kGfxStartMinUpdates) {
    fail("graphics-thread Start not called %.0f s (%d frames) after lifecycle Start",
         static_cast<double>(now - gm.started_ns) / 1e9, gm.updates_since_start);
  }
}

void do_stop() {
  using SelfFn = void (*)(intptr_t);
  auto stop = reinterpret_cast<SelfFn>(icall("UnityEngine.IntegratedSubsystem::Stop_Injected"));
  if (stop == nullptr) {
    LOGE("xr-a: cannot stop the display subsystem: Stop_Injected icall missing");
  } else if (!verify_icall(reinterpret_cast<const void *>(stop), "UnityEngine", "IntegratedSubsystem",
                           "Stop_Injected", "System.Void", kSigStop)) {
    LOGE("xr-a: cannot stop the display subsystem: Stop_Injected's managed signature does not match");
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

// Gave_up with no display subsystem: no provider callback can ever run, so end our OpenXR use from here (only the
// instance exists). Retried on later updates while the instance thread still owns the state.
void release_openxr_without_subsystem() {
  if (gm.xr_released || gm.subsystem != 0) return;
  if (split_disable("route A stopped before a display subsystem existed (see the 'xr-a:' lines)")) {
    gm.xr_released = true;
    LOGI("xr-a: stopped: no display subsystem, OpenXR released; the game keeps rendering flat");
  }
}

void log_status(int64_t now) {
  if (gm.status_lines >= 200) return;  // after ~1000 s: no more lookups or reads
  if (now - gm.last_status_ns < kLogEveryNs) return;
  gm.last_status_ns = now;
  using CountFn = int32_t (*)(intptr_t);
  // Each lookup runs once; hits and misses are both cached (game thread only).
  static CountFn count = [] {
    auto c = reinterpret_cast<CountFn>(icall("UnityEngine.XR.XRDisplaySubsystem::GetRenderPassCount_Injected"));
    if (c != nullptr && !verify_icall(reinterpret_cast<const void *>(c), "UnityEngine.XR", "XRDisplaySubsystem",
                                      "GetRenderPassCount_Injected", "System.Int32", kSigPassCount)) {
      fail("XRDisplaySubsystem::GetRenderPassCount_Injected: managed signature does not match (see 'signature check' "
           "above)");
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

// debug.zomg.xr.a.worldscale=auto, game thread (Running phase): reads the main camera once a second until it can, at
// most kAutoTries times, then sets g_world_scale and logs the choice once. Distance used, in order:
//  1. camera to world origin, if the origin is in front of the camera within kAutoMaxOffAxisDeg of its view axis and
//     (with clip planes known) between near and far: the board is drawn around the origin in v57.4's menu (A1n);
//  2. else the middle of the clip range, (near + far) / 2;
//  3. else (or no camera after kAutoTries) kAutoScaleFallback.
// scale = distance / kAutoViewM. With A1n's camera: |(0,-510,-726)| = 887 -> near 100 = 0.11 m, far 1300 = 1.47 m.
struct AutoScale {
  bool done = false;
  int tries = 0;
  int64_t next_ns = 0;
};
AutoScale g_auto;
constexpr int kAutoTries = 30;
constexpr float kAutoMaxOffAxisDeg = 35.0f;

void resolve_auto_world_scale(int64_t now) {
  if (!g_world_scale_auto || g_auto.done || now < g_auto.next_ns) return;
  g_auto.next_ns = now + 1'000'000'000LL;
  g_auto.tries++;
  MainCameraLens lens;
  const bool have = route_a_main_camera_lens(&lens);
  if (!have && g_auto.tries < kAutoTries) return;  // try again in a second
  g_auto.done = true;
  if (!have) {
    LOGW("xr-a: world scale auto: no main camera after %d tries; using the fallback %.1f game units per metre "
         "(set debug.zomg.xr.a.worldscale=<number> to override)",
         g_auto.tries, static_cast<double>(kAutoScaleFallback));
    return;
  }
  const float px = lens.pos[0], py = lens.pos[1], pz = lens.pos[2];
  const float dist = std::sqrt(px * px + py * py + pz * pz);
  // Angle between the view axis and the direction to the origin.
  float off_deg = -1.0f;
  if (lens.have_fwd && dist > 1e-3f) {
    const float fl = std::sqrt(lens.fwd[0] * lens.fwd[0] + lens.fwd[1] * lens.fwd[1] + lens.fwd[2] * lens.fwd[2]);
    if (fl > 1e-6f) {
      const float c = -(px * lens.fwd[0] + py * lens.fwd[1] + pz * lens.fwd[2]) / (dist * fl);
      off_deg = std::acos(std::fmax(-1.0f, std::fmin(1.0f, c))) * 57.29578f;
    }
  }
  const bool planes = lens.have_planes && std::isfinite(lens.near_plane) && std::isfinite(lens.far_plane) &&
                      lens.near_plane > 0 && lens.far_plane > lens.near_plane;
  const bool in_view = off_deg >= 0 && off_deg <= kAutoMaxOffAxisDeg;
  const bool in_range = !planes || (dist > lens.near_plane && dist < lens.far_plane);
  float d = 0;
  const char *rule = "";
  if (std::isfinite(dist) && dist > 0 && (in_view || !lens.have_fwd) && in_range) {
    d = dist;
    rule = lens.have_fwd ? "camera to world origin (origin in view)" : "camera to world origin (no forward vector)";
  } else if (planes) {
    d = 0.5f * (lens.near_plane + lens.far_plane);
    rule = "middle of the clip range (world origin not in view or out of range)";
  } else {
    d = kAutoScaleFallback * kAutoViewM;
    rule = "fallback (no usable distance)";
  }
  const float scale = std::fmax(0.01f, std::fmin(10000.0f, d / kAutoViewM));
  g_world_scale.store(scale);
  LOGI("xr-a: world scale auto: %.1f game units per metre (%s: %.1f units, %.1f deg off the view axis; camera (%.1f, "
       "%.1f, %.1f) from %s); the board appears ~%.2f m away",
       static_cast<double>(scale), rule, static_cast<double>(d), static_cast<double>(off_deg), static_cast<double>(px),
       static_cast<double>(py), static_cast<double>(pz), lens.source, static_cast<double>(dist / scale));
  if (planes) {
    const float nm = lens.near_plane / scale, fm = lens.far_plane / scale;
    LOGI("xr-a: world scale auto: clip planes near %.1f units = %.3f m, far %.1f units = %.3f m (from the eyes)%s",
         static_cast<double>(lens.near_plane), static_cast<double>(nm), static_cast<double>(lens.far_plane),
         static_cast<double>(fm),
         nm > 0.3f   ? "; NOTE: near > 0.3 m, leaning in will clip the board"
         : fm < 1.2f ? "; NOTE: far < 1.2 m, stepping back will clip the board"
                     : "");
  }
}

// Game-thread half of the pacing window: once a second for kPaceSecs after each graphics-thread Start, the game's own
// update rate (MainMenu::Update calls) and the frame-rate settings it may have changed on resume. Tells "Unity's main
// loop runs slow or is capped" apart from "the runtime halves the cadence" (the graphics-thread lines).
struct GamePace {
  int seen_starts = 0;
  int secs = kPaceSecs;  // lines logged in the current window (kPaceSecs = closed)
  int64_t next_ns = 0;
  int updates = 0;
};
GamePace g_gpace;

void game_pacing_tick(int64_t now) {
  const int starts = g_gfx_start_count.load();
  if (starts != g_gpace.seen_starts) {
    g_gpace.seen_starts = starts;
    g_gpace.secs = 0;
    g_gpace.next_ns = now + 1'000'000'000LL;
    g_gpace.updates = 0;
  }
  if (g_gpace.secs >= kPaceSecs) return;
  g_gpace.updates++;
  if (now < g_gpace.next_ns) return;
  g_gpace.next_ns += 1'000'000'000LL;
  if (g_gpace.next_ns < now) g_gpace.next_ns = now + 1'000'000'000LL;
  g_gpace.secs++;
  int32_t tfr = -999, vsc = -999;
  route_a_frame_settings(&tfr, &vsc);
  LOGI("xr-a: pacing (game): Start #%d t+%ds: MainMenu updates %d in the last second | Application.targetFrameRate=%d "
       "QualitySettings.vSyncCount=%d",
       starts, g_gpace.secs, g_gpace.updates, tfr, vsc);
  g_gpace.updates = 0;
}

}  // namespace

void route_a_early_init() {
  g_skip_present = prop("debug.zomg.xr.a.skippresent") != "0";
  const std::string fm = prop("debug.zomg.xr.a.format");
  g_format_mode = fm == "unorm"         ? FormatMode::Unorm
                  : fm == "srgb"        ? FormatMode::Srgb
                  : fm == "srgb-noflag" ? FormatMode::SrgbNoFlag
                                        : FormatMode::Auto;
  if (!fm.empty() && fm != "auto" && g_format_mode == FormatMode::Auto) {
    LOGW("xr-a: unknown debug.zomg.xr.a.format='%s' (auto|unorm|srgb|srgb-noflag); using auto", fm.c_str());
  }
  g_ui_sink = prop("debug.zomg.xr.a.uisink") != "0";
  const std::string ws = prop("debug.zomg.xr.a.worldscale");
  g_world_scale_auto = true;
  g_world_scale = kAutoScaleFallback;
  if (!ws.empty() && ws != "auto") {
    char *end = nullptr;
    const float v = strtof(ws.c_str(), &end);
    if (end != ws.c_str() && *end == '\0' && std::isfinite(v) && v >= 0.01f && v <= 10000.0f) {
      g_world_scale = v;
      g_world_scale_auto = false;
      LOGI("xr-a: world scale: %.3f game units per metre (override: debug.zomg.xr.a.worldscale=%s)",
           static_cast<double>(v), ws.c_str());
    } else {
      LOGW("xr-a: debug.zomg.xr.a.worldscale='%s' is neither auto nor a number in [0.01, 10000]; using auto",
           ws.c_str());
    }
  }
  g_passthrough = prop("debug.zomg.xr.a.passthrough") != "0";
  const std::string pa = prop("debug.zomg.xr.a.passthrough.alpha");
  g_pt_key = pa != "unity";
  if (!pa.empty() && pa != "key" && pa != "unity") {
    LOGW("xr-a: unknown debug.zomg.xr.a.passthrough.alpha='%s' (key|unity); using key", pa.c_str());
  }
  const std::string pk = prop("debug.zomg.xr.a.passthrough.key");
  if (!pk.empty()) {
    char *end = nullptr;
    const long v = strtol(pk.c_str(), &end, 10);
    if (end != pk.c_str() && *end == '\0' && v >= 0 && v <= 200) {
      g_pt_key_level = static_cast<int>(v);
    } else {
      LOGW("xr-a: debug.zomg.xr.a.passthrough.key='%s' is not an integer in [0, 200]; using 4", pk.c_str());
    }
  }
  const std::string rm = prop("debug.zomg.xr.a.restart");
  g_restart = rm == "textures" ? RestartMode::Textures : RestartMode::Session;
  if (!rm.empty() && rm != "session" && rm != "textures") {
    LOGW("xr-a: unknown debug.zomg.xr.a.restart='%s' (session|textures); using session", rm.c_str());
  }
  {
    // debug.zomg.xr.a.perf: CPU/GPU level for every new session (XR_EXT_performance_settings). Default sustained_high
    // (M2.3: the A1r half rate after wake came with a fresh session at system-default levels). off = request nothing.
    const std::string pf = prop("debug.zomg.xr.a.perf");
    int level = XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT;
    if (pf == "off") level = -1;
    else if (pf == "boost") level = XR_PERF_SETTINGS_LEVEL_BOOST_EXT;
    else if (pf == "sustained_low") level = XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT;
    else if (pf == "power_savings") level = XR_PERF_SETTINGS_LEVEL_POWER_SAVINGS_EXT;
    else if (!pf.empty() && pf != "sustained_high")
      LOGW("xr-a: unknown debug.zomg.xr.a.perf='%s' (sustained_high|boost|sustained_low|power_savings|off); using "
           "sustained_high", pf.c_str());
    // debug.zomg.xr.a.refresh: a display refresh rate (Hz) to request on every new session; unset/0 = leave it.
    const std::string rf = prop("debug.zomg.xr.a.refresh");
    float hz = 0;
    if (!rf.empty() && rf != "0") {
      char *end = nullptr;
      const float v = strtof(rf.c_str(), &end);
      if (end != rf.c_str() && *end == '\0' && std::isfinite(v) && v >= 60.0f && v <= 144.0f) {
        hz = v;
      } else {
        LOGW("xr-a: debug.zomg.xr.a.refresh='%s' is not a rate in [60, 144] Hz; leaving the refresh rate alone",
             rf.c_str());
      }
    }
    set_pacing_request(level, hz);  // before on_il2cpp_ready starts the instance thread
    LOGI("xr-a: pacing: perf level %s for CPU and GPU (debug.zomg.xr.a.perf), refresh %s (debug.zomg.xr.a.refresh); "
         "one 'xr-a: pacing' line a second for %d s after each graphics-thread Start",
         perf_level_name(level), hz > 0 ? rf.c_str() : "left alone", kPaceSecs);
  }
  g_pixel_check = prop("debug.zomg.xr.a.pixelcheck") == "1";  // off by default: A1n/A1q Adreno SIGSEGV at a sampled frame, A1r clean without it
  set_want_passthrough(g_passthrough);  // before on_il2cpp_ready starts the instance thread
  LOGI("xr-a: route A armed: plugin '%s', display '%s', skipPresentToMainScreen=%d, UI sink pass %s "
       "(debug.zomg.xr.a.uisink), world scale %s%.3f game units per metre (debug.zomg.xr.a.worldscale), passthrough %s "
       "(debug.zomg.xr.a.passthrough; alpha %s, key level %d), restart on Stop: %s (debug.zomg.xr.a.restart), pixel "
       "check %s (debug.zomg.xr.a.pixelcheck); waiting for the main menu",
       kPluginName, kDisplayId, g_skip_present ? 1 : 0, g_ui_sink ? "on" : "off",
       g_world_scale_auto ? "auto (until the camera is read: fallback) " : "", static_cast<double>(g_world_scale.load()),
       g_passthrough ? "wanted" : "off", g_pt_key ? "key" : "unity", g_pt_key_level,
       g_restart == RestartMode::Session ? "session" : "textures", g_pixel_check ? "on" : "off");
  route_a_trace_early_init();  // debug.zomg.xr.a.trace
  route_a_diag_early_init();   // debug.zomg.xr.a.diag
}

bool route_a_plugin_load_called() { return g_plugin_loaded.load(); }

void route_a_on_menu_update() {
  int64_t now = now_ns();
  switch (gm.phase) {
    case Phase::Find:
      if (now < gm.next_scan_ns) return;
      gm.next_scan_ns = now + 1'000'000'000LL;  // once a second
      if (!run_subsystem_manager_cctor()) {
        gm.phase = Phase::Gave_up;
      } else if (find_descriptor(gm.scans == 0 || gm.scans == 9)) {
        if (check_graphics_api()) {
          choose_swapchain_format();  // before Create: the session (and its swapchains) follow Start
          gm.phase = Phase::Create;
        } else {
          gm.phase = Phase::Gave_up;
        }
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
      check_gfx_start(now);
      if (!g_failed.load()) resolve_auto_world_scale(now);
      game_pacing_tick(now);
      log_status(now);
      route_a_diag_tick(now, gm.passes_logged && !g_failed.load());  // debug.zomg.xr.a.diag; bounded, 30 s
      if (g_failed.load()) do_stop();
      return;
    case Phase::Gave_up:
      release_openxr_without_subsystem();
      return;
    case Phase::Stopped:
      return;
  }
}

}  // namespace zomg::xr

// Unity calls this when it loads libzomg.so as the "ZomgXR" subsystem plugin (libraryName "zomg"). If this is a
// second copy of libzomg (not the one the proxy loaded: self_copy.h), forward to the primary copy, which holds
// the state; this copy's constructor stayed inert. The primary may be a different build (hot-load), so its entry
// point is looked up by name in that object, never computed from our own layout.
// Which copy we are is decided from an internal-linkage address (plugin_load): an exported symbol's address could
// resolve through the GOT to another copy's definition.
extern "C" UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginLoad(IUnityInterfaces *ifaces) {
  const void *self = reinterpret_cast<const void *>(&zomg::xr::plugin_load);
  zomg::self_copy::Primary p = zomg::self_copy::find_primary(self);
  if (!p.found || p.is_self) {
    zomg::xr::plugin_load(ifaces);
    return;
  }
  // RTLD_NOLOAD with the primary's real path: returns the loaded object (matched by file), never loads one.
  void *h = dlopen(p.path, RTLD_NOW | RTLD_NOLOAD);
  auto fn = h ? reinterpret_cast<zomg::xr::PluginLoadFn>(dlsym(h, "UnityPluginLoad")) : nullptr;
  // Never forward into this copy (that would recurse): compare load bases, not symbol addresses.
  Dl_info fi{}, si{};
  const bool fn_is_ours = fn != nullptr && dladdr(reinterpret_cast<const void *>(fn), &fi) != 0 &&
                          dladdr(self, &si) != 0 && fi.dli_fbase == si.dli_fbase;
  if (fn == nullptr || fn_is_ours) {
    LOGE("xr-a: UnityPluginLoad reached a second copy of libzomg, but the primary's (%s) could not be resolved "
         "(%s); registering nothing",
         p.path, h == nullptr ? "dlopen RTLD_NOLOAD failed" : fn == nullptr ? "no UnityPluginLoad" : "it resolved to this copy");
    return;
  }
  LOGW("xr-a: UnityPluginLoad reached a second copy of libzomg; forwarding to the primary copy (%s)", p.path);
  fn(ifaces);  // the handle stays open: the primary is never unloaded anyway
}

extern "C" UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginUnload() { LOGI("xr-a: UnityPluginUnload"); }
