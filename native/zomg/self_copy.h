// Which copy of libzomg.so is this? Normally only the copy the proxy loaded exists. Route A of the XR spike makes
// Unity dlopen libzomg again as its XR plugin; a bare "libzomg.so" resolves to the loaded copy by soname, but a
// full path to a different file (e.g. the APK's copy while a hot-loaded one runs, docs/spike-modloader.md) loads
// a second copy. The first copy wins; a second one must stay inert and forward to the first.
//
// Why not dlsym(RTLD_DEFAULT, ...) or an env var: bionic's RTLD_DEFAULT lookup skips libraries opened without
// RTLD_GLOBAL (every copy of libzomg is RTLD_LOCAL) and then falls back to the caller's own local group, so each
// copy would only ever find itself; setenv/getenv are not thread-safe against each other. Instead we walk the
// linker's load order (dl_iterate_phdr, which takes the linker's own lock; safe from a constructor) and take the
// first object named libzomg.so as the primary.
#pragma once
#include <link.h>

#include <cstdint>
#include <cstring>

namespace zomg::self_copy {

struct Primary {
  bool found = false;    // an object named libzomg.so is loaded
  bool is_self = false;  // ... and `self` lies in one of its PT_LOAD segments
  char path[512] = {};   // its dlpi_name (realpath), for dlopen(path, RTLD_NOLOAD)
};

namespace detail {
struct Search {
  uintptr_t self;
  Primary *out;
};

inline bool is_libzomg(const char *name) {
  if (name == nullptr) return false;
  const char *base = std::strrchr(name, '/');
  return std::strcmp(base ? base + 1 : name, "libzomg.so") == 0;
}

inline int visit(dl_phdr_info *info, size_t, void *data) {
  auto *s = static_cast<Search *>(data);
  if (!is_libzomg(info->dlpi_name)) return 0;
  s->out->found = true;
  std::strncpy(s->out->path, info->dlpi_name, sizeof s->out->path - 1);
  for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) &ph = info->dlpi_phdr[i];
    if (ph.p_type != PT_LOAD) continue;
    uintptr_t lo = info->dlpi_addr + ph.p_vaddr;
    if (s->self >= lo && s->self < lo + ph.p_memsz) s->out->is_self = true;
  }
  return 1;  // stop at the first libzomg.so: that is the primary
}
}  // namespace detail

// `self` is the address of any function in the calling copy.
inline Primary find_primary(const void *self) {
  Primary p;
  detail::Search s{reinterpret_cast<uintptr_t>(self), &p};
  dl_iterate_phdr(&detail::visit, &s);
  return p;
}

// True unless another copy of libzomg.so was loaded before this one. If no object named libzomg.so is found
// (renamed file), this copy counts as the primary, as before.
inline bool is_primary(const void *self) {
  Primary p = find_primary(self);
  return !p.found || p.is_self;
}

}  // namespace zomg::self_copy
