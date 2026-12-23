#!/usr/bin/env python3
"""What The Last of Us Remastered changes in a pixel shader's code when it loads it.

A port of PatchGradientAdjust (0xc3ba30 of the 1.11 executable, ngen/shader-pool.cpp in
TLOUDecomp): bit 0 of the first dword of most image sample instructions is set, image_load_mip
becomes image_load, VOP1 opcode 0x3a becomes `v_mov_b32 vdst, 0`. The function also rewrites the
1080p literals (480, 270, 1/480, 1/270) for the render size; the port does that itself when it
reads a shader from the files (Shader::WriteRenderSizeLiterals), so they are left alone here.

  python tools/tlou_shader_patch.py --check codes.bin     against the codes the runtime recorded
"""
import argparse
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SAMPLE_OPS = 0x636360DB63636363  # bit n: MIMG opcode 0x20 + n


def patches(code):
    """[(dword index, xor)] the game's load applies to `code` (a sequence of dwords)."""
    out, i, n = [], 0, len(code)
    while i < n:
        w = code[i]
        if w & 0xFF800000 == 0xBF800000:  # SOPP
            i += 1
        elif w & 0xFF800000 == 0xBF000000:  # SOPC
            i += 2 if w & 0xFF == 0xFF or w & 0xFF00 == 0xFF00 else 1
        elif w & 0xFF800000 == 0xBE800000:  # SOP1
            i += 2 if w & 0xFF == 0xFF else 1
        elif w & 0xF0000000 == 0xB0000000:  # SOPK
            i += 1
        elif w & 0xC0000000 == 0x80000000:  # SOP2
            i += 2 if w & 0xFF == 0xFF or w & 0xFF00 == 0xFF00 else 1
        elif w & 0xFE000000 == 0x7C000000:  # VOPC
            i += 2 if w & 0x1FF == 0xFF else 1
        elif w & 0xFE000000 == 0x7E000000:  # VOP1
            if w >> 9 & 0xFF == 0x3A:
                out.append((i, w ^ (w & 0xFFFE0000 | 0x280)))
            i += 2 if w & 0x1FF == 0xFF else 1
        elif w & 0xFC000000 == 0xD0000000:  # VOP3
            i += 2
        elif not w & 0x80000000:  # VOP2; 0x20 and 0x21 always carry a literal
            i += 2 if w & 0x1FF == 0xFF or (w >> 25 & 0x3F) | 1 == 0x21 else 1
        elif w & 0xF8000000 == 0xC0000000:  # SMRD
            i += 2 if w & 0xFF == 0xFF else 1
        elif w & 0xFC000000 in (0xD8000000, 0xE0000000, 0xE8000000, 0xF8000000):  # DS MUBUF MTBUF EXP
            i += 2
        elif w & 0xFC000000 == 0xF0000000:  # MIMG
            op = w >> 18 & 0x7F
            if op >= 0x20 and op < 0x60 and SAMPLE_OPS >> (op - 0x20) & 1:
                if not w & 1:
                    out.append((i, 1))
            elif op == 1:
                out.append((i, w ^ (w & 0xFE03FFFF)))
            i += 2
        else:  # VINTRP
            i += 1
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", type=Path, required=True, help="codes.bin (GOW3_VARIANT_CODE_DUMP)")
    parser.add_argument("--index", type=Path, default=ROOT / "gow3_pc/shaders/shader_locations_CUSA00552.txt")
    args = parser.parse_args()
    sys.path.insert(0, str(ROOT / "tools"))
    import collections

    import tlou_shader_locations
    codes = {h: data for h, _, data in tlou_shader_locations.read_codes(args.check)}
    result, examples = collections.Counter(), []
    for line in open(args.index):
        if line.startswith("#"):
            continue
        p = line.split()
        h = int(p[0], 16)
        if h not in codes:
            result["no recorded code"] += 1
            continue
        raw = codes[h]
        code = list(struct.unpack(f"<{len(raw) // 4}I", raw))
        want = []
        if len(p) > 6:
            want = [tuple(int(x, 16) for x in q.split(":")) for q in p[6][2:].split(",")]
        for at, x in want:  # back to what the file holds
            code[at] ^= x
        got = patches(code)
        kind = "patched" if want else "as in the file"
        same = sorted(got) == sorted(want)
        result[(kind, "same" if same else "different", p[1].rsplit("/", 1)[1])] += 1
        if not same and len(examples) < 6:
            examples.append((p[0], p[1], [(hex(a), hex(b)) for a, b in got[:4]], [(hex(a), hex(b)) for a, b in want[:4]]))
    total = collections.Counter()
    for k, n in result.items():
        total[k if isinstance(k, str) else k[:2]] += n
    print(dict(total))
    print("different, by package:", {k: n for k, n in result.items() if not isinstance(k, str) and k[1] == "different"})
    for e in examples:
        print("  ", *e)
    return 0


if __name__ == "__main__":
    sys.exit(main())
