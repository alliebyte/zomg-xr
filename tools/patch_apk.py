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
"""
from __future__ import annotations

import argparse
import secrets
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LIB_DIR = "lib/arm64-v8a/"
SPLIT_NAME = "split_config.arm64_v8a.apk"
MOD_LIBS = {"libmain.so": "libmain.so", "libzomg.so": "libzomg.so", "libshadowhook.so": "libshadowhook.so",
            "libshadowhook_nothing.so": "libshadowhook_nothing.so"}


def build_tools() -> Path:
    base = Path.home() / "Library/Android/sdk/build-tools"
    versions = sorted((p for p in base.iterdir() if (p / "apksigner").exists()), key=lambda p: p.name)
    if not versions:
        sys.exit(f"no Android build-tools with apksigner under {base}")
    return versions[-1]


def ensure_keystore(keys_dir: Path) -> tuple[Path, str]:
    """A per-user signing key. It's a local test key, never a store/release key."""
    keys_dir.mkdir(parents=True, exist_ok=True)
    ks, pw_file = keys_dir / "zomg-user.keystore", keys_dir / "keystore.password"
    if not ks.exists():
        pw = secrets.token_urlsafe(24)
        pw_file.write_text(pw)
        pw_file.chmod(0o600)
        subprocess.run(
            ["keytool", "-genkeypair", "-keystore", str(ks), "-alias", "zomg", "-keyalg", "RSA", "-keysize", "2048",
             "-validity", "10000", "-storepass", pw, "-keypass", pw, "-dname", "CN=zomg-xr local build"],
            check=True, capture_output=True)
        print(f"created signing key {ks}")
    return ks, pw_file.read_text().strip()


def patch_split(src: Path, dst: Path, mod_dir: Path) -> None:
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


def sign(tools: Path, unsigned: Path, out: Path, ks: Path, pw: str, align: bool) -> None:
    if align:
        aligned = unsigned.with_suffix(".aligned.apk")
        subprocess.run([str(tools / "zipalign"), "-f", "-P", "16", "4", str(unsigned), str(aligned)], check=True)
        unsigned = aligned
    shutil.copyfile(unsigned, out)
    subprocess.run([str(tools / "apksigner"), "sign", "--ks", str(ks), "--ks-key-alias", "zomg",
                    "--ks-pass", f"pass:{pw}", "--key-pass", f"pass:{pw}", str(out)], check=True)
    subprocess.run([str(tools / "apksigner"), "verify", str(out)], check=True)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("apk_dir", type=Path, help="folder holding the user's base.apk and split_config.arm64_v8a.apk")
    ap.add_argument("--mod-dir", type=Path, default=ROOT / "build/native", help="folder with the built .so files")
    ap.add_argument("--out", type=Path, default=ROOT / "build/patched")
    ap.add_argument("--split-only", action="store_true",
                    help="only re-patch and re-sign the arm64 split (reuses the key); install with "
                         "adb install-multiple -r -p com.ninjakiwi.bloonstd6 build/patched/split_config.arm64_v8a.apk")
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

    tools = build_tools()
    ks, pw = ensure_keystore(args.keys)
    work = args.out / "work"
    work.mkdir(parents=True, exist_ok=True)

    patch_split(args.apk_dir / SPLIT_NAME, work / SPLIT_NAME, args.mod_dir)
    sign(tools, work / SPLIT_NAME, args.out / SPLIT_NAME, ks, pw, align=True)
    if not args.split_only:
        sign(tools, args.apk_dir / "base.apk", args.out / "base.apk", ks, pw, align=False)
    shutil.rmtree(work)
    print(f"patched {'split only' if args.split_only else 'APKs'} written to {args.out}")


if __name__ == "__main__":
    main()
