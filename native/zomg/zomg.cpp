// zomg-xr mod entry point.
//
// 1. On load, hook il2cpp_init in libil2cpp.so (ShadowHook queues the hook until the library
//    is loaded).
// 2. Once IL2CPP is up (see il2cpp_api/il2cpp_helpers), install the typed game hooks
//    (hook.h). Each is checked against the live method signature before it is patched.
// 3. Each hook logs (throttled where it runs per frame), then passes the original result
//    through unchanged.
// 4. Dev XR spike (xr/xr.h), gated by debug.zomg.xr: an eglSwapBuffers hook, our own OpenXR session
//    and read-only route-A probes.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "autoround.h"
#include "hook.h"
#include "il2cpp_api.h"
#include "il2cpp_helpers.h"
#include "log.h"
#include "selftest.h"
#include "self_copy.h"
#include "shadowhook.h"
#include "xr/xr.h"

namespace {

namespace hk = zomg::hook;

struct Simulation;  // opaque: only ever handled by pointer

// ---- Hooks on Assets.Scripts.Simulation.Simulation (read-only: log and pass through).
// Signatures mirror what IL2CPP compiled: this, the managed parameters, hidden MethodInfo*.
ZOMG_HOOK(SimRoundStart, void, (Simulation * self, int32_t round, const MethodInfo *mi)) {
  LOGD("Simulation::RoundStart(%d)", round);
  orig(self, round, mi);
}

ZOMG_HOOK(SimRoundEnd, void, (Simulation * self, int32_t round, int32_t highest, const MethodInfo *mi)) {
  LOGD("Simulation::RoundEnd(round=%d, highestCompletedRound=%d)", round, highest);
  zomg::autoround::on_round_end(reinterpret_cast<Il2CppObject *>(self), round, highest);  // dev-only, no-op by default
  orig(self, round, highest, mi);
}

ZOMG_HOOK(SimStartRound, void, (Simulation * self, const MethodInfo *mi)) {
  LOGD("Simulation::StartRound()");
  orig(self, mi);
}

// Getters that can run several times per frame: log the first calls, then at most one line per 2 s.
ZOMG_HOOK(SimGetCurrentRound, int32_t, (Simulation * self, const MethodInfo *mi)) {
  int32_t r = orig(self, mi);
  if (log_timed()) LOGD("Simulation::GetCurrentRound() = %d (call #%u)", r, calls());
  return r;
}

ZOMG_HOOK(SimGetHealth, float, (Simulation * self, const MethodInfo *mi)) {
  float h = orig(self, mi);
  if (log_timed()) LOGD("Simulation::get_Health() = %.2f (call #%u)", static_cast<double>(h), calls());
  return h;
}

ZOMG_HOOK(SimGetCash, double, (Simulation * self, int32_t cashIndex, const MethodInfo *mi)) {
  double c = orig(self, cashIndex, mi);
  zomg::autoround::note_cash(self, cashIndex, c);  // dev-only, no-op by default
  if (log_timed()) LOGD("Simulation::GetCash(%d) = %.2f (call #%u)", cashIndex, c, calls());
  return c;
}

void install_game_hooks() {
  constexpr const char *kNs = "Assets.Scripts.Simulation";
  constexpr const char *kClass = "Simulation";
  hk::install<SimRoundStart>({kNs, kClass, "RoundStart", 1});
  hk::install<SimRoundEnd>({kNs, kClass, "RoundEnd", 2});
  hk::install<SimStartRound>({kNs, kClass, "StartRound", 0});
  hk::install<SimGetCurrentRound>({kNs, kClass, "GetCurrentRound", 0});
  hk::install<SimGetHealth>({kNs, kClass, "get_Health", 0});
  hk::install<SimGetCash>({kNs, kClass, "GetCash", 1});
  hk::log_summary();
}

// ---- il2cpp_init hook.
using il2cpp_init_t = int (*)(const char *);
void *g_orig_il2cpp_init = nullptr;

int hooked_il2cpp_init(const char *domain_name) {
  LOGI("il2cpp_init(%s) entering", domain_name ? domain_name : "(null)");
  int r = reinterpret_cast<il2cpp_init_t>(g_orig_il2cpp_init)(domain_name);
  LOGI("il2cpp_init returned %d", r);
  if (zomg::il2cpp::api::resolve()) {
    install_game_hooks();
    zomg::autoround::install_hooks();  // dev-only; before the self-test so it knows who hooks MainMenu::Update
    zomg::run_selftest();
  } else {
    LOGE("IL2CPP API incomplete: game hooks disabled, game continues unmodded");
  }
  // Dev XR spike; no-op unless debug.zomg.xr is set. The OpenXR session doesn't need the IL2CPP API.
  zomg::xr::on_il2cpp_ready();
  return r;
}

__attribute__((constructor)) void zomg_init() {
  zomg::LogConfig cfg = zomg::log_init();
  // A second copy of libzomg in the process must stay inert: no second set of hooks. Route A (debug.zomg.xr=a)
  // makes Unity dlopen libzomg as its XR plugin; normally that returns the copy the proxy loaded, but if Unity
  // ever opens a different file (e.g. the APK's copy while a hot-loaded one runs) that is a second copy, whose
  // UnityPluginLoad forwards to this one. Checked in every build, not only with ZOMG_XR: any second load (a
  // stale manifest, a future loader) must not hook twice. The first libzomg.so in the linker's load order is the
  // primary (self_copy.h). zomg_init has internal linkage, so its address is this copy's.
  if (auto p = zomg::self_copy::find_primary(reinterpret_cast<const void *>(&zomg_init)); p.found && !p.is_self) {
    LOGE("libzomg: a second copy was loaded into the process (the first is %s); this copy stays inert", p.path);
    return;
  }
  LOGI("libzomg loaded");
  int err = shadowhook_init(SHADOWHOOK_MODE_UNIQUE, cfg.shadowhook_debug);
  if (err != 0) {
    LOGE("shadowhook_init failed: %s", shadowhook_to_errmsg(err));
    return;
  }
  void *stub = shadowhook_hook_sym_name("libil2cpp.so", "il2cpp_init", reinterpret_cast<void *>(&hooked_il2cpp_init),
                                        &g_orig_il2cpp_init);
  int e = shadowhook_get_errno();
  if (stub == nullptr && e != SHADOWHOOK_ERRNO_PENDING) {
    LOGE("hooking il2cpp_init failed: %s", shadowhook_to_errmsg(e));
  } else {
    LOGI("il2cpp_init hook %s", e == SHADOWHOOK_ERRNO_PENDING ? "pending (libil2cpp not loaded yet)" : "installed");
  }
  // Dev XR spike (M2.2): reads debug.zomg.xr; off by default. Unity's render thread doesn't exist yet, but
  // HWUI's RenderThread may already be inside eglSwapBuffers while we patch it. ShadowHook handles that:
  // its manual (third_party/shadowhook/doc/manual.md, known issues) says the patch write is atomic and that
  // the concurrent-caller crash risk applies to 32-bit Thumb code only, not to arm64.
  zomg::xr::early_init();
}

}  // namespace
