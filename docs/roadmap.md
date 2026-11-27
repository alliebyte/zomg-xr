# Roadmap

Target: BTD6 **v57.4** until the project is stable and feature-complete (M7). Each milestone `mN` has its own branch, and each sub-milestone `mN.K` branches from it (see `CLAUDE.md`). A milestone merges into `main` only after the user approves its PR. Items marked ⚑ are likely design forks, where the maintainer checks in with the user before choosing.

## M0: Foundation ✅
- [x] 0.1 Pull the user's APK and asset cache; static analysis (`docs/apk-findings.md`)
- [x] 0.2 Unmodded game runs on the Quest without Google Play
- [x] 0.3 Modloader spike: proxy libmain, ShadowHook, IL2CPP name lookup, round hooks fire (`docs/spike-modloader.md`)
- [x] 0.4 Asset cache push (`tools/push_assets.sh`)

## M1: Hooking toolkit ✅
**Done when:** native-dev can hook any BTD6 method by name with a typed signature, and read or write fields, without hand-writing pointer code.
- [x] 1.1 IL2CPP helper layer: class, method and field lookup by name; field offsets; strings; static fields
- [x] 1.2 Typed hook helpers (template or macro) replacing the generic forwarder; float and value-type arguments supported. Signature-checked at install; float, double, HFA and x8-struct paths verified on device
- [x] 1.3 Turn off ShadowHook debug logging by default; set mod log levels
- [x] 1.4 Faster iteration: dev hot-load of `libzomg` (`tools/hotload.sh`, ~0.5 s, no reinstall); `--split-only` patch kept as a fallback
- [x] 1.5 A test hook that auto-starts a round, so device tests need the user less; then check `get_Health`/`GetCash`/`GetCurrentRound` hook values against the HUD. Dev driver `debug.zomg.autoround=1`; runs headset-off with keep-awake and Guardian pause; values match the HUD
- [x] 1.6 Local-only name index of the game's IL2CPP metadata (classes, methods, fields, properties, signatures) written under `input/`, so scouting is a lookup. Output never leaves the machine. Offsets are runtime-only; RVAs and images are not indexed yet

## M2: XR bring-up ✅
**Done when:** BTD6 launches as an immersive app and shows the live game camera in stereo, tracking the user's head.
- [x] 2.1 Patcher: immersive manifest changes and Meta's OpenXR loader; the app launches in VR mode. Opt-in `--immersive`; Khronos loader 1.1.53; device logs `ImmersiveAppVr`; shows loading dots until 2.3
- [x] 2.2 ⚑ Choose the route: drive Unity's built-in XR display subsystem, or render eyes from our own OpenXR session. **Route A** (user, 2026-11-27): our display provider; game in both eyes with passthrough, survives pause/resume
- [x] 2.3 OpenXR instance and session on the game's graphics context (GLES3 or Vulkan) (GLES3; Vulkan is 3.5)
- [x] 2.4 Swapchains show a test pattern in both eyes
- [x] 2.5 Game camera rendered per eye at the head pose; stable frame pacing. Auto world scale, world-locked when leaning (A3e); 72/72 steady; ~16 s runtime half rate after wake accepted
- [x] 2.6 Persistent GLES without adb extras, so launcher launches enter VR: native hook adds `-force-gles` to Unity's launch arguments (boot.config key is ignored, A3a). Interim; Vulkan provider 3.5 is the target (user, 2026-11-27)

## M3: Mixed-reality diorama
**Done when:** the map sits on a real table in passthrough, at a comfortable scale, rendered from the user's view.
- [ ] 3.1 Passthrough (`XR_FB_passthrough`) with a transparent clear; skybox and background removed
- [ ] 3.2 Diorama transform: game world scaled to about 1 m and placed in room space
- [ ] 3.3 Placement UX: pick a table surface, move, rotate and scale; persisted with spatial anchors
- [ ] 3.4 Performance: holds 72 Hz in late rounds; resolution and foveation tuning
- [ ] 3.5 Vulkan display provider (`XR_KHR_vulkan_enable2`, Unity Vulkan init interception); retires the forced GLES of 2.6

## M4: Input
**Done when:** a full round can be played with hands or controllers alone.
- [ ] 4.1 ⚑ Input model: hand pinch-ray or controller ray into the diorama (or both)
- [ ] 4.2 Replace mouse/touch rays with XR rays in placement and selection code
- [ ] 4.3 Tower placement, selection, upgrade, sell and targeting
- [ ] 4.4 Round controls: start, fast-forward, pause

## M5: UI in 3D
**Done when:** all in-game and menu UI is usable as world-space panels.
- [ ] 5.1 Convert screen-space canvases to world space at runtime
- [ ] 5.2 Panel layout: HUD and tower menus pinned to the board; menus in front of the user
- [ ] 5.3 Pointer interaction with panels; text legibility

## M6: Comfort and polish
- [ ] 6.1 Recentering, seated or standing modes, comfort settings
- [ ] 6.2 Spatial audio placement (investigate)
- [ ] 6.3 Mod settings panel

## M7: Patcher for players
**Done when:** a player with a legitimate copy can go from their APK to the MR build with one documented command, and no Ninja Kiwi files are distributed.
- [ ] 7.1 One-command patcher: detect the version, check the APK signature is unmodified, build, sign, install
- [ ] 7.2 Asset step: pull the cache from the player's own install or let the game download it
- [ ] 7.3 Player docs, safety notes (offline, use a secondary account), troubleshooting

## M8: Track latest
- [ ] 8.1 Porting procedure: re-check method names and signatures on a new version (scout checklist)
- [ ] 8.2 Version-tolerant lookups and a supported-versions table
