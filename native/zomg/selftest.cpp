#include "selftest.h"

#if ZOMG_SELFTEST

#include <chrono>
#include <string>
#include <thread>

#include "il2cpp_helpers.h"
#include "log.h"

namespace zomg {
namespace {

namespace il = zomg::il2cpp;

int g_pass = 0, g_fail = 0;

void report(bool ok, const char *name, const char *detail = "") {
  (ok ? g_pass : g_fail)++;
  if (ok) {
    LOGI("selftest: PASS %s %s", name, detail);
  } else {
    LOGE("selftest: FAIL %s %s", name, detail);
  }
}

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

void check_invoke_unity_version() {
  Il2CppClass *k = il::find_class("UnityEngine", "Application");
  const MethodInfo *m = k ? il::find_method(k, "get_unityVersion", 0) : nullptr;
  Il2CppObject *ret = nullptr;
  bool ok = m != nullptr && il::invoke(m, nullptr, nullptr, &ret) && ret != nullptr;
  std::string v = ok ? il::to_utf8(reinterpret_cast<Il2CppString *>(ret)) : std::string();
  LOGI("selftest: Application.unityVersion = \"%s\" (expect 6000.3.23f1)", v.c_str());
  report(ok && v == "6000.3.23f1", "invoke Application::get_unityVersion", v.c_str());
}

void game_specific_checks(Il2CppClass * /*simulation*/) {
  // ---- GAME-SPECIFIC CHECKS GO HERE (pending scout report) ----
  // e.g. field_offset(Simulation, cash/lives), read via read_field<double>,
  //      a singleton's static field via find_field + static_get<void *>.
}

void summary() { LOGI("selftest: done, %d passed, %d failed", g_pass, g_fail); }

}  // namespace

void run_selftest() {
  LOGI("selftest: starting");
  // Each check is independent; none can throw, and each null-checks its inputs.
  check_find_string();
  Il2CppClass *sim = check_find_simulation();
  check_find_method(sim);
  check_string_field();
  check_string_roundtrip();
  check_rw_field();
  game_specific_checks(sim);
  summary();

  // Managed invoke is deferred: run it on its own attached thread after Unity has had time
  // to start, instead of inside the il2cpp_init hook.
  try {
    std::thread([] {
      std::this_thread::sleep_for(std::chrono::seconds(10));
      LOGI("selftest: deferred invoke check starting");
      if (!il::attach_current_thread()) {
        report(false, "attach_current_thread");
        return;
      }
      report(true, "attach_current_thread");
      check_invoke_unity_version();
      summary();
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
