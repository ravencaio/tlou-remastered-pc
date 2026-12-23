#!/usr/bin/env python3
"""Reads the material techniques of The Last of Us Remastered's .pak files (prototype, 22 Dec 2026).

Every mesh material of the game is a set of techniques (one per render pass: depth, forward, shadow
...), and each technique names its vertex and pixel shader binaries and its blend and depth state.
They are in the packages, so the shader pairs a level can draw with are known without playing it.
The layouts come from TLOUDecomp (Unk_NgenTechniqueDesc, ngen/material.cpp, 1.11 executable).

  python tools/tlou_pak_materials.py world-hunter-city --out techniques.json     every .pak of a package
  python tools/tlou_pak_materials.py world-hunter-city --entry 275 --print       one entry, readable

A .pak: u32 magic 0xa79, header bytes, login table page and offset, page count, page table offset
(12 bytes a page: file offset, bytes, owner), login item count, offset of the pointer table header
(u32 0, table offset, count). A pointer entry (8 bytes: u16 page, u16 target page, u32 offset) says
where a pointer is; the 8 bytes there are the offset inside the target page.
"""
import argparse
import collections
import json
import re
import struct
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import tlou_find_shader
import tlou_shader_patch

MAGIC = 0xA79
SIGNATURE = b"OrbShdr"
ITEM_LINKS = struct.pack("<3I", 0x12345, 0x12345, 0x12345)
FOOTER_WINDOW = 0x400  # the footer is at the end of the binary
# Unk_NgenTechniqueDesc, 0xd0 bytes: the vertex and pixel Unk_NgenShaderDesc at +0x60 and +0x98,
# each with its binary's pointer at +0x28 and its bytes at +0x30.
VS_BINARY, PS_BINARY = 0x60 + 0x28, 0x98 + 0x28


class Pak:
    def __init__(self, data):
        self.data = data
        head = struct.unpack_from("<11I", data, 0)
        if head[0] != MAGIC:
            raise ValueError(f"not a .pak (magic {head[0]:#x})")
        pages, table, fix = head[4], head[5], head[7]
        self.pages = [struct.unpack_from("<III", data, table + 12 * i) for i in range(pages)]
        self.pointers = {}
        _, at, count = struct.unpack_from("<III", data, fix)
        base = [p[0] for p in self.pages]
        for src, dst, offset in struct.iter_unpack("<HHI", data[at:at + 8 * count]):
            where = base[src] + offset
            self.pointers[where] = base[dst] + struct.unpack_from("<Q", data, where)[0]

    def text(self, at, limit=512):
        if at is None or not 0 < at < len(self.data):
            return None
        end = self.data.find(b"\0", at, at + limit)
        if end < 0:
            return None
        raw = self.data[at:end]
        return raw.decode("ascii") if all(32 <= c < 127 for c in raw) else None


def shader_hash(data, start, size):
    """The OrbShdr hash of a shader binary (what the runtime names it by), or None."""
    if not 0 < size < 1 << 22 or start + size > len(data):
        return None
    at = data.rfind(SIGNATURE, max(start, start + size - FOOTER_WINDOW), start + size)
    return None if at < 0 else struct.unpack_from("<Q", data, at + 16)[0]


def shader_header(data, start):
    """What precedes a binary's code: 16 bytes of file header, whose second word is the size of
    what follows it (code size, then the registers from +0x20, input usage slots, semantics)."""
    size = 16 + struct.unpack_from("<I", data, start + 4)[0]
    return data[start:start + size].hex() if 0x20 < size <= 0x400 else ""


def shader_location(data, start, size, pixel):
    """Where a shader binary's code is, as in the shader location index: code offset, code bytes,
    footer offset and what the game changes in it when it loads a pixel shader."""
    footer = data.rfind(SIGNATURE, max(start, start + size - FOOTER_WINDOW), start + size)
    length = int.from_bytes(data[footer + 9:footer + 12], "little")
    code = start + 16 + struct.unpack_from("<I", data, start + 4)[0]
    changes = tlou_shader_patch.patches(struct.unpack_from(f"<{length // 4}I", data, code)) if pixel else []
    return code, length, footer, ",".join(f"{at:x}:{x:x}" for at, x in changes)


def shader_resources(pak, desc, name):
    """What the shader of the Unk_NgenShaderDesc at `desc` declares: textures (name, link name,
    slot), samplers (name, slot) and constant buffers (bytes, type, slot)."""
    data = pak.data
    samplers, textures, buffers = struct.unpack_from("<3I", data, desc)
    if samplers > 64 or textures > 128 or buffers > 64:
        return None
    result = []
    for count, pointer, size, read in (
            (textures, 0x18, 8, lambda at: (lambda v: (name(v[0]), name(v[1]), v[2]))(struct.unpack_from("<HHI", data, at))),
            (samplers, 0x10, 0x3C, lambda at: (lambda v: (name(v[0]), v[1]))(struct.unpack_from("<Ii", data, at))),
            (buffers, 0x20, 0x30, lambda at: (struct.unpack_from("<I", data, at + 0xC)[0],
                                              *struct.unpack_from("<2I", data, at + 0x1C)))):
        array = pak.pointers.get(desc + pointer)
        result.append([read(array + size * i) for i in range(count)] if array and count else [])
    return dict(zip(("textures", "samplers", "buffers"), result))


def items(pak):
    """The resource items: (offset, type name). An item starts with its name's and type's offsets
    in its page; three words of 0x12345 stand where the loader keeps its links."""
    data, at, found = pak.data, 0, []
    while (at := data.find(ITEM_LINKS, at)) >= 0:
        start = at - 0x14
        at += 4
        page = next((p for p in pak.pages if p[0] <= start < p[0] + p[1]), None)
        if page:
            kind = pak.text(page[0] + struct.unpack_from("<Q", data, start + 8)[0], 80)
            if kind:
                found.append((start, kind))
    return found


def texture_hash(path):
    """The last part of a built texture's path (.../name.tga/28DA68478B8CD153.ndb) names it."""
    return path.rsplit("/", 1)[-1].removesuffix(".ndb") if path else None


def materials(pak):
    """Effects ({hash: technique offsets}), materials (effect hash, {texture slot name: texture
    hash}) and textures ({hash: (DXGI format, 1 flat or 2 cube)}) of a .pak."""
    data, pointers = pak.data, pak.pointers
    effects, found, textures = {}, [], {}
    for at, kind in items(pak):
        if kind == "EFFECT_TABLE":
            array = pointers.get(at + 0x28)
            for i in range(struct.unpack_from("<I", data, at + 0x20)[0] if array else 0):
                effect = pointers.get(array + 0x18 * i)  # an EFFECT item's body
                first = pointers.get(effect)  # its techniques; their count follows
                if first:
                    effects[struct.unpack_from("<Q", data, array + 0x18 * i + 0x10)[0]] = [
                        first + 0xD0 * k for k in range(struct.unpack_from("<I", data, effect + 8)[0])]
        elif kind == "VRAM_DESC":
            name = texture_hash(pak.text(pointers.get(at + 0x58), 600))
            if name:
                textures[name] = (struct.unpack_from("<I", data, at + 0x3C)[0], struct.unpack_from("<I", data, at + 0x38)[0])
    names = {m.start() for m in re.finditer(rb"[\w-]+\.fx\0", data)}
    for at, target in pointers.items():
        if target not in names or data[target - 1] != 0:
            continue
        key = pak.text(pointers.get(at + 0x10), 20)
        slots = pointers.get(at + 0x20)
        count = struct.unpack_from("<I", data, at + 0x30)[0]
        if not key or not re.fullmatch("[0-9A-F]{1,16}", key) or count > 64:
            continue
        found.append((int(key, 16), {pak.text(pointers.get(slots + 0x28 * i)): texture_hash(pak.text(pointers.get(slots + 0x28 * i + 0x10), 600))
                                     for i in range(count if slots else 0)}))
    return effects, found, textures


def string_tables(pak):
    """Unk_NgenStringTable: u16 count, then pointers to strings from +8."""
    found = []
    for at in sorted(pak.pointers):
        if at - 8 in pak.pointers or at < 8:
            continue
        count = struct.unpack_from("<H", pak.data, at - 8)[0]
        if not 1 < count or any(at + 8 * i not in pak.pointers for i in range(count)):
            continue
        texts = [pak.text(pak.pointers[at + 8 * i], 4096) for i in range(count)]
        if sum(t is not None for t in texts) > count * 0.9:
            found.append((at, texts))
    return found


def techniques(pak, headers=None, resources=None, locations=None):
    """The techniques of a .pak; `headers`, `resources`, `locations`: dicts to add each shader's
    header, declared resources and place in the .pak to, by hash."""
    data, out = pak.data, []
    tables = string_tables(pak)
    for at in sorted(pak.pointers):
        desc = at - VS_BINARY
        if desc < 0 or desc + PS_BINARY not in pak.pointers:
            continue
        vs = shader_hash(data, pak.pointers[at], struct.unpack_from("<I", data, at + 8)[0])
        ps = shader_hash(data, pak.pointers[desc + PS_BINARY],
                         struct.unpack_from("<I", data, desc + PS_BINARY + 8)[0])
        if vs is None or ps is None:
            continue
        s0, s1, s2 = struct.unpack_from("<3H", data, desc)
        state = struct.unpack_from("<2B2x4I7I", data, desc + 0x24)
        attributes = []
        array = pak.pointers.get(desc + 0x10)
        count = struct.unpack_from("<i", data, desc + 0x18)[0]
        if array and 0 < count <= 32:
            attributes = [struct.unpack_from("<HHI", data, array + 16 * i) for i in range(count)]
        out.append(dict(at=desc, names=[s0, s1, s2], vs=vs, ps=ps, two_sided=data[desc + 0x1C],
                        blend=list(state[:6]), blend2=list(state[6:]), depth_test=data[desc + 0x54],
                        depth_write=data[desc + 0x55], depth_func=struct.unpack_from("<I", data, desc + 0x58)[0],
                        attributes=attributes))
    # The package's one name table (the others are the materials'): the largest string table with
    # the vertex position's name.
    texts = max((t for _, t in tables if "position" in t), key=len, default=[])

    def name(i):
        return texts[i] if i < len(texts) else i

    # Two pointers 0x38 apart can also be something else: a technique has its three names and a
    # vertex position.
    out = [t for t in out if all(i < len(texts) for i in t["names"]) and t["attributes"]]
    for t in out:
        for h, desc in ((t["vs"], t["at"] + 0x60), (t["ps"], t["at"] + 0x98)):
            if headers is not None and f"{h:x}" not in headers:
                headers[f"{h:x}"] = shader_header(data, pak.pointers[desc + 0x28])
            if resources is not None and f"{h:x}" not in resources:
                resources[f"{h:x}"] = shader_resources(pak, desc, name)
            if locations is not None and f"{h:x}" not in locations:
                locations[f"{h:x}"] = shader_location(
                    data, pak.pointers[desc + 0x28], struct.unpack_from("<I", data, desc + 0x30)[0], h == t["ps"])
        t["names"] = [name(i) for i in t["names"]]
        t["attributes"] = [(name(a), b, c) for a, b, c in t["attributes"]]
    return out, len(tables)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("package", help="a package of build/ps4/main without .psarc (world-hunter-city), or patch (the update)")
    parser.add_argument("--game", type=Path, default=ROOT.parent / "CUSA00552")
    parser.add_argument("--entry", type=int, action="append", help="only this PSARC entry (repeatable)")
    parser.add_argument("--range", type=lambda v: range(*(int(x) for x in v.split("-"))),
                        help="only the entries A-B (B excluded), to split a package between processes")
    parser.add_argument("--seconds", type=float, default=float("inf"), help="stop after this long (says where)")
    parser.add_argument("--out", type=Path)
    parser.add_argument("--places", action="store_true", help="--out keeps every copy of a technique, with its .pak")
    parser.add_argument("--print", action="store_true")
    parser.add_argument("--background", action="store_true", help="low CPU and disk priority (a game is running)")
    args = parser.parse_args()
    if args.background and sys.platform == "win32":
        import ctypes
        kernel = ctypes.windll.kernel32
        kernel.GetCurrentProcess.restype = ctypes.c_void_p
        kernel.SetPriorityClass(ctypes.c_void_p(kernel.GetCurrentProcess()), 0x00100000)
    if args.package == "patch":  # the update's, whose models replace the packages' ones
        package = next(p for p in tlou_find_shader.packages(args.game) if p.stem == "patch")
    else:
        package = args.game / f"build/ps4/main/{args.package}.psarc"
    started, result, headers, resources = time.time(), [], {}, {}
    textures, effect_shaders, used, locations = {}, {}, set(), {}
    paks = 0
    for index, (name, read) in enumerate(tlou_find_shader.psarc_entries(package), 1):
        if (args.entry and index not in args.entry) or not name.endswith(".pak"):
            continue
        if args.range is not None and index not in args.range:
            continue
        if time.time() - started > args.seconds:
            print(f"stopped before entry {index} (--seconds)")
            break
        paks += 1
        try:
            pak = Pak(read())
            places = {}
            found, tables = techniques(pak, headers, resources, places)
            for h, place in places.items():
                locations.setdefault(h, (index, *place))
            effects, mats, tex = materials(pak)
        except (ValueError, struct.error) as error:
            print(f"{index} {name}: {error}", file=sys.stderr)
            continue
        for t in found:
            result.append(dict(t, entry=index, pak=name))
        textures.update(tex)
        by_offset = {t["at"]: t["ps"] for t in found}
        for h, offsets in effects.items():
            effect_shaders.setdefault(f"{h:x}", set()).update(by_offset[o] for o in offsets if o in by_offset)
        for h, slots in mats:
            used.add((f"{h:x}", tuple(sorted((k, v) for k, v in slots.items() if k and v))))
        if args.print:
            print(f"{index} {name}: {len(found)} techniques, {tables} string tables")
            for t in found:
                print(f"  {t['at']:x} vs {t['vs']:016x} ps {t['ps']:016x} {t['names']} blend {t['blend']} "
                      f"{[hex(x) for x in t['blend2']]} depth {t['depth_test']}{t['depth_write']}/{t['depth_func']} "
                      f"two-sided {t['two_sided']} attributes {t['attributes']}")
    pairs = {(t["vs"], t["ps"]) for t in result}
    print(f"{args.package}: {paks} paks, {len(result)} techniques, {len(pairs)} shader pairs, "
          f"{len({p for p, _ in pairs})} vs, {len({p for _, p in pairs})} ps, {time.time() - started:.0f} s")
    for name, n in collections.Counter(str(t["names"][0]) for t in result).most_common(40):
        print(f"  {n:6} {name}")
    print(f"  {len(effect_shaders)} effects, {len(used)} materials ({sum(h in effect_shaders for h, _ in used)} with "
          f"their effect here), {len(textures)} textures")
    if args.out:
        # A level repeats its techniques in many .pak files: the list needs each kind once.
        unique = {json.dumps({k: v for k, v in t.items() if k not in ("at", "entry", "pak")}): t for t in result}
        if not args.places:
            result = [json.loads(k) for k in unique]
        args.out.write_text(json.dumps(dict(
            package=args.package,
            techniques=result, headers=headers, resources=resources, textures=textures, locations=locations,
            effects={k: sorted(v) for k, v in effect_shaders.items()}, materials=sorted(used))), encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
