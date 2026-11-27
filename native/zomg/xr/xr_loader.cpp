// JNI lookups (JavaVM, UnityPlayer.currentActivity) and the lazily loaded Khronos OpenXR loader.
#include <dlfcn.h>

#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "../log.h"
#include "xr_internal.h"

namespace zomg::xr {

Fns g_fn;

namespace {

JavaVM *g_vm = nullptr;
jclass g_unity_player = nullptr;  // global ref, captured early on the Java main thread (may stay null)

// Clears a pending Java exception. Returns true if there was one.
bool clear_exc(JNIEnv *env) {
  if (!env->ExceptionCheck()) return false;
  env->ExceptionClear();
  return true;
}

using GetCreatedVMs = jint (*)(JavaVM **, jsize, jsize *);

GetCreatedVMs find_get_created_vms() {
  // Public NDK API since API 31 (libnativehelper); libart exports it too.
  for (const char *lib : {"libnativehelper.so", "libart.so"}) {
    void *h = dlopen(lib, RTLD_NOW | RTLD_NOLOAD);
    if (h == nullptr) h = dlopen(lib, RTLD_NOW);
    if (h == nullptr) continue;
    if (auto f = reinterpret_cast<GetCreatedVMs>(dlsym(h, "JNI_GetCreatedJavaVMs"))) return f;
  }
  return reinterpret_cast<GetCreatedVMs>(dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs"));
}

// Fallback for when the early FindClass failed: load UnityPlayer through the Application's class loader
// (FindClass on a natively attached thread only sees the boot class path).
jclass unity_player_via_app_loader(JNIEnv *env) {
  jclass at = env->FindClass("android/app/ActivityThread");
  if (clear_exc(env) || at == nullptr) return nullptr;
  jmethodID cur = env->GetStaticMethodID(at, "currentApplication", "()Landroid/app/Application;");
  if (clear_exc(env) || cur == nullptr) return nullptr;
  jobject app = env->CallStaticObjectMethod(at, cur);
  if (clear_exc(env) || app == nullptr) return nullptr;
  jclass ctx = env->FindClass("android/content/Context");
  jmethodID gcl = ctx ? env->GetMethodID(ctx, "getClassLoader", "()Ljava/lang/ClassLoader;") : nullptr;
  if (clear_exc(env) || gcl == nullptr) return nullptr;
  jobject loader = env->CallObjectMethod(app, gcl);
  if (clear_exc(env) || loader == nullptr) return nullptr;
  jclass clc = env->FindClass("java/lang/ClassLoader");
  jmethodID load = clc ? env->GetMethodID(clc, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;") : nullptr;
  if (clear_exc(env) || load == nullptr) return nullptr;
  jstring name = env->NewStringUTF("com.unity3d.player.UnityPlayer");
  if (clear_exc(env) || name == nullptr) return nullptr;
  auto k = static_cast<jclass>(env->CallObjectMethod(loader, load, name));
  if (clear_exc(env)) return nullptr;
  return k;  // local ref
}

}  // namespace

bool capture_jni_early() {
  GetCreatedVMs get_vms = find_get_created_vms();
  if (get_vms == nullptr) {
    LOGW("xr: JNI_GetCreatedJavaVMs not found");
    return false;
  }
  JavaVM *vm = nullptr;
  jsize n = 0;
  if (get_vms(&vm, 1, &n) != JNI_OK || n < 1 || vm == nullptr) {
    LOGW("xr: no JavaVM (JNI_GetCreatedJavaVMs n=%d)", static_cast<int>(n));
    return false;
  }
  g_vm = vm;
  JNIEnv *env = nullptr;
  if (vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK || env == nullptr) {
    LOGW("xr: constructor thread has no JNIEnv; UnityPlayer is looked up later");
    return true;
  }
  // We run inside the proxy's JNI_OnLoad, so FindClass uses the class loader of the app's native library.
  jclass k = env->FindClass("com/unity3d/player/UnityPlayer");
  if (clear_exc(env) || k == nullptr) {
    LOGW("xr: FindClass(UnityPlayer) failed early; will try the Application class loader later");
    return true;
  }
  g_unity_player = static_cast<jclass>(env->NewGlobalRef(k));
  env->DeleteLocalRef(k);
  LOGD("xr: captured JavaVM %p and UnityPlayer class", static_cast<void *>(vm));
  return true;
}

JavaVM *java_vm() { return g_vm; }
jclass unity_player_class() { return g_unity_player; }

jobject activity_global_ref(JNIEnv *env) {
  if (env == nullptr) return nullptr;
  // Called in a poll loop: keep every local ref in a frame that is popped on return.
  if (env->PushLocalFrame(32) != JNI_OK) {
    clear_exc(env);
    return nullptr;
  }
  jobject result = nullptr;
  do {
    if (g_unity_player == nullptr) {
      jclass k = unity_player_via_app_loader(env);
      if (k == nullptr) break;
      g_unity_player = static_cast<jclass>(env->NewGlobalRef(k));
      LOGI("xr: UnityPlayer class found through the Application class loader");
    }
    jfieldID f = env->GetStaticFieldID(g_unity_player, "currentActivity", "Landroid/app/Activity;");
    if (clear_exc(env) || f == nullptr) {
      LOGW("xr: UnityPlayer.currentActivity field not found");
      break;
    }
    jobject a = env->GetStaticObjectField(g_unity_player, f);
    if (clear_exc(env) || a == nullptr) break;
    result = env->NewGlobalRef(a);
  } while (false);
  env->PopLocalFrame(nullptr);
  return result;
}

bool load_and_init_loader(JavaVM *vm, jobject activity, char *why, size_t why_len) {
  // Lazily, from the app's native lib dir (the M2.1 --immersive split ships it). Never DT_NEEDED, so a
  // build without the loader still starts.
  void *h = dlopen("libopenxr_loader.so", RTLD_NOW | RTLD_LOCAL);
  if (h == nullptr) {
    const char *e = dlerror();
    snprintf(why, why_len, "dlopen libopenxr_loader.so: %s (was the APK patched with --immersive?)", e ? e : "?");
    return false;
  }
  g_fn.xrGetInstanceProcAddr = reinterpret_cast<PFN_xrGetInstanceProcAddr>(dlsym(h, "xrGetInstanceProcAddr"));
  if (g_fn.xrGetInstanceProcAddr == nullptr) {
    snprintf(why, why_len, "libopenxr_loader.so has no xrGetInstanceProcAddr");
    return false;
  }
  auto gipa = [](const char *name, PFN_xrVoidFunction *out) {
    return g_fn.xrGetInstanceProcAddr(XR_NULL_HANDLE, name, out);
  };
  XrResult r = gipa("xrInitializeLoaderKHR", reinterpret_cast<PFN_xrVoidFunction *>(&g_fn.xrInitializeLoaderKHR));
  if (XR_FAILED(r) || g_fn.xrInitializeLoaderKHR == nullptr) {
    snprintf(why, why_len, "xrGetInstanceProcAddr(xrInitializeLoaderKHR) = %d", r);
    return false;
  }
  XrLoaderInitInfoAndroidKHR li{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
  li.applicationVM = vm;
  li.applicationContext = activity;
  r = g_fn.xrInitializeLoaderKHR(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR *>(&li));
  if (XR_FAILED(r)) {
    snprintf(why, why_len, "xrInitializeLoaderKHR = %d", r);
    return false;
  }
#define ZOMG_XR_RESOLVE_GLOBAL(name)                                                          \
  r = gipa(#name, reinterpret_cast<PFN_xrVoidFunction *>(&g_fn.name));                        \
  if (XR_FAILED(r) || g_fn.name == nullptr) {                                                 \
    snprintf(why, why_len, "xrGetInstanceProcAddr(%s) = %d", #name, r);                       \
    return false;                                                                             \
  }
  ZOMG_XR_GLOBAL_FNS(ZOMG_XR_RESOLVE_GLOBAL)
#undef ZOMG_XR_RESOLVE_GLOBAL
  LOGD("xr: loader initialised (libopenxr_loader.so at %p)", h);
  return true;
}

bool resolve_instance_fns(XrInstance inst, char *why, size_t why_len) {
  XrResult r;
#define ZOMG_XR_RESOLVE_INST(name)                                                            \
  r = g_fn.xrGetInstanceProcAddr(inst, #name, reinterpret_cast<PFN_xrVoidFunction *>(&g_fn.name)); \
  if (XR_FAILED(r) || g_fn.name == nullptr) {                                                 \
    snprintf(why, why_len, "xrGetInstanceProcAddr(%s) = %d", #name, r);                       \
    return false;                                                                             \
  }
  ZOMG_XR_INSTANCE_FNS(ZOMG_XR_RESOLVE_INST)
#undef ZOMG_XR_RESOLVE_INST
#define ZOMG_XR_RESOLVE_OPT(name)                                                             \
  if (XR_FAILED(g_fn.xrGetInstanceProcAddr(inst, #name, reinterpret_cast<PFN_xrVoidFunction *>(&g_fn.name)))) \
    g_fn.name = nullptr;
  ZOMG_XR_OPTIONAL_FNS(ZOMG_XR_RESOLVE_OPT)
#undef ZOMG_XR_RESOLVE_OPT
  return true;
}

const char *res_str(XrInstance inst, XrResult r) {
  thread_local char buf[XR_MAX_RESULT_STRING_SIZE + 16];
  if (inst != XR_NULL_HANDLE && g_fn.xrResultToString != nullptr) {
    char s[XR_MAX_RESULT_STRING_SIZE] = {};
    if (XR_SUCCEEDED(g_fn.xrResultToString(inst, r, s))) {
      snprintf(buf, sizeof buf, "%s", s);
      return buf;
    }
  }
  snprintf(buf, sizeof buf, "XrResult(%d)", r);
  return buf;
}

}  // namespace zomg::xr
