# IL2CPP helper layer and game API notes (v57.4)

Code: `native/zomg/il2cpp_api.{h,cpp}` (exports), `il2cpp_helpers.{h,cpp}` (helpers), `selftest.{h,cpp}`.

## Exports
- `libil2cpp.so` exports **are not obfuscated**. It has 241 `il2cpp_*` symbols, read with `llvm-nm -D --defined-only`.
- These are **missing**:
  - `il2cpp_class_init`: use `il2cpp_runtime_class_init`.
  - `il2cpp_method_get_pointer`: read `MethodInfo::methodPointer` instead, which is the first field.
- These are present:
  - all of the field, string, object, property and thread functions;
  - `il2cpp_runtime_invoke`, `il2cpp_format_exception`, `il2cpp_class_get_static_field_data`;
  - `il2cpp_gc_wbarrier_set_field` and the other `il2cpp_gc_*` functions;
  - the GC handle functions, `il2cpp_gchandle_*`.
- `api::resolve()` splits the exports into two kinds:
  - **Required:** the spike's 12. If one is missing, game hooks are disabled and the game still starts.
  - **Optional:** null if missing, so every caller has to check. On the Quest, all 44 were present (2026-11-23, after M1.2). `il2cpp_class_is_inited` is exported too.

## Rules for using the helpers
- `find_class` caches only hits, and logs every miss.
- `find_method(k, name, -1)` returns the first overload it finds, checking the class itself before its parents.
- Field offsets from `il2cpp_field_get_offset` are relative to the boxed object, which has a 16-byte header. Subtract 0x10 for an unboxed struct. This also holds for fields *of* a value type: each class's offsets are relative to its own boxed start, so subtract 0x10 per nesting level. (The typed-hook extent check relies on this; it is confirmed on the device once the Vector2/Color rows install.)
- **Strings:** the fallback layout is a 16-byte header, an int32 length at 0x10, then UTF-16 characters from 0x14. The self-test confirmed that `System.String._stringLength` is at 0x10.
- **Calling managed code (statics, invoke):** do it from a hook on the game thread, or from a thread attached after startup. Never do it inside the `il2cpp_init` hook.
- **Never force a class's static constructor off the game thread.** If it fails there, IL2CPP marks the class failed for the whole session.
  - By default (`ClassInit::IfInited`), statics are read only from classes that are already set up (`il2cpp_class_is_inited`).
    - "Set up" probably does **not** mean the static constructor has run. That's unverified, so a read may return default values.
    - Prefer doing static writes from a game-thread hook.
  - `invoke` of a static method can itself run that class's static constructor. From our own thread, invoke only engine classes the game has certainly used already.
  - Forcing initialisation (`il2cpp_runtime_class_init`, which can throw) is allowed only from hooks on the game thread.
- **Threads we create:** attach with `ScopedAttach`, which detaches on exit, and name them `zomg-*`.
- **Writing a reference field** needs a GC write barrier: use `write_ref_field`, not `write_field`.

## Logging (`native/zomg/log.h`, M1.3)
- Macros: `LOGV`, `LOGD`, `LOGI`, `LOGW`, `LOGE`, tag `zomg`.
- **Compile floor:** CMake cache var `ZOMG_LOG_MIN_LEVEL` (V/D/I/W/E, default D). Calls below it compile out, and their arguments aren't evaluated, so never put side effects in a log argument. The value sticks in `build/cmake`'s cache: change it with `cmake -DZOMG_LOG_MIN_LEVEL=I build/cmake`. Player builds (M7) should use I.
- **Runtime level:** default I. Read once at libzomg load from `debug.zomg.loglevel` (v|d|i|w|e). An unknown value logs a WARN and uses I.
- **ShadowHook debug:** off by default. Set `debug.zomg.shdebug` to `1` to turn it on (this is `shadowhook_init`'s second argument).
- Both properties are read once, so force-stop and relaunch after `adb shell setprop`.
- **Clearing a property:** `adb shell setprop NAME ""` does nothing, because adb drops the empty argument. Quote it for the device shell: `adb shell "setprop NAME ''"`.
- Verified on the Quest (2026-11-24): the app *can* read `debug.*` properties under SELinux, and there was no `avc: denied` line.
- At default settings ShadowHook logs exactly one line: its init line, at E, ending `debuggable: false`. With `shdebug=1` it logs about 300 lines.
- A default run shows one E line, `field_offset: instance is static`. The self-test triggers it on purpose with its `InGame.instance` control. That's expected.
- One of the first `zomg` lines always shows the effective settings (only an invalid-level WARN can come before it): `log: level=I floor=D shadowhook_debug=0 (props: loglevel='', shdebug='')`.
- **Level policy:**
  - DEBUG: per-call output (hook fires, timed getters, `selftest: PASS`, lookup successes, expected refusals).
  - INFO: one-line summaries (`hooks: N installed`, `selftest: init done`, il2cpp_init, install results).
  - WARN/ERROR: anything that failed or was skipped.
- **Tests that look for `PASS` or `fired` lines** must set `debug.zomg.loglevel d` first.

## Self-test
- It's controlled by the CMake option `ZOMG_SELFTEST`, which is on during development. Lines start with `selftest:`.
- There are two phases:
  - inside the `il2cpp_init` hook: lookups, offsets and strings only;
  - about 10 s later, on an attached thread: invoke and statics.
- 2026-11-23 on the Quest, v57.4: all checks pass. `Application` returned `unityVersion` = `6000.3.23f1`, `version` = `57.4` and `identifier` = `com.ninjakiwi.bloonstd6`.
- Field offsets are logged at runtime only. Don't record them in docs; they change with each game version.
- With the headset off, Unity's main thread stops about 9 s after launch: it uses no CPU and logs nothing. This happens with or without the mod, and is not a hang. Tests that need frames must have the headset worn, or use a pause override (investigate in 1.5).
- Load time varies: in one run the menu hook fired 47 s after launch; in another it hadn't fired 100 s after launch while `UnityMain` was still busy. Capture for at least 2 min when a test needs the menu.
- **Capture logcat from before launch.** When frames aren't being displayed, the game floods `BufferQueueProducer: Waiting for available buffer`, and the logcat buffer then holds only about 70 s. A later `logcat -d` won't contain the startup `zomg` lines.
- `debuggerd -b` needs root on the Quest. To check whether threads are progressing, sample `/proc/<pid>/task/*/stat`.

## Game API names (Assembly-CSharp)
- **Path to the live simulation:** `Assets.Scripts.Unity.UI_New.InGame.InGame.instance` (static) → `.bridge` (`Assets.Scripts.Unity.Bridge.UnityToSimulation`) → `.simulation` (`Assets.Scripts.Simulation.Simulation`).
  - `InGame` also has a static `get_Bridge()`.
  - `InGame.instance` is null outside a match.
- **`KonFuze` fields:** `Simulation`'s health, shield, revives, maxHealth, startingHealth and cashSpent fields are of type `Assets.Scripts.Utils.KonFuze`, an obfuscating wrapper struct. Don't read them as raw values; use the getters below.
- **Setters** such as `set_Health` and `SetCash` are for offline single-player matches only. Never use them in co-op, races, bosses or any other online mode (CLAUDE.md guardrail).
- **`Simulation` getters** (all instance methods):
  - `get_Health()→float`, `set_Health(float)`, `get_MaxHealth()→float`, `get_Revives()→int`
  - `GetCash(int cashIndex)→double`, `TotalCash()→double`, `SetCash(double,int)`
  - `GetCurrentRound()→int`, `GetSpawnedRound()→int`, `GetEndRound()→int`
  - `StartRound()`, `RoundStart(int)`, `RoundEnd(int round, int highestCompletedRound)`
  - `get_GameOver()→bool`, `get_gameWon()→bool`
- **Plain `Simulation` fields:** `gameStarted`, `gameLost`, `sandbox` (bool); `lastSetHealth` (float); `cachedTierCount` (int).
- **Plain `InGame` fields:** `lastSetHealth`, `lastSetCash`, `lastSetRound`, `currentRoundId` (int); `matchStarted`, `matchWon`, `matchLost`, `initialised` (bool).
- **Engine:** `UnityEngine.Application` (UnityEngine.CoreModule) has static getters `get_unityVersion`, `get_version`, `get_identifier` and `get_productName`, all returning String.
- **Float and double returns** come back in v0/d0. Typed hooks must declare the real return type (the signature check enforces it).
- Confirmed single-overload instance methods (index): `RoundStart(Int32 spawnedRound)`, `RoundEnd(Int32 round, Int32 highestCompletedRound)`, `get_Health()→Single`, `GetCash(Int32 cashIndex)→Double`, `GetCurrentRound()→Int32`.

## Typed hooks (`native/zomg/hook.h`, M1.2)
Declare the hook with the exact signature IL2CPP compiled: instance `Ret(Self*, Args..., const MethodInfo*)`, static `Ret(Args..., const MethodInfo*)`. Every compiled managed method, including UnityEngine icall wrappers, takes the trailing hidden `const MethodInfo*`; pass it through unchanged. The compiler then handles AAPCS64: floats/doubles in v-registers, HFAs in s-registers, large structs by reference and x8 returns.
```cpp
struct Simulation;  // opaque
ZOMG_HOOK(SimGetCash, double, (Simulation * self, int32_t cashIndex, const MethodInfo *mi)) {
  double c = orig(self, cashIndex, mi);                  // typed original
  if (log_now()) LOGD("GetCash(%d)=%.2f", cashIndex, c);  // first 5 calls, then every 600th
  return c;
}
// static: ZOMG_STATIC_HOOK(Name, Ret, (Args..., const MethodInfo *mi))
zomg::hook::install<SimGetCash>({"Assets.Scripts.Simulation", "Simulation", "GetCash", 1});
// same-count overloads: Target{"Ns","Klass","Method",2}.types({"System.Int32", ""})   ("" = any)
zomg::hook::log_summary();  // "hooks: N installed, M skipped"
```
- **Types:** `int32_t` etc. (width must match; sign ignored), `float`, `double`, `bool`, `char16_t`, pointers for every reference type (string, class, array) and for ref/out params. Enums map to their underlying type. No C++ references.
- **Structs** must be trivially copyable and declare their identity and register class; omitting either is a compile error:
  ```cpp
  struct Vector2 {
    static constexpr const char *kIl2cppName = "UnityEngine.Vector2";      // exact IL2CPP name
    static constexpr zomg::hook::Hfa kHfa{zomg::hook::Elem::Float, 2};     // {Elem::None, 0} if not an HFA
    float x, y;
  };
  ```
  `install()` compares the name, then the size, then the HFA kind and count against a walk of the game type's instance fields (nested value types included). Explicit-layout value types are always refused: IL2CPP emits them as padded unions, so they are never HFAs. Known limits:
  - Fixed buffers and `[StructLayout(Size=N)]` structs are padded unions too. They are refused when N is larger than the fields, but not reliably detected when it's equal.
  - A struct with zero instance fields counts as non-HFA (IL2CPP gives it a byte of padding).
  - On the C++ side, `kHfa` is checked at compile time: an HFA must brace-initialise from exactly N floats or doubles with no narrowing, and a 1–4 float/double struct can't declare `{None, 0}`.
  - Write HFA mirrors as plain structs of `float` or `double`. Arrays, nested float structs and float-only bases are fine. Unions, anonymous union members and members with converting constructors can still fool the compile-time check, or make the `{None, 0}` check wrongly reject a non-HFA (compile error only), so don't use them. Empty bases and `[[no_unique_address]]` members are refused even though they are real HFAs.
  - On the game side, unknown field types (generic placeholders, TYPEDBYREF) refuse the hook. IL2CPP fixed buffers (`<x>e__FixedBuffer`) are refused by the size and count checks.
- **ABI by type (AAPCS64 rule):** Vector2, Vector3, Quaternion, Color, Rect are float HFAs (s0–s3). Matrix4x4 (64 B), Ray and Bounds (24 B) are not HFAs: passed by reference, returned via x8.
- **`install()` refuses and logs** (tag `zomg`, game unaffected) on: class/method not found, ambiguous overload (also `params=-1` with several overloads), generic method, static/instance mismatch, param count, return/param type mismatch, struct identity/size/HFA mismatch, explicit-layout struct, null `methodPointer`, target already hooked, hook struct already used for another target (one target per hook struct), ShadowHook error. A mismatch logs the reason plus `declared <sig>` and `game <sig>`. It fails closed if any needed export is missing: `il2cpp_type_is_byref`, `il2cpp_class_is_enum`, a size export, `il2cpp_method_is_instance` or `_get_flags`, `il2cpp_class_enum_basetype` for enums, `il2cpp_class_is_valuetype` for generic instances, and for structs `il2cpp_class_get_flags`, `_get_fields`, `il2cpp_field_get_flags`, `_get_type`, `il2cpp_class_from_type`.
- `verify<H>()` runs the same checks without hooking. `Options::unchecked_types` skips only the type comparison and logs a WARN: last resort.
- **Throttles:** `log_now(first=5, every=600)` counts calls; `log_timed(first=5, interval_ms=2000)` logs the first calls then at most once per interval. Use `log_timed` for anything that can run more than once a frame (the `Simulation` getters do).
- `ZOMG_HOOK` goes at namespace scope; one hook struct per target (static storage). The macro injects `orig`, `calls`, `log_now`, `log_timed`, `stats` and `kName`; don't name a parameter after them.
- **Install from the `il2cpp_init` hook.** Installing later while another thread may run the target is unsafe: ShadowHook's 16-byte patch isn't atomic. (ShadowHook does store `orig` before patching, so a hook never runs with a null `orig`.)
- **Managed exceptions** are C++ exceptions and unwind through hook bodies. Don't mark bodies `noexcept`, don't `catch(...)`, and hold no state that needs cleanup across `orig()`.
- **Hooks that change values** must first check the match is offline single-player: the `Simulation` hooks also run in co-op and online modes.
- **Self-test:** `native/zomg/hook_selftest.cpp` has signature controls, verified but never hooked: accepts for `get_Health` as float and `Int32.TryParse(String, out Int32)` with a pointer; expected rejects for wrong return type, static, extra parameter, struct size, HFA class, struct identity, HFA element type, and an out parameter declared by value. Results count toward `selftest: init done`. It also has a table of menu-time hooks, one per ABI shape, each logging `selftest: hook <name> fired arg=...` at DEBUG (set `debug.zomg.loglevel d` to see them):
  - `MainMenu::Update()` (control and liveness probe: logs every 5 s with `calls=` while the menu is live)
  - `AudioFactory::UpdateDelayedTasks(Single)`
  - double returns: `NativeInputRuntime::get_currentTime()` (instance), `InputState::get_currentTime()` (static), `Time::get_realtimeSinceStartupAsDouble()` (static). They replaced `Time::get_timeAsDouble`, which never ran at the menu.
  - `RectTransform::set_anchoredPosition(Vector2)`
  - `Graphic::set_color(Color)` (UnityEngine.UI)
  - `Camera::get_projectionMatrix()→Matrix4x4` (x8 return)
  - `GameObject::SetActive(Boolean)`
  - `Object::set_name(String)`
  - 2026-11-23 on the Quest (first 8-row table): all 8 install and 7 fire at the menu with plausible values. `Time::get_timeAsDouble` never fired there.
  - 2026-11-23, 10-row table: `init done, 39 passed`, `16 installed`, optional exports `44/44`. Both input-system clocks fired within 4 s of launch, and their d0 returns track wall time exactly (Δret 5.3928 s over Δwall 5.393 s). `get_realtimeSinceStartupAsDouble` didn't fire.
  - A row that installs but never logs `fired` may not have run, or IL2CPP's C++ may have inlined or identical-code-folded it into its callers.
- Index tip: anchor queries as `'^Ns\.Type::Name\('` without `--type`. A `--type` regex with alternation can return "no matches".

## Metadata (v39) notes for local tooling
These are facts about the v39 *file format*, from the scout's own parser; Il2CppDumper and Cpp2IL handle v39 poorly. No game content is recorded here. Parsers and their output stay local (`input/` or a scratch dir), never in git.
- **Header:** after `magic, version` comes a list of (offset, size, count) triples. Their positions are:
  - strings 2
  - methods 5
  - parameters 10
  - fields 11
  - typeDefinitions 19
- **Entry sizes (bytes):** field 12, method 32, property 20, parameter 12, typedef 82. Members are packed.
- **Field types:**
  - The type table is sorted by name and contains variants of each type with different attributes.
  - To map a field's type index to its typedef, take the typedef with the largest by-value index ≤ the field's index.
  - This is wrong for generic instances and arrays.
- **Runtime-only facts:** whether a field is static, and field offsets, aren't in the metadata. Get them at runtime.
- **Method entries (32 bytes):**
  - return type: u16 at +6, plus a high bit in the u16 at +8 (type indices exceed 65535);
  - parameter start: i32 at +14;
  - flags: u16 at +24;
  - parameter count: u16 at +30.
- **Typedef entries (82 bytes):**
  - flags: u32 at +22, followed by i32 field, method, event and property starts;
  - token: at +78 (it restarts per image).
- **Type table:** generic instances, arrays and pointers come before the first typedef entry. Any index below it is unresolved. From the first typedef on, each typedef is followed by its attribute and byref variants.
- **Properties:** the getter and setter are method indices relative to the type's first method.
- **Images (unresolved):**
  - Image rows are 36 bytes. Their (start, count) pair covers custom-attribute ranges, not types.
  - No typedef entry carries an image index.
  - Type-to-assembly mapping needs another table or runtime `Il2CppImage` data.
- **Method RVAs:** not indexed. They need `Il2CppCodeRegistration` and `Il2CppMetadataRegistration` parsing in `libil2cpp.so`.

## Local name index (`tools/il2cpp_index.py`, M1.6)
It builds a searchable index of every type, field, method and property in the game's metadata, with signatures and parameter names, in about 1.3 s. Output is about 128 MB under `input/<ver>/index/`, which git ignores; the tool refuses any other location. It doesn't include field offsets, images, generic arguments or RVAs.
```bash
python3 -I tools/il2cpp_index.py build input/btd6-57.4/data/il2cpp/Metadata/global-metadata.dat
python3 -I tools/il2cpp_index.py query '::GetCash\(' --kind method --type Simulation
python3 -I tools/il2cpp_index.py query 'instance' --kind field --type InGame --limit 20
```
- Line formats in `index.txt`:
  - method: `Ns.Type::Name(T p) -> Ret [method]`, or `[method static]` for static methods
  - field: `Ns.Type::name : T [field]`
  - property: `Ns.Type::Name : T [property]`
  - type: `Ns.Type : Parent [type]`
- Nested types are written `Outer/Inner`, and unresolved types `?T<n>`.
- `--type` matches a substring. Anchor the pattern with `^` when you need an exact type.
- The index is derived from the user's game files, so it must never leave the machine. Don't paste bulk query output into shared places.
