#!/usr/bin/env python3
"""Fetch the Unity XR SDK provider headers at a pinned revision, verify them, and cache them under build/cache/.

Nothing here is committed to git. The headers are Unity's Native Plugin API (Unity Companion License v1.3; the
LICENSE file is fetched with them). Unity no longer publishes the XR SDK as a separate download: the headers
ship in every Unity Editor install under <Editor>/Data/PluginAPI/XR/ (Unity's own samples include them as
"XR/IUnityXRMeshing.h"), which is a multi-GB download. So we take the copy that Google vendors, unmodified and
with Unity's LICENSE next to it, in the public Cardboard SDK repository (third_party/unity_plugin_api/), at a
pinned commit, and check every file against a pinned SHA-256. Any mismatch aborts.

The headers are a mix of Unity 2020.3-2021.2 versions (see the repo's update_unity_headers.md). That is fine for
Unity 6000.3: each interface is identified by a fixed GUID and Unity keeps supporting the older layouts.

Cache layout (build/cache/):
  unity-xr-sdk-<rev12>/include/*.h     the pinned headers (flat, as Unity's examples include them)
  unity-xr-sdk-<rev12>/LICENSE         Unity Companion License, from the same commit

  python3 tools/unity_xr_headers.py           fetch (if needed), verify, print the include directory
  python3 tools/unity_xr_headers.py --check   verify the existing cache only; never downloads (build_native.sh)
"""
from __future__ import annotations

import hashlib
import http.client
import shutil
import sys
import urllib.request
from pathlib import Path

REPO = "googlevr/cardboard"
REV = "8bd424da7f1e399255a1b6e7c02be8e281ecc974"  # master on 2026-11-24; headers last changed in v1.30.0
SUBDIR = "third_party/unity_plugin_api"
BASE_URL = f"https://raw.githubusercontent.com/{REPO}/{REV}/{SUBDIR}/"
LICENSE_SHA256 = "1ec09ca4045f84906a37ae790a695b874885bbde1e4356810f055b5931e522d0"  # UCL v1.3
# Only what the route-A display provider includes (directly or transitively), plus IUnityGraphics.h for the
# renderer check and IUnityXRTrace.h for Unity-side logging.
HEADER_SHA256 = {
    "IUnityInterface.h": "e23e267b57c049b438307542d62c30fbcd3fa77b6dac3b08842eae0df10b8239",
    "IUnityGraphics.h": "dfb6dd52eef1f1b6a95a9d122ce4356e79aff5d216282ee4cd90b69137bc1b1f",
    "IUnityXRDisplay.h": "b64df9f923ace0d266f73987fb6b7bcc491e56191bfe9c4348b60322d43d2948",
    "IUnityXRTrace.h": "873c238c9744b0859061b1a1f9121d45fed5357165b48c6bb1d4ae1aaa7959cd",
    "UnitySubsystemTypes.h": "cd10410b069bd03ea52c1cb027bb0a96d4dfcfcf4013f067ed5681f89c9a95a6",
    "UnityTypes.h": "3331c084a719b9eaade85cf43875a887e0ab554766fdd9b0d0eee12015d5e4d7",
    "UnityXRSubsystemTypes.h": "82bde11862c82d3439630cd0066e51380fef3fea681fbd9f2622def55aecdf57",
    "UnityXRTypes.h": "3ccb1f69260f61ecc53eee107e4a78895033463413448e236bb7a2a7252eb146",
}


class HeaderError(Exception):
    pass


def _sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _check_file(path: Path, want: str) -> None:
    if not path.is_file():
        raise HeaderError(f"{path}: missing")
    got = _sha256(path)
    if got != want:
        raise HeaderError(f"{path}: sha256 mismatch\n  expected {want}\n  got      {got}")


def cache_path(cache_dir: Path) -> Path:
    return cache_dir / f"unity-xr-sdk-{REV[:12]}"


def _check_tree(out: Path) -> None:
    include = out / "include"
    if not include.is_dir():
        raise HeaderError(f"{include}: missing")
    found = {p.name for p in include.iterdir()}
    if found != set(HEADER_SHA256):
        raise HeaderError(f"{include}: file set differs from the pin (missing {sorted(set(HEADER_SHA256) - found)}, "
                          f"unexpected {sorted(found - set(HEADER_SHA256))})")
    for name, want in HEADER_SHA256.items():
        _check_file(include / name, want)
    _check_file(out / "LICENSE", LICENSE_SHA256)


def check(cache_dir: Path) -> Path:
    """Verify an existing cache without downloading. Returns the include directory. Raises HeaderError."""
    out = cache_path(cache_dir)
    _check_tree(out)
    return out / "include"


def _download(url: str, dest: Path) -> None:
    try:
        with urllib.request.urlopen(url, timeout=60) as r, dest.open("wb") as f:
            shutil.copyfileobj(r, f)
    except (OSError, http.client.HTTPException) as e:
        raise HeaderError(f"could not download {url}: {e}") from e


def fetch(cache_dir: Path) -> Path:
    """Return the verified include directory, downloading the pinned files only if needed."""
    try:
        return check(cache_dir)
    except HeaderError:
        pass  # missing or damaged cache: rebuild it below
    out = cache_path(cache_dir)
    staging = out.with_name(out.name + ".tmp")
    shutil.rmtree(staging, ignore_errors=True)
    (staging / "include").mkdir(parents=True)
    try:
        print(f"downloading Unity XR SDK headers from {REPO}@{REV[:12]}", file=sys.stderr)
        _download(BASE_URL + "LICENSE", staging / "LICENSE")
        _check_file(staging / "LICENSE", LICENSE_SHA256)
        for name, want in HEADER_SHA256.items():
            _download(BASE_URL + name, staging / "include" / name)  # names are our own constants, never remote
            _check_file(staging / "include" / name, want)
        _check_tree(staging)
        shutil.rmtree(out, ignore_errors=True)
        staging.replace(out)
    finally:
        shutil.rmtree(staging, ignore_errors=True)  # no-op once moved into place
    return out / "include"


if __name__ == "__main__":
    root = Path(__file__).resolve().parent.parent
    args = sys.argv[1:]
    if args not in ([], ["--check"]):
        sys.exit("usage: unity_xr_headers.py [--check]")
    try:
        print(check(root / "build/cache") if args == ["--check"] else fetch(root / "build/cache"))
    except HeaderError as e:
        if args == ["--check"]:
            sys.exit(f"Unity XR SDK header cache check failed: {e}\nrun: python3 tools/unity_xr_headers.py")
        sys.exit(str(e))
