// Dev-only auto-round driver (ZOMG_DEV_AUTOROUND builds only; see autoround.h).
//
// With debug.zomg.autoround=1 it takes the game from the main menu into an offline single-player
// Standard match and starts round 1 with fast-forward, logging Simulation values so a test can compare
// them with the HUD. Everything runs on the game thread from hooks; every lookup and invoke is checked,
// and any failure logs and parks the driver ("gave up") while the game keeps running.
// It starts one step earlier, on the title screen: it taps the title screen's Start button by invoking
// TitleScreen::OnPlayButtonClicked once, then waits for MainMenu.
// Log lines all start with "autoround:".
//
// FORBIDDEN, never call or dismiss from here: TitleScreen::OnIvePlayedBeforeButtonClicked, ShowNewLiNKAccount,
// SetPlayerInfo, OnICloudButtonClicked, or anything else about login, accounts or consent (and no PopupScreen
// login/consent popups). This driver is offline single-player only and never acts on account flows for the user.
// The PopupScreen probes below are a tripwire: if one of those popups shows up, the driver gives up and leaves
// the popup alone.
#include "autoround.h"

#if ZOMG_DEV_AUTOROUND

#include <sys/system_properties.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>

#include "hook.h"
#include "il2cpp_api.h"
#include "il2cpp_helpers.h"
#include "log.h"
#include "selftest.h"
#include "xr/xr.h"

namespace zomg::autoround {
namespace {

namespace il = zomg::il2cpp;
namespace api = zomg::il2cpp::api;
namespace hk = zomg::hook;

constexpr const char *kNsUiNew = "Assets.Scripts.Unity.UI_New";
constexpr const char *kNsInGame = "Assets.Scripts.Unity.UI_New.InGame";
constexpr const char *kNsBridge = "Assets.Scripts.Unity.Bridge";
constexpr const char *kNsModels = "Assets.Scripts.Models";
constexpr const char *kNsDifficulty = "Assets.Scripts.Models.Difficulty";
constexpr const char *kNsSim = "Assets.Scripts.Simulation";

constexpr const char *kNsScenes = "Assets.Scripts.Unity.Scenes";
constexpr const char *kNsPopups = "Assets.Scripts.Unity.UI_New.Popups";

constexpr int64_t kTitleDelayMs = 2000;    // title screen live this long before the click
constexpr int64_t kTitleWaitMs = 120000;   // give up if the click conditions never hold this long
constexpr int64_t kAfterClickMs = 60000;   // give up if MainMenu has not appeared this long after the click
constexpr int64_t kMenuDelayMs = 5000;    // MainMenu live this long before we start
constexpr int64_t kMatchDelayMs = 2000;   // match ready this long before StartRound
constexpr int64_t kLogEveryMs = 5000;     // periodic Simulation log
constexpr int64_t kMonitorMs = 60000;     // how long the periodic log runs
constexpr int64_t kUiWaitMs = 120000;     // give up waiting for UI.instance after this
constexpr int64_t kLoadedMs = 120000;     // give up if the gate has not run this long after LoadGame returned

// ReadonlyInGameData reference fields that must all be null in our match (event / online / mode linked).
constexpr const char *kNullRefs[] = {"dcModel",    "bossData",         "bossRushData",    "odysseyData",
                                     "rogueData",  "questData",        "playerContentInfo", "couchCoopData",
                                     "frontierIngameData"};
constexpr size_t kNumNullRefs = sizeof(kNullRefs) / sizeof(kNullRefs[0]);

enum class State { Off, WaitTitle, WaitMenu, Loaded, Running, Done, GaveUp };

struct Config {
  bool on = false;
  bool menu_only = false;  // debug.zomg.autoround=menu: title -> main menu, then stop (no match)
  std::string map = "Tutorial";
  std::string difficulty;  // empty: read DifficultyType::Easy, fallback "Easy"
};

// Resolved lazily, once, on the game thread.
struct Ctx {
  bool resolved = false;
  Il2CppClass *ui = nullptr, *data = nullptr, *ro = nullptr, *ingame = nullptr, *bridge = nullptr, *sim = nullptr;
  FieldInfo *f_ui_instance = nullptr;
  const MethodInfo *m_get_editable = nullptr, *m_create = nullptr, *m_validate = nullptr, *m_setup = nullptr,
                   *m_get_current = nullptr, *m_loadgame = nullptr;
  const MethodInfo *m_start_round = nullptr, *m_fast_forward = nullptr;
  const MethodInfo *m_health = nullptr, *m_max_health = nullptr, *m_cash = nullptr, *m_round = nullptr,
                   *m_end_round = nullptr;
  size_t o_map = 0, o_diff = 0, o_mode = 0, o_gtype = 0, o_sub = 0, o_coop = 0, o_host = 0;      // InGameData
  // ReadonlyInGameData (safety gate). Looked up fail-closed: any miss is listed in gate_missing and the gate refuses.
  size_t r_gtype = 0, r_sub = 0, r_coop = 0, r_host = 0, r_event_id = 0, r_coll_bonus = 0, r_map = 0, r_couch = 0;
  size_t r_null_refs[kNumNullRefs] = {};
  std::string gate_missing;
  size_t g_init = 0, g_started = 0, g_bridge = 0, b_sim = 0, s_sandbox = 0;
  int32_t game_standard = 0, sub_standard = 0;
};

// TitleScreen lookups, resolved lazily on the first TitleScreen::Update (game thread).
struct TitleCtx {
  bool ok = false;
  size_t o_open = 0, o_clicked = 0, o_start = 0;
  const MethodInfo *m_click = nullptr, *m_interactable = nullptr;
};

struct Driver {
  Config cfg;
  Ctx c;
  TitleCtx t;
  State state = State::Off;
  int64_t title_first_ms = 0;
  bool clicked = false;  // one-shot: set before OnPlayButtonClicked is invoked (or seen from a manual tap)
  int64_t click_ms = 0;
  int64_t menu_first_ms = 0;
  int64_t ui_wait_start_ms = 0;
  int64_t loaded_ms = 0;
  bool ui_forced = false;
  bool waiting_ui_logged = false;
  int64_t ready_since_ms = 0;
  int64_t run_start_ms = 0;
  int64_t next_log_ms = 0;
  bool started = false;
  bool round_end_logged = false;
  const void *match_sim = nullptr;  // Simulation* captured in drive_match; compared by address only, never dereferenced
  bool cash_warned = false;       // "no index observed" WARN logged
  bool cash_fail_warned = false;  // "GetCash(idx) failed" WARN logged
  bool cash_index_logged = false;
  bool reading = false;  // true while read_sim itself invokes GetCash, so the hook does not record our own call
};
Driver g;

// Last GetCash call seen from the game (written by the SimGetCash hook via note_cash). Relaxed atomics, single
// writer (game thread); the sim pointer is published last and compared by address only.
std::atomic<int32_t> g_obs_idx{0};
std::atomic<const void *> g_obs_sim{nullptr};

int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::string get_prop(const char *name) {
  char buf[PROP_VALUE_MAX] = {};
  __system_property_get(name, buf);
  return buf;
}

void give_up(const char *why) {
  LOGE("autoround: gave up: %s", why);
  g.state = State::GaveUp;
}

bool driver_active() {
  return g.state == State::WaitTitle || g.state == State::WaitMenu || g.state == State::Loaded ||
         g.state == State::Running;
}

// ---- Small managed-call helpers (all null-check and log through il2cpp::invoke) ----
template <class T>
bool unbox(Il2CppObject *o, T *out) {
  if (o == nullptr || out == nullptr) return false;
  const void *p = api::il2cpp_object_unbox != nullptr ? api::il2cpp_object_unbox(o) : static_cast<const char *>(static_cast<void *>(o)) + 16;
  if (p == nullptr) return false;
  std::memcpy(out, p, sizeof(T));
  return true;
}

Il2CppClass *need_class(const char *ns, const char *name) {
  Il2CppClass *k = il::find_class(ns, name);
  if (k == nullptr) LOGE("autoround: class not found: %s.%s", ns, name);
  return k;
}
const MethodInfo *need_method(Il2CppClass *k, const char *name, int n) {
  if (k == nullptr) return nullptr;
  const MethodInfo *m = il::find_method(k, name, n);
  if (m == nullptr) LOGE("autoround: method not found: %s/%d", name, n);
  return m;
}
bool need_offset(Il2CppClass *k, const char *name, size_t *out) {
  if (k == nullptr) return false;
  std::optional<size_t> o = il::field_offset(k, name);
  if (!o) {
    LOGE("autoround: instance field not found: %s", name);
    return false;
  }
  *out = *o;
  return true;
}

// Value of a static enum literal (int32 underlying).
bool enum_value(const char *ns, const char *type, const char *member, int32_t *out) {
  Il2CppClass *k = need_class(ns, type);
  if (k == nullptr) return false;
  FieldInfo *f = il::find_field(k, member);
  if (f == nullptr) return false;
  std::optional<int32_t> v = il::static_get<int32_t>(f, il::ClassInit::Force);
  if (!v) {
    LOGE("autoround: cannot read enum %s.%s", type, member);
    return false;
  }
  *out = *v;
  return true;
}

// Static String field (e.g. DifficultyType::Easy); nullptr if unavailable.
Il2CppString *static_string(const char *ns, const char *type, const char *field) {
  Il2CppClass *k = il::find_class(ns, type);
  if (k == nullptr) return nullptr;
  FieldInfo *f = il::find_field(k, field);
  if (f == nullptr) return nullptr;
  std::optional<Il2CppString *> s = il::static_get<Il2CppString *>(f, il::ClassInit::Force);
  return s ? *s : nullptr;
}

// SetupNormalGame's 2nd parameter has an unresolvable type in the metadata. We only ever pass null for it, which is
// safe only for a reference type. Inspect it at runtime; a value type (e.g. Nullable<T>) or a missing export means
// we must not invoke (il2cpp_runtime_invoke would dereference args[1]).
bool setup_param1_is_reference(const MethodInfo *m) {
  if (m == nullptr || api::il2cpp_method_get_param_count == nullptr || api::il2cpp_method_get_param == nullptr ||
      api::il2cpp_class_from_type == nullptr || api::il2cpp_class_is_valuetype == nullptr) {
    LOGE("autoround: cannot inspect SetupNormalGame param 1 (export missing); not invoking it");
    return false;
  }
  if (api::il2cpp_method_get_param_count(m) < 2) {
    LOGE("autoround: SetupNormalGame has fewer than 2 parameters; not invoking it");
    return false;
  }
  const Il2CppType *t = api::il2cpp_method_get_param(m, 1);
  Il2CppClass *k = t != nullptr ? api::il2cpp_class_from_type(t) : nullptr;
  if (k == nullptr) {
    LOGE("autoround: SetupNormalGame param 1 type/class unavailable; not invoking it");
    return false;
  }
  bool vt = api::il2cpp_class_is_valuetype(k);
  LOGI("autoround: SetupNormalGame param1 type='%s' valuetype=%d", il::type_name(t).c_str(), vt ? 1 : 0);
  if (vt) {
    LOGE("autoround: SetupNormalGame param 1 is a value type; refusing to pass null");
    return false;
  }
  return true;
}

bool resolve(Ctx &c) {
  if (c.resolved) return true;
  c.ui = need_class(kNsUiNew, "UI");
  c.data = need_class(kNsInGame, "InGameData");
  c.ro = need_class(kNsInGame, "ReadonlyInGameData");
  c.ingame = need_class(kNsInGame, "InGame");
  c.bridge = need_class(kNsBridge, "UnityToSimulation");
  c.sim = need_class(kNsSim, "Simulation");
  if (!c.ui || !c.data || !c.ro || !c.ingame || !c.bridge || !c.sim) return false;
  c.f_ui_instance = il::find_field(c.ui, "instance");
  c.m_get_editable = need_method(c.data, "get_Editable", 0);
  c.m_create = need_method(c.data, "CreateNewInstance", 0);
  c.m_validate = need_method(c.data, "ValidateMapId", 1);
  c.m_setup = need_method(c.data, "SetupNormalGame", 2);  // required: no hand-written fallback
  if (c.m_setup != nullptr && !setup_param1_is_reference(c.m_setup)) return false;
  c.m_get_current = need_method(c.data, "get_CurrentGame", 0);
  c.m_loadgame = need_method(c.ui, "LoadGame", 5);
  c.m_start_round = need_method(c.bridge, "StartRound", 0);
  c.m_fast_forward = need_method(c.bridge, "SetFastForward", 1);
  c.m_health = need_method(c.sim, "get_Health", 0);
  c.m_max_health = need_method(c.sim, "get_MaxHealth", 0);
  c.m_cash = need_method(c.sim, "GetCash", 1);
  c.m_round = need_method(c.sim, "GetCurrentRound", 0);
  c.m_end_round = need_method(c.sim, "GetEndRound", 0);
  bool ok = c.f_ui_instance && c.m_get_editable && c.m_create && c.m_setup && c.m_get_current && c.m_loadgame &&
            c.m_start_round && c.m_fast_forward && c.m_health && c.m_max_health && c.m_cash && c.m_round &&
            c.m_end_round;
  // ValidateMapId is an optional log-only step.
  ok = ok && need_offset(c.data, "selectedMap", &c.o_map) && need_offset(c.data, "selectedDifficulty", &c.o_diff) &&
       need_offset(c.data, "selectedMode", &c.o_mode) && need_offset(c.data, "gameType", &c.o_gtype) &&
       need_offset(c.data, "subGameType", &c.o_sub) && need_offset(c.data, "selectedCoopMode", &c.o_coop) &&
       need_offset(c.data, "isHost", &c.o_host);
  if (c.ro != nullptr) {
    auto gate_off = [&c](const char *name, size_t *out) {
      if (need_offset(c.ro, name, out)) return;
      if (!c.gate_missing.empty()) c.gate_missing += ",";
      c.gate_missing += name;
    };
    gate_off("gameType", &c.r_gtype);
    gate_off("subGameType", &c.r_sub);
    gate_off("selectedCoopMode", &c.r_coop);
    gate_off("isHost", &c.r_host);
    gate_off("gameEventId", &c.r_event_id);
    gate_off("collectionEventBonusActive", &c.r_coll_bonus);
    gate_off("selectedMap", &c.r_map);
    gate_off("selectedCouchMode", &c.r_couch);
    for (size_t i = 0; i < kNumNullRefs; i++) gate_off(kNullRefs[i], &c.r_null_refs[i]);
  }
  ok = ok && need_offset(c.ingame, "initialised", &c.g_init) && need_offset(c.ingame, "matchStarted", &c.g_started) &&
       need_offset(c.ingame, "bridge", &c.g_bridge) && need_offset(c.bridge, "simulation", &c.b_sim) &&
       need_offset(c.sim, "sandbox", &c.s_sandbox);
  ok = ok && enum_value(kNsModels, "GameType", "Standard", &c.game_standard) &&
       enum_value(kNsModels, "SubGameType", "Standard", &c.sub_standard);
  c.resolved = ok;
  return ok;
}

// ---- Simulation values ----
struct SimVals {
  float health = 0, max_health = 0;
  double cash = 0;
  bool cash_known = false;
  int32_t round = 0, end_round = 0;
};

// Cash is best-effort: GetCash needs the index the game itself uses, learned from its own calls (note_cash).
void read_cash(const Ctx &c, Il2CppObject *sim, SimVals *v) {
  v->cash_known = false;
  const void *obs_sim = g_obs_sim.load(std::memory_order_relaxed);
  if (obs_sim == nullptr || obs_sim != static_cast<const void *>(sim)) {
    if (!g.cash_warned) {
      g.cash_warned = true;
      LOGW("autoround: no GetCash index observed for this simulation yet; cash=?");
    }
    return;
  }
  int32_t idx = g_obs_idx.load(std::memory_order_relaxed);
  if (!g.cash_index_logged) {
    g.cash_index_logged = true;
    LOGI("autoround: game uses cashIndex=%d", idx);
  }
  void *cash_args[1] = {&idx};
  Il2CppObject *r = nullptr;
  g.reading = true;
  bool ok = il::invoke(c.m_cash, sim, cash_args, &r) && unbox(r, &v->cash);
  g.reading = false;
  if (ok) {
    v->cash_known = true;
  } else if (!g.cash_fail_warned) {
    g.cash_fail_warned = true;
    LOGW("autoround: GetCash(%d) failed; cash=?", idx);
  }
}

void fmt_cash(const SimVals &v, char *buf, size_t n) {
  if (v.cash_known) snprintf(buf, n, "%.0f", v.cash);
  else snprintf(buf, n, "?");
}

bool read_sim(const Ctx &c, Il2CppObject *sim, SimVals *v) {
  if (sim == nullptr) return false;
  Il2CppObject *r = nullptr;
  bool ok = il::invoke(c.m_health, sim, nullptr, &r) && unbox(r, &v->health) &&
            il::invoke(c.m_max_health, sim, nullptr, &r) && unbox(r, &v->max_health) &&
            il::invoke(c.m_round, sim, nullptr, &r) && unbox(r, &v->round) &&
            il::invoke(c.m_end_round, sim, nullptr, &r) && unbox(r, &v->end_round);
  if (!ok) return false;
  read_cash(c, sim, v);
  return true;
}

Il2CppObject *sim_of_ingame(const Ctx &c, Il2CppObject *ingame) {
  auto *bridge = il::read_field<Il2CppObject *>(ingame, c.g_bridge);
  if (bridge == nullptr) return nullptr;
  return il::read_field<Il2CppObject *>(bridge, c.b_sim);
}

// ---- Editable InGameData dump (used before/after setup) ----
Il2CppObject *get_editable(const Ctx &c) {
  Il2CppObject *e = nullptr;
  if (!il::invoke(c.m_get_editable, nullptr, nullptr, &e)) return nullptr;
  return e;
}

void dump_editable(const Ctx &c, const char *when, Il2CppObject *e) {
  if (e == nullptr) {
    LOGI("autoround: Editable %s: null", when);
    return;
  }
  std::string map = il::to_utf8(il::read_field<Il2CppString *>(e, c.o_map));
  std::string diff = il::to_utf8(il::read_field<Il2CppString *>(e, c.o_diff));
  std::string mode = il::to_utf8(il::read_field<Il2CppString *>(e, c.o_mode));
  LOGI("autoround: Editable %s: selectedMap='%s' selectedDifficulty='%s' selectedMode='%s' gameType=%d subGameType=%d "
       "coop=%d isHost=%d",
       when, map.c_str(), diff.c_str(), mode.c_str(), il::read_field<int32_t>(e, c.o_gtype),
       il::read_field<int32_t>(e, c.o_sub), il::read_field<bool>(e, c.o_coop) ? 1 : 0,
       il::read_field<bool>(e, c.o_host) ? 1 : 0);
}

// ---- Step 1: menu -> LoadGame ----
void drive_menu(Ctx &c) {
  int64_t now = now_ms();
  if (g.ui_wait_start_ms == 0) g.ui_wait_start_ms = now;
  Il2CppObject *ui = nullptr;
  // Force (runs the static constructor) only on the first attempt; afterwards only read if already initialised.
  il::ClassInit init = g.ui_forced ? il::ClassInit::IfInited : il::ClassInit::Force;
  g.ui_forced = true;
  if (std::optional<Il2CppObject *> u = il::static_get<Il2CppObject *>(c.f_ui_instance, init)) ui = *u;
  if (ui == nullptr) {
    if (now - g.ui_wait_start_ms >= kUiWaitMs) return give_up("UI.instance not set within 120 s");
    if (!g.waiting_ui_logged) {
      LOGI("autoround: waiting for UI.instance");
      g.waiting_ui_logged = true;
    }
    return;
  }
  if (!c.gate_missing.empty()) {
    LOGW("autoround: safety gate fields missing: %s", c.gate_missing.c_str());
    return give_up("safety gate fields missing; not starting a match");
  }
  g.state = State::Loaded;  // one-shot: set before any call
  g.loaded_ms = now;
  LOGI("autoround: menu live and UI.instance set; driving map='%s' difficulty='%s' mode='Standard'",
       g.cfg.map.c_str(), g.cfg.difficulty.empty() ? "(default Easy)" : g.cfg.difficulty.c_str());

  // 1. Always start from a fresh InGameData so no leftover state (event, co-op, ...) is reused.
  if (!il::invoke(c.m_create, nullptr, nullptr)) return give_up("CreateNewInstance failed");
  Il2CppObject *e = get_editable(c);
  if (e == nullptr) return give_up("Editable still null");
  dump_editable(c, "before", e);

  // Strings: map from the property, difficulty/mode from the game's own constants.
  Il2CppString *map = il::new_string(g.cfg.map.c_str());
  if (map == nullptr) return give_up("could not create map string");
  Il2CppString *diff = nullptr;
  if (!g.cfg.difficulty.empty()) diff = il::new_string(g.cfg.difficulty.c_str());
  else diff = static_string(kNsDifficulty, "DifficultyType", "Easy");
  if (diff == nullptr) diff = il::new_string("Easy");
  Il2CppString *mode = static_string(kNsDifficulty, "ModeType", "Standard");
  if (mode == nullptr) mode = il::new_string("Standard");
  if (diff == nullptr || mode == nullptr) return give_up("could not create difficulty/mode strings");

  // 2. ValidateMapId (log only)
  if (c.m_validate != nullptr) {
    void *args[1] = {map};
    Il2CppObject *r = nullptr;
    if (il::invoke(c.m_validate, nullptr, args, &r)) {
      LOGI("autoround: ValidateMapId('%s') -> '%s'", g.cfg.map.c_str(),
           il::to_utf8(reinterpret_cast<Il2CppString *>(r)).c_str());
    } else {
      LOGW("autoround: ValidateMapId threw; continuing");
    }
  }

  // 3. SetupNormalGame(mapId, null), then set the fields explicitly. Failure gives up (no by-hand fallback).
  // The second parameter's type is unresolved in the metadata; resolve() verified at runtime that it is a reference
  // type, so null is passed.
  void *setup_args[2] = {map, nullptr};
  if (!il::invoke(c.m_setup, e, setup_args)) return give_up("SetupNormalGame threw");
  LOGI("autoround: SetupNormalGame ok");
  bool ok = il::write_ref_field(e, c.o_map, map) && il::write_ref_field(e, c.o_diff, diff) &&
            il::write_ref_field(e, c.o_mode, mode) && il::write_field<int32_t>(e, c.o_gtype, c.game_standard) &&
            il::write_field<int32_t>(e, c.o_sub, c.sub_standard);
  if (!ok) return give_up("could not write Editable fields");
  dump_editable(c, "after", e);

  // 4. UI.LoadGame(null, null, null, false, false)
  bool f1 = false, f2 = false;
  void *args[5] = {nullptr, nullptr, nullptr, &f1, &f2};
  LOGI("autoround: calling UI.LoadGame");
  if (!il::invoke(c.m_loadgame, ui, args)) return give_up("UI.LoadGame threw");
  LOGI("autoround: UI.LoadGame returned; waiting for the match");
}

// ---- Step 2: match -> StartRound + FastForward ----
// Fail-closed gate on CurrentGame (ReadonlyInGameData). Logs every value once; true only if all conditions hold.
bool gate_passes(const Ctx &c, Il2CppObject *cur, Il2CppObject *sim) {
  if (!c.gate_missing.empty()) {
    LOGW("autoround: safety gate refused: fields not found: %s", c.gate_missing.c_str());
    return false;
  }
  int32_t gt = il::read_field<int32_t>(cur, c.r_gtype);
  int32_t sub = il::read_field<int32_t>(cur, c.r_sub);
  bool coop = il::read_field<bool>(cur, c.r_coop);
  bool host = il::read_field<bool>(cur, c.r_host);
  bool couch = il::read_field<bool>(cur, c.r_couch);
  bool sandbox = il::read_field<bool>(sim, c.s_sandbox);
  std::string event_id = il::to_utf8(il::read_field<Il2CppString *>(cur, c.r_event_id));
  bool bonus = il::read_field<bool>(cur, c.r_coll_bonus);
  std::string map = il::to_utf8(il::read_field<Il2CppString *>(cur, c.r_map));
  bool refs_null = true;
  std::string non_null;
  for (size_t i = 0; i < kNumNullRefs; i++) {
    if (il::read_field<Il2CppObject *>(cur, c.r_null_refs[i]) != nullptr) {
      refs_null = false;
      non_null += non_null.empty() ? "" : ",";
      non_null += kNullRefs[i];
    }
  }
  bool map_ok = map == g.cfg.map;
  bool ok = gt == c.game_standard && sub == c.sub_standard && !coop && !host && !couch && !sandbox &&
            event_id.empty() && !bonus && refs_null && map_ok;
  LOGI("autoround: gate gameType=%d(want %d) subGameType=%d(want %d) coop=%d isHost=%d couch=%d sandbox=%d "
       "gameEventId='%s' collectionEventBonus=%d",
       gt, c.game_standard, sub, c.sub_standard, coop ? 1 : 0, host ? 1 : 0, couch ? 1 : 0, sandbox ? 1 : 0,
       event_id.c_str(), bonus ? 1 : 0);
  LOGI("autoround: gate selectedMap='%s' (want '%s') nonNullRefs=[%s] -> %s", map.c_str(), g.cfg.map.c_str(),
       non_null.c_str(), ok ? "pass" : "REFUSED");
  return ok;
}

void drive_match(Ctx &c, Il2CppObject *ingame) {
  Il2CppObject *cur = nullptr;
  if (!il::invoke(c.m_get_current, nullptr, nullptr, &cur) || cur == nullptr) {
    LOGW("autoround: CurrentGame is null; doing nothing more");
    g.state = State::Done;
    return;
  }
  Il2CppObject *sim = sim_of_ingame(c, ingame);
  if (sim == nullptr) return give_up("bridge or simulation is null");
  if (!gate_passes(c, cur, sim)) {
    LOGW("autoround: safety gate refused; doing nothing more");
    g.state = State::Done;
    return;
  }
  g.state = State::Running;  // one-shot: set before any action
  g.match_sim = sim;
  SimVals v;
  if (!read_sim(c, sim, &v)) return give_up("could not read Simulation values");
  char cash[32];
  fmt_cash(v, cash, sizeof(cash));
  LOGI("autoround: match ready health=%.0f maxHealth=%.0f cash=%s round=%d endRound=%d",
       static_cast<double>(v.health), static_cast<double>(v.max_health), cash, v.round, v.end_round);

  auto *bridge = il::read_field<Il2CppObject *>(ingame, c.g_bridge);
  if (!il::invoke(c.m_start_round, bridge, nullptr)) return give_up("StartRound threw");
  bool on = true;
  void *ff[1] = {&on};
  if (!il::invoke(c.m_fast_forward, bridge, ff)) return give_up("SetFastForward threw");
  g.started = true;
  g.run_start_ms = now_ms();
  g.next_log_ms = g.run_start_ms + kLogEveryMs;
  LOGI("autoround: StartRound + SetFastForward(true) done");
}

void monitor(Ctx &c, Il2CppObject *ingame, int64_t now) {
  if (now < g.next_log_ms) return;
  g.next_log_ms = now + kLogEveryMs;
  SimVals v;
  if (!read_sim(c, sim_of_ingame(c, ingame), &v)) {
    LOGW("autoround: monitor: simulation not readable; stopping");
    g.state = State::Done;
    return;
  }
  char cash[32];
  fmt_cash(v, cash, sizeof(cash));
  LOGI("autoround: t=+%llds health=%.0f maxHealth=%.0f cash=%s round=%d endRound=%d",
       static_cast<long long>((now - g.run_start_ms) / 1000), static_cast<double>(v.health),
       static_cast<double>(v.max_health), cash, v.round, v.end_round);
  if (now - g.run_start_ms >= kMonitorMs) {
    LOGI("autoround: monitoring finished");
    g.state = State::Done;
  }
}

// ---- Step 0: title screen -> tap Start ----
bool resolve_title(TitleCtx &t) {
  Il2CppClass *k = need_class(kNsScenes, "TitleScreen");
  if (k == nullptr) return false;
  t.m_click = need_method(k, "OnPlayButtonClicked", 0);
  bool ok = t.m_click != nullptr && need_offset(k, "OpenAnimationFinished", &t.o_open) &&
            need_offset(k, "playButtonClicked", &t.o_clicked) && need_offset(k, "startButton", &t.o_start);
  // Optional: without it the other conditions have to do.
  Il2CppClass *btn = il::find_class("UnityEngine.UI", "Button");
  if (btn != nullptr) {
    t.m_interactable = il::find_method(btn, "get_interactable", 0);
    if (t.m_interactable == nullptr) t.m_interactable = il::find_method(btn, "IsInteractable", 0);
  }
  if (t.m_interactable == nullptr) LOGW("autoround: Button interactable getter not found; not checking it");
  return ok;
}

// -1 unknown, 0 false, 1 true
int button_interactable(const TitleCtx &t, Il2CppObject *button) {
  if (t.m_interactable == nullptr || button == nullptr) return -1;
  Il2CppObject *r = nullptr;
  bool v = false;
  if (!il::invoke(t.m_interactable, button, nullptr, &r) || !unbox(r, &v)) return -1;
  return v ? 1 : 0;
}

void drive_title(Il2CppObject *self) {
  int64_t now = now_ms();
  if (g.title_first_ms == 0) {
    g.title_first_ms = now;
    g.t.ok = resolve_title(g.t);
    if (!g.t.ok) {
      // Not fatal: a manual tap on Start still lets the driver continue from MainMenu.
      LOGW("autoround: TitleScreen lookups failed; cannot tap Start, waiting for MainMenu");
      g.state = State::WaitMenu;
      return;
    }
    auto *btn = il::read_field<Il2CppObject *>(self, g.t.o_start);
    int interactable = button_interactable(g.t, btn);
    LOGI("autoround: TitleScreen is live: OpenAnimationFinished=%d playButtonClicked=%d startButton=%s interactable=%d",
         il::read_field<bool>(self, g.t.o_open) ? 1 : 0, il::read_field<bool>(self, g.t.o_clicked) ? 1 : 0,
         btn != nullptr ? "set" : "null", interactable);
    return;
  }
  if (!g.t.ok) return;
  if (now - g.title_first_ms >= kTitleWaitMs) return give_up("title screen not ready");
  if (now - g.title_first_ms < kTitleDelayMs) return;
  if (!il::read_field<bool>(self, g.t.o_open) || il::read_field<bool>(self, g.t.o_clicked)) return;
  auto *btn = il::read_field<Il2CppObject *>(self, g.t.o_start);
  if (btn == nullptr) return;
  int inter = button_interactable(g.t, btn);
  if (inter == 0) return;
  g.clicked = true;  // one-shot: set before the call
  g.click_ms = now;
  LOGI("autoround: tapping Start: OpenAnimationFinished=1 playButtonClicked=0 startButton=set interactable=%d "
       "after %lld ms",
       inter, static_cast<long long>(now - g.title_first_ms));
  if (!il::invoke(g.t.m_click, self, nullptr)) return give_up("TitleScreen::OnPlayButtonClicked threw");
  g.state = State::WaitMenu;
  LOGI("autoround: OnPlayButtonClicked returned; waiting for MainMenu");
}

// The after-click deadline: MainMenu must show up within kAfterClickMs of the Start click. Checked from every hook the
// driver owns (title, menu, in-game) so a give-up is always logged.
void check_after_click_deadline(int64_t now) {
  if (g.state != State::WaitMenu) return;
  if (g.clicked && g.menu_first_ms == 0 && g.click_ms != 0 && now - g.click_ms >= kAfterClickMs)
    give_up("MainMenu did not appear within 60 s of the Start click");
}

// ---- Hooks ----
// Shares the menu hook with the self-test when that is built (never hook one target twice).
ZOMG_HOOK(AutoMenuUpdate, void, (Il2CppObject * self, const MethodInfo *mi)) {
  orig(self, mi);
  on_menu_update();
  zomg::xr::on_menu_update();  // XR route-A probes, once; no-op unless debug.zomg.xr is set
}

ZOMG_HOOK(AutoInGameUpdate, void, (Il2CppObject * self, const MethodInfo *mi)) {
  orig(self, mi);
  if (g.state == State::WaitMenu) {
    check_after_click_deadline(now_ms());
    return;
  }
  if (g.state != State::Loaded && g.state != State::Running) return;
  Ctx &c = g.c;
  if (self == nullptr || !c.resolved) return;
  int64_t now = now_ms();
  if (g.state == State::Loaded && now - g.loaded_ms >= kLoadedMs) {
    give_up("match did not start within 120 s");
    return;
  }
  if (g.state == State::Running) {
    if (g.started) monitor(c, self, now);
    return;
  }
  if (!il::read_field<bool>(self, c.g_init) || !il::read_field<bool>(self, c.g_started)) {
    g.ready_since_ms = 0;
    return;
  }
  if (g.ready_since_ms == 0) {
    g.ready_since_ms = now;
    LOGI("autoround: InGame initialised and matchStarted; waiting %lld ms", static_cast<long long>(kMatchDelayMs));
    return;
  }
  if (now - g.ready_since_ms < kMatchDelayMs) return;
  drive_match(c, self);
}

// Probes: log only, never per frame.
ZOMG_HOOK(ProbeLoadGame, void, (Il2CppObject * self, Il2CppObject *coop, Il2CppObject *replay, Il2CppObject *save,
                                bool replayRec, bool overwritten, const MethodInfo *mi)) {
  LOGI("autoround: probe UI.LoadGame coop=%p replay=%p save=%p requiresReplayRecording=%d wasSaveOverwritten=%d",
       static_cast<void *>(coop), static_cast<void *>(replay), static_cast<void *>(save), replayRec ? 1 : 0,
       overwritten ? 1 : 0);
  orig(self, coop, replay, save, replayRec, overwritten, mi);
}

ZOMG_HOOK(ProbeStartMatch, void, (Il2CppObject * self, Il2CppObject *save, bool overwritten, const MethodInfo *mi)) {
  LOGI("autoround: probe InGame.StartMatch save=%p wasSaveOverwritten=%d", static_cast<void *>(save),
       overwritten ? 1 : 0);
  orig(self, save, overwritten, mi);
}

ZOMG_HOOK(ProbeMatchReady, void, (Il2CppObject * self, bool loadedSave, const MethodInfo *mi)) {
  LOGI("autoround: probe UnityToSimulation.MatchReady loadedSave=%d", loadedSave ? 1 : 0);
  orig(self, loadedSave, mi);
}

ZOMG_HOOK(ProbeBridgeStartRound, void, (Il2CppObject * self, const MethodInfo *mi)) {
  if (log_now()) LOGI("autoround: probe UnityToSimulation.StartRound");
  orig(self, mi);
}

ZOMG_HOOK(ProbeModeSelected, void, (Il2CppObject * self, Il2CppString *mode, bool overwritten, const MethodInfo *mi)) {
  LOGI("autoround: probe ModeScreen.OnModeSelected mode='%s' wasSaveOverwritten=%d", il::to_utf8(mode).c_str(),
       overwritten ? 1 : 0);
  orig(self, mode, overwritten, mi);
}

ZOMG_HOOK(ProbeLoadMap, void, (Il2CppObject * self, Il2CppString *mapId, const MethodInfo *mi)) {
  LOGI("autoround: probe MapSelectScreen.LoadMap mapId='%s'", il::to_utf8(mapId).c_str());
  orig(self, mapId, mi);
}

ZOMG_HOOK(AutoTitleUpdate, void, (Il2CppObject * self, const MethodInfo *mi)) {
  orig(self, mi);
  if (g.state == State::WaitMenu) {  // after the click, MainMenu must show up in time
    check_after_click_deadline(now_ms());
    return;
  }
  if (g.state != State::WaitTitle || self == nullptr) return;  // cheap exit
  drive_title(self);
}

// Account/consent tripwire: log only, never dismiss. Fires only matter while the driver is active.
void tripwire(const char *which) {
  if (!driver_active()) return;
  LOGW("autoround: WARN account/consent popup shown: PopupScreen.%s", which);
  give_up("account/consent popup shown");
}
ZOMG_HOOK(TripLoginRequired, void, (Il2CppObject * self, const MethodInfo *mi)) {
  tripwire("ShowLoginRequiredPopup");
  orig(self, mi);
}
ZOMG_HOOK(TripLoginReminder, void, (Il2CppObject * self, const MethodInfo *mi)) {
  tripwire("ShowLoginReminder");
  orig(self, mi);
}
ZOMG_HOOK(TripAmazonKidsLogin, void, (Il2CppObject * self, const MethodInfo *mi)) {
  tripwire("ShowAmazonKidsLoginPopup");
  orig(self, mi);
}
// These two return a generic type (unresolved in the metadata). Declared as a pointer: install() refuses if the
// game type turns out to be a value type, so it can never mis-forward a struct return.
ZOMG_HOOK(TripArcadeData, Il2CppObject *, (Il2CppObject * self, const MethodInfo *mi)) {
  tripwire("ShowArcadeDataConsentPopup");
  return orig(self, mi);
}
ZOMG_HOOK(TripArcadeAnalytics, Il2CppObject *, (Il2CppObject * self, const MethodInfo *mi)) {
  tripwire("ShowArcadeAnalyticsConsentPopup");
  return orig(self, mi);
}

// Title identification probes: INFO once each, so a manual tap shows which method runs. Log only.
// (Never act on OnIvePlayedBeforeButtonClicked: it is the account flow.)
ZOMG_HOOK(ProbeTitlePlay, void, (Il2CppObject * self, const MethodInfo *mi)) {
  if (calls() == 1) LOGI("autoround: probe TitleScreen.OnPlayButtonClicked");
  if (g.state == State::WaitTitle && !g.clicked) {  // manual tap: start the after-click deadline
    g.clicked = true;
    g.click_ms = now_ms();
    g.state = State::WaitMenu;
    LOGI("autoround: Start tapped by hand; waiting for MainMenu");
  }
  orig(self, mi);
}
ZOMG_HOOK(ProbeTitleTransition, void, (Il2CppObject * self, const MethodInfo *mi)) {
  if (calls() == 1) LOGI("autoround: probe TitleScreen.TransitionToMainMenu");
  orig(self, mi);
}
ZOMG_HOOK(ProbeTitleSkipAnim, void, (Il2CppObject * self, const MethodInfo *mi)) {
  if (calls() == 1) LOGI("autoround: probe TitleScreen.SkipTitleAnimClicked");
  orig(self, mi);
}
ZOMG_HOOK(ProbeTitleIvePlayed, void, (Il2CppObject * self, const MethodInfo *mi)) {
  if (calls() == 1) LOGI("autoround: probe TitleScreen.OnIvePlayedBeforeButtonClicked (log only)");
  orig(self, mi);
}
ZOMG_HOOK(ProbeTitleStart, void, (Il2CppObject * self, const MethodInfo *mi)) {
  if (calls() == 1) LOGI("autoround: probe TitleScreen.Start");
  orig(self, mi);
}

}  // namespace

void note_menu_hook(bool installed) {
  if (g.state != State::WaitMenu && g.state != State::WaitTitle) return;
  if (!installed) {
    LOGW("autoround: the self-test MainMenu::Update row did not install; the driver cannot start");
    g.state = State::GaveUp;
  }
}

void on_menu_update() {
  if (g.state == State::WaitMenu) {
    check_after_click_deadline(now_ms());
    if (g.state != State::WaitMenu) return;
  }
  if (g.state == State::Loaded) {  // menu still up after LoadGame: enforce the deadline here too
    if (now_ms() - g.loaded_ms >= kLoadedMs) give_up("match did not start within 120 s");
    return;
  }
  if (g.state == State::WaitTitle) {  // the user tapped Start by hand (or the title hook missed it)
    LOGI("autoround: MainMenu reached while waiting for the title screen");
    g.state = State::WaitMenu;
  }
  if (g.state != State::WaitMenu) return;  // cheap exit; also covers the gate being off
  int64_t now = now_ms();
  if (g.menu_first_ms == 0) {
    g.menu_first_ms = now;
    if (g.cfg.menu_only) {
      g.state = State::Done;  // driver never acts again; the hook keeps forwarding to xr::on_menu_update()
      LOGI("autoround: menu mode: reached main menu; stopping");
      return;
    }
    LOGI("autoround: MainMenu is live; starting in %lld ms", static_cast<long long>(kMenuDelayMs));
    return;
  }
  if (now - g.menu_first_ms < kMenuDelayMs) return;
  if (!g.c.resolved && !resolve(g.c)) return give_up("lookup failed");
  drive_menu(g.c);
}

void note_cash(const void *sim, int32_t index, double value) {
  (void)value;
  if (!driver_active()) return;  // gate off or driver finished: no-op
  if (g.reading) return;  // our own GetCash call from read_sim
  g_obs_idx.store(index, std::memory_order_relaxed);
  g_obs_sim.store(sim, std::memory_order_relaxed);
}

void on_round_end(Il2CppObject *sim, int round, int highest) {
  if (g.state != State::Running || !g.started || g.round_end_logged) return;
  if (sim == nullptr || static_cast<const void *>(sim) != g.match_sim) return;
  g.round_end_logged = true;
  SimVals v;
  if (read_sim(g.c, sim, &v)) {
    char cash[32];
    fmt_cash(v, cash, sizeof(cash));
    LOGI("autoround: first RoundEnd round=%d highest=%d health=%.0f cash=%s simRound=%d", round, highest,
         static_cast<double>(v.health), cash, v.round);
  } else {
    LOGI("autoround: first RoundEnd round=%d highest=%d (simulation not readable)", round, highest);
  }
}

void install_hooks() {
  std::string mode = get_prop("debug.zomg.autoround");
  if (mode != "1" && mode != "menu") return;  // gate off: nothing installed, nothing logged
  g.cfg.on = true;
  g.cfg.menu_only = mode == "menu";
  std::string map = get_prop("debug.zomg.autoround.map");
  if (!map.empty()) g.cfg.map = map;
  g.cfg.difficulty = get_prop("debug.zomg.autoround.difficulty");
  if (g.cfg.menu_only) LOGI("autoround: enabled in menu mode (title -> main menu only; no match will be started)");
  else LOGI("autoround: enabled (map='%s' difficulty='%s' mode=Standard)", g.cfg.map.c_str(),
       g.cfg.difficulty.empty() ? "(game default Easy)" : g.cfg.difficulty.c_str());
  g.state = State::WaitTitle;

  const char *menu_ns = "Assets.Scripts.Unity.UI_New.Main";
  // The self-test's MainMenu::Update hook calls on_menu_update(); install ours only without it.
  bool menu_ok = ZOMG_SELFTEST ? true : hk::install<AutoMenuUpdate>({menu_ns, "MainMenu", "Update", 0});
  if (!ZOMG_SELFTEST) zomg::xr::note_menu_hook(menu_ok);  // our hook also runs the XR probes
  bool match_ok = hk::install<AutoInGameUpdate>({kNsInGame, "InGame", "Update", 0});
  if (!menu_ok || !match_ok) {
    LOGE("autoround: driver hooks not installed (menu=%d match=%d); driver disabled", menu_ok ? 1 : 0,
         match_ok ? 1 : 0);
    g.state = State::GaveUp;
  }
  // The title hook is not essential: without it the driver waits for a manual tap and continues from MainMenu.
  if (!hk::install<AutoTitleUpdate>({kNsScenes, "TitleScreen", "Update", 0}) && g.state == State::WaitTitle) {
    LOGW("autoround: TitleScreen::Update hook not installed; tap Start by hand");
    g.state = State::WaitMenu;
  }
  hk::install<ProbeTitlePlay>({kNsScenes, "TitleScreen", "OnPlayButtonClicked", 0});
  hk::install<ProbeTitleTransition>({kNsScenes, "TitleScreen", "TransitionToMainMenu", 0});
  hk::install<ProbeTitleSkipAnim>({kNsScenes, "TitleScreen", "SkipTitleAnimClicked", 0});
  hk::install<ProbeTitleIvePlayed>({kNsScenes, "TitleScreen", "OnIvePlayedBeforeButtonClicked", 0});
  hk::install<ProbeTitleStart>({kNsScenes, "TitleScreen", "Start", 0});
  hk::install<TripLoginRequired>({kNsPopups, "PopupScreen", "ShowLoginRequiredPopup", 0});
  hk::install<TripLoginReminder>({kNsPopups, "PopupScreen", "ShowLoginReminder", 0});
  hk::install<TripAmazonKidsLogin>({kNsPopups, "PopupScreen", "ShowAmazonKidsLoginPopup", 0});
  hk::install<TripArcadeData>({kNsPopups, "PopupScreen", "ShowArcadeDataConsentPopup", 0});
  hk::install<TripArcadeAnalytics>({kNsPopups, "PopupScreen", "ShowArcadeAnalyticsConsentPopup", 0});
  // Probes are independent: a failed one is logged by install() and skipped.
  hk::install<ProbeLoadGame>({kNsUiNew, "UI", "LoadGame", 5});
  hk::install<ProbeStartMatch>({kNsInGame, "InGame", "StartMatch", 2});
  hk::install<ProbeMatchReady>({kNsBridge, "UnityToSimulation", "MatchReady", 1});
  hk::install<ProbeBridgeStartRound>({kNsBridge, "UnityToSimulation", "StartRound", 0});
  hk::install<ProbeModeSelected>({"Assets.Scripts.Unity.UI_New.Main.ModeSelect", "ModeScreen", "OnModeSelected", 2});
  hk::install<ProbeLoadMap>({"Assets.Scripts.Unity.UI_New.Main.MapSelect", "MapSelectScreen", "LoadMap", 1});
}

}  // namespace zomg::autoround

#endif  // ZOMG_DEV_AUTOROUND
