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
"""
import argparse
import datetime
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import gow3_data  # noqa: E402

KINDS = (".meta", ".spv", ".key")


def read_pack_index(path, profile):
    """{file name: (offset, size)} of a pack in the seed layout (a prepared-*.pack the runtime's
    shader preparation wrote into the cache), or {} when it is not one of this profile."""
    with path.open("rb") as pack:
        if pack.read(8) != b"GOW3SEED":
            return {}
        version, profile_size = struct.unpack("<II", pack.read(8))
        if version != 1 or pack.read(profile_size) != profile:
            return {}
        (id_size,) = struct.unpack("<I", pack.read(4))
        pack.seek(id_size, 1)
        (count,) = struct.unpack("<I", pack.read(4))
        entries = {}
        for _ in range(count):
            (name_size,) = struct.unpack("<H", pack.read(2))
            name = pack.read(name_size).decode("utf-8")
            entries[name] = struct.unpack("<QQ", pack.read(16))
        return entries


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

    # {file name: (size, read)}: the loose files, then the prepared packs' blobs the folder lacks
    # (the runtime reads them the same way).
    blobs = {}
    for f in sorted(cache.iterdir()):
        if f.suffix in KINDS and f.is_file():
            blobs[f.name] = (f.stat().st_size, f.read_bytes)
    for pack in sorted(cache.glob("prepared-*.pack")):
        entries = read_pack_index(pack, profile)
        if not entries:
            print(f"Skipped {pack.name}: not a pack of this cache's profile")
        for name, (offset, size) in entries.items():
            if name not in blobs and Path(name).suffix in KINDS:
                def read(pack=pack, offset=offset, size=size):
                    with pack.open("rb") as source:
                        source.seek(offset)
                        return source.read(size)
                blobs[name] = (size, read)
    if (cache / "warmup-order.bin").is_file():
        order_file = cache / "warmup-order.bin"
        blobs["warmup-order.bin"] = (order_file.stat().st_size, order_file.read_bytes)
    files = list(blobs)
    counts = {kind: sum(Path(name).suffix == kind for name in files) for kind in KINDS}
    stamp = datetime.datetime.now().isoformat(timespec="seconds")
    # The id tells the runtime a seed it has not seen (its pipelines are then precompiled).
    seed_id = (f"{args.name} {stamp}: {counts['.key']} pipelines, {counts['.meta']} shader "
               f"descriptions, {counts['.spv']} SPIR-V").encode("utf-8")

    names = [name.encode("utf-8") for name in files]
    sizes = [blobs[name][0] for name in files]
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
        for name in files:
            out.write(blobs[name][1]())
    temp.replace(target)
    print(f"Seed {target}: {counts['.key']} pipelines, {counts['.meta']} metas, {counts['.spv']} "
          f"SPIR-V, {target.stat().st_size / 2**20:.1f} MiB")


if __name__ == "__main__":
    main()
