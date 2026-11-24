#!/usr/bin/env python3
"""Fetch the Khronos OpenXR loader for Android at a pinned version, verify it, and cache it under build/cache/.

Nothing here is committed to git. The AAR is checked against a pinned SHA-256 (and the Maven SHA-1), and
the extracted libopenxr_loader.so against its own pinned SHA-256. Any mismatch aborts with a clear message.

Cache layout (build/cache/):
  openxr_loader_for_android-1.1.53.aar
  openxr-1.1.53/libopenxr_loader.so      arm64-v8a loader, packaged into the split by patch_apk.py --immersive
  openxr-1.1.53/LICENSE                  from the AAR
  openxr-1.1.53/include/                 prefab headers (openxr.h, openxr_platform.h, ...) for the M2.3 build
"""
from __future__ import annotations

import hashlib
import http.client
import shutil
import sys
import urllib.request
import zipfile
from pathlib import Path, PurePosixPath

VERSION = "1.1.53"
URL = ("https://repo1.maven.org/maven2/org/khronos/openxr/openxr_loader_for_android/"
       f"{VERSION}/openxr_loader_for_android-{VERSION}.aar")
AAR_SHA256 = "8495a9cb5f792d53effbee25825557227dee2192f15455fbd2214037d0d3b97c"
AAR_SHA1 = "1dbbaba7aa3dd3a4d91873c1235c36148c8f2412"
SO_MEMBER = "jni/arm64-v8a/libopenxr_loader.so"
SO_SHA256 = "07f34aafa19f755bb84f3666a450a7cd964f579ff0b8d76a7bdea37feaf538da"
SO_SIZE = 1_597_864
INCLUDE_PREFIX = "prefab/modules/headers/include/"
LICENSE_MEMBER = "META-INF/LICENSE"


class LoaderError(Exception):
    pass


def _digest(path: Path, algo: str) -> str:
    h = hashlib.new(algo)
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _check_aar(path: Path) -> None:
    for algo, want in (("sha256", AAR_SHA256), ("sha1", AAR_SHA1)):
        got = _digest(path, algo)
        if got != want:
            raise LoaderError(f"{path.name}: {algo} mismatch\n  expected {want}\n  got      {got}")


def _check_so(path: Path) -> None:
    got = _digest(path, "sha256")
    if got != SO_SHA256 or path.stat().st_size != SO_SIZE:
        raise LoaderError(f"{path}: libopenxr_loader.so does not match the pinned build\n"
                          f"  expected sha256 {SO_SHA256} ({SO_SIZE} bytes)\n  got      {got}")


def fetch(cache_dir: Path) -> Path:
    """Return the directory holding the verified loader (see module docstring). Downloads only if needed."""
    cache_dir.mkdir(parents=True, exist_ok=True)
    out = cache_dir / f"openxr-{VERSION}"
    so = out / "libopenxr_loader.so"
    if so.exists() and (out / "LICENSE").exists() and (out / "include" / "openxr" / "openxr.h").exists():
        try:
            _check_so(so)
            return out
        except LoaderError:
            pass  # damaged cache: rebuild it from the AAR below

    aar = cache_dir / Path(URL).name
    if aar.exists():
        try:
            _check_aar(aar)
        except LoaderError:
            aar.unlink()
    if not aar.exists():
        print(f"downloading {URL}")
        tmp = aar.with_suffix(".part")
        try:
            try:
                with urllib.request.urlopen(URL, timeout=60) as r, tmp.open("wb") as f:
                    shutil.copyfileobj(r, f)
            except (OSError, http.client.HTTPException) as e:
                raise LoaderError(f"could not download the OpenXR loader: {e}") from e
            _check_aar(tmp)
            tmp.replace(aar)
        finally:
            tmp.unlink(missing_ok=True)  # no-op once moved into place

    staging = cache_dir / f"openxr-{VERSION}.tmp"
    shutil.rmtree(staging, ignore_errors=True)
    (staging / "include").mkdir(parents=True)
    with zipfile.ZipFile(aar) as z:
        names = z.namelist()
        if SO_MEMBER not in names or LICENSE_MEMBER not in names:
            raise LoaderError(f"{aar.name} lacks {SO_MEMBER} or a LICENSE file")
        # Read members by name and write to paths we build ourselves; never extractall() an untrusted archive.
        (staging / "libopenxr_loader.so").write_bytes(z.read(SO_MEMBER))
        (staging / "LICENSE").write_bytes(z.read(LICENSE_MEMBER))
        headers = 0
        for n in names:
            if n.startswith(INCLUDE_PREFIX) and not n.endswith("/"):
                rel = PurePosixPath(n[len(INCLUDE_PREFIX):])
                if ".." in rel.parts or rel.is_absolute():
                    raise LoaderError(f"suspicious path in AAR: {n}")
                dest = staging / "include" / Path(*rel.parts)
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(z.read(n))
                headers += 1
    if not headers:
        raise LoaderError(f"no prefab headers under {INCLUDE_PREFIX} in {aar.name}")
    _check_so(staging / "libopenxr_loader.so")
    shutil.rmtree(out, ignore_errors=True)
    staging.replace(out)
    return out


if __name__ == "__main__":
    root = Path(__file__).resolve().parent.parent
    try:
        print(fetch(root / "build/cache"))
    except LoaderError as e:
        sys.exit(str(e))
