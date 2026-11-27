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
//  - Camera.targetTexture probe (A1k): hooks on Camera.set_targetTexture(RenderTexture) and on the icall stub it
//    calls, Camera.set_targetTexture_Injected(IntPtr self, IntPtr value) (whichever IL2CPP kept as a real call). From
//    il2cpp_init on, the first 16 assignments log the camera, the RT, whether they are CommonBackgroundScreen's
//    _camera/mainRTT/blurRTT, and the caller (IL2CPP's managed frame walk, plus the first native return addresses
//    outside libzomg as library+offset). At step 3 OK and at the end of the window, one "scene" probe logs
//    CommonBackgroundScreen.instance, its _camera, mainRTT, blurRTT and mainRawImg (enabled, texture, Canvas
//    renderMode), Screen.width/height and Stereoscope.Exists.
//  - notarget experiment (A1l, debug.zomg.xr.a.notarget=1, default 0, independent of the diag gate): from step 3 OK
//    while route A's display runs, the main camera (CommonBackgroundScreen._camera; else the only Game camera URP's
//    XRLayout.AddCamera sees) renders with no targetTexture, so URP's XR rule can pass. The two hooks substitute null
//    for any non-null RT assigned to that camera only (matched by native pointer, UnityEngine.Object.m_CachedPtr);
//    a one-shot set_targetTexture(null) clears the target already assigned; every 5 s a re-check nulls it again if
//    it came back (at most 8 times). If route A fails, the hooks stop substituting and the target is restored from
//    CommonBackgroundScreen.mainRTT. Every lookup miss logs and the experiment does nothing.
//  - Position probe (A1m): each camera line also logs its transform position, lossyScale, fieldOfView, near and far;
//    each captured AddPass line also logs the eye's world position from the pass's view matrix and its offset from the
//    camera, in game units.
//  - Clear/alpha probe (passthrough): each camera line also logs clearFlags, backgroundColor (with alpha), allowHDR
//    and, with URP data, renderPostProcessing and dithering; probe 0 also logs the URP asset's
//    allowPostProcessAlphaOutput (GraphicsSettings.currentRenderPipeline). Whether Unity's own alpha can reach 0 where
//    nothing is drawn depends on these (URP's post-processing writes alpha 1 unless that flag is set).
//  - Canvas probe (A1m, missing UI): at step 3 OK and at the window end, up to 24 active Canvases (name, renderMode,
//    worldCamera, sortingOrder, isRootCanvas, planeDistance) via Object.FindObjectsByType/FindObjectsOfType(Type),
//    only when UnityEngine.Object and Canvas are already initialised.
// Managed code runs only on Unity's main thread (MainMenu::Update, and URP's render loop, which calls the hooked
// methods there). Every lookup is cached once; every miss logs once and that item is skipped.
#include <dlfcn.h>
#include <sys/system_properties.h>
#include <unwind.h>

#include <atomic>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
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

// A static or instance method picked by its exact parameter type names. Quiet on a miss (callers try several).
const MethodInfo *method_by_params(const char *ns, const char *cls, const char *name,
                                   std::initializer_list<const char *> types) {
  Il2CppClass *k = il::find_class(ns, cls);
  if (k == nullptr) return nullptr;
  void *iter = nullptr;
  while (const MethodInfo *m = il::api::il2cpp_class_get_methods(k, &iter)) {
    const char *n = il::api::il2cpp_method_get_name(m);
    if (n == nullptr || std::strcmp(n, name) != 0 || il::api::il2cpp_method_get_param_count(m) != types.size()) continue;
    if (il::api::il2cpp_method_is_generic != nullptr && il::api::il2cpp_method_is_generic(m)) continue;
    uint32_t i = 0;
    bool ok = true;
    for (const char *t : types) ok = ok && il::type_name(il::api::il2cpp_method_get_param(m, i++)) == t;
    if (ok) return m;
  }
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
struct Color {
  float r, g, b, a;
};
const char *clear_name(int c) {
  switch (c) {
    case 1: return "Skybox";
    case 2: return "SolidColor";
    case 3: return "Depth";
    case 4: return "Nothing";
    default: return "?";
  }
}
struct Vec3 {
  float x, y, z;
};
struct Mat4 {
  float m[16];  // UnityEngine.Matrix4x4 field order: m00 m10 m20 m30 m01 ... (column-major); m[col * 4 + row]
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
  // targetTexture probe and notarget experiment
  std::optional<size_t> cached_ptr;  // UnityEngine.Object.m_CachedPtr: the native object, what the _Injected icall gets
  const MethodInfo *set_target = nullptr, *active_enabled = nullptr, *screen_w = nullptr, *screen_h = nullptr,
                   *stereo_exists = nullptr, *raw_texture = nullptr, *graphic_canvas = nullptr,
                   *canvas_root = nullptr, *canvas_mode = nullptr, *canvas_world_cam = nullptr;
  // Position probe (A1m: rotation tracked, translation not): camera transform and lens, and the view matrix URP got
  // for each XR pass (XRPass.GetViewMatrix(int)), from which the eye's world position follows.
  const MethodInfo *get_transform = nullptr, *tr_pos = nullptr, *tr_lossy = nullptr, *cam_fov = nullptr,
                   *cam_near = nullptr, *cam_far = nullptr, *pass_view = nullptr, *tr_fwd = nullptr;
  // Clear/alpha probe (passthrough).
  const MethodInfo *cam_clear = nullptr, *cam_bg = nullptr, *cam_hdr = nullptr, *ucd_postfx = nullptr,
                   *ucd_dither = nullptr, *gs_pipeline = nullptr, *urp_alpha_out = nullptr;
  // Canvas probe: Object.FindObjectsByType/FindObjectsOfType (whichever overload survived) on System.Type Canvas.
  Il2CppClass *canvas_class = nullptr;
  const MethodInfo *find_objects = nullptr;
  int find_kind = 0;  // 1 (Type, FindObjectsInactive, FindObjectsSortMode), 2 (Type, FindObjectsSortMode),
                      // 3 (Type, Boolean), 4 (Type)
  const MethodInfo *canvas_sorting = nullptr, *canvas_is_root = nullptr, *canvas_plane = nullptr;
  Il2CppClass *cbs = nullptr;  // Assets.Scripts.Unity.UI_New.CommonBackgroundScreen
  FieldInfo *cbs_instance = nullptr;
  std::optional<size_t> cbs_camera, cbs_main_rtt, cbs_blur_rtt, cbs_main_raw;
};
Api api;

constexpr const char *kUE = "UnityEngine";
constexpr const char *kURP = "UnityEngine.Rendering.Universal";
constexpr const char *kXR = "UnityEngine.Experimental.Rendering";
constexpr const char *kGameUI = "Assets.Scripts.Unity.UI_New";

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
  api.cached_ptr = field_off(kUE, "Object", "m_CachedPtr");
  api.set_target = getter(kUE, "Camera", "set_targetTexture", 1, "System.Void");
  api.active_enabled = getter(kUE, "Behaviour", "get_isActiveAndEnabled", 0, "System.Boolean");
  api.screen_w = getter(kUE, "Screen", "get_width", 0, "System.Int32");
  api.screen_h = getter(kUE, "Screen", "get_height", 0, "System.Int32");
  api.raw_texture = getter("UnityEngine.UI", "RawImage", "get_texture", 0, "UnityEngine.Texture");
  api.graphic_canvas = getter("UnityEngine.UI", "Graphic", "get_canvas", 0, "UnityEngine.Canvas");
  api.canvas_root = getter(kUE, "Canvas", "get_rootCanvas", 0, "UnityEngine.Canvas");
  api.canvas_mode = getter(kUE, "Canvas", "get_renderMode", 0, "UnityEngine.RenderMode");
  api.canvas_world_cam = getter(kUE, "Canvas", "get_worldCamera", 0, "UnityEngine.Camera");
  api.stereo_exists = getter(kGameUI, "Stereoscope", "get_Exists", 0, "System.Boolean");
  api.get_transform = getter(kUE, "Component", "get_transform", 0, "UnityEngine.Transform");
  api.tr_pos = getter(kUE, "Transform", "get_position", 0, "UnityEngine.Vector3");
  api.tr_lossy = getter(kUE, "Transform", "get_lossyScale", 0, "UnityEngine.Vector3");
  api.tr_fwd = getter(kUE, "Transform", "get_forward", 0, "UnityEngine.Vector3");
  api.cam_fov = getter(kUE, "Camera", "get_fieldOfView", 0, "System.Single");
  api.cam_near = getter(kUE, "Camera", "get_nearClipPlane", 0, "System.Single");
  api.cam_far = getter(kUE, "Camera", "get_farClipPlane", 0, "System.Single");
  api.pass_view = getter(kXR, "XRPass", "GetViewMatrix", 1, "UnityEngine.Matrix4x4");
  api.cam_clear = getter(kUE, "Camera", "get_clearFlags", 0, "UnityEngine.CameraClearFlags");
  api.cam_bg = getter(kUE, "Camera", "get_backgroundColor", 0, "UnityEngine.Color");
  api.cam_hdr = getter(kUE, "Camera", "get_allowHDR", 0, "System.Boolean");
  api.ucd_postfx = getter(kURP, "UniversalAdditionalCameraData", "get_renderPostProcessing", 0, "System.Boolean");
  api.ucd_dither = getter(kURP, "UniversalAdditionalCameraData", "get_dithering", 0, "System.Boolean");
  api.gs_pipeline = getter("UnityEngine.Rendering", "GraphicsSettings", "get_currentRenderPipeline", 0,
                           "UnityEngine.Rendering.RenderPipelineAsset");
  api.urp_alpha_out = getter(kURP, "UniversalRenderPipelineAsset", "get_allowPostProcessAlphaOutput", 0, "System.Boolean");
  api.canvas_class = il::find_class(kUE, "Canvas");
  api.canvas_sorting = getter(kUE, "Canvas", "get_sortingOrder", 0, "System.Int32");
  api.canvas_is_root = getter(kUE, "Canvas", "get_isRootCanvas", 0, "System.Boolean");
  api.canvas_plane = getter(kUE, "Canvas", "get_planeDistance", 0, "System.Single");
  {
    struct Cand {
      const char *name;
      std::initializer_list<const char *> types;
      int kind;
    };
    const Cand cands[] = {
        {"FindObjectsByType", {"System.Type", "UnityEngine.FindObjectsInactive", "UnityEngine.FindObjectsSortMode"}, 1},
        {"FindObjectsByType", {"System.Type", "UnityEngine.FindObjectsSortMode"}, 2},
        {"FindObjectsOfType", {"System.Type", "System.Boolean"}, 3},
        {"FindObjectsOfType", {"System.Type"}, 4},
    };
    for (const Cand &c : cands) {
      if ((api.find_objects = method_by_params(kUE, "Object", c.name, c.types)) != nullptr) {
        api.find_kind = c.kind;
        break;
      }
    }
    if (api.find_objects == nullptr) {
      LOGW("xr-a: diag: no UnityEngine.Object.FindObjectsByType/FindObjectsOfType(System.Type, ...) overload; the "
           "canvas probe is skipped");
    }
  }
  api.cbs = il::find_class(kGameUI, "CommonBackgroundScreen");
  if (api.cbs == nullptr) LOGW("xr-a: diag: %s.CommonBackgroundScreen not found; its items are skipped", kGameUI);
  api.cbs_instance = api.cbs ? il::find_field(api.cbs, "instance") : nullptr;
  if (api.cbs && api.cbs_instance == nullptr) LOGW("xr-a: diag: CommonBackgroundScreen.instance not found");
  api.cbs_camera = field_off(kGameUI, "CommonBackgroundScreen", "_camera");
  api.cbs_main_rtt = field_off(kGameUI, "CommonBackgroundScreen", "mainRTT");
  api.cbs_blur_rtt = field_off(kGameUI, "CommonBackgroundScreen", "blurRTT");
  api.cbs_main_raw = field_off(kGameUI, "CommonBackgroundScreen", "mainRawImg");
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

// Camera world position (false if unavailable).
bool camera_position(Il2CppObject *cam, Vec3 *out) {
  Il2CppObject *tr = cam ? get_obj(api.get_transform, cam) : nullptr;
  return tr != nullptr && get_val(api.tr_pos, tr, out);
}

void log_camera_transform(int probe, uint64_t i, Il2CppObject *cam) {
  Il2CppObject *tr = get_obj(api.get_transform, cam);
  Vec3 pos{NAN, NAN, NAN}, scale{NAN, NAN, NAN};
  float fov = NAN, zn = NAN, zf = NAN;
  if (tr != nullptr) {
    get_val(api.tr_pos, tr, &pos);
    get_val(api.tr_lossy, tr, &scale);
  }
  get_val(api.cam_fov, cam, &fov);
  get_val(api.cam_near, cam, &zn);
  get_val(api.cam_far, cam, &zf);
  LOGI("xr-a: diag: probe %d: cam[%" PRIu64 "]   transform position (%.3f, %.3f, %.3f) lossyScale (%.3f, %.3f, %.3f) | "
       "fieldOfView %.1f near %.3f far %.1f (game units; head motion arrives in metres x debug.zomg.xr.a.worldscale)",
       probe, i, static_cast<double>(pos.x), static_cast<double>(pos.y), static_cast<double>(pos.z),
       static_cast<double>(scale.x), static_cast<double>(scale.y), static_cast<double>(scale.z), static_cast<double>(fov),
       static_cast<double>(zn), static_cast<double>(zf));
}

bool static_owner_inited(const MethodInfo *m);  // defined below; guards static invokes (no early .cctor)

void log_cameras(int probe) {
  Il2CppObject *arr = static_owner_inited(api.all_cameras) ? get_obj(api.all_cameras, nullptr) : nullptr;
  if (arr == nullptr) {
    LOGW("xr-a: diag: probe %d: Camera.allCameras unavailable", probe);
    return;
  }
  const uint64_t n = il::read_field<uint64_t>(arr, kArrayMaxLength);
  LOGI("xr-a: diag: probe %d: Camera.allCameras = %" PRIu64 " enabled camera(s)%s", probe, n,
       n > kMaxCameras ? " (logging the first 12)" : "");
  if (probe == 0) {
    Il2CppObject *asset = static_owner_inited(api.gs_pipeline) ? get_obj(api.gs_pipeline, nullptr) : nullptr;
    Il2CppClass *ak = asset && il::api::il2cpp_object_get_class ? il::api::il2cpp_object_get_class(asset) : nullptr;
    const char *an = ak && il::api::il2cpp_class_get_name ? il::api::il2cpp_class_get_name(ak) : "?";
    if (an == nullptr) an = "?";
    bool alpha_out = false;
    // Only on the URP asset class itself (the getter's declaring class); anything else is logged as unknown.
    const bool is_urp = an != nullptr && std::strcmp(an, "UniversalRenderPipelineAsset") == 0;
    const bool have = is_urp && get_val(api.urp_alpha_out, asset, &alpha_out);
    LOGI("xr-a: diag: probe 0: render pipeline asset %p (%s): allowPostProcessAlphaOutput=%d (with post-processing on "
         "and this 0, URP writes alpha 1)",
         static_cast<void *>(asset), an, have ? (alpha_out ? 1 : 0) : -1);
  }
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
    log_camera_transform(probe, i, cam);
    {
      int32_t clear = -1;
      Color bg{NAN, NAN, NAN, NAN};
      bool hdr = false;
      const bool have_hdr = get_val(api.cam_hdr, cam, &hdr);
      get_val(api.cam_clear, cam, &clear);
      get_val(api.cam_bg, cam, &bg);
      LOGI("xr-a: diag: probe %d: cam[%" PRIu64 "]   clearFlags=%d(%s) backgroundColor=(%.3f, %.3f, %.3f, alpha %.3f) "
           "allowHDR=%d",
           probe, i, clear, clear_name(clear), static_cast<double>(bg.r), static_cast<double>(bg.g),
           static_cast<double>(bg.b), static_cast<double>(bg.a), have_hdr ? (hdr ? 1 : 0) : -1);
    }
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
    bool postfx = false, dither = false;
    const bool have_postfx = get_val(api.ucd_postfx, ucd, &postfx), have_dither = get_val(api.ucd_dither, ucd, &dither);
    LOGI("xr-a: diag: probe %d: cam[%" PRIu64 "]   URP renderType=%d(%s) allowXRRendering=%d camera stack=%d%s "
         "renderPostProcessing=%d dithering=%d",
         probe, i, have_type ? rtype : -1, !have_type ? "?" : rtype == 0 ? "Base" : rtype == 1 ? "Overlay" : "other",
         have_allow ? (allow ? 1 : 0) : -1, stack, stack < 0 ? " (null list)" : "",
         have_postfx ? (postfx ? 1 : 0) : -1, have_dither ? (dither ? 1 : 0) : -1);
  }
}

struct Probe {
  int64_t start_ns = 0, next_ns = 0;
  int count = 0;
  bool closed = false;
};
Probe pr;

// ---- XRLayout hooks (Unity main thread, inside URP's render loop).
void maybe_collect_candidate(Il2CppObject *camera);  // notarget (below)

bool supported_by_urp_rule(Il2CppObject *cam, bool enable_xr) {
  int32_t type = -1;
  get_val(api.cam_type, cam, &type);
  Il2CppObject *rt = get_obj(api.target_tex, cam);
  return (type == 1 || type == 8) && rt == nullptr && enable_xr;
}

ZOMG_HOOK(DiagXRLayoutAddCamera, void, (Il2CppObject * self, Il2CppObject *camera, bool enable_xr, const MethodInfo *mi)) {
  maybe_collect_candidate(camera);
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

// The eye's world position and forward from the view matrix URP got for this pass (Unity's display code built it
// from the camera transform and our deviceAnchorToEyePose; URP adds views before AddPass in CreateDefaultLayout).
// view = [R | t] with orthonormal R (z row negated: GL view space), so eye = -R^T t and forward = -(row 2 of R).
void log_pass_view(Il2CppObject *camera, Il2CppObject *pass, int32_t multi) {
  if (api.pass_view == nullptr) return;
  int32_t idx = 0;
  void *args[1] = {&idx};
  Mat4 v{};
  if (!get_val(api.pass_view, pass, &v, args)) return;
  auto R = [&](int r, int c) { return static_cast<double>(v.m[c * 4 + r]); };
  const double t[3] = {static_cast<double>(v.m[12]), static_cast<double>(v.m[13]), static_cast<double>(v.m[14])};
  double eye[3], fwd[3];
  for (int c = 0; c < 3; c++) {
    eye[c] = -(R(0, c) * t[0] + R(1, c) * t[1] + R(2, c) * t[2]);
    fwd[c] = -R(2, c);
  }
  Vec3 cp{NAN, NAN, NAN};
  const bool have_cam = camera_position(camera, &cp);
  const double d[3] = {eye[0] - cp.x, eye[1] - cp.y, eye[2] - cp.z};
  LOGI("xr-a: diag: URP pass %d view: eye world (%.3f, %.3f, %.3f) forward (%.2f, %.2f, %.2f) | camera transform "
       "(%.3f, %.3f, %.3f) | eye - camera (%.3f, %.3f, %.3f), |d| %.3f game units%s",
       multi, eye[0], eye[1], eye[2], fwd[0], fwd[1], fwd[2], static_cast<double>(cp.x), static_cast<double>(cp.y),
       static_cast<double>(cp.z), d[0], d[1], d[2], std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]),
       have_cam ? "" : " (camera transform unavailable)");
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
    if (en && !is_empty && views > 0) log_pass_view(camera, pass, multi);
  }
  orig(self, camera, pass, mi);
}

// ---- Camera.targetTexture probe and the notarget experiment (game thread: Unity's main thread).
constexpr int kCapTargetCalls = 16;  // probe lines (diag gate)
constexpr int kCapSubstLog = 32;     // substitution lines (notarget)
constexpr int kMaxRenull = 8;        // re-check re-nulls before giving up
constexpr int kMaxCandidates = 4;
constexpr int64_t kRecheckEveryNs = 5'000'000'000LL;

bool g_notarget = false;  // debug.zomg.xr.a.notarget=1; set once in route_a_diag_early_init
bool g_target_hooks_ok = false;
std::atomic<bool> g_nt_armed{false};      // hooks substitute null for the main camera's RT
std::atomic<intptr_t> g_main_native{0};   // m_CachedPtr of the main camera; 0 = unknown
std::atomic<bool> g_main_pending{false};  // armed without CBS._camera: AddCamera collects Game cameras
std::atomic<int> g_target_calls{0}, g_subst_logged{0};
std::atomic<uint64_t> g_n_set_managed{0}, g_n_set_direct{0}, g_n_subst{0};
thread_local int t_in_managed_setter = 0;  // > 0 while our Camera.set_targetTexture hook runs the original

intptr_t cached_ptr(Il2CppObject *o) {
  return o != nullptr && api.cached_ptr ? il::read_field<intptr_t>(o, *api.cached_ptr) : 0;
}

bool class_inited(Il2CppClass *k) {
  return k != nullptr && il::api::il2cpp_class_is_inited != nullptr && il::api::il2cpp_class_is_inited(k);
}

struct Cbs {
  Il2CppObject *inst = nullptr, *cam = nullptr, *main_rtt = nullptr, *blur_rtt = nullptr, *main_raw = nullptr;
};
// CommonBackgroundScreen.instance and its fields. Never runs its static constructor; all null if not there yet.
Cbs read_cbs() {
  Cbs c;
  if (!class_inited(api.cbs) || api.cbs_instance == nullptr) return c;
  auto v = il::static_get<Il2CppObject *>(api.cbs_instance, il::ClassInit::IfInited);
  c.inst = v ? *v : nullptr;
  if (c.inst == nullptr) return c;
  if (api.cbs_camera) c.cam = il::read_field<Il2CppObject *>(c.inst, *api.cbs_camera);
  if (api.cbs_main_rtt) c.main_rtt = il::read_field<Il2CppObject *>(c.inst, *api.cbs_main_rtt);
  if (api.cbs_blur_rtt) c.blur_rtt = il::read_field<Il2CppObject *>(c.inst, *api.cbs_blur_rtt);
  if (api.cbs_main_raw) c.main_raw = il::read_field<Il2CppObject *>(c.inst, *api.cbs_main_raw);
  return c;
}

// " = CBS.mainRTT" etc. for a native RT pointer, "" if none matches.
const char *rt_tag(const Cbs &c, intptr_t native) {
  if (native == 0) return "";
  if (c.main_rtt && cached_ptr(c.main_rtt) == native) return " = CBS.mainRTT";
  if (c.blur_rtt && cached_ptr(c.blur_rtt) == native) return " = CBS.blurRTT";
  return "";
}

// The enabled camera whose native object is `native` (Camera.allCameras), or nullptr.
Il2CppObject *camera_by_native(intptr_t native, bool *in_all) {
  if (in_all) *in_all = false;
  if (native == 0) return nullptr;
  Il2CppObject *arr = get_obj(api.all_cameras, nullptr);
  if (arr == nullptr) return nullptr;
  const uint64_t n = il::read_field<uint64_t>(arr, kArrayMaxLength);
  for (uint64_t i = 0; i < n && i < 64; i++) {
    auto *cam = il::read_field<Il2CppObject *>(arr, kArrayData + 8 * i);
    if (cam != nullptr && cached_ptr(cam) == native) {
      if (in_all) *in_all = true;
      return cam;
    }
  }
  return nullptr;
}

// Caller identity. IL2CPP's frame walk (managed frames only, mapped from native return addresses) gives names;
// the native unwind gives the first return addresses outside libzomg as library+offset (no bytes).
using Il2CppFrameWalkFn = void (*)(const void *frame_info, void *user);  // frame_info: Il2CppStackFrameInfo*
using WalkFn = void (*)(Il2CppFrameWalkFn, void *);
using MethodClassFn = Il2CppClass *(*)(const MethodInfo *);
struct WalkApi {
  bool done = false;
  WalkFn walk = nullptr;
  MethodClassFn method_class = nullptr;
};
WalkApi wapi;
void resolve_walk() {
  if (wapi.done) return;
  wapi.done = true;
  void *h = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD);
  if (h != nullptr) {
    wapi.walk = reinterpret_cast<WalkFn>(dlsym(h, "il2cpp_current_thread_walk_frame_stack"));
    wapi.method_class = reinterpret_cast<MethodClassFn>(dlsym(h, "il2cpp_method_get_class"));
  }
  LOGI("xr-a: diag: caller identity: il2cpp_current_thread_walk_frame_stack %s, il2cpp_method_get_class %s",
       wapi.walk ? "exported" : "MISSING (native return addresses only)", wapi.method_class ? "exported" : "MISSING");
}

constexpr int kWalkMax = 48;
struct WalkCtx {
  const MethodInfo *m[kWalkMax];
  int n = 0, total = 0;
};
void walk_cb(const void *info, void *user) {
  auto *c = static_cast<WalkCtx *>(user);
  c->total++;
  // Il2CppStackFrameInfo starts with `const MethodInfo *method` in every IL2CPP version; nothing else is read.
  if (info != nullptr && c->n < kWalkMax) c->m[c->n++] = *static_cast<const MethodInfo *const *>(info);
}
std::string method_label(const MethodInfo *m) {
  if (m == nullptr) return "?";
  const char *mn = il::api::il2cpp_method_get_name(m);
  Il2CppClass *k = wapi.method_class ? wapi.method_class(m) : nullptr;
  const char *kn = k && il::api::il2cpp_class_get_name ? il::api::il2cpp_class_get_name(k) : nullptr;
  std::string s = kn ? kn : "?";
  s += "::";
  s += mn ? mn : "?";
  return s;
}
std::string managed_callers() {
  resolve_walk();
  if (wapi.walk == nullptr) return "n/a";
  WalkCtx c;
  wapi.walk(&walk_cb, &c);
  if (c.n == 0) return "no managed frames";
  // Order as IL2CPP reports it (expected innermost first). Long stacks: the first 6 and the last 3.
  std::string s;
  char b[32];
  snprintf(b, sizeof b, "[%d] ", c.total);
  s = b;
  for (int i = 0; i < c.n; i++) {
    if (c.n > 9 && i == 6) {
      s += " < ...";
      i = c.n - 3;
    }
    if (i > 0) s += " < ";
    s += method_label(c.m[i]);
  }
  return s;
}

struct UwCtx {
  uintptr_t pc[16];
  int n = 0;
};
_Unwind_Reason_Code uw_cb(_Unwind_Context *ctx, void *user) {
  auto *u = static_cast<UwCtx *>(user);
  const uintptr_t pc = _Unwind_GetIP(ctx);
  if (pc == 0) return _URC_END_OF_STACK;
  u->pc[u->n++] = pc;
  return u->n >= 16 ? _URC_END_OF_STACK : _URC_NO_REASON;
}
std::string native_callers() {
  UwCtx u;
  _Unwind_Backtrace(&uw_cb, &u);
  Dl_info self{};
  if (dladdr(reinterpret_cast<const void *>(&native_callers), &self) == 0) self.dli_fbase = nullptr;
  std::string s;
  int shown = 0;
  for (int i = 0; i < u.n && shown < 3; i++) {
    Dl_info di{};
    if (dladdr(reinterpret_cast<const void *>(u.pc[i]), &di) == 0) continue;
    if (di.dli_fbase == self.dli_fbase) continue;  // our hook frames
    const char *slash = di.dli_fname ? std::strrchr(di.dli_fname, '/') : nullptr;
    char b[96];
    snprintf(b, sizeof b, "%s%s+0x%" PRIxPTR, shown ? " < " : "", slash ? slash + 1 : di.dli_fname ? di.dli_fname : "?",
             u.pc[i] - reinterpret_cast<uintptr_t>(di.dli_fbase));
    s += b;
    shown++;
  }
  return shown ? s : "none";
}

bool is_main_native(intptr_t cam_native) {
  const intptr_t m = g_main_native.load(std::memory_order_relaxed);
  return m != 0 && cam_native == m;
}

void log_subst(const char *via, intptr_t cam_native, intptr_t rt_native, const std::string &cam_name,
               const std::string &rt_desc) {
  const uint64_t n = g_n_subst.fetch_add(1, std::memory_order_relaxed) + 1;
  if (g_subst_logged.fetch_add(1, std::memory_order_relaxed) >= kCapSubstLog) return;
  const Cbs c = read_cbs();
  LOGI("xr-a: diag: notarget: substitution #%" PRIu64 " via %s: camera '%s' (native %p) was given %s (native %p%s); "
       "passed null instead",
       n, via, cam_name.c_str(), reinterpret_cast<void *>(cam_native), rt_desc.c_str(),
       reinterpret_cast<void *>(rt_native), rt_tag(c, rt_native));
}

struct SetterDepth {
  SetterDepth() { t_in_managed_setter++; }
  ~SetterDepth() { t_in_managed_setter--; }  // also on a managed exception unwinding through the hook
};

// Camera.set_targetTexture(RenderTexture): managed objects, so names and sizes are cheap here.
ZOMG_HOOK(DiagCamSetTarget, void, (Il2CppObject * self, Il2CppObject *value, const MethodInfo *mi)) {
  g_n_set_managed.fetch_add(1, std::memory_order_relaxed);
  const intptr_t cam_native = cached_ptr(self);
  Il2CppObject *pass = value;
  const bool subst = value != nullptr && self != nullptr && g_nt_armed.load(std::memory_order_relaxed) &&
                     is_main_native(cam_native);
  const bool probe = g_diag_on && g_target_calls.load(std::memory_order_relaxed) < kCapTargetCalls;
  if (probe || subst) resolve_api();
  if (probe) {
    const int i = g_target_calls.fetch_add(1, std::memory_order_relaxed);
    if (i < kCapTargetCalls) {
      const Cbs c = read_cbs();
      const intptr_t rt_native = cached_ptr(value);
      LOGI("xr-a: diag: targetTexture call #%d via Camera.set_targetTexture: camera '%s' (native %p%s) <- %s "
           "(native %p%s)%s | managed callers: %s | native callers: %s",
           i + 1, self ? get_name(api.obj_name, self).c_str() : "null", reinterpret_cast<void *>(cam_native),
           c.cam && c.cam == self ? " = CBS._camera" : "", describe_target(value).c_str(),
           reinterpret_cast<void *>(rt_native), rt_tag(c, rt_native), subst ? " [notarget: substituted null]" : "",
           managed_callers().c_str(), native_callers().c_str());
    }
  }
  if (subst) {
    log_subst("Camera.set_targetTexture", cam_native, cached_ptr(value), get_name(api.obj_name, self),
              describe_target(value));
    pass = nullptr;
  }
  SetterDepth depth;
  orig(self, pass, mi);
}

// Camera.set_targetTexture_Injected(IntPtr self, IntPtr value): the icall stub every managed assignment ends in.
// Inside our set_targetTexture hook it only counts; it acts on direct calls (or if IL2CPP inlined the setter).
ZOMG_STATIC_HOOK(DiagCamSetTargetInjected, void, (intptr_t self, intptr_t value, const MethodInfo *mi)) {
  if (t_in_managed_setter > 0) {
    orig(self, value, mi);
    return;
  }
  g_n_set_direct.fetch_add(1, std::memory_order_relaxed);
  intptr_t pass = value;
  const bool subst = value != 0 && g_nt_armed.load(std::memory_order_relaxed) && is_main_native(self);
  const bool probe = g_diag_on && g_target_calls.load(std::memory_order_relaxed) < kCapTargetCalls;
  if (probe || subst) resolve_api();
  bool in_all = false;
  Il2CppObject *cam = (probe || subst) ? camera_by_native(self, &in_all) : nullptr;
  const std::string cam_name = cam ? get_name(api.obj_name, cam) : "? (not an enabled camera)";
  if (probe) {
    const int i = g_target_calls.fetch_add(1, std::memory_order_relaxed);
    if (i < kCapTargetCalls) {
      const Cbs c = read_cbs();
      LOGI("xr-a: diag: targetTexture call #%d via set_targetTexture_Injected (direct icall): camera '%s' (native %p%s) "
           "<- native RT %p%s%s | managed callers: %s | native callers: %s",
           i + 1, cam_name.c_str(), reinterpret_cast<void *>(self),
           c.cam && cached_ptr(c.cam) == self ? " = CBS._camera" : "", reinterpret_cast<void *>(value),
           rt_tag(c, value), subst ? " [notarget: substituted null]" : "", managed_callers().c_str(),
           native_callers().c_str());
    }
  }
  if (subst) {
    log_subst("set_targetTexture_Injected", self, value, cam_name, "a native RT");
    pass = 0;
  }
  orig(self, pass, mi);
}

// ---- Scene probe: who owns the RT and how it reaches the screen.
const char *render_mode_name(int m) {
  switch (m) {
    case 0: return "ScreenSpaceOverlay";
    case 1: return "ScreenSpaceCamera";
    case 2: return "WorldSpace";
    default: return "?";
  }
}
int get_bool(const MethodInfo *m, void *obj) {
  bool b = false;
  return obj != nullptr && get_val(m, obj, &b) ? (b ? 1 : 0) : -1;
}

// A static getter may be invoked only if its class is already initialised: runtime_invoke would
// otherwise run the class's static constructor at a time we chose (review must-fix).
bool static_owner_inited(const MethodInfo *m) {
  resolve_walk();
  return m != nullptr && wapi.method_class != nullptr && class_inited(wapi.method_class(m));
}

void log_scene(const char *when) {
  int32_t sw = -1, sh = -1;
  if (static_owner_inited(api.screen_w)) get_val(api.screen_w, nullptr, &sw);
  if (static_owner_inited(api.screen_h)) get_val(api.screen_h, nullptr, &sh);
  int stereo = -1;  // -1: n/a (getter missing or Stereoscope class not initialised)
  if (static_owner_inited(api.stereo_exists)) {
    if (bool b = false; get_val(api.stereo_exists, nullptr, &b)) stereo = b ? 1 : 0;
  }
  LOGI("xr-a: diag: scene (%s): Screen %dx%d | Stereoscope.Exists=%d", when, sw, sh, stereo);
  if (api.cbs == nullptr) return;
  if (!class_inited(api.cbs)) {
    LOGI("xr-a: diag: scene (%s): CommonBackgroundScreen class not initialised (no instance yet)", when);
    return;
  }
  const Cbs c = read_cbs();
  bool in_all = false;
  camera_by_native(cached_ptr(c.cam), &in_all);
  LOGI("xr-a: diag: scene (%s): CommonBackgroundScreen.instance=%p _camera=%p '%s' (native %p, enabled=%d, in "
       "Camera.allCameras=%d, targetTexture=%s) | mainRTT=%p %s (native %p) | blurRTT=%p %s",
       when, static_cast<void *>(c.inst), static_cast<void *>(c.cam), c.cam ? get_name(api.obj_name, c.cam).c_str() : "-",
       reinterpret_cast<void *>(cached_ptr(c.cam)), get_bool(api.enabled, c.cam), in_all ? 1 : 0,
       c.cam ? describe_target(get_obj(api.target_tex, c.cam)).c_str() : "-", static_cast<void *>(c.main_rtt),
       describe_target(c.main_rtt).c_str(), reinterpret_cast<void *>(cached_ptr(c.main_rtt)),
       static_cast<void *>(c.blur_rtt), describe_target(c.blur_rtt).c_str());
  if (c.main_raw == nullptr) {
    LOGI("xr-a: diag: scene (%s): mainRawImg=null", when);
    return;
  }
  Il2CppObject *tex = get_obj(api.raw_texture, c.main_raw);
  Il2CppObject *canvas = get_obj(api.graphic_canvas, c.main_raw);
  Il2CppObject *root = canvas ? get_obj(api.canvas_root, canvas) : nullptr;
  int32_t mode = -1, root_mode = -1;
  if (canvas) get_val(api.canvas_mode, canvas, &mode);
  if (root) get_val(api.canvas_mode, root, &root_mode);
  Il2CppObject *wcam = root ? get_obj(api.canvas_world_cam, root) : nullptr;
  LOGI("xr-a: diag: scene (%s): mainRawImg=%p enabled=%d activeAndEnabled=%d texture=%p%s | canvas=%p '%s' "
       "renderMode=%d(%s) enabled=%d | root canvas '%s' renderMode=%d(%s) worldCamera='%s'",
       when, static_cast<void *>(c.main_raw), get_bool(api.enabled, c.main_raw), get_bool(api.active_enabled, c.main_raw),
       static_cast<void *>(tex), tex == nullptr ? "" : tex == c.main_rtt ? " (= mainRTT)" : " (not mainRTT)",
       static_cast<void *>(canvas), canvas ? get_name(api.obj_name, canvas).c_str() : "-", mode, render_mode_name(mode),
       get_bool(api.enabled, canvas), root ? get_name(api.obj_name, root).c_str() : "-", root_mode,
       render_mode_name(root_mode), wcam ? get_name(api.obj_name, wcam).c_str() : "null");
}

// ---- Canvas probe (issue 4: missing UI): up to kMaxCanvases active Canvases, at step 3 OK and at the window end.
// System.Type for Canvas via il2cpp_class_get_type + il2cpp_type_get_object (dlsym; no class init). Only invoked
// with UnityEngine.Object and Canvas already initialised, so no static constructor runs because of us.
constexpr int kMaxCanvases = 24;
using ClassGetTypeFn = const Il2CppType *(*)(Il2CppClass *);
using TypeGetObjectFn = Il2CppObject *(*)(const Il2CppType *);

void log_canvases(const char *when) {
  static ClassGetTypeFn class_get_type = nullptr;
  static TypeGetObjectFn type_get_object = nullptr;
  static bool resolved = false;
  if (!resolved) {
    resolved = true;
    if (void *h = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD)) {
      class_get_type = reinterpret_cast<ClassGetTypeFn>(dlsym(h, "il2cpp_class_get_type"));
      type_get_object = reinterpret_cast<TypeGetObjectFn>(dlsym(h, "il2cpp_type_get_object"));
      dlclose(h);
    }
  }
  if (api.find_objects == nullptr || api.canvas_class == nullptr || class_get_type == nullptr || type_get_object == nullptr) {
    LOGW("xr-a: diag: canvases (%s): skipped (FindObjects %p, Canvas class %p, il2cpp_class_get_type %p, "
         "il2cpp_type_get_object %p)",
         when, static_cast<const void *>(api.find_objects), static_cast<void *>(api.canvas_class),
         reinterpret_cast<void *>(class_get_type), reinterpret_cast<void *>(type_get_object));
    return;
  }
  if (!class_inited(api.canvas_class) || !static_owner_inited(api.find_objects)) {
    LOGI("xr-a: diag: canvases (%s): skipped: UnityEngine.Canvas or UnityEngine.Object not initialised yet (never "
         "forcing a static constructor)",
         when);
    return;
  }
  const Il2CppType *t = class_get_type(api.canvas_class);
  Il2CppObject *type_obj = t ? type_get_object(t) : nullptr;
  if (type_obj == nullptr) {
    LOGW("xr-a: diag: canvases (%s): no System.Type object for Canvas", when);
    return;
  }
  int32_t exclude_inactive = 0, sort_none = 0;
  bool include_inactive = false;
  void *args3[3] = {type_obj, &exclude_inactive, &sort_none};
  void *args2s[2] = {type_obj, &sort_none};
  void *args2b[2] = {type_obj, &include_inactive};
  void *args1[1] = {type_obj};
  void **args = api.find_kind == 1 ? args3 : api.find_kind == 2 ? args2s : api.find_kind == 3 ? args2b : args1;
  Il2CppObject *arr = get_obj(api.find_objects, nullptr, args);
  if (arr == nullptr) {
    LOGW("xr-a: diag: canvases (%s): %s returned null or threw", when, il::api::il2cpp_method_get_name(api.find_objects));
    return;
  }
  const uint64_t n = il::read_field<uint64_t>(arr, kArrayMaxLength);
  int overlay = 0, cam_space = 0, world = 0;
  for (uint64_t i = 0; i < n && i < 512; i++) {
    auto *cv = il::read_field<Il2CppObject *>(arr, kArrayData + 8 * i);
    int32_t mode = -1;
    if (cv != nullptr && get_val(api.canvas_mode, cv, &mode)) {
      overlay += mode == 0;
      cam_space += mode == 1;
      world += mode == 2;
    }
  }
  LOGI("xr-a: diag: canvases (%s): %" PRIu64 " active Canvas object(s) via Object.%s: %d ScreenSpaceOverlay, %d "
       "ScreenSpaceCamera, %d WorldSpace%s",
       when, n, il::api::il2cpp_method_get_name(api.find_objects), overlay, cam_space, world,
       n > kMaxCanvases ? " (listing the first 24)" : "");
  for (uint64_t i = 0; i < n && i < kMaxCanvases; i++) {
    auto *cv = il::read_field<Il2CppObject *>(arr, kArrayData + 8 * i);
    if (cv == nullptr) continue;
    int32_t mode = -1, order = 0;
    float plane = NAN;
    get_val(api.canvas_mode, cv, &mode);
    get_val(api.canvas_sorting, cv, &order);
    get_val(api.canvas_plane, cv, &plane);
    Il2CppObject *wcam = get_obj(api.canvas_world_cam, cv);
    LOGI("xr-a: diag: canvases (%s): [%" PRIu64 "] '%s' renderMode=%d(%s) worldCamera='%s' sortingOrder=%d "
         "isRootCanvas=%d activeAndEnabled=%d planeDistance=%.2f",
         when, i, get_name(api.obj_name, cv).c_str(), mode, render_mode_name(mode),
         wcam ? get_name(api.obj_name, wcam).c_str() : "null", order, get_bool(api.canvas_is_root, cv),
         get_bool(api.active_enabled, cv), static_cast<double>(plane));
  }
}

// ---- notarget driver (game thread, MainMenu::Update while route A runs).
struct NoTarget {
  bool done = false, applied = false;
  int64_t next_ns = 0;
  int renulls = 0, checks_logged = 0, pending_ticks = 0;
  const char *source = "?";
};
NoTarget nt;
// AddCamera candidates while g_main_pending (Unity main thread only).
intptr_t g_cand[kMaxCandidates] = {};
int g_n_cand = 0;
bool g_cand_overflow = false;

void collect_candidate(Il2CppObject *camera) {
  int32_t type = -1;
  if (camera == nullptr) return;
  if (!get_val(api.cam_type, camera, &type) || type != 1) return;  // Game cameras only
  const intptr_t p = cached_ptr(camera);
  if (p == 0) return;
  for (int i = 0; i < g_n_cand; i++)
    if (g_cand[i] == p) return;
  if (g_n_cand < kMaxCandidates) {
    g_cand[g_n_cand++] = p;
  } else {
    g_cand_overflow = true;
  }
}

void maybe_collect_candidate(Il2CppObject *camera) {
  if (g_main_pending.load(std::memory_order_relaxed)) collect_candidate(camera);
}

// The main camera's managed object: CBS._camera if it is the one we matched, else the enabled camera with our
// native pointer.
Il2CppObject *main_camera() {
  const intptr_t m = g_main_native.load(std::memory_order_relaxed);
  if (m == 0) return nullptr;
  const Cbs c = read_cbs();
  if (c.cam != nullptr && cached_ptr(c.cam) == m) return c.cam;
  return camera_by_native(m, nullptr);
}

void notarget_null(Il2CppObject *cam, const char *why) {
  Il2CppObject *rt = get_obj(api.target_tex, cam);
  if (rt == nullptr) {
    LOGI("xr-a: diag: notarget: %s: main camera '%s' (native %p) targetTexture already null", why,
         get_name(api.obj_name, cam).c_str(), reinterpret_cast<void *>(cached_ptr(cam)));
    nt.applied = true;
    return;
  }
  const std::string before = describe_target(rt);
  void *args[1] = {nullptr};
  const bool ok = il::invoke(api.set_target, cam, args);
  Il2CppObject *after = get_obj(api.target_tex, cam);
  if (ok) nt.applied = true;
  LOGI("xr-a: diag: notarget: %s: main camera '%s' (native %p, via %s): targetTexture %s -> set_targetTexture(null) "
       "%s -> now %s",
       why, get_name(api.obj_name, cam).c_str(), reinterpret_cast<void *>(cached_ptr(cam)), nt.source, before.c_str(),
       ok ? "ok" : "THREW", describe_target(after).c_str());
}

void notarget_give_up(const char *why) {
  g_nt_armed = false;
  g_main_pending = false;
  nt.done = true;
  LOGW("xr-a: diag: notarget: %s; the experiment does nothing more", why);
}

void notarget_restore() {
  g_nt_armed = false;
  g_main_pending = false;
  nt.done = true;
  if (!nt.applied) {
    LOGI("xr-a: diag: notarget: route A stopped; hooks no longer substitute (nothing was nulled)");
    return;
  }
  Il2CppObject *cam = main_camera();
  const Cbs c = read_cbs();
  if (cam == nullptr || c.main_rtt == nullptr || api.set_target == nullptr) {
    LOGW("xr-a: diag: notarget: route A stopped; can't restore the target (camera %p, CBS.mainRTT %p); the flat "
         "view may stay stale until the game assigns it again",
         static_cast<void *>(cam), static_cast<void *>(c.main_rtt));
    return;
  }
  void *args[1] = {c.main_rtt};
  const bool ok = il::invoke(api.set_target, cam, args);
  LOGI("xr-a: diag: notarget: route A stopped; restored main camera targetTexture to CBS.mainRTT %s: %s",
       describe_target(c.main_rtt).c_str(), ok ? "ok" : "THREW");
}

void notarget_tick(int64_t now, bool step3_ok) {
  if (!g_notarget || nt.done) return;
  if (!step3_ok) {
    if (g_nt_armed.load() || g_main_pending.load()) notarget_restore();
    return;  // not running yet (or failed: restored above)
  }
  if (!g_target_hooks_ok) {
    notarget_give_up("the targetTexture hooks are not installed");
    return;
  }
  resolve_api();
  if (!api.cached_ptr || api.set_target == nullptr || api.target_tex == nullptr) {
    notarget_give_up("UnityEngine.Object.m_CachedPtr or Camera.targetTexture accessors unavailable");
    return;
  }
  if (g_main_native.load() == 0 && !g_main_pending.load()) {  // first tick after step 3 OK: arm
    const Cbs c = read_cbs();
    const intptr_t p = cached_ptr(c.cam);
    if (p != 0) {
      g_main_native = p;
      nt.source = "CommonBackgroundScreen._camera";
    } else {
      g_main_pending = true;
      LOGI("xr-a: diag: notarget: CommonBackgroundScreen._camera unavailable (instance %p, _camera %p); picking the "
           "main camera from URP's XRLayout.AddCamera calls over the next 5 s",
           static_cast<void *>(c.inst), static_cast<void *>(c.cam));
      nt.next_ns = now + kRecheckEveryNs;
      return;
    }
  }
  if (g_main_pending.load()) {
    if (now < nt.next_ns) return;
    nt.next_ns = now + kRecheckEveryNs;
    if (g_n_cand == 1 && !g_cand_overflow) {
      g_main_native = g_cand[0];
      g_main_pending = false;
      nt.source = "the only Game camera in XRLayout.AddCamera";
    } else if (g_n_cand > 1) {
      notarget_give_up("more than one Game camera reached XRLayout.AddCamera; not guessing which is the main one");
      return;
    } else if (++nt.pending_ticks >= 3) {
      notarget_give_up("no Game camera reached XRLayout.AddCamera in 15 s (are the XRLayout hooks installed?)");
      return;
    } else {
      return;
    }
  }
  if (!g_nt_armed.load()) {
    g_nt_armed = true;
    Il2CppObject *cam = main_camera();
    LOGI("xr-a: diag: notarget: armed: main camera native %p (%s); hooks now substitute null for its RT only",
         reinterpret_cast<void *>(g_main_native.load()), nt.source);
    if (cam == nullptr) {
      LOGW("xr-a: diag: notarget: main camera object not found right now; the re-check retries every 5 s");
    } else {
      notarget_null(cam, "one-shot");
    }
    nt.next_ns = now + kRecheckEveryNs;
    return;
  }
  if (now < nt.next_ns) return;
  nt.next_ns = now + kRecheckEveryNs;
  // Follow a recreated CBS camera (only CBS._camera: a different camera is never touched).
  const Cbs c = read_cbs();
  const intptr_t cbs_native = cached_ptr(c.cam);
  if (cbs_native != 0 && cbs_native != g_main_native.load() && std::strcmp(nt.source, "CommonBackgroundScreen._camera") == 0) {
    LOGI("xr-a: diag: notarget: CommonBackgroundScreen._camera changed (native %p -> %p); following it",
         reinterpret_cast<void *>(g_main_native.load()), reinterpret_cast<void *>(cbs_native));
    g_main_native = cbs_native;
  }
  Il2CppObject *cam = main_camera();
  if (cam == nullptr) {
    if (nt.checks_logged++ < 12) LOGW("xr-a: diag: notarget: re-check: main camera object not found");
    return;
  }
  Il2CppObject *rt = get_obj(api.target_tex, cam);
  if (rt == nullptr) {
    if (!nt.applied) nt.applied = true;
    if (nt.checks_logged++ < 12) {
      LOGI("xr-a: diag: notarget: re-check: main camera '%s' targetTexture still null (substitutions so far %" PRIu64
           "; setter calls managed=%" PRIu64 " direct=%" PRIu64 ")",
           get_name(api.obj_name, cam).c_str(), g_n_subst.load(), g_n_set_managed.load(), g_n_set_direct.load());
    }
    return;
  }
  if (nt.renulls >= kMaxRenull) {
    notarget_give_up("the main camera's targetTexture keeps coming back by a path the hooks don't see");
    return;
  }
  nt.renulls++;
  char why[64];
  snprintf(why, sizeof why, "re-check: target came back (re-null %d/%d)", nt.renulls, kMaxRenull);
  notarget_null(cam, why);
}

}  // namespace

void route_a_diag_early_init() {
  g_diag_on = prop("debug.zomg.xr.a.diag") != "0";
  g_notarget = prop("debug.zomg.xr.a.notarget") == "1";
  LOGI("xr-a: diag: %s (debug.zomg.xr.a.diag); notarget experiment %s (debug.zomg.xr.a.notarget)",
       g_diag_on ? "on: targetTexture probe from start-up; camera/scene probe and XRLayout hooks, 30 s after step 3 OK"
                 : "off",
       g_notarget ? "ON: from step 3 OK the main camera renders with no targetTexture" : "off");
}

void route_a_diag_install_hooks() {
  if (!g_diag_on && !g_notarget) return;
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
  // Either one is enough: whichever IL2CPP kept as a real call sees every managed assignment.
  bool s = hk::install<DiagCamSetTarget>(hk::Target{kUE, "Camera", "set_targetTexture", 1}.types({"UnityEngine.RenderTexture"}));
  bool j = hk::install<DiagCamSetTargetInjected>(
      hk::Target{kUE, "Camera", "set_targetTexture_Injected", 2}.types({"System.IntPtr", "System.IntPtr"}));
  g_target_hooks_ok = s || j;
  LOGI("xr-a: diag: targetTexture hooks: set_targetTexture=%d set_targetTexture_Injected=%d%s", s ? 1 : 0, j ? 1 : 0,
       g_target_hooks_ok ? "" : " (no targetTexture probe; notarget does nothing)");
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

namespace {
void diag_tick(int64_t now, bool step3_ok) {
  if (!g_diag_on || pr.closed || !step3_ok) return;
  if (pr.start_ns == 0) {
    pr.start_ns = now;
    pr.next_ns = now;
    resolve_api();
    g_window = true;
    LOGI("xr-a: diag: step 3 OK: camera probe every 5 s for 30 s; XRLayout capture window open");
    log_scene("step 3 OK");  // before notarget's one-shot (route_a_diag_tick runs diag first)
    log_canvases("step 3 OK");
  }
  if (now < pr.next_ns) return;
  if (pr.count >= kProbes) {
    g_window = false;
    pr.closed = true;
    log_scene("window end");
    log_canvases("window end");
    LOGI("xr-a: diag: window closed after %d probes; final counts: AddCamera=%" PRIu64 " (enableXR=%" PRIu64
         ", XR-supported=%" PRIu64 ") AddPass=%" PRIu64 " (emptyPass=%" PRIu64 ", enabled=%" PRIu64
         ") | targetTexture setter calls managed=%" PRIu64 " direct=%" PRIu64 ", notarget substitutions=%" PRIu64,
         pr.count, g_n_cam.load(), g_n_cam_xr.load(), g_n_cam_supported.load(), g_n_pass.load(), g_n_pass_empty.load(),
         g_n_pass_enabled.load(), g_n_set_managed.load(), g_n_set_direct.load(), g_n_subst.load());
    return;
  }
  pr.next_ns += kProbeEveryNs;
  log_xr_state(pr.count);
  log_cameras(pr.count);
  pr.count++;
  g_cap_cam = kCapCam;  // the hooks log URP's next calls
  g_cap_pass = kCapPass;
}
}  // namespace

bool route_a_frame_settings(int32_t *target_fps, int32_t *vsync_count) {
  static const MethodInfo *tfr = getter(kUE, "Application", "get_targetFrameRate", 0, "System.Int32");
  static const MethodInfo *vsc = getter(kUE, "QualitySettings", "get_vSyncCount", 0, "System.Int32");
  *target_fps = *vsync_count = -999;
  bool any = false;
  if (static_owner_inited(tfr)) any = get_val(tfr, nullptr, target_fps) || any;
  if (static_owner_inited(vsc)) any = get_val(vsc, nullptr, vsync_count) || any;
  return any;
}

bool route_a_main_camera_lens(MainCameraLens *out) {
  *out = MainCameraLens{};
  resolve_api();
  Il2CppObject *cam = nullptr;
  const Cbs c = read_cbs();
  if (c.cam != nullptr) {
    cam = c.cam;
    out->source = "CommonBackgroundScreen._camera";
  } else if (g_main_native.load() != 0 && static_owner_inited(api.all_cameras)) {
    cam = camera_by_native(g_main_native.load(), nullptr);
    out->source = "notarget's main camera";
  } else if (static_owner_inited(api.all_cameras)) {
    // The only enabled Game camera (type 1) in Camera.allCameras; none or several: no answer.
    Il2CppObject *arr = get_obj(api.all_cameras, nullptr);
    const uint64_t n = arr ? il::read_field<uint64_t>(arr, kArrayMaxLength) : 0;
    int games = 0;
    for (uint64_t i = 0; i < n && i < 64; i++) {
      auto *k = il::read_field<Il2CppObject *>(arr, kArrayData + 8 * i);
      int32_t type = -1;
      if (k != nullptr && get_val(api.cam_type, k, &type) && type == 1) {
        games++;
        cam = k;
      }
    }
    if (games != 1) cam = nullptr;
    out->source = "the only Game camera in Camera.allCameras";
  }
  if (cam == nullptr) return false;
  Il2CppObject *tr = get_obj(api.get_transform, cam);
  Vec3 p{NAN, NAN, NAN}, f{NAN, NAN, NAN};
  if (tr == nullptr || !get_val(api.tr_pos, tr, &p)) return false;
  out->pos[0] = p.x;
  out->pos[1] = p.y;
  out->pos[2] = p.z;
  out->have_fwd = get_val(api.tr_fwd, tr, &f) && std::isfinite(f.x) && std::isfinite(f.y) && std::isfinite(f.z);
  if (out->have_fwd) {
    out->fwd[0] = f.x;
    out->fwd[1] = f.y;
    out->fwd[2] = f.z;
  }
  out->have_planes = get_val(api.cam_near, cam, &out->near_plane) && get_val(api.cam_far, cam, &out->far_plane);
  return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
}

void route_a_diag_tick(int64_t now, bool step3_ok) {
  diag_tick(now, step3_ok);
  notarget_tick(now, step3_ok);  // debug.zomg.xr.a.notarget; independent of the diag gate
}

}  // namespace zomg::xr
