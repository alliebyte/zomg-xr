// Startup self-test for the IL2CPP helper layer. Logs "selftest: PASS|FAIL <check>" lines.
#pragma once

#ifndef ZOMG_SELFTEST
#define ZOMG_SELFTEST 0  // CMake option ZOMG_SELFTEST drives this
#endif

namespace zomg {
// Runs the synchronous checks (lookups, fields, strings). Call once after hooks are installed.
// Also schedules the managed-invoke check on a separate, attached thread a few seconds
// later: invoking managed code inside the il2cpp_init hook, before Unity has finished
// starting, risks touching uninitialised engine state.
void run_selftest();
#if ZOMG_SELFTEST
// Shared pass/fail counters: logs "selftest: PASS|FAIL <name> <detail>" and feeds the
// "selftest: <phase> done, N passed, M failed" summaries. Not thread-safe (init thread only,
// plus the one deferred thread after init is finished).
void selftest_report(bool ok, const char *name, const char *detail = "");
#endif
// Typed-hook self-test (hook_selftest.cpp): signature-check controls and the hook table.
// Needs the il2cpp_init hook context like run_selftest(); run_selftest() calls it.
void run_hook_selftest();
}  // namespace zomg
