"""What the player is told when the game stops (launcher/failures.py, tools/run_game.py)."""
from paths import ROOT
import re
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

sys.path[:0] = [str(ROOT.parent / 'launcher'), str(ROOT.parent / 'tools')]
import failures  # noqa: E402
import run_game  # noqa: E402

STARTED = '{"exit_code": 3}\n'
NO_MEMORY = 'memory: cannot commit 2588 MiB at 0x0 (error 1455)\n'


class DiagnoseTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.run_log, self.boot_log = Path(folder.name, 'run.log'), Path(folder.name, 'boot.log')

    def kind(self, run='', boot='', code=3):
        self.run_log.write_text(run, encoding='utf-8')
        self.boot_log.write_text(boot, encoding='utf-8')
        found = failures.diagnose(code, self.run_log, self.boot_log)
        return found and found[0]

    def test_a_normal_end_says_nothing(self):
        self.assertIsNone(self.kind(STARTED, NO_MEMORY, code=0))

    def test_reasons(self):
        for expected, run, boot in (
                ('memory', STARTED, NO_MEMORY),
                ('disk_full', 'OSError: [Errno 28] No space left on device', ''),
                ('no_runtime', 'Build the runtime first: gow3_pc/build.sh', ''),
                ('graphics', STARTED, 'Device lost during submit'),
                ('bad_files', 'Game folder not found: D:/x', ''),
                ('bad_files', STARTED, 'HALT: Unhandled filesystem error: SCE_KERNEL_ERROR_EIO'),
                ('crash', STARTED, 'Fault: read of 0x10')):
            with self.subTest(expected):
                self.assertEqual(self.kind(run, boot), expected)

    def test_an_earlier_runs_log_is_not_this_runs_reason(self):
        self.assertEqual(self.kind('Traceback: something else', NO_MEMORY, code=1), 'crash')

    def test_missing_logs_still_give_a_message(self):
        self.assertEqual(failures.diagnose(1, self.run_log, self.boot_log)[0], 'crash')


class TextTests(unittest.TestCase):
    def test_every_language_has_every_text_and_placeholder(self):
        english = failures.TEXT['en']
        for language, texts in failures.TEXT.items():
            self.assertEqual(set(texts), set(english), language)
            for key, text in texts.items():
                with self.subTest(language=language, key=key):
                    self.assertEqual(type(text), type(english[key]))
                    self.assertEqual(re.findall(r'{}', str(text)), re.findall(r'{}', str(english[key])))

    def test_every_pattern_has_a_message(self):
        for kind, _ in failures.PATTERNS:
            self.assertEqual(len(failures.message('en', kind)), 2)


class GameStarterTests(unittest.TestCase):
    def report(self, answer, managed=''):
        launcher = types.SimpleNamespace(failures=failures, LOG='boot', MEMORY_SETTINGS='settings',
                                         read_ui_language=lambda: 'en')
        with mock.patch.object(failures, 'diagnose', return_value=('memory', '')), \
                mock.patch.object(run_game, 'has_dialogs', return_value=True), \
                mock.patch.object(run_game, 'notify', return_value=answer) as notify, \
                mock.patch.object(run_game.os, 'startfile', create=True) as opened, \
                mock.patch.dict(run_game.os.environ, {'RECOMPLAUNCHER': managed}):
            return run_game.report_game(launcher, 3, 'run'), notify, opened

    def test_the_settings_open_only_on_yes(self):
        code, notify, opened = self.report(run_game.IDYES)
        self.assertEqual(code, 0)     # told here: TLOU Game.exe adds no second message
        notify.assert_called_once()
        opened.assert_called_once_with('settings')
        self.report(7)[2].assert_not_called()

    def test_recomplauncher_gets_the_games_code(self):
        self.assertEqual(self.report(7, managed='1')[0], 3)


if __name__ == '__main__':
    unittest.main()
