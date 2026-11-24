#include "selftest.h"

#if ZOMG_SELFTEST

#include <pthread.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <thread>

#include "il2cpp_helpers.h"
#include "log.h"

namespace zomg {

namespace {

namespace il = zomg::il2cpp;

int g_pass = 0, g_fail = 0;

void report(bool ok, const char *name, const char *detail = "") { selftest_report(ok, name, detail); }

void check_find_string() {
  Il2CppClass *k = il::find_class("mscorlib", "System", "String");
  report(k != nullptr, "find_class System.String (mscorlib)");
}

Il2CppClass *check_find_simulation() {
  Il2CppClass *k = il::find_class("Assets.Scripts.Simulation", "Simulation");
  report(k != nullptr, "find_class Assets.Scripts.Simulation.Simulation");
  return k;
}

void check_find_method(Il2CppClass *sim) {
  const MethodInfo *m = sim ? il::find_method(sim, "StartRound", -1) : nullptr;
  char d[96];
  snprintf(d, sizeof d, "StartRound ptr=%p", m ? il::method_ptr(m) : nullptr);
  report(m != nullptr && il::method_ptr(m) != nullptr, "find_method Simulation::StartRound", d);
}

void check_string_field() {
  Il2CppClass *k = il::find_class("mscorlib", "System", "String");
  std::optional<size_t> off;
  const char *used = "";
  if (k != nullptr) {
    // Field name differs between Unity/corlib versions; try both.
    for (const char *n : {"_stringLength", "m_stringLength"}) {
      off = il::field_offset(k, n);
      if (off) {
        used = n;
        break;
      }
    }
  }
  char d[96];
  snprintf(d, sizeof d, "%s offset=0x%zx (expect 0x10)", used, off.value_or(0));
  report(off.has_value(), "field_offset System.String length", d);
}

void check_string_roundtrip() {
  // ASCII plus a BMP char and an astral char to exercise UTF-8 encoding paths.
  const char *cases[] = {"zomg", "z\xC3\xB6mg \xE2\x82\xAC \xF0\x9F\x8E\x88"};
  for (const char *c : cases) {
    Il2CppString *s = il::new_string(c);
    std::string back = il::to_utf8(s);
    report(s != nullptr && back == c, "new_string/to_utf8 round-trip", back.c_str());
  }
  report(il::to_utf8(nullptr).empty(), "to_utf8(null) is empty");
}

void check_rw_field() {
  // read_field on a managed string: length via the discovered offset must match to_utf8 size.
  Il2CppClass *k = il::find_class("mscorlib", "System", "String");
  std::optional<size_t> off;
  if (k != nullptr) {
    off = il::field_offset(k, "_stringLength");
    if (!off) off = il::field_offset(k, "m_stringLength");
  }
  Il2CppString *s = il::new_string("zomg");
  bool ok = off && s != nullptr && il::read_field<int32_t>(s, *off) == 4;
  report(ok, "read_field<int32_t> String length == 4");
}

// Invokes a static, 0-parameter, string-returning method of UnityEngine.Application.
// NOTE: this runs on our own attached thread. Some Application getters are main-thread-only
// in Unity and may fail for threading reasons; that is not a helper bug.
void check_invoke_app_string(const char *method, const char *expect) {
  Il2CppClass *k = il::find_class("UnityEngine", "Application");
  const MethodInfo *m = k ? il::find_method(k, method, 0) : nullptr;
  Il2CppObject *ret = nullptr;
  bool ok = m != nullptr && il::invoke(m, nullptr, nullptr, &ret) && ret != nullptr;
  std::string v = ok ? il::to_utf8(reinterpret_cast<Il2CppString *>(ret)) : std::string();
  LOGD("selftest: Application.%s = \"%s\" (expect %s)", method, v.c_str(), expect);
  std::string name = std::string("invoke Application::") + method;
  report(ok && v == expect, name.c_str(), v.c_str());
}

// PASS if the instance field resolves, is non-static and sits past the object header.
void check_offset(const char *ns, const char *klass, const char *field) {
  Il2CppClass *k = il::find_class(ns, klass);
  std::optional<size_t> off = k ? il::field_offset(k, field) : std::nullopt;
  if (off) {
    LOGD("selftest: offset %s.%s = 0x%zx", klass, field, *off);
  } else {
    LOGE("selftest: offset %s.%s = (unresolved)", klass, field);
  }
  char name[128];
  snprintf(name, sizeof name, "field_offset %s.%s", klass, field);
  report(off.has_value() && *off >= 0x10, name);
}

// InGame.instance is static: field_offset must refuse it.
void check_offset_rejects_static(Il2CppClass *ingame) {
  FieldInfo *f = ingame ? il::find_field(ingame, "instance") : nullptr;
  bool is_static = f != nullptr && il::is_static(f);
  bool rejected = is_static && !il::field_offset(ingame, "instance").has_value();
  LOGD("selftest: offset InGame.instance rejected as static = %d", rejected ? 1 : 0);
  report(rejected, "field_offset rejects static InGame.instance");
}

void game_specific_checks() {
  constexpr const char *kSimNs = "Assets.Scripts.Simulation";
  constexpr const char *kInGameNs = "Assets.Scripts.Unity.UI_New.InGame";
  constexpr const char *kBridgeNs = "Assets.Scripts.Unity.Bridge";
  // Simulation's health/shield/revives/cash-spent are a KonFuze wrapper struct: do not read raw.
  for (const char *f : {"gameStarted", "gameLost", "sandbox", "lastSetHealth", "cachedTierCount"})
    check_offset(kSimNs, "Simulation", f);
  for (const char *f : {"bridge", "lastSetCash", "currentRoundId", "matchStarted"})
    check_offset(kInGameNs, "InGame", f);
  check_offset(kBridgeNs, "UnityToSimulation", "simulation");
  check_offset_rejects_static(il::find_class(kInGameNs, "InGame"));
  // TODO(1.5 auto-started round): get_Health/GetCash/GetCurrentRound are typed hooks in zomg.cpp
  // since 1.2; check their logged values against the HUD once a round can start unattended.
}

// Runs on our own thread, so it must never force class init (ClassInit::IfInited). Either a
// successful read or a clean "not initialised" refusal is a PASS.
void check_static_instance() {
  Il2CppClass *k = il::find_class("Assets.Scripts.Unity.UI_New.InGame", "InGame");
  FieldInfo *f = k ? il::find_field(k, "instance") : nullptr;
  bool inited = k != nullptr && il::api::il2cpp_class_is_inited != nullptr && il::api::il2cpp_class_is_inited(k);
  std::optional<void *> p = f ? il::static_get<void *>(f, il::ClassInit::IfInited) : std::nullopt;
  if (p) {
    LOGD("selftest: InGame.instance read ok = %p (null expected at the menu)", *p);
    report(true, "static_get<void*> InGame.instance (IfInited)", "read");
  } else if (f != nullptr && !inited) {
    LOGD("selftest: InGame.instance skipped: InGame not initialised");
    report(true, "static_get<void*> InGame.instance (IfInited)", "skipped, not initialised");
  } else {
    report(false, "static_get<void*> InGame.instance (IfInited)", "failed unexpectedly");
  }
}

// Counts since the previous summary, so each phase reports only its own results.
void summary(const char *phase) {
  static int last_pass = 0, last_fail = 0;
  LOGI("selftest: %s done, %d passed, %d failed", phase, g_pass - last_pass, g_fail - last_fail);
  last_pass = g_pass;
  last_fail = g_fail;
}

}  // namespace

void selftest_report(bool ok, const char *name, const char *detail) {
  (ok ? g_pass : g_fail)++;
  if (ok) {
    LOGD("selftest: PASS %s %s", name, detail);
  } else {
    LOGE("selftest: FAIL %s %s", name, detail);
  }
}

void run_selftest() {
  LOGI("selftest: starting");
  // Each check is independent; none can throw, and each null-checks its inputs.
  check_find_string();
  Il2CppClass *sim = check_find_simulation();
  check_find_method(sim);
  check_string_field();
  check_string_roundtrip();
  check_rw_field();
  game_specific_checks();
  run_hook_selftest();
  summary("init");

  // Managed invoke is deferred: run it on its own attached thread after Unity has had time
  // to start, instead of inside the il2cpp_init hook.
  try {
    std::thread([] {
      pthread_setname_np(pthread_self(), "zomg-selftest");
      std::this_thread::sleep_for(std::chrono::seconds(10));
      LOGD("selftest: deferred invoke check starting");
      {
        il::ScopedAttach attach;  // detaches when this scope ends, before the thread exits
        report(attach.ok(), "attach_current_thread");
        if (!attach.ok()) return;
        check_invoke_app_string("get_unityVersion", "6000.3.23f1");
        check_invoke_app_string("get_version", "57.4");
        check_invoke_app_string("get_identifier", "com.ninjakiwi.bloonstd6");
        check_static_instance();
        summary("deferred");
      }
      LOGD("selftest: deferred thread detached");
    }).detach();
  } catch (...) {
    LOGE("selftest: could not start deferred thread");
  }
}

}  // namespace zomg

#else
namespace zomg {
void run_selftest() {}
}  // namespace zomg
#endif
