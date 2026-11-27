cmake_minimum_required(VERSION 4.0.2)
project(zomg_native C CXX)

# ShadowHook (vendored, MIT): inline hooking for arm64 Android.
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../third_party/shadowhook/shadowhook/src/main/cpp shadowhook)
# Upstream builds with -Weverything -Werror; newer NDK clangs add warnings it trips on.
target_compile_options(shadowhook PRIVATE -Wno-error)
# Its version script names arm32-only symbols; the NDK now rejects those by default.
target_link_options(shadowhook PRIVATE -Wl,--undefined-version)

set(PAGE_FLAGS "-Wl,-z,max-page-size=16384")

# Proxy that replaces the game's libmain.so.
add_library(main_proxy SHARED proxy/libmain_proxy.c)
set_target_properties(main_proxy PROPERTIES OUTPUT_NAME main)
# Dev hot-load of libzomg from external storage (debug.zomg.hotload=1). ON for development; OFF for player builds (M7),
# where the code is not compiled in at all.
option(ZOMG_DEV_HOTLOAD "Proxy can load libzomg.so from the app's external files dir (dev only)" ON)
target_compile_definitions(main_proxy PRIVATE ZOMG_DEV_HOTLOAD=$<BOOL:${ZOMG_DEV_HOTLOAD}>)
target_compile_options(main_proxy PRIVATE -Wall -Wextra)
target_link_libraries(main_proxy log dl)
target_link_options(main_proxy PRIVATE ${PAGE_FLAGS})

# On-device IL2CPP self-test (selftest.cpp). ON for development; turn OFF for player builds (M7).
option(ZOMG_SELFTEST "Build the on-device IL2CPP self-test" ON)

# Compile-time log floor: calls below it compile out. Runtime level is set by debug.zomg.loglevel.
set(ZOMG_LOG_MIN_LEVEL "D" CACHE STRING "Lowest log level compiled in (V, D, I, W or E)")
set_property(CACHE ZOMG_LOG_MIN_LEVEL PROPERTY STRINGS V D I W E)
string(TOUPPER "${ZOMG_LOG_MIN_LEVEL}" ZOMG_LOG_MIN_LEVEL_UC)
set(_zomg_levels V=2 D=3 I=4 W=5 E=6)
set(ZOMG_LOG_MIN_LEVEL_NUM "")
foreach(_pair IN LISTS _zomg_levels)
  if(_pair MATCHES "^${ZOMG_LOG_MIN_LEVEL_UC}=([0-9])$")
    set(ZOMG_LOG_MIN_LEVEL_NUM ${CMAKE_MATCH_1})
  endif()
endforeach()
if(NOT ZOMG_LOG_MIN_LEVEL_NUM OR NOT ZOMG_LOG_MIN_LEVEL_UC MATCHES "^[VDIWE]$")
  message(FATAL_ERROR "ZOMG_LOG_MIN_LEVEL must be one of V, D, I, W, E (got '${ZOMG_LOG_MIN_LEVEL}')")
endif()

# Dev-only auto-round driver (autoround.cpp), runtime gate debug.zomg.autoround=1. ON for development; OFF for
# player builds (M7): then the code and its strings are not compiled in at all.
option(ZOMG_DEV_AUTOROUND "Build the dev-only auto-round driver and probes" ON)

# Dev-only XR spike (zomg/xr/, M2.2), runtime gate debug.zomg.xr. Needs the OpenXR headers that
# tools/openxr_loader.py extracts from the hash-checked Khronos AAR (build_native.sh passes the path). The
# loader library itself is dlopen'ed at runtime, never linked.
option(ZOMG_XR "Build the dev-only XR spike (OpenXR session + route-A probes)" ON)
set(ZOMG_OPENXR_INCLUDE "" CACHE PATH "OpenXR headers (build/cache/openxr-<ver>/include)")
if(ZOMG_XR AND NOT EXISTS "${ZOMG_OPENXR_INCLUDE}/openxr/openxr.h")
  message(FATAL_ERROR "OpenXR headers not found at '${ZOMG_OPENXR_INCLUDE}'. Run: python3 tools/openxr_loader.py "
                      "(or configure with -DZOMG_XR=OFF)")
endif()
# Route A of the spike (zomg/xr/xr_route_a.cpp, runtime gate debug.zomg.xr=a): a Unity XR SDK display provider.
# Needs the Unity XR SDK headers (Unity Companion License) that tools/unity_xr_headers.py downloads into
# build/cache/ at a pinned, hash-checked revision; they are never committed. Only meaningful with ZOMG_XR.
option(ZOMG_XR_A "Build route A of the XR spike (Unity XR SDK display provider)" ON)
set(ZOMG_UNITY_XR_INCLUDE "" CACHE PATH "Unity XR SDK headers (build/cache/unity-xr-sdk-<rev>/include)")
if(NOT ZOMG_XR)
  set(ZOMG_XR_A OFF)
endif()
if(ZOMG_XR_A AND NOT EXISTS "${ZOMG_UNITY_XR_INCLUDE}/IUnityXRDisplay.h")
  message(FATAL_ERROR "Unity XR SDK headers not found at '${ZOMG_UNITY_XR_INCLUDE}'. Run: python3 tools/unity_xr_headers.py "
                      "(or configure with -DZOMG_XR_A=OFF)")
endif()

# The mod itself.
add_library(zomg SHARED
  zomg/zomg.cpp
  zomg/log.cpp
  zomg/il2cpp_api.cpp
  zomg/il2cpp_helpers.cpp
  zomg/hook.cpp
  zomg/hook_selftest.cpp
  zomg/selftest.cpp)
if(ZOMG_DEV_AUTOROUND)
  target_sources(zomg PRIVATE zomg/autoround.cpp)
endif()
if(ZOMG_XR)
  target_sources(zomg PRIVATE zomg/xr/xr_loader.cpp zomg/xr/xr_session.cpp zomg/xr/xr_spike_b.cpp zomg/xr/xr_probe.cpp
                              zomg/xr/xr_egl.cpp)
  # -isystem: the Khronos headers aren't ours to warn about.
  target_include_directories(zomg SYSTEM PRIVATE ${ZOMG_OPENXR_INCLUDE})
  # OpenXR C idiom `XrFoo x{XR_TYPE_FOO};` zero-fills `next` and the rest; don't warn about it.
  set_source_files_properties(zomg/xr/xr_loader.cpp zomg/xr/xr_session.cpp zomg/xr/xr_spike_b.cpp zomg/xr/xr_probe.cpp
                              zomg/xr/xr_egl.cpp
                              PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
  # libEGL/libGLESv3/libandroid are already in every app process (HWUI, the framework); libopenxr_loader.so is
  # NOT linked. libandroid: ANativeWindow_getWidth/Height for the pbuffer stand-in's size (xr_egl.cpp).
  target_link_libraries(zomg EGL GLESv3 android)
endif()
if(ZOMG_XR_A)
  # xr_route_a_trace.cpp: dev diagnostic for route A's Create (runtime gate debug.zomg.xr.a.trace=1).
  # xr_route_a_diag.cpp: dev diagnostic for route A's step 4 (runtime gate debug.zomg.xr.a.diag, default 1).
  target_sources(zomg PRIVATE zomg/xr/xr_route_a.cpp zomg/xr/xr_route_a_trace.cpp zomg/xr/xr_route_a_diag.cpp
                              zomg/xr/xr_forcegles.cpp)
  target_include_directories(zomg SYSTEM PRIVATE ${ZOMG_UNITY_XR_INCLUDE})
  set_source_files_properties(zomg/xr/xr_route_a.cpp zomg/xr/xr_route_a_trace.cpp zomg/xr/xr_route_a_diag.cpp
                              zomg/xr/xr_forcegles.cpp
                              PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
endif()
target_compile_options(zomg PRIVATE -Wall -Wextra)
target_compile_features(zomg PRIVATE cxx_std_20)
target_compile_definitions(zomg PRIVATE ZOMG_SELFTEST=$<BOOL:${ZOMG_SELFTEST}> ZOMG_DEV_AUTOROUND=$<BOOL:${ZOMG_DEV_AUTOROUND}> ZOMG_XR=$<BOOL:${ZOMG_XR}> ZOMG_XR_A=$<BOOL:${ZOMG_XR_A}> ZOMG_LOG_MIN_LEVEL=${ZOMG_LOG_MIN_LEVEL_NUM})
target_include_directories(zomg PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/shadowhook/shadowhook/src/main/cpp/include)
target_link_libraries(zomg shadowhook log)
target_link_options(zomg PRIVATE ${PAGE_FLAGS})
target_link_libraries(zomg dl)
