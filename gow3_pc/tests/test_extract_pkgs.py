"""Unpacking the player's PKGs (tools/install_update.py, tools/extract_tlou_pkgs.py), without PkgTool."""
from paths import ROOT
import contextlib
import io
import os
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(ROOT.parent / 'tools'))
import extract_tlou_pkgs as extract  # noqa: E402
import install_update  # noqa: E402
import probe_tlou  # noqa: E402

CORRUPT = ('\nUnhandled Exception: System.Exception: inode 0 is corrupt. \n'
           '   at LibOrbisPkg.PFS.PfsReader..ctor()\n   at PkgTool.Program.Main(String[] args)\n')
DISK_FULL = ('\nUnhandled Exception: System.IO.IOException: There is not enough space on the disk.\n'
             '   at PkgTool.Program.Main(String[] args)\n')


class PasscodeTests(unittest.TestCase):
    def unpack(self, *results, passcode=None):
        """The PkgTool command lines extract_pkg runs when PkgTool ends with these (code, stderr)."""
        done = [mock.Mock(returncode=code, **{'communicate.return_value': ('', error), 'poll.return_value': code})
                for code, error in results]
        with mock.patch.object(install_update, 'TOOL', Path(__file__)), \
                mock.patch.object(install_update.subprocess, 'Popen', side_effect=done) as run:
            try:
                install_update.extract_pkg('game.pkg', 'out', passcode)
                error = None
            except install_update.UpdateError as caught:
                error = str(caught)
        return [call.args[0][1:] for call in run.call_args_list], error

    def test_a_pkg_whose_own_key_fails_opens_with_the_fake_passcode(self):
        commands, error = self.unpack((1, CORRUPT), (0, ''))
        self.assertIsNone(error)
        self.assertEqual(commands, [['pkg_extract', 'game.pkg', 'out'],
                                    ['pkg_extract', '--passcode', '0' * 32, 'game.pkg', 'out']])

    def test_another_failure_is_reported_with_its_reason_and_not_repeated(self):
        commands, error = self.unpack((1, DISK_FULL))
        self.assertEqual(len(commands), 1)
        self.assertIn('not enough space on the disk', error)

    def test_a_given_passcode_is_the_only_one_tried(self):
        commands, error = self.unpack((1, CORRUPT), passcode='A' * 32)
        self.assertEqual(commands, [['pkg_extract', '--passcode', 'A' * 32, 'game.pkg', 'out']])
        self.assertIn('inode 0 is corrupt', error)


class DestinationTests(unittest.TestCase):
    def test_a_folder_with_other_files_is_kept(self):
        with tempfile.TemporaryDirectory() as folder:
            pkg = Path(folder, 'game.pkg')
            pkg.touch()
            own = Path(folder, 'CUSA00557/eboot.bin')    # a game folder without uroot
            own.parent.mkdir()
            own.touch()
            info = extract.PkgInfo(pkg, 'gd', 'CUSA00557', '01.11', '', {})
            with mock.patch.object(extract, 'extract_pkg') as unpacked, \
                    self.assertRaisesRegex(extract.UpdateError, 'already exists'):
                extract.unpack({'gd': [info], 'gp': [], 'ac': []}, Path(folder), log=lambda _: None)
            unpacked.assert_not_called()
            self.assertTrue(own.is_file())


class CancelTests(unittest.TestCase):
    def test_stopping_ends_pkgtool(self):
        install_update.cancel.clear()
        self.addCleanup(install_update.cancel.clear)
        real, started = subprocess.Popen, []

        def sleeper(command, **options):
            started.append(real([sys.executable, '-c', 'import time; time.sleep(60)'], **options))
            threading.Timer(0.5, install_update.cancel.set).start()
            return started[0]

        with mock.patch.object(install_update, 'TOOL', Path(__file__)), \
                mock.patch.object(install_update.subprocess, 'Popen', side_effect=sleeper), \
                self.assertRaises(install_update.Cancelled):
            install_update.run_tool('pkg_extract')
        self.assertIsNotNone(started[0].poll())


class UpdateFolderTests(unittest.TestCase):
    def test_an_update_beside_an_unpacked_game_is_found(self):
        with tempfile.TemporaryDirectory() as folder:
            game, update = Path(folder, 'CUSA00557/uroot'), Path(folder, 'CUSA00557-patch/uroot')
            for path in (game, update):
                path.mkdir(parents=True)
                (path / 'eboot.bin').touch()
                (path / 'sce_sys').mkdir()
                (path / 'sce_sys/param.sfo').touch()
            with mock.patch.dict(os.environ):
                os.environ.pop('TLOU_UPDATE', None)
                self.assertEqual(probe_tlou.find_update(game), update.resolve())


class VerifyOnlyTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.pkg = self.root / 'game.pkg'
        self.pkg.touch()
        self.uroot = self.root / 'CUSA00557/uroot'
        for name, magic in extract.MAGIC_CHECKS.items():
            path = self.uroot / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(magic)
        self.french = self.uroot / 'build/ps4/main/sound1/streams/speech/french-sp.psarc'
        self.french.parent.mkdir(parents=True)
        self.french.write_bytes(b'PSAR')

    def verify(self):
        info = extract.PkgInfo(self.pkg, 'gd', 'CUSA00557', '01.11', '', {})
        output = io.StringIO()
        with mock.patch.object(extract, 'inspect_pkg', return_value=info), \
                contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
            return extract.main([str(self.root), str(self.root), '--verify-only', '--english-only']), output.getvalue()

    def test_checking_deletes_nothing(self):
        code, output = self.verify()
        self.assertEqual(code, 0, output)
        self.assertTrue(self.french.is_file())

    def test_a_damaged_executable_is_reported(self):
        (self.uroot / 'eboot.bin').write_bytes(b'\x7fELF')
        code, output = self.verify()
        self.assertEqual(code, 1)
        self.assertIn('eboot.bin', output)


if __name__ == '__main__':
    unittest.main()
