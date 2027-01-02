from paths import ROOT
import contextlib
import hashlib
import io
import shutil
import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(ROOT.parent / 'tools'))
import tlou_shader_index as shader_index  # noqa: E402

BLOCK = 0x10000


def shader(number, words=8):
    """A shader binary: code ending in s_endpgm, input usage data, the OrbShdr footer."""
    code = struct.pack('<I', number) * (words - 1) + struct.pack('<I', 0xBF810000)
    footer = b'OrbShdr' + bytes(2) + len(code).to_bytes(3, 'little') + bytes(4) + struct.pack('<Q', number)
    return code + bytes(16) + footer


def write_psarc(path, entries):
    """A zlib PSARC of {name: data}, with its name list as entry 0."""
    names = list(entries)
    stored = [('', '\n'.join(names).encode())] + list(entries.items())
    sizes, body, records = [], b'', []
    for name, data in stored:
        records.append((hashlib.md5(name.encode()).digest(), len(sizes), len(data), len(body)))
        for at in range(0, len(data), BLOCK):
            plain = data[at:at + BLOCK]
            packed = zlib.compress(plain)
            packed = packed if len(packed) < len(plain) else plain
            sizes.append(len(packed) % BLOCK)
            body += packed
    toc_length = 32 + 30 * len(records) + 2 * len(sizes)
    header = struct.pack('>4sHH4sIIIII', b'PSAR', 1, 4, b'zlib', toc_length, 30, len(records), BLOCK, 0)
    toc = b''.join(md5 + struct.pack('>I', first) + length.to_bytes(5, 'big')
                   + (toc_length + offset).to_bytes(5, 'big') for md5, first, length, offset in records)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(header + toc + b''.join(struct.pack('>H', s) for s in sizes) + body)


class ShaderIndexTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.root, True)
        self.game, self.user = self.root / 'game', self.root / 'user'
        self.shipped, self.cache = self.root / 'shipped.txt', self.user / 'cache'
        self.stamp = self.cache / 'CUSA00557/shader-list.bin'
        self.stamp.parent.mkdir(parents=True)
        self.stamp.write_bytes(b'prepared')
        # Shader 2 lies past the first block, so reading it back needs the block arithmetic.
        self.level = bytes(BLOCK + 12) + shader(2)
        self.package('world-a', {'a.pak': shader(1), 'b.pak': self.level})

    def package(self, name, entries):
        write_psarc(self.game / f'build/ps4/main/{name}.psarc', entries)

    def ship(self, *lines):
        self.shipped.write_text('# hash path entry offset bytes footer\n' + '\n'.join(lines) + '\n')

    def line(self, number, package, entry, start, patches=''):
        guest = f'/app0/build/ps4/main/{package}.psarc'
        return f'{number:016x} {guest} {entry} {start} 32 {start + 48} {patches}'.rstrip()

    def run_index(self, update=None):
        with contextlib.redirect_stdout(io.StringIO()):
            return shader_index.player_index(self.game, update, self.shipped, self.user, self.cache)

    def test_an_index_that_fits_is_kept_and_so_is_the_prepared_cache(self):
        self.ship(self.line(1, 'world-a', 1, 0), self.line(2, 'world-a', 2, BLOCK + 12))
        self.assertIsNone(self.run_index())
        self.assertTrue(self.stamp.exists())

    def test_moved_shaders_are_found_with_their_patches_and_the_cache_is_prepared_again(self):
        self.ship(self.line(1, 'mp-levels', 7, 640, 'p=2:1'), self.line(2, 'world-a', 1, 0))
        path = self.run_index()
        index = shader_index.read_index(path)
        guest = '/app0/build/ps4/main/world-a.psarc'
        self.assertEqual(index[1], (guest, 1, 0, 32, 48, 'p=2:1'))
        self.assertEqual(index[2], (guest, 2, BLOCK + 12, 32, BLOCK + 60, ''))
        self.assertFalse(self.stamp.exists())

    def test_the_index_is_reused_until_a_package_changes(self):
        self.ship(self.line(1, 'mp-levels', 1, 0))
        path = self.run_index()
        self.stamp.write_bytes(b'prepared')
        self.assertEqual(self.run_index(), path)
        self.assertTrue(self.stamp.exists())
        self.package('world-a', {'new.pak': bytes(64), 'a.pak': shader(1)})
        self.assertEqual(shader_index.read_index(self.run_index())[1][1:3], (2, 0))

    def test_shaders_missing_or_with_other_code_are_left_out(self):
        self.package('world-a', {'a.pak': shader(1), 'b.pak': shader(3, words=12)})
        self.ship(*(self.line(n, 'mp-levels', 1, 0) for n in (1, 3, 4)))
        self.assertEqual(set(shader_index.read_index(self.run_index())), {1})

    def test_the_updates_patch_package_covers_the_games(self):
        update = self.root / 'update'
        write_psarc(self.game / 'patch.psarc', {'old.pak': shader(5)})
        write_psarc(update / 'patch.psarc', {'x.pak': bytes(64), 'new.pak': shader(5)})
        self.ship(self.line(5, 'mp-levels', 1, 0))
        self.assertEqual(shader_index.read_index(self.run_index(update))[5][:2], ('/app0/patch.psarc', 2))
        self.assertEqual(shader_index.read_index(self.run_index())[5][:2], ('/app0/patch.psarc', 1))

    def test_a_damaged_package_does_not_count_as_fitting(self):
        self.ship(self.line(1, 'world-a', 1, 0))
        (self.game / 'build/ps4/main/world-a.psarc').write_bytes(b'encrypted')
        files = shader_index.packages(self.game, None)
        self.assertFalse(shader_index.fits(shader_index.read_index(self.shipped), files))


if __name__ == '__main__':
    unittest.main()
