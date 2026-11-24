# 2026-11-23: M0 Foundation (done)

## What changed
- Pulled the user's own BTD6 v57.4 (arm64, from BlueStacks Air) and its asset cache into `input/` (git-ignored). Static analysis is in `docs/apk-findings.md`.
- Built a modloader for the Quest:
  - a proxy `libmain.so` and `libzomg.so`, with ShadowHook vendored
  - the patcher `tools/patch_apk.py`, which re-signs with a per-user key
  - asset restore with `tools/push_assets.sh`
- Set up the maintainer and subagents: `CLAUDE.md`, `.claude/agents/`, `.claude/settings.json`, `docs/roadmap.md`.

## Verified on the Quest 3
- The unmodded game runs without Google Play: every Play call fails without stopping the game.
- The patched game: `il2cpp_init` is hooked and 16 `Simulation` hooks are installed. In a real round, `Simulation::StartRound` then `Simulation::RoundStart` fired at 19:41:54. No crashes.
- The pushed 852 MB cache is used, with no re-download.

## Open risks
- Immersive mode and OpenXR on top of Unity's own frame loop haven't been tried (M2).
- Whether the game starts fully offline with a pushed cache hasn't been tested.

## Next
M1.1: IL2CPP helper layer.
