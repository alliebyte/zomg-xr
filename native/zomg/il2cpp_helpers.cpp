#include "il2cpp_helpers.h"

#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <utility>

#include "log.h"

namespace zomg::il2cpp {
namespace {

constexpr int kFieldAttributeStatic = kFieldAttrStatic;
// System.String layout assumption (see header).
constexpr size_t kStringLengthOffset = 0x10;
constexpr size_t kStringCharsOffset = 0x14;

// Never destroyed: hooks and detached threads may still look classes up during process exit.
struct ClassCache {
  std::mutex mutex;
  std::map<std::string, Il2CppClass *> map;
};
ClassCache &class_cache() {
  static ClassCache *c = new ClassCache();
  return *c;
}

bool image_matches(const Il2CppImage *img, const char *want) {
  const char *n = api::il2cpp_image_get_name(img);
  if (n == nullptr) return false;
  if (std::strcmp(n, want) == 0) return true;
  size_t len = std::strlen(n);
  // "Assembly-CSharp.dll" vs "Assembly-CSharp"
  return len > 4 && std::strcmp(n + len - 4, ".dll") == 0 && std::strlen(want) == len - 4 &&
         std::strncmp(n, want, len - 4) == 0;
}

// image_name == nullptr searches every assembly.
Il2CppClass *find_class_impl(const char *image_name, const char *ns, const char *name) {
  if (name == nullptr || api::il2cpp_domain_get == nullptr) {
    LOGE("find_class: bad arguments or API not resolved");
    return nullptr;
  }
  if (ns == nullptr) ns = "";
  std::string key = std::string(image_name ? image_name : "*") + "|" + ns + "|" + name;
  {
    ClassCache &c = class_cache();
    std::lock_guard<std::mutex> lock(c.mutex);
    auto it = c.map.find(key);
    if (it != c.map.end()) return it->second;
  }
  Il2CppDomain *domain = api::il2cpp_domain_get();
  if (domain == nullptr) {
    LOGE("find_class: il2cpp_domain_get returned null");
    return nullptr;
  }
  size_t count = 0;
  const Il2CppAssembly **assemblies = api::il2cpp_domain_get_assemblies(domain, &count);
  if (assemblies == nullptr) {
    LOGE("find_class: no assemblies");
    return nullptr;
  }
  for (size_t i = 0; i < count; i++) {
    const Il2CppImage *img = api::il2cpp_assembly_get_image(assemblies[i]);
    if (img == nullptr) continue;
    if (image_name != nullptr && !image_matches(img, image_name)) continue;
    if (Il2CppClass *k = api::il2cpp_class_from_name(img, ns, name)) {
      LOGI("found %s.%s in %s", ns, name, api::il2cpp_image_get_name(img));
      ClassCache &c = class_cache();
      std::lock_guard<std::mutex> lock(c.mutex);
      c.map[key] = k;
      return k;
    }
  }
  LOGE("class not found: %s%s%s.%s", image_name ? image_name : "", image_name ? " / " : "", ns, name);
  return nullptr;
}

}  // namespace

Il2CppClass *find_class(const char *ns, const char *name) { return find_class_impl(nullptr, ns, name); }

Il2CppClass *find_class(const char *image_name, const char *ns, const char *name) {
  if (image_name == nullptr) {
    LOGE("find_class: null image name");
    return nullptr;
  }
  return find_class_impl(image_name, ns, name);
}

const MethodInfo *find_method(Il2CppClass *klass, const char *name, int param_count) {
  if (klass == nullptr || name == nullptr) {
    LOGE("find_method: null class or name");
    return nullptr;
  }
  Il2CppClass *k = klass;
  // Bounded walk in case of a corrupt parent chain.
  for (int depth = 0; k != nullptr && depth < 32; depth++) {
    void *iter = nullptr;
    while (const MethodInfo *m = api::il2cpp_class_get_methods(k, &iter)) {
      const char *n = api::il2cpp_method_get_name(m);
      if (n == nullptr || std::strcmp(n, name) != 0) continue;
      if (param_count >= 0 && api::il2cpp_method_get_param_count(m) != static_cast<uint32_t>(param_count)) continue;
      return m;
    }
    if (api::il2cpp_class_get_parent == nullptr) break;
    k = api::il2cpp_class_get_parent(k);
  }
  LOGE("method not found: %s (params=%d)", name, param_count);
  return nullptr;
}

FieldInfo *find_field(Il2CppClass *klass, const char *name) {
  if (klass == nullptr || name == nullptr) {
    LOGE("find_field: null class or name");
    return nullptr;
  }
  if (api::il2cpp_class_get_field_from_name == nullptr) {
    LOGE("find_field: il2cpp_class_get_field_from_name not exported");
    return nullptr;
  }
  Il2CppClass *k = klass;
  for (int depth = 0; k != nullptr && depth < 32; depth++) {
    if (FieldInfo *f = api::il2cpp_class_get_field_from_name(k, name)) return f;
    if (api::il2cpp_class_get_parent == nullptr) break;
    k = api::il2cpp_class_get_parent(k);
  }
  LOGE("field not found: %s", name);
  return nullptr;
}

std::optional<size_t> field_offset(Il2CppClass *klass, const char *name) {
  FieldInfo *f = find_field(klass, name);
  if (f == nullptr) return std::nullopt;
  if (api::il2cpp_field_get_offset == nullptr) {
    LOGE("field_offset: il2cpp_field_get_offset not exported");
    return std::nullopt;
  }
  if (api::il2cpp_field_get_flags == nullptr) {
    LOGE("field_offset: il2cpp_field_get_flags not exported, cannot rule out a static field");
    return std::nullopt;
  }
  if ((api::il2cpp_field_get_flags(f) & kFieldAttributeStatic) != 0) {
    LOGE("field_offset: %s is static", name);
    return std::nullopt;
  }
  return api::il2cpp_field_get_offset(f);
}

bool is_static(FieldInfo *field) {
  if (field == nullptr || api::il2cpp_field_get_flags == nullptr) return false;
  return (api::il2cpp_field_get_flags(field) & kFieldAttrStatic) != 0;
}

std::string type_name(const Il2CppType *t) {
  if (t == nullptr || api::il2cpp_type_get_name == nullptr) return "?";
  char *n = api::il2cpp_type_get_name(t);
  if (n == nullptr) return "?";
  std::string out = n;
  if (api::il2cpp_free != nullptr) api::il2cpp_free(n);  // otherwise leaked: no safe way to free it
  return out;
}

void *method_ptr(const MethodInfo *m) {
  if (m == nullptr) return nullptr;
  return *reinterpret_cast<void *const *>(m);  // MethodInfo::methodPointer is the first field
}

namespace detail {

bool check_obj(const void *obj, size_t offset, const char *what) {
  if (obj == nullptr) {
    LOGE("%s: null object (offset 0x%zx)", what, offset);
    return false;
  }
  return true;
}

// Size in bytes of a static field's storage, or nullopt (fail closed).
// Primitives and reference kinds are sized from the Il2CppTypeEnum; value types and generic
// instances go through il2cpp_class_from_type + il2cpp_class_is_valuetype +
// il2cpp_class_value_size. If il2cpp_class_value_size (or the other two) is missing, structs
// cannot be sized, so those fields are refused rather than guessed.
static std::optional<size_t> field_value_size(FieldInfo *field) {
  if (api::il2cpp_field_get_type == nullptr) {
    LOGE("static field access: il2cpp_field_get_type not exported, cannot check field size");
    return std::nullopt;
  }
  const Il2CppType *type = api::il2cpp_field_get_type(field);
  if (type == nullptr) {
    LOGE("static field access: field has no type");
    return std::nullopt;
  }
  switch (api::il2cpp_type_get_type(type)) {
    case 0x02: case 0x04: case 0x05:  // bool, i1, u1
      return 1;
    case 0x03: case 0x06: case 0x07:  // char, i2, u2
      return 2;
    case 0x08: case 0x09: case 0x0c:  // i4, u4, r4
      return 4;
    case 0x0a: case 0x0b: case 0x0d:  // i8, u8, r8
      return 8;
    case 0x0e: case 0x0f: case 0x10: case 0x12: case 0x14:  // string, ptr, byref, class, array
    case 0x18: case 0x19: case 0x1b: case 0x1c: case 0x1d:  // i, u, fnptr, object, szarray
      return sizeof(void *);
    case 0x11: case 0x15: {  // valuetype (incl. enums), generic instance
      if (api::il2cpp_class_from_type == nullptr || api::il2cpp_class_is_valuetype == nullptr) {
        LOGE("static field access: il2cpp_class_from_type/is_valuetype not exported, cannot size struct field");
        return std::nullopt;
      }
      Il2CppClass *k = api::il2cpp_class_from_type(type);
      if (k == nullptr) {
        LOGE("static field access: il2cpp_class_from_type returned null");
        return std::nullopt;
      }
      if (!api::il2cpp_class_is_valuetype(k)) return sizeof(void *);  // generic reference type
      if (api::il2cpp_class_value_size == nullptr) {
        LOGE("static field access: il2cpp_class_value_size not exported, refusing struct-typed static field");
        return std::nullopt;
      }
      // Force class setup (field layout), not the static constructor, so the size is valid:
      // iterating the fields once makes IL2CPP set the class up.
      if (api::il2cpp_class_get_fields != nullptr) {
        void *it = nullptr;
        while (api::il2cpp_class_get_fields(k, &it) != nullptr) {
        }
      }
      uint32_t align = 0;
      int32_t sz = api::il2cpp_class_value_size(k, &align);
      if (sz <= 0) {
        LOGE("static field access: il2cpp_class_value_size returned %d", sz);
        return std::nullopt;
      }
      return static_cast<size_t>(sz);
    }
    default:
      LOGE("static field access: unsupported field type 0x%x", api::il2cpp_type_get_type(type));
      return std::nullopt;
  }
}

// All the fail-closed checks shared by static get/set.
static bool static_access_ok(FieldInfo *field, size_t size, const char *what, ClassInit init) {
  if (api::il2cpp_field_get_flags == nullptr) {
    LOGE("%s: il2cpp_field_get_flags not exported, cannot verify the field is static", what);
    return false;
  }
  if ((api::il2cpp_field_get_flags(field) & kFieldAttributeStatic) == 0) {
    LOGE("%s: field is not static", what);
    return false;
  }
  std::optional<size_t> fs = field_value_size(field);
  if (!fs) return false;
  if (*fs != size) {
    LOGE("%s: size mismatch (sizeof(T)=%zu, field=%zu)", what, size, *fs);
    return false;
  }
  if (api::il2cpp_field_get_parent == nullptr) {
    LOGE("%s: il2cpp_field_get_parent not exported, cannot check class init", what);
    return false;
  }
  Il2CppClass *k = api::il2cpp_field_get_parent(field);
  if (k == nullptr) {
    LOGE("%s: il2cpp_field_get_parent returned null", what);
    return false;
  }
  if (init == ClassInit::Force) {
    if (api::il2cpp_runtime_class_init == nullptr) {
      LOGE("%s: il2cpp_runtime_class_init not exported, cannot force class init", what);
      return false;
    }
    try {
      api::il2cpp_runtime_class_init(k);
    } catch (...) {
      LOGE("%s: exception during class init", what);
      return false;
    }
    return true;
  }
  if (api::il2cpp_class_is_inited == nullptr) {
    LOGE("%s: il2cpp_class_is_inited not exported, failing closed (class init not checked)", what);
    return false;
  }
  if (!api::il2cpp_class_is_inited(k)) {
    LOGW("%s: class not initialised, not touching the static field (ClassInit::IfInited)", what);
    return false;
  }
  return true;
}

bool static_get_raw(FieldInfo *field, void *out, size_t size, ClassInit init) {
  if (field == nullptr || out == nullptr) {
    LOGE("static_get: null field or out");
    return false;
  }
  if (api::il2cpp_field_static_get_value == nullptr) {
    LOGE("static_get: il2cpp_field_static_get_value not exported");
    return false;
  }
  if (!static_access_ok(field, size, "static_get", init)) return false;
  api::il2cpp_field_static_get_value(field, out);
  return true;
}

bool static_set_raw(FieldInfo *field, void *in, size_t size, ClassInit init) {
  if (field == nullptr || in == nullptr) {
    LOGE("static_set: null field or value");
    return false;
  }
  if (api::il2cpp_field_static_set_value == nullptr) {
    LOGE("static_set: il2cpp_field_static_set_value not exported");
    return false;
  }
  if (api::il2cpp_field_get_flags != nullptr) {
    int fl = api::il2cpp_field_get_flags(field);
    if ((fl & kFieldAttrLiteral) != 0) {
      LOGE("static_set: field is a literal (const), refusing");
      return false;
    }
    if ((fl & kFieldAttrInitOnly) != 0) {
      LOGW("static_set: field is init-only (static readonly), refusing");
      return false;
    }
  }
  if (!static_access_ok(field, size, "static_set", init)) return false;
  api::il2cpp_field_static_set_value(field, in);
  return true;
}

}  // namespace detail

bool write_ref_field(Il2CppObject *obj, size_t offset, void *value) {
  if (!detail::check_obj(obj, offset, "write_ref_field")) return false;
  if (api::il2cpp_gc_wbarrier_set_field == nullptr) {
    LOGE("write_ref_field: il2cpp_gc_wbarrier_set_field not exported");
    return false;
  }
  api::il2cpp_gc_wbarrier_set_field(obj, reinterpret_cast<void **>(reinterpret_cast<char *>(obj) + offset), value);
  return true;
}

std::string to_utf8(Il2CppString *s) {
  if (s == nullptr) return std::string();
  int32_t len;
  const uint16_t *chars;
  if (api::il2cpp_string_length != nullptr && api::il2cpp_string_chars != nullptr) {
    len = api::il2cpp_string_length(s);
    chars = api::il2cpp_string_chars(s);
  } else {
    const char *base = reinterpret_cast<const char *>(s);
    std::memcpy(&len, base + kStringLengthOffset, sizeof len);
    chars = reinterpret_cast<const uint16_t *>(base + kStringCharsOffset);
  }
  if (len < 0 || len > (1 << 26) || chars == nullptr) {
    LOGE("to_utf8: implausible string (len=%d)", len);
    return std::string();
  }
  std::string out;
  out.reserve(static_cast<size_t>(len));
  for (int32_t i = 0; i < len; i++) {
    uint32_t c = chars[i];
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < len && chars[i + 1] >= 0xDC00 && chars[i + 1] <= 0xDFFF) {
      c = 0x10000 + ((c - 0xD800) << 10) + (chars[i + 1] - 0xDC00);
      i++;
    } else if (c >= 0xD800 && c <= 0xDFFF) {
      c = 0xFFFD;  // lone surrogate
    }
    if (c < 0x80) {
      out += static_cast<char>(c);
    } else if (c < 0x800) {
      out += static_cast<char>(0xC0 | (c >> 6));
      out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
      out += static_cast<char>(0xE0 | (c >> 12));
      out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
      out += static_cast<char>(0xF0 | (c >> 18));
      out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (c & 0x3F));
    }
  }
  return out;
}

Il2CppString *new_string(const char *utf8) {
  if (utf8 == nullptr) {
    LOGE("new_string: null input");
    return nullptr;
  }
  if (api::il2cpp_string_new == nullptr) {
    LOGE("new_string: il2cpp_string_new not exported");
    return nullptr;
  }
  Il2CppString *s = api::il2cpp_string_new(utf8);
  if (s == nullptr) LOGE("new_string: il2cpp_string_new returned null");
  return s;
}

bool attach_current_thread(Il2CppThread **attached_out) {
  if (attached_out != nullptr) *attached_out = nullptr;
  const bool can_tell = api::il2cpp_thread_current != nullptr;
  if (can_tell && api::il2cpp_thread_current() != nullptr) return true;
  if (api::il2cpp_thread_attach == nullptr || api::il2cpp_domain_get == nullptr) {
    LOGE("attach_current_thread: il2cpp_thread_attach not exported");
    return false;
  }
  Il2CppDomain *d = api::il2cpp_domain_get();
  Il2CppThread *t = d ? api::il2cpp_thread_attach(d) : nullptr;
  if (t == nullptr) {
    LOGE("attach_current_thread: attach failed");
    return false;
  }
  // Without il2cpp_thread_current we can't know whether this thread was already attached,
  // so never claim ownership (and never detach).
  if (!can_tell) {
    LOGW("attach_current_thread: attached but il2cpp_thread_current is missing, cannot detach later");
  } else if (attached_out != nullptr) {
    *attached_out = t;
  }
  return true;
}

ScopedAttach::~ScopedAttach() {
  if (thread_ == nullptr) return;
  if (api::il2cpp_thread_detach == nullptr) {
    LOGW("ScopedAttach: il2cpp_thread_detach not exported, leaving thread attached");
    return;
  }
  try {
    api::il2cpp_thread_detach(thread_);
  } catch (...) {
    LOGE("ScopedAttach: exception in il2cpp_thread_detach");
  }
}

bool invoke(const MethodInfo *m, void *obj, void **args, Il2CppObject **ret) {
  if (ret != nullptr) *ret = nullptr;
  if (m == nullptr) {
    LOGE("invoke: null MethodInfo");
    return false;
  }
  if (api::il2cpp_runtime_invoke == nullptr) {
    LOGE("invoke: il2cpp_runtime_invoke not exported");
    return false;
  }
  Il2CppException *exc = nullptr;
  Il2CppObject *r = api::il2cpp_runtime_invoke(m, obj, args, &exc);
  if (exc != nullptr) {
    const char *mn = api::il2cpp_method_get_name(m);
    char buf[512] = {};
    if (api::il2cpp_format_exception != nullptr) {
      api::il2cpp_format_exception(exc, buf, sizeof buf - 1);
    } else if (api::il2cpp_object_get_class != nullptr && api::il2cpp_class_get_name != nullptr) {
      Il2CppClass *k = api::il2cpp_object_get_class(reinterpret_cast<Il2CppObject *>(exc));
      const char *kn = k ? api::il2cpp_class_get_name(k) : nullptr;
      snprintf(buf, sizeof buf, "%s", kn ? kn : "?");
    }
    LOGE("invoke: managed exception in %s: %s", mn ? mn : "?", buf);
    return false;
  }
  if (ret != nullptr) *ret = r;
  return true;
}

}  // namespace zomg::il2cpp
