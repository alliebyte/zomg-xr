// Menu-time self-test for typed hooks (ZOMG_SELFTEST builds only).
//
// 1. Hook table: one row per hook to try on the device. Each hook logs its first few calls as
//    "selftest: hook <name> fired arg=<value>" so you can see that arguments decoded correctly,
//    then passes through to the original. Each row targets a method expected to run at the main
//    menu. A row that installed (PASS) but never logs "fired" means the method did not run at the
//    menu, OR the compiler inlined it / folded it into identical code so no call reaches the
//    patched entry; it is not evidence that the hook is broken. An install failure is a FAIL.
// 2. Signature-check controls (verify() only, nothing is hooked): declarations the check must
//    accept (Simulation::get_Health) and wrong ones it must refuse: wrong return type, static vs
//    instance, parameter count, struct size, struct identity (name), struct register class (HFA
//    kind/count) and a by-reference parameter declared by value.
// Every PASS/FAIL goes through selftest_report(), so the "init done" summary counts them.
#include "selftest.h"

#if ZOMG_SELFTEST

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "autoround.h"
#include "hook.h"
#include "il2cpp_helpers.h"
#include "log.h"
#include "xr/xr.h"

namespace zomg {
namespace {

namespace hk = zomg::hook;

// Value types, laid out like the UnityEngine structs. install() compares the declared name, size
// and HFA class with the game's value type and refuses on any difference.
struct Vector2 {  // HFA: s0-s1
  static constexpr const char *kIl2cppName = "UnityEngine.Vector2";
  static constexpr hk::Hfa kHfa{hk::Elem::Float, 2};
  float x, y;
};
struct Color {  // HFA: s0-s3 (largest HFA)
  static constexpr const char *kIl2cppName = "UnityEngine.Color";
  static constexpr hk::Hfa kHfa{hk::Elem::Float, 4};
  float r, g, b, a;
};
struct Matrix4x4 {  // 64 bytes, not an HFA: returned through x8
  static constexpr const char *kIl2cppName = "UnityEngine.Matrix4x4";
  static constexpr hk::Hfa kHfa{hk::Elem::None, 0};
  float m[16];
};

// How many calls of each self-test hook get logged.
constexpr uint32_t kLogCalls = 5;

// ---- Hooks (one per argument/return shape). Targets from the M1.2 scout; all should run at
// the main menu. Pass-through only.
// Liveness probe: unlike the other rows it keeps logging (once per 5 s with the running call
// count) while the main menu is live. Off the menu, or before it has loaded, silence is expected.
ZOMG_HOOK(HookMenuUpdate, void, (Il2CppObject * self, const MethodInfo *mi)) {
  if (log_timed(kLogCalls, 5000)) LOGD("selftest: hook %s fired arg=- calls=%u", kName, calls());
  orig(self, mi);
  zomg::autoround::on_menu_update();  // shares this hook (one hook per target); no-op unless the dev gate is on
  zomg::xr::on_menu_update();         // XR route-A probes, once; no-op unless debug.zomg.xr is set
}

ZOMG_HOOK(HookFloatArg, void, (Il2CppObject * self, float delta, const MethodInfo *mi)) {
  if (log_now(kLogCalls, 0)) LOGD("selftest: hook %s fired arg=%f", kName, static_cast<double>(delta));
  orig(self, delta, mi);
}

// Double (d0) returns. Three targets because Time.get_timeAsDouble never ran at the menu; any one
// firing with increasing seconds-since-startup values verifies the path.
ZOMG_HOOK(HookDoubleRet, double, (Il2CppObject * self, const MethodInfo *mi)) {
  double r = orig(self, mi);
  if (log_now(kLogCalls, 0)) LOGD("selftest: hook %s fired arg=- ret=%f", kName, r);
  return r;
}

ZOMG_STATIC_HOOK(HookDoubleRetStatic, double, (const MethodInfo *mi)) {
  double r = orig(mi);
  if (log_now(kLogCalls, 0)) LOGD("selftest: hook %s fired arg=- ret=%f", kName, r);
  return r;
}

ZOMG_STATIC_HOOK(HookDoubleRetTime, double, (const MethodInfo *mi)) {
  double r = orig(mi);
  if (log_now(kLogCalls, 0)) LOGD("selftest: hook %s fired arg=- ret=%f", kName, r);
  return r;
}

ZOMG_HOOK(HookVec2Arg, void, (Il2CppObject * self, Vector2 v, const MethodInfo *mi)) {
  if (log_now(kLogCalls, 0)) {
    LOGD("selftest: hook %s fired arg=(%f, %f)", kName, static_cast<double>(v.x), static_cast<double>(v.y));
  }
  orig(self, v, mi);
}

ZOMG_HOOK(HookColorArg, void, (Il2CppObject * self, Color c, const MethodInfo *mi)) {
  if (log_now(kLogCalls, 0)) {
    LOGD("selftest: hook %s fired arg=(%f, %f, %f, %f)", kName, static_cast<double>(c.r), static_cast<double>(c.g),
         static_cast<double>(c.b), static_cast<double>(c.a));
  }
  orig(self, c, mi);
}

ZOMG_HOOK(HookMatrixRet, Matrix4x4, (Il2CppObject * self, const MethodInfo *mi)) {
  Matrix4x4 r = orig(self, mi);
  if (log_now(kLogCalls, 0)) {
    // Diagonal of a projection matrix: m00, m11, m22, m33 (column-major: 0, 5, 10, 15).
    LOGD("selftest: hook %s fired arg=- ret.diag=(%f, %f, %f, %f) m32=%f", kName, static_cast<double>(r.m[0]),
         static_cast<double>(r.m[5]), static_cast<double>(r.m[10]), static_cast<double>(r.m[15]),
         static_cast<double>(r.m[11]));
  }
  return r;
}

ZOMG_HOOK(HookBoolArg, void, (Il2CppObject * self, bool value, const MethodInfo *mi)) {
  if (log_now(kLogCalls, 0)) LOGD("selftest: hook %s fired arg=%d", kName, value ? 1 : 0);
  orig(self, value, mi);
}

ZOMG_HOOK(HookStringArg, void, (Il2CppObject * self, Il2CppString * s, const MethodInfo *mi)) {
  if (log_now(kLogCalls, 0)) {
    LOGD("selftest: hook %s fired arg=\"%s\"", kName, zomg::il2cpp::to_utf8(s).c_str());
  }
  orig(self, s, mi);
}

// ---- Table -------------------------------------------------------------------
// ROW(Hook, enabled, namespace, class, method, IL2CPP param count)
struct Row {
  const char *name;
  bool enabled;
  bool (*install)();
};
#define ROW(H, enabled, ns_, klass_, method_, nparams_)                                          \
  {#H, enabled, [] { return hk::install<H>({ns_, klass_, method_, nparams_}); }}

const Row kRows[] = {
    // name           on    namespace                           class           method                  #params
    ROW(HookMenuUpdate, true, "Assets.Scripts.Unity.UI_New.Main", "MainMenu",     "Update",               0),
    ROW(HookFloatArg,   true, "Assets.Scripts.Unity.Audio",       "AudioFactory", "UpdateDelayedTasks",   1),
    ROW(HookDoubleRet, true, "UnityEngine.InputSystem.LowLevel", "NativeInputRuntime", "get_currentTime", 0),
    ROW(HookDoubleRetStatic, true, "UnityEngine.InputSystem.LowLevel", "InputState", "get_currentTime",   0),
    ROW(HookDoubleRetTime, true, "UnityEngine",                    "Time",         "get_realtimeSinceStartupAsDouble", 0),
    ROW(HookVec2Arg,    true, "UnityEngine",                      "RectTransform", "set_anchoredPosition", 1),
    ROW(HookColorArg,   true, "UnityEngine.UI",                   "Graphic",      "set_color",            1),
    ROW(HookMatrixRet,  true, "UnityEngine",                      "Camera",       "get_projectionMatrix", 0),
    ROW(HookBoolArg,    true, "UnityEngine",                      "GameObject",   "SetActive",            1),
    ROW(HookStringArg,  true, "UnityEngine",                      "Object",       "set_name",             1),
};
#undef ROW

// ---- Signature-check controls (never hooked) ------------------------------------
// Deliberately wrong mirrors.
struct FakeVec2Int {  // same size as Vector2, but integers (x-register, not s-registers)
  static constexpr const char *kIl2cppName = "UnityEngine.Vector2";
  static constexpr hk::Hfa kHfa{hk::Elem::None, 0};
  int32_t x, y;
};
struct FakeVec2WrongName {  // right layout and HFA, wrong identity
  static constexpr const char *kIl2cppName = "UnityEngine.Vector3";
  static constexpr hk::Hfa kHfa{hk::Elem::Float, 2};
  float x, y;
};
struct FakeColorDouble2 {  // same size as Color (16 B), but doubles: d0-d1 instead of s0-s3
  static constexpr const char *kIl2cppName = "UnityEngine.Color";
  static constexpr hk::Hfa kHfa{hk::Elem::Double, 2};
  double a, b;
};
struct FakeSmallMatrix {  // right name, wrong size (8 vs 64)
  static constexpr const char *kIl2cppName = "UnityEngine.Matrix4x4";
  static constexpr hk::Hfa kHfa{hk::Elem::Float, 2};
  float a, b;
};

ZOMG_HOOK(CtlHealthAsFloat, float, (Il2CppObject * self, const MethodInfo *mi)) { return orig(self, mi); }
ZOMG_HOOK(CtlHealthAsInt, int32_t, (Il2CppObject * self, const MethodInfo *mi)) { return orig(self, mi); }
ZOMG_STATIC_HOOK(CtlHealthAsStatic, float, (Il2CppObject * self, const MethodInfo *mi)) { return orig(self, mi); }
ZOMG_HOOK(CtlHealthWrongCount, float, (Il2CppObject * self, int32_t extra, const MethodInfo *mi)) {
  return orig(self, extra, mi);
}
ZOMG_HOOK(CtlAnchoredIntVec, void, (Il2CppObject * self, FakeVec2Int v, const MethodInfo *mi)) { orig(self, v, mi); }
ZOMG_HOOK(CtlAnchoredWrongName, void, (Il2CppObject * self, FakeVec2WrongName v, const MethodInfo *mi)) {
  orig(self, v, mi);
}
ZOMG_HOOK(CtlColorAsDouble2, void, (Il2CppObject * self, FakeColorDouble2 v, const MethodInfo *mi)) {
  orig(self, v, mi);
}
ZOMG_HOOK(CtlProjectionSmall, FakeSmallMatrix, (Il2CppObject * self, const MethodInfo *mi)) { return orig(self, mi); }
// Int32.TryParse(string, out int): the out parameter is a pointer. Correct and wrong declaration.
ZOMG_STATIC_HOOK(CtlTryParseOk, bool, (Il2CppString * s, int32_t *out, const MethodInfo *mi)) {
  return orig(s, out, mi);
}
ZOMG_STATIC_HOOK(CtlTryParseByValue, bool, (Il2CppString * s, int32_t out, const MethodInfo *mi)) {
  return orig(s, out, mi);
}

template <class H>
void expect_reject(const char *what, const hk::Target &t) {
  hk::Options o;
  o.expect_mismatch = true;
  bool accepted = hk::verify<H>(t, o);
  char name[128];
  snprintf(name, sizeof name, "signature check rejects %s", what);
  selftest_report(!accepted, name, accepted ? "(ACCEPTED, wrong)" : "(expected)");
}

void run_signature_controls() {
  const hk::Target health{"Assets.Scripts.Simulation", "Simulation", "get_Health", 0};
  const hk::Target anchored{"UnityEngine", "RectTransform", "set_anchoredPosition", 1};
  const hk::Target color{"UnityEngine.UI", "Graphic", "set_color", 1};
  const hk::Target projection{"UnityEngine", "Camera", "get_projectionMatrix", 0};

  selftest_report(hk::verify<CtlHealthAsFloat>(health), "signature check accepts get_Health as float");
  expect_reject<CtlHealthAsInt>("get_Health as int32", health);
  expect_reject<CtlHealthAsStatic>("get_Health as static", health);
  expect_reject<CtlHealthWrongCount>("get_Health with an extra parameter", health);
  expect_reject<CtlProjectionSmall>("projectionMatrix as 8-byte struct (size)", projection);
  expect_reject<CtlAnchoredIntVec>("set_anchoredPosition with {int,int} (HFA class)", anchored);
  expect_reject<CtlAnchoredWrongName>("set_anchoredPosition with Vector3-named mirror (identity)", anchored);
  expect_reject<CtlColorAsDouble2>("set_color with {double,double} (HFA elem)", color);

  // By-reference parameter declared by value. Uses mscorlib Int32.TryParse(string, out int); if that
  // overload cannot be found, the control is skipped (not counted) rather than passing vacuously.
  const hk::Target try_parse = hk::Target{"System", "Int32", "TryParse", 2}.types({"System.String", ""});
  hk::Options quiet;
  quiet.expect_mismatch = true;
  if (hk::verify<CtlTryParseOk>(try_parse, quiet)) {
    selftest_report(true, "signature check accepts Int32.TryParse(string, out int) as pointer");
    expect_reject<CtlTryParseByValue>("Int32.TryParse out parameter declared by value", try_parse);
  } else {
    LOGW("selftest: SKIP by-reference controls: Int32.TryParse(string, out int) did not verify");
  }
}

}  // namespace

void run_hook_selftest() {
  run_signature_controls();
  int on = 0, off = 0;
  for (const Row &r : kRows) {
    if (!r.enabled) {
      off++;
      continue;
    }
    on++;
    LOGD("selftest: hook table: installing %s", r.name);
    char name[96];
    snprintf(name, sizeof name, "hook table install %s", r.name);
    bool installed = r.install();
    selftest_report(installed, name);
    if (strcmp(r.name, "HookMenuUpdate") == 0) {
      zomg::autoround::note_menu_hook(installed);
      zomg::xr::note_menu_hook(installed);
    }
  }
  LOGI("selftest: hook table: %d enabled, %d disabled", on, off);
  hk::log_summary();
}

}  // namespace zomg

#else
namespace zomg {
void run_hook_selftest() {}
}  // namespace zomg
#endif
