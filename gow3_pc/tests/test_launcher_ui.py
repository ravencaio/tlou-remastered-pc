"""UI contracts, theme contrast, settings persistence, and copy invariants for launcher/tlou_launcher.pyw."""
import importlib.machinery
import importlib.util
import json
import os
import re
import shutil
import tempfile
import tkinter as tk
import unittest
from pathlib import Path

from paths import ROOT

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
        try:
            app = self.mod.Launcher(seconds=0, theme="dark", size="1024x768")
        except tk.TclError as exc:
            self.skipTest(f"Tk display unavailable: {exc}")
        self.addCleanup(lambda: app.destroy() if app.winfo_exists() else None)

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


if __name__ == "__main__":
    unittest.main()
