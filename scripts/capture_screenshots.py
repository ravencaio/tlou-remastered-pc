"""Capture multi-viewport, light/dark screenshots and run deterministic UI checks on the launcher.

Purpose: Capture viewport-only PNG screenshots of launcher/tlou_launcher.pyw across widths and
         themes, verify contrast, focusability, clipping, and optionally generate blur/grayscale
         review artifacts.
Inputs:  --entry <path>, --widths <csv>, --themes <csv>, --screens <csv>, --out <dir>,
         --review-dir <dir>, --scale <int>.
Outputs: <out>/<screen>-<width>px-<theme>.png and optional review PNGs + audit JSON.
Run:     .venv/Scripts/python.exe scripts/capture_screenshots.py --out docs/screenshots --review-dir .agent-local/output/review-round-1
"""
import argparse
import ctypes
from ctypes import wintypes
import importlib.machinery
import importlib.util
import json
import os
from pathlib import Path
import sys
import tempfile
import tkinter as tk
from PIL import Image, ImageFilter

REPO = Path(__file__).resolve().parents[1]

VIEWPORTS = {
    375: (375, 812),
    768: (768, 1024),
    1440: (1440, 900),
}

SCREEN_TABS = {
    "launcher": "video",
    "game": "game",
    "controls": "controls",
    "folders": "folders",
    "diagnostics": "diagnostics",
}


def set_dpi_aware():
    """Enable per-monitor DPI awareness on Windows so captures are 1:1 pixels."""
    if sys.platform == "win32":
        try:
            ctypes.windll.shcore.SetProcessDpiAwareness(2)
        except Exception:
            try:
                ctypes.windll.user32.SetProcessDPIAware()
            except Exception:
                pass


def parse_hex(color):
    if not isinstance(color, str) or not color.startswith("#") or len(color) != 7:
        return None
    return tuple(int(color[i:i + 2], 16) for i in (1, 3, 5))


def contrast_ratio(c1, c2):
    rgb1, rgb2 = parse_hex(c1), parse_hex(c2)
    if not rgb1 or not rgb2:
        return None

    def lum(rgb):
        def ch(v):
            s = v / 255.0
            return s / 12.92 if s <= 0.03928 else ((s + 0.055) / 1.055) ** 2.4
        return 0.2126 * ch(rgb[0]) + 0.7152 * ch(rgb[1]) + 0.0722 * ch(rgb[2])

    l1, l2 = lum(rgb1), lum(rgb2)
    return round((max(l1, l2) + 0.05) / (min(l1, l2) + 0.05), 2)


def capture_window(win, out_path, target_w, target_h, scale=1):
    """Capture the exact client viewport of a Tkinter window."""
    win.update_idletasks()
    win.update()
    hwnd = win.winfo_id()
    if sys.platform == "win32":
        root_hwnd = ctypes.windll.user32.GetAncestor(hwnd, 2) or hwnd
        rect = wintypes.RECT()
        ctypes.windll.user32.GetClientRect(root_hwnd, ctypes.byref(rect))
        w, h = rect.right - rect.left, rect.bottom - rect.top
        if w <= 0 or h <= 0:
            raise RuntimeError("Window has zero size during capture.")
        user32 = ctypes.windll.user32
        gdi32 = ctypes.windll.gdi32
        hdc_win = user32.GetDC(root_hwnd)
        hdc_mem = gdi32.CreateCompatibleDC(hdc_win)
        hbmp = gdi32.CreateCompatibleBitmap(hdc_win, w, h)
        old = gdi32.SelectObject(hdc_mem, hbmp)
        ok = user32.PrintWindow(root_hwnd, hdc_mem, 0x3)
        if not ok:
            user32.PrintWindow(root_hwnd, hdc_mem, 0x1)

        class BITMAPINFOHEADER(ctypes.Structure):
            _fields_ = [
                ("biSize", wintypes.DWORD), ("biWidth", wintypes.LONG), ("biHeight", wintypes.LONG),
                ("biPlanes", wintypes.WORD), ("biBitCount", wintypes.WORD), ("biCompression", wintypes.DWORD),
                ("biSizeImage", wintypes.DWORD), ("biXPelsPerMeter", wintypes.LONG),
                ("biYPelsPerMeter", wintypes.LONG), ("biClrUsed", wintypes.DWORD), ("biClrImportant", wintypes.DWORD),
            ]

        bmi = BITMAPINFOHEADER()
        bmi.biSize = ctypes.sizeof(BITMAPINFOHEADER)
        bmi.biWidth = w
        bmi.biHeight = -h
        bmi.biPlanes = 1
        bmi.biBitCount = 32
        bmi.biCompression = 0
        buf = ctypes.create_string_buffer(w * h * 4)
        gdi32.GetDIBits(hdc_mem, hbmp, 0, h, buf, ctypes.byref(bmi), 0)
        gdi32.SelectObject(hdc_mem, old)
        gdi32.DeleteObject(hbmp)
        gdi32.DeleteDC(hdc_mem)
        user32.ReleaseDC(root_hwnd, hdc_win)
        img = Image.frombuffer("RGBA", (w, h), buf, "raw", "BGRA", 0, 1).convert("RGB")
    else:
        from PIL import ImageGrab
        x0, y0 = win.winfo_rootx(), win.winfo_rooty()
        img = ImageGrab.grab(bbox=(x0, y0, x0 + win.winfo_width(), y0 + win.winfo_height())).convert("RGB")

    if img.size != (target_w, target_h):
        img = img.crop((0, 0, min(img.width, target_w), min(img.height, target_h)))
    if scale > 1:
        img = img.resize((img.width * scale, img.height * scale), Image.NEAREST)
    img.save(out_path)
    return img


def audit_widgets(win, target_w, segmented_cls):
    """Inspect widget tree for horizontal overflow and focusability."""
    overflows = []
    buttons_zero_focus = []
    win_left = win.winfo_rootx()

    def walk(w):
        cls = w.winfo_class()
        if w is not win and w.winfo_ismapped():
            rx = w.winfo_rootx() - win_left
            rw = w.winfo_width()
            if rx + rw > target_w + 2:
                txt = ""
                try:
                    txt = str(w.cget("text"))
                except tk.TclError:
                    pass
                overflows.append({"class": cls, "text": txt, "x": rx, "w": rw, "right": rx + rw, "limit": target_w})
        if cls == "Button" and not isinstance(w.master, segmented_cls) and not isinstance(getattr(w.master, "master", None), segmented_cls):
            try:
                if str(w.cget("takefocus")) == "0" and str(w.cget("state")) != "disabled":
                    buttons_zero_focus.append(str(w.cget("text")))
            except tk.TclError:
                pass
        for c in w.winfo_children():
            walk(c)

    walk(win)
    return {"overflows": overflows, "buttons_zero_focus": buttons_zero_focus}


def audit_themes(themes):
    """Verify WCAG contrast ratios across all semantic theme color pairs."""
    pairs = [
        ("text", "bg", 4.5), ("text", "surface", 4.5), ("text", "surface_alt", 4.5),
        ("muted", "bg", 4.5), ("muted", "surface", 4.5), ("muted", "surface_alt", 4.5),
        ("accent", "bg", 4.5), ("accent", "surface", 4.5),
        ("accent_fg", "accent", 4.5),
        ("danger", "bg", 4.5), ("danger", "surface", 4.5),
        ("success", "bg", 4.5), ("success", "surface", 4.5),
        ("disabled_fg", "disabled", 4.5),
        ("pad_label", "pad_body", 4.5),
    ]
    report = {}
    failures = []
    for name, palette in themes.items():
        report[name] = {}
        for fg, bg, minimum in pairs:
            ratio = contrast_ratio(palette[fg], palette[bg])
            report[name][f"{fg}_on_{bg}"] = ratio
            if ratio is not None and ratio < minimum:
                failures.append(f"{name}: {fg}_on_{bg}={ratio} < {minimum}")
    return report, failures


def main():
    parser = argparse.ArgumentParser(description="Capture launcher screenshots and run UI audit.")
    parser.add_argument("--entry", default="launcher/tlou_launcher.pyw", help="Launcher entry file path.")
    parser.add_argument("--widths", default="375,768,1440", help="Comma-separated viewport widths.")
    parser.add_argument("--themes", default="light,dark", help="Comma-separated theme names.")
    parser.add_argument("--screens", default="launcher,controls,folders,diagnostics", help="Comma-separated screens.")
    parser.add_argument("--out", default="docs/screenshots", help="Output directory for final screenshots.")
    parser.add_argument("--review-dir", default="", help="Optional directory for blur/grayscale review artifacts.")
    parser.add_argument("--scale", type=int, default=1, help="Pixel scale factor.")
    args = parser.parse_args()

    set_dpi_aware()
    entry_path = (REPO / args.entry).resolve()
    widths = [int(w.strip()) for w in args.widths.split(",") if w.strip()]
    themes = [t.strip() for t in args.themes.split(",") if t.strip()]
    screens = [s.strip() for s in args.screens.split(",") if s.strip()]
    out_dir = (REPO / args.out).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    review_dir = (REPO / args.review_dir).resolve() if args.review_dir else None
    if review_dir:
        review_dir.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="tlou-shots-") as tmpdir:
        os.environ["GOW3_DATA_DIR"] = tmpdir
        user_dir = Path(tmpdir) / "tlou-user"
        user_dir.mkdir(parents=True, exist_ok=True)
        settings = {
            "ui_language": "en",
            "folders": {
                "game": "Example/CUSA00552",
                "saves": "Example/Saves",
                "cache": "Example/Shader Cache",
            },
        }
        (user_dir / "launcher.json").write_text(json.dumps(settings), encoding="utf-8")

        loader = importlib.machinery.SourceFileLoader("tlou_launcher_shots", str(entry_path))
        spec = importlib.util.spec_from_loader("tlou_launcher_shots", loader)
        mod = importlib.util.module_from_spec(spec)
        loader.exec_module(mod)

        contrast_report, contrast_failures = audit_themes(mod.THEMES)
        results = []

        app = mod.Launcher(seconds=0, theme=themes[0], size="1440x900", initial_tab="video")
        # Borderless during automated capture ensures Windows does not clamp 768x1024 client height.
        app.overrideredirect(True)
        app.reduced_motion = True
        app.reduced_motion_var.set(True)

        for theme in themes:
            if app.theme_name != theme:
                app.theme_name = theme
                app.build()
            for width in widths:
                vw, vh = VIEWPORTS.get(width, (width, 900))
                app.geometry(f"{vw}x{vh}+0+0")
                app.update_idletasks()
                app.update()
                for screen in screens:
                    tab_key = SCREEN_TABS.get(screen, screen)
                    if app.active_tab != tab_key:
                        app.active_tab = tab_key
                    app.build()
                    app.update_idletasks()
                    app.update()
                    app.after(90)
                    app.update()

                    shot_path = out_dir / f"{screen}-{width}px-{theme}.png"
                    img = capture_window(app, shot_path, vw, vh, scale=args.scale)
                    audit = audit_widgets(app, vw, mod.SegmentedControl)
                    results.append({
                        "screen": screen, "width": width, "theme": theme,
                        "size": list(img.size), "expected_height": vh * args.scale,
                        **audit,
                    })
                    if review_dir:
                        img.filter(ImageFilter.GaussianBlur(radius=6)).save(
                            review_dir / f"{screen}-{width}px-{theme}-blur.png")
                        img.convert("L").save(
                            review_dir / f"{screen}-{width}px-{theme}-gray.png")

        app.destroy()

    summary = {
        "contrast_report": contrast_report,
        "contrast_failures": contrast_failures,
        "captures": results,
    }
    if review_dir:
        (review_dir / "review_audit.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(json.dumps({"contrast_failures": contrast_failures, "captures_count": len(results),
                      "overflows": sum(len(r["overflows"]) for r in results)}, indent=2))
    if contrast_failures or any(r["overflows"] or r["buttons_zero_focus"] for r in results):
        sys.exit(1)


if __name__ == "__main__":
    main()
