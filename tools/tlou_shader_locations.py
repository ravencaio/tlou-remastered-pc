#!/usr/bin/env python3
"""Indexes where each shader of The Last of Us sits in the game's own files, and what the game
changes in its code when it loads it (shader preparation: the port translates listed shader
variants from the player's own files, so no game code is shipped).

Every PS4 shader binary ends with an "OrbShdr" footer: its 64-bit hash at +16 (the hash the
runtime names shaders by) and the code length in bytes (24 bits at +9). The code ends with
s_endpgm a little before the footer (input usage data sits between). Naughty Dog keeps shaders in
.pak (levels, actors), .cxo/.pxo/.vxo files inside the PSARCs.

  python tools/tlou_shader_locations.py --index out.txt
        scans the packages and writes one line per shader (its first copy):
            <hash> <guest path> <entry> <code offset> <code bytes> <footer offset> [p=<patches>]
        entry: the PSARC's table of contents index (the name list is entry 0); offsets inside
        the stored file.
  python tools/tlou_shader_locations.py --index out.txt --codes codes.bin
        also compares the codes a session recorded (GOW3_VARIANT_RECORD=1 with
        GOW3_VARIANT_CHECK_CACHE=1 GOW3_VARIANT_CODE_DUMP=codes.bin) with the files and keeps
        what the game changed as p=<dword>:<xor>,... (hex): it sets MIMG dword0 bit 0 on most
        image instructions and turns some image_load_mip into image_load with the mip-level move
        before it into v_mov_b32 vN, 0 (6 Dec 2026: 708 of 747 pixel shaders, no vertex or
        compute shader). The render-size literals (render_size_literals.h) are not patches: the
        port writes them for its own render size.
  --only-codes keeps only the recorded shaders in the index.

The game's update (patch.psarc, /app0/patch.psarc through the update overlay) comes first: its
copies replace the disc's.
"""
import argparse
import struct
import sys
import time
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import tlou_find_shader as finder  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
END_PGM = struct.pack("<I", 0xBF810000)  # s_endpgm
SKIP_SUFFIXES = (".bnk", ".wem", ".mp4", ".bik", ".bk2", ".ogg")
# The 1080p render-size literals the game rewrites for its render size: 480, 270, 1/480, 1/270.
SIZE_LITERALS = {struct.unpack("<I", struct.pack("<f", v))[0]
                 for v in (480.0, 270.0, 4.0 / 1920.0, 4.0 / 1080.0)}


def packages(game):
    out = finder.packages(game)
    # The texture and movie packages hold no shaders (checked on 6 Dec 2026), and core.psarc
    # none of the ones the routes use; they are the slowest to read.
    return [p for p in out if "textures" not in p.name]


def guest_path(package, game):
    if package.is_relative_to(game):
        return "/app0/" + package.relative_to(game).as_posix()
    return "/app0/" + package.name  # the update's patch.psarc, at its folder's root


def shaders_in(data):
    """(hash, code offset, code bytes, footer offset) of every shader binary in an entry."""
    for pos, shader_hash, _ in finder.footers(data):
        if pos + 24 > len(data):
            continue
        length = int.from_bytes(data[pos + 9:pos + 12], "little")
        if length == 0 or length % 4 or length > pos:
            continue
        # The code ends with s_endpgm a few hundred bytes before the footer (input usage data sits
        # between). Its first instruction varies, so the start is found from the end: the last
        # aligned s_endpgm before the footer (checked against 301 runtime dumps on 6 Dec 2026).
        end = pos
        start = -1
        while True:
            end = data.rfind(END_PGM, max(0, pos - length - 2048), end)
            if end < 0:
                break
            if end % 4 == 0:
                start = end + 4 - length
                break
        if start < 0:
            continue
        yield shader_hash, start, length, pos


def build_index(game):
    index = {}
    started = time.time()
    for package in packages(game):
        count = new = 0
        t = time.time()
        path = guest_path(package, game)
        for entry, (name, read) in enumerate(finder.psarc_entries(package), start=1):
            if name.endswith(SKIP_SUFFIXES):
                continue
            data = read()
            for shader_hash, start, length, footer in shaders_in(data):
                count += 1
                if shader_hash in index:
                    continue
                new += 1
                index[shader_hash] = (package, path, entry, start, length, footer)
        print(f"{package.name}: {count} shaders, {new} new, {time.time() - t:.0f} s", flush=True)
    print(f"{len(index)} shaders indexed in {time.time() - started:.0f} s")
    return index


def read_codes(path):
    data = Path(path).read_bytes()
    pos = 0
    while pos + 16 <= len(data):
        shader_hash, stage, words = struct.unpack_from("<QII", data, pos)
        pos += 16
        yield shader_hash, stage, data[pos:pos + words * 4]
        pos += words * 4


def entry_data(package, entry):
    for i, (_, read) in enumerate(finder.psarc_entries(package), start=1):
        if i == entry:
            return read()
    return None


def compare(index, codes_path):
    """Patches per hash (list of (dword, xor)), and a summary."""
    stages = {0: "ps", 1: "vs", 2: "gs", 3: "es", 4: "hs", 5: "ls", 6: "cs"}
    result = Counter()
    patched_dwords = Counter()
    patches = {}
    wanted = {}
    for shader_hash, stage, code in read_codes(codes_path):
        wanted.setdefault(shader_hash, []).append((stage, code))
    by_entry = {}
    for shader_hash, variants in wanted.items():
        if shader_hash not in index:
            for stage, _ in variants:
                result[f"{stages.get(stage, stage)} not found"] += 1
            continue
        package, _, entry, _, _, _ = index[shader_hash]
        by_entry.setdefault((package, entry), []).append(shader_hash)
    for (package, entry), hashes in by_entry.items():
        data = entry_data(package, entry)
        for shader_hash in hashes:
            _, _, _, start, length, _ = index[shader_hash]
            file_code = data[start:start + length]
            for stage, code in wanted[shader_hash]:
                st = stages.get(stage, stage)
                if len(code) != len(file_code):
                    result[f"{st} other length"] += 1
                    continue
                diffs = []
                for i in range(0, len(code), 4):
                    a, = struct.unpack_from("<I", file_code, i)
                    b, = struct.unpack_from("<I", code, i)
                    if a != b and a not in SIZE_LITERALS:
                        diffs.append((i // 4, a ^ b))
                if not diffs:
                    result[f"{st} identical"] += 1
                    patches.setdefault(shader_hash, [])
                elif patches.setdefault(shader_hash, diffs) != diffs:
                    result[f"{st} two different patch lists"] += 1
                else:
                    result[f"{st} patched"] += 1
                    patched_dwords[len(diffs)] += 1
    for key, value in sorted(result.items()):
        print(f"  {value:6d}  {key}")
    if patched_dwords:
        print("  dwords the game changed per patched shader:",
              ", ".join(f"{d}: {n}" for d, n in sorted(patched_dwords.items())))
    return patches


def write_index(index, patches, out_path, only_codes):
    lines = 0
    with open(out_path, "w", encoding="utf-8", newline="\n") as out:
        out.write("# The Last of Us Remastered (CUSA00552, update 1.11): where each shader is in the "
                  "game's files\n")
        out.write("# hash guest-path psarc-entry code-offset code-bytes footer-offset "
                  "[p=dword:xor,... what the game changes at load]\n")
        for shader_hash, (_, path, entry, start, length, footer) in sorted(index.items()):
            if only_codes and shader_hash not in patches:
                continue
            line = f"{shader_hash:016x} {path} {entry} {start} {length} {footer}"
            if patches.get(shader_hash):
                line += " p=" + ",".join(f"{d:x}:{x:x}" for d, x in patches[shader_hash])
            out.write(line + "\n")
            lines += 1
    print(f"{lines} shaders -> {out_path}")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--game", type=Path, default=ROOT.parent / "CUSA00552")
    parser.add_argument("--index", type=Path, required=True, help="index file to write")
    parser.add_argument("--codes", type=Path, help="recorded codes to compare")
    parser.add_argument("--only-codes", action="store_true",
                        help="index only the shaders of --codes")
    args = parser.parse_args()
    index = build_index(args.game)
    patches = compare(index, args.codes) if args.codes else {}
    write_index(index, patches, args.index, args.only_codes)


if __name__ == "__main__":
    main()
