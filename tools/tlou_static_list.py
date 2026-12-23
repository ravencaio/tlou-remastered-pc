#!/usr/bin/env python3
"""Adds to the shipped shader list the shaders that a level's files hold and no session recorded.

The list (gow3_pc/shaders) holds what recorded sessions drew. The .pak files name every technique
of every material (tools/tlou_pak_materials.py), and all a translation needs can be told from them:

  runtime info   the registers in the shader binary's header, the exports of the vertex shader it is
                 paired with, and the render targets of its pass (from the executable: TARGETS;
                 learned from the recorded shaders for the techniques not in it)
  descriptors    a pixel shader reads its textures from one table, texture slot s at dword
                 2 * constant buffers + 8 * s; engine textures have one kind per name (learned), a
                 material's come from its textures' formats. A vertex shader reads one V# per
                 attribute, whose format goes with the attribute's name.
  pipeline keys  the state of each pass, learned from the recorded pipelines of the same pass

  python tools/tlou_static_list.py TECHNIQUES.json ... --work DIR
        writes DIR/static_list.bin and DIR/static_locations.txt (the shipped ones plus what is new)
  --check   instead generates the shaders the list already has, from the files alone, translates
            both and compares the SPIR-V

The port translates (GOW3_SHADER_RESOURCES, vk_shader_resources.h): once without descriptors to
learn which dword of each shader's flattened tables is which, and once for --check.
"""
import argparse
import collections
import json
import os
import random
import re
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import tlou_replay

SHADERS = ROOT / "gow3_pc/shaders"
M64 = (1 << 64) - 1
PIXEL, VERTEX = 0, 1
# RuntimeInfo, in dwords: the hardware stage's part starts at 16. Pixel: input enable, address,
# input count, 32 inputs, 8 color buffers of 2 dwords, depth export, flags.
RUNTIME, HW = 70, 16
INPUTS, COLORS, DEPTH_EXPORT, FLAGS = HW + 3, HW + 35, HW + 51, HW + 52
# A stored graphics pipeline key: version, kind, the stages' hashes, vertex formats, state.
KEY_PIXEL, KEY_VERTEX, KEY_COLORS, KEY_STAGES, KEY_BYTES = 8, 8 + 3 * 8, 192, 6, 352

# The images each technique is drawn into, from the 1.11 executable (23 Dec 2026). A scene draw is a
# call of 0xab33a0 with the pass in ecx, after 0xabd6e0 bound a target set; the table of 0xb74860
# (pass to slot) and the one at 0x14f1a10 (slot to name) give the pass its techniques, 0xabf690 the
# set its images and 0xad4210 each image its DXGI format. All 23 calls are here except the order
# independent passes (4, 5), whose techniques no material has.
# An image: data format, number format, swizzle (one byte a component).
RGBA16F, R11G11B10F = (12, 7, 0x7060504), (6, 7, 0x60504)
RGBA8, RGBA8_SRGB = (10, 0, 0x7060504), (10, 9, 0x7060504)
RG16F, RG8, R8 = (5, 7, 0x504), (3, 0, 0x504), (1, 0, 0x4)
TARGETS = {
    "Standard": [(RGBA16F,)],  # sets 0, 7
    "StandardFadeout": [(RGBA16F,)],
    "OdtStandardTwoSided": [(RGBA16F,)],
    "HairPass1": [(RGBA16F,)],
    "HairPass2": [(RGBA16F,)],
    "Reflection": [(RGBA16F,)],  # set 0x5c
    "ScreenSpaceSubSurface": [(RGBA16F,)],  # set 0x79
    "NoFogZoneThickness": [(RGBA16F,)],  # set 0x97
    "DepthNormal": [(RGBA8, RGBA8)],  # set 0x2e
    "ReflectiveShadowMapAnimatedMask": [(RGBA16F, RGBA16F)],  # set 0x2f
    "MotionBlur": [(RG16F,)],  # set 0x2a
    "MotionBlurFadeout": [(RG16F,)],
    "ListenModeTech": [(RG8,), (R8,)],  # sets 0x7f, 0x8c
    "ObjectHighlight": [(RGBA8,)],  # set 0x8f
    "ObjectHighlightDepthEnable": [(RGBA8,)],
    "DepthOnly": [()],  # sets 2, 0x3a to 0x43 and 0x9d have only depth
    "DepthOnlyFadeout": [()],
    "OitDepthOnly": [()],
    "Shadow": [()],
}
# Particles have a draw of their own besides (0x8cd470, 16 calls): sets 9, 0x52 and 0x95, 0x57,
# 0x65 to 0x6c (made by 0xabf090) and listen mode's 0x7f. Which particle goes to which is in their
# scripts, so all have all.
TARGETS["Particle"] = TARGETS["BasicParticle"] = [(RGBA16F,), (RGBA8_SRGB,), (RGBA8,), (RG8,)]
# The collectibles in the backpack are drawn over the HUD (pass 0xb, set 0x56), by the Standard
# technique. dc1/treasures.bin names the models; this finds the same 156.
MENU_MODEL = re.compile(r"/(firefly-pendant-\d[^/]*|[^/]*-hud)-tstrm\.pak$")
MENU_TARGETS = (R11G11B10F,)

def combine(seed, value):
    """The runtime's name of a shader's permutation (common/hash.h HashCombine)."""
    return seed ^ ((value + 0x9E3779B9 + ((seed << 12) & M64) + (seed >> 4)) & M64)


# xxhash.h XXH3_kSecret and the primes
SECRET = bytes.fromhex(
    "b8fe6c3923a44bbe7c01812cf721ad1cded46de9839097db7240a4a4b7b3671fcb79e64eccc0e578825ad07dccff7221b8084674f743248ee03590e6813a264c"
    "3c2852bb91c300cb88d0658b1b532ea371644897a20df94e3819ef46a9deacd8a8fa763fe39c343ff9dcbbc7c70b4f1d8a51e04bcdb45931c89f7ec9d9787364"
    "eac5ac8334d3ebc3c581a0fffa1363eb170ddd51b7f0da49d316552629d4689e2b16be587d47a1fc8ff8b8d17ad031ce45cb3a8f95160428afd7fbcabb4b407e")
P32_1, P32_2, P32_3 = 0x9E3779B1, 0x85EBCA77, 0xC2B2AE3D
P1, P2, P3, P4, P5 = 0x9E3779B185EBCA87, 0xC2B2AE3D27D4EB4F, 0x165667B19E3779F9, 0x85EBCA77C2B2AE63, 0x27D4EB2F165667C5


def xxh3_64(data):
    """XXH3_64bits of 241 to 1024 bytes (the runtime names a stored pipeline key by its key's)."""
    n = len(data)
    assert 240 < n <= 1024
    acc = [P32_3, P1, P2, P3, P4, P32_2, P5, P32_1]

    def stripe(at, secret):
        d = struct.unpack_from("<8Q", data, at)
        s = struct.unpack_from("<8Q", SECRET, secret)
        for i in range(8):
            k = d[i] ^ s[i]
            acc[i ^ 1] = (acc[i ^ 1] + d[i]) & M64
            acc[i] = (acc[i] + (k & 0xFFFFFFFF) * (k >> 32)) & M64

    for i in range((n - 1) // 64):
        stripe(64 * i, 8 * i)
    stripe(n - 64, 192 - 64 - 7)
    s = struct.unpack_from("<8Q", SECRET, 11)
    r = n * P1 & M64
    for i in range(4):
        p = (acc[2 * i] ^ s[2 * i]) * (acc[2 * i + 1] ^ s[2 * i + 1])
        r = (r + ((p & M64) ^ (p >> 64))) & M64
    r ^= r >> 37
    r = r * 0x165667919E3779F9 & M64
    return r ^ (r >> 32)


def key_name(blob):
    """The name a stored pipeline key has in the shader cache."""
    if struct.unpack_from("<I", blob, 4)[0]:
        return f"c_{struct.unpack_from('<Q', blob, 8)[0]:#018x}"
    return f"g_{xxh3_64(blob[8:8 + KEY_BYTES]):#018x}"


# ---- the shader list (vk_shader_list.cpp, vk_variant_record.cpp WriteListed)

class Variant:
    __slots__ = ("hash", "stage", "sw", "perm", "words", "user", "flat", "runtime", "rest")

    @classmethod
    def read(cls, body):
        self = cls()
        version, self.hash, self.stage, self.sw, self.perm, self.words = struct.unpack_from("<IQIIQI", body, 0)
        assert version == 0x10001, hex(version)
        at = struct.calcsize("<IQIIQI")
        self.user = body[at:at + 64]
        at += 64
        n, = struct.unpack_from("<I", body, at)
        self.flat = body[at + 4:at + 4 + 4 * n]
        at += 4 + 4 * n
        n, = struct.unpack_from("<I", body, at)
        self.runtime = body[at + 4:at + 4 + n]
        self.rest = body[at + 4 + n:]  # geometry code, bindings, fetch shader
        return self

    def write(self):
        return (struct.pack("<IQIIQI", 0x10001, self.hash, self.stage, self.sw, self.perm, self.words) + self.user
                + struct.pack("<I", len(self.flat) // 4) + self.flat
                + struct.pack("<I", len(self.runtime)) + self.runtime + self.rest)


def read_list(path):
    data = Path(path).read_bytes()
    assert data[:4] == b"GSHL"
    raw, at = zlib.decompress(data[24:]), 4
    variants, keys = [], []
    for _ in range(struct.unpack_from("<I", raw, 0)[0]):
        size, = struct.unpack_from("<I", raw, at)
        variants.append(Variant.read(raw[at + 4:at + 4 + size]))
        at += 4 + size
    count, = struct.unpack_from("<I", raw, at)
    at += 4
    for _ in range(count):
        n, = struct.unpack_from("<H", raw, at)
        name = raw[at + 2:at + 2 + n].decode()
        at += 2 + n
        n, = struct.unpack_from("<I", raw, at)
        keys.append((name, raw[at + 4:at + 4 + n]))
        at += 4 + n
    n, = struct.unpack_from("<I", raw, at)
    return data[:16], variants, keys, raw[at + 4:at + 4 + n]


def write_list(path, head, variants, keys, order):
    raw = [struct.pack("<I", len(variants))]
    for v in sorted(variants, key=lambda v: (v.hash, v.perm)):
        body = v.write()
        raw += [struct.pack("<I", len(body)), body]
    raw.append(struct.pack("<I", len(keys)))
    for name, blob in sorted(keys):
        raw += [struct.pack("<H", len(name)), name.encode(), struct.pack("<I", len(blob)), blob]
    raw += [struct.pack("<I", len(order)), order]
    raw = b"".join(raw)
    Path(path).write_bytes(head + struct.pack("<Q", len(raw)) + zlib.compress(raw, 9))


# ---- what each variant reads (GOW3_SHADER_RESOURCES)

def translate(work, name, head, variants, locations=None):
    """Has the port translate `variants`; returns its resource dump, by (hash, permutation)."""
    if "gow3-probe" in subprocess.run(["tasklist"], capture_output=True, text=True, errors="replace").stdout:
        sys.exit("A game is running: close it first")
    listed, out = work / f"{name}.bin", work / f"{name}.txt"
    write_list(listed, head, variants, [], b"")
    out.unlink(missing_ok=True)
    cache = work / "cache"
    cache.mkdir(exist_ok=True)
    env = {**os.environ, **tlou_replay.launcher_env()}
    env.update(GOW3_SHADER_PREP="1", GOW3_SHADER_LIST=str(listed), GOW3_SHADER_RESOURCES=str(out),
               GOW3_GPU_CACHE_DIR=str(cache), GOW3_SEED_CACHE="0", TLOU_RESOLUTION="1920x1080")
    if locations:
        env["GOW3_SHADER_LOCATIONS"] = str(locations)
    started = time.time()
    with open(work / f"{name}.log", "w") as log:
        subprocess.run([sys.executable, str(ROOT / "tools/probe_tlou.py"), "--boot", "--seconds", "0",
                        "--saves", str(work / "profile")], env=env, stdout=log, stderr=subprocess.STDOUT)
    if not out.exists():
        sys.exit(f"The port wrote no {out.name}: see {work / f'{name}.log'} and analysis/tlou/boot.log")
    result = read_resources(out)
    failed = collections.Counter(v["error"] for v in result.values() if v["error"])
    print(f"  {len(result)} variants translated in {time.time() - started:.0f} s, failed: {dict(failed)}")
    return result


def read_resources(path):
    out, v = {}, None
    for line in open(path):
        p = line.split()
        if p[0] == "V":
            v = dict(stage=int(p[3], 16), flat=int(p[4], 16), spirv=p[5], identity=p[7], paths={}, images=[],
                     buffers=[], error=None)
            out[int(p[1], 16), int(p[2], 16)] = v
        elif p[0] == "E":
            out[int(p[1], 16), int(p[2], 16)] = dict(error=" ".join(p[3:]))
        elif p[0] == "P":
            for q in p[1:]:
                dst, parent, offset = q.split(":")
                v["paths"][int(dst, 16)] = (int(parent, 16), None if offset == "*" else int(offset, 16))
        elif p[0] == "I":
            # dwords (None: a constant), then type, integer-storage-cube-srgb, ... or None when null
            v["images"].append(([None if x[0] == "-" else int(x, 16) for x in p[2:10]],
                                None if p[13] == "-" else tuple(p[13:])))
        elif p[0] == "B" and p[1] == "0":
            v["buffers"].append(([None if x[0] == "-" else int(x, 16) for x in p[3:7]],
                                 None if p[9] == "-" else tuple(p[9:])))
    return out


# ---- the files

class Files:
    """The JSON files tools/tlou_pak_materials.py wrote, of any packages."""

    def __init__(self, paths):
        self.techniques, self.headers, self.resources, self.textures, self.locations = [], {}, {}, {}, {}
        effects, materials = collections.defaultdict(set), set()
        for path in paths:
            d = json.loads(Path(path).read_text(encoding="utf-8"))
            self.techniques += [t for t in d["techniques"] if not str(t["names"][0]).startswith("Debug")
                                and "position" in (a[0] for a in t["attributes"])]  # else no technique
            for name in ("headers", "resources", "textures"):
                getattr(self, name).update(d[name])
            for h, place in d["locations"].items():
                self.locations.setdefault(h, (d["package"], *place))
            for h, shaders in d["effects"].items():
                effects[h].update(shaders)
            materials |= {(h, tuple(map(tuple, slots))) for h, slots in d["materials"]}
        # Only files written with --places say the model. Its shader pairs seen in the menu.
        self.menu = {(t["vs"], t["ps"]) for t in self.techniques
                     if t["names"][:2] == ["Standard", "High"] and MENU_MODEL.search(t.get("pak", ""))}
        seen = {}
        for t in self.techniques:  # the packages share many
            seen.setdefault((t["vs"], t["ps"], self.state_pass(t)), t)
        self.techniques = list(seen.values())
        self.bound = collections.defaultdict(set)  # pixel shader -> its materials' (slot, texture)s
        for h, slots in materials:
            for shader in effects.get(h, ()):
                self.bound[shader].add(slots)
        self.vertex_of, self.attributes = collections.defaultdict(set), {}
        self.passes, self.vertex_passes = collections.defaultdict(set), collections.defaultdict(set)
        for t in self.techniques:
            self.vertex_of[t["ps"]].add(t["vs"])
            self.attributes.setdefault(t["vs"], [a[0] for a in t["attributes"]])
            self.passes[t["ps"]].add(self.target_pass(t))
            self.vertex_passes[t["vs"]].add(t["names"][0])
        self._header = {}

    def vertex_kind(self, h):
        """Whether a vertex shader is a particle's, and its attributes' names in order."""
        return "Particle" in self.vertex_passes[h], tuple(self.attributes[h])

    @staticmethod
    def target_pass(t):
        return t["names"][0], t["blend2"][6], t["blend"][1]

    @staticmethod
    def state_pass(t):
        return (t["names"][0], tuple(t["blend"]), tuple(t["blend2"][:2]), t["blend2"][6], t["depth_test"],
                t["depth_write"], t["depth_func"], t["two_sided"])

    def header(self, h):
        if h not in self._header:
            raw = bytes.fromhex(self.headers[f"{h:x}"])
            self._header[h] = struct.unpack(f"<{len(raw) // 4}I", raw), raw
        return self._header[h]

    def exports(self, h):
        """A vertex shader's semantics: {semantic: parameter}."""
        d, raw = self.header(h)
        n = d[13] >> 8 & 0xFF
        tail = raw[len(raw) - (2 * n + 3 & ~3):] if n else b""
        return {tail[2 * i]: tail[2 * i + 1] for i in range(n)}

    def colors(self, h, images, mask):
        """The 8 color buffers (2 dwords each) of a pixel shader that draws into `images` with a
        technique's write mask (4 bits an image; one without any counts as not bound)."""
        exports, out = self.header(h)[0][11], []
        for i, (data, number, swizzle) in enumerate(images):
            out += [data | number << 6 | (exports >> 4 * i & 0xF) << 13, swizzle] if mask >> 4 * i & 0xF else [0, 0]
        return tuple(out + [0] * (16 - len(out)))

    def targets(self, h, vertex, learned):
        """Every set of color buffers a pixel shader is drawn with after a vertex shader."""
        out = {self.colors(h, MENU_TARGETS, 0xF)} if (vertex, h) in self.menu else set()
        for p in self.passes[h]:
            out |= {self.colors(h, images, p[1]) for images in TARGETS[p[0]]} if p[0] in TARGETS else set(learned.get(p, ()))
        return out

    def fetches(self, h):
        """Whether a vertex shader calls a fetch shader (its first input usage slot): made by the
        game for the draw, so not in the files."""
        return self.header(h)[1][14 * 4] == 0x12

    def slot_of(self, h):
        """{table dword: (texture name, link name)} of a pixel shader."""
        d = self.resources[f"{h:x}"]
        return {2 * len(d["buffers"]) + 8 * slot: (name, link) for name, link, slot in d["textures"]}


def base_runtime(d):
    rsrc1, rsrc2 = d[8], d[9]
    mode = rsrc1 >> 12 & 0xFF
    r = [0] * RUNTIME
    r[2:6] = mode >> 4 & 3, mode >> 6 & 3, mode & 3, mode >> 2 & 3  # denormals 32, 64; rounding 32, 64
    r[6], r[8] = rsrc2 >> 1 & 31, ((rsrc1 & 63) + 1) * 4            # user registers, VGPRs
    return r


def vertex_runtime(files, h, like):
    r = base_runtime(files.header(h)[0])
    r[0], r[1], r[7] = like[0], like[1], like[7]
    return r


def pixel_runtime(files, h, vertex, colors):
    d, raw = files.header(h)
    r = base_runtime(d)

    def sample(bits):  # the game turns the "center" inputs into "sample" ones
        return bits & ~0x22 | (bits & 0x22) >> 1

    r[HW:HW + 3] = sample(d[12]), sample(d[13]), d[14] & 0x3F
    n = d[18] & 0xFF
    tail = raw[len(raw) - (2 * n + 3 & ~3):] if n else b""
    out = files.exports(vertex)
    for i in range(n):
        s, = struct.unpack_from("<H", tail, 2 * i)
        at = out.get(s & 0xFF)
        r[INPUTS + i] = ((at if at is not None else 0) | (at is None) << 8 | (s >> 10 & 1) << 16
                         | (s >> 8 & 3 if at is None else 0) << 24)
    r[COLORS:COLORS + 16] = colors
    r[DEPTH_EXPORT], r[FLAGS] = d[10], 1 | (d[15] >> 24 & 1) << 16
    return r


# ---- descriptors

def vertex_buffer(layout, index):
    """A V# of `layout` (data format, number format, component selection), each at its own address."""
    data, number, select = layout
    return 0x100000 * (index + 1), 0x10 | 16 << 16, 0x100, select | number << 12 | data << 15


class Descriptors:
    """Learned from the recorded shaders: a T# for each engine texture's name and each kind of
    material texture, and the vertex formats of each list of attributes (particles have their own;
    wrinkleMapScalar has one or four components)."""

    def __init__(self, files, recorded, dump):
        self.files = files
        by_name, kinds = collections.defaultdict(collections.Counter), {}
        formats, self.layouts = collections.defaultdict(collections.Counter), collections.defaultdict(dict)
        for v in recorded:
            d = dump.get((v.hash, v.perm))
            if d is None or d["error"]:
                continue
            words = struct.unpack(f"<{len(v.flat) // 4}I", v.flat)
            if v.stage == PIXEL and f"{v.hash:x}" in files.resources:
                slots = files.slot_of(v.hash)
                for at, spec in d["images"]:
                    if spec is None or None in at:
                        continue
                    name = slots.get(d["paths"].get(at[0], (0, None))[1])
                    if name is None:
                        continue
                    sharp = tuple(words[a] for a in at)
                    kind = spec[0], spec[1][:3]  # type; integer, storage, cube
                    by_name[name][kind] += 1
                    kinds.setdefault(kind, sharp)
            elif v.stage == VERTEX and v.hash in files.attributes:
                particle, names = files.vertex_kind(v.hash)
                layout = [None] * len(names)
                for at, spec in d["buffers"]:
                    offset = d["paths"].get(at[0], (0, None))[1]
                    slot = len(names) if offset is None else offset // 4
                    if spec and int(spec[3], 16) and slot < len(names):
                        layout[slot] = int(spec[3], 16), int(spec[4], 16), int(spec[7], 8)
                        formats[particle, names[slot]][layout[slot]] += 1
                self.layouts[particle, names][tuple(layout)] = None
        self.kinds = kinds
        self.engine = {name: c.most_common(1)[0][0] for name, c in by_name.items()}
        self.formats = {k: c.most_common(1)[0][0] for k, c in formats.items()}
        self.wrinkle = [k for k in formats[False, "wrinkleMapScalar"]]
        self.unknown = collections.Counter()

    def images(self, h, slots):
        """{table dword: T#} of a pixel shader drawn with a material binding `slots`."""
        out, bound = {}, dict(slots)
        for at, name in self.files.slot_of(h).items():
            texture = self.files.textures.get(bound.get(name[0])) if not name[1] else None
            if texture and name[0] != "g_tLightMap":
                kind = ("d", "001") if texture[1] == 2 else ("9", "000")
            else:
                kind = self.engine.get(name)
            if kind not in self.kinds:
                self.unknown[name] += 1
                kind = "9", "000"
            out[at] = kind
        return out

    def flat(self, dump, tables):
        """A flattened table buffer: `tables`: {table dword: value} behind user register 0."""
        words = [0] * dump["flat"]
        for dst, (parent, offset) in dump["paths"].items():
            if parent == 0 and offset in tables:
                words[dst] = tables[offset]
        return struct.pack(f"<{len(words)}I", *words)

    def pixel_flat(self, dump, kinds):
        return self.flat(dump, {at + i: x for at, kind in kinds.items() for i, x in enumerate(self.kinds[kind])})

    def vertex_flats(self, h, dump):
        particle, names = self.files.vertex_kind(h)
        usual = [self.formats.get((particle, n)) or self.formats.get((not particle, n)) for n in names]
        for i, name in enumerate(names):
            if usual[i] is None:
                self.unknown[name] += 1
                usual[i] = 14, 7, 0o7654
        layouts = [usual] + [[f or u for f, u in zip(layout, usual)] for layout in self.layouts.get((particle, names), ())]
        if "wrinkleMapScalar" in names:
            at = names.index("wrinkleMapScalar")
            layouts += [layout[:at] + [f] + layout[at + 1:] for layout in layouts for f in self.wrinkle]
        for layout in layouts:
            yield self.flat(dump, {4 * slot + i: x for slot, f in enumerate(layout)
                                   for i, x in enumerate(vertex_buffer(f, slot))})


# ---- the list

def generate(files, wanted, colors_of, like, words_of):
    """The variants (without descriptors) of the shaders `wanted`: {(hash, runtime): Variant}."""
    out = {}
    for h in sorted(wanted):
        pixel = h in files.vertex_of
        if pixel:
            runtimes = {tuple(pixel_runtime(files, h, vs, c)) for vs in files.vertex_of[h]
                        for c in files.targets(h, vs, colors_of)}
        else:
            runtimes = {tuple(vertex_runtime(files, h, struct.unpack(f"<{RUNTIME}I", like[VERTEX].runtime)))}
        for perm, r in enumerate(sorted(runtimes)):
            v = Variant()
            v.hash, v.perm, v.words = h, perm, words_of(h)
            v.stage, v.sw, v.rest = like[not pixel].stage, like[not pixel].sw, like[not pixel].rest
            v.user, v.flat, v.runtime = bytes(64), b"", struct.pack(f"<{RUNTIME}I", *r)
            out[h, r] = v
    return out


def copy_of(v, **changes):
    n = Variant()
    for name in Variant.__slots__:
        setattr(n, name, changes.get(name, getattr(v, name)))
    return n


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("techniques", type=Path, nargs="+")
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--list", type=Path, default=SHADERS / "tlou_shader_list.bin")
    parser.add_argument("--locations", type=Path, default=SHADERS / "shader_locations_CUSA00552.txt")
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--merge-only", action="store_true",
                        help="write the recorded list without its dead variants (DIR/merged_list.bin), nothing new")
    parser.add_argument("--dump", type=Path, help="a resource dump of the package's recorded variants, from before")
    args = parser.parse_args()
    args.work = args.work.resolve()
    args.work.mkdir(parents=True, exist_ok=True)

    files = Files(args.techniques)
    head, recorded, keys, order = read_list(args.list)
    known = collections.defaultdict(list)
    for v in recorded:
        known[v.hash].append(v)
    level = set(files.vertex_of) | set(files.attributes)
    here = sorted(recorded, key=lambda v: (v.hash, v.perm))
    print(f"{len(files.techniques)} techniques, {len(files.vertex_of)} pixel and {len(files.attributes)} vertex shaders; "
          f"{sum(h in known for h in level)} of them recorded; the list: {len(here)} variants of {len(known)} shaders")
    print("Recorded variants:")
    dump = read_resources(args.dump) if args.dump else translate(args.work, "recorded", head, here)
    if args.check:
        here = [v for v in here if v.hash in level]
    else:  # from here on the recorded list without its dead variants
        recorded, keys, order, dump = merge(recorded, keys, order, dump)
        if args.merge_only:
            write_list(args.work / "merged_list.bin", head, recorded, keys, order)
            return 0
        here = recorded
        known = collections.defaultdict(list)
        for v in recorded:
            known[v.hash].append(v)
    # --check learns from one half of the shaders and is judged on the other.
    shuffled = sorted({v.hash for v in here})
    random.Random(4).shuffle(shuffled)
    taught = set(shuffled[::2]) if args.check else set(shuffled)
    teachers = [v for v in here if v.hash in taught]
    descriptors = Descriptors(files, teachers, dump)
    colors_of = collections.defaultdict(collections.Counter)
    for v in teachers:
        if v.stage == PIXEL:
            r = struct.unpack(f"<{RUNTIME}I", v.runtime)
            for p in files.passes.get(v.hash, ()):
                colors_of[p][r[COLORS:COLORS + 16]] += 1
    drawn, others = 0, collections.Counter()  # the recordings against the executable's table
    for v in here:
        names = {p[0] for p in files.passes.get(v.hash, ())}
        if v.stage == PIXEL and names and names <= set(TARGETS):
            c = struct.unpack(f"<{RUNTIME}I", v.runtime)[COLORS:COLORS + 16]
            ok = any(c in files.targets(v.hash, vs, {}) for vs in files.vertex_of[v.hash])
            drawn += ok
            if not ok:
                others[(v.hash, *sorted(names), c[0] & 1023)] += 1
    print(f"  recorded render targets: {drawn} pixel shaders as in the executable's table, {sum(others.values())} not"
          + "".join(f"\n    {o[0]:x} {o[1:]}" for o in list(others)[:8]))
    here = [v for v in here if v.stage in (PIXEL, VERTEX)]
    rests = {s: collections.Counter(v.rest for v in here if v.stage == s) for s in (PIXEL, VERTEX)}
    like = {s: next(v for v in here if v.stage == s and v.rest == rests[s].most_common(1)[0][0]) for s in rests}
    print(f"  {len(descriptors.engine)} texture names, {len(descriptors.kinds)} kinds of texture, "
          f"{len(descriptors.formats)} vertex attributes, {len(colors_of)} passes")

    # The shipped locations and the new shaders' ones.
    lines = args.locations.read_text(encoding="ascii").splitlines()
    placed = {int(line.split()[0], 16) for line in lines if not line.startswith("#")}
    for h in sorted(level - placed):
        package, entry, code, length, footer, changes = files.locations[f"{h:x}"]
        where = "" if package == "patch" else "build/ps4/main/"
        lines.append(f"{h:016x} /app0/{where}{package}.psarc {entry} {code} {length} {footer}" + (f" p={changes}" if changes else ""))
    locations = args.work / "static_locations.txt"
    locations.write_text("\n".join(lines) + "\n", encoding="ascii", newline="\n")

    def words_of(h):
        return files.locations[f"{h:x}"][3] // 4

    wanted = {h for h in level if (h in known or not args.check) and (h in files.vertex_of or not files.fetches(h))}
    bare = generate(files, wanted, colors_of, like, words_of)
    print(f"Generated shaders, first translation ({len(bare)} variants of {len(wanted)} shaders):")
    first = translate(args.work, "bare", head, list(bare.values()), locations)

    # The same with descriptors: a pixel shader once per combination its materials bind.
    full, seen = collections.defaultdict(list), set()
    for (h, r), v in bare.items():
        d = first[h, v.perm]
        if d["error"]:
            continue
        if v.stage == VERTEX:
            flats = list(descriptors.vertex_flats(h, d))
        else:
            combinations = {tuple(sorted(descriptors.images(h, slots).items())) for slots in {()} | files.bound.get(h, set())}
            flats = [descriptors.pixel_flat(d, dict(c)) for c in sorted(combinations)]
        for flat in dict.fromkeys(flats):
            if (h, r, flat) not in seen:
                seen.add((h, r, flat))
                full[h].append(copy_of(v, flat=flat))
    if +descriptors.unknown:
        print(f"  not learned (taken as flat textures, four components): {descriptors.unknown.most_common(8)}")

    made = [copy_of(v, perm=i) for group in full.values() for i, v in enumerate(group)]
    print(f"Generated shaders, with descriptors ({len(made)} variants):")
    second = translate(args.work, "full", head, made, locations)
    if args.check:
        for label, group in (("Shaders it learned from", teachers),
                             ("The other half", [v for v in here if v.hash not in taught])):
            print(f"{label}:")
            compare(group, dump, made, second)
        return 0
    return finish(args, files, head, recorded, keys, order, known, made, dump, second)


def merge(variants, keys, order, dump):
    """The list without its dead variants: sessions recorded by older builds told apart variants
    the runtime now takes for one (it finds the first), and pipelines naming the others were never
    used. Permutations are numbered again and the pipelines and the warm-up order renamed."""
    groups, renamed, out, kept_dump = collections.defaultdict(dict), {}, [], {}
    for v in sorted(variants, key=lambda v: (v.hash, v.perm)):
        d = dump.get((v.hash, v.perm), dict(error="not dumped"))
        kept = groups[v.hash]
        identity = d.get("identity", ("failed", v.perm))
        if identity not in kept:
            kept[identity] = len(kept)
            out.append(copy_of(v, perm=kept[identity]))
            kept_dump[v.hash, kept[identity]] = d
        renamed[combine(v.hash, v.perm)] = combine(v.hash, kept[identity])
    names, blobs = {}, {}
    for name, blob in keys:
        assert key_name(blob) == name, name
        b = bytearray(blob)
        for at in range(8, 8 + 8 * (1 if name[0] == "c" else KEY_STAGES), 8):
            stage, = struct.unpack_from("<Q", b, at)
            struct.pack_into("<Q", b, at, renamed[stage] if stage else 0)
        names[name] = key_name(b)
        blobs.setdefault(names[name], bytes(b))
    first, *rest = order.decode().split("\n") if order else [""]
    rest = dict.fromkeys(names[n] for n in rest if n in names)
    print(f"  merged: {len(variants)} variants to {len(out)}, {len(keys)} pipelines to {len(blobs)}")
    return out, list(blobs.items()), "\n".join([first, *rest, ""]).encode() if order else order, kept_dump


def compare(here, dump, made, second):
    """The recorded variants' SPIR-V against the generated ones'."""
    generated = collections.defaultdict(set)
    for v in made:
        if not second[v.hash, v.perm]["error"]:
            generated[v.hash].add(second[v.hash, v.perm]["spirv"])
    result, missed = collections.Counter(), collections.defaultdict(list)
    runtimes = {(v.hash, v.runtime[:36], v.runtime[44:]) for v in made}  # without the step rates
    print(f"  runtime info the same: {sum((v.hash, v.runtime[:36], v.runtime[44:]) in runtimes for v in here)} of {len(here)}")
    for v in here:
        stage = "vertex" if v.stage == VERTEX else "pixel"
        same = dump[v.hash, v.perm]["spirv"] in generated[v.hash]
        result[stage, "variants", same] += 1
        if not same:
            missed[stage, v.hash].append(v.perm)
    for stage in ("pixel", "vertex"):
        shaders = {v.hash for v in here if (v.stage == VERTEX) == (stage == "vertex")}
        whole = sum((stage, h) not in missed for h in shaders)
        print(f"  {stage}: {result[stage, 'variants', True]} of "
              f"{result[stage, 'variants', True] + result[stage, 'variants', False]} recorded variants have a generated "
              f"one with the same SPIR-V; {whole} of {len(shaders)} shaders completely")
    for (stage, h), perms in list(missed.items())[:12]:
        print(f"    missed: {stage} {h:x} permutations {perms}, generated {len(generated[h])}")


def binds_more(recorded, generated):
    """Whether the generated variant is the recorded one with images the recorded one lacked."""
    a, b = ([spec for _, spec in d["images"]] for d in (recorded, generated))
    return len(a) == len(b) and a != b and all(x is None or x == y for x, y in zip(a, b))


def finish(args, files, head, recorded, keys, order, known, made, dump, second):
    """The recorded list, the variants it lacks and the pipelines that join them."""
    identities = collections.defaultdict(set)
    for (h, _), d in dump.items():
        identities[h].add(d.get("identity"))
    new, whole, filled = [], collections.defaultdict(list), 0
    for v in made:
        if not second[v.hash, v.perm]["error"]:
            whole[v.hash].append(v)
    # A variant recorded while one of its images was not bound (the flashlight's shadow, off) is not
    # found once it is; the generated one with that image is found both ways and takes its place.
    out = []
    for v in recorded:
        d = dump[v.hash, v.perm]
        for u in whole[v.hash] if v.stage == PIXEL and not d["error"] else ():
            e = second[u.hash, u.perm]
            if v.runtime == u.runtime and e["identity"] not in identities[v.hash] and binds_more(d, e):
                identities[v.hash].add(e["identity"])
                v, filled = copy_of(u, perm=v.perm), filled + 1
                break
        out.append(v)
    count = collections.Counter(v.hash for v in recorded)
    for group in whole.values():
        for v in group:
            d = second[v.hash, v.perm]
            if d["identity"] not in identities[v.hash]:
                new.append(copy_of(v, perm=count[v.hash]))
                count[v.hash] += 1
                identities[v.hash].add(d["identity"])
    out += new
    print(f"  {filled} recorded variants had an image unbound: replaced by the generated ones with it")
    # Pipelines: the recorded state of each pass, for the pairs without one.
    owner = {combine(v.hash, v.perm): v for v in recorded}
    states = collections.defaultdict(dict)
    pairs = collections.defaultdict(set)
    for t in files.techniques:
        pairs[t["vs"], t["ps"]].add(files.state_pass(t))
    drawn = set()
    for name, blob in keys:
        if len(blob) != 1600:
            continue
        ps, vs = (owner.get(struct.unpack_from("<Q", blob, at)[0]) for at in (KEY_PIXEL, KEY_VERTEX))
        if ps and vs:
            drawn.add((vs.hash, ps.hash))
            for p in pairs.get((vs.hash, ps.hash), ()):
                states[p].setdefault(blob[KEY_VERTEX + 8:], blob)
    by_hash = collections.defaultdict(list)
    for v in out:
        by_hash[v.hash].append(v)
    added, without = [], 0
    for (vs, ps), passes in sorted(pairs.items()):
        if not by_hash[vs] or not by_hash[ps]:
            continue
        blobs = set() if (vs, ps) in drawn else {b for p in passes for b in states[p].values()}
        if (vs, ps) in files.menu:
            colors = struct.pack("<16I", *files.colors(ps, MENU_TARGETS, 0xF))
            blobs |= {b[:KEY_COLORS] + colors + b[KEY_COLORS + 64:] for p in passes if p[0] == "Standard" for b in states[p].values()}
        if not blobs and (vs, ps) in drawn:
            continue
        made = 0
        for blob in blobs:
            colors = blob[KEY_COLORS:KEY_COLORS + 64]
            inputs = {struct.pack("<32I", *pixel_runtime(files, ps, vs, (0,) * 16)[INPUTS:COLORS])}
            for v in by_hash[ps]:
                if v.runtime[4 * COLORS:4 * COLORS + 64] != colors or v.runtime[4 * INPUTS:4 * COLORS] not in inputs:
                    continue
                for u in by_hash[vs]:
                    b = bytearray(blob)
                    struct.pack_into("<Q", b, KEY_PIXEL, combine(ps, v.perm))
                    struct.pack_into("<Q", b, KEY_VERTEX, combine(vs, u.perm))
                    added.append(bytes(b))
                    made += 1
        without += not made
    added = {key_name(b): b for b in added}
    path = args.work / "static_list.bin"
    write_list(path, head, out, keys + list(added.items()), order)
    shaders = collections.Counter(v.stage for v in {v.hash: v for v in new if v.hash not in known}.values())
    print(f"{len(new)} new variants ({shaders[PIXEL]} pixel and {shaders[VERTEX]} vertex shaders the list lacked), "
          f"{len(added)} new pipelines ({without} pairs without a learned state)")
    print(f"{path}: {len(out)} variants, {len(keys) + len(added)} pipelines, {path.stat().st_size / 1e6:.1f} MB")
    return 0


if __name__ == "__main__":
    sys.exit(main())
