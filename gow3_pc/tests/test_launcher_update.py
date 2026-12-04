"""Update validation and fallback tool loading in launcher/tlou_launcher.pyw and tools/probe_tlou.py."""
from paths import ROOT
import importlib.machinery
import importlib.util
import shutil
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPO = ROOT.parent


def _load_module(name, path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


def _build_sfo(entries):
    """Build a minimal valid PS4 param.sfo binary from {key: str | int}."""
    key_blob = bytearray()
    val_blob = bytearray()
    index = bytearray()
    keys_offset = 20 + len(entries) * 16
    for key, value in sorted(entries.items()):
        key_at = len(key_blob)
        key_blob.extend(key.encode("ascii") + b"\x00")
        val_at = len(val_blob)
        if isinstance(value, int):
            kind = 0x0404
            raw = struct.pack("<I", value)
            length = max_len = 4
        else:
            kind = 0x0204
            raw = value.encode("utf-8") + b"\x00"
            length = len(raw)
            max_len = (length + 3) & ~3
            raw = raw.ljust(max_len, b"\x00")
        val_blob.extend(raw)
        index.extend(struct.pack("<HHIII", key_at, kind, length, max_len, val_at))
    while len(key_blob) % 4:
        key_blob.append(0)
    values_offset = keys_offset + len(key_blob)
    header = struct.pack("<IIIII", 0x46535000, 0x00000101, keys_offset, values_offset, len(entries))
    return bytes(header + index + key_blob + val_blob)


def _write_dump(folder, sfo_entries, eboot_bytes=b"ELF-1.11"):
    (folder / "sce_sys").mkdir(parents=True, exist_ok=True)
    (folder / "eboot.bin").write_bytes(eboot_bytes)
    (folder / "sce_sys/param.sfo").write_bytes(_build_sfo(sfo_entries))


class LauncherUpdateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.launcher = _load_module("tlou_launcher_update_test", REPO / "launcher/tlou_launcher.pyw")
        cls.probe = _load_module("probe_tlou_update_test", REPO / "tools/probe_tlou.py")

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="tlou-update-test-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.game = self.tmp / "CUSA00552"
        _write_dump(self.game, {"CATEGORY": "gd", "TITLE_ID": "CUSA00552", "APP_VER": "01.00", "ATTRIBUTE": 0})

    def test_native_sfo_reader_parses_strings_and_ints(self):
        sfo_path = self.game / "sce_sys/param.sfo"
        parsed = self.launcher._read_sfo_native(sfo_path)
        self.assertEqual(parsed["CATEGORY"], "gd")
        self.assertEqual(parsed["TITLE_ID"], "CUSA00552")
        self.assertEqual(parsed["APP_VER"], "01.00")
        self.assertEqual(parsed["ATTRIBUTE"], 0)

    def test_check_update_folder_uses_native_fallback_when_install_update_missing(self):
        patch = self.tmp / "CUSA00552-patch"
        _write_dump(patch, {"CATEGORY": "gp", "TITLE_ID": "CUSA00552", "APP_VER": "01.11"})
        with mock.patch.object(self.launcher, "tool", side_effect=ModuleNotFoundError("No module named 'install_update'")):
            root, problem = self.launcher.check_update_folder(patch, self.game)
            self.assertEqual(root, patch)
            self.assertIsNone(problem)
            self.assertIsNone(self.launcher.update_problem({"game": str(self.game)}))

    def test_uroot_subfolder_supported_by_found_update_and_probe(self):
        patch_outer = self.tmp / "CUSA00552-patch"
        patch_uroot = patch_outer / "uroot"
        _write_dump(patch_uroot, {"CATEGORY": "gp", "TITLE_ID": "CUSA00552", "APP_VER": "01.11"})
        with mock.patch.object(self.launcher, "tool", side_effect=ModuleNotFoundError("No module named 'install_update'")):
            self.assertEqual(self.launcher.found_update(self.game), patch_uroot)
            self.assertEqual(self.launcher.check_update_folder(patch_outer, self.game), (patch_uroot, None))
            self.assertIsNone(self.launcher.update_problem({"game": str(self.game)}))
        self.assertEqual(self.probe.find_update(self.game), patch_uroot.resolve())

    def test_corrupt_sfo_is_not_masked_as_update_no_files(self):
        patch = self.tmp / "CUSA00552-patch"
        _write_dump(patch, {"CATEGORY": "gp", "TITLE_ID": "CUSA00552", "APP_VER": "01.11"})
        (patch / "sce_sys/param.sfo").write_bytes(b"CORRUPT_DATA_1234567890")
        with mock.patch.object(self.launcher, "tool", side_effect=ModuleNotFoundError("No module named 'install_update'")):
            root, problem = self.launcher.check_update_folder(patch, self.game)
        self.assertIsNone(root)
        self.assertEqual(problem[0], "update_sfo_error")

    def test_internal_error_in_sfo_reader_is_not_masked(self):
        patch = self.tmp / "CUSA00552-patch"
        _write_dump(patch, {"CATEGORY": "gp", "TITLE_ID": "CUSA00552", "APP_VER": "01.11"})
        fake_mod = type("FakeInstallUpdate", (), {"sfo_values": staticmethod(lambda _p: (_ for _ in ()).throw(RuntimeError("boom")))})
        with mock.patch.object(self.launcher, "tool", return_value=fake_mod):
            with self.assertRaises(RuntimeError):
                self.launcher.check_update_folder(patch, self.game)

    def test_merged_with_base_executable_fallback_when_probe_missing(self):
        (self.game / "patch.psarc").write_bytes(b"PSAR")
        (self.game / "eboot.bin").write_bytes(b"\x00" * 32 + b"g3PNjYKWqnQ" + b"\x00" * 32)
        with mock.patch.object(self.launcher, "tool", side_effect=ModuleNotFoundError("No module named 'probe_tlou'")):
            self.assertTrue(self.launcher.merged_with_base_executable(self.game))


if __name__ == "__main__":
    unittest.main()
