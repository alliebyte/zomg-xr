// Stand-in for Unity's libmain.so. Unity's Java side calls System.loadLibrary("main");
// we load our mod library first, then hand off to the game's original libmain
// (renamed to libmain_orig.so by the patcher) so startup continues unchanged.
#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>

#if ZOMG_DEV_HOTLOAD
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>
#endif

#define TAG "zomg-proxy"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

typedef jint (*jni_onload_t)(JavaVM *, void *);

#if ZOMG_DEV_HOTLOAD
// Dev only (ZOMG_DEV_HOTLOAD, compiled out of player builds). With the system property
// debug.zomg.hotload=1, load libzomg.so from the app's external files dir instead of the APK.
// dlopen from external storage fails (noexec), so the file is copied into the app's private
// storage first. Returns the dlopen handle, or NULL on any failure (caller falls back).
static void *hotload_zomg(void) {
  char prop[PROP_VALUE_MAX] = {0};
  __system_property_get("debug.zomg.hotload", prop);
  if (strcmp(prop, "1") != 0) return NULL;

  char pkg[128] = {0};
  int cfd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
  ssize_t n = cfd >= 0 ? read(cfd, pkg, sizeof(pkg) - 1) : -1;
  if (cfd >= 0) close(cfd);
  if (n <= 0 || pkg[0] == '\0' || strchr(pkg, '/') != NULL || strchr(pkg, ':') != NULL) {
    LOGW("hotload: cannot determine package from /proc/self/cmdline; using bundled libzomg.so");
    return NULL;
  }

  char src[512], dir[512], dst[512], tmp[528];
  snprintf(src, sizeof src, "/sdcard/Android/data/%s/files/zomg/libzomg.so", pkg);
  snprintf(dir, sizeof dir, "/data/data/%s/files/zomg", pkg);
  snprintf(dst, sizeof dst, "%s/libzomg.so", dir);
  snprintf(tmp, sizeof tmp, "%s.tmp", dst);

  struct stat st;
  if (stat(src, &st) != 0) {
    LOGW("hotload: %s: %s; using bundled libzomg.so", src, strerror(errno));
    return NULL;
  }
  LOGI("hotload: source %s size=%lld mtime=%lld", src, (long long)st.st_size, (long long)st.st_mtime);

  // Parent (files/) exists for any app; create zomg/ under it.
  char parent[512];
  snprintf(parent, sizeof parent, "/data/data/%s/files", pkg);
  mkdir(parent, 0771);
  if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
    LOGW("hotload: mkdir %s: %s; using bundled libzomg.so", dir, strerror(errno));
    return NULL;
  }

  int in = open(src, O_RDONLY | O_CLOEXEC);
  if (in < 0) {
    LOGW("hotload: open %s: %s; using bundled libzomg.so", src, strerror(errno));
    return NULL;
  }
  unlink(tmp);
  int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0700);
  if (out < 0) {
    LOGW("hotload: create %s: %s; using bundled libzomg.so", tmp, strerror(errno));
    close(in);
    return NULL;
  }
  char buf[65536];
  long long total = 0;
  int ok = 1;
  for (;;) {
    ssize_t r = read(in, buf, sizeof buf);
    if (r < 0) { if (errno == EINTR) continue; ok = 0; break; }
    if (r == 0) break;
    for (ssize_t off = 0; off < r;) {
      ssize_t w = write(out, buf + off, (size_t)(r - off));
      if (w < 0) { if (errno == EINTR) continue; ok = 0; break; }
      off += w;
    }
    if (!ok) break;
    total += r;
  }
  int copy_errno = errno;
  close(in);
  if (close(out) != 0 && ok) { ok = 0; copy_errno = errno; }
  if (!ok || total != (long long)st.st_size || rename(tmp, dst) != 0) {
    LOGW("hotload: copy to %s failed (copied %lld of %lld, errno=%s); using bundled libzomg.so", dst, total,
         (long long)st.st_size, strerror(copy_errno));
    unlink(tmp);
    return NULL;
  }

  // libzomg's DT_NEEDED libshadowhook.so resolves by soname from the APK lib dir; load it first so the
  // dependency is already satisfied when the copy is opened by absolute path.
  if (dlopen("libshadowhook.so", RTLD_NOW) == NULL) {
    LOGW("hotload: libshadowhook.so preload: %s (continuing)", dlerror());
  }
  void *h = dlopen(dst, RTLD_NOW);
  if (h == NULL) {
    LOGW("hotload: dlopen %s failed: %s; using bundled libzomg.so", dst, dlerror());
    return NULL;
  }
  LOGI("hotload: loaded %s (%lld bytes)", dst, total);
  return h;
}
#endif

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved) {
  LOGI("proxy JNI_OnLoad");

  // A missing or broken mod must never stop the game from starting.
  void *zomg = NULL;
#if ZOMG_DEV_HOTLOAD
  zomg = hotload_zomg();
#endif
  if (zomg == NULL) {
    zomg = dlopen("libzomg.so", RTLD_NOW);
    if (zomg == NULL) {
      LOGE("failed to load libzomg.so: %s", dlerror());
    }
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
