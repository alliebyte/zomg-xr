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
target_link_libraries(main_proxy log dl)
target_link_options(main_proxy PRIVATE ${PAGE_FLAGS})

# On-device IL2CPP self-test (selftest.cpp). ON for development; turn OFF for player builds (M7).
option(ZOMG_SELFTEST "Build the on-device IL2CPP self-test" ON)

# The mod itself.
add_library(zomg SHARED
  zomg/zomg.cpp
  zomg/il2cpp_api.cpp
  zomg/il2cpp_helpers.cpp
  zomg/hook.cpp
  zomg/hook_selftest.cpp
  zomg/selftest.cpp)
target_compile_options(zomg PRIVATE -Wall -Wextra)
target_compile_features(zomg PRIVATE cxx_std_20)
target_compile_definitions(zomg PRIVATE ZOMG_SELFTEST=$<BOOL:${ZOMG_SELFTEST}>)
target_include_directories(zomg PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/shadowhook/shadowhook/src/main/cpp/include)
target_link_libraries(zomg shadowhook log)
target_link_options(zomg PRIVATE ${PAGE_FLAGS})
target_link_libraries(zomg dl)
