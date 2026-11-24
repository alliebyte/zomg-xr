// IL2CPP C API, resolved with dlsym from libil2cpp.so after il2cpp_init returns.
// (Bionic binds symbols at load time, so weak/plain externs would stay null for a
// library loaded after us.)
//
// REQUIRED exports: if any is missing, resolve() returns false and the mod must not
// install game hooks (the game still starts).
// OPTIONAL exports: null when missing; callers must check before use.
#pragma once
#include <cstddef>
#include <cstdint>

// Opaque handles, named as in IL2CPP.
struct Il2CppDomain;
struct Il2CppAssembly;
struct Il2CppImage;
struct Il2CppClass;
struct Il2CppType;
struct Il2CppObject;
struct Il2CppString;
struct Il2CppException;
struct Il2CppThread;
struct MethodInfo;
struct FieldInfo;
struct PropertyInfo;

// X(return type, name, (args))
#define IL2CPP_REQUIRED_API(X)                                                                  \
  X(Il2CppDomain *, il2cpp_domain_get, ())                                                      \
  X(const Il2CppAssembly **, il2cpp_domain_get_assemblies, (const Il2CppDomain *, size_t *))    \
  X(const Il2CppImage *, il2cpp_assembly_get_image, (const Il2CppAssembly *))                   \
  X(const char *, il2cpp_image_get_name, (const Il2CppImage *))                                 \
  X(Il2CppClass *, il2cpp_class_from_name, (const Il2CppImage *, const char *, const char *))   \
  X(const MethodInfo *, il2cpp_class_get_methods, (Il2CppClass *, void **))                     \
  X(const char *, il2cpp_method_get_name, (const MethodInfo *))                                 \
  X(uint32_t, il2cpp_method_get_param_count, (const MethodInfo *))                              \
  X(const Il2CppType *, il2cpp_method_get_param, (const MethodInfo *, uint32_t))                \
  X(const Il2CppType *, il2cpp_method_get_return_type, (const MethodInfo *))                    \
  X(int, il2cpp_type_get_type, (const Il2CppType *))                                            \
  X(char *, il2cpp_type_get_name, (const Il2CppType *))

#define IL2CPP_OPTIONAL_API(X)                                                                  \
  /* classes */                                                                                 \
  X(Il2CppClass *, il2cpp_class_get_parent, (Il2CppClass *))                                    \
  X(const char *, il2cpp_class_get_name, (Il2CppClass *))                                       \
  X(const char *, il2cpp_class_get_namespace, (Il2CppClass *))                                  \
  X(void, il2cpp_runtime_class_init, (Il2CppClass *))                                           \
  X(bool, il2cpp_class_is_inited, (const Il2CppClass *))                                        \
  X(FieldInfo *, il2cpp_class_get_fields, (Il2CppClass *, void **))                             \
  /* fields */                                                                                  \
  X(FieldInfo *, il2cpp_class_get_field_from_name, (Il2CppClass *, const char *))               \
  X(size_t, il2cpp_field_get_offset, (FieldInfo *))                                             \
  X(int, il2cpp_field_get_flags, (FieldInfo *))                                                 \
  X(const char *, il2cpp_field_get_name, (FieldInfo *))                                         \
  X(Il2CppClass *, il2cpp_field_get_parent, (FieldInfo *))                                      \
  X(void, il2cpp_field_get_value, (Il2CppObject *, FieldInfo *, void *))                        \
  X(void, il2cpp_field_set_value, (Il2CppObject *, FieldInfo *, void *))                        \
  X(void, il2cpp_field_static_get_value, (FieldInfo *, void *))                                 \
  X(void, il2cpp_field_static_set_value, (FieldInfo *, void *))                                 \
  /* properties */                                                                              \
  X(PropertyInfo *, il2cpp_class_get_property_from_name, (Il2CppClass *, const char *))         \
  X(const MethodInfo *, il2cpp_property_get_get_method, (PropertyInfo *))                       \
  X(const MethodInfo *, il2cpp_property_get_set_method, (PropertyInfo *))                       \
  /* strings */                                                                                 \
  X(Il2CppString *, il2cpp_string_new, (const char *))                                          \
  X(Il2CppString *, il2cpp_string_new_utf16, (const uint16_t *, int32_t))                       \
  X(int32_t, il2cpp_string_length, (Il2CppString *))                                            \
  X(uint16_t *, il2cpp_string_chars, (Il2CppString *))                                          \
  /* objects */                                                                                 \
  X(Il2CppObject *, il2cpp_object_new, (Il2CppClass *))                                         \
  X(void *, il2cpp_object_unbox, (Il2CppObject *))                                              \
  X(Il2CppClass *, il2cpp_object_get_class, (Il2CppObject *))                                   \
  /* invoke, exceptions, threads */                                                             \
  X(Il2CppObject *, il2cpp_runtime_invoke, (const MethodInfo *, void *, void **, Il2CppException **)) \
  X(void, il2cpp_format_exception, (const Il2CppException *, char *, int))                      \
  X(Il2CppThread *, il2cpp_thread_attach, (Il2CppDomain *))                                     \
  X(Il2CppThread *, il2cpp_thread_current, ())                                                  \
  X(void, il2cpp_thread_detach, (Il2CppThread *))                                               \
  /* types, sizes, memory */                                                                    \
  X(const Il2CppType *, il2cpp_field_get_type, (FieldInfo *))                                   \
  X(Il2CppClass *, il2cpp_class_from_type, (const Il2CppType *))                                \
  X(int32_t, il2cpp_class_value_size, (Il2CppClass *, uint32_t *))                              \
  X(bool, il2cpp_class_is_valuetype, (const Il2CppClass *))                                     \
  X(void, il2cpp_gc_wbarrier_set_field, (Il2CppObject *, void **, void *))                      \
  X(void, il2cpp_free, (void *))                                                                \
  /* method/type introspection used by the typed hook signature check (hook.cpp) */             \
  X(uint32_t, il2cpp_method_get_flags, (const MethodInfo *, uint32_t *))                        \
  X(bool, il2cpp_method_is_instance, (const MethodInfo *))                                      \
  X(bool, il2cpp_method_is_generic, (const MethodInfo *))                                       \
  X(bool, il2cpp_type_is_byref, (const Il2CppType *))                                           \
  X(int32_t, il2cpp_class_instance_size, (Il2CppClass *))                                       \
  X(bool, il2cpp_class_is_enum, (const Il2CppClass *))                                          \
  X(const Il2CppType *, il2cpp_class_enum_basetype, (Il2CppClass *))                            \
  X(uint32_t, il2cpp_class_get_flags, (const Il2CppClass *))

namespace zomg::il2cpp::api {

#define ZOMG_DECLARE_PTR(ret, name, args) inline ret(*name) args = nullptr;
IL2CPP_REQUIRED_API(ZOMG_DECLARE_PTR)
IL2CPP_OPTIONAL_API(ZOMG_DECLARE_PTR)
#undef ZOMG_DECLARE_PTR

// Binds every export from the already-loaded libil2cpp.so. Logs each missing
// required export (LOGE) and the list of missing optional ones (LOGW).
// Returns true only if all required exports resolved.
bool resolve();

}  // namespace zomg::il2cpp::api
