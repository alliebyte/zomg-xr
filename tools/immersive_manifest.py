#!/usr/bin/env python3
"""Manifest edits that make the patched BTD6 launch as an immersive VR (OpenXR) app on Quest 3.

Used by tools/patch_apk.py under --immersive (apply) and --passthrough (apply_passthrough, after apply).
Pure functions on an axml.Doc; no file access. Later milestones (anchors, hand tracking) add their edits here
or in sibling modules.
"""
from __future__ import annotations

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))  # sibling modules, also under python3 -I
import axml
from axml import Doc, Element

LAUNCHER_ACTIVITY = "com.unity3d.player.UnityPlayerActivity"
VR_CATEGORY = "com.oculus.intent.category.VR"
HMD_CATEGORY = "org.khronos.openxr.intent.category.IMMERSIVE_HMD"
HEADTRACKING_FEATURE = "android.hardware.vr.headtracking"
# Meta's runtime offers XR_FB_passthrough only to apps that declare this feature (runtime 210.137 logs
# "skipping extension=`XR_FB_passthrough` due to: missing uses-feature string `com.oculus.feature.PASSTHROUGH`").
PASSTHROUGH_FEATURE = "com.oculus.feature.PASSTHROUGH"

SCREEN_ORIENTATION_LANDSCAPE = 0
LAUNCH_MODE_SINGLE_TASK = 2
# Meta's required set: density|keyboard|keyboardHidden|navigation|orientation|screenLayout|screenSize|uiMode
META_CONFIG_CHANGES = 0x1000 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x400 | 0x200


class AlreadyImmersive(Exception):
    pass


class ManifestMismatch(Exception):
    """The manifest isn't shaped the way we expect (different game version?)."""


_ORIENTATIONS = {-1: "unspecified", 0: "landscape", 1: "portrait", 4: "sensor", 6: "sensorLandscape",
                 10: "fullSensor", 11: "userLandscape", 12: "userPortrait", 13: "fullUser"}


def _orientation(v: object) -> str:
    if v is None:
        return "(unset)"
    if isinstance(v, int) and not isinstance(v, bool):
        iv = v - (1 << 32) if v >= 1 << 31 else v
        return f"{_ORIENTATIONS.get(iv, 'value')}({iv})"
    return repr(v)


def _android_name(doc: Doc, el: Element) -> str | None:
    v = doc.attr_value(el, "name")
    return v if isinstance(v, str) else None


def _with_name(doc: Doc, parent: Element, tag: str, name: str) -> Element | None:
    for c in doc.child_elements(parent, tag):
        if _android_name(doc, c) == name:
            return c
    return None


def _find_launcher(doc: Doc, app: Element) -> tuple[Element, Element]:
    for act in doc.child_elements(app, "activity"):
        if _android_name(doc, act) != LAUNCHER_ACTIVITY:
            continue
        for filt in doc.child_elements(act, "intent-filter"):
            if (_with_name(doc, filt, "action", "android.intent.action.MAIN")
                    and _with_name(doc, filt, "category", "android.intent.category.LAUNCHER")):
                return act, filt
    raise ManifestMismatch(f"no MAIN/LAUNCHER filter on {LAUNCHER_ACTIVITY}")


def apply(doc: Doc) -> list[str]:
    """Apply the M2.1 immersive edits in place. Returns a human-readable list of changes."""
    root = doc.root()
    if doc.name_of(root) != "manifest":
        raise ManifestMismatch("root element is not <manifest>")
    if any(_android_name(doc, e) in (VR_CATEGORY, HMD_CATEGORY) for e in doc.iter_elements()):
        raise AlreadyImmersive("manifest already has the VR category; start from the original APK")
    apps = doc.child_elements(root, "application")
    if len(apps) != 1:
        raise ManifestMismatch("expected exactly one <application>")
    app = apps[0]
    act, filt = _find_launcher(doc, app)
    notes: list[str] = []

    # Preconditions we rely on instead of changing.
    if doc.attr_value(act, "launchMode") != LAUNCH_MODE_SINGLE_TASK:
        raise ManifestMismatch("launcher activity is not launchMode=singleTask")
    if doc.attr_value(act, "resizeableActivity") is not False:
        raise ManifestMismatch("launcher activity is not resizeableActivity=false")
    cc = doc.attr_value(act, "configChanges")
    if not isinstance(cc, int) or cc & META_CONFIG_CHANGES != META_CONFIG_CHANGES:
        raise ManifestMismatch(f"configChanges {cc!r} misses Meta's required set 0x{META_CONFIG_CHANGES:x}")

    # Launcher filter: VR categories (the deep-link filter is left alone).
    for cat in (VR_CATEGORY, HMD_CATEGORY):
        doc.add_element(filt, "category", [("name", cat)])
        notes.append(f"launcher intent-filter: + category {cat}")

    # Activity.
    old_so = doc.attr_value(act, "screenOrientation")
    doc.set_attr(act, "screenOrientation", SCREEN_ORIENTATION_LANDSCAPE)
    notes.append(f"activity: screenOrientation {_orientation(old_so)} -> landscape(0)")
    doc.add_element(act, "meta-data", [("name", "com.oculus.vr.focusaware"), ("value", True)])
    notes.append("activity: + meta-data com.oculus.vr.focusaware=true")

    # Application.
    if _with_name(doc, app, "meta-data", "com.oculus.supportedDevices"):
        raise ManifestMismatch("application already has com.oculus.supportedDevices")
    doc.add_element(app, "meta-data", [("name", "com.oculus.supportedDevices"), ("value", "quest3|quest3s")])
    notes.append("application: + meta-data com.oculus.supportedDevices=quest3|quest3s")

    # Manifest-level items go just before <application>.
    at = root.children.index(app)
    if _with_name(doc, root, "uses-feature", HEADTRACKING_FEATURE):
        raise ManifestMismatch("manifest already has the headtracking uses-feature")
    doc.add_element(root, "uses-feature", [("name", HEADTRACKING_FEATURE),
                                          ("required", True), ("version", 1)], index=at)
    notes.append("manifest: + uses-feature android.hardware.vr.headtracking required=true version=1")
    at += 1
    for perm in ("org.khronos.openxr.permission.OPENXR", "org.khronos.openxr.permission.OPENXR_SYSTEM"):
        if not _with_name(doc, root, "uses-permission", perm):
            doc.add_element(root, "uses-permission", [("name", perm)], index=at)
            at += 1
            notes.append(f"manifest: + uses-permission {perm}")

    # <queries>: extend the existing element, or create one.
    qs = doc.child_elements(root, "queries")
    if qs:
        q = qs[0]
    else:
        q = doc.add_element(root, "queries", index=root.children.index(app))
        notes.append("manifest: + queries")
    doc.add_element(q, "provider", [("authorities",
                                     "org.khronos.openxr.runtime_broker;org.khronos.openxr.system_runtime_broker")])
    notes.append("queries: + provider org.khronos.openxr.runtime_broker;org.khronos.openxr.system_runtime_broker")
    for action in ("org.khronos.openxr.OpenXRRuntimeService", "org.khronos.openxr.OpenXRApiLayerService"):
        intent = doc.add_element(q, "intent")
        doc.add_element(intent, "action", [("name", action)])
        notes.append(f"queries: + intent action {action}")
    return notes


def apply_passthrough(doc: Doc) -> list[str]:
    """Opt-in (--passthrough), after apply(): declare the passthrough feature, required, as Meta's docs specify.

    Inserted right after the headtracking uses-feature that apply() added. Returns the list of changes.
    """
    root = doc.root()
    if _with_name(doc, root, "uses-feature", PASSTHROUGH_FEATURE):
        raise AlreadyImmersive(f"manifest already has uses-feature {PASSTHROUGH_FEATURE}; start from the original APK")
    head = _with_name(doc, root, "uses-feature", HEADTRACKING_FEATURE)
    if head is None:
        raise ManifestMismatch("no headtracking uses-feature: apply the immersive edits first")
    doc.add_element(root, "uses-feature", [("name", PASSTHROUGH_FEATURE), ("required", True)],
                    index=root.children.index(head) + 1)
    return [f"manifest: + uses-feature {PASSTHROUGH_FEATURE} required=true"]


if __name__ == "__main__":
    raise SystemExit("library module; run tools/patch_apk.py --immersive or tools/axml.py --selftest")
