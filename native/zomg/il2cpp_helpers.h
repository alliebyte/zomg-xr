// Reusable IL2CPP lookups, field access, strings and guarded invoke.
// Call api::resolve() (il2cpp_api.h) successfully before using anything here.
// Every function null-checks its inputs, logs failures with tag "zomg" and never throws.
#pragma once
#include <cstddef>
#include <cstring>
#include <optional>
#include <string>
#include <type_traits>

#include "il2cpp_api.h"

namespace zomg::il2cpp {

// ---- Classes -------------------------------------------------------------
// Searches all loaded assemblies. Hits are cached; misses are not (assemblies may load later).
Il2CppClass *find_class(const char *ns, const char *name);
// Restricts the search to one image, matched by name with or without ".dll"
// (e.g. "mscorlib", "Assembly-CSharp.dll").
Il2CppClass *find_class(const char *image_name, const char *ns, const char *name);

// ---- Members -------------------------------------------------------------
// param_count == -1 matches any count. Walks parent classes (needs il2cpp_class_get_parent).
// Overload order: the most-derived class is searched first, then each parent. Within a class
// the first match in metadata (il2cpp_class_get_methods) order wins. Overloads with the same
// parameter count cannot be told apart here; walk il2cpp_class_get_methods and compare
// parameter types yourself if you need one.
const MethodInfo *find_method(Il2CppClass *klass, const char *name, int param_count = -1);
// Needs il2cpp_class_get_field_from_name. Walks parent classes when possible.
FieldInfo *find_field(Il2CppClass *klass, const char *name);
// Offset from the start of the object (header included) of an instance field.
// nullopt if missing, if the field is static, or if il2cpp_field_get_flags is not exported
// (static-ness cannot be checked, so fail closed).
// For a field of a value type (struct) the offset is in boxed layout, i.e. it includes the
// 0x10-byte object header. Subtract 0x10 when addressing an unboxed struct.
std::optional<size_t> field_offset(Il2CppClass *klass, const char *name);

// Name of a type as a std::string; frees the il2cpp_type_get_name buffer with il2cpp_free
// when exported. "?" if unavailable.
std::string type_name(const Il2CppType *t);

// First field of MethodInfo is the native function pointer. nullptr if unavailable (null
// MethodInfo, or abstract/generic method). Does not log: callers decide whether that is an error.
void *method_ptr(const MethodInfo *m);

// FieldAttributes flag helpers (need il2cpp_field_get_flags; false if it is missing).
constexpr int kFieldAttrStatic = 0x10;
constexpr int kFieldAttrInitOnly = 0x20;
constexpr int kFieldAttrLiteral = 0x40;
bool is_static(FieldInfo *field);

// What static field access may do when the owning class's static constructor has not run.
enum class ClassInit {
  // Default. Only touch the field if the class is already initialised
  // (il2cpp_class_is_inited); otherwise log "not initialised" and fail. Also fails if that
  // export is missing. Safe from any attached thread.
  IfInited,
  // Calls il2cpp_runtime_class_init, which runs the static constructor. GAME (MAIN) THREAD
  // ONLY, e.g. from a hook: a constructor that touches a main-thread-only Unity API from
  // another thread makes IL2CPP mark the class as failed for the rest of the session.
  Force,
};

// ---- Raw field access ----------------------------------------------------
namespace detail {
bool check_obj(const void *obj, size_t offset, const char *what);
// Static field access via il2cpp_field_static_get/set_value, subject to a ClassInit policy.
// `size` is sizeof(T) of the caller's buffer; it must equal the field's size or the call fails
// without touching the field. Fails closed if the field is not static, if the flags/type/
// size exports needed for the checks are missing, or if the init policy is not satisfied.
bool static_get_raw(FieldInfo *field, void *out, size_t size, ClassInit init);
bool static_set_raw(FieldInfo *field, void *in, size_t size, ClassInit init);
}  // namespace detail

// Reads a T at obj+offset. Returns T{} (and logs) when obj is null.
template <typename T>
T read_field(const void *obj, size_t offset) {
  static_assert(std::is_trivially_copyable_v<T>);
  T v{};
  if (!detail::check_obj(obj, offset, "read_field")) return v;
  std::memcpy(&v, static_cast<const char *>(obj) + offset, sizeof(T));
  return v;
}

// For NON-REFERENCE types only (primitives, structs without managed references). It has no GC
// write barrier; to store an object reference use write_ref_field().
template <typename T>
bool write_field(void *obj, size_t offset, const T &value) {
  static_assert(std::is_trivially_copyable_v<T>);
  if (!detail::check_obj(obj, offset, "write_field")) return false;
  std::memcpy(static_cast<char *>(obj) + offset, &value, sizeof(T));
  return true;
}

// Stores a managed reference into an instance field using il2cpp_gc_wbarrier_set_field.
// False (nothing written) if that export is missing or obj is null.
bool write_ref_field(Il2CppObject *obj, size_t offset, void *value);

// Static field access. The default policy is ClassInit::IfInited: it never runs a static
// constructor, and fails (nullopt/false, logged "not initialised") if the class has not been
// initialised yet. Pass ClassInit::Force only from the game (main) thread, e.g. inside a hook;
// never from the il2cpp_init hook (the runtime is not ready) or from our own threads.
// sizeof(T) must equal the field's size (pointer size for reference types); a mismatch, a
// non-static field or a missing export gives nullopt/false.
template <typename T>
std::optional<T> static_get(FieldInfo *field, ClassInit init = ClassInit::IfInited) {
  static_assert(std::is_trivially_copyable_v<T>);
  T v{};
  if (!detail::static_get_raw(field, &v, sizeof(T), init)) return std::nullopt;
  return v;
}

// Also refuses literal (const) and init-only (static readonly) fields.
template <typename T>
bool static_set(FieldInfo *field, const T &value, ClassInit init = ClassInit::IfInited) {
  static_assert(std::is_trivially_copyable_v<T>);
  T copy = value;
  return detail::static_set_raw(field, &copy, sizeof(T), init);
}

// ---- Strings -------------------------------------------------------------
// UTF-16 -> UTF-8. Uses il2cpp_string_length/chars when exported, otherwise assumes the
// managed System.String layout on 64-bit IL2CPP: 16-byte object header (klass, monitor),
// int32 length at +0x10, UTF-16 chars at +0x14. Null input gives "".
std::string to_utf8(Il2CppString *s);
// nullptr (and a log line) if il2cpp_string_new is unavailable or fails.
Il2CppString *new_string(const char *utf8);

// ---- Invoke --------------------------------------------------------------
// Wraps il2cpp_runtime_invoke. `obj` is the instance (nullptr for static methods). args[i]
// points at the value for value-type parameters and is the object pointer itself for
// reference types (IL2CPP convention). On a managed exception, logs it and returns false.
// *ret (if non-null) receives the boxed return value (nullptr for void/exception).
bool invoke(const MethodInfo *m, void *obj, void **args, Il2CppObject **ret = nullptr);

// Makes sure the calling native thread is attached to the IL2CPP domain (needed before
// touching managed code from threads we created). Returns false if it cannot be ensured.
// If *we* attached the thread, it is stored in *attached_out (when non-null) and the caller
// must pass it to il2cpp_thread_detach before the thread exits. *attached_out is nullptr when
// the thread was already attached (or when attachment ownership cannot be determined because
// il2cpp_thread_current is missing): then it must not be detached.
bool attach_current_thread(Il2CppThread **attached_out = nullptr);

// RAII wrapper: attaches in the constructor, detaches in the destructor if (and only if) it
// did the attaching. Check ok() before touching managed code.
class ScopedAttach {
 public:
  ScopedAttach() : ok_(attach_current_thread(&thread_)) {}
  ~ScopedAttach();
  ScopedAttach(const ScopedAttach &) = delete;
  ScopedAttach &operator=(const ScopedAttach &) = delete;
  bool ok() const { return ok_; }

 private:
  Il2CppThread *thread_ = nullptr;
  bool ok_;
};

}  // namespace zomg::il2cpp
