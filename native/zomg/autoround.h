// Dev-only auto-round driver (roadmap M1.5). Compiled only with -DZOMG_DEV_AUTOROUND=1 (CMake option
// ZOMG_DEV_AUTOROUND, default ON for development). Runtime gate: system property debug.zomg.autoround=1 (full round) or =menu (title to main menu only).
// With the gate off, or in a build without the option, it installs no hooks and the game is untouched.
// When the option is OFF the functions below are empty inline stubs and no autoround code or strings
// are in the binary.
#pragma once

#ifndef ZOMG_DEV_AUTOROUND
#define ZOMG_DEV_AUTOROUND 0
#endif

struct Il2CppObject;

namespace zomg::autoround {
#if ZOMG_DEV_AUTOROUND
// Reads the properties once. If the gate is on, installs the driver and probe hooks. Call from the
// il2cpp_init hook, before run_selftest().
void install_hooks();
// Called from the MainMenu::Update hook (the self-test's hook when ZOMG_SELFTEST is on, otherwise our own).
void on_menu_update();
// Called by the self-test after it tried to install its MainMenu::Update row (which the driver relies on).
void note_menu_hook(bool installed);
// Called from the Simulation::RoundEnd hook (before the original runs). `sim` is the live Simulation.
void on_round_end(Il2CppObject *sim, int round, int highest);
// Called from the Simulation::GetCash hook after the original returned: records the game's own (sim, index).
void note_cash(const void *sim, int index, double value);
#else
inline void install_hooks() {}
inline void on_menu_update() {}
inline void note_menu_hook(bool) {}
inline void on_round_end(Il2CppObject *, int, int) {}
inline void note_cash(const void *, int, double) {}
#endif
}  // namespace zomg::autoround
