"""UI contracts, theme contrast, settings persistence, and copy invariants for launcher/tlou_launcher.pyw."""
import importlib.machinery
import importlib.util
import json
import os
import re
import shutil
import sys
import tempfile
import tkinter as tk
import unittest
from pathlib import Path
from unittest import mock

from paths import ROOT

sys.path.insert(0, str(ROOT.parent / "tools"))

REPO = ROOT.parent
LAUNCHER_PATH = REPO / "launcher/tlou_launcher.pyw"


def _load_launcher():
    loader = importlib.machinery.SourceFileLoader("tlou_launcher_ui_test", str(LAUNCHER_PATH))
    spec = importlib.util.spec_from_loader("tlou_launcher_ui_test", loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


def _contrast(hex1, hex2):
    def lum(h):
        rgb = [int(h[i:i + 2], 16) / 255.0 for i in (1, 3, 5)]
        lin = [v / 12.92 if v <= 0.03928 else ((v + 0.055) / 1.055) ** 2.4 for v in rgb]
        return 0.2126 * lin[0] + 0.7152 * lin[1] + 0.0722 * lin[2]

    l1, l2 = lum(hex1), lum(hex2)
    return (max(l1, l2) + 0.05) / (min(l1, l2) + 0.05)


class LauncherUITests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.mod = _load_launcher()
        cls.windows = []   # as main() does: the threads that look for the game must not free Tk's windows

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="tlou-ui-test-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.prev_data_dir = os.environ.get("GOW3_DATA_DIR")
        os.environ["GOW3_DATA_DIR"] = str(self.tmp)
        self.addCleanup(self._restore_env)
        # Rebind module-level paths for isolated test storage
        self.mod.DATA = self.tmp
        self.mod.USER = self.tmp / "tlou-user"
        self.mod.INI = self.mod.USER / "tlou.ini"
        self.mod.SWITCHES = self.mod.USER / "launcher.json"
        self.mod.LOG = self.mod.USER.parent / "tlou" / "boot.log"
        self.mod.RUN_LOG = self.mod.USER.parent / "tlou" / "launcher-run.log"

    def _need_display(self):
        """Only this may skip a test: a TclError later on is a failure."""
        try:
            tk.Tk().destroy()
        except tk.TclError as exc:
            self.skipTest(f"Tk display unavailable: {exc}")

    def _close(self, app):
        app.update_idletasks()
        self.mod.close_window(app)

    def _restore_env(self):
        if self.prev_data_dir is None:
            os.environ.pop("GOW3_DATA_DIR", None)
        else:
            os.environ["GOW3_DATA_DIR"] = self.prev_data_dir

    def test_themes_meet_wcag_aa_contrast(self):
        """Catches low-contrast token regressions in either Light Mode or Dark Mode."""
        pairs = (
            ("text", "bg"), ("text", "surface"), ("text", "surface_alt"),
            ("muted", "bg"), ("muted", "surface"), ("muted", "surface_alt"),
            ("accent", "bg"), ("accent", "surface"),
            ("accent_fg", "accent"),
            ("danger", "bg"), ("danger", "surface"),
            ("success", "bg"), ("success", "surface"),
            ("disabled_fg", "disabled"),
            ("pad_label", "pad_body"),
        )
        for theme_name in ("dark", "light"):
            palette = self.mod.THEMES[theme_name]
            for fg, bg in pairs:
                ratio = _contrast(palette[fg], palette[bg])
                self.assertGreaterEqual(
                    ratio, 4.5, f"{theme_name}: {fg} ({palette[fg]}) on {bg} ({palette[bg]}) = {ratio:.2f} < 4.5"
                )

    def test_no_raw_hex_or_legacy_widgets_outside_themes(self):
        """Catches un-tokenized colors or reintroduction of native Tk dialogs/combos."""
        src = LAUNCHER_PATH.read_text(encoding="utf-8")
        in_themes = False
        for idx, line in enumerate(src.splitlines(), start=1):
            if line.lstrip().startswith("#"):
                continue
            if line.startswith("THEMES = {"):
                in_themes = True
            elif in_themes and line.startswith("}"):
                in_themes = False
            elif not in_themes:
                self.assertIsNone(
                    re.search(r"#[0-9a-fA-F]{3,8}\b", line) if "lerp_color" not in line and "#{" not in line else None,
                    f"Raw hex literal outside THEMES on line {idx}: {line}",
                )
            for banned in ("messagebox.", "ttk.Combobox", "tk.Scale", "tk.Checkbutton", "tk.Radiobutton", "ttk.Notebook"):
                if banned in line:
                    self.fail(f"Banned legacy widget '{banned}' on line {idx}: {line}")

    def test_theme_and_reduced_motion_persistence_keeps_switches_contract(self):
        """Catches regressions in launcher.json persistence or DEFAULT_SWITCHES compatibility."""
        self.mod.USER.mkdir(parents=True, exist_ok=True)
        self.mod.SWITCHES.write_text(json.dumps({"theme": "light", "reduced_motion": True, "job_sleep": False}),
                                     encoding="utf-8")
        self.assertEqual(self.mod.read_theme(), "light")
        self.assertTrue(self.mod.read_reduced_motion())
        switches = self.mod.read_switches()
        self.assertEqual(set(switches), set(self.mod.DEFAULT_SWITCHES))
        self.assertFalse(switches["job_sleep"])

    def test_launcher_navigation_theme_toggle_and_modals(self):
        """Exercises real Launcher instantiation, tab switching, theme toggling, and modal sheets."""
        self._need_display()
        app = self.mod.Launcher(seconds=0, theme="dark", size="1024x768")
        self.addCleanup(self._close, app)

        app.update_idletasks()
        self.assertEqual(app.theme_name, "dark")
        app.toggle_theme()
        self.assertEqual(app.theme_name, "light")
        self.assertEqual(self.mod.read_theme(), "light")

        for tab in ("game", "controls", "folders", "diagnostics", "video"):
            app.switch_tab(tab)
            app.update_idletasks()
            self.assertEqual(app.active_tab, tab)

        app.open_post_effects()
        app.update_idletasks()
        self.assertIsNotNone(app.post_window)
        self.assertEqual(set(app.post_window.switches), set(self.mod.POST_EFFECTS))
        app.post_window.close()

        app.open_light_options()
        app.update_idletasks()
        self.assertIsNotNone(app.light_window)
        self.assertEqual(set(app.light_window.switches), set(self.mod.LIGHT_OPTIONS))
        app.light_window.close()

    def test_look_changes_and_keeps_every_setting(self):
        """main() reopens in the look chosen, with the running game, and neither look's save drops what only
        the other has (the theme, a key of a later version)."""
        self._need_display()
        mod = self.mod
        mod.USER.mkdir(parents=True, exist_ok=True)
        mod.SWITCHES.write_text(json.dumps({"ui_language": "en", "theme": "light", "reduced_motion": True, "later": 7}),
                                encoding="utf-8")
        mod.INI.write_text("fps_limit=45\nlater=1\n", encoding="utf-8")
        self.assertEqual(mod.read_look(), "new")
        import classic_look
        Classic = classic_look.launcher(vars(mod))
        opened, failures = [], []

        class Game:
            def poll(self):
                return None

        game = Game()

        def drive(app):
            app.report_callback_exception = lambda *error: failures.append(error[1])
            opened.append((type(app), app.process, app.next_look))
            if len(opened) == 1:
                app.process = game
                app.update_busy = True
                app.look.set(app.t("look_classic"))
                app.change_look()   # not while an update downloads
                self.assertEqual((app.look.get(), app.next_look), (app.t("look_new"), False))
                app.update_busy = False
            if len(opened) < 3:
                app.look.set(app.t("look_classic" if type(app) is mod.Launcher else "look_new"))
                app.change_look()
                self.assertEqual(mod.read_look(), "classic" if type(app) is mod.Launcher else "new")
            else:
                app.save()
                mod.close_window(app)

        with mock.patch.object(mod, "game_running", lambda: False), \
                mock.patch.object(mod.updater, "installed_version", lambda root: None), \
                mock.patch.object(sys, "argv", ["tlou_launcher"]):
            for look in (mod.Launcher, Classic):
                begin = look.__init__

                def opening(app, *args, begin=begin, **kwargs):
                    begin(app, *args, **kwargs)
                    app.after(200, drive, app)

                patcher = mock.patch.object(look, "__init__", opening)
                patcher.start()
                self.addCleanup(patcher.stop)
            mod.main()
        self.assertEqual(opened, [(mod.Launcher, None, False), (Classic, game, False), (mod.Launcher, game, False)])
        self.assertEqual(failures, [])
        saved = json.loads(mod.SWITCHES.read_text(encoding="utf-8"))
        self.assertEqual([saved[key] for key in ("look", "theme", "reduced_motion", "later")], ["new", "light", True, 7])
        self.assertEqual([mod.read_ini()[key] for key in ("fps_limit", "later")], ["45", "1"])

    def test_opens_without_the_old_look_file(self):
        """The old look chosen, and classic_look.py gone or damaged: the new look opens and offers only itself."""
        self._need_display()
        mod = self.mod
        mod.USER.mkdir(parents=True, exist_ok=True)
        looks = []

        class Look(mod.Launcher):
            def _choice_row(self, parent, row, label, values, *args, **kwargs):
                if label == self.t("look"):
                    looks.append([type(self).__name__, len(values)])
                return super()._choice_row(parent, row, label, values, *args, **kwargs)

        damaged = self.tmp / "damaged"
        damaged.mkdir()
        (damaged / "classic_look.py").write_text("class Launcher(", encoding="utf-8")
        for modules, path in (({"classic_look": None}, sys.path), ({}, [str(damaged), *sys.path])):
            mod.SWITCHES.write_text(json.dumps({"look": "classic"}), encoding="utf-8")
            with mock.patch.dict(sys.modules, modules), mock.patch.object(sys, "path", path), \
                    mock.patch.object(mod, "Launcher", Look), mock.patch.object(mod, "game_running", lambda: False), \
                    mock.patch.object(sys, "argv", ["tlou_launcher", "--close-after", "1"]):
                if not modules:
                    sys.modules.pop("classic_look", None)
                mod.main()
            self.assertEqual(looks.pop(), ["Look", 1])
            self.assertEqual(mod.read_look(), "classic")   # back to it once the file is
        self.assertIsNotNone(mod.classic_launcher())

    def test_look_texts_in_every_language(self):
        for language in self.mod.UI_LANGUAGES:
            texts = self.mod.TEXTS[language]
            self.assertNotEqual(texts["look_new"], texts["look_classic"], language)
            self.assertTrue(texts["look"] and self.mod.INFO_TEXT[language]["look"], language)

    def test_leaving_the_controls_tab_ends_its_reader_and_bindings(self):
        self._need_display()
        app = self.mod.Launcher(seconds=0, size="1024x768")
        self.addCleanup(self._close, app)
        app.switch_tab("game")
        game = app.views["game"]
        app.switch_tab("controls")
        self.assertIsNotNone(app._pad_stop_cb)
        app._switch_controls_subtab("keys")
        self.assertIsNone(app._pad_stop_cb)
        self.assertTrue(app.bind("<ButtonPress>"))
        app.switch_tab("game")
        self.assertEqual([app.bind(event) for event in ("<KeyPress>", "<ButtonPress>", "<MouseWheel>")], [""] * 3)
        self.assertNotIn("controls", app.views)
        self.assertIs(app.views["game"], game)   # kept, not built again

    def _looks(self):
        """Each look's window, without a game running."""
        import classic_look
        mod = self.mod
        for look in (mod.Launcher, classic_look.launcher(vars(mod))):
            with self.subTest(look=look.__module__), mock.patch.object(mod, "game_running", lambda: False):
                app = look(0)
                self.windows.append(app)
                errors = []
                app.report_callback_exception = lambda *error: errors.append(error)
                try:
                    yield app
                    self.assertEqual(errors, [])
                finally:
                    self._close(app)

    def test_a_game_that_failed_is_explained_and_a_normal_end_is_not(self):
        self._need_display()
        mod = self.mod
        for app in self._looks():
            mod.RUN_LOG.parent.mkdir(parents=True, exist_ok=True)
            mod.RUN_LOG.write_text('{"exit_code": 3}', encoding="utf-8")
            mod.LOG.write_text("cannot commit 2588 MiB", encoding="utf-8")
            with mock.patch.object(mod, "show_custom_dialog") as dialog:
                app.process = mock.Mock(**{"poll.return_value": 3})
                app.withdraw()        # closed while the game ran: it comes back to say so
                app.closing = True
                app.state_checked(False)
                app.state_checked(False)
                dialog.assert_called_once()
                self.assertEqual(dialog.call_args.args[1], mod.failures.TEXT[app.language]["memory"][0])
                self.assertEqual(app.state(), "normal")
                app.process = mock.Mock(**{"poll.return_value": 0})
                app.state_checked(False)
                dialog.assert_called_once()
                mod.LOG.write_text("Fault: read of 0x10", encoding="utf-8")
                app.process = mock.Mock(**{"poll.return_value": 3})
                app.state_checked(False)     # no game folder to judge: not blamed on the update
                self.assertEqual(dialog.call_args.args[1], mod.failures.TEXT[app.language]["crash"][0])

    def test_unpacking_reports_its_end_and_its_failure(self):
        self._need_display()
        import install_update
        mod = self.mod
        found = {"gd": [mock.Mock(title_id="CUSA00557", path=LAUNCHER_PATH)], "gp": [], "ac": []}
        for app in self._looks():
            for outcome in ([self.tmp / "CUSA00557/uroot"], install_update.UpdateError("disk is full")):
                extract = mock.Mock(**{"inspect_folder.return_value": found, "unpack.side_effect": [outcome]})
                chosen = []
                with mock.patch.object(mod, "tool", {"extract_tlou_pkgs": extract,
                                                     "install_update": install_update}.get):
                    app.unpack_pkgs(chosen.append)
                sheet = app.unpack_window
                for step in (lambda: sheet.look(self.tmp), sheet.start):
                    step()
                    while sheet.worker:
                        app.update()
                if isinstance(outcome, list):
                    self.assertEqual(chosen, [str(outcome[0])])
                    self.assertEqual(sheet.status.cget("text"), app.t("unpack_done"))
                else:
                    self.assertEqual(chosen, [])
                    self.assertIn("disk is full", sheet.status.cget("text"))
                sheet.close()
                self.assertFalse(sheet.winfo_exists())


if __name__ == "__main__":
    unittest.main()
