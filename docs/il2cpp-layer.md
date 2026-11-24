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
  - **Optional:** null if missing, so every caller has to check. On the Quest, all 34 were present (2026-11-23). `il2cpp_class_is_inited` is exported too.

## Rules for using the helpers
- `find_class` caches only hits, and logs every miss.
- `find_method(k, name, -1)` returns the first overload it finds, checking the class itself before its parents.
- Field offsets from `il2cpp_field_get_offset` are relative to the boxed object, which has a 16-byte header. Subtract 0x10 for an unboxed struct.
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

## Self-test
- It's controlled by the CMake option `ZOMG_SELFTEST`, which is on during development. Lines start with `selftest:`.
- There are two phases:
  - inside the `il2cpp_init` hook: lookups, offsets and strings only;
  - about 10 s later, on an attached thread: invoke and statics.
- 2026-11-23 on the Quest, v57.4: all checks pass. `Application` returned `unityVersion` = `6000.3.23f1`, `version` = `57.4` and `identifier` = `com.ninjakiwi.bloonstd6`.
- Field offsets are logged at runtime only. Don't record them in docs; they change with each game version.
- With the headset off, Unity's main thread stops about 9 s after launch: it uses no CPU and logs nothing. This happens with or without the mod, and is not a hang. Tests that need frames must have the headset worn, or use a pause override (investigate in 1.5).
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
- **Float and double returns** come back in v0/d0. Typed hooks (1.2) must declare the real return type.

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
