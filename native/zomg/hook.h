// Typed hooks for IL2CPP-compiled game methods.
//
// A hook is declared from the exact C++ signature IL2CPP compiled the method to:
//   instance: Ret(Self*, Args..., const MethodInfo*)      (ZOMG_HOOK)
//   static:   Ret(Args..., const MethodInfo*)             (ZOMG_STATIC_HOOK)
// Because the compiler sees the real types, float/double go in v-registers, HFAs (Vector2/3,
// Color) in s-registers and large structs by reference / x8: AAPCS64 is the compiler's job.
//
//   ZOMG_HOOK(SimGetHealth, float, (Simulation * self, const MethodInfo *mi)) {
//     float h = orig(self, mi);                       // call the original
//     if (log_now()) LOGD("health=%f", h);            // throttled: first 5 calls, then every 600th
//     return h;
//   }
//   zomg::hook::install<SimGetHealth>({"Assets.Scripts.Simulation", "Simulation", "get_Health", 0});
// Same-count overloads: {"Ns", "Klass", "Method", 2}.types({"System.Int32", ""}) ("" = any).
//
// Value types (structs) used in a signature must describe themselves, or the hook will not compile:
//   struct Vector2 {
//     static constexpr const char *kIl2cppName = "UnityEngine.Vector2";  // exact IL2CPP type name
//     static constexpr zomg::hook::Hfa kHfa{zomg::hook::Elem::Float, 2};  // AAPCS64 class
//     float x, y;
//   };
// kHfa is {Float|Double, 1..4} for a homogeneous floating-point aggregate (passed in v-registers),
// or {Elem::None, 0} for everything else (x-registers / by reference). C++ cannot enumerate
// fields, so you state it; install() computes the same classification from the game's field
// list and refuses on any difference in name, size or HFA kind/count. Explicit-layout game
// value types (IL2CPP emits padded unions, never HFAs) are always refused.
//
// install() checks the declared signature against the live MethodInfo (static/instance, parameter
// count, return and parameter types, struct identity/size/HFA) and refuses to hook on any
// mismatch or on any lookup failure: it logs with the "zomg" tag and returns false. It never
// throws or crashes. It calls no managed code.
// Install from the il2cpp_init hook (single-threaded, before the game runs managed code). A later
// install while another thread may be executing the target is unsafe: ShadowHook's 16-byte patch
// is not atomic. One hook struct serves exactly one target (its `orig` slot is per struct).
// Managed exceptions unwind through hook bodies: do not mark them noexcept or catch(...).
//
// No heap allocation happens per hook call; the per-hook call counter is a relaxed atomic.
#pragma once
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "il2cpp_api.h"

namespace zomg::hook {

// ---- C++ side type description (compile time) -----------------------------
enum class CK : uint8_t { Void, Bool, Char16, Int, Float, Double, Pointer, Struct };
// Homogeneous floating-point aggregate class of a struct. {None, 0} = not an HFA.
enum class Elem : uint8_t { None, Float, Double };
struct Hfa {
  Elem elem;
  uint8_t count;  // 1..4 when elem != None
};
struct CppType {
  CK kind;
  bool is_signed;      // Int only
  uint16_t size;       // bytes
  const char *name;    // Struct only: IL2CPP type name
  Hfa hfa;             // Struct only
};

namespace detail {
template <class T>
inline constexpr bool dependent_false = false;

constexpr CppType simple(CK k, bool is_signed, uint16_t size) {
  return {k, is_signed, size, nullptr, {Elem::None, 0}};
}

// Compile-time check of a declared HFA against the C++ fields. `U` must be aggregate-initialisable
// from exactly N values of type E (non-constant, so any narrowing -- int field from float, float
// field from double -- is rejected) and from no more, and be exactly N*sizeof(E) bytes. Brace
// elision lets nested arrays/structs of E count. A non-aggregate fails closed (false).
template <size_t, class E>
using Rep = E;
template <class U, class E, size_t... I>
constexpr bool init_from(std::index_sequence<I...>) {
  return requires { U{std::declval<Rep<I, E>>()...}; };
}
template <class U, class E, size_t N>
constexpr bool is_hfa_of() {
  return sizeof(U) == N * sizeof(E) && init_from<U, E>(std::make_index_sequence<N>{}) &&
         !init_from<U, E>(std::make_index_sequence<N + 1>{});
}
template <class U, class E>
constexpr bool hfa_fields_match(uint8_t n) {
  switch (n) {
    case 1: return is_hfa_of<U, E, 1>();
    case 2: return is_hfa_of<U, E, 2>();
    case 3: return is_hfa_of<U, E, 3>();
    case 4: return is_hfa_of<U, E, 4>();
    default: return false;
  }
}

template <class T>
constexpr CppType describe() {
  using U = std::remove_cv_t<T>;
  if constexpr (std::is_void_v<U>) {
    return simple(CK::Void, false, 0);
  } else if constexpr (std::is_same_v<U, bool>) {
    return simple(CK::Bool, false, 1);
  } else if constexpr (std::is_same_v<U, char16_t>) {
    return simple(CK::Char16, false, 2);
  } else if constexpr (std::is_enum_v<U>) {
    return describe<std::underlying_type_t<U>>();
  } else if constexpr (std::is_integral_v<U>) {
    return simple(CK::Int, std::is_signed_v<U>, sizeof(U));
  } else if constexpr (std::is_same_v<U, float>) {
    return simple(CK::Float, true, 4);
  } else if constexpr (std::is_same_v<U, double>) {
    return simple(CK::Double, true, 8);
  } else if constexpr (std::is_pointer_v<U>) {
    return simple(CK::Pointer, false, 8);
  } else if constexpr (std::is_class_v<U> || std::is_union_v<U>) {
    static_assert(std::is_trivially_copyable_v<U>, "hook value types must be trivially copyable");
    static_assert(sizeof(U) <= 0xffff);
    if constexpr (requires { U::kIl2cppName; U::kHfa; }) {
      constexpr const char *nm = U::kIl2cppName;
      constexpr Hfa h = U::kHfa;
      static_assert(nm != nullptr && nm[0] != '\0', "kIl2cppName must be a non-empty string");
      static_assert(h.elem == Elem::None
                        ? h.count == 0
                        : (h.count >= 1 && h.count <= 4 &&
                           sizeof(U) == static_cast<size_t>(h.count) * (h.elem == Elem::Float ? 4 : 8)),
                    "kHfa inconsistent with sizeof: an HFA is 1-4 floats or doubles and nothing else; "
                    "use {Elem::None, 0} for non-HFA structs");
      static_assert(h.elem == Elem::None ||
                        (h.elem == Elem::Float ? hfa_fields_match<U, float>(h.count)
                                               : hfa_fields_match<U, double>(h.count)),
                    "kHfa does not match the C++ fields: an HFA struct must be an aggregate of exactly "
                    "`count` floats (or doubles) with no other members, no padding and no narrowing "
                    "(e.g. int fields or float fields in a Double HFA are rejected)");
      static_assert(h.elem != Elem::None ||
                        !(hfa_fields_match<U, float>(1) || hfa_fields_match<U, float>(2) ||
                          hfa_fields_match<U, float>(3) || hfa_fields_match<U, float>(4) ||
                          hfa_fields_match<U, double>(1) || hfa_fields_match<U, double>(2) ||
                          hfa_fields_match<U, double>(3) || hfa_fields_match<U, double>(4)),
                    "struct is 1-4 floats or doubles (an HFA, passed in v-registers) but declares "
                    "kHfa{Elem::None, 0}; declare its real kHfa");
      return {CK::Struct, false, static_cast<uint16_t>(sizeof(U)), nm, h};
    } else {
      static_assert(dependent_false<T>,
                    "value types in hook signatures must declare `static constexpr const char *kIl2cppName` "
                    "(exact IL2CPP type name) and `static constexpr zomg::hook::Hfa kHfa` (see hook.h)");
      return simple(CK::Void, false, 0);
    }
  } else {
    static_assert(dependent_false<T>, "unsupported type in hook signature (no references)");
    return simple(CK::Void, false, 0);
  }
}

template <class F>
struct FnTraits;
template <class R, class... A>
struct FnTraits<R (*)(A...)> {
  using Ret = R;
  static constexpr size_t kCount = sizeof...(A);
  static constexpr CppType kRet = describe<R>();
  static constexpr CppType kParams[sizeof...(A) == 0 ? 1 : sizeof...(A)] = {describe<A>()...};
  using Last = std::tuple_element_t<sizeof...(A) - 1, std::tuple<A...>>;
};
}  // namespace detail

// ---- Per-hook state -------------------------------------------------------
struct Stats {
  std::atomic<uint32_t> calls{0};
  std::atomic<int64_t> last_log_ns{0};  // time throttle state
};

// True for the first `first` calls, then for every `every`-th call (0 = never again).
inline bool should_log(uint32_t n, uint32_t first, uint32_t every) {
  return n <= first || (every != 0 && n % every == 0);
}

// Time-based throttle, lock-free: true for the first `first` calls, then at most once per
// `interval_ms` (one winner among racing threads). For methods that can run several times a frame.
inline bool should_log_timed(Stats &s, uint32_t n, uint32_t first, uint32_t interval_ms) {
  if (n <= first) return true;
  int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = s.last_log_ns.load(std::memory_order_relaxed);
  if (now - last < static_cast<int64_t>(interval_ms) * 1000000) return false;
  return s.last_log_ns.compare_exchange_strong(last, now, std::memory_order_relaxed);
}

// ---- Install parameters ---------------------------------------------------
struct Target {
  const char *ns;
  const char *klass;
  const char *method;
  int params;  // IL2CPP parameter count (without this / MethodInfo*); -1 = any
  // Optional overload selector: IL2CPP type names ("System.Int32", "System.String", ...) per
  // parameter; an empty string is a wildcard. Must not be longer than the real parameter list.
  std::vector<std::string> param_types;
  const char *image;  // restrict the class search to one assembly, e.g. "Assembly-CSharp"; null = all

  Target(const char *ns_, const char *klass_, const char *method_, int params_ = -1)
      : ns(ns_), klass(klass_), method(method_), params(params_), image(nullptr) {}
  Target &types(std::vector<std::string> t) {
    param_types = std::move(t);
    return *this;
  }
  Target &in_image(const char *name) {
    image = name;
    return *this;
  }
};

struct Options {
  // ESCAPE HATCH: skip the parameter/return TYPE comparison (static-ness and count are still
  // checked). Logs a warning. A wrong declaration then corrupts arguments, so use only for
  // types the check cannot express, and verify on device.
  bool unchecked_types = false;
  // The mismatch is the point (self-test): log at info level, not as an error.
  bool expect_mismatch = false;
};

namespace detail {
struct Decl {
  const char *name;
  bool is_static;
  CppType ret;
  const CppType *params;  // including self (instance) and the trailing MethodInfo*
  size_t nparams;
  void *detour;
  void **orig_slot;
  std::atomic<uint32_t> *calls;
};
// Look-up + signature check (+ hook when `do_hook`). Logs every failure; returns true on success.
bool run(const Decl &d, const Target &t, const Options &o, bool do_hook);

template <class H, class R, class... A>
R thunk(A... a) {
  H::stats.calls.fetch_add(1, ::std::memory_order_relaxed);
  return H::body(a...);
}

template <class H, class F>
struct Bind;
template <class H, class R, class... A>
struct Bind<H, R (*)(A...)> {
  static void *detour() { return reinterpret_cast<void *>(&thunk<H, R, A...>); }
};

template <class H>
Decl make_decl() {
  using T = FnTraits<typename H::Fn>;
  static_assert(std::is_same_v<typename T::Last, const ::MethodInfo *>,
                "last parameter of a hook must be const MethodInfo*");
  static_assert(H::kIsStatic || (T::kCount >= 2 && T::kParams[0].kind == CK::Pointer),
                "instance hooks take the object pointer first");
  static_assert(sizeof(typename H::Fn) == sizeof(void *));
  return Decl{H::kName,
              H::kIsStatic,
              T::kRet,
              T::kParams,
              T::kCount,
              Bind<H, typename H::Fn>::detour(),
              reinterpret_cast<void **>(&H::orig),
              &H::stats.calls};
}
}  // namespace detail

// Hooks the method. False (and a log line) if anything fails; the game is never affected.
template <class H>
bool install(const Target &t, const Options &o = {}) {
  return detail::run(detail::make_decl<H>(), t, o, true);
}
// Same checks as install(), but nothing is hooked. For tests.
template <class H>
bool verify(const Target &t, const Options &o = {}) {
  return detail::run(detail::make_decl<H>(), t, o, false);
}

// Logs "hooks: N installed, M skipped" plus one line per skipped hook.
void log_summary();
// Logs one line per installed hook with its call count (cheap; call it from a throttled place).
void log_call_counts();
size_t installed_count();
size_t skipped_count();

}  // namespace zomg::hook

// Declares hook `Name` and starts its body. Inside the body, `orig(...)` calls the original
// method (same typed signature), `log_now(first, every)` is a lock-free count throttle (every Nth
// call) and `log_timed(first, interval_ms)` a lock-free time throttle.
// The macro injects the names `orig`, `calls`, `log_now`, `log_timed`, `stats` and `kName`
// into the hook struct: a parameter of the hook must not shadow them.
#define ZOMG_HOOK_DECLARE(Name, IsStatic, Ret, Params)                                          \
  struct Name {                                                                                 \
    using Fn = Ret(*) Params;                                                                   \
    static constexpr const char *kName = #Name;                                                 \
    static constexpr bool kIsStatic = IsStatic;                                                 \
    static inline Fn orig = nullptr;                                                            \
    static inline ::zomg::hook::Stats stats{};                                                  \
    static uint32_t calls() { return stats.calls.load(::std::memory_order_relaxed); }         \
    static bool log_now(uint32_t first = 5, uint32_t every = 600) {                             \
      return ::zomg::hook::should_log(calls(), first, every);                                   \
    }                                                                                           \
    static bool log_timed(uint32_t first = 5, uint32_t interval_ms = 2000) {                    \
      return ::zomg::hook::should_log_timed(stats, calls(), first, interval_ms);                \
    }                                                                                           \
    static Ret body Params;                                                                     \
  };                                                                                            \
  Ret Name::body Params

#define ZOMG_HOOK(Name, Ret, Params) ZOMG_HOOK_DECLARE(Name, false, Ret, Params)
#define ZOMG_STATIC_HOOK(Name, Ret, Params) ZOMG_HOOK_DECLARE(Name, true, Ret, Params)
