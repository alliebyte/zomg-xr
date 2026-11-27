#!/usr/bin/env python3
"""Patch a user's own BTD6 APK set so it loads the zomg-xr mod.

Runs locally on the user's machine. It ships no Ninja Kiwi files: it reads the
user's APKs, writes patched copies, and signs them with a key generated for that
user (both splits must share one signer).

What changes:
  split_config.arm64_v8a.apk
    lib/arm64-v8a/libmain.so      -> renamed to libmain_orig.so (the game's original)
    lib/arm64-v8a/libmain.so      <- our proxy
    lib/arm64-v8a/libzomg.so      <- the mod
    lib/arm64-v8a/libshadowhook.so<- hooking library
    lib/arm64-v8a/libshadowhook_nothing.so <- ShadowHook self-check helper
  base.apk: unchanged contents, re-signed only.

Opt-in --immersive (off by default; without it the output is exactly as described above):
  split_config.arm64_v8a.apk
    lib/arm64-v8a/libopenxr_loader.so <- Khronos OpenXR loader 1.1.53, downloaded at a pinned version,
                                         SHA-256 checked, cached in build/cache/ (nothing is committed)
  base.apk
    AndroidManifest.xml           <- edited so the app launches as an immersive VR app on Quest 3:
                                     VR + IMMERSIVE_HMD launcher categories, landscape orientation,
                                     focus-aware meta-data, headtracking feature, supportedDevices
                                     quest3|quest3s, OpenXR permissions and <queries>.
                                     Edited by tools/axml.py (own binary-AXML editor); resources.arsc and
                                     every other entry keep their contents unchanged, then the APK is zipaligned.
  Manifest changes need a full install (base + split); --split-only --immersive only adds the loader.

Opt-in --passthrough (needs --immersive and a full patch, not --split-only):
  base.apk
    AndroidManifest.xml           <- also gets uses-feature com.oculus.feature.PASSTHROUGH (required). Without it,
                                     Meta's runtime does not offer XR_FB_passthrough. Route A uses it with
                                     debug.zomg.xr=a (debug.zomg.xr.a.passthrough, default 1).

Opt-in --xr-provider (dev, M2.2 prototype A; needs --immersive and a full patch, not --split-only):
  base.apk
    assets/bin/Data/UnitySubsystems/ZomgXR/UnitySubsystemsManifest.json  <- NEW file, our own content: declares
                                     a Unity XR display subsystem "zomg-display" provided by libzomg.so
                                     (libraryName "zomg"). No existing entry is changed; boot.config is untouched (unless --gles).
                                     The provider only registers at runtime with debug.zomg.xr=a.
Opt-in --gles (full patch, not --split-only):
  base.apk
    assets/bin/Data/boot.config   <- the one entry is rewritten: key "force-gles" is set (added if missing), same
                                     compression as the original. Unity then starts on GLES3 without the
                                     "-e unity -force-gles" intent extra. Idempotent; fails if boot.config is absent.
  Self-test of the editor: python3 tools/axml.py --selftest <path to base.apk>
"""
from __future__ import annotations

import argparse
import os
import secrets
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))  # sibling modules, also under python3 -I
LIB_DIR = "lib/arm64-v8a/"
SPLIT_NAME = "split_config.arm64_v8a.apk"
MOD_LIBS = {"libmain.so": "libmain.so", "libzomg.so": "libzomg.so", "libshadowhook.so": "libshadowhook.so",
            "libshadowhook_nothing.so": "libshadowhook_nothing.so"}
# --xr-provider: Unity's subsystem discovery reads assets/bin/Data/UnitySubsystems/<plugin>/UnitySubsystemsManifest.json.
# "name" and the display "id" must match native/zomg/xr/xr_route_a.cpp (kPluginName, kDisplayId); "libraryName"
# is the plugin library Unity loads (lib<name>.so), which is the mod itself.
XR_PROVIDER_ENTRY = "assets/bin/Data/UnitySubsystems/ZomgXR/UnitySubsystemsManifest.json"
XR_PROVIDER_MANIFEST = (b'{\n    "name": "ZomgXR",\n    "version": "0.1.0",\n    "libraryName": "zomg",\n'
                        b'    "displays": [\n        {\n            "id": "zomg-display"\n        }\n    ]\n}\n')


def build_tools() -> Path:
    base = Path.home() / "Library/Android/sdk/build-tools"
    versions = sorted((p for p in base.iterdir() if (p / "apksigner").exists()), key=lambda p: p.name)
    if not versions:
        sys.exit(f"no Android build-tools with apksigner under {base}")
    return versions[-1]


def run_tool(name: str, argv: list[str], **kw) -> None:
    """Run a tool; on failure exit naming the tool and exit code only (argv may reference secrets' files)."""
    try:
        subprocess.run(argv, check=True, **kw)
    except subprocess.CalledProcessError as e:
        sys.exit(f"{name} failed (exit code {e.returncode})")


def ensure_keystore(keys_dir: Path) -> tuple[Path, Path]:
    """A per-user signing key. It's a local test key, never a store/release key.

    Returns (keystore, password file). The password is only ever passed to tools by file path,
    never in argv, so it can't show up in `ps` or in error output.
    """
    keys_dir.mkdir(parents=True, exist_ok=True)
    ks, pw_file = keys_dir / "zomg-user.keystore", keys_dir / "keystore.password"
    if not ks.exists():
        # Created 0600 from the start; no trailing newline (both keytool and apksigner read the first line).
        fd = os.open(pw_file, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w") as f:
            f.write(secrets.token_urlsafe(24))
        pw_file.chmod(0o600)  # in case the file pre-existed with looser permissions
        run_tool("keytool", [
            "keytool", "-genkeypair", "-keystore", str(ks), "-alias", "zomg", "-keyalg", "RSA", "-keysize", "2048",
            "-validity", "10000", "-storepass:file", str(pw_file), "-keypass:file", str(pw_file),
            "-dname", "CN=zomg-xr local build"], capture_output=True)
        print(f"created signing key {ks}")
    return ks, pw_file


def patch_split(src: Path, dst: Path, mod_dir: Path, extra_libs: dict[str, Path] | None = None) -> None:
    with zipfile.ZipFile(src) as zin, zipfile.ZipFile(dst, "w") as zout:
        names = set(zin.namelist())
        if LIB_DIR + "libmain_orig.so" in names:
            sys.exit(f"{src} looks already patched (has libmain_orig.so); use the original APK")
        for info in zin.infolist():
            # Old v1 signature files would conflict with the new signature.
            if info.filename.startswith("META-INF/") and info.filename.split(".")[-1] in ("SF", "RSA", "EC", "DSA", "MF"):
                continue
            data = zin.read(info)
            if info.filename == LIB_DIR + "libmain.so":
                info.filename = LIB_DIR + "libmain_orig.so"
            zout.writestr(info, data, compress_type=info.compress_type)
        for dest_name, built in MOD_LIBS.items():
            zout.write(mod_dir / built, LIB_DIR + dest_name, compress_type=zipfile.ZIP_DEFLATED)
        for dest_name, path in (extra_libs or {}).items():
            if LIB_DIR + dest_name in names:
                sys.exit(f"{src} already contains {dest_name}")
            zout.write(path, LIB_DIR + dest_name, compress_type=zipfile.ZIP_DEFLATED)


def edit_base_manifest(src: Path, passthrough: bool = False) -> tuple[bytes, list[str]]:
    """Parse and edit base.apk's manifest in memory. Writes nothing; exits on any problem."""
    import axml
    import immersive_manifest

    with zipfile.ZipFile(src) as zin:
        raw = zin.read("AndroidManifest.xml")
    doc = axml.Doc.parse(raw)
    if doc.serialize() != raw:
        sys.exit("manifest editor does not round-trip this manifest byte for byte; refusing to edit it")
    try:
        notes = immersive_manifest.apply(doc)
    except (immersive_manifest.AlreadyImmersive, immersive_manifest.ManifestMismatch) as e:
        sys.exit(f"--immersive: {e}")
    if passthrough:
        try:
            notes += immersive_manifest.apply_passthrough(doc)
        except (immersive_manifest.AlreadyImmersive, immersive_manifest.ManifestMismatch) as e:
            sys.exit(f"--passthrough: {e}")
    return doc.serialize(), notes


BOOT_CONFIG_ENTRY = "assets/bin/Data/boot.config"
GLES_KEY = "force-gles"


def gles_boot_config(raw: bytes) -> tuple[bytes, str]:
    """Return boot.config with `force-gles=1` set (key=value lines), and a log note. Idempotent."""
    text = raw.decode("utf-8")
    nl = "\r\n" if "\r\n" in text else "\n"
    lines = text.splitlines()
    out, found = [], False
    for ln in lines:
        if ln.split("=", 1)[0].strip() == GLES_KEY:
            if not found:
                out.append(f"{GLES_KEY}=1")
            found = True
        else:
            out.append(ln)
    note = f"{GLES_KEY} {'rewritten' if found else 'added'}; {len(lines)} lines read"
    if not found:
        out.append(f"{GLES_KEY}=1")
    return (nl.join(out) + nl).encode("utf-8"), note


def write_base_with_manifest(src: Path, dst: Path, manifest: bytes | None, new_entries: dict[str, bytes] | None = None,
                             gles: bool = False) -> None:
    """Copy base.apk with AndroidManifest.xml replaced (if given) and, with `gles`, boot.config rewritten,
    then append `new_entries` (new files only)."""
    with zipfile.ZipFile(src) as zin, zipfile.ZipFile(dst, "w") as zout:
        names = set(zin.namelist())
        for name in new_entries or {}:
            if name in names:
                sys.exit(f"{src} already contains {name}; use the original APK")
        for info in zin.infolist():
            if info.filename.startswith("META-INF/") and info.filename.split(".")[-1] in ("SF", "RSA", "EC", "DSA", "MF"):
                continue
            data = manifest if (manifest is not None and info.filename == "AndroidManifest.xml") else zin.read(info)
            if gles and info.filename == BOOT_CONFIG_ENTRY:
                data, note = gles_boot_config(data)
                print(f"gles: {BOOT_CONFIG_ENTRY}: {note}")
            zout.writestr(info, data, compress_type=info.compress_type)
        if gles and BOOT_CONFIG_ENTRY not in names:
            sys.exit(f"--gles: {BOOT_CONFIG_ENTRY} not found in {src}")
        for name, data in (new_entries or {}).items():
            # Stored, like the game's own JSON files under assets/bin/Data/; fixed timestamp for reproducible output.
            info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
            info.external_attr = 0o644 << 16
            zout.writestr(info, data, compress_type=zipfile.ZIP_STORED)


def sign(tools: Path, unsigned: Path, out: Path, ks: Path, pw_file: Path, align: bool) -> None:
    if align:
        aligned = unsigned.with_suffix(".aligned.apk")
        subprocess.run([str(tools / "zipalign"), "-f", "-P", "16", "4", str(unsigned), str(aligned)], check=True)
        unsigned = aligned
    shutil.copyfile(unsigned, out)
    run_tool("apksigner", [str(tools / "apksigner"), "sign", "--ks", str(ks), "--ks-key-alias", "zomg",
                           "--ks-pass", f"file:{pw_file}", str(out)])  # key pass defaults to the keystore pass
    # (don't also pass --key-pass file:<same file>: apksigner then reads a 2nd line and hits EOF)
    run_tool("apksigner", [str(tools / "apksigner"), "verify", str(out)])


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("apk_dir", type=Path, help="folder holding the user's base.apk and split_config.arm64_v8a.apk")
    ap.add_argument("--mod-dir", type=Path, default=ROOT / "build/native", help="folder with the built .so files")
    ap.add_argument("--out", type=Path, default=ROOT / "build/patched")
    ap.add_argument("--split-only", action="store_true",
                    help="only re-patch and re-sign the arm64 split (reuses the key); install with "
                         "adb install-multiple -r -p com.ninjakiwi.bloonstd6 build/patched/split_config.arm64_v8a.apk")
    ap.add_argument("--immersive", action="store_true",
                    help="opt-in: make the app launch as an immersive VR (OpenXR) app on Quest 3: edit the base "
                         "manifest and add the pinned, SHA-256-checked Khronos OpenXR loader to the split "
                         "(downloaded once into build/cache/). Manifest changes need a full install")
    ap.add_argument("--xr-provider", action="store_true",
                    help="dev, opt-in (needs --immersive, full patch): add our own "
                         "assets/bin/Data/UnitySubsystems/ZomgXR/UnitySubsystemsManifest.json to base.apk so Unity "
                         "can discover the route-A XR display provider in libzomg (active only with debug.zomg.xr=a)")
    ap.add_argument("--passthrough", action="store_true",
                    help="opt-in (needs --immersive, full patch): also declare uses-feature "
                         "com.oculus.feature.PASSTHROUGH (required), so Meta's runtime offers XR_FB_passthrough "
                         "(route A's passthrough background, debug.zomg.xr.a.passthrough)")
    ap.add_argument("--gles", action="store_true",
                    help="opt-in (full patch): set force-gles=1 in base.apk's assets/bin/Data/boot.config so Unity "
                         "starts on GLES3 without the '-e unity -force-gles' intent extra (route A needs GLES)")
    ap.add_argument("--cache", type=Path, default=ROOT / "build/cache", help="download cache for --immersive")
    ap.add_argument("--keys", type=Path, default=ROOT / "keys")
    args = ap.parse_args()

    for f in ((SPLIT_NAME,) if args.split_only else ("base.apk", SPLIT_NAME)):
        if not (args.apk_dir / f).exists():
            sys.exit(f"missing {args.apk_dir / f}")
    for built in MOD_LIBS.values():
        if not (args.mod_dir / built).exists():
            sys.exit(f"missing {args.mod_dir / built}; build the native code first")

    if args.split_only and not (args.keys / "zomg-user.keystore").exists():
        sys.exit("no existing signing key; run a full patch first")
    if args.xr_provider and not args.immersive:
        sys.exit("--xr-provider needs --immersive (route A runs as an immersive OpenXR app)")
    if args.xr_provider and args.split_only:
        sys.exit("--xr-provider adds a file to base.apk; run a full patch (without --split-only)")
    if args.passthrough and not args.immersive:
        sys.exit("--passthrough needs --immersive (passthrough is an OpenXR feature of the immersive app)")
    if args.passthrough and args.split_only:
        sys.exit("--passthrough changes base.apk's manifest; run a full patch (without --split-only)")

    if args.gles and args.split_only:
        sys.exit("--gles changes base.apk; run a full patch (without --split-only)")

    extra_libs: dict[str, Path] = {}
    if args.immersive:
        import openxr_loader
        try:
            extra_libs["libopenxr_loader.so"] = openxr_loader.fetch(args.cache) / "libopenxr_loader.so"
        except openxr_loader.LoaderError as e:
            sys.exit(f"--immersive: {e}")

    # Fallible work that needs nothing from --out comes first (manifest edit), then everything is built and
    # signed in a temporary directory; --out is only written once all of it has succeeded.
    manifest: tuple[bytes, list[str]] | None = None
    if args.immersive and not args.split_only:
        manifest = edit_base_manifest(args.apk_dir / "base.apk", passthrough=args.passthrough)

    tools = build_tools()
    ks, pw_file = ensure_keystore(args.keys)
    with tempfile.TemporaryDirectory(prefix="zomg-patch-") as tmp:
        work = Path(tmp)
        results: dict[str, Path] = {}
        patch_split(args.apk_dir / SPLIT_NAME, work / SPLIT_NAME, args.mod_dir, extra_libs)
        results[SPLIT_NAME] = work / ("signed-" + SPLIT_NAME)
        sign(tools, work / SPLIT_NAME, results[SPLIT_NAME], ks, pw_file, align=True)
        if not args.split_only:
            results["base.apk"] = work / "signed-base.apk"
            if manifest is not None or args.gles:
                new_entries = {XR_PROVIDER_ENTRY: XR_PROVIDER_MANIFEST} if args.xr_provider else None
                write_base_with_manifest(args.apk_dir / "base.apk", work / "base.apk",
                                         manifest[0] if manifest else None, new_entries, gles=args.gles)
                sign(tools, work / "base.apk", results["base.apk"], ks, pw_file, align=True)
            else:
                sign(tools, args.apk_dir / "base.apk", results["base.apk"], ks, pw_file, align=False)
        # Everything succeeded: publish.
        args.out.mkdir(parents=True, exist_ok=True)
        for name, path in results.items():
            shutil.copyfile(path, args.out / name)
            idsig = path.with_name(path.name + ".idsig")
            if idsig.exists():
                shutil.copyfile(idsig, args.out / (name + ".idsig"))
    for note in manifest[1] if manifest else []:
        print(f"manifest: {note}")
    if args.xr_provider:
        print(f"xr-provider: added {XR_PROVIDER_ENTRY} (route A; enable with debug.zomg.xr=a)")
    if args.split_only and args.immersive:
        print("note: --split-only --immersive added only the OpenXR loader; the manifest changes need a full "
              "install (run without --split-only, then install base.apk and the split together)")
    print(f"patched {'split only' if args.split_only else 'APKs'} written to {args.out}")


if __name__ == "__main__":
    main()
