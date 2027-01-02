"""The shader location index for the player's own copy of the game.

The shipped index (gow3_pc/shaders/shader_locations_CUSA00552.txt) says where each listed shader is
in the US release with update 1.11. Another release, or a copy without the update, holds the same
shaders in other places: on CUSA00557 1.00, 3,503 of the 29,789 were elsewhere, the shader
preparation left 3,357 variants out and the game compiled them while playing.

probe_tlou.py calls player_index() before a start with the shader preparation on. When the shipped
index does not fit the player's packages, they are scanned once (tlou_shader_locations.py) and an
index for them is written in the player data's folder. The game files are only read.
"""
import hashlib
import os
import struct
import sys
import zlib
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import tlou_find_shader as finder  # noqa: E402
import tlou_shader_locations as locations  # noqa: E402

INDEX_NAME = "shader_locations.txt"
SOURCE = "# source "
SAMPLES = 8       # shaders checked in each package
MAX_WORKERS = 4   # each holds a whole package entry in memory


def read_index(path):
    """{hash: (guest path, entry, code offset, code bytes, footer offset, "p=..." or "")}."""
    index = {}
    for line in Path(path).read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        shader, guest, entry, start, length, footer, *patches = line.split()
        index[int(shader, 16)] = (guest, int(entry), int(start), int(length), int(footer),
                                  patches[0] if patches else "")
    return index


def packages(game, update):
    """{guest path: file} of the packages that can hold shaders. The update's patch.psarc covers
    the game folder's, as in the runtime's overlay."""
    found = {}
    for folder in (update, game):
        if folder and (folder / "patch.psarc").is_file():
            found["/app0/patch.psarc"] = folder / "patch.psarc"
            break
    for path in sorted((game / "build/ps4/main").glob("*.psarc")):
        if "textures" not in path.name:
            found[f"/app0/build/ps4/main/{path.name}"] = path
    return found


def signature(files, shipped):
    """Names the packages (by size and time) and the shipped index an index was made from."""
    digest = hashlib.sha256(Path(shipped).read_bytes())
    for guest, path in files.items():
        stat = path.stat()
        digest.update(f"{guest} {stat.st_size} {stat.st_mtime_ns}\n".encode())
    return digest.hexdigest()


class Package:
    """Byte ranges of a PSARC's entries, inflating only the blocks that cover them."""

    def __init__(self, path):
        self.file = open(path, "rb")
        try:
            header = struct.unpack(">4sHH4sIIIII", self.file.read(32))
            magic, _, _, compression, toc_length, self.entry_size, self.count, self.block, _ = header
            if magic != b"PSAR" or compression != b"zlib":
                raise ValueError(f"{path}: not a zlib PSARC")
            self.toc = self.file.read(toc_length - 32)
        except BaseException:
            self.file.close()
            raise
        self.width = 2 if self.block <= 0x10000 else 3 if self.block <= 0x1000000 else 4

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.file.close()

    def stored(self, block):
        at = self.count * self.entry_size + block * self.width
        return int.from_bytes(self.toc[at:at + self.width], "big") or self.block

    def read(self, entry, start, size):
        """The bytes, or b"" when the entry does not reach that far."""
        if not 0 < entry < self.count:
            return b""
        record = self.toc[entry * self.entry_size:(entry + 1) * self.entry_size]
        first = int.from_bytes(record[16:20], "big")
        length = int.from_bytes(record[20:25], "big")
        if start + size > length:
            return b""
        begin, end = start // self.block, (start + size - 1) // self.block
        self.file.seek(int.from_bytes(record[25:30], "big")
                       + sum(self.stored(first + b) for b in range(begin)))
        out = bytearray()
        for b in range(begin, end + 1):
            data = self.file.read(self.stored(first + b))
            plain = min(self.block, length - b * self.block)
            out += data if len(data) == plain else zlib.decompress(data)
        return bytes(out[start - begin * self.block:][:size])


def fits(index, files):
    """Whether the index's packages are all here and a sample of its shaders is where it says."""
    by_package = {}
    for shader, (guest, entry, _, _, footer, _) in index.items():
        by_package.setdefault(guest, []).append((shader, entry, footer))
    for guest, shaders in by_package.items():
        if guest not in files:
            return False
        try:
            with Package(files[guest]) as package:
                for shader, entry, footer in shaders[::max(1, len(shaders) // SAMPLES)][:SAMPLES]:
                    data = package.read(entry, footer, 24)
                    if data[:7] != b"OrbShdr" or struct.unpack_from("<Q", data, 16)[0] != shader:
                        return False
        except (OSError, ValueError, struct.error, zlib.error):
            return False
    return True


def scan(path, wanted):
    """{hash: (entry, code offset, code bytes, footer offset)}: the package's first copy of each
    wanted shader ({hash: code bytes}) with the same length of code."""
    found = {}
    for entry, (name, read) in enumerate(finder.psarc_entries(path), start=1):
        if name.endswith(locations.SKIP_SUFFIXES):
            continue
        for shader, start, length, footer in locations.shaders_in(read()):
            if shader not in found and wanted.get(shader) == length:
                found[shader] = (entry, start, length, footer)
    return found


def build(index, files):
    """The index with each shader's place in these packages; shaders they do not hold are left
    out. The load patches belong to the shader's code, so they stay the same."""
    wanted = {shader: place[3] for shader, place in index.items()}
    workers = max(1, min(MAX_WORKERS, os.cpu_count() or 1, len(files)))
    with ProcessPoolExecutor(workers) as pool:
        # The largest first: one started last would keep the others waiting.
        jobs = {guest: pool.submit(scan, path, wanted)
                for guest, path in sorted(files.items(), key=lambda f: -f[1].stat().st_size)}
        results = {guest: jobs[guest].result() for guest in files}
    built = {}
    for guest, found in results.items():
        for shader, place in found.items():
            built.setdefault(shader, (guest, *place, index[shader][5]))
    return built


def made_from(path):
    try:
        with open(path, encoding="utf-8") as f:
            return next((line[len(SOURCE):].strip() for line in f if line.startswith(SOURCE)), None)
    except OSError:
        return None


def player_index(game, update, shipped, folder, cache):
    """The index to use instead of the shipped one, or None when the shipped one fits."""
    game, folder, target = Path(game), Path(folder), Path(folder) / INDEX_NAME
    files = packages(game, Path(update) if update else None)
    source = signature(files, shipped)
    if made_from(target) == source:
        return target
    index = read_index(shipped)
    if not files or fits(index, files):
        return None
    print("Shader locations: this copy of the game keeps its shaders in other places than the "
          "shipped index says; reading its packages once (a minute or two on an SSD)", flush=True)
    built = build(index, files)
    if not built:
        print("Shader locations: no listed shader found; the shipped index is used", flush=True)
        return None
    temporary = target.with_name(target.name + ".tmp")
    with open(temporary, "w", encoding="utf-8", newline="\n") as out:
        out.write("# Where each shader is in the player's copy of the game (tools/tlou_shader_index.py)\n"
                  f"{SOURCE}{source}\n")
        for shader, (guest, entry, start, length, footer, patches) in sorted(built.items()):
            out.write(f"{shader:016x} {guest} {entry} {start} {length} {footer} {patches}".rstrip() + "\n")
    # A cache prepared with the wrong places counts as prepared: without its stamp the runtime
    # prepares it again, adding only what it lacks. Before the rename: a start stopped here repeats.
    for stamp in Path(cache).glob("*/shader-list.bin"):
        stamp.unlink()
    os.replace(temporary, target)
    print(f"Shader locations: {len(built)} of {len(index)} listed shaders found -> {target}", flush=True)
    return target
