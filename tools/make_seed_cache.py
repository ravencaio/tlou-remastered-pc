"""Make a seed shader cache pack from a played cache (GOW3_SEED_CACHE, vk_pipeline_serialization.cpp).

A seed is one file holding a cache's shader descriptions (.meta), SPIR-V (.spv) and pipeline keys
(.key), the GPU shader profile they were made for (profile.bin) and the order the pipelines were
last used in (warmup-order.bin). Put it in seed-cache/ next to gow3-probe.exe (or point
GOW3_SEED_CACHE_DIR at its folder), one pack per GPU shader profile: when the player's GPU has the
pack's profile, the runtime reads the seed's files where its cache has none, so those shaders come
from the seed instead of compiling while they play. Pipeline binaries are not part of a seed (they
belong to one driver); the runtime's precompile (GOW3_PRECOMPILE) makes them in the background
after the warm-up.

    python tools/make_seed_cache.py --name nvidia
    python tools/make_seed_cache.py --name nvidia --cache <folder> --out gow3_pc/out/seed-cache

Pack layout (little endian; DataBase::AttachSeed reads it): "GOW3SEED", u32 version 1,
u32 profile size, the profile, u32 id size, the id (UTF-8), u32 count, then per file u16 name size,
the name, u64 offset from the start of the file, u64 size; then the files' data.

A cache the shader preparation filled keeps most of it in prepared.pack
(video_core/prepared_pack.h); those files go into the seed as well.
"""
import argparse
import datetime
import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import gow3_data  # noqa: E402

KINDS = (".meta", ".spv", ".key")


def prepared_files(cache):
    """{file name: bytes} of the cache's prepared.pack, without what later sessions took over."""
    pack = cache / "prepared.pack"
    if not pack.is_file():
        return {}
    data = pack.read_bytes()
    magic, version, count, at, _, pack_id = struct.unpack_from("<IIQQQQ", data)
    if magic != 0x45525047 or version != 1:
        sys.exit(f"{pack}: not a prepared pack this tool knows")
    hidden = set()
    log = cache / "prepared.log"
    if log.is_file():
        for line in log.read_text(encoding="utf-8").splitlines():
            owner, _, name = line.partition(" ")
            if int(owner, 16) == pack_id:
                hidden.add(name)
    files = {}
    for _ in range(count):
        offset, stored, size, _, name_size = struct.unpack_from("<QQQQH", data, at)
        name = data[at + 34:at + 34 + name_size].decode("utf-8")
        at += 34 + name_size
        if name not in hidden:
            blob = data[offset:offset + stored]
            files[name] = blob if stored == size else zlib.decompress(blob)
    return files


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--name", required=True, help="the pack's name (one per GPU shader profile)")
    parser.add_argument("--cache", type=Path,
                        default=gow3_data.data_root(ROOT) / "tlou-user/cache/CUSA00552",
                        help="the played cache (default: the player data's tlou-user/cache/CUSA00552)")
    parser.add_argument("--out", type=Path, default=ROOT / "gow3_pc/out/seed-cache",
                        help="the seed-cache folder (default: gow3_pc/out/seed-cache)")
    args = parser.parse_args()

    cache = args.cache.resolve()
    profile_file = cache / "profile.bin"
    if not profile_file.is_file():
        sys.exit(f"No profile.bin in {cache}: not a shader cache")
    profile = profile_file.read_bytes()

    files = prepared_files(cache)
    files.update((f.name, f) for f in cache.iterdir() if f.suffix in KINDS and f.is_file())
    files = dict(sorted(files.items()))
    if (cache / "warmup-order.bin").is_file():
        files["warmup-order.bin"] = cache / "warmup-order.bin"
    counts = {kind: sum(name.endswith(kind) for name in files) for kind in KINDS}
    stamp = datetime.datetime.now().isoformat(timespec="seconds")
    # The id tells the runtime a seed it has not seen (its pipelines are then precompiled).
    seed_id = (f"{args.name} {stamp}: {counts['.key']} pipelines, {counts['.meta']} shader "
               f"descriptions, {counts['.spv']} SPIR-V").encode("utf-8")

    names = [name.encode("utf-8") for name in files]
    sizes = [len(f) if isinstance(f, bytes) else f.stat().st_size for f in files.values()]
    header = (b"GOW3SEED" + struct.pack("<II", 1, len(profile)) + profile
              + struct.pack("<I", len(seed_id)) + seed_id + struct.pack("<I", len(files)))
    index_size = sum(2 + len(n) + 16 for n in names)
    offset = len(header) + index_size
    index = bytearray()
    for name, size in zip(names, sizes):
        index += struct.pack("<H", len(name)) + name + struct.pack("<QQ", offset, size)
        offset += size

    args.out.mkdir(parents=True, exist_ok=True)
    target = args.out / f"{args.name}.pack"
    temp = target.with_suffix(".pack.tmp")
    with temp.open("wb") as out:
        out.write(header)
        out.write(index)
        for file in files.values():
            out.write(file if isinstance(file, bytes) else file.read_bytes())
    temp.replace(target)
    print(f"Seed {target}: {counts['.key']} pipelines, {counts['.meta']} metas, {counts['.spv']} "
          f"SPIR-V, {target.stat().st_size / 2**20:.1f} MiB")


if __name__ == "__main__":
    main()
