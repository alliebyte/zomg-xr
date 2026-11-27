// Route A step-4 diagnostics (M2.2, dev only): why does URP not draw into our swapchain images? Mode a only,
// compiled with ZOMG_XR_A. Gate: debug.zomg.xr.a.diag (default 1; 0 = nothing here runs, no hooks).
// Every line starts with "xr-a: diag:".
//
//  - Camera probe (game thread, MainMenu::Update): from the first update after step 3 OK, every 5 s for 30 s
//    (7 probes), one line per Camera.allCameras entry (enabled cameras only: Unity's definition), one line with its
//    UniversalAdditionalCameraData if it has one, and one line with the XRSystem state URP checks.
//  - URP layout capture: hooks on XRLayout.AddCamera(Camera, bool enableXR) and XRLayout.AddPass(Camera, XRPass),
//    the exact place URP decides per base camera whether it renders XR passes. In URP 17 (Graphics repo,
//    XRLayout.cs) AddCamera computes `isGameCamera && camera.targetTexture == null && enableXR`, then
//    CreateDefaultLayout (one AddPass per display pass) if XRSystem.displayActive, else AddPass(camera, emptyPass).
//    The hooks only forward while the 30 s window is closed; inside it they count every call and log at most 6
//    AddCamera and 8 AddPass calls after each probe.
// Managed code runs only on Unity's main thread (MainMenu::Update, and URP's render loop, which calls the hooked
// methods there). Every lookup is cached once; every miss logs once and that item is skipped.
#include <sys/system_properties.h>

#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>

#include "../hook.h"
#include "../il2cpp_helpers.h"
#include "../log.h"
#include "xr_internal.h"

namespace zomg::xr {

namespace {

namespace il = zomg::il2cpp;
namespace hk = zomg::hook;

constexpr int64_t kProbeEveryNs = 5'000'000'000LL;
constexpr int kProbes = 7;  // at 0, 5, ..., 30 s after step 3 OK
constexpr int kMaxCameras = 12;
constexpr int kCapCam = 6, kCapPass = 8;            // log lines per probe, per hook
constexpr size_t kArrayMaxLength = 0x18, kArrayData = 0x20;  // Il2CppArray on 64-bit
constexpr size_t kBoxHeader = 0x10;                  // field_offset of a value type's field includes it

bool g_diag_on = false;  // set once in route_a_diag_early_init (Java main thread, before our threads exist)
std::atomic<bool> g_hooks_ok{false};
std::atomic<bool> g_window{false};                   // capture window open
std::atomic<int> g_cap_cam{0}, g_cap_pass{0};        // log lines still allowed since the last probe
std::atomic<uint64_t> g_n_cam{0}, g_n_cam_xr{0}, g_n_cam_supported{0}, g_n_pass{0}, g_n_pass_empty{0},
    g_n_pass_enabled{0};

std::string prop(const char *name) {
  char buf[PROP_VALUE_MAX] = {};
  __system_property_get(name, buf);
  return buf;
}

// ---- Cached lookups (game thread).
const MethodInfo *getter(const char *ns, const char *cls, const char *name, int params, const char *want_ret) {
  Il2CppClass *k = il::find_class(ns, cls);
  const MethodInfo *m = k ? il::find_method(k, name, params) : nullptr;
  if (m == nullptr) {
    LOGW("xr-a: diag: %s.%s::%s not found; that item is skipped", ns, cls, name);
    return nullptr;
  }
  if (want_ret != nullptr) {
    std::string rt = il::type_name(il::api::il2cpp_method_get_return_type(m));
    if (rt != want_ret) {
      LOGW("xr-a: diag: %s.%s::%s returns %s, expected %s; skipped", ns, cls, name, rt.c_str(), want_ret);
      return nullptr;
    }
  }
  return m;
}

// An overload picked by its single parameter's type name (find_method can't tell same-count overloads apart).
const MethodInfo *method_by_param(const char *ns, const char *cls, const char *name, const char *param0) {
  Il2CppClass *k = il::find_class(ns, cls);
  if (k == nullptr) return nullptr;
  void *iter = nullptr;
  while (const MethodInfo *m = il::api::il2cpp_class_get_methods(k, &iter)) {
    const char *n = il::api::il2cpp_method_get_name(m);
    if (n == nullptr || std::strcmp(n, name) != 0 || il::api::il2cpp_method_get_param_count(m) != 1) continue;
    if (il::type_name(il::api::il2cpp_method_get_param(m, 0)) == param0) return m;
  }
  LOGW("xr-a: diag: %s.%s::%s(%s) not found; that item is skipped", ns, cls, name, param0);
  return nullptr;
}

std::optional<size_t> field_off(const char *ns, const char *cls, const char *field) {
  Il2CppClass *k = il::find_class(ns, cls);
  auto o = k ? il::field_offset(k, field) : std::nullopt;
  if (!o) LOGW("xr-a: diag: field %s.%s::%s not found; that item is skipped", ns, cls, field);
  return o;
}

// Invokes a getter and copies its (unboxed) value. False if m is null, it threw, or it returned null.
template <typename T>
bool get_val(const MethodInfo *m, void *obj, T *out, void **args = nullptr) {
  static_assert(std::is_trivially_copyable_v<T>);
  if (m == nullptr || il::api::il2cpp_object_unbox == nullptr) return false;
  Il2CppObject *ret = nullptr;
  if (!il::invoke(m, obj, args, &ret) || ret == nullptr) return false;
  std::memcpy(out, il::api::il2cpp_object_unbox(ret), sizeof(T));
  return true;
}
Il2CppObject *get_obj(const MethodInfo *m, void *obj, void **args = nullptr) {
  Il2CppObject *ret = nullptr;
  if (m == nullptr || !il::invoke(m, obj, args, &ret)) return nullptr;
  return ret;
}
std::string get_name(const MethodInfo *m, void *obj) {
  Il2CppObject *s = get_obj(m, obj);
  return s ? il::to_utf8(reinterpret_cast<Il2CppString *>(s)) : "?";
}

struct Rect {
  float x, y, w, h;
};

struct Api {
  bool done = false;
  // UnityEngine
  const MethodInfo *all_cameras = nullptr, *obj_name = nullptr, *enabled = nullptr, *cam_type = nullptr,
                   *target_tex = nullptr, *stereo_eye = nullptr, *stereo_enabled = nullptr, *depth = nullptr,
                   *ortho = nullptr, *mask = nullptr, *pixel_rect = nullptr, *rt_w = nullptr, *rt_h = nullptr,
                   *rt_gfmt = nullptr, *get_component = nullptr;
  // URP
  const MethodInfo *ucd_render_type = nullptr, *ucd_allow_xr = nullptr;
  std::optional<size_t> ucd_cameras;  // UniversalAdditionalCameraData.m_Cameras (List<Camera>): read directly,
                                      // because get_cameraStack logs a Unity warning on Overlay cameras
  // XR
  Il2CppClass *xrsystem = nullptr;
  const MethodInfo *display_active = nullptr, *subsys_running = nullptr, *pass_count = nullptr;
  FieldInfo *s_display = nullptr, *s_pass_alloc = nullptr, *empty_pass = nullptr;
  const MethodInfo *pass_enabled = nullptr, *pass_views = nullptr, *pass_multi = nullptr, *pass_cull = nullptr,
                   *pass_w = nullptr, *pass_h = nullptr;
  std::optional<size_t> pass_rt, pass_desc;               // XRPass backing fields (class fields: no box header)
  std::optional<size_t> rti_type, rti_inst, rti_buf;      // RenderTargetIdentifier (boxed offsets)
  std::optional<size_t> rtd_w, rtd_h, rtd_fmt, rtd_msaa;  // RenderTextureDescriptor (boxed offsets)
  std::optional<size_t> layout_passes;  // XRLayout.m_ActivePasses: List<(Camera, XRPass)>, read directly so the
                                        // AddCamera line is right even if IL2CPP inlined AddPass into it
};
Api api;

constexpr const char *kUE = "UnityEngine";
constexpr const char *kURP = "UnityEngine.Rendering.Universal";
constexpr const char *kXR = "UnityEngine.Experimental.Rendering";

void resolve_api() {
  if (api.done) return;
  api.done = true;
  api.all_cameras = getter(kUE, "Camera", "get_allCameras", 0, nullptr);  // Camera[] (unresolved in metadata)
  api.obj_name = getter(kUE, "Object", "get_name", 0, "System.String");
  api.enabled = getter(kUE, "Behaviour", "get_enabled", 0, "System.Boolean");
  api.cam_type = getter(kUE, "Camera", "get_cameraType", 0, "UnityEngine.CameraType");
  api.target_tex = getter(kUE, "Camera", "get_targetTexture", 0, "UnityEngine.RenderTexture");
  api.stereo_eye = getter(kUE, "Camera", "get_stereoTargetEye", 0, "UnityEngine.StereoTargetEyeMask");
  api.stereo_enabled = getter(kUE, "Camera", "get_stereoEnabled", 0, "System.Boolean");
  api.depth = getter(kUE, "Camera", "get_depth", 0, "System.Single");
  api.ortho = getter(kUE, "Camera", "get_orthographic", 0, "System.Boolean");
  api.mask = getter(kUE, "Camera", "get_cullingMask", 0, "System.Int32");
  api.pixel_rect = getter(kUE, "Camera", "get_pixelRect", 0, "UnityEngine.Rect");
  api.rt_w = getter(kUE, "RenderTexture", "get_width", 0, "System.Int32");
  api.rt_h = getter(kUE, "RenderTexture", "get_height", 0, "System.Int32");
  api.rt_gfmt = getter(kUE, "RenderTexture", "get_graphicsFormat", 0, "UnityEngine.Experimental.Rendering.GraphicsFormat");
  // GetComponent(string) returns null when absent. Not CameraExtensions.GetUniversalAdditionalCameraData: that one
  // ADDS the component when it is missing.
  api.get_component = method_by_param(kUE, "Component", "GetComponent", "System.String");
  api.ucd_render_type = getter(kURP, "UniversalAdditionalCameraData", "get_renderType", 0,
                               "UnityEngine.Rendering.Universal.CameraRenderType");
  api.ucd_allow_xr = getter(kURP, "UniversalAdditionalCameraData", "get_allowXRRendering", 0, "System.Boolean");
  api.ucd_cameras = field_off(kURP, "UniversalAdditionalCameraData", "m_Cameras");
  api.xrsystem = il::find_class(kXR, "XRSystem");
  api.display_active = getter(kXR, "XRSystem", "get_displayActive", 0, "System.Boolean");
  api.subsys_running = getter(kUE, "IntegratedSubsystem", "get_running", 0, "System.Boolean");
  api.pass_count = getter("UnityEngine.XR", "XRDisplaySubsystem", "GetRenderPassCount", 0, "System.Int32");
  if (api.xrsystem) {
    api.s_display = il::find_field(api.xrsystem, "s_Display");
    api.s_pass_alloc = il::find_field(api.xrsystem, "s_PassAllocator");
    api.empty_pass = il::find_field(api.xrsystem, "emptyPass");
  }
  api.pass_enabled = getter(kXR, "XRPass", "get_enabled", 0, "System.Boolean");
  api.pass_views = getter(kXR, "XRPass", "get_viewCount", 0, "System.Int32");
  api.pass_multi = getter(kXR, "XRPass", "get_multipassId", 0, "System.Int32");
  api.pass_cull = getter(kXR, "XRPass", "get_cullingPassId", 0, "System.Int32");
  api.pass_w = getter(kXR, "XRPass", "get_renderTargetScaledWidth", 0, "System.Int32");
  api.pass_h = getter(kXR, "XRPass", "get_renderTargetScaledHeight", 0, "System.Int32");
  api.pass_rt = field_off(kXR, "XRPass", "<renderTarget>k__BackingField");
  api.pass_desc = field_off(kXR, "XRPass", "<renderTargetDesc>k__BackingField");
  api.rti_type = field_off("UnityEngine.Rendering", "RenderTargetIdentifier", "m_Type");
  api.rti_inst = field_off("UnityEngine.Rendering", "RenderTargetIdentifier", "m_InstanceID");
  api.rti_buf = field_off("UnityEngine.Rendering", "RenderTargetIdentifier", "m_BufferPointer");
  api.rtd_w = field_off(kUE, "RenderTextureDescriptor", "<width>k__BackingField");
  api.rtd_h = field_off(kUE, "RenderTextureDescriptor", "<height>k__BackingField");
  api.rtd_fmt = field_off(kUE, "RenderTextureDescriptor", "_graphicsFormat");
  api.rtd_msaa = field_off(kUE, "RenderTextureDescriptor", "<msaaSamples>k__BackingField");
  api.layout_passes = field_off(kXR, "XRLayout", "m_ActivePasses");
}

const char *cam_type_name(int t) {
  switch (t) {
    case 1: return "Game";
    case 2: return "SceneView";
    case 4: return "Preview";
    case 8: return "VR";
    case 16: return "Reflection";
    default: return "?";
  }
}
const char *eye_name(int e) {
  switch (e) {
    case 0: return "None";
    case 1: return "Left";
    case 2: return "Right";
    case 3: return "Both";
    default: return "?";
  }
}

std::string describe_target(Il2CppObject *rt) {
  if (rt == nullptr) return "null";
  int32_t w = -1, h = -1, f = -1;
  get_val(api.rt_w, rt, &w);
  get_val(api.rt_h, rt, &h);
  get_val(api.rt_gfmt, rt, &f);
  char b[160];
  snprintf(b, sizeof b, "RT '%s' %dx%d gfxfmt %d", get_name(api.obj_name, rt).c_str(), w, h, f);
  return b;
}

// Static reference field without running a static constructor.
Il2CppObject *static_ref(FieldInfo *f) {
  if (f == nullptr) return nullptr;
  auto v = il::static_get<Il2CppObject *>(f, il::ClassInit::IfInited);
  return v ? *v : nullptr;
}

bool xrsystem_inited() {
  return api.xrsystem != nullptr && il::api::il2cpp_class_is_inited != nullptr && il::api::il2cpp_class_is_inited(api.xrsystem);
}

int32_t list_size(Il2CppObject *list) {
  if (list == nullptr) return -1;
  auto off = il::field_offset(il::api::il2cpp_object_get_class(list), "_size");
  return off ? il::read_field<int32_t>(list, *off) : -1;
}

// XRLayout.m_ActivePasses entry i: a ValueTuple<Camera, XRPass> (two references, 16 bytes) inline in _items.
// Returns the XRPass, or nullptr if the layout isn't as expected (Item1 must be `cam`).
Il2CppObject *layout_pass(Il2CppObject *layout, int32_t i, Il2CppObject *cam) {
  if (!api.layout_passes || layout == nullptr) return nullptr;
  Il2CppObject *list = il::read_field<Il2CppObject *>(layout, *api.layout_passes);
  if (list == nullptr) return nullptr;
  auto items_off = il::field_offset(il::api::il2cpp_object_get_class(list), "_items");
  Il2CppObject *items = items_off ? il::read_field<Il2CppObject *>(list, *items_off) : nullptr;
  if (items == nullptr || i < 0 || static_cast<uint64_t>(i) >= il::read_field<uint64_t>(items, kArrayMaxLength)) return nullptr;
  const size_t at = kArrayData + 16 * static_cast<size_t>(i);
  if (il::read_field<Il2CppObject *>(items, at) != cam) return nullptr;
  return il::read_field<Il2CppObject *>(items, at + 8);
}
int32_t layout_size(Il2CppObject *layout) {
  return api.layout_passes && layout ? list_size(il::read_field<Il2CppObject *>(layout, *api.layout_passes)) : -1;
}

void log_xr_state(int probe) {
  int active = -1, running = -1, passes = -1;
  Il2CppObject *disp = nullptr, *alloc = nullptr, *empty = nullptr;
  if (xrsystem_inited()) {
    bool b = false;
    if (get_val(api.display_active, nullptr, &b)) active = b ? 1 : 0;
    disp = static_ref(api.s_display);
    alloc = static_ref(api.s_pass_alloc);
    empty = static_ref(api.empty_pass);
    if (disp != nullptr) {
      if (get_val(api.subsys_running, disp, &b)) running = b ? 1 : 0;
      get_val(api.pass_count, disp, &passes);
    }
  }
  LOGI("xr-a: diag: probe %d: XRSystem %s: displayActive=%d s_Display=%p running=%d GetRenderPassCount=%d "
       "s_PassAllocator=%s emptyPass=%p | AddCamera calls=%" PRIu64 " (enableXR=%" PRIu64 ", XR-supported per URP's "
       "rule=%" PRIu64 ") AddPass calls=%" PRIu64 " (emptyPass=%" PRIu64 ", enabled XR passes=%" PRIu64 ") so far%s",
       probe, xrsystem_inited() ? "inited" : "NOT inited", active, static_cast<void *>(disp), running, passes,
       alloc ? "set" : "NULL", static_cast<void *>(empty), g_n_cam.load(), g_n_cam_xr.load(), g_n_cam_supported.load(),
       g_n_pass.load(), g_n_pass_empty.load(), g_n_pass_enabled.load(),
       g_hooks_ok.load() ? "" : " [XRLayout hooks not installed: counts stay 0]");
}

void log_cameras(int probe) {
  Il2CppObject *arr = get_obj(api.all_cameras, nullptr);
  if (arr == nullptr) {
    LOGW("xr-a: diag: probe %d: Camera.allCameras unavailable", probe);
    return;
  }
  const uint64_t n = il::read_field<uint64_t>(arr, kArrayMaxLength);
  LOGI("xr-a: diag: probe %d: Camera.allCameras = %" PRIu64 " enabled camera(s)%s", probe, n,
       n > kMaxCameras ? " (logging the first 12)" : "");
  for (uint64_t i = 0; i < n && i < kMaxCameras; i++) {
    auto *cam = il::read_field<Il2CppObject *>(arr, kArrayData + 8 * i);
    if (cam == nullptr) continue;
    bool en = false, ortho = false, stereo = false;
    int32_t type = -1, eye = -1, mask = 0;
    float depth = 0;
    Rect r{-1, -1, -1, -1};
    get_val(api.enabled, cam, &en);
    get_val(api.cam_type, cam, &type);
    get_val(api.stereo_eye, cam, &eye);
    get_val(api.stereo_enabled, cam, &stereo);
    get_val(api.depth, cam, &depth);
    get_val(api.ortho, cam, &ortho);
    get_val(api.mask, cam, &mask);
    get_val(api.pixel_rect, cam, &r);
    Il2CppObject *rt = get_obj(api.target_tex, cam);
    LOGI("xr-a: diag: probe %d: cam[%" PRIu64 "] '%s' enabled=%d type=%d(%s) targetTexture=%s stereoTargetEye=%d(%s) "
         "stereoEnabled=%d depth=%.1f ortho=%d cullingMask=0x%08x pixelRect=(%.0f,%.0f %.0fx%.0f)",
         probe, i, get_name(api.obj_name, cam).c_str(), en ? 1 : 0, type, cam_type_name(type), describe_target(rt).c_str(),
         eye, eye_name(eye), stereo ? 1 : 0, static_cast<double>(depth), ortho ? 1 : 0, static_cast<uint32_t>(mask),
         static_cast<double>(r.x), static_cast<double>(r.y), static_cast<double>(r.w), static_cast<double>(r.h));
    Il2CppObject *ucd = nullptr;
    if (api.get_component != nullptr) {
      if (Il2CppString *s = il::new_string("UniversalAdditionalCameraData")) {
        void *args[1] = {s};
        ucd = get_obj(api.get_component, cam, args);
      }
    }
    if (ucd == nullptr) {
      LOGI("xr-a: diag: probe %d: cam[%" PRIu64 "]   no UniversalAdditionalCameraData%s (URP then treats it as Base "
           "with allowXRRendering=true)",
           probe, i, api.get_component ? "" : " (GetComponent(string) unavailable)");
      continue;
    }
    int32_t rtype = -1;
    bool allow = false;
    const bool have_type = get_val(api.ucd_render_type, ucd, &rtype);
    const bool have_allow = get_val(api.ucd_allow_xr, ucd, &allow);
    int32_t stack = -1;
    if (api.ucd_cameras) stack = list_size(il::read_field<Il2CppObject *>(ucd, *api.ucd_cameras));
    LOGI("xr-a: diag: probe %d: cam[%" PRIu64 "]   URP renderType=%d(%s) allowXRRendering=%d camera stack=%d%s", probe, i,
         have_type ? rtype : -1, !have_type ? "?" : rtype == 0 ? "Base" : rtype == 1 ? "Overlay" : "other",
         have_allow ? (allow ? 1 : 0) : -1, stack, stack < 0 ? " (null list)" : "");
  }
}

struct Probe {
  int64_t start_ns = 0, next_ns = 0;
  int count = 0;
  bool closed = false;
};
Probe pr;

// ---- XRLayout hooks (Unity main thread, inside URP's render loop).
bool supported_by_urp_rule(Il2CppObject *cam, bool enable_xr) {
  int32_t type = -1;
  get_val(api.cam_type, cam, &type);
  Il2CppObject *rt = get_obj(api.target_tex, cam);
  return (type == 1 || type == 8) && rt == nullptr && enable_xr;
}

ZOMG_HOOK(DiagXRLayoutAddCamera, void, (Il2CppObject * self, Il2CppObject *camera, bool enable_xr, const MethodInfo *mi)) {
  if (!g_window.load(std::memory_order_relaxed) || camera == nullptr) {
    orig(self, camera, enable_xr, mi);
    return;
  }
  g_n_cam.fetch_add(1, std::memory_order_relaxed);
  if (enable_xr) g_n_cam_xr.fetch_add(1, std::memory_order_relaxed);
  const bool sup = supported_by_urp_rule(camera, enable_xr);
  if (sup) g_n_cam_supported.fetch_add(1, std::memory_order_relaxed);
  const uint64_t before = g_n_pass.load(std::memory_order_relaxed);
  const int32_t size0 = layout_size(self);
  orig(self, camera, enable_xr, mi);
  if (g_cap_cam.fetch_sub(1, std::memory_order_relaxed) > 0) {
    int32_t type = -1;
    get_val(api.cam_type, camera, &type);
    Il2CppObject *rt = get_obj(api.target_tex, camera);
    const int32_t size1 = layout_size(self);
    // The passes it added, from the list itself: empty (XRSystem.emptyPass) or enabled XR passes.
    Il2CppObject *empty = xrsystem_inited() ? static_ref(api.empty_pass) : nullptr;
    int n_empty = 0, n_enabled = 0, n_unread = 0;
    for (int32_t i = size0; size0 >= 0 && i < size1 && i < size0 + 8; i++) {
      Il2CppObject *p = layout_pass(self, i, camera);
      bool en = false;
      if (p == nullptr) {
        n_unread++;
      } else if (p == empty) {
        n_empty++;
      } else if (get_val(api.pass_enabled, p, &en) && en) {
        n_enabled++;
      }
    }
    LOGI("xr-a: diag: URP XRLayout.AddCamera('%s', enableXR=%d): type=%d(%s) targetTexture=%s -> XR-supported per "
         "URP's rule=%d; layout passes %d -> %d (%d emptyPass, %d enabled XR, %d unreadable); AddPass hook saw %" PRIu64,
         get_name(api.obj_name, camera).c_str(), enable_xr ? 1 : 0, type, cam_type_name(type), rt ? "set" : "null",
         sup ? 1 : 0, size0, size1, n_empty, n_enabled, n_unread, g_n_pass.load(std::memory_order_relaxed) - before);
  }
}

ZOMG_HOOK(DiagXRLayoutAddPass, void, (Il2CppObject * self, Il2CppObject *camera, Il2CppObject *pass, const MethodInfo *mi)) {
  if (!g_window.load(std::memory_order_relaxed)) {
    orig(self, camera, pass, mi);
    return;
  }
  g_n_pass.fetch_add(1, std::memory_order_relaxed);
  Il2CppObject *empty = xrsystem_inited() ? static_ref(api.empty_pass) : nullptr;
  const bool is_empty = pass != nullptr && pass == empty;
  bool en = false;
  if (pass != nullptr && get_val(api.pass_enabled, pass, &en) && en) g_n_pass_enabled.fetch_add(1, std::memory_order_relaxed);
  if (is_empty) g_n_pass_empty.fetch_add(1, std::memory_order_relaxed);
  if (pass != nullptr && g_cap_pass.fetch_sub(1, std::memory_order_relaxed) > 0) {
    int32_t views = -1, multi = -1, cull = -1, w = -1, h = -1;
    get_val(api.pass_views, pass, &views);
    get_val(api.pass_multi, pass, &multi);
    get_val(api.pass_cull, pass, &cull);
    get_val(api.pass_w, pass, &w);
    get_val(api.pass_h, pass, &h);
    int32_t rt_type = 0, rt_inst = 0, d_w = -1, d_h = -1, d_fmt = -1, d_msaa = -1;
    intptr_t rt_buf = 0;
    if (api.pass_rt && api.rti_type && api.rti_inst && api.rti_buf) {
      const size_t base = *api.pass_rt;
      rt_type = il::read_field<int32_t>(pass, base + *api.rti_type - kBoxHeader);
      rt_inst = il::read_field<int32_t>(pass, base + *api.rti_inst - kBoxHeader);
      rt_buf = il::read_field<intptr_t>(pass, base + *api.rti_buf - kBoxHeader);
    }
    if (api.pass_desc && api.rtd_w && api.rtd_h && api.rtd_fmt && api.rtd_msaa) {
      const size_t base = *api.pass_desc;
      d_w = il::read_field<int32_t>(pass, base + *api.rtd_w - kBoxHeader);
      d_h = il::read_field<int32_t>(pass, base + *api.rtd_h - kBoxHeader);
      d_fmt = il::read_field<int32_t>(pass, base + *api.rtd_fmt - kBoxHeader);
      d_msaa = il::read_field<int32_t>(pass, base + *api.rtd_msaa - kBoxHeader);
    }
    LOGI("xr-a: diag: URP XRLayout.AddPass('%s', pass %p%s): enabled=%d views=%d multipassId=%d cullingPassId=%d "
         "scaled %dx%d | renderTarget type=%d instanceID=%d bufferPtr=%p | desc %dx%d gfxfmt=%d msaa=%d",
         camera ? get_name(api.obj_name, camera).c_str() : "null", static_cast<void *>(pass),
         is_empty ? " = XRSystem.emptyPass: no XR for this camera" : "", en ? 1 : 0, views, multi, cull, w, h, rt_type,
         rt_inst, reinterpret_cast<void *>(rt_buf), d_w, d_h, d_fmt, d_msaa);
  }
  orig(self, camera, pass, mi);
}

}  // namespace

void route_a_diag_early_init() {
  g_diag_on = prop("debug.zomg.xr.a.diag") != "0";
  LOGI("xr-a: diag: %s (debug.zomg.xr.a.diag)", g_diag_on ? "on: camera probe and XRLayout hooks, 30 s after step 3 OK"
                                                         : "off");
}

void route_a_diag_install_hooks() {
  if (!g_diag_on) return;
  // Same rule as the game hooks: install only inside the il2cpp_init hook, with the API resolved.
  // install() needs these (required exports: all are null-free only if api::resolve() succeeded for them).
  if (il::api::il2cpp_domain_get == nullptr || il::api::il2cpp_class_from_name == nullptr ||
      il::api::il2cpp_class_get_methods == nullptr || il::api::il2cpp_method_get_param == nullptr ||
      il::api::il2cpp_type_get_name == nullptr || il::api::il2cpp_runtime_invoke == nullptr) {
    LOGW("xr-a: diag: IL2CPP API not resolved; XRLayout hooks not installed (the camera probe still runs)");
    return;
  }
  bool a = hk::install<DiagXRLayoutAddCamera>(
      hk::Target{kXR, "XRLayout", "AddCamera", 2}.types({"UnityEngine.Camera", "System.Boolean"}));
  bool p = hk::install<DiagXRLayoutAddPass>(
      hk::Target{kXR, "XRLayout", "AddPass", 2}.types({"UnityEngine.Camera", "UnityEngine.Experimental.Rendering.XRPass"}));
  g_hooks_ok = a && p;
  LOGI("xr-a: diag: XRLayout hooks: AddCamera=%d AddPass=%d%s", a ? 1 : 0, p ? 1 : 0,
       a && p ? "" : " (counts in the probe lines stay 0 for a missing one)");
}

int route_a_color_space() {
  static int cached = -2;  // game thread only
  if (cached != -2) return cached;
  cached = -1;
  const MethodInfo *m = getter(kUE, "QualitySettings", "get_activeColorSpace", 0, "UnityEngine.ColorSpace");
  int32_t v = -1;
  if (m != nullptr && get_val(m, nullptr, &v)) cached = v == 0 ? 0 : v == 1 ? 1 : -1;
  LOGI("xr-a: QualitySettings.activeColorSpace = %d (%s)", v,
       cached == 0 ? "Gamma" : cached == 1 ? "Linear" : m ? "unknown value" : "getter unavailable");
  return cached;
}

void route_a_diag_tick(int64_t now, bool step3_ok) {
  if (!g_diag_on || pr.closed || !step3_ok) return;
  if (pr.start_ns == 0) {
    pr.start_ns = now;
    pr.next_ns = now;
    resolve_api();
    g_window = true;
    LOGI("xr-a: diag: step 3 OK: camera probe every 5 s for 30 s; XRLayout capture window open");
  }
  if (now < pr.next_ns) return;
  if (pr.count >= kProbes) {
    g_window = false;
    pr.closed = true;
    LOGI("xr-a: diag: window closed after %d probes; final counts: AddCamera=%" PRIu64 " (enableXR=%" PRIu64
         ", XR-supported=%" PRIu64 ") AddPass=%" PRIu64 " (emptyPass=%" PRIu64 ", enabled=%" PRIu64 ")",
         pr.count, g_n_cam.load(), g_n_cam_xr.load(), g_n_cam_supported.load(), g_n_pass.load(), g_n_pass_empty.load(),
         g_n_pass_enabled.load());
    return;
  }
  pr.next_ns += kProbeEveryNs;
  log_xr_state(pr.count);
  log_cameras(pr.count);
  pr.count++;
  g_cap_cam = kCapCam;  // the hooks log URP's next calls
  g_cap_pass = kCapPass;
}

}  // namespace zomg::xr
