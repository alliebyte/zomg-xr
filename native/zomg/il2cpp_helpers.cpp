#include "il2cpp_helpers.h"

#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <utility>

#include "log.h"

namespace zomg::il2cpp {
namespace {

constexpr int kFieldAttributeStatic = 0x10;
// System.String layout assumption (see header).
constexpr size_t kStringLengthOffset = 0x10;
constexpr size_t kStringCharsOffset = 0x14;

std::mutex g_cache_mutex;
std::map<std::string, Il2CppClass *> g_class_cache;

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
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    auto it = g_class_cache.find(key);
    if (it != g_class_cache.end()) return it->second;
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
      std::lock_guard<std::mutex> lock(g_cache_mutex);
      g_class_cache[key] = k;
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
  if (api::il2cpp_field_get_flags != nullptr && (api::il2cpp_field_get_flags(f) & kFieldAttributeStatic) != 0) {
    LOGE("field_offset: %s is static", name);
    return std::nullopt;
  }
  return api::il2cpp_field_get_offset(f);
}

void *method_ptr(const MethodInfo *m) {
  if (m == nullptr) {
    LOGE("method_ptr: null MethodInfo");
    return nullptr;
  }
  void *p = *reinterpret_cast<void *const *>(m);  // MethodInfo::methodPointer is the first field
  if (p == nullptr) LOGE("method_ptr: %s has no native pointer (abstract/generic?)", api::il2cpp_method_get_name(m));
  return p;
}

namespace detail {

bool check_obj(const void *obj, size_t offset, const char *what) {
  if (obj == nullptr) {
    LOGE("%s: null object (offset 0x%zx)", what, offset);
    return false;
  }
  return true;
}

static void ensure_class_init(FieldInfo *field) {
  if (api::il2cpp_field_get_parent != nullptr && api::il2cpp_runtime_class_init != nullptr) {
    if (Il2CppClass *k = api::il2cpp_field_get_parent(field)) api::il2cpp_runtime_class_init(k);
  } else {
    LOGW("static field access: cannot force class init (il2cpp_field_get_parent/il2cpp_runtime_class_init missing)");
  }
}

bool static_get_raw(FieldInfo *field, void *out) {
  if (field == nullptr || out == nullptr) {
    LOGE("static_get: null field or out");
    return false;
  }
  if (api::il2cpp_field_static_get_value == nullptr) {
    LOGE("static_get: il2cpp_field_static_get_value not exported");
    return false;
  }
  ensure_class_init(field);
  api::il2cpp_field_static_get_value(field, out);
  return true;
}

bool static_set_raw(FieldInfo *field, void *in) {
  if (field == nullptr || in == nullptr) {
    LOGE("static_set: null field or value");
    return false;
  }
  if (api::il2cpp_field_static_set_value == nullptr) {
    LOGE("static_set: il2cpp_field_static_set_value not exported");
    return false;
  }
  ensure_class_init(field);
  api::il2cpp_field_static_set_value(field, in);
  return true;
}

}  // namespace detail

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

bool attach_current_thread() {
  if (api::il2cpp_thread_current != nullptr && api::il2cpp_thread_current() != nullptr) return true;
  if (api::il2cpp_thread_attach == nullptr || api::il2cpp_domain_get == nullptr) {
    LOGE("attach_current_thread: il2cpp_thread_attach not exported");
    return false;
  }
  Il2CppDomain *d = api::il2cpp_domain_get();
  if (d == nullptr || api::il2cpp_thread_attach(d) == nullptr) {
    LOGE("attach_current_thread: attach failed");
    return false;
  }
  return true;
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
