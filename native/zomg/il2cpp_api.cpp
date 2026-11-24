#include "il2cpp_api.h"

#include <dlfcn.h>

#include "log.h"

namespace zomg::il2cpp::api {

bool resolve() {
  void *h = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD);
  if (h == nullptr) {
    const char *e = dlerror();
    LOGE("libil2cpp.so not loaded: %s", e ? e : "?");
    return false;
  }
  bool ok = true;
#define ZOMG_RESOLVE_REQ(ret, name, args)                                \
  name = reinterpret_cast<ret(*) args>(dlsym(h, #name));                 \
  if (name == nullptr) {                                                 \
    LOGE("missing required IL2CPP export %s", #name);                    \
    ok = false;                                                          \
  }
  IL2CPP_REQUIRED_API(ZOMG_RESOLVE_REQ)
#undef ZOMG_RESOLVE_REQ

  int missing = 0, total = 0;
#define ZOMG_RESOLVE_OPT(ret, name, args)                                \
  name = reinterpret_cast<ret(*) args>(dlsym(h, #name));                 \
  total++;                                                               \
  if (name == nullptr) {                                                 \
    LOGW("optional IL2CPP export missing: %s", #name);                   \
    missing++;                                                           \
  }
  IL2CPP_OPTIONAL_API(ZOMG_RESOLVE_OPT)
#undef ZOMG_RESOLVE_OPT
  LOGI("IL2CPP API: required %s, optional %d/%d present", ok ? "ok" : "INCOMPLETE", total - missing, total);
  dlclose(h);
  return ok;
}

}  // namespace zomg::il2cpp::api
