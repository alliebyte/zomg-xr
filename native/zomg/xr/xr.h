// M2.2 XR spike (prototype B plus read-only probes for route A). Dev only.
//
// Runtime gate: system property debug.zomg.xr, read once when libzomg loads.
//   ''/'0'  off (default): no hook, no thread, no probe; the game is untouched.
//   'probe' hooks eglSwapBuffers for timing stats only, and runs the route-A probes once from the
//           MainMenu::Update hook. No OpenXR call is made.
//   '1'     everything in 'probe', plus our own OpenXR instance and session (prototype B): each frame
//           Unity's render thread swaps, we run one OpenXR frame on that thread and clear the left eye
//           red and the right eye blue, with a white square at a world point 1 m ahead of the start pose.
//   'a'     prototype A (only with ZOMG_XR_A): everything in 'probe' (the swap hook only counts), plus our
//           OpenXR instance, and a Unity XR SDK display provider (xr_route_a.cpp) that Unity's own
//           XRDisplaySubsystem drives: URP renders each eye into our swapchain images. Needs the APK patched
//           with --immersive --xr-provider (adds our UnitySubsystemsManifest.json) and -e unity -force-gles.
//           Optional debug.zomg.xr.a.skippresent=0 keeps Unity presenting to the hidden window (default 1).
//           Optional debug.zomg.xr.a.trace=1 hooks libunity's plugin-load path around Create and dumps its state
//           (v57.4 offsets, build-id and byte-signature checked; xr_route_a_trace.cpp). Default off.
// Optional: debug.zomg.xr.origswap=0 skips the game's own eglSwapBuffers (experiment: does the hidden
// window's swap throttle the frame loop?). Default 1.
// Optional: debug.zomg.xr.pbuffer=auto|on|off (default auto; probe and session modes). When libunity's
// eglCreateWindowSurface fails (auto) or always (on), Unity gets a pbuffer of the window's size (else
// debug.zomg.xr.pbuffer.size=WxH, default 1920x1080) and its swaps on it become no-ops. See xr_egl.cpp.
// Any failure logs "xr: disabled: <reason>"; the game keeps running with the plain original swap.
//
// Compile gate: CMake option ZOMG_XR (default ON). OFF builds get the empty stubs below. Route A also needs
// ZOMG_XR_A (default ON) and the Unity XR SDK headers from tools/unity_xr_headers.py.
#pragma once

#ifndef ZOMG_XR
#define ZOMG_XR 0
#endif

namespace zomg::xr {
#if ZOMG_XR
// From libzomg's constructor, after shadowhook_init (Java main thread, inside the proxy's JNI_OnLoad).
// Reads the gate; hooks eglSwapBuffers (and, unless debug.zomg.xr.pbuffer=off, eglCreateWindowSurface and
// eglDestroySurface); in session mode also captures the JavaVM and UnityPlayer class.
void early_init();
// From the il2cpp_init hook (UnityMain thread), after the game hooks are installed. In session mode it
// starts the zomg-xr thread that creates the OpenXR instance.
void on_il2cpp_ready();
// From the MainMenu::Update hook (game thread). Runs the route-A probes once.
void on_menu_update();
// From whoever installs a MainMenu::Update hook that calls on_menu_update() (the self-test row, or autoround's
// own hook in builds without the self-test), before on_il2cpp_ready().
void note_menu_hook(bool installed);
#else
inline void early_init() {}
inline void on_il2cpp_ready() {}
inline void on_menu_update() {}
inline void note_menu_hook(bool) {}
#endif
}  // namespace zomg::xr
