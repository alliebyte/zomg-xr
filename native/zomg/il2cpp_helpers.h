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
const MethodInfo *find_method(Il2CppClass *klass, const char *name, int param_count = -1);
// Needs il2cpp_class_get_field_from_name. Walks parent classes when possible.
FieldInfo *find_field(Il2CppClass *klass, const char *name);
// Offset from the start of the object (header included) of an instance field.
// nullopt if missing, or if the field is static.
std::optional<size_t> field_offset(Il2CppClass *klass, const char *name);

// First field of MethodInfo is the native function pointer. nullptr if unavailable.
void *method_ptr(const MethodInfo *m);

// ---- Raw field access ----------------------------------------------------
namespace detail {
bool check_obj(const void *obj, size_t offset, const char *what);
// Static field access via il2cpp_field_static_get/set_value. Initialises the owning class first.
bool static_get_raw(FieldInfo *field, void *out);
bool static_set_raw(FieldInfo *field, void *in);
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

// Note: no GC write barrier; fine for primitives and for pointers to long-lived objects.
template <typename T>
bool write_field(void *obj, size_t offset, const T &value) {
  static_assert(std::is_trivially_copyable_v<T>);
  if (!detail::check_obj(obj, offset, "write_field")) return false;
  std::memcpy(static_cast<char *>(obj) + offset, &value, sizeof(T));
  return true;
}

// T must match the field's size (pointer for reference types). nullopt on failure.
template <typename T>
std::optional<T> static_get(FieldInfo *field) {
  static_assert(std::is_trivially_copyable_v<T>);
  T v{};
  if (!detail::static_get_raw(field, &v)) return std::nullopt;
  return v;
}

template <typename T>
bool static_set(FieldInfo *field, const T &value) {
  static_assert(std::is_trivially_copyable_v<T>);
  T copy = value;
  return detail::static_set_raw(field, &copy);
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
bool attach_current_thread();

}  // namespace zomg::il2cpp
