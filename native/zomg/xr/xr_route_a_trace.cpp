// Route A step-2 trace (M2.2, dev only): why does SubsystemDescriptorBindings::Create return 0 without calling our
// UnityPluginLoad? Runtime gate debug.zomg.xr.a.trace=1, read only in debug.zomg.xr=a (route_a_early_init);
// compiled only with ZOMG_XR_A. Without the prop every entry point returns at once: no hook, no read, no log.
// Every log line starts with "xr-a: trace:".
//
// What it does, all from the game thread (UnityMain) right before route A calls Create:
//  - finds libunity.so (dl_iterate_phdr) and checks its GNU build-id against the v57.4 one. The data offsets below
//    (two globals in .bss) are used only on a build-id match; each code offset also needs its own signature: the
//    FNV-1a 64 hash of the first n bytes there (the source holds only the hash, never libunity's bytes).
//  - hooks, with ShadowHook at their addresses, the functions on Create's plugin-load path, each only if its
//    signature hash matches (else one log line and no hook). Prototypes re-checked in the v57.4 disassembly: no
//    stack arguments, no x8 indirect result, no argument register read beyond those listed:
//      CreateSubsystem(desc) -> instance or null           +0xbdead4 (the Create icall +0x736ff0 is `b` to it)
//      FindPlugin(const char *name) -> core::string *      +0x90e848 (a map node's value: never null in v57.4)
//      LoadPlugin(name, void **handle_out, bool log_error, bool *failed_out) -> const char *
//                                                          +0x90ee54 (passes the last two on to the dlopen wrapper)
//      dlopen wrapper(path, bool log_error, bool *failed)  +0xb5d768 -> handle (dlopen(path, RTLD_NOW))
//      RegisterPlugin(handle, void *table[8]) -> void      +0x90e358 (calls table[3] = UnityPluginLoad unless the
//                                                                     handle is already in the plugin list)
//    The hooks stay installed (logging the first kLogCalls calls each, counting the rest; failed dlopens are always
//    logged): no second code patch.
//  - dumps the state Create will look at (descriptor strings, the plugin object, the subsystem manager's instances
//    and Unity's native plugin list), then after Create the same plus a one-line verdict.
// Offsets and layouts: il2cpp-scout's trace of the stripped v57.4 libunity, re-checked against its disassembly
// (docs/xr-rendering.md, "libunity plugin-load path"). Strings there are Unity core::string, NOT libc++
// std::string: 32 bytes, byte 31 is the tag; tag < 0x40: inline, data at +0, length 31 - tag; else heap, data
// pointer at +0, length at +0x10. Every pointer read goes through safe_read (process_vm_readv on ourselves, pipe
// write as the fallback): an unmapped or unreadable address reads as "unreadable", never a fault.
// Changed behaviour, only inside the Create window (between before_create and after_create, on the thread that
// calls Create): the dlopen wrapper is called with log_error forced to false, so dlerror() is still pending when it
// returns and we log it (Unity's own "Plugins: Couldn't open %s, error: %s" line is not printed then). Outside the
// window every argument passes through unchanged.
// Unity's log function (+0x13aa1ac) is never hooked or called.
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <sys/system_properties.h>
#include <sys/uio.h>
#include <unistd.h>

#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "../log.h"
#include "shadowhook.h"
#include "xr_internal.h"

namespace zomg::xr {

namespace {

// ---- libunity v57.4 (Unity 6000.3.23f1, arm64-v8a, file sha256 5164d812...43fa): build-id and file VAs.
constexpr uint8_t kBuildId[20] = {0x4d, 0x50, 0x42, 0xa2, 0xc3, 0xff, 0x9a, 0xc3, 0xdd, 0xa6,
                                  0x71, 0x82, 0xbc, 0x9a, 0x2d, 0xea, 0x1f, 0x02, 0xdb, 0x7c};
constexpr uintptr_t kOffCreateIcall = 0x736ff0;
constexpr uintptr_t kOffCreateSubsystem = 0xbdead4;
constexpr uintptr_t kOffFindPlugin = 0x90e848;
constexpr uintptr_t kOffLoadPlugin = 0x90ee54;
constexpr uintptr_t kOffDlopen = 0xb5d768;
constexpr uintptr_t kOffRegisterPlugin = 0x90e358;
constexpr uintptr_t kOffPluginList = 0x1bc0100;  // .bss: pointer to {entries, ?, size @+0x10, capacity @+0x18}
constexpr uintptr_t kOffSubsysManager = 0x1be4f00;  // .bss: pointer; instances @+0xc0 (array), count @+0xd0
constexpr size_t kPluginEntry = 0x48;  // {handle, table[8]}; table[3] (+0x20) is UnityPluginLoad
// Descriptor / plugin object fields (core::string unless noted).
constexpr uintptr_t kDescId = 0x08, kDescPlugin = 0x38 /* pointer */, kDescProviderLib = 0x70, kDescManaged = 0x98;
constexpr uintptr_t kPlugName = 0x50, kPlugLoaded = 0xd0 /* byte */, kPlugHandle = 0xd8 /* pointer */;
constexpr uint32_t kLogCalls = 24;  // per hook

// FNV-1a 64 (offset basis 0xcbf29ce484222325, prime 0x100000001b3).
constexpr uint64_t fnv1a64(const uint8_t *p, size_t n) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; i++) {
    h ^= p[i];
    h *= 0x100000001b3ull;
  }
  return h;
}
constexpr uint8_t kFnvTestVector[1] = {'a'};
static_assert(fnv1a64(kFnvTestVector, 1) == 0xaf63dc4c8601ec8cull, "FNV-1a 64 test vector");

// Signature = FNV-1a 64 of the first n bytes at each offset (16 = the prologue; 4 = the thunk's `b +0xbdead4`),
// computed offline from the v57.4 libunity.so. Only the hashes are kept here.
struct Sig {
  const char *name;
  uintptr_t off;
  uint8_t n;  // <= kSigMax
  uint64_t fnv1a64;
};
constexpr uint8_t kSigMax = 16;
constexpr Sig kSigCreateIcall{"Create icall thunk", kOffCreateIcall, 4, 0xa88d0061f38439b0ull};
constexpr Sig kSigCreateSubsystem{"CreateSubsystem", kOffCreateSubsystem, 16, 0xa58a1075a7772481ull};
constexpr Sig kSigFindPlugin{"FindPlugin", kOffFindPlugin, 16, 0xf2dce935547f86c3ull};
constexpr Sig kSigLoadPlugin{"LoadPlugin", kOffLoadPlugin, 16, 0x682c0385f9991121ull};
constexpr Sig kSigDlopen{"dlopen wrapper", kOffDlopen, 16, 0x9afb9bde6506be30ull};
constexpr Sig kSigRegisterPlugin{"RegisterPlugin", kOffRegisterPlugin, 16, 0xb1e5f22ec5b61056ull};

bool g_on = false;  // debug.zomg.xr.a.trace=1; set once on the Java main thread before any other thread uses it

// ---- Safe reads.
// arm64 top-byte-ignore: heap pointers may carry a tag in bits 56-63 (bionic's tagged pointers); strip it for the
// syscalls, it names the same memory.
uintptr_t untag(uintptr_t a) { return a & ((uintptr_t{1} << 56) - 1); }

std::mutex g_pipe_mu;
int g_pipe[2] = {-1, -1};

void pipe_reset() {
  if (g_pipe[0] >= 0) close(g_pipe[0]);
  if (g_pipe[1] >= 0) close(g_pipe[1]);
  g_pipe[0] = g_pipe[1] = -1;
}

// Fallback: write() reports EFAULT for unreadable source memory instead of faulting. The pipe is empty between
// calls: every byte written is read back here, and if that fails the pipe is closed and recreated next time, so a
// later call can never read stale bytes.
bool pipe_read(uintptr_t addr, void *out, size_t n) {
  std::lock_guard<std::mutex> lk(g_pipe_mu);
  if (g_pipe[0] < 0 && pipe2(g_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
    g_pipe[0] = g_pipe[1] = -1;
    return false;
  }
  ssize_t w;
  do {
    w = write(g_pipe[1], reinterpret_cast<const void *>(addr), n);
  } while (w < 0 && errno == EINTR);
  if (w <= 0) return false;  // nothing entered the pipe
  size_t got = 0;
  while (got < static_cast<size_t>(w)) {
    ssize_t r = read(g_pipe[0], static_cast<uint8_t *>(out) + got, static_cast<size_t>(w) - got);
    if (r > 0) {
      got += static_cast<size_t>(r);
    } else if (!(r < 0 && errno == EINTR)) {
      break;
    }
  }
  if (got != static_cast<size_t>(w)) {
    pipe_reset();  // unread bytes may remain in it: drop the pipe
    return false;
  }
  return w == static_cast<ssize_t>(n);  // a short write (partly unreadable range) is drained but still a failure
}

bool safe_read(uintptr_t addr, void *out, size_t n) {
  addr = untag(addr);
  if (addr < 0x10000 || n == 0 || n > 4096 || addr + n < addr) return false;
  iovec local{out, n};
  iovec remote{reinterpret_cast<void *>(addr), n};
  ssize_t r = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
  if (r == static_cast<ssize_t>(n)) return true;
  if (r < 0 && (errno == ENOSYS || errno == EPERM || errno == EACCES)) return pipe_read(addr, out, n);
  return false;
}

template <class T>
bool rd(uintptr_t addr, T *v) {
  return safe_read(addr, v, sizeof(T));
}

std::string esc(const uint8_t *p, size_t n) {
  std::string s;
  char b[8];
  for (size_t i = 0; i < n; i++) {
    if (p[i] >= 0x20 && p[i] < 0x7f && p[i] != '\'' && p[i] != '\\') {
      s += static_cast<char>(p[i]);
    } else {
      snprintf(b, sizeof b, "\\x%02x", p[i]);
      s += b;
    }
  }
  return s;
}

// Up to `max` bytes of a NUL-terminated string, read page by page.
std::string cstr(uintptr_t a, size_t max = 64) {
  if (a == 0) return "(null)";
  uint8_t buf[64];
  if (max > sizeof buf) max = sizeof buf;
  size_t got = 0;
  while (got < max) {
    uintptr_t at = untag(a) + got;
    size_t chunk = 4096 - (at & 4095);
    if (chunk > max - got) chunk = max - got;
    if (!safe_read(at, buf + got, chunk)) {
      if (got == 0) {
        char b[48];
        snprintf(b, sizeof b, "<unreadable %p>", reinterpret_cast<void *>(a));
        return b;
      }
      break;
    }
    void *z = std::memchr(buf + got, 0, chunk);
    if (z != nullptr) return "'" + esc(buf, static_cast<size_t>(static_cast<uint8_t *>(z) - buf)) + "'";
    got += chunk;
  }
  return "'" + esc(buf, got) + "'...";
}

// Unity core::string at `s` (see the header comment). *len_out = its length (or SIZE_MAX if unreadable).
std::string ustr(uintptr_t s, uint64_t *len_out = nullptr) {
  if (len_out) *len_out = UINT64_MAX;
  uint8_t raw[32];
  char b[96];
  if (s == 0 || !safe_read(s, raw, sizeof raw)) {
    snprintf(b, sizeof b, "<core::string unreadable at %p>", reinterpret_cast<void *>(s));
    return b;
  }
  const uint8_t tag = raw[31];
  uintptr_t data = 0;
  uint64_t len = 0;
  bool inl = tag < 0x40;
  if (inl) {
    if (tag > 31) {
      snprintf(b, sizeof b, "<bad core::string tag 0x%02x at %p>", tag, reinterpret_cast<void *>(s));
      return b;
    }
    len = 31u - tag;
  } else {
    std::memcpy(&data, raw, 8);
    std::memcpy(&len, raw + 16, 8);
  }
  if (len_out) *len_out = len;
  uint8_t text[64];
  const size_t show = len < sizeof text ? static_cast<size_t>(len) : sizeof text;
  bool ok = true;
  if (inl) {
    std::memcpy(text, raw, show);
  } else if (show > 0) {
    ok = safe_read(data, text, show);
  }
  std::string out = ok ? "'" + esc(text, show) + "'" + (len > show ? "..." : "") : "<data unreadable>";
  snprintf(b, sizeof b, " (len %" PRIu64 ", %s, tag 0x%02x)", len, inl ? "inline" : "heap", tag);
  return out + b;
}

// ---- libunity.
struct Lib {
  bool found = false;
  uintptr_t base = 0, lo = UINTPTR_MAX, hi = 0;
  uint8_t build_id[20] = {};
  bool has_build_id = false;
  char path[256] = {};
};
Lib g_lu;
bool g_build_id_ok = false;  // game thread only after install

void read_build_id(const dl_phdr_info *info, Lib *L) {
  for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) &ph = info->dlpi_phdr[i];
    if (ph.p_type != PT_NOTE) continue;
    uintptr_t p = info->dlpi_addr + ph.p_vaddr, end = p + ph.p_memsz;
    while (p + sizeof(ElfW(Nhdr)) <= end) {
      ElfW(Nhdr) nh{};
      if (!rd(p, &nh)) break;
      uintptr_t name = p + sizeof nh;
      uintptr_t desc = name + ((nh.n_namesz + 3u) & ~3u);
      char nm[4] = {};
      if (nh.n_type == NT_GNU_BUILD_ID && nh.n_namesz == 4 && nh.n_descsz == sizeof L->build_id &&
          safe_read(name, nm, 4) && std::memcmp(nm, "GNU", 4) == 0 && safe_read(desc, L->build_id, sizeof L->build_id)) {
        L->has_build_id = true;
        return;
      }
      p = desc + ((nh.n_descsz + 3u) & ~3u);
    }
  }
}

int visit(dl_phdr_info *info, size_t, void *data) {
  auto *L = static_cast<Lib *>(data);
  const char *n = info->dlpi_name;
  if (n == nullptr) return 0;
  const char *slash = std::strrchr(n, '/');
  if (std::strcmp(slash ? slash + 1 : n, "libunity.so") != 0) return 0;
  L->found = true;
  L->base = info->dlpi_addr;
  std::strncpy(L->path, n, sizeof L->path - 1);
  for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) &ph = info->dlpi_phdr[i];
    if (ph.p_type != PT_LOAD) continue;
    uintptr_t lo = info->dlpi_addr + ph.p_vaddr;
    if (lo < L->lo) L->lo = lo;
    if (lo + ph.p_memsz > L->hi) L->hi = lo + ph.p_memsz;
  }
  read_build_id(info, L);
  return 1;
}

std::string hex(const uint8_t *p, size_t n) {
  std::string s;
  char b[4];
  for (size_t i = 0; i < n; i++) {
    snprintf(b, sizeof b, "%02x", p[i]);
    s += b;
  }
  return s;
}

// "libunity+0x..", "<lib>+0x.." (dladdr) or the bare address.
std::string where(uintptr_t a) {
  char b[160];
  if (a == 0) return "0x0";
  if (g_lu.found && a >= g_lu.lo && a < g_lu.hi) {
    snprintf(b, sizeof b, "%p (libunity+0x%" PRIxPTR ")", reinterpret_cast<void *>(a), a - g_lu.base);
    return b;
  }
  Dl_info di{};
  if (dladdr(reinterpret_cast<void *>(a), &di) != 0 && di.dli_fname != nullptr) {
    const char *s = std::strrchr(di.dli_fname, '/');
    snprintf(b, sizeof b, "%p (%s+0x%" PRIxPTR ")", reinterpret_cast<void *>(a), s ? s + 1 : di.dli_fname,
             a - reinterpret_cast<uintptr_t>(di.dli_fbase));
    return b;
  }
  snprintf(b, sizeof b, "%p", reinterpret_cast<void *>(a));
  return b;
}

// ---- libzomg: the handles and UnityPluginLoad addresses Unity could see.
struct Zomg {
  uintptr_t soname_handle = 0;  // dlopen("libzomg.so", RTLD_NOLOAD): what a bare soname resolves to
  uintptr_t self_handle = 0;    // dlopen(<this copy's path>, RTLD_NOLOAD)
  uintptr_t soname_load = 0, self_load = 0;  // dlsym(..., "UnityPluginLoad")
  char self_path[256] = {};
};
Zomg g_zomg;

void self_marker() {}

void find_zomg() {
  // The NOLOAD handles are closed again at once (RTLD_NOLOAD takes a reference); the objects stay loaded because
  // the proxy holds them. The handle values stay valid identifiers for the comparison.
  if (void *h = dlopen("libzomg.so", RTLD_NOW | RTLD_NOLOAD)) {
    g_zomg.soname_handle = reinterpret_cast<uintptr_t>(h);
    g_zomg.soname_load = reinterpret_cast<uintptr_t>(dlsym(h, "UnityPluginLoad"));
    dlclose(h);
  }
  Dl_info di{};
  if (dladdr(reinterpret_cast<void *>(&self_marker), &di) != 0 && di.dli_fname != nullptr) {
    std::strncpy(g_zomg.self_path, di.dli_fname, sizeof g_zomg.self_path - 1);
    if (void *h = dlopen(di.dli_fname, RTLD_NOW | RTLD_NOLOAD)) {
      g_zomg.self_handle = reinterpret_cast<uintptr_t>(h);
      g_zomg.self_load = reinterpret_cast<uintptr_t>(dlsym(h, "UnityPluginLoad"));
      dlclose(h);
    }
  }
  LOGI("xr-a: trace: libzomg: this copy %s handle %p UnityPluginLoad %s; dlopen(\"libzomg.so\", NOLOAD) handle %p "
       "UnityPluginLoad %s",
       g_zomg.self_path, reinterpret_cast<void *>(g_zomg.self_handle), where(g_zomg.self_load).c_str(),
       reinterpret_cast<void *>(g_zomg.soname_handle), where(g_zomg.soname_load).c_str());
}

const char *zomg_handle_name(uintptr_t h) {
  if (h == 0) return "";
  if (h == g_zomg.self_handle && h == g_zomg.soname_handle) return " = libzomg";
  if (h == g_zomg.self_handle) return " = libzomg (this copy)";
  if (h == g_zomg.soname_handle) return " = libzomg (by soname)";
  return "";
}

const char *zomg_load_name(uintptr_t f) {
  if (f == 0) return " (none: Unity won't call it)";
  if (f == g_zomg.self_load || f == g_zomg.soname_load) return " = OUR UnityPluginLoad";
  return " (not ours)";
}

// ---- Unity state readers (globals only with a build-id match).
struct PluginList {
  bool ok = false;
  uintptr_t list = 0, data = 0;
  uint64_t size = 0, cap = 0;
};
PluginList read_plugin_list() {
  PluginList p;
  if (!g_build_id_ok) return p;
  if (!rd(g_lu.base + kOffPluginList, &p.list) || p.list == 0) return p;
  if (!rd(p.list, &p.data) || !rd(p.list + 0x10, &p.size) || !rd(p.list + 0x18, &p.cap)) return p;
  p.ok = true;
  return p;
}

// Index of `handle` in Unity's plugin list, -1 if absent, -2 if the list is unreadable.
int64_t plugin_list_find(uintptr_t handle) {
  PluginList p = read_plugin_list();
  if (!p.ok || p.size > 4096) return -2;
  for (uint64_t i = 0; i < p.size; i++) {
    uintptr_t h = 0;
    if (!rd(p.data + i * kPluginEntry, &h)) return -2;
    if (h == handle) return static_cast<int64_t>(i);
  }
  return -1;
}

void dump_plugin_list(const char *when) {
  if (!g_build_id_ok) {
    LOGW("xr-a: trace: %s: plugin list not read (libunity build-id mismatch)", when);
    return;
  }
  PluginList p = read_plugin_list();
  if (!p.ok) {
    LOGW("xr-a: trace: %s: plugin list (libunity+0x%" PRIxPTR ") unreadable (list %p)", when, kOffPluginList,
         reinterpret_cast<void *>(p.list));
    return;
  }
  int64_t self_at = g_zomg.self_handle ? plugin_list_find(g_zomg.self_handle) : -1;
  int64_t soname_at = g_zomg.soname_handle ? plugin_list_find(g_zomg.soname_handle) : -1;
  LOGI("xr-a: trace: %s: plugin list (libunity+0x%" PRIxPTR ") = %p: entries %p, count %" PRIu64 ", capacity field 0x%" PRIx64
       "; libzomg handle in list: this copy %s, by soname %s",
       when, kOffPluginList, reinterpret_cast<void *>(p.list), reinterpret_cast<void *>(p.data), p.size, p.cap,
       self_at >= 0 ? ("YES [" + std::to_string(self_at) + "]").c_str() : self_at == -1 ? "no" : "?",
       soname_at >= 0 ? ("YES [" + std::to_string(soname_at) + "]").c_str() : soname_at == -1 ? "no" : "?");
  for (uint64_t i = 0; i < p.size && i < 24; i++) {
    uintptr_t h = 0, load = 0;
    rd(p.data + i * kPluginEntry, &h);
    rd(p.data + i * kPluginEntry + 8 + 3 * 8, &load);
    LOGI("xr-a: trace: %s:   plugin[%" PRIu64 "] handle %p%s UnityPluginLoad %s", when, i, reinterpret_cast<void *>(h),
         zomg_handle_name(h), where(load).c_str());
  }
}

void dump_manager(uintptr_t desc, const char *when) {
  if (!g_build_id_ok) return;
  uintptr_t mgr = 0, arr = 0;
  uint64_t n = 0;
  if (!rd(g_lu.base + kOffSubsysManager, &mgr) || mgr == 0) {
    LOGI("xr-a: trace: %s: subsystem manager (libunity+0x%" PRIxPTR ") = null (not created yet)", when, kOffSubsysManager);
    return;
  }
  if (!rd(mgr + 0xc0, &arr) || !rd(mgr + 0xd0, &n)) {
    LOGW("xr-a: trace: %s: subsystem manager %p unreadable", when, reinterpret_cast<void *>(mgr));
    return;
  }
  int64_t ours = -1;
  for (uint64_t i = 0; i < n && i < 256; i++) {
    uintptr_t inst = 0, d = 0;
    if (rd(arr + 8 * i, &inst) && rd(inst + 0x38, &d) && d == desc) ours = static_cast<int64_t>(i);
  }
  LOGI("xr-a: trace: %s: subsystem manager %p: %" PRIu64 " instance(s); one for this descriptor: %s", when,
       reinterpret_cast<void *>(mgr), n, ours >= 0 ? ("YES [" + std::to_string(ours) + "]").c_str() : "no");
}

// The plugin file name's extension, as CreateSubsystem computes it (after the last '.', unless a '/' comes first).
std::string extension_of(const std::string &quoted) {
  // `quoted` is ustr's "'name' (...)"; take the part between the first two quotes.
  size_t a = quoted.find('\''), b = a == std::string::npos ? a : quoted.find('\'', a + 1);
  if (b == std::string::npos) return "?";
  std::string n = quoted.substr(a + 1, b - a - 1);
  for (size_t i = n.size(); i-- > 0;) {
    if (n[i] == '/') return "";
    if (n[i] == '.') return n.substr(i + 1);
  }
  return "";
}

struct PluginState {
  bool ok = false;
  uintptr_t plugin = 0, handle = 0;
  uint8_t loaded = 0;
};
PluginState read_plugin(uintptr_t desc) {
  PluginState s;
  if (!rd(desc + kDescPlugin, &s.plugin) || s.plugin == 0) return s;
  s.ok = rd(s.plugin + kPlugLoaded, &s.loaded) && rd(s.plugin + kPlugHandle, &s.handle);
  return s;
}

// ---- Facts collected by the hooks (any thread) for the verdict.
std::atomic<uint32_t> n_create{0}, n_find{0}, n_load{0}, n_dlopen{0}, n_register{0};
// The Create window: gettid() of the thread inside route A's Create call, 0 outside it. Only that thread, only
// then, gets the dlopen wrapper's log_error forced off.
std::atomic<pid_t> g_window_tid{0};
std::atomic<int> f_find_null{0}, f_dlopen_fail{0}, f_dlopen_ok{0}, f_register_early{0}, f_register_called{0},
    f_register_not_ours{0};
thread_local int t_depth = 0;
const char *indent() {
  static const char *k[] = {"", "  ", "    ", "      ", "        "};
  return k[t_depth < 0 ? 0 : t_depth > 4 ? 4 : t_depth];
}
struct Depth {
  Depth() { t_depth++; }
  ~Depth() { t_depth--; }
};
uintptr_t caller(void *ra) { return reinterpret_cast<uintptr_t>(ra); }

// ---- Hooks. Every argument is passed as a full x register (uintptr_t/uint64_t), so the original gets exactly the
// registers its caller set, including the bools' upper bits. Arity, return type and "no stack args / no x8 result"
// were checked per function in the v57.4 disassembly (see the header comment).
using CreateSubsystemFn = uintptr_t (*)(uintptr_t);
using FindPluginFn = uintptr_t (*)(uintptr_t);
using LoadPluginFn = uintptr_t (*)(uintptr_t, uintptr_t, uint64_t, uintptr_t);  // name, handle_out, log_error, failed_out
using DlopenFn = uintptr_t (*)(uintptr_t, uint64_t, uintptr_t);
using RegisterPluginFn = void (*)(uintptr_t, uintptr_t);
CreateSubsystemFn o_create = nullptr;
FindPluginFn o_find = nullptr;
LoadPluginFn o_load = nullptr;
DlopenFn o_dlopen = nullptr;
RegisterPluginFn o_register = nullptr;

uintptr_t h_create(uintptr_t desc) {
  const uint32_t n = n_create.fetch_add(1) + 1;
  const bool log = n <= kLogCalls;
  const uintptr_t ra = caller(__builtin_return_address(0));
  PluginState before = read_plugin(desc);
  if (log) {
    LOGI("xr-a: trace: %s> CreateSubsystem(desc %p) #%u from %s; plugin %p loaded=%u handle %p", indent(),
         reinterpret_cast<void *>(desc), n, where(ra).c_str(), reinterpret_cast<void *>(before.plugin), before.loaded,
         reinterpret_cast<void *>(before.handle));
  }
  uintptr_t r;
  {
    Depth d;
    r = o_create(desc);
  }
  PluginState after = read_plugin(desc);
  if (log) {
    LOGI("xr-a: trace: %s< CreateSubsystem -> %p; plugin loaded=%u handle %p%s", indent(), reinterpret_cast<void *>(r),
         after.loaded, reinterpret_cast<void *>(after.handle), zomg_handle_name(after.handle));
  }
  return r;
}

uintptr_t h_find(uintptr_t name) {
  const uint32_t n = n_find.fetch_add(1) + 1;
  const bool log = n <= kLogCalls;
  if (log) {
    LOGI("xr-a: trace: %s> FindPlugin(%s) #%u from %s", indent(), cstr(name).c_str(), n,
         where(caller(__builtin_return_address(0))).c_str());
  }
  uintptr_t r;
  {
    Depth d;
    r = o_find(name);
  }
  if (r == 0) f_find_null.fetch_add(1);
  if (log) {
    LOGI("xr-a: trace: %s< FindPlugin -> %p %s", indent(), reinterpret_cast<void *>(r),
         r ? ustr(r).c_str() : "(null: no library found; LoadPlugin returns 0 without dlopen)");
  }
  return r;
}

uintptr_t h_load(uintptr_t name, uintptr_t out_handle, uint64_t log_err, uintptr_t out_failed) {
  const uint32_t n = n_load.fetch_add(1) + 1;
  const bool log = n <= kLogCalls;
  if (log) {
    LOGI("xr-a: trace: %s> LoadPlugin(name %s, handle_out %p, log_error %u, failed_out %p) #%u from %s", indent(),
         cstr(name).c_str(), reinterpret_cast<void *>(out_handle), static_cast<unsigned>(log_err & 1),
         reinterpret_cast<void *>(out_failed), n, where(caller(__builtin_return_address(0))).c_str());
  }
  uintptr_t r;
  {
    Depth d;
    r = o_load(name, out_handle, log_err, out_failed);
  }
  if (log) {
    uintptr_t h = 0;
    const bool hr = out_handle != 0 && rd(out_handle, &h);
    LOGI("xr-a: trace: %s< LoadPlugin -> %p %s; *handle_out %s%p%s", indent(), reinterpret_cast<void *>(r),
         cstr(r).c_str(), out_handle == 0 ? "(no out) " : hr ? "" : "(unreadable) ", reinterpret_cast<void *>(h),
         zomg_handle_name(h));
  }
  return r;
}

uintptr_t h_dlopen(uintptr_t path, uint64_t log_err, uintptr_t out_failed) {
  const uint32_t n = n_dlopen.fetch_add(1) + 1;
  const bool log = n <= kLogCalls;
  const pid_t wt = g_window_tid.load();
  const bool in_window = wt != 0 && wt == gettid();
  // Inside the window, keep dlerror() pending for us; outside it, pass log_error through unchanged.
  const uint64_t pass = in_window ? (log_err & ~uint64_t{1}) : log_err;
  if (log) {
    LOGI("xr-a: trace: %s> dlopen wrapper(%s, log_error %u%s, failed_out %p) #%u from %s", indent(),
         cstr(path, 64).c_str(), static_cast<unsigned>(log_err & 1),
         (log_err & 1) != (pass & 1) ? " (passed as 0: Create window)" : "", reinterpret_cast<void *>(out_failed), n,
         where(caller(__builtin_return_address(0))).c_str());
  }
  uintptr_t r;
  {
    Depth d;
    r = o_dlopen(path, pass, out_failed);
  }
  // First thing after the call: nothing else may touch dlerror before this. With log_error passed as 1 the wrapper
  // already read (and cleared) dlerror for its own "Plugins: Couldn't open" line. With 0 we read it: in v57.4 no
  // caller of the wrapper reads dlerror afterwards (checked in the disassembly).
  const char *err = r == 0 && (pass & 1) == 0 ? dlerror() : nullptr;
  if (r == 0) {
    const int fails = f_dlopen_fail.fetch_add(1) + 1;
    // Always logged, past the per-hook cap too. The path read is done after dlerror, so it can't clobber it.
    LOGW("xr-a: trace: %s< dlopen wrapper #%u FAILED (failure %d)%s: %s; dlerror: %s", indent(), n, fails,
         in_window ? " in the Create window" : "", cstr(path, 64).c_str(),
         (pass & 1) != 0 ? "(read by Unity: see its 'Plugins: Couldn't open' line)" : err ? err : "(none)");
  } else {
    f_dlopen_ok.fetch_add(1);
    if (log) {
      LOGI("xr-a: trace: %s< dlopen wrapper -> handle %p%s", indent(), reinterpret_cast<void *>(r), zomg_handle_name(r));
    }
  }
  return r;
}

void h_register(uintptr_t handle, uintptr_t table) {
  const uint32_t n = n_register.fetch_add(1) + 1;
  const bool log = n <= kLogCalls;
  uintptr_t t[8] = {};
  const bool tr = table != 0 && safe_read(table, t, sizeof t);
  const int64_t at = plugin_list_find(handle);
  const bool ours = tr && t[3] != 0 && (t[3] == g_zomg.self_load || t[3] == g_zomg.soname_load);
  if (at >= 0) {
    f_register_early.fetch_add(1);
  } else if (tr && t[3] != 0) {
    f_register_called.fetch_add(1);
    if (!ours) f_register_not_ours.fetch_add(1);
  }
  const bool before = route_a_plugin_load_called();
  if (log) {
    LOGI("xr-a: trace: %s> RegisterPlugin(handle %p%s, table %p) #%u from %s: table[3] UnityPluginLoad %s%s; handle "
         "already in plugin list: %s",
         indent(), reinterpret_cast<void *>(handle), zomg_handle_name(handle), reinterpret_cast<void *>(table), n,
         where(caller(__builtin_return_address(0))).c_str(), tr ? where(t[3]).c_str() : "<table unreadable>",
         tr ? zomg_load_name(t[3]) : "",
         at >= 0 ? ("YES [" + std::to_string(at) + "]: returns early, UnityPluginLoad NOT called").c_str()
                 : at == -1 ? "no (adds it; calls table[3] if set)" : "? (list unreadable)");
  }
  {
    Depth d;
    o_register(handle, table);
  }
  if (log) {
    LOGI("xr-a: trace: %s< RegisterPlugin returned; our UnityPluginLoad ran during it: %s", indent(),
         !before && route_a_plugin_load_called() ? "YES" : before ? "(already ran before)" : "no");
  }
}

// ---- Install.
// Hashes the n bytes at the offset and compares with the pinned hash. Logs only hashes and n, never the bytes.
bool sig_ok(const Sig &s) {
  uint8_t got[kSigMax] = {};
  if (s.n == 0 || s.n > kSigMax || !safe_read(g_lu.base + s.off, got, s.n)) {
    LOGW("xr-a: trace: signature %s (libunity+0x%" PRIxPTR ", %u bytes): unreadable; not hooking", s.name, s.off,
         static_cast<unsigned>(s.n));
    return false;
  }
  const uint64_t h = fnv1a64(got, s.n);
  if (h != s.fnv1a64) {
    LOGW("xr-a: trace: signature %s (libunity+0x%" PRIxPTR "): MISMATCH over %u bytes (fnv1a64 got 0x%016" PRIx64
         ", want 0x%016" PRIx64 "); not hooking",
         s.name, s.off, static_cast<unsigned>(s.n), h, s.fnv1a64);
    return false;
  }
  return true;
}

void hook_one(const Sig &s, void *detour, void **orig) {
  if (!sig_ok(s)) return;
  void *target = reinterpret_cast<void *>(g_lu.base + s.off);
  void *stub = shadowhook_hook_func_addr(target, detour, orig);
  if (stub == nullptr) {
    LOGW("xr-a: trace: hooking %s at %p failed: %s; continuing without it", s.name, target,
         shadowhook_to_errmsg(shadowhook_get_errno()));
    *orig = nullptr;
    return;
  }
  LOGI("xr-a: trace: hooked %s at %p (libunity+0x%" PRIxPTR ")", s.name, target, s.off);
}

bool g_installed = false;  // game thread

void install_once(const void *create_fn) {
  if (g_installed) return;
  g_installed = true;
  dl_iterate_phdr(&visit, &g_lu);
  if (!g_lu.found) {
    LOGW("xr-a: trace: libunity.so not found in the loaded objects; no hooks, no dump");
    return;
  }
  g_build_id_ok = g_lu.has_build_id && std::memcmp(g_lu.build_id, kBuildId, sizeof kBuildId) == 0;
  LOGI("xr-a: trace: libunity %s base %p, build-id %s (%s v57.4 %s)", g_lu.path, reinterpret_cast<void *>(g_lu.base),
       g_lu.has_build_id ? hex(g_lu.build_id, sizeof g_lu.build_id).c_str() : "(none)",
       g_build_id_ok ? "MATCHES" : "DOES NOT MATCH", hex(kBuildId, sizeof kBuildId).c_str());
  const uintptr_t cf = reinterpret_cast<uintptr_t>(create_fn);
  LOGI("xr-a: trace: Create icall at %s (expected libunity+0x%" PRIxPTR "); thunk signature %s", where(cf).c_str(),
       kOffCreateIcall, sig_ok(kSigCreateIcall) ? "OK" : "bad");
  find_zomg();
  if (!g_build_id_ok) {
    LOGW("xr-a: trace: build-id mismatch: no hooks and no reads of libunity's globals (the offsets are for v57.4)");
    return;
  }
  hook_one(kSigCreateSubsystem, reinterpret_cast<void *>(&h_create), reinterpret_cast<void **>(&o_create));
  hook_one(kSigFindPlugin, reinterpret_cast<void *>(&h_find), reinterpret_cast<void **>(&o_find));
  hook_one(kSigLoadPlugin, reinterpret_cast<void *>(&h_load), reinterpret_cast<void **>(&o_load));
  hook_one(kSigDlopen, reinterpret_cast<void *>(&h_dlopen), reinterpret_cast<void **>(&o_dlopen));
  hook_one(kSigRegisterPlugin, reinterpret_cast<void *>(&h_register), reinterpret_cast<void **>(&o_register));
}

void dump_desc(uintptr_t desc, const char *when) {
  uintptr_t vt = 0, impl = 0;
  if (rd(desc, &vt) && vt != 0) rd(vt + 0x18, &impl);
  LOGI("xr-a: trace: %s: desc %p vtable %s, vtable[0x18] CreateImpl %s", when, reinterpret_cast<void *>(desc),
       where(vt).c_str(), where(impl).c_str());
  LOGI("xr-a: trace: %s: desc+0x08 id = %s", when, ustr(desc + kDescId).c_str());
  LOGI("xr-a: trace: %s: desc+0x70 = %s", when, ustr(desc + kDescProviderLib).c_str());
  uint64_t mlen = 0;
  std::string managed = ustr(desc + kDescManaged, &mlen);
  LOGI("xr-a: trace: %s: desc+0x98 managed-provider library = %s -> %s", when, managed.c_str(),
       mlen == 0 ? "native plugin path" : mlen == UINT64_MAX ? "?" : "MANAGED-PROVIDER path (looks up desc+0x70)");
  PluginState ps = read_plugin(desc);
  if (ps.plugin == 0) {
    LOGW("xr-a: trace: %s: desc+0x38 plugin = null/unreadable", when);
    return;
  }
  std::string name = ustr(ps.plugin + kPlugName);
  std::string ext = extension_of(name);
  const bool skip_ext = ext == "a" || ext == "lib" || ext == "cpp" || ext == "A" || ext == "LIB" || ext == "CPP";
  LOGI("xr-a: trace: %s: desc+0x38 plugin %p: name(+0x50) = %s, extension '%s'%s; loaded(+0xd0) = %u%s; handle(+0xd8) = "
       "%p%s",
       when, reinterpret_cast<void *>(ps.plugin), name.c_str(), ext.c_str(),
       skip_ext ? " (static plugin: Unity skips LoadPlugin)" : "", ps.loaded,
       ps.loaded ? " (Unity skips LoadPlugin)" : "", reinterpret_cast<void *>(ps.handle), zomg_handle_name(ps.handle));
}

}  // namespace

void route_a_trace_early_init() {
  char v[PROP_VALUE_MAX] = {};
  __system_property_get("debug.zomg.xr.a.trace", v);
  g_on = std::strcmp(v, "1") == 0;
  if (g_on) LOGI("xr-a: trace: armed (debug.zomg.xr.a.trace=1): hooks and dumps around Create");
}

void route_a_trace_before_create(intptr_t desc, const void *create_fn) {
  if (!g_on) return;
  install_once(create_fn);
  if (g_lu.found && desc != 0) {
    const auto d = static_cast<uintptr_t>(desc);
    dump_desc(d, "pre-Create");
    dump_manager(d, "pre-Create");
    dump_plugin_list("pre-Create");
  }
  g_window_tid.store(gettid());  // last: the window covers only the Create call itself
}

void route_a_trace_create_threw() {
  if (!g_on) return;
  g_window_tid.store(0);
  LOGW("xr-a: trace: Create threw: window closed, no post-Create dump or verdict");
}

void route_a_trace_after_create(intptr_t desc, intptr_t result) {
  if (!g_on) return;
  g_window_tid.store(0);  // first: close the window before anything else runs
  if (!g_lu.found || desc == 0) return;
  const auto d = static_cast<uintptr_t>(desc);
  PluginState ps = read_plugin(d);
  LOGI("xr-a: trace: post-Create: result %p; plugin loaded=%u handle %p%s; calls: CreateSubsystem=%u FindPlugin=%u "
       "LoadPlugin=%u dlopen=%u RegisterPlugin=%u; UnityPluginLoad called=%d",
       reinterpret_cast<void *>(result), ps.loaded, reinterpret_cast<void *>(ps.handle), zomg_handle_name(ps.handle),
       n_create.load(), n_find.load(), n_load.load(), n_dlopen.load(), n_register.load(),
       route_a_plugin_load_called() ? 1 : 0);
  dump_manager(d, "post-Create");
  dump_plugin_list("post-Create");
  // Verdict, from the first matching fact (all hooks must have been installed for "not called" to mean anything).
  const bool all = o_create && o_find && o_load && o_dlopen && o_register;
  const char *v;
  if (result != 0) {
    v = "Create returned a subsystem";
  } else if (!all) {
    v = "inconclusive: not every hook is installed (see 'not hooking' / 'failed' lines)";
  } else if (n_create.load() == 0) {
    v = "the icall never reached CreateSubsystem";
  } else if (n_load.load() == 0) {
    v = ps.loaded ? "LoadPlugin skipped: the plugin was already marked loaded; CreateImpl found no lifecycle provider"
                  : "LoadPlugin never called: managed-provider branch, static-plugin extension, or an existing instance "
                    "(see the pre-Create lines); CreateImpl/Initialize then failed";
  } else if (f_find_null.load() > 0 && n_dlopen.load() == 0) {
    v = "FindPlugin found no library for the plugin name: LoadPlugin returned without dlopen";
  } else if (n_dlopen.load() == 0) {
    v = "LoadPlugin returned without dlopen (FindPlugin returned the name unchanged or an empty path)";
  } else if (f_dlopen_ok.load() == 0) {
    v = "dlopen of the plugin path failed (see the dlerror line)";
  } else if (n_register.load() == 0) {
    v = "dlopen succeeded but RegisterPlugin was never called";
  } else if (f_register_early.load() > 0 && !route_a_plugin_load_called()) {
    v = "RegisterPlugin returned early: the libzomg handle was already in Unity's plugin list, so UnityPluginLoad was "
        "never called";
  } else if (f_register_not_ours.load() > 0 && !route_a_plugin_load_called()) {
    v = "RegisterPlugin called a UnityPluginLoad that is not ours";
  } else if (!route_a_plugin_load_called()) {
    v = "RegisterPlugin ran but our UnityPluginLoad was not reached (table[3] null, or a main-thread check)";
  } else {
    v = "UnityPluginLoad ran: CreateImpl (lifecycle provider lookup) or Initialize failed (see the xr-a: step 2 lines)";
  }
  LOGI("xr-a: trace: verdict: %s", v);
}

}  // namespace zomg::xr
