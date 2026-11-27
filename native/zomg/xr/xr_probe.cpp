// Read-only probes that de-risk route A (Unity's own XR display subsystem). Run once, on the game thread,
// from the MainMenu::Update hook. Nothing is written and no static constructor is run. The graphics API
// comes from Unity's native icall; the only managed calls are getters (get_id, and
// SystemInfo.get_graphicsDeviceType only as a fallback on an already-initialised class) on the game thread.
// Every line starts with "xr-probe:".
#include <dlfcn.h>

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>

#include "../il2cpp_helpers.h"
#include "../log.h"
#include "xr_internal.h"

namespace zomg::xr {

namespace {

namespace il = zomg::il2cpp;

// Il2CppArray on 64-bit: object header (16), bounds pointer (8), max_length (8), then the elements.
constexpr size_t kArrayMaxLength = 0x18;
constexpr size_t kArrayData = 0x20;

std::string where(const void *p) {
  Dl_info info{};
  if (p == nullptr || dladdr(p, &info) == 0 || info.dli_fname == nullptr) return "?";
  const char *base = strrchr(info.dli_fname, '/');
  char b[160];
  snprintf(b, sizeof b, "%s+0x%zx", base ? base + 1 : info.dli_fname,
           static_cast<size_t>(static_cast<const char *>(p) - static_cast<const char *>(info.dli_fbase)));
  return b;
}

using ResolveIcall = void *(*)(const char *);

ResolveIcall icall_resolver() {
  void *h = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD);
  auto resolve = h ? reinterpret_cast<ResolveIcall>(dlsym(h, "il2cpp_resolve_icall")) : nullptr;
  if (h) dlclose(h);  // NOLOAD: only drops the reference we just took
  return resolve;
}

void probe_icalls() {
  ResolveIcall resolve = icall_resolver();
  if (resolve == nullptr) {
    LOGW("xr-probe: il2cpp_resolve_icall not exported");
    return;
  }
  // Names checked against libunity.so's strings (v57.4, Unity 6000.3.23f1).
  const char *names[] = {
      "UnityEngine.SubsystemDescriptorBindings::Create",
      "UnityEngine.IntegratedSubsystem::Start_Injected",
      "UnityEngine.GL::GLIssuePluginEvent",
      "UnityEngine.IntegratedSubsystem::SetHandle_Injected",
      "UnityEngine.XR.XRDisplaySubsystem::GetRenderPassCount_Injected",
  };
  int found = 0;
  for (const char *n : names) {
    void *p = resolve(n);
    if (p) found++;
    LOGI("xr-probe: icall %s = %p (%s)", n, p, where(p).c_str());
  }
  LOGI("xr-probe: icalls resolved %d/%zu", found, sizeof names / sizeof names[0]);
}

// Reads a static reference field without running any static constructor. nullopt = not readable.
std::optional<Il2CppObject *> static_ref(const char *ns, const char *klass, const char *field) {
  Il2CppClass *k = il::find_class(ns, klass);
  if (k == nullptr) {
    LOGW("xr-probe: class %s.%s not found", ns, klass);
    return std::nullopt;
  }
  FieldInfo *f = il::find_field(k, field);
  if (f == nullptr) {
    LOGW("xr-probe: field %s.%s not found", klass, field);
    return std::nullopt;
  }
  auto v = il::static_get<Il2CppObject *>(f, il::ClassInit::IfInited);
  if (!v) LOGW("xr-probe: %s.%s not readable (class not initialised?)", klass, field);
  return v;
}

// System.Collections.Generic.List<T>: _size, and _items (T[]). -1 if the layout is not as expected.
int32_t list_size(Il2CppObject *list, Il2CppObject **items_out = nullptr) {
  if (list == nullptr || il::api::il2cpp_object_get_class == nullptr) return -1;
  Il2CppClass *k = il::api::il2cpp_object_get_class(list);
  auto size_off = il::field_offset(k, "_size");
  auto items_off = il::field_offset(k, "_items");
  if (!size_off) return -1;
  if (items_out && items_off) *items_out = il::read_field<Il2CppObject *>(list, *items_off);
  return il::read_field<int32_t>(list, *size_off);
}

void probe_descriptors() {
  auto list = static_ref("UnityEngine.SubsystemsImplementation", "SubsystemDescriptorStore", "s_IntegratedDescriptors");
  if (!list) return;
  Il2CppObject *items = nullptr;
  int32_t n = list_size(*list, &items);
  LOGI("xr-probe: SubsystemDescriptorStore.s_IntegratedDescriptors = %p count=%d", static_cast<void *>(*list), n);
  if (n <= 0 || items == nullptr) return;
  auto cap = il::read_field<uint64_t>(items, kArrayMaxLength);
  for (int32_t i = 0; i < n && static_cast<uint64_t>(i) < cap && i < 16; i++) {
    auto d = il::read_field<Il2CppObject *>(items, kArrayData + 8 * static_cast<size_t>(i));
    if (d == nullptr) continue;
    Il2CppClass *dk = il::api::il2cpp_object_get_class ? il::api::il2cpp_object_get_class(d) : nullptr;
    const MethodInfo *get_id = dk ? il::find_method(dk, "get_id", 0) : nullptr;
    Il2CppObject *ret = nullptr;
    std::string id = get_id && il::invoke(get_id, d, nullptr, &ret) ? il::to_utf8(reinterpret_cast<Il2CppString *>(ret))
                                                                    : "?";
    const char *kn = dk && il::api::il2cpp_class_get_name ? il::api::il2cpp_class_get_name(dk) : "?";
    LOGI("xr-probe:   descriptor[%d] %s id='%s'", i, kn, id.c_str());
  }
}

void probe_xrsystem() {
  constexpr const char *kNs = "UnityEngine.Experimental.Rendering";
  auto alloc = static_ref(kNs, "XRSystem", "s_PassAllocator");
  if (alloc) LOGI("xr-probe: XRSystem.s_PassAllocator = %p (%s)", static_cast<void *>(*alloc), *alloc ? "set" : "NULL");
  auto display = static_ref(kNs, "XRSystem", "s_Display");
  if (display) LOGI("xr-probe: XRSystem.s_Display = %p", static_cast<void *>(*display));
  auto dlist = static_ref(kNs, "XRSystem", "s_DisplayList");
  if (dlist) LOGI("xr-probe: XRSystem.s_DisplayList = %p count=%d", static_cast<void *>(*dlist), list_size(*dlist));
}

// SystemInfo.graphicsDeviceType. First choice: the native icall behind it (name from libunity.so's strings,
// v57.4), a static no-argument function returning the GraphicsDeviceType enum, so no managed code runs at
// all. Fallback: the managed getter, but only if SystemInfo is already initialised, because invoking a static
// method of an uninitialised class would run its static constructor.
std::optional<int32_t> graphics_device_type(const char **via) {
  if (ResolveIcall resolve = icall_resolver()) {
    using GetType = int32_t (*)();
    if (auto f = reinterpret_cast<GetType>(resolve("UnityEngine.SystemInfo::GetGraphicsDeviceType"))) {
      *via = "icall";
      return f();
    }
  }
  Il2CppClass *k = il::find_class("UnityEngine", "SystemInfo");
  if (k == nullptr) return std::nullopt;
  if (il::api::il2cpp_class_is_inited == nullptr || !il::api::il2cpp_class_is_inited(k)) {
    LOGW("xr-probe: SystemInfo is not initialised (or il2cpp_class_is_inited is missing); not invoking its getter");
    return std::nullopt;
  }
  const MethodInfo *m = il::find_method(k, "get_graphicsDeviceType", 0);
  Il2CppObject *ret = nullptr;
  if (m == nullptr || !il::invoke(m, nullptr, nullptr, &ret) || ret == nullptr || !il::api::il2cpp_object_unbox) {
    return std::nullopt;
  }
  *via = "managed getter";
  return *static_cast<int32_t *>(il::api::il2cpp_object_unbox(ret));
}

void probe_graphics_api() {
  const char *via = "?";
  std::optional<int32_t> gt = graphics_device_type(&via);
  if (!gt) {
    LOGW("xr-probe: SystemInfo.graphicsDeviceType unavailable");
    return;
  }
  int32_t t = *gt;
  const char *name = t == 11 ? "OpenGLES3" : t == 21 ? "Vulkan" : t == 8 ? "OpenGLES2" : "other";
  LOGI("xr-probe: SystemInfo.graphicsDeviceType = %d (%s, via %s)%s", t, name, via,
       t == 21 ? ": prototype B's GLES path cannot run; relaunch with -e unity -force-gles to compare" : "");
}

}  // namespace

std::optional<int32_t> unity_graphics_device_type(const char **via) { return graphics_device_type(via); }

void run_probes_once() {
  static bool done = false;  // game thread only
  if (done) return;
  done = true;
  LOGI("xr-probe: start (main thread, read-only)");
  probe_graphics_api();
  probe_icalls();
  probe_descriptors();
  probe_xrsystem();
  LOGI("xr-probe: done; eglSwapBuffers so far: unity=%llu other=%llu",
       static_cast<unsigned long long>(g_unity_swaps.load()), static_cast<unsigned long long>(g_other_swaps.load()));
}

}  // namespace zomg::xr
