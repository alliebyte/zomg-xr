// zomg-xr spike mod: prove we can run code inside BTD6 on the Quest.
//
// 1. On load, hook il2cpp_init in libil2cpp.so (ShadowHook queues the hook until
//    the library is loaded).
// 2. Once IL2CPP is up (see il2cpp_api/il2cpp_helpers), find a few game classes by name through IL2CPP's exported
//    runtime API, log every method with "Round" in its name, and hook the ones whose
//    signature our generic forwarder can pass through safely.
// 3. Each hooked method logs when it runs, then calls the original.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include "il2cpp_api.h"
#include "il2cpp_helpers.h"
#include "log.h"
#include "selftest.h"
#include "shadowhook.h"

using namespace zomg::il2cpp;

namespace {

// IL2CPP type enum values we care about (Il2CppTypeEnum).
constexpr int kTypeVoid = 0x01;
constexpr int kTypeR4 = 0x0c;
constexpr int kTypeR8 = 0x0d;
constexpr int kTypeValueType = 0x11;
constexpr int kTypeGenericInst = 0x15;

bool is_unsafe_for_forwarder(int t) {
  // Floats travel in vector registers that our C++ forwarder may clobber; value
  // types and generic instances may be passed or returned by memory.
  return t == kTypeR4 || t == kTypeR8 || t == kTypeValueType || t == kTypeGenericInst;
}

// ---- Generic forwarder slots. Each slot owns one hooked method.
// IL2CPP compiles instance methods as fn(this, args..., const MethodInfo*), so with
// only integer/pointer arguments everything fits in x0-x7.
using Fwd = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

constexpr int kSlots = 16;
struct SlotInfo {
  void *orig = nullptr;
  char label[160] = {};
  int calls = 0;
};
SlotInfo g_slots[kSlots];
int g_used = 0;

template <int N>
uint64_t forwarder(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
                   uint64_t a7) {
  SlotInfo &s = g_slots[N];
  int n = ++s.calls;
  if (n <= 20 || n % 100 == 0) LOGI("CALLED %s (call #%d)", s.label, n);
  return reinterpret_cast<Fwd>(s.orig)(a0, a1, a2, a3, a4, a5, a6, a7);
}

template <int... Ns>
constexpr void *forwarder_at(int i, std::integer_sequence<int, Ns...>) {
  void *table[] = {reinterpret_cast<void *>(&forwarder<Ns>)...};
  return table[i];
}

void *forwarder_for(int i) { return forwarder_at(i, std::make_integer_sequence<int, kSlots>{}); }

// ---- Targets for the spike.
struct Target {
  const char *ns;
  const char *klass;
};
const Target kTargets[] = {
    {"Assets.Scripts.Simulation", "Simulation"},
    {"Assets.Scripts.Unity.UI_New.InGame", "InGame"},
};

void describe_and_maybe_hook(const Target &t, const MethodInfo *m) {
  const char *name = api::il2cpp_method_get_name(m);
  uint32_t nparams = api::il2cpp_method_get_param_count(m);
  int ret = api::il2cpp_type_get_type(api::il2cpp_method_get_return_type(m));

  char sig[512];
  int off = snprintf(sig, sizeof sig, "%s.%s::%s(", t.ns, t.klass, name);
  bool safe = !(ret != kTypeVoid && is_unsafe_for_forwarder(ret));
  for (uint32_t p = 0; p < nparams && off < static_cast<int>(sizeof sig); p++) {
    const Il2CppType *pt = api::il2cpp_method_get_param(m, p);
    if (is_unsafe_for_forwarder(api::il2cpp_type_get_type(pt))) safe = false;
    off += snprintf(sig + off, sizeof sig - off, "%s%s", p ? ", " : "", api::il2cpp_type_get_name(pt));
  }
  if (off < static_cast<int>(sizeof sig)) snprintf(sig + off, sizeof sig - off, ")");
  // this + params + hidden MethodInfo* must fit in x0-x7.
  if (nparams + 2 > 8) safe = false;

  void *target = method_ptr(m);
  LOGI("method %s ret=0x%x ptr=%p %s", sig, ret, target, safe ? "" : "[skip: unsafe signature]");
  if (!safe || target == nullptr || g_used >= kSlots) return;

  SlotInfo &s = g_slots[g_used];
  snprintf(s.label, sizeof s.label, "%s::%s", t.klass, name);
  if (shadowhook_hook_func_addr(target, forwarder_for(g_used), &s.orig) == nullptr) {
    LOGE("hook failed for %s: %s", s.label, shadowhook_to_errmsg(shadowhook_get_errno()));
    return;
  }
  LOGI("HOOKED %s", s.label);
  g_used++;
}

void install_game_hooks() {
  for (const Target &t : kTargets) {
    Il2CppClass *k = find_class(t.ns, t.klass);
    if (k == nullptr) continue;  // find_class already logged
    void *iter = nullptr;
    while (const MethodInfo *m = api::il2cpp_class_get_methods(k, &iter)) {
      if (strstr(api::il2cpp_method_get_name(m), "Round") != nullptr) describe_and_maybe_hook(t, m);
    }
  }
  LOGI("installed %d game hooks", g_used);
}

// ---- il2cpp_init hook.
using il2cpp_init_t = int (*)(const char *);
void *g_orig_il2cpp_init = nullptr;

int hooked_il2cpp_init(const char *domain_name) {
  LOGI("il2cpp_init(%s) entering", domain_name ? domain_name : "(null)");
  int r = reinterpret_cast<il2cpp_init_t>(g_orig_il2cpp_init)(domain_name);
  LOGI("il2cpp_init returned %d", r);
  if (api::resolve()) {
    install_game_hooks();
    zomg::run_selftest();
  } else {
    LOGE("IL2CPP API incomplete: game hooks disabled, game continues unmodded");
  }
  return r;
}

__attribute__((constructor)) void zomg_init() {
  LOGI("libzomg loaded");
  int err = shadowhook_init(SHADOWHOOK_MODE_UNIQUE, true);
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
}

}  // namespace
