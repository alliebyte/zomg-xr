#include "hook.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "il2cpp_helpers.h"
#include "log.h"
#include "shadowhook.h"

namespace zomg::hook {
namespace {

namespace il = zomg::il2cpp;
namespace api = zomg::il2cpp::api;
using detail::Decl;

// Il2CppTypeEnum values.
enum : int {
  kVoid = 0x01, kBoolean = 0x02, kChar = 0x03, kI1 = 0x04, kU1 = 0x05, kI2 = 0x06, kU2 = 0x07,
  kI4 = 0x08, kU4 = 0x09, kI8 = 0x0a, kU8 = 0x0b, kR4 = 0x0c, kR8 = 0x0d, kString = 0x0e,
  kPtr = 0x0f, kValueType = 0x11, kClass = 0x12, kArray = 0x14, kGenericInst = 0x15,
  kIntPtr = 0x18, kUIntPtr = 0x19, kFnPtr = 0x1b, kObject = 0x1c, kSzArray = 0x1d,
};
constexpr uint32_t kMethodAttrStatic = 0x0010;
constexpr int kObjectHeader = 0x10;
constexpr uint32_t kFieldStatic = 0x0010;
constexpr uint32_t kTypeLayoutMask = 0x18, kTypeExplicitLayout = 0x10;  // TypeAttributes

struct Entry {
  std::string name;
  std::string target;
  std::string reason;  // why it was skipped
  void *addr = nullptr;
  bool installed = false;
  std::atomic<uint32_t> *calls = nullptr;
  void **orig_slot = nullptr;  // the hook struct's `orig`: one live hook per slot
};
struct Registry {
  std::mutex mutex;
  std::vector<Entry> entries;
};
// Never destroyed: hooks keep running during process exit.
Registry &registry() {
  static Registry *r = new Registry();
  return *r;
}

std::string hfa_name(Hfa h) {
  if (h.elem == Elem::None) return "non-HFA";
  return std::string("HFA ") + (h.elem == Elem::Float ? "float" : "double") + "x" + std::to_string(h.count);
}

std::string cpp_name(const CppType &t) {
  char b[32];
  switch (t.kind) {
    case CK::Void: return "void";
    case CK::Bool: return "bool";
    case CK::Char16: return "char16";
    case CK::Int: snprintf(b, sizeof b, "%c%d", t.is_signed ? 'i' : 'u', t.size * 8); return b;
    case CK::Float: return "f32";
    case CK::Double: return "f64";
    case CK::Pointer: return "ptr";
    case CK::Struct:
      return std::string("struct ") + (t.name ? t.name : "?") + "[" + std::to_string(t.size) + "] " + hfa_name(t.hfa);
  }
  return "?";
}

// "static f32(i32, ptr)": self and the trailing MethodInfo* are left out.
std::string expected_sig(const Decl &d) {
  std::string s = d.is_static ? "static " : "instance ";
  s += cpp_name(d.ret) + "(";
  size_t first = d.is_static ? 0 : 1;
  for (size_t i = first; i + 1 < d.nparams; i++) {
    if (i > first) s += ", ";
    s += cpp_name(d.params[i]);
  }
  return s + ")";
}

// 1 instance, 0 static, -1 unknown (exports missing).
int instance_kind(const MethodInfo *m) {
  if (api::il2cpp_method_is_instance != nullptr) return api::il2cpp_method_is_instance(m) ? 1 : 0;
  if (api::il2cpp_method_get_flags != nullptr) {
    uint32_t iflags = 0;
    return (api::il2cpp_method_get_flags(m, &iflags) & kMethodAttrStatic) ? 0 : 1;
  }
  return -1;
}

std::string actual_sig(const MethodInfo *m, int instance) {
  std::string s = instance < 0 ? "?static/instance " : instance == 1 ? "instance " : "static ";
  s += il::type_name(api::il2cpp_method_get_return_type(m)) + "(";
  uint32_t n = api::il2cpp_method_get_param_count(m);
  for (uint32_t i = 0; i < n; i++) {
    if (i) s += ", ";
    s += il::type_name(api::il2cpp_method_get_param(m, i));
  }
  return s + ")";
}

// What the IL2CPP side says about one type.
struct Actual {
  int etype = 0;         // Il2CppTypeEnum, with enums replaced by their underlying primitive
  bool byref = false;    // ref/out: travels as a pointer
  bool enum_known = true;  // false if a VALUETYPE could not be classified as enum or struct
  int generic_value = -1;  // GENERICINST only: 1 value type, 0 reference type, -1 unknown
  Il2CppClass *klass = nullptr;
  const Il2CppType *type = nullptr;
};

bool resolve_actual(const Il2CppType *t, Actual &a, std::string &why) {
  if (t == nullptr) {
    why = "null type";
    return false;
  }
  if (api::il2cpp_type_is_byref == nullptr) {
    why = "il2cpp_type_is_byref not exported (cannot tell ref/out parameters)";
    return false;
  }
  a.type = t;
  a.etype = api::il2cpp_type_get_type(t);
  a.byref = api::il2cpp_type_is_byref(t);
  if (a.etype == kValueType || a.etype == kGenericInst) {
    a.klass = api::il2cpp_class_from_type ? api::il2cpp_class_from_type(t) : nullptr;
  }
  if (a.etype == kValueType) {
    if (a.klass != nullptr && api::il2cpp_class_is_enum != nullptr) {
      if (api::il2cpp_class_is_enum(a.klass)) {
        const Il2CppType *base = api::il2cpp_class_enum_basetype ? api::il2cpp_class_enum_basetype(a.klass) : nullptr;
        if (base == nullptr) {
          why = "enum without a readable underlying type";
          return false;
        }
        a.etype = api::il2cpp_type_get_type(base);
      }
    } else {
      a.enum_known = false;
    }
  } else if (a.etype == kGenericInst) {
    if (a.klass != nullptr && api::il2cpp_class_is_valuetype != nullptr) {
      a.generic_value = api::il2cpp_class_is_valuetype(a.klass) ? 1 : 0;
    }
  }
  return true;
}

// Unboxed size of a value type, 0 if it cannot be determined.
int32_t struct_size(Il2CppClass *k) {
  if (k == nullptr) return 0;
  if (api::il2cpp_class_value_size != nullptr) {
    uint32_t align = 0;
    int32_t s = api::il2cpp_class_value_size(k, &align);
    if (s > 0) return s;
  }
  if (api::il2cpp_class_instance_size != nullptr) {
    int32_t s = api::il2cpp_class_instance_size(k);
    if (s > kObjectHeader) return s - kObjectHeader;
  }
  return 0;
}

// ---- Game-side HFA classification (walks instance fields) ----------------------
enum class Walk { Yes, No, Unknown };  // Yes: only floats/doubles so far; No: something else
struct HfaAcc {
  Elem elem = Elem::None;
  int count = 0;
  bool mixed = false;
};

std::string hex_byte(int v) {
  char b[16];
  snprintf(b, sizeof b, "%02x", v & 0xff);
  return b;
}

Walk walk_fields(Il2CppClass *k, int depth, HfaAcc &acc, std::string &why) {
  if (depth > 6) {
    why = "value type nesting too deep";
    return Walk::Unknown;
  }
  if (api::il2cpp_class_get_flags == nullptr || api::il2cpp_class_get_fields == nullptr ||
      api::il2cpp_field_get_flags == nullptr || api::il2cpp_field_get_type == nullptr ||
      api::il2cpp_class_from_type == nullptr || api::il2cpp_class_is_enum == nullptr ||
      api::il2cpp_class_is_valuetype == nullptr || api::il2cpp_type_is_byref == nullptr) {
    why = "cannot classify value type (class_get_flags/fields/field_get_type/... not exported)";
    return Walk::Unknown;
  }
  if ((api::il2cpp_class_get_flags(k) & kTypeLayoutMask) == kTypeExplicitLayout) {
    why = "explicit-layout value type (IL2CPP emits a padded union, never an HFA)";
    return Walk::Unknown;
  }
  void *iter = nullptr;
  while (FieldInfo *f = api::il2cpp_class_get_fields(k, &iter)) {
    if (static_cast<uint32_t>(api::il2cpp_field_get_flags(f)) & kFieldStatic) continue;
    const Il2CppType *ft = api::il2cpp_field_get_type(f);
    if (ft == nullptr) {
      why = "field without a type";
      return Walk::Unknown;
    }
    if (api::il2cpp_type_is_byref(ft)) return Walk::No;
    int et = api::il2cpp_type_get_type(ft);
    if (et == kR4 || et == kR8) {
      Elem e = et == kR4 ? Elem::Float : Elem::Double;
      if (acc.elem == Elem::None) acc.elem = e;
      else if (acc.elem != e) acc.mixed = true;
      acc.count++;
    } else if (et == kValueType || et == kGenericInst) {
      Il2CppClass *fk = api::il2cpp_class_from_type(ft);
      if (fk == nullptr) {
        why = "nested field type unresolved";
        return Walk::Unknown;
      }
      if (!api::il2cpp_class_is_valuetype(fk) || (et == kValueType && api::il2cpp_class_is_enum(fk))) {
        return Walk::No;  // reference or enum (integer)
      }
      Walk w = walk_fields(fk, depth + 1, acc, why);
      if (w != Walk::Yes) return w;
    } else {
      switch (et) {
        case kBoolean: case kChar: case kI1: case kU1: case kI2: case kU2: case kI4: case kU4:
        case kI8: case kU8: case kIntPtr: case kUIntPtr: case kPtr: case kFnPtr: case kString:
        case kClass: case kObject: case kArray: case kSzArray:
          return Walk::No;  // integer, pointer or reference: an x-register / memory member
        default:  // VAR/MVAR placeholders, TYPEDBYREF, anything new: do not guess
          why = "unrecognised field type 0x" + hex_byte(et) + " (fail closed)";
          return Walk::Unknown;
      }
    }
    if (acc.mixed) return Walk::No;
  }
  return Walk::Yes;
}

// End of the last instance field (relative to the unboxed start), max over fields. Only called for
// types already classified as float/double-only, so every field is R4, R8 or a nested value type.
bool instance_extent(Il2CppClass *k, int32_t &extent) {
  if (api::il2cpp_field_get_offset == nullptr) return false;
  extent = 0;
  void *iter = nullptr;
  while (FieldInfo *f = api::il2cpp_class_get_fields(k, &iter)) {
    if (static_cast<uint32_t>(api::il2cpp_field_get_flags(f)) & kFieldStatic) continue;
    const Il2CppType *ft = api::il2cpp_field_get_type(f);
    int et = ft ? api::il2cpp_type_get_type(ft) : 0;
    int32_t size = 0;
    if (et == kR4) size = 4;
    else if (et == kR8) size = 8;
    else if (et == kValueType || et == kGenericInst) size = struct_size(api::il2cpp_class_from_type(ft));
    if (size <= 0) return false;
    int64_t end = static_cast<int64_t>(api::il2cpp_field_get_offset(f)) - kObjectHeader + size;
    if (end > extent) extent = static_cast<int32_t>(end);
  }
  return extent > 0;
}

// false (with `why`) if the type cannot be classified; true with `out` set otherwise.
bool classify_hfa(Il2CppClass *k, Hfa &out, std::string &why) {
  HfaAcc acc;
  Walk w = walk_fields(k, 0, acc, why);
  if (w == Walk::Unknown) return false;
  out = {Elem::None, 0};
  if (w == Walk::Yes && !acc.mixed && acc.count >= 1 && acc.count <= 4) {
    out = {acc.elem, static_cast<uint8_t>(acc.count)};
    // Fixed-size / padded structs: the fields must fill the whole value type, or the register
    // class is not the plain HFA one.
    int32_t extent = 0, total = 0;
    if (!instance_extent(k, extent) || (total = struct_size(k)) <= 0 || extent != total) {
      char b[96];
      snprintf(b, sizeof b, "HFA field extent %d does not match value size %d", extent, total);
      why = b;
      return false;
    }
  }
  return true;
}

bool is_reference_etype(const Actual &a) {
  switch (a.etype) {
    case kString: case kPtr: case kClass: case kArray: case kObject: case kSzArray:
    case kIntPtr: case kUIntPtr: case kFnPtr:
      return true;
    case kGenericInst:
      return a.generic_value == 0;
    default:
      return false;
  }
}

bool match(const CppType &c, const Actual &a, std::string &why) {
  if (c.kind == CK::Void) {
    if (a.etype == kVoid && !a.byref) return true;
    why = "declared void";
    return false;
  }
  if (a.etype == kVoid) {
    why = "game type is void";
    return false;
  }
  if (a.byref) {  // ref/out/in: a pointer whatever the pointee is
    if (c.kind == CK::Pointer) return true;
    why = "game type is by-reference (needs a pointer)";
    return false;
  }
  switch (c.kind) {
    case CK::Bool: return a.etype == kBoolean || (why = "expected Boolean", false);
    case CK::Char16: return a.etype == kChar || (why = "expected Char", false);
    case CK::Int: {
      bool ok = false;
      switch (c.size) {
        case 1: ok = a.etype == kI1 || a.etype == kU1; break;
        case 2: ok = a.etype == kI2 || a.etype == kU2; break;
        case 4: ok = a.etype == kI4 || a.etype == kU4; break;
        case 8: ok = a.etype == kI8 || a.etype == kU8 || a.etype == kIntPtr || a.etype == kUIntPtr; break;
        default: break;
      }
      if (!ok) why = "integer width/kind differs";
      return ok;
    }
    case CK::Float: return a.etype == kR4 || (why = "expected Single (float)", false);
    case CK::Double: return a.etype == kR8 || (why = "expected Double", false);
    case CK::Pointer:
      if (is_reference_etype(a)) return true;
      why = a.etype == kGenericInst && a.generic_value < 0 ? "cannot tell if generic instance is a value type"
                                                           : "game type is not a reference/pointer";
      return false;
    case CK::Struct: {
      bool vt = (a.etype == kValueType && a.enum_known) || (a.etype == kGenericInst && a.generic_value == 1);
      if (!vt) {
        why = a.etype == kValueType ? "cannot tell if value type is an enum (class_is_enum missing)"
                                    : "game type is not a value type";
        return false;
      }
      std::string game_name = il::type_name(a.type);
      if (c.name == nullptr || game_name != c.name) {
        why = "struct identity: game type is '" + game_name + "', declared '" + (c.name ? c.name : "?") + "'";
        return false;
      }
      int32_t sz = struct_size(a.klass);
      if (sz <= 0) {
        why = "cannot determine value type size (fail closed)";
        return false;
      }
      if (sz != static_cast<int32_t>(c.size)) {
        char b[64];
        snprintf(b, sizeof b, "struct size %d != declared %u", sz, static_cast<unsigned>(c.size));
        why = b;
        return false;
      }
      Hfa game{Elem::None, 0};
      std::string w;
      if (!classify_hfa(a.klass, game, w)) {
        why = w + " (fail closed)";
        return false;
      }
      if (game.elem != c.hfa.elem || game.count != c.hfa.count) {
        why = "struct register class: game " + hfa_name(game) + ", declared " + hfa_name(c.hfa);
        return false;
      }
      return true;
    }
    case CK::Void: break;
  }
  return false;
}

bool overload_matches(const MethodInfo *m, const Target &t) {
  uint32_t n = api::il2cpp_method_get_param_count(m);
  if (t.params >= 0 && n != static_cast<uint32_t>(t.params)) return false;
  if (t.param_types.size() > n) return false;
  for (size_t i = 0; i < t.param_types.size(); i++) {
    if (t.param_types[i].empty()) continue;
    if (il::type_name(api::il2cpp_method_get_param(m, static_cast<uint32_t>(i))) != t.param_types[i]) return false;
  }
  return true;
}

// Most-derived class first; the first class that declares a matching method decides. More than
// one match there is ambiguous: refuse rather than guess.
const MethodInfo *find_overload(Il2CppClass *klass, const Target &t, std::string &why) {
  Il2CppClass *k = klass;
  for (int depth = 0; k != nullptr && depth < 32; depth++) {
    const MethodInfo *found = nullptr;
    int matches = 0;
    void *iter = nullptr;
    while (const MethodInfo *m = api::il2cpp_class_get_methods(k, &iter)) {
      const char *n = api::il2cpp_method_get_name(m);
      if (n == nullptr || std::strcmp(n, t.method) != 0 || !overload_matches(m, t)) continue;
      if (matches++ == 0) found = m;
      else LOGW("hook: overload candidate %s", actual_sig(m, instance_kind(m)).c_str());
    }
    if (matches == 1) return found;
    if (matches > 1) {
      LOGW("hook: overload candidate %s", actual_sig(found, instance_kind(found)).c_str());
      why = "ambiguous overload (" + std::to_string(matches) + " matches): set Target::params / param_types";
      return nullptr;
    }
    if (api::il2cpp_class_get_parent == nullptr) break;
    k = api::il2cpp_class_get_parent(k);
  }
  why = "method not found";
  return nullptr;
}

}  // namespace

namespace detail {

bool run(const Decl &d, const Target &t, const Options &o, bool do_hook) {
  std::string label = std::string(t.ns) + "." + t.klass + "::" + t.method;
  Entry e;
  e.name = d.name;
  e.target = label;
  e.calls = d.calls;
  e.orig_slot = d.orig_slot;

  // `logged`: the caller already logged the details.
  auto finish = [&](bool ok, const std::string &reason, bool logged = false) {
    if (!ok && !logged) {
      if (o.expect_mismatch) LOGI("hook %s -> %s: refused (expected): %s", d.name, label.c_str(), reason.c_str());
      else LOGE("hook %s -> %s: SKIPPED: %s", d.name, label.c_str(), reason.c_str());
    }
    if (do_hook) {
      e.installed = ok;
      e.reason = reason;
      std::lock_guard<std::mutex> lock(registry().mutex);
      registry().entries.push_back(std::move(e));
    }
    return ok;
  };

  if (api::il2cpp_class_get_methods == nullptr || api::il2cpp_method_get_name == nullptr) {
    return finish(false, "IL2CPP API not resolved");
  }
  if (t.method == nullptr || t.method[0] == '\0' || t.klass == nullptr || t.klass[0] == '\0') {
    return finish(false, "empty class or method name in Target");
  }
  Il2CppClass *klass = t.image ? il::find_class(t.image, t.ns, t.klass) : il::find_class(t.ns, t.klass);
  if (klass == nullptr) return finish(false, "class not found");

  std::string why;
  const MethodInfo *m = find_overload(klass, t, why);
  if (m == nullptr) return finish(false, why);

  if (api::il2cpp_method_is_generic != nullptr && api::il2cpp_method_is_generic(m)) {
    return finish(false, "generic method definition (not hookable here)");
  }

  int instance = instance_kind(m);
  if (instance < 0) return finish(false, "cannot tell static from instance (exports missing)");

  std::string exp = expected_sig(d);
  std::string act = actual_sig(m, instance);
  auto mismatch = [&](const std::string &what) {
    if (o.expect_mismatch) {
      LOGI("hook %s: signature mismatch (expected): %s", d.name, what.c_str());
      LOGI("hook %s:   declared %s", d.name, exp.c_str());
      LOGI("hook %s:   game     %s", d.name, act.c_str());
    } else {
      LOGE("hook %s: signature mismatch: %s", d.name, what.c_str());
      LOGE("hook %s:   declared %s", d.name, exp.c_str());
      LOGE("hook %s:   game     %s", d.name, act.c_str());
    }
    return finish(false, "signature mismatch: " + what, true);
  };

  if ((instance == 1) == d.is_static) {
    return mismatch(d.is_static ? "declared static, game method is instance"
                                      : "declared instance, game method is static");
  }
  size_t declared = d.nparams - 1 - (d.is_static ? 0 : 1);
  uint32_t real = api::il2cpp_method_get_param_count(m);
  if (declared != real) {
    char b[64];
    snprintf(b, sizeof b, "parameter count: declared %zu, game %u", declared, real);
    return mismatch(b);
  }

  if (o.unchecked_types) {
    LOGW("hook %s: UNCHECKED types requested; declared %s, game %s", d.name, exp.c_str(), act.c_str());
  } else {
    Actual a;
    std::string w;
    if (!resolve_actual(api::il2cpp_method_get_return_type(m), a, w) || !match(d.ret, a, w)) {
      return mismatch("return type: " + w);
    }
    size_t first = d.is_static ? 0 : 1;
    for (uint32_t i = 0; i < real; i++) {
      Actual pa;
      w.clear();
      if (!resolve_actual(api::il2cpp_method_get_param(m, i), pa, w) || !match(d.params[first + i], pa, w)) {
        return mismatch("parameter " + std::to_string(i) + ": " + w);
      }
    }
  }

  void *addr = il::method_ptr(m);
  if (addr == nullptr) return finish(false, "methodPointer is null (abstract, generic or stripped)");
  e.addr = addr;

  if (!do_hook) return true;

  std::string dup;
  {
    std::lock_guard<std::mutex> lock(registry().mutex);
    for (const Entry &x : registry().entries) {
      if (!x.installed) continue;
      if (x.addr == addr) dup = "already hooked by " + x.name;
      else if (x.orig_slot == d.orig_slot) dup = "hook struct " + x.name + " is already installed on " + x.target + " (one target per hook struct)";
    }
  }
  if (!dup.empty()) return finish(false, dup);
  // No live hook owns *orig_slot (checked above), so ShadowHook may write it.
  void *stub = shadowhook_hook_func_addr(addr, d.detour, d.orig_slot);
  if (stub == nullptr) {
    *d.orig_slot = nullptr;
    return finish(false, std::string("shadowhook: ") + shadowhook_to_errmsg(shadowhook_get_errno()));
  }
  LOGI("hook %s -> %s: INSTALLED at %p (%s)", d.name, label.c_str(), addr, exp.c_str());
  return finish(true, "");
}

}  // namespace detail

size_t installed_count() {
  std::lock_guard<std::mutex> lock(registry().mutex);
  size_t n = 0;
  for (const Entry &e : registry().entries) n += e.installed ? 1 : 0;
  return n;
}

size_t skipped_count() {
  std::lock_guard<std::mutex> lock(registry().mutex);
  size_t n = 0;
  for (const Entry &e : registry().entries) n += e.installed ? 0 : 1;
  return n;
}

void log_summary() {
  std::lock_guard<std::mutex> lock(registry().mutex);
  size_t ok = 0, bad = 0;
  for (const Entry &e : registry().entries) (e.installed ? ok : bad)++;
  LOGI("hooks: %zu installed, %zu skipped", ok, bad);
  for (const Entry &e : registry().entries) {
    if (!e.installed) LOGW("hooks: skipped %s (%s): %s", e.name.c_str(), e.target.c_str(), e.reason.c_str());
  }
}

void log_call_counts() {
  std::lock_guard<std::mutex> lock(registry().mutex);
  for (const Entry &e : registry().entries) {
    if (e.installed && e.calls) LOGI("hooks: %s calls=%u", e.name.c_str(), e.calls->load(std::memory_order_relaxed));
  }
}

}  // namespace zomg::hook
