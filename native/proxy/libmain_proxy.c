// Stand-in for Unity's libmain.so. Unity's Java side calls System.loadLibrary("main");
// we load our mod library first, then hand off to the game's original libmain
// (renamed to libmain_orig.so by the patcher) so startup continues unchanged.
#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>

#define TAG "zomg-proxy"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

typedef jint (*jni_onload_t)(JavaVM *, void *);

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved) {
  LOGI("proxy JNI_OnLoad");

  // A missing or broken mod must never stop the game from starting.
  if (dlopen("libzomg.so", RTLD_NOW) == NULL) {
    LOGE("failed to load libzomg.so: %s", dlerror());
  }

  void *orig = dlopen("libmain_orig.so", RTLD_NOW);
  if (orig == NULL) {
    LOGE("failed to load libmain_orig.so: %s", dlerror());
    return JNI_ERR;
  }
  jni_onload_t orig_onload = (jni_onload_t)dlsym(orig, "JNI_OnLoad");
  if (orig_onload == NULL) {
    LOGE("libmain_orig.so has no JNI_OnLoad");
    return JNI_VERSION_1_6;
  }
  return orig_onload(vm, reserved);
}
