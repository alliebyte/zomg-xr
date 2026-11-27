#!/usr/bin/env python3
"""Fetch the Khronos OpenXR loader for Android at a pinned version, verify it, and cache it under build/cache/.

Nothing here is committed to git. The AAR is checked against a pinned SHA-256 (and the Maven SHA-1), and
the extracted libopenxr_loader.so against its own pinned SHA-256. Any mismatch aborts with a clear message.

Cache layout (build/cache/):
  openxr_loader_for_android-1.1.53.aar
  openxr-1.1.53/libopenxr_loader.so      arm64-v8a loader, packaged into the split by patch_apk.py --immersive
  openxr-1.1.53/LICENSE                  from the AAR
  openxr-1.1.53/include/                 prefab headers (openxr.h, openxr_platform.h, ...) for the native build

The LICENSE (LICENSE_SHA256) and the headers (HEADER_SHA256) are pinned too, with hashes taken from the
hash-checked AAR: they are checked when extracted and again every time the cache is reused, so an edited or
partial cache is rebuilt from the AAR.

  python3 tools/openxr_loader.py           fetch (if needed), verify, print the cache directory
  python3 tools/openxr_loader.py --check   verify the existing cache only; never downloads (build_native.sh)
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
LICENSE_SHA256 = "cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30"  # from the pinned AAR
# SHA-256 of every header under INCLUDE_PREFIX, taken from the AAR pinned above (path relative to include/).
HEADER_SHA256 = {
    "openxr/openxr.h": "6583dbced9d84b46f493d8de4f8500723eb72b0a01a385172e1ad43e0fc4b319",
    "openxr/openxr_loader_negotiation.h": "07af7fb1a156b42ad0aba72b9fbd812b24a8ee2e3fb24e80d4ae31cdcc96b6bb",
    "openxr/openxr_platform.h": "e5576a710cbfb648419a3da2ed1395bce57adf96893b776e61e1546603d56b66",
    "openxr/openxr_platform_defines.h": "59a5369c34013beeea505aa0465768acad558ac016bab3320780e2a653a07bfb",
    "openxr/openxr_reflection.h": "c81b01e3cebc8a28a843ae463d702dd990a567065e9342802650429b2daa9527",
    "openxr/openxr_reflection_parent_structs.h": "89536a7da2087bc3947e8bad689bd1315e51dd59254aa49540a6f8ecede4356b",
    "openxr/openxr_reflection_structs.h": "38ad3904549530bfa1c5b84085209b1791e8936c5f7a67f8491a69ead80c9250",
}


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


def _check_license(path: Path) -> None:
    got = _digest(path, "sha256")
    if got != LICENSE_SHA256:
        raise LoaderError(f"{path}: LICENSE does not match the pinned AAR\n  expected sha256 {LICENSE_SHA256}\n"
                          f"  got      {got}")


def _check_headers(include: Path) -> None:
    """The include/ tree must hold exactly the pinned headers, byte for byte."""
    if not include.is_dir():
        raise LoaderError(f"{include}: missing")
    found = {p.relative_to(include).as_posix() for p in include.rglob("*") if p.is_file()}
    if found != set(HEADER_SHA256):
        extra = sorted(found - set(HEADER_SHA256))
        missing = sorted(set(HEADER_SHA256) - found)
        raise LoaderError(f"{include}: header set differs from the pinned AAR (missing {missing}, unexpected {extra})")
    for rel, want in HEADER_SHA256.items():
        got = _digest(include / rel, "sha256")
        if got != want:
            raise LoaderError(f"{include / rel}: sha256 mismatch\n  expected {want}\n  got      {got}")


def cache_path(cache_dir: Path) -> Path:
    return cache_dir / f"openxr-{VERSION}"


def check(cache_dir: Path) -> Path:
    """Verify an existing cache (loader, LICENSE, headers) without downloading. Raises LoaderError."""
    out = cache_path(cache_dir)
    for f in (out / "LICENSE", out / "libopenxr_loader.so"):
        if not f.is_file():
            raise LoaderError(f"{f}: missing")
    _check_so(out / "libopenxr_loader.so")
    _check_license(out / "LICENSE")
    _check_headers(out / "include")
    return out


def fetch(cache_dir: Path) -> Path:
    """Return the directory holding the verified loader (see module docstring). Downloads only if needed."""
    cache_dir.mkdir(parents=True, exist_ok=True)
    out = cache_path(cache_dir)
    try:
        return check(cache_dir)
    except LoaderError:
        pass  # missing or damaged cache: rebuild it from the AAR below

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
    _check_license(staging / "LICENSE")
    _check_headers(staging / "include")
    shutil.rmtree(out, ignore_errors=True)
    staging.replace(out)
    return out


if __name__ == "__main__":
    root = Path(__file__).resolve().parent.parent
    args = sys.argv[1:]
    if args not in ([], ["--check"]):
        sys.exit("usage: openxr_loader.py [--check]")
    try:
        if args == ["--check"]:
            print(check(root / "build/cache"))
        else:
            print(fetch(root / "build/cache"))
    except LoaderError as e:
        if args == ["--check"]:
            sys.exit(f"OpenXR loader cache check failed: {e}\nrun: python3 tools/openxr_loader.py")
        sys.exit(str(e))
