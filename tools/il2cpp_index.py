#!/usr/bin/env python3
"""Local-only name index of a Unity IL2CPP global-metadata.dat (format v39).

    python3 -I tools/il2cpp_index.py build <global-metadata.dat> [--out input/<ver>/index]
    python3 -I tools/il2cpp_index.py query <pattern> [--kind K] [--type T] [--index DIR]

This tool contains no game data, only format constants. Its output is derived
from the user's own game files, so `build` refuses to write anywhere except
under <repo>/input/ (git-ignored). Never copy, commit or upload the output.

Standard library only. Python 3.13.
"""
import argparse
import bisect
import datetime
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import time

REPO = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))
INPUT = os.path.join(REPO, "input")

# ---- v39 format constants -------------------------------------------------
MAGIC = 0xFAB11BAF          # bytes AF 1B B1 FA, little endian
VERSION = 39
HEADER_SLOTS = 31           # (offset, size, count) triples after magic+version
SLOT_STRINGS, SLOT_PROPERTIES, SLOT_METHODS = 2, 4, 5
SLOT_PARAMETERS, SLOT_FIELDS, SLOT_TYPEDEFS, SLOT_IMAGES = 10, 11, 19, 20
STRIDE = {SLOT_PROPERTIES: 20, SLOT_METHODS: 32, SLOT_PARAMETERS: 12,
          SLOT_FIELDS: 12, SLOT_TYPEDEFS: 82}
METHOD_STATIC = 0x10        # MethodAttributes.Static


def die(msg):
    print("il2cpp_index: " + msg, file=sys.stderr)
    sys.exit(1)


class Metadata:
    def __init__(self, data):
        self.d = data
        if len(data) < 8 + 12 * HEADER_SLOTS:
            die("file too small to be global-metadata.dat")
        magic, version = struct.unpack_from("<II", data, 0)
        if magic != MAGIC:
            die("bad magic 0x%08X (expected 0x%08X, bytes AF 1B B1 FA)" % (magic, MAGIC))
        if version != VERSION:
            die("unsupported metadata version %d (this tool handles only %d)" % (version, VERSION))
        self.version = version
        self.slots = [struct.unpack_from("<III", data, 8 + 12 * k) for k in range(HEADER_SLOTS)]
        for slot, stride in STRIDE.items():
            off, size, count = self.slots[slot]
            if size != count * stride or off + size > len(data):
                die("header slot %d inconsistent (offset %d size %d count %d, stride %d)"
                    % (slot, off, size, count, stride))
        self._str = {}

    def s(self, idx):
        if idx < 0:
            return ""
        v = self._str.get(idx)
        if v is None:
            base = self.slots[SLOT_STRINGS][0] + idx
            end = self.d.find(b"\0", base)
            if end < 0:
                end = len(self.d)
            v = self.d[base:end].decode("utf-8", "replace")
            self._str[idx] = v
        return v

    def count(self, slot):
        return self.slots[slot][2]

    def off(self, slot):
        return self.slots[slot][0]


def parse(md):
    d = md.d
    unpack = struct.unpack_from
    nt = md.count(SLOT_TYPEDEFS)
    td_off = md.off(SLOT_TYPEDEFS)

    types = []
    for i in range(nt):
        b = td_off + 82 * i
        name, ns, byval, decl, parent = unpack("<5i", d, b)
        # packed layout: flags u32 at +22, then i32 starts (field, method, event, property)
        flags, field_start, method_start, _event_start, prop_start = unpack("<I4i", d, b + 22)
        mc, pc, fc = unpack("<3H", d, b + 58)
        types.append(dict(i=i, name=md.s(name), ns=md.s(ns), byval=byval, decl=decl, parent=parent,
                          flags=flags, fs=field_start, ms=method_start, ps=prop_start,
                          mc=mc, pc=pc, fc=fc))

    # Type-table index -> typedef. The table starts with many entries that are not
    # typedefs (generic instances, arrays, pointers, ...): those stay unresolved.
    # From the first typedef on, every typedef is followed by variants of itself
    # (byref, field attributes), so "largest typedef index <= idx" is correct there.
    by_byval = {t["byval"]: t for t in types}
    sorted_byval = sorted(by_byval)
    first_byval = sorted_byval[0] if sorted_byval else 0

    def resolve(idx):
        if idx < first_byval:
            return None
        return by_byval[sorted_byval[bisect.bisect_right(sorted_byval, idx) - 1]]

    full_cache = {}

    def full_name(t):
        v = full_cache.get(t["i"])
        if v is None:
            full_cache[t["i"]] = t["name"]      # cycle guard
            outer = resolve(t["decl"]) if t["decl"] >= 0 else None
            if outer is not None and outer is not t:
                v = full_name(outer) + "/" + t["name"]
            elif t["ns"]:
                v = t["ns"] + "." + t["name"]
            else:
                v = t["name"]
            full_cache[t["i"]] = v
        return v

    stats = {"type_refs": 0, "type_refs_unresolved": 0}

    def tname(idx):
        stats["type_refs"] += 1
        t = resolve(idx)
        if t is None:
            stats["type_refs_unresolved"] += 1
            return None
        return full_name(t)

    def show(idx):
        n = tname(idx)
        return n if n is not None else "?T%d" % idx

    m_off, p_off = md.off(SLOT_METHODS), md.off(SLOT_PARAMETERS)
    f_off, pr_off = md.off(SLOT_FIELDS), md.off(SLOT_PROPERTIES)
    n_methods, n_params = md.count(SLOT_METHODS), md.count(SLOT_PARAMETERS)
    n_fields, n_props = md.count(SLOT_FIELDS), md.count(SLOT_PROPERTIES)

    def method(k):
        name = unpack("<i", d, m_off + 32 * k)[0]
        # return type index is u16 at +6 plus a high bit in the u16 at +8
        ret = unpack("<H", d, m_off + 32 * k + 6)[0] | (unpack("<H", d, m_off + 32 * k + 8)[0] << 16)
        pstart = unpack("<i", d, m_off + 32 * k + 14)[0]
        flags, _iflags, _slot, pcount = unpack("<4H", d, m_off + 32 * k + 24)
        params = []
        if pcount and 0 <= pstart and pstart + pcount <= n_params:
            for j in range(pcount):
                pn, _tok, pty = unpack("<iiI", d, p_off + 12 * (pstart + j))
                params.append((md.s(pn), pty))
        return md.s(name), ret, flags, pcount, params

    type_rows, member_rows, lines = [], [], []
    bad = {"field_range": 0, "method_range": 0, "prop_range": 0, "prop_getter_name": 0}
    counts = {"type": 0, "field": 0, "method": 0, "property": 0}

    for t in types:
        tn = full_name(t)
        parent = tname(t["parent"]) if t["parent"] >= 0 else None
        type_rows.append({"name": tn, "namespace": t["ns"], "short": t["name"],
                          "parent": parent,
                          "parent_unresolved": (t["parent"] >= 0 and parent is None),
                          "image": None, "flags": t["flags"],
                          "fields": t["fc"], "methods": t["mc"], "properties": t["pc"]})
        counts["type"] += 1
        lines.append("%s%s [type]" % (tn, " : " + parent if parent else ""))

        if t["fc"] and not (0 <= t["fs"] and t["fs"] + t["fc"] <= n_fields):
            bad["field_range"] += 1
        else:
            for k in range(t["fs"], t["fs"] + t["fc"]):
                n, ty, _tok = unpack("<iiI", d, f_off + 12 * k)
                name = md.s(n)
                r = tname(ty)
                member_rows.append({"kind": "field", "type": tn, "name": name,
                                    "field_type": r, "type_index": ty})
                lines.append("%s::%s : %s [field]" % (tn, name, r if r is not None else "?T%d" % ty))
                counts["field"] += 1

        mnames = []
        if t["mc"] and not (0 <= t["ms"] and t["ms"] + t["mc"] <= n_methods):
            bad["method_range"] += 1
        else:
            for k in range(t["ms"], t["ms"] + t["mc"]):
                name, ret, flags, pcount, params = method(k)
                mnames.append(name)
                ps = ", ".join("%s %s" % (show(pt), pn) for pn, pt in params)
                rr = tname(ret)
                static = bool(flags & METHOD_STATIC)
                member_rows.append({
                    "kind": "method", "type": tn, "name": name,
                    "return": rr, "return_index": ret,
                    "params": [{"name": pn, "type": tname(pt), "type_index": pt} for pn, pt in params],
                    "param_count": pcount, "flags": flags, "static": static})
                lines.append("%s::%s(%s) -> %s [method%s]" % (
                    tn, name, ps, rr if rr is not None else "?T%d" % ret, " static" if static else ""))
                counts["method"] += 1

        if t["pc"] and not (0 <= t["ps"] and t["ps"] + t["pc"] <= n_props):
            bad["prop_range"] += 1
        else:
            for k in range(t["ps"], t["ps"] + t["pc"]):
                n, get, st, _attrs, _tok = unpack("<iiiiI", d, pr_off + 20 * k)
                name = md.s(n)
                pty = None
                pidx = None
                # getter/setter are method indices relative to the type's first method
                if 0 <= get < len(mnames):
                    if mnames[get] != name[:name.rfind(".") + 1] + "get_" + name[name.rfind(".") + 1:]:  # explicit interface impls are qualified
                        bad["prop_getter_name"] += 1
                    ret = method(t["ms"] + get)[1]
                    pidx = ret
                elif 0 <= st < t["mc"]:
                    sp = method(t["ms"] + st)[4]
                    if sp:
                        pidx = sp[-1][1]
                if pidx is not None:
                    pty = tname(pidx)
                member_rows.append({"kind": "property", "type": tn, "name": name,
                                    "property_type": pty, "type_index": pidx,
                                    "getter": get >= 0, "setter": st >= 0})
                lines.append("%s::%s : %s [property]" % (
                    tn, name, pty if pty is not None else ("?T%d" % pidx if pidx is not None else "?")))
                counts["property"] += 1

    return type_rows, member_rows, lines, counts, stats, bad


# ---- output safety --------------------------------------------------------
def check_out_dir(out):
    real = os.path.realpath(out)
    root = os.path.realpath(INPUT)
    if real != root and not real.startswith(root + os.sep):
        die("refusing to write outside %s/ (got %s)" % (INPUT, real))
    # the check must be on a path that exists for git; use the nearest existing parent
    probe = real
    while not os.path.exists(probe):
        probe = os.path.dirname(probe)
    probe = os.path.join(real, "x") if os.path.isdir(real) else os.path.join(probe, "x")
    try:
        r = subprocess.run(["git", "-C", REPO, "check-ignore", "-q", "--", probe],
                           capture_output=True, timeout=30)
    except (OSError, subprocess.SubprocessError) as e:
        die("cannot run git check-ignore: %s" % e)
    if r.returncode != 0:
        die("%s is not git-ignored; refusing to write there" % real)
    return real


def default_out(meta_path):
    real = os.path.realpath(meta_path)
    root = os.path.realpath(INPUT) + os.sep
    if not real.startswith(root):
        die("metadata is not under %s; pass --out explicitly (it must be under input/ too)" % INPUT)
    ver = real[len(root):].split(os.sep)[0]
    return os.path.join(INPUT, ver, "index")


def write_jsonl(path, header, rows):
    with open(path, "w", encoding="utf-8") as f:
        f.write(json.dumps(header) + "\n")
        for r in rows:
            f.write(json.dumps(r, separators=(",", ":")) + "\n")


def cmd_build(a):
    t0 = time.time()
    out = check_out_dir(a.out or default_out(a.metadata))
    try:
        with open(a.metadata, "rb") as f:
            data = f.read()
    except OSError as e:
        die("cannot read %s: %s" % (a.metadata, e))
    md = Metadata(data)
    sha = hashlib.sha256(data).hexdigest()
    types, members, lines, counts, stats, bad = parse(md)
    os.makedirs(out, exist_ok=True)

    note = ("LOCAL ONLY, derived from the user's own game files. Do not commit or share. "
            "Field offsets and static-ness are runtime-only and are not included. "
            "null/'?T<n>' types are type-table indices below the first typedef "
            "(generic instances, arrays, pointers): unresolved. Other indices map to the "
            "preceding typedef (byref and attribute variants share it).")
    write_jsonl(os.path.join(out, "types.jsonl"), {"_header": note, "kind": "types"}, types)
    write_jsonl(os.path.join(out, "members.jsonl"), {"_header": note, "kind": "members"}, members)
    with open(os.path.join(out, "index.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    meta = {"metadata_version": md.version, "source_sha256": sha, "source_size": len(data),
            "built_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
            "counts": counts, "type_refs": stats,
            "image_resolution": "unknown: v39 image rows carry no usable type range (see docs)",
            "consistency_warnings": bad, "note": note}
    with open(os.path.join(out, "meta.json"), "w", encoding="utf-8") as f:
        json.dump(meta, f, indent=2)
        f.write("\n")
    print("built %s in %.1fs: %s" % (out, time.time() - t0, json.dumps(counts)))
    print("unresolved type refs: %d of %d" % (stats["type_refs_unresolved"], stats["type_refs"]))
    if any(bad.values()):
        print("warnings: %s" % json.dumps(bad), file=sys.stderr)


# ---- query ----------------------------------------------------------------
def newest_index():
    best, best_t = None, -1.0
    try:
        names = os.listdir(INPUT)
    except OSError:
        return None
    for n in names:
        p = os.path.join(INPUT, n, "index")
        try:
            t = os.stat(os.path.join(p, "index.txt")).st_mtime
        except OSError:
            continue
        if t > best_t:
            best, best_t = p, t
    return best


def cmd_query(a):
    idx = a.index or newest_index()
    if not idx:
        die("no index found under %s/*/index; run `build` first" % INPUT)
    path = os.path.join(idx, "index.txt")
    flags = 0 if a.case else re.IGNORECASE
    try:
        rx = re.compile(a.pattern, flags)
    except re.error:
        rx = re.compile(re.escape(a.pattern), flags)
    tfilter = a.type.lower() if a.type and not a.case else a.type
    kind_tag = "[%s" % a.kind if a.kind else None
    shown = total = 0
    try:
        f = open(path, encoding="utf-8")
    except OSError as e:
        die("cannot read %s: %s" % (path, e))
    with f:
        for line in f:
            line = line.rstrip("\n")
            if kind_tag:
                tag = line[line.rfind(" ["):]
                if not tag.startswith(" " + kind_tag) or not (tag[len(kind_tag) + 1:][:1] in ("]", " ")):
                    continue
            if tfilter:
                owner = line.split("::", 1)[0] if "::" in line else line.split(" ", 1)[0]
                if tfilter not in (owner if a.case else owner.lower()):
                    continue
            if not rx.search(line):
                continue
            total += 1
            if shown < a.limit:
                print(line)
                shown += 1
    if total > shown:
        print("... %d more matches (raise --limit)" % (total - shown), file=sys.stderr)
    elif total == 0:
        print("no matches", file=sys.stderr)
        return 1
    return 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build", help="build the index")
    b.add_argument("metadata")
    b.add_argument("--out", help="output dir, must be under input/ (default input/<ver>/index)")
    q = sub.add_parser("query", help="search index.txt")
    q.add_argument("pattern")
    q.add_argument("--kind", choices=["method", "field", "type", "property"])
    q.add_argument("--type", help="substring of the declaring type name")
    q.add_argument("--index", help="index dir (default: newest input/*/index)")
    q.add_argument("--limit", type=int, default=50)
    q.add_argument("--case", action="store_true", help="case-sensitive")
    a = p.parse_args()
    if a.cmd == "build":
        cmd_build(a)
        return 0
    return cmd_query(a)


if __name__ == "__main__":
    sys.exit(main())
