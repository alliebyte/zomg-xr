// Route A needs Unity on GLES3, but BTD6 starts on Vulkan unless the launch intent carries
// `-e unity -force-gles`. libunity reads that "unity" String extra itself over JNI after its JNI_OnLoad (which
// runs after ours), so we add the flag to the launching Intent first.
//   Primary:  UnityPlayer.currentActivity -> getIntent() -> putExtra("unity", old + " -force-gles").
//   Fallback: if currentActivity is still null, swap this thread's JNIEnv function table for a copy whose
//             RegisterNatives wraps UnityPlayer.initJni(Context,int,String)V; the wrapper patches the
//             Intent of the Context (an Activity) before calling the real initJni. No libunity offsets.
// Gate: runs in route A (debug.zomg.xr=a) unless debug.zomg.forcegles=0. Every failure logs and continues.
#include <sys/system_properties.h>

#include <cstring>
#include <string>

#include "../log.h"
#include "xr_internal.h"

namespace zomg::xr {
namespace {

bool g_done = false;  // the Intent was patched (or already had a graphics flag)

bool clear_exc(JNIEnv *env) {
  if (!env->ExceptionCheck()) return false;
  env->ExceptionClear();
  return true;
}

std::string jstr(JNIEnv *env, jstring s) {
  std::string out;
  if (s == nullptr) return out;
  const char *c = env->GetStringUTFChars(s, nullptr);
  if (c != nullptr) {
    out = c;
    env->ReleaseStringUTFChars(s, c);
  }
  clear_exc(env);
  return out;
}

// Appends -force-gles to the "unity" extra of activity's Intent. Returns true if the Intent now selects a
// graphics API (patched or user-supplied). Logs once on success.
bool patch_intent(JNIEnv *env, jobject activity, const char *via) {
  if (g_done) return true;
  if (env->PushLocalFrame(16) != JNI_OK) {
    clear_exc(env);
    return false;
  }
  bool ok = false;
  do {
    jclass ak = env->GetObjectClass(activity);
    jmethodID gi = ak ? env->GetMethodID(ak, "getIntent", "()Landroid/content/Intent;") : nullptr;
    if (clear_exc(env) || gi == nullptr) {
      LOGW("zomg: forcegles: getIntent not found (via %s)", via);
      break;
    }
    jobject intent = env->CallObjectMethod(activity, gi);
    if (clear_exc(env) || intent == nullptr) {
      LOGW("zomg: forcegles: getIntent() returned null (via %s)", via);
      break;
    }
    jclass ik = env->GetObjectClass(intent);
    jmethodID get = ik ? env->GetMethodID(ik, "getStringExtra", "(Ljava/lang/String;)Ljava/lang/String;") : nullptr;
    jmethodID put =
        ik ? env->GetMethodID(ik, "putExtra", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;")
           : nullptr;
    if (clear_exc(env) || get == nullptr || put == nullptr) {
      LOGW("zomg: forcegles: Intent.getStringExtra/putExtra not found (via %s)", via);
      break;
    }
    jstring key = env->NewStringUTF("unity");
    if (clear_exc(env) || key == nullptr) break;
    auto old_j = static_cast<jstring>(env->CallObjectMethod(intent, get, key));
    if (clear_exc(env)) {
      LOGW("zomg: forcegles: getStringExtra threw (via %s)", via);
      break;
    }
    std::string old = jstr(env, old_j);
    if (old.find("-force-gles") != std::string::npos || old.find("-force-vulkan") != std::string::npos) {
      LOGI("zomg: forcegles: via %s: extra already selects a graphics API, left as is: '%s'", via, old.c_str());
      g_done = ok = true;
      break;
    }
    std::string nu = old.empty() ? "-force-gles" : old + " -force-gles";
    jstring nu_j = env->NewStringUTF(nu.c_str());
    if (clear_exc(env) || nu_j == nullptr) break;
    env->CallObjectMethod(intent, put, key, nu_j);
    if (clear_exc(env)) {
      LOGW("zomg: forcegles: putExtra threw (via %s)", via);
      break;
    }
    LOGI("zomg: forcegles: via %s: old extra '%s' -> new extra '%s'", via, old.c_str(), nu.c_str());
    g_done = ok = true;
  } while (false);
  env->PopLocalFrame(nullptr);
  return ok;
}

// ---- Fallback: wrap RegisterNatives on this thread's JNIEnv.
using RegisterNativesFn = jint (*)(JNIEnv *, jclass, const JNINativeMethod *, jint);
using InitJniFn = void (*)(JNIEnv *, jobject, jobject, jint, jstring);

JNINativeInterface g_table_copy;
const JNINativeInterface *g_table_orig = nullptr;
JNIEnv *g_patched_env = nullptr;
RegisterNativesFn g_orig_register = nullptr;
InitJniFn g_orig_init_jni = nullptr;

void wrapped_init_jni(JNIEnv *env, jobject thiz, jobject ctx, jint a, jstring s) {
  if (env != nullptr && ctx != nullptr && !g_done) {
    jclass act = env->FindClass("android/app/Activity");
    if (!clear_exc(env) && act != nullptr && env->IsInstanceOf(ctx, act)) {
      patch_intent(env, ctx, "initJni context");
    } else {
      LOGW("zomg: forcegles: initJni context is not an Activity; Unity stays on its default API");
    }
  }
  if (g_orig_init_jni != nullptr) g_orig_init_jni(env, thiz, ctx, a, s);
}

jint wrapped_register_natives(JNIEnv *env, jclass clazz, const JNINativeMethod *methods, jint n) {
  // Copy the table so the one Unity registers stays alive and we can swap in our initJni.
  JNINativeMethod local[64];
  const JNINativeMethod *use = methods;
  if (methods != nullptr && n > 0 && n <= 64) {
    memcpy(local, methods, sizeof(JNINativeMethod) * static_cast<size_t>(n));
    for (jint i = 0; i < n; i++) {
      if (local[i].name != nullptr && local[i].signature != nullptr && strcmp(local[i].name, "initJni") == 0 &&
          strcmp(local[i].signature, "(Landroid/content/Context;ILjava/lang/String;)V") == 0 &&
          local[i].fnPtr != nullptr && g_orig_init_jni == nullptr) {
        g_orig_init_jni = reinterpret_cast<InitJniFn>(local[i].fnPtr);
        local[i].fnPtr = reinterpret_cast<void *>(&wrapped_init_jni);
        LOGI("zomg: forcegles: wrapped UnityPlayer.initJni registration");
      }
    }
    use = local;
  }
  jint r = g_orig_register(env, clazz, use, n);
  if (g_orig_init_jni != nullptr && g_patched_env != nullptr) {
    // Done: put the original function table back.
    g_patched_env->functions = g_table_orig;
    g_patched_env = nullptr;
  }
  return r;
}

void install_fallback(JNIEnv *env) {
  g_table_orig = env->functions;
  if (g_table_orig == nullptr || g_table_orig->RegisterNatives == nullptr) {
    LOGW("zomg: forcegles: fallback unavailable (no RegisterNatives in JNIEnv table)");
    return;
  }
  g_table_copy = *g_table_orig;
  g_orig_register = g_table_orig->RegisterNatives;
  g_table_copy.RegisterNatives = &wrapped_register_natives;
  g_patched_env = env;
  env->functions = &g_table_copy;
  LOGI("zomg: forcegles: currentActivity is null; fallback armed (RegisterNatives wrapper -> initJni context)");
}

}  // namespace

void force_gles_early() {
  char v[PROP_VALUE_MAX] = {};
  __system_property_get("debug.zomg.forcegles", v);
  if (strcmp(v, "0") == 0) {
    LOGI("zomg: forcegles: disabled (debug.zomg.forcegles=0)");
    return;
  }
  JavaVM *vm = java_vm();
  JNIEnv *env = nullptr;
  if (vm == nullptr || vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK || env == nullptr) {
    LOGW("zomg: forcegles: no JNIEnv on this thread; Unity stays on its default API");
    return;
  }
  jclass k = unity_player_class();
  if (k == nullptr) {
    LOGW("zomg: forcegles: UnityPlayer class not captured; trying fallback");
    install_fallback(env);
    return;
  }
  jobject activity = nullptr;
  jfieldID f = env->GetStaticFieldID(k, "currentActivity", "Landroid/app/Activity;");
  if (clear_exc(env) || f == nullptr) {
    LOGW("zomg: forcegles: UnityPlayer.currentActivity field not found; trying fallback");
  } else {
    activity = env->GetStaticObjectField(k, f);
    clear_exc(env);
  }
  LOGI("zomg: forcegles: currentActivity %s", activity != nullptr ? "non-null" : "null");
  if (activity != nullptr) {
    bool ok = patch_intent(env, activity, "currentActivity");
    env->DeleteLocalRef(activity);
    if (ok) return;
    LOGW("zomg: forcegles: primary path failed; trying fallback");
  }
  install_fallback(env);
}

}  // namespace zomg::xr
