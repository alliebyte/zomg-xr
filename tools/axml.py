#!/usr/bin/env python3
"""Small binary-AXML (compiled AndroidManifest.xml) reader, editor and writer. Stdlib only.

Why our own: apktool would re-encode resources.arsc. We only touch the manifest entry.

Model
  Doc            string pool (UTF-16), resource-ID map, and a tree of Namespace / Element / Text nodes.
  parse(bytes)   -> Doc;  Doc.serialize() -> bytes.  An unedited Doc serialises byte-identically
                   (checked by --selftest and by the patcher before it edits anything).
  Editing        Doc.set_attr / Doc.add_element / Doc.find_* helpers. Attribute names in the android
                   namespace need a resource ID in the map; Doc.string() inserts new mapped names at
                   their sorted position in the mapped prefix of the pool (the resource-ID map stays
                   sorted, like aapt2's) and remaps every string reference. Plain strings only ever
                   live outside that prefix.
                   New attributes are placed in resource-ID order, like aapt2 does.

Not supported (raises AxmlError): UTF-8 pools, styled strings, unknown chunk types.

Self-test (never writes anything):  python3 tools/axml.py --selftest path/to/base.apk
Dump an element tree:               python3 tools/axml.py --dump path/to/base.apk
                                    (the output comes from the user's game: never paste or commit it)
"""
from __future__ import annotations

import bisect
import struct
import sys
import zipfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterator, Union

sys.path.insert(0, str(Path(__file__).resolve().parent))  # sibling modules, also under python3 -I
if __name__ == "__main__":
    sys.modules.setdefault("axml", sys.modules["__main__"])  # so siblings' `import axml` reuse this module

CHUNK_AXML = 0x0003
CHUNK_STRINGPOOL = 0x0001
CHUNK_RESMAP = 0x0180
CHUNK_NS_START, CHUNK_NS_END = 0x0100, 0x0101
CHUNK_EL_START, CHUNK_EL_END = 0x0102, 0x0103
CHUNK_CDATA = 0x0104

TYPE_STRING = 0x03
TYPE_INT_DEC = 0x10
TYPE_INT_HEX = 0x11
TYPE_INT_BOOLEAN = 0x12

ANDROID_NS = "http://schemas.android.com/apk/res/android"

# Platform attribute resource IDs used so far (android.R.attr.*). Verified against the platform's
# resources with `aapt2 dump resources android.jar`; add more here as later milestones need them.
ANDROID_ATTR_IDS = {
    "name": 0x01010003,
    "authorities": 0x01010018,
    "screenOrientation": 0x0101001E,
    "value": 0x01010024,
    "launchMode": 0x0101001D,
    "configChanges": 0x0101001F,
    "required": 0x0101028E,
    "resizeableActivity": 0x010104F6,
    "version": 0x01010519,
}


class AxmlError(Exception):
    pass


@dataclass
class Attr:
    ns: int            # string index or -1
    name: int          # string index
    raw: int           # string index or -1
    dtype: int
    data: int          # unsigned 32 bit
    res0: int = 0


@dataclass
class Element:
    ns: int
    name: int
    attrs: list[Attr] = field(default_factory=list)
    children: list["Node"] = field(default_factory=list)
    line: int = 1
    comment: int = -1
    end_line: int = 1
    end_comment: int = -1
    id_index: int = 0
    class_index: int = 0
    style_index: int = 0


@dataclass
class Text:
    data: int          # string index
    line: int = 1
    comment: int = -1
    typed_size: int = 8
    res0: int = 0
    dtype: int = 0
    typed_data: int = 0


@dataclass
class Namespace:
    prefix: int
    uri: int
    children: list["Node"] = field(default_factory=list)
    line: int = 1
    comment: int = -1
    end_line: int = 1
    end_comment: int = -1


Node = Union[Element, Text, Namespace]


def _u16(b: bytes, o: int) -> int:
    return struct.unpack_from("<H", b, o)[0]


def _u32(b: bytes, o: int) -> int:
    return struct.unpack_from("<I", b, o)[0]


def _i32(b: bytes, o: int) -> int:
    return struct.unpack_from("<i", b, o)[0]


def _decode_pool_string(b: bytes, o: int) -> str:
    n = _u16(b, o)
    o += 2
    if n & 0x8000:
        n = ((n & 0x7FFF) << 16) | _u16(b, o)
        o += 2
    return b[o:o + 2 * n].decode("utf-16-le", "surrogatepass")


def _encode_pool_string(s: str) -> bytes:
    raw = s.encode("utf-16-le", "surrogatepass")
    n = len(raw) // 2
    head = struct.pack("<H", n) if n < 0x8000 else struct.pack("<HH", 0x8000 | (n >> 16), n & 0xFFFF)
    return head + raw + b"\0\0"


class Doc:
    def __init__(self) -> None:
        self.strings: list[str] = []
        self.pool_flags = 0
        self.resmap: list[int] = []
        self.has_resmap = True
        self.children: list[Node] = []

    # ---- reading ----
    @classmethod
    def parse(cls, data: bytes) -> "Doc":
        if len(data) < 8 or _u16(data, 0) != CHUNK_AXML or _u32(data, 4) != len(data):
            raise AxmlError("not a binary XML document")
        doc = cls()
        doc.has_resmap = False
        pos = 8
        stack: list[list[Node]] = [doc.children]
        open_nodes: list[Node] = []
        while pos < len(data):
            ctype, hsize, size = struct.unpack_from("<HHI", data, pos)
            if size < hsize or pos + size > len(data):
                raise AxmlError(f"bad chunk size at {pos}")
            if ctype == CHUNK_STRINGPOOL:
                doc._parse_pool(data, pos)
            elif ctype == CHUNK_RESMAP:
                doc.has_resmap = True
                doc.resmap = list(struct.unpack_from(f"<{(size - hsize) // 4}I", data, pos + hsize))
            elif ctype in (CHUNK_NS_START, CHUNK_NS_END, CHUNK_EL_START, CHUNK_EL_END, CHUNK_CDATA):
                line, comment = _u32(data, pos + 8), _i32(data, pos + 12)
                body = pos + hsize
                if ctype == CHUNK_NS_START:
                    node = Namespace(_i32(data, body), _i32(data, body + 4), line=line, comment=comment)
                    stack[-1].append(node)
                    stack.append(node.children)
                    open_nodes.append(node)
                elif ctype == CHUNK_NS_END:
                    node = open_nodes.pop()
                    if not isinstance(node, Namespace):
                        raise AxmlError("namespace end mismatch")
                    node.end_line, node.end_comment = line, comment
                    stack.pop()
                elif ctype == CHUNK_EL_START:
                    ns, name = _i32(data, body), _i32(data, body + 4)
                    astart, asize, acount, idi, ci, si = struct.unpack_from("<HHHHHH", data, body + 8)
                    if astart != 20 or asize != 20:
                        raise AxmlError("unexpected attribute layout")
                    el = Element(ns, name, line=line, comment=comment, id_index=idi, class_index=ci, style_index=si)
                    for i in range(acount):
                        ao = body + astart + i * asize
                        ans, an, araw = struct.unpack_from("<iii", data, ao)
                        _sz, res0, dtype, adata = struct.unpack_from("<HBBI", data, ao + 12)
                        el.attrs.append(Attr(ans, an, araw, dtype, adata, res0))
                    stack[-1].append(el)
                    stack.append(el.children)
                    open_nodes.append(el)
                elif ctype == CHUNK_EL_END:
                    el = open_nodes.pop()
                    if not isinstance(el, Element) or (el.ns, el.name) != (_i32(data, body), _i32(data, body + 4)):
                        raise AxmlError("element end mismatch")
                    el.end_line, el.end_comment = line, comment
                    stack.pop()
                else:
                    tsz, res0, dtype, tdata = struct.unpack_from("<HBBI", data, body + 4)
                    stack[-1].append(Text(_i32(data, body), line, comment, tsz, res0, dtype, tdata))
            else:
                raise AxmlError(f"unknown chunk type 0x{ctype:04x} at {pos}")
            pos += size
        if open_nodes:
            raise AxmlError("unterminated elements")
        return doc

    def _parse_pool(self, b: bytes, pos: int) -> None:
        _t, hs, size, count, scount, flags, sstart, ststart = struct.unpack_from("<HHIIIIII", b, pos)
        if flags & 0x100:
            raise AxmlError("UTF-8 string pools are not supported")
        if scount or ststart:
            raise AxmlError("styled strings are not supported")
        self.pool_flags = flags
        offs = struct.unpack_from(f"<{count}I", b, pos + hs)
        self.strings = [_decode_pool_string(b, pos + sstart + o) for o in offs]

    # ---- writing ----
    def serialize(self) -> bytes:
        body = self._pool_bytes()
        if self.has_resmap:
            body += struct.pack("<HHI", CHUNK_RESMAP, 8, 8 + 4 * len(self.resmap))
            body += struct.pack(f"<{len(self.resmap)}I", *self.resmap)
        for n in self.children:
            body += self._node_bytes(n)
        return struct.pack("<HHI", CHUNK_AXML, 8, 8 + len(body)) + body

    def _pool_bytes(self) -> bytes:
        blobs, offs, o = [], [], 0
        for s in self.strings:
            e = _encode_pool_string(s)
            offs.append(o)
            blobs.append(e)
            o += len(e)
        data = b"".join(blobs)
        data += b"\0" * (-len(data) % 4)
        n = len(self.strings)
        sstart = 28 + 4 * n
        head = struct.pack("<HHIIIIII", CHUNK_STRINGPOOL, 28, sstart + len(data), n, 0, self.pool_flags,
                           sstart if n else 0, 0)
        return head + struct.pack(f"<{n}I", *offs) + data

    def _node_bytes(self, n: Node) -> bytes:
        def hdr(t: int, size: int, line: int, comment: int) -> bytes:
            return struct.pack("<HHIIi", t, 16, size, line, comment)

        if isinstance(n, Namespace):
            out = hdr(CHUNK_NS_START, 24, n.line, n.comment) + struct.pack("<ii", n.prefix, n.uri)
            out += b"".join(self._node_bytes(c) for c in n.children)
            return out + hdr(CHUNK_NS_END, 24, n.end_line, n.end_comment) + struct.pack("<ii", n.prefix, n.uri)
        if isinstance(n, Text):
            return (hdr(CHUNK_CDATA, 28, n.line, n.comment) + struct.pack("<i", n.data)
                    + struct.pack("<HBBI", n.typed_size, n.res0, n.dtype, n.typed_data))
        out = hdr(CHUNK_EL_START, 36 + 20 * len(n.attrs), n.line, n.comment)
        out += struct.pack("<iiHHHHHH", n.ns, n.name, 20, 20, len(n.attrs), n.id_index, n.class_index, n.style_index)
        for a in n.attrs:
            out += struct.pack("<iiiHBBI", a.ns, a.name, a.raw, 8, a.res0, a.dtype, a.data)
        out += b"".join(self._node_bytes(c) for c in n.children)
        return out + hdr(CHUNK_EL_END, 24, n.end_line, n.end_comment) + struct.pack("<ii", n.ns, n.name)

    # ---- strings ----
    def string(self, s: str, res_id: int | None = None) -> int:
        """Index of `s`, adding it if needed. With res_id the string must sit in the resource-mapped
        prefix of the pool with exactly that ID (android attribute names)."""
        if res_id is None:
            # Never hand out an index inside the mapped prefix: it would carry an android resource ID.
            for i in range(len(self.resmap), len(self.strings)):
                if self.strings[i] == s:
                    return i
            self.strings.append(s)
            return len(self.strings) - 1
        for i, r in enumerate(self.resmap):
            if r == res_id:
                if self.strings[i] != s:
                    raise AxmlError(f"resource ID 0x{res_id:08x} is already mapped to {self.strings[i]!r}, not {s!r}")
                return i
        at = bisect.bisect_left(self.resmap, res_id)
        self._remap_from(at)
        self.strings.insert(at, s)
        self.resmap.insert(at, res_id)
        return at

    def _remap_from(self, at: int) -> None:
        """Shift every string reference >= at up by one (a string is about to be inserted at `at`)."""
        def m(i: int) -> int:
            return i + 1 if i >= at else i  # -1 is stored signed, so it never matches

        def walk(nodes: list[Node]) -> None:
            for n in nodes:
                if isinstance(n, Namespace):
                    n.prefix, n.uri = m(n.prefix), m(n.uri)
                    n.comment, n.end_comment = m(n.comment), m(n.end_comment)
                    walk(n.children)
                elif isinstance(n, Text):
                    n.data, n.comment = m(n.data), m(n.comment)
                    if n.dtype == TYPE_STRING:
                        n.typed_data = m(n.typed_data)
                else:
                    n.ns, n.name = m(n.ns), m(n.name)
                    n.comment, n.end_comment = m(n.comment), m(n.end_comment)
                    for a in n.attrs:
                        a.ns, a.name, a.raw = m(a.ns), m(a.name), m(a.raw)
                        if a.dtype == TYPE_STRING:
                            a.data = m(a.data)
                    walk(n.children)
        walk(self.children)

    def s(self, i: int) -> str | None:
        return None if i < 0 else self.strings[i]

    # ---- tree helpers ----
    def root(self) -> Element:
        for n in self.children:
            for c in (n.children if isinstance(n, Namespace) else [n]):
                if isinstance(c, Element):
                    return c
        raise AxmlError("no root element")

    def name_of(self, el: Element) -> str:
        return self.strings[el.name]

    def iter_elements(self, el: Element | None = None) -> Iterator[Element]:
        el = el or self.root()
        yield el
        for c in el.children:
            if isinstance(c, Element):
                yield from self.iter_elements(c)

    def child_elements(self, el: Element, name: str | None = None) -> list[Element]:
        return [c for c in el.children if isinstance(c, Element) and (name is None or self.strings[c.name] == name)]

    def attr(self, el: Element, name: str, android: bool = True) -> Attr | None:
        for a in el.attrs:
            if self.strings[a.name] == name and ((a.ns >= 0 and self.strings[a.ns] == ANDROID_NS) == android):
                return a
        return None

    def attr_value(self, el: Element, name: str, android: bool = True) -> str | int | bool | None:
        """Decoded value: str for strings, bool for booleans, int otherwise."""
        a = self.attr(el, name, android)
        if a is None:
            return None
        if a.dtype == TYPE_STRING:
            return self.strings[a.data]
        if a.dtype == TYPE_INT_BOOLEAN:
            return a.data != 0
        return a.data

    def has_android_attr(self, el: Element, name: str, value: str) -> bool:
        return self.attr_value(el, name) == value

    # ---- editing ----
    def make_attr(self, name: str, value: str | bool | int, dtype: int | None = None, android: bool = True) -> Attr:
        """Build an attribute. str -> string; bool -> TYPE_INT_BOOLEAN; int -> TYPE_INT_DEC unless dtype is
        given (e.g. TYPE_INT_HEX). Non-string values have raw = -1, as in the BTD6 manifest."""
        if android:
            if name not in ANDROID_ATTR_IDS:
                raise AxmlError(f"no resource ID known for android:{name}; add it to ANDROID_ATTR_IDS")
            nidx = self.string(name, ANDROID_ATTR_IDS[name])
            ns = self.string(ANDROID_NS)  # after the name: inserting a mapped name shifts indices
        else:
            ns, nidx = -1, self.string(name)
        if isinstance(value, bool):
            return Attr(ns, nidx, -1, TYPE_INT_BOOLEAN, 0xFFFFFFFF if value else 0)
        if isinstance(value, int):
            return Attr(ns, nidx, -1, dtype or TYPE_INT_DEC, value & 0xFFFFFFFF)
        sv = self.string(value)
        return Attr(ns, nidx, sv, TYPE_STRING, sv)

    def _attr_order_key(self, a: Attr) -> tuple[int, int]:
        rid = self.resmap[a.name] if a.name < len(self.resmap) else None
        return (0, rid) if rid is not None else (1, 0)

    def put_attr(self, el: Element, attr: Attr) -> None:
        """Insert or replace an attribute, keeping resource-ID order."""
        for i, a in enumerate(el.attrs):
            if (a.ns, a.name) == (attr.ns, attr.name):
                el.attrs[i] = attr
                return
        key = self._attr_order_key(attr)
        pos = len(el.attrs)
        for i, a in enumerate(el.attrs):
            if self._attr_order_key(a) > key:
                pos = i
                break
        el.attrs.insert(pos, attr)
        for f in ("id_index", "class_index", "style_index"):
            v = getattr(el, f)
            if v and pos <= v - 1:
                setattr(el, f, v + 1)

    def set_attr(self, el: Element, name: str, value: str | bool | int, dtype: int | None = None,
                 android: bool = True) -> None:
        old = self.attr(el, name, android)
        if old is not None and dtype is None and not isinstance(value, (str, bool)):
            dtype = old.dtype  # keep enum/int flavour of the existing attribute
        new = self.make_attr(name, value, dtype, android)
        old = self.attr(el, name, android)
        if old is not None:
            el.attrs[el.attrs.index(old)] = new
        else:
            self.put_attr(el, new)

    def add_element(self, parent: Element, name: str, attrs: list[tuple[str, str | bool | int]] | None = None,
                    index: int | None = None) -> Element:
        """Append (or insert at `index` among parent's children) a new element with android: attributes."""
        el = Element(-1, -1, line=parent.line, end_line=parent.line)
        # Attach first: inserting a mapped string remaps references, which only reaches nodes in the tree.
        parent.children.insert(len(parent.children) if index is None else index, el)
        el.name = self.string(name)
        for k, v in attrs or []:
            self.put_attr(el, self.make_attr(k, v))
        return el

    # ---- debugging ----
    def dump(self) -> str:
        lines: list[str] = []

        def walk(el: Element, depth: int) -> None:
            lines.append("  " * depth + self.name_of(el))
            for a in el.attrs:
                v = self.strings[a.data] if a.dtype == TYPE_STRING else f"type=0x{a.dtype:x} data=0x{a.data:x}"
                lines.append("  " * (depth + 1) + f"@{self.strings[a.name]} = {v}")
            for c in self.child_elements(el):
                walk(c, depth + 1)
        walk(self.root(), 0)
        return "\n".join(lines)


def read_manifest(apk: Path) -> bytes:
    with zipfile.ZipFile(apk) as z:
        return z.read("AndroidManifest.xml")


def selftest(apk: Path) -> int:
    """Round-trip and edit checks on an APK's manifest, all in memory."""
    import immersive_manifest as im  # lazy; sibling module in tools/

    raw = read_manifest(apk)
    doc = Doc.parse(raw)
    ok = True

    def check(label: str, cond: bool) -> None:
        nonlocal ok
        ok &= cond
        print(f"[{'ok' if cond else 'FAIL'}] {label}")

    check(f"round trip is byte-identical ({len(raw)} bytes, {len(doc.strings)} strings, "
          f"{len(doc.resmap)} mapped)", doc.serialize() == raw)
    edited = Doc.parse(raw)
    notes = im.apply(edited)
    out = edited.serialize()
    check(f"immersive edit applied ({len(notes)} changes)", out != raw)
    again = Doc.parse(out)
    check("edited manifest re-parses and re-serialises identically", again.serialize() == out)
    try:
        im.apply(again)
        check("second apply is refused", False)
    except im.AlreadyImmersive:
        check("second apply is refused", True)
    # --passthrough: one more uses-feature, right after headtracking; only on top of the immersive edit.
    pt = Doc.parse(out)
    pt_notes = im.apply_passthrough(pt)
    pt_out = pt.serialize()
    root_pt = pt.root()
    feats = [pt.attr_value(e, "name") for e in pt.child_elements(root_pt, "uses-feature")]
    check(f"passthrough edit applied ({len(pt_notes)} change)", pt_out != out and len(pt_notes) == 1)
    check("passthrough uses-feature follows headtracking, required=true",
          im.PASSTHROUGH_FEATURE in feats and im.HEADTRACKING_FEATURE in feats
          and feats.index(im.PASSTHROUGH_FEATURE) == feats.index(im.HEADTRACKING_FEATURE) + 1
          and any(pt.attr_value(e, "required") is True for e in pt.child_elements(root_pt, "uses-feature")
                  if pt.attr_value(e, "name") == im.PASSTHROUGH_FEATURE))
    check("passthrough manifest re-parses and re-serialises identically", Doc.parse(pt_out).serialize() == pt_out)
    try:
        im.apply_passthrough(Doc.parse(pt_out))
        check("second passthrough apply is refused", False)
    except im.AlreadyImmersive:
        check("second passthrough apply is refused", True)
    try:
        im.apply_passthrough(Doc.parse(raw))
        check("passthrough without the immersive edit is refused", False)
    except im.ManifestMismatch:
        check("passthrough without the immersive edit is refused", True)
    android_attrs = [(e, x) for e in edited.iter_elements() for x in e.attrs
                     if x.ns >= 0 and edited.strings[x.ns] == ANDROID_NS]
    check("every android attribute name sits in the resource map",
          all(x.name < len(edited.resmap) for _e, x in android_attrs))
    check("edited resource-ID map is sorted", edited.resmap == sorted(edited.resmap))
    check("original resource-ID map is sorted", doc.resmap == sorted(doc.resmap))
    check("attributes stay in resource-ID order in every element",
          all([edited.resmap[x.name] for x in e.attrs if x.name < len(edited.resmap)]
              == sorted(edited.resmap[x.name] for x in e.attrs if x.name < len(edited.resmap))
              for e in edited.iter_elements()))
    check("mapped names carry their android IDs",
          all(edited.resmap[x.name] == ANDROID_ATTR_IDS[edited.strings[x.name]]
              for _e, x in android_attrs if edited.strings[x.name] in ANDROID_ATTR_IDS))

    # A plain (non-android) attribute must never reuse a name inside the mapped prefix.
    d2 = Doc.parse(raw)
    if d2.resmap:
        mapped_name = d2.strings[0]
        plain = d2.make_attr(mapped_name, "x", android=False)
        check(f"non-android attr {mapped_name!r} is placed outside the mapped prefix",
              plain.name >= len(d2.resmap) and plain.ns == -1)
        check("plain string lookup stays outside the mapped prefix", d2.string(mapped_name) >= len(d2.resmap))
        check("pool length unchanged for the mapped prefix", len(d2.resmap) == len(doc.resmap))

    # Comment indices must follow the shift when a mapped name is inserted.
    d3 = Doc.parse(raw)
    last = len(d3.strings) - 1
    r3 = d3.root()
    r3.comment = r3.end_comment = last
    d3.children[0].comment = d3.children[0].end_comment = last
    before = d3.strings[last]
    if "version" not in d3.strings[:len(d3.resmap)]:
        d3.make_attr("version", 1)
        check("comment indices are remapped on insert",
              d3.strings[r3.comment] == before and d3.strings[r3.end_comment] == before
              and d3.strings[d3.children[0].comment] == before and d3.strings[d3.children[0].end_comment] == before)
    print("selftest", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


def main() -> None:
    args = sys.argv[1:]
    if len(args) == 2 and args[0] in ("--selftest", "--dump"):
        # --dump output comes from the user's game: do not paste it into issues, docs or commits.
        apk = Path(args[1])
        if args[0] == "--dump":
            print(Doc.parse(read_manifest(apk)).dump())
            return
        sys.exit(selftest(apk))
    sys.exit(__doc__)


if __name__ == "__main__":
    main()
