"""The launcher's old look: every option in one column beside the game's art, and a window of its own
for the controls, the folders, the effects and the debug options.

The new look (tabs) is tlou_launcher.pyw's; a list in each changes to the other ("look" in
launcher.json). This file holds only the windows: the texts, the settings and what starts the game are
tlou_launcher.pyw's, which gives them to launcher(). A new option goes in both looks.
"""
import ctypes
import subprocess
import sys
import threading
import time
import tkinter as tk
from pathlib import Path
from tkinter import filedialog, messagebox, ttk

BG, PANEL, TEXT, MUTED, ACCENT, ACCENT_HOT = "#090909", "#141414", "#ece9e2", "#8f8f88", "#c8862a", "#e4a23f"
DISABLED, ERROR, OK = "#2b2b2b", "#e06c5a", "#6cc070"


class PadView:
    """The Controller tab's drawing: a controller whose buttons light up, sticks move and triggers
    fill. show() takes the combined state of the controller and the bound keys."""
    W, H = 720, 360
    FACE = {"triangle": "#4fd1a5", "circle": "#ff6b6b", "cross": "#7fa8ff", "square": "#e88bd7"}
    LIT_DIM = "#4a3517"   # the accent, dimmed: lit areas that carry text or other marks
    STICK_TRAVEL = 16

    def __init__(self, parent):
        c = self.canvas = tk.Canvas(parent, width=self.W, height=self.H, bg=PANEL, highlightthickness=0,
                                    takefocus=1)
        self.lights = {}    # name: [(item, idle options, lit options)]
        self.lit = {}
        self.offset = [0, 0]
        self.shake_until = 0.0
        self.sticks, self.triggers = {}, {}
        self.build()

    def light(self, name, item, idle, lit):
        self.canvas.itemconfigure(item, **idle)
        self.lights.setdefault(name, []).append((item, idle, lit))

    def build(self):
        c, W = self.canvas, self.W
        left = [(360, 92), (250, 88), (178, 82), (140, 98), (116, 150), (100, 240), (98, 300), (116, 340),
                (156, 346), (186, 326), (222, 282), (268, 266), (360, 264)]
        outline = left + [(W - x, y) for x, y in reversed(left[1:-1])]
        flat = [v for point in outline for v in point]
        c.create_polygon([v + (6 if i % 2 == 0 else 8) for i, v in enumerate(flat)], smooth=True, splinesteps=24,
                         fill="#050505")
        c.create_polygon(flat, smooth=True, splinesteps=24, fill="#1c1c1c", outline="#303030", width=2)
        small = ("Segoe UI Semibold", 8)
        tiny = ("Segoe UI", 7)

        # Triggers (a gauge that fills) and shoulder buttons.
        for side, x0 in (("l", 150), ("r", W - 250)):
            rounded(c, x0, 18, x0 + 100, 46, 10, fill="#121212", outline="#303030", width=2)
            bar = c.create_rectangle(x0 + 4, 22, x0 + 4, 42, fill=ACCENT, width=0)
            self.triggers[side + "2"] = (bar, x0 + 4, x0 + 96)
            label = c.create_text(x0 + 50, 32, text=side.upper() + "2", font=small)
            self.light(side + "2", label, {"fill": MUTED}, {"fill": BG})
            bumper = rounded(c, x0, 56, x0 + 100, 78, 10, width=2)
            self.light(side + "1", bumper, {"fill": "#252525", "outline": "#333333"}, {"fill": ACCENT, "outline": ACCENT_HOT})
            label = c.create_text(x0 + 50, 67, text=side.upper() + "1", font=small)
            self.light(side + "1", label, {"fill": MUTED}, {"fill": BG})

        # D-pad: four arms pointing at its centre.
        cx, cy = 196, 160
        arms = {"up": [(-12, -36), (12, -36), (12, -14), (0, -4), (-12, -14)],
                "down": [(-12, 36), (12, 36), (12, 14), (0, 4), (-12, 14)],
                "left": [(-36, -12), (-36, 12), (-14, 12), (-4, 0), (-14, -12)],
                "right": [(36, -12), (36, 12), (14, 12), (4, 0), (14, -12)]}
        c.create_oval(cx - 46, cy - 46, cx + 46, cy + 46, fill="#181818", outline="")
        for name, points in arms.items():
            arm = c.create_polygon([v for x, y in points for v in (cx + x, cy + y)], width=2)
            self.light(name, arm, {"fill": "#2a2a2a", "outline": "#363636"}, {"fill": ACCENT, "outline": ACCENT_HOT})

        # Face buttons with their symbols.
        cx, cy, d, r = W - 196, 160, 34, 16
        c.create_oval(cx - 56, cy - 56, cx + 56, cy + 56, fill="#181818", outline="")
        for name, (dx, dy) in (("triangle", (0, -d)), ("circle", (d, 0)), ("cross", (0, d)), ("square", (-d, 0))):
            x, y, color = cx + dx, cy + dy, self.FACE[name]
            base = c.create_oval(x - r, y - r, x + r, y + r, width=2)
            self.light(name, base, {"fill": "#252525", "outline": "#363636"}, {"fill": color, "outline": color})
            if name == "triangle":
                marks = [c.create_polygon(x, y - 8, x + 8, y + 6, x - 8, y + 6, fill="", width=2)]
                key = "outline"
            elif name == "circle":
                marks = [c.create_oval(x - 7, y - 7, x + 7, y + 7, width=2)]
                key = "outline"
            elif name == "square":
                marks = [c.create_rectangle(x - 7, y - 7, x + 7, y + 7, width=2)]
                key = "outline"
            else:
                marks = [c.create_line(x - 7, y - 7, x + 7, y + 7, width=2, capstyle="round"),
                         c.create_line(x + 7, y - 7, x - 7, y + 7, width=2, capstyle="round")]
                key = "fill"
            for mark in marks:
                self.light(name, mark, {key: color}, {key: BG})

        # Touchpad (two halves, as the game sees its clicks), light bar, Share, Options, PS.
        rounded(c, 290, 96, 430, 176, 14, fill="#202020", outline="#333333", width=2)
        self.light_bar = rounded(c, 314, 89, 406, 93, 2, fill="#2a2a2a", outline="")
        for name, x0, x1 in (("touchpad_left", 296, 359), ("touchpad_right", 361, 424)):
            half = c.create_rectangle(x0, 102, x1, 170, width=0)
            self.light(name, half, {"fill": ""}, {"fill": self.LIT_DIM})
        c.create_line(360, 104, 360, 168, fill="#2c2c2c", dash=(2, 3))
        c.create_text(360, 136, text="TOUCHPAD", font=tiny, fill="#4a4a4a")
        for name, x, text in (("share", 266, "SHARE"), ("options", W - 266, "OPTIONS")):
            pill = rounded(c, x - 5, 98, x + 5, 120, 5, width=1)
            self.light(name, pill, {"fill": "#2a2a2a", "outline": "#3a3a3a"}, {"fill": ACCENT, "outline": ACCENT_HOT})
            c.create_text(x, 130, text=text, font=tiny, fill="#5a5a5a")
        ps = c.create_oval(349, 225, 371, 247, width=2)
        self.light("ps", ps, {"fill": "#222222", "outline": "#363636"}, {"fill": ACCENT, "outline": ACCENT_HOT})
        label = c.create_text(360, 236, text="PS", font=tiny)
        self.light("ps", label, {"fill": "#6a6a6a"}, {"fill": BG})

        # Sticks: a well, a ring for the walk key's reach, the cap and its dot.
        for side, x in (("l", 282), ("r", W - 282)):
            y = 228
            c.create_oval(x - 32, y - 32, x + 32, y + 32, fill="#111111", outline="#2e2e2e", width=2)
            ring = c.create_oval(x, y, x, y, outline=ACCENT, dash=(3, 3), state="hidden")
            cap = c.create_oval(x - 20, y - 20, x + 20, y + 20, width=2)
            self.light(side + "3", cap, {"fill": "#2b2b2b", "outline": "#3c3c3c"},
                       {"fill": self.LIT_DIM, "outline": ACCENT_HOT})
            dot = c.create_oval(x - 3, y - 3, x + 3, y + 3, fill=MUTED, outline="")
            self.sticks[side] = (x, y, ring, cap, dot)

    def set_lit(self, name, on):
        if self.lit.get(name) == on:
            return
        self.lit[name] = on
        for item, idle, lit in self.lights.get(name, ()):
            self.canvas.itemconfigure(item, **(lit if on else idle))

    def shake(self, seconds):
        self.shake_until = max(self.shake_until, time.monotonic() + seconds)

    def show(self, pressed, sticks, triggers, walk=None, connected=False):
        """pressed: lit names; sticks: {"l"/"r": (x, y)} in -1..1; triggers: {"l2"/"r2": 0..1};
        walk: the left stick's reach while the walk key holds it back (0..1), or None."""
        c = self.canvas
        shaking = time.monotonic() < self.shake_until
        offset = [random.randint(-3, 3), random.randint(-2, 2)] if shaking else [0, 0]
        if offset != self.offset:
            c.move("all", offset[0] - self.offset[0], offset[1] - self.offset[1])
            self.offset = offset
        ox, oy = offset
        for name in self.lights:
            if name not in self.triggers:
                self.set_lit(name, name in pressed)
        for name, (bar, x0, x1) in self.triggers.items():
            value = triggers.get(name, 0.0)
            c.coords(bar, x0 + ox, 22 + oy, x0 + ox + (x1 - x0) * value, 42 + oy)
            c.itemconfigure(bar, state="normal" if value > 0.01 else "hidden")
            self.set_lit(name, value > 0.5)
        for side, (x, y, ring, cap, dot) in self.sticks.items():
            sx, sy = sticks.get(side, (0.0, 0.0))
            px, py = x + ox + sx * self.STICK_TRAVEL, y + oy + sy * self.STICK_TRAVEL
            c.coords(cap, px - 20, py - 20, px + 20, py + 20)
            c.coords(dot, px - 3, py - 3, px + 3, py + 3)
            c.itemconfigure(dot, fill=ACCENT if sx * sx + sy * sy > 0.04 else MUTED)
            if side == "l" and walk is not None:
                reach = self.STICK_TRAVEL * walk + 20
                c.coords(ring, x + ox - reach, y + oy - reach, x + ox + reach, y + oy + reach)
                c.itemconfigure(ring, state="normal")
            else:
                c.itemconfigure(ring, state="hidden")
        c.itemconfigure(self.light_bar, fill="#4b7bec" if connected else "#2a2a2a")


class ScrollView(tk.Frame):
    """A column that scrolls when its window is too short for it: a small screen or a high scale.
    The scroll bar shows only then. Its widgets go in `body`; then ready()."""
    BAR = 16

    def __init__(self, parent, bg):
        super().__init__(parent, bg=bg)
        self.canvas = tk.Canvas(self, bg=bg, highlightthickness=0)
        self.bar = ttk.Scrollbar(self, orient="vertical", command=self.canvas.yview)
        self.body = tk.Frame(self.canvas, bg=bg)
        self.item = self.canvas.create_window(0, 0, window=self.body, anchor="nw")
        self.canvas.configure(yscrollcommand=self.bar.set)
        self.bind("<Configure>", self.resized)
        self.body.bind("<Configure>", self.resized)

    def scrolls(self):
        return self.body.winfo_reqheight() > self.winfo_height()

    def resized(self, _=None):
        bar = self.BAR if self.scrolls() else 0
        width, height = self.winfo_width() - bar, self.winfo_height()
        self.canvas.place(x=0, y=0, width=width, height=height)
        self.canvas.itemconfigure(self.item, width=width)
        self.canvas.configure(scrollregion=(0, 0, width, max(height, self.body.winfo_reqheight())))
        if bar:
            self.bar.place(x=width, y=0, width=bar, height=height)
        else:
            self.bar.place_forget()

    def ready(self):
        """The wheel over any widget of the column scrolls it, and Tab brings a hidden widget into view."""
        widgets = [self.canvas, self.body]
        while widgets:
            widget = widgets.pop()
            widget.bind("<MouseWheel>", lambda e: self.wheel(-e.delta / 120), add="+")
            if sys.platform != "win32":   # Tk 8.6 on X11: the wheel is two mouse buttons
                widget.bind("<Button-4>", lambda _: self.wheel(-1), add="+")
                widget.bind("<Button-5>", lambda _: self.wheel(1), add="+")
            widget.bind("<<TraverseIn>>", lambda e: self.see(e.widget), add="+")
            widgets += widget.winfo_children() if widget is not self.canvas else []

    def wheel(self, steps):
        if not self.scrolls():
            return None
        self.move(self.canvas.canvasy(0) + 60 * steps)
        return "break"   # a list under the pointer must not change its choice

    def move(self, top):
        self.canvas.yview_moveto(max(0, top) / max(1, self.body.winfo_reqheight()))

    def see(self, widget):
        top, height = self.canvas.canvasy(0), self.winfo_height()
        y = widget.winfo_rooty() - self.body.winfo_rooty()
        if y < top:
            self.move(y - 8)
        elif y + widget.winfo_height() > top + height:
            self.move(y + widget.winfo_height() + 8 - height)


class Launcher(tk.Tk):
    PANEL_X, PANEL_Y, PANEL_WIDTH = 44, 124, 460   # the options' column
    NARROW = 830     # below it the options end above PLAY instead of beside it
    WIDTH, HEIGHT = 1180, 848   # room for Video memory (14 Nov), the light beams (24 Nov), anisotropic filtering (25 Nov), the extra shadows and the texture quality and detail distance (29 Nov) and the look (25 Dec 2026)

    def __init__(self, seconds=0):
        # Its own taskbar entry and icon, not those of pythonw.exe (a Windows thing: on Linux the
        # window has no taskbar group of its own).
        if sys.platform == "win32":
            ctypes.windll.shell32.SetCurrentProcessExplicitAppUserModelID("TLOU.Remastered.Launcher")
        super().__init__()
        self.seconds = seconds
        self.process = None
        self.overrides = read_overrides()
        self.disabled = set()   # live toggles switched off in the debug menu
        self.was_running = False
        self.debug_window = None
        self.folders_window = None
        self.post_window = None
        self.light_window = None
        self.controls_window = None
        self.next_look = False   # closed to open again in the new look (tlou_launcher.main)
        self.language = read_ui_language()
        self.folders = read_folders()
        self.title("The Last of Us Remastered")
        self.protocol("WM_DELETE_WINDOW", self.close_launcher)
        self.configure(bg=BG)
        # On a screen the window does not fit in, it opens as large as fits and the options scroll.
        x, y, width, height = work_area(self)
        frame = window_frame()
        self.view = min(self.WIDTH, width - frame[0]), min(self.HEIGHT, height - frame[1])
        self.minsize(min(560, self.view[0]), min(420, self.view[1]))
        self.maxsize(self.WIDTH, self.HEIGHT)
        self.geometry(f"{self.view[0]}x{self.view[1]}")
        if sys.platform == "win32":   # elsewhere the desktop places it
            self.geometry(f"+{x + (width - self.view[0] - frame[0]) // 2}+{y + (height - self.view[1] - frame[1]) // 2}")
        self.art_job = None
        self.bind("<Configure>", self.window_resized)
        self.art = load_art(*self.view, game_folder(self.folders))
        self.game_icon = None
        self.set_icon()
        self.style()
        self.ready_message = None
        # Updates: a newer release (looked for at every start) shows the update button beside PLAY.
        self.update_release = None
        self.update_busy = False
        self.update_note = None   # (text key, values) of the status line: an update found or on its way
        self.build()
        self.refresh()
        self.after(3000, lambda: threading.Thread(target=updater.cleanup, args=(ROOT,), daemon=True).start())
        self.after(1000, self.check_updates)

    def set_icon(self):
        """The window's icon, also for the windows opened from this one."""
        if ICON.is_file():
            if sys.platform == "win32":
                self.iconbitmap(default=str(ICON))
                return
            # Tk on X11/Wayland has no iconbitmap (a Windows-only option): Pillow reads the
            # .ico and Tk takes a PNG from memory.
            try:
                import io
                from PIL import Image
                buffer = io.BytesIO()
                Image.open(ICON).convert("RGBA").save(buffer, format="PNG")
                self.game_icon = tk.PhotoImage(data=buffer.getvalue())
                self.iconphoto(True, self.game_icon)
                return
            except (ImportError, OSError, ValueError, tk.TclError):
                pass
        game = game_folder(self.folders)
        picture = game / GAME_ICON
        if picture.is_file():
            try:
                self.game_icon = tk.PhotoImage(file=str(picture))
                self.iconphoto(True, self.game_icon)
            except tk.TclError:
                pass
            threading.Thread(target=game_shortcut, args=(game,), daemon=True).start()

    def t(self, key):
        return TEXTS[self.language][key]

    def labels(self, options):
        """{text on screen: value} of a table keyed by text keys (other keys are shown as they are)."""
        return {self.t(k) if k in KEYS else k: v for k, v in options.items()}

    def build(self):
        """The whole window: called again when the launcher's language changes."""
        for child in self.winfo_children():
            if child not in (self.debug_window, self.folders_window, self.controls_window, self.post_window,
                             self.light_window):
                child.destroy()
        ini, switches = read_ini(), read_switches()
        canvas = self.canvas = tk.Canvas(self, bg=BG, highlightthickness=0)
        canvas.place(x=0, y=0, relwidth=1, relheight=1)
        self.art_item = canvas.create_image(self.view[0], 0, image=self.art, anchor="ne") if self.art else None
        x = self.PANEL_X
        canvas.create_text(x, 30, text="THE LAST OF US", anchor="nw", fill=TEXT, font=("Segoe UI Light", 32))
        subtitle = canvas.create_text(x + 2, 84, text=f"REMASTERED   ·   {self.t('subtitle')}", anchor="nw",
                                      fill=ACCENT, font=("Segoe UI Semibold", 10))
        release = gow3_data.release_text(ROOT)
        if release:   # the port release in use, beside the subtitle
            canvas.create_text(canvas.bbox(subtitle)[2] + 14, 85, text=f"v{release}", anchor="nw", fill=MUTED,
                               font=("Segoe UI", 9))

        self.options = ScrollView(self, BG)   # placed by layout()
        panel = self.options.body
        panel.columnconfigure(1, weight=1)
        row = self.section(panel, 0, self.t("language"))
        self.ui_labels = {name: code for code, name in UI_LANGUAGES.items()}
        self.ui_language = self.choice(panel, row, self.t("ui_language"), list(self.ui_labels),
                                       UI_LANGUAGES[self.language], self.change_language)
        self.system_labels = {name: code for code, name in SYSTEM_LANGUAGES.items()}
        system = ini.get("system_language", "1")
        self.system_language = self.choice(panel, row + 1, self.t("system_language"), list(self.system_labels),
                                           SYSTEM_LANGUAGES.get(system, SYSTEM_LANGUAGES["1"]))
        self.info(panel, row + 1, "system_language")
        self.look = self.choice(panel, row + 2, self.t("look"), [self.t("look_new"), self.t("look_classic")],
                                self.t("look_classic"), self.change_look)
        self.info(panel, row + 2, "look")
        row = self.section(panel, row + 3, self.t("video"))
        self.display_labels = self.labels(DISPLAY)
        self.display = self.choice(panel, row, self.t("display"), list(self.display_labels),
                                   key_for(self.display_labels, ini.get("display_mode"), self.t("borderless")))
        res = ini.get("output_res", "1920x1080")
        self.resolution_labels = {resolution_label(size): size
                                  for size in RESOLUTIONS + ([res] if res not in RESOLUTIONS else [])}
        self.resolution = self.choice(panel, row + 1, self.t("resolution"), list(self.resolution_labels),
                                      resolution_label(res))
        fps = ini.get("fps_limit", "60")
        self.fps = self.choice(panel, row + 2, self.t("fps"), FPS if fps in FPS else FPS + [fps], fps)
        # XeSS only with Intel's libxess.dll beside the runtime (in the release package; in a
        # build from source: tools/fetch_aa_files.sh xess), or when it is already the saved choice.
        upscalers = dict(UPSCALERS)
        if not (ROOT / "gow3_pc/out/libxess.dll").is_file() and ini.get("upscaler") != "xess":
            upscalers.pop("XeSS")
        self.upscaler_labels = self.labels(upscalers)
        self.upscaler = self.choice(panel, row + 3, self.t("upscaler"), list(self.upscaler_labels),
                                    key_for(self.upscaler_labels, ini.get("upscaler"), self.t("off")))
        self.preset_labels = self.labels(PRESETS)
        self.preset = self.choice(panel, row + 4, self.t("quality"), list(self.preset_labels),
                                  key_for(self.preset_labels, ini.get("preset"), self.t("q_native")))
        self.vsync_labels = {self.t(key): key for key in VSYNC_MODES}
        on = ini.get("vsync", "0") == "1"
        mode = ini.get("vsync_on_mode", "fifo") if on else ini.get("vsync_off_mode", "mailbox")
        current = next((key for key, (state, _, value) in VSYNC_MODES.items() if state == on and value == mode),
                       "vs_fifo" if on else "vs_mailbox")
        self.vsync = self.choice(panel, row + 5, self.t("vsync"), list(self.vsync_labels), self.t(current))
        self.show_fps = self.check(panel, row + 6, self.t("show_fps"), ini.get("show_fps", "1") == "1")
        self.ambient_half = self.check(panel, row + 7, self.t("ambient_half"), switches["ambient_half"])
        self.quarter_depth = self.check(panel, row + 8, self.t("quarter_depth"), switches["quarter_depth"])
        self.vram_labels = {self.t(key): value for key, value in LOW_VRAM.items()}
        self.low_vram = self.choice(panel, row + 9, self.t("vram"), list(self.vram_labels),
                                    key_for(self.vram_labels, switches["low_vram"], self.t("vram_auto")),
                                    self.change_vram)
        self.info(panel, row + 9, "vram")
        self.aniso_labels = {self.t("aniso_off"): "0", **{level + "x": level for level in ANISO_LEVELS}}
        self.aniso = self.choice(panel, row + 10, self.t("aniso"), list(self.aniso_labels),
                                 key_for(self.aniso_labels, ini.get("anisotropic_filter"), self.t("aniso_off")))
        self.info(panel, row + 10, "aniso")
        self.texture_labels = {self.t("texture_high"): "high", self.t("texture_low"): "low"}
        self.texture_quality = self.choice(panel, row + 11, self.t("texture_quality"), list(self.texture_labels),
                                           key_for(self.texture_labels, ini.get("texture_quality"),
                                                   self.t("texture_high")))
        self.info(panel, row + 11, "texture_quality")
        self.detail_labels = {self.t("detail_default"): "100", **{d + "%": d for d in DETAIL_DISTANCES}}
        self.detail_distance = self.choice(panel, row + 12, self.t("detail_distance"), list(self.detail_labels),
                                           key_for(self.detail_labels, ini.get("fade_distance"),
                                                   self.t("detail_default")))
        self.info(panel, row + 12, "detail_distance")
        self.info(panel, row + 3, "upscaler")
        self.info(panel, row + 4, "quality")
        self.info(panel, row + 5, "vsync")
        self.info(panel, row + 7, "ambient_half")
        self.info(panel, row + 8, "quarter_depth")
        row = self.section(panel, row + 13, self.t("game"))
        self.post_off = post_effects_off(ini, switches)
        if "post_effects_off" not in ini:    # once, from the old motion blur switch
            write_ini({"post_effects_off": ",".join(n for n in POST_EFFECTS if n in self.post_off) or "none"})
        tk.Button(panel, text=self.t("post_effects"), command=self.open_post_effects, bg=PANEL, fg=TEXT, bd=0,
                  cursor="hand2", activebackground="#222", activeforeground=ACCENT, font=("Segoe UI", 10),
                  anchor="w", padx=8).grid(row=row, column=0, columnspan=2, sticky="w", pady=2)
        self.job_sleep = self.check(panel, row + 1, self.t("job_sleep"), switches["job_sleep"])
        self.profile = self.check(panel, row + 2, self.t("profile"), switches["profile"])
        self.background_shaders = self.check(panel, row + 3, self.t("background_shaders"), switches["background_shaders"])
        self.shader_prep = self.check(panel, row + 4, self.t("shader_prep"), switches.get("shader_prep", False))
        self.pro_shadows = tk.BooleanVar(value=switches["pro_shadows"])
        self.volumetric_rays = tk.BooleanVar(value=switches.get("volumetric_rays", False))
        self.extra_shadows = tk.BooleanVar(value=ini.get("fire_shadows", "0") == "1")
        tk.Button(panel, text=self.t("light_options"), command=self.open_light_options, bg=PANEL, fg=TEXT, bd=0,
                  cursor="hand2", activebackground="#222", activeforeground=ACCENT, font=("Segoe UI", 10),
                  anchor="w", padx=8).grid(row=row + 5, column=0, columnspan=2, sticky="w", pady=2)
        self.info(panel, row, "post_effects")
        self.info(panel, row + 1, "job_sleep")
        self.info(panel, row + 2, "profile")
        self.info(panel, row + 3, "background_shaders")
        self.info(panel, row + 4, "shader_prep")
        self.info(panel, row + 5, "light_options")

        self.play_button = tk.Button(self, text=self.t("play"), command=self.play, bg=ACCENT, fg=BG,
                                     activebackground=ACCENT_HOT, activeforeground=BG, bd=0, relief="flat",
                                     font=("Segoe UI Semibold", 15), cursor="hand2", disabledforeground="#77756f")
        self.play_button.place(relx=1, rely=1, x=-300, y=-88, width=256, height=52)
        # Placed beside PLAY only once a newer release is found (sync_update_button).
        self.update_button = tk.Button(self, command=self.install_update, bg=PANEL, fg=ACCENT, activebackground="#222",
                                       activeforeground=ACCENT_HOT, bd=0, relief="flat", font=("Segoe UI Semibold", 10),
                                       cursor="hand2", disabledforeground="#77756f", wraplength=170)
        # Above the button, wrapped to its width (layout()): the line below it holds the links.
        self.status = canvas.create_text(0, 0, anchor="sw", width=256, fill=MUTED, font=("Segoe UI", 9))
        x = self.view[0] - 44
        for text, command in ((self.t("debug"), self.open_debug), (self.t("log"), self.open_log),
                              (self.t("folders"), self.open_folders), (self.t("controls"), self.open_controls)):
            x = canvas.bbox(self.link(canvas, x, text, command))[0] - 18
        self.ready_message = self.check_install()
        self.options.ready()
        self.options.update_idletasks()   # the column's height, for layout()
        self.sync_update_button()

    def window_resized(self, event):
        if event.widget is self and (event.width, event.height) != self.view:
            self.view = event.width, event.height
            self.layout()
            if self.art_job:
                self.after_cancel(self.art_job)
            self.art_job = self.after(150, self.resize_art)

    def resize_art(self):
        """The art again at the window's size, once the resizing rests."""
        self.art_job = None
        self.art = load_art(*self.view, game_folder(self.folders))
        if self.art and self.art_item:
            self.canvas.itemconfigure(self.art_item, image=self.art)

    def layout(self):
        """Places what depends on the window's size: PLAY and the links keep to its lower right corner,
        and the options scroll in the height that is left."""
        canvas, (width, height) = self.canvas, self.view
        narrow = width < self.NARROW
        if self.art_item:
            canvas.coords(self.art_item, width, 0)
        _, _, right, bottom = canvas.bbox("links")
        canvas.move("links", width - 44 - right, height - 18 - bottom)
        above_play = height - 96
        if self.update_release:
            # Beside PLAY, or above it where the options leave no room there.
            beside = narrow or width >= self.PANEL_X + self.PANEL_WIDTH + ScrollView.BAR + 492
            self.update_button.place(relx=1, rely=1, x=-492 if beside else -300, y=-88 if beside else -148,
                                     width=180 if beside else 256, height=52)
            above_play -= 0 if beside else 60
        else:
            self.update_button.place_forget()
        canvas.coords(self.status, 44 if narrow else width - 300, above_play)
        canvas.itemconfigure(self.status, width=width - 88 if narrow else 256)
        needed = self.options.body.winfo_reqheight()
        end = height
        if narrow:
            end = (canvas.bbox(self.status) or (0, above_play))[1] - 10
        elif canvas.bbox("links")[0] < self.PANEL_X + self.PANEL_WIDTH + ScrollView.BAR + 8:
            end = height - 44
        room = max(60, end - self.PANEL_Y)
        self.options.place(x=self.PANEL_X, y=self.PANEL_Y, height=min(needed, room),
                           width=self.PANEL_WIDTH + (ScrollView.BAR if needed > room else 0))

    def place_window(self, window, width, height, x, y):
        """Opens `window` at x, y from this one's corner, no larger than the screen and inside it."""
        left, top, area_width, area_height = work_area(self)
        frame = window_frame()
        width, height = min(width, area_width - frame[0]), min(height, area_height - frame[1])
        x = max(left, min(self.winfo_rootx() + x, left + area_width - width - frame[0]))
        y = max(top, min(self.winfo_rooty() + y, top + area_height - height - frame[1]))
        window.geometry(f"{width}x{height}+{x}+{y}")

    def fit_window(self, window, view):
        """A window as large as its column, `view`, also when a message makes the column longer."""
        shown = []

        def fit(_=None):
            size = view.body.winfo_reqwidth(), view.body.winfo_reqheight()
            if size not in shown:
                shown[:] = [size]
                room = work_area(self)[3] - window_frame()[1]
                self.place_window(window, size[0] + (ScrollView.BAR if size[1] > room else 0), size[1], 60, 90)

        view.pack(fill="both", expand=True)
        view.ready()
        view.update_idletasks()
        fit()
        view.body.bind("<Configure>", fit, add="+")

    def style(self):
        style = ttk.Style(self)
        style.theme_use("clam")
        style.configure("TCombobox", fieldbackground=PANEL, background=PANEL, foreground=TEXT, arrowcolor=ACCENT,
                        bordercolor="#2c2c2c", lightcolor=PANEL, darkcolor=PANEL, selectbackground=PANEL,
                        selectforeground=TEXT, padding=3)
        style.map("TCombobox", fieldbackground=[("readonly", PANEL)], foreground=[("readonly", TEXT)],
                  selectbackground=[("readonly", PANEL)], selectforeground=[("readonly", TEXT)],
                  bordercolor=[("focus", ACCENT), ("hover", "#555")])
        style.configure("TNotebook", background=BG, borderwidth=0)
        style.configure("TNotebook.Tab", background=PANEL, foreground=MUTED, padding=(12, 5), borderwidth=0)
        style.map("TNotebook.Tab", background=[("selected", "#222")], foreground=[("selected", TEXT)])
        style.configure("Vertical.TScrollbar", background="#2c2c2c", troughcolor=PANEL, arrowcolor=MUTED, bordercolor=PANEL,
                        lightcolor="#2c2c2c", darkcolor="#2c2c2c")
        self.option_add("*TCombobox*Listbox.background", PANEL)
        self.option_add("*TCombobox*Listbox.foreground", TEXT)
        self.option_add("*TCombobox*Listbox.selectBackground", ACCENT)
        self.option_add("*TCombobox*Listbox.selectForeground", BG)

    def section(self, parent, row, title):
        tk.Label(parent, text=title.upper(), bg=BG, fg=ACCENT, font=("Segoe UI Semibold", 9)).grid(
            row=row, column=0, columnspan=2, sticky="w", pady=(10, 3))
        return row + 1

    def choice(self, parent, row, text, values, current, command=None):
        tk.Label(parent, text=text, bg=BG, fg=TEXT, font=("Segoe UI", 10)).grid(row=row, column=0, sticky="w", pady=2)
        variable = tk.StringVar(value=current)
        box = ttk.Combobox(parent, textvariable=variable, values=values, state="readonly", width=24)
        box.grid(row=row, column=1, sticky="e", pady=2)
        box.bind("<<ComboboxSelected>>", lambda _: (box.selection_clear(), (command or self.save)()))
        return variable

    def check(self, parent, row, text, value):
        variable = tk.BooleanVar(value=value)
        tk.Checkbutton(parent, text=text, variable=variable, command=self.save, bg=BG, fg=TEXT, selectcolor=PANEL,
                       activebackground=BG, activeforeground=TEXT, font=("Segoe UI", 10), bd=0,
                       highlightthickness=0, anchor="w").grid(row=row, column=0, columnspan=2, sticky="w")
        return variable

    def info(self, parent, row, key):
        """A small (i) beside a main-screen option; hovering it shows what the option does."""
        texts = INFO_TEXT.get(self.language, INFO_TEXT["en"])
        text = texts.get(key) or INFO_TEXT["en"].get(key)
        if not text:
            return
        icon = tk.Label(parent, text="ⓘ", bg=BG, fg=MUTED, font=("Segoe UI", 10), cursor="question_arrow")
        icon.grid(row=row, column=2, sticky="e", padx=(6, 0))
        tip = {}

        def show(_):
            window = tk.Toplevel(self)
            window.wm_overrideredirect(True)
            window.attributes("-topmost", True)
            tk.Label(window, text=text, bg=PANEL, fg=TEXT, font=("Segoe UI", 9), justify="left",
                     wraplength=320, padx=10, pady=7, bd=1, relief="solid").pack()
            window.update_idletasks()
            x = icon.winfo_rootx() + icon.winfo_width() + 8
            y = icon.winfo_rooty() - 4
            left, top, width, height = work_area(self)
            if x + window.winfo_reqwidth() > left + width:   # no room: on the icon's other side
                x = max(left, icon.winfo_rootx() - window.winfo_reqwidth() - 8)
            y = max(top, min(y, top + height - window.winfo_reqheight() - 4))
            window.wm_geometry(f"+{x}+{y}")
            icon.configure(fg=ACCENT)
            tip["window"] = window

        def hide(_):
            if tip.get("window"):
                tip.pop("window").destroy()
            icon.configure(fg=MUTED)

        icon.bind("<Enter>", show)
        icon.bind("<Leave>", hide)

    def link(self, canvas, x, text, command):
        item = canvas.create_text(x, self.view[1] - 26, text=text, anchor="e", fill=ACCENT, tags="links",
                                  font=("Segoe UI", 9, "underline"))
        canvas.tag_bind(item, "<Button-1>", lambda _: command())
        canvas.tag_bind(item, "<Enter>", lambda _: canvas.configure(cursor="hand2"))
        canvas.tag_bind(item, "<Leave>", lambda _: canvas.configure(cursor=""))
        return item

    def change_look(self):
        """Opens the launcher again in the new look (tlou_launcher.main), but not while an update downloads."""
        if self.look.get() == self.t("look_classic"):
            return
        if self.update_busy:
            self.look.set(self.t("look_classic"))
            return
        self.save()
        write_switches({"look": "new"})
        self.next_look = True
        self.after(1, close_window, self)   # the list that called this closes first

    def change_language(self):
        self.language = self.ui_labels[self.ui_language.get()]
        self.save()
        window = self.debug_window
        if window is not None and window.winfo_exists():
            window.destroy()
        for window in (self.folders_window, self.controls_window, self.post_window, self.light_window):
            if window is not None and window.winfo_exists():
                window.destroy()
        self.build()

    def check_install(self):
        game = game_folder(self.folders)
        if not (game / "eboot.bin").is_file():
            return self.t("no_game").format(game)
        if not (ROOT / "gow3_pc/out" / ("gow3-probe.exe" if sys.platform == "win32" else "gow3-probe")).is_file():
            return self.t("no_exe")
        return ""

    def switches(self):
        return {"motion_blur": "motion_blur" not in self.post_off, "job_sleep": self.job_sleep.get(), "profile": self.profile.get(),
                "background_shaders": self.background_shaders.get(), "pro_shadows": self.pro_shadows.get(),
                "ambient_half": self.ambient_half.get(), "quarter_depth": self.quarter_depth.get(),
                "low_vram": self.vram_labels.get(self.low_vram.get(), "auto"),
                "volumetric_rays": self.volumetric_rays.get(), "shader_prep": self.shader_prep.get()}

    def change_vram(self):
        """Video memory: 2-3 GB also unticks the PS4 Pro's larger shadow maps."""
        if self.vram_labels.get(self.low_vram.get()) == "on":
            self.pro_shadows.set(False)
        self.save()

    def vsync_ini(self):
        """The VSync list's entry as tlou.ini keys: vsync and that state's mode (the other
        state's mode stays as it is, for the in-game VSync switch)."""
        state, key, value = VSYNC_MODES[self.vsync_labels.get(self.vsync.get(), "vs_mailbox")]
        return {"vsync": state, key: value}

    def save(self):
        write_ini({"display_mode": self.display_labels[self.display.get()],
                   "output_res": self.resolution_labels[self.resolution.get()],
                   "fps_limit": self.fps.get(), "upscaler": self.upscaler_labels[self.upscaler.get()],
                   "preset": self.preset_labels[self.preset.get()], **self.vsync_ini(),
                   "anisotropic_filter": self.aniso_labels[self.aniso.get()],
                   "texture_quality": self.texture_labels[self.texture_quality.get()],
                   "fade_distance": self.detail_labels[self.detail_distance.get()],
                   "show_fps": int(self.show_fps.get()), "fire_shadows": int(self.extra_shadows.get()),
                   "system_language": self.system_labels[self.system_language.get()]})
        write_switches({**self.switches(), "ui_language": self.language, "folders": self.folders,
                        "overrides": self.overrides})

    def refresh(self):
        """Keeps JOGAR and the status line current, also for a game started some other way."""
        def check():
            running = self.process is not None and self.process.poll() is None or game_running()
            try:
                self.after(0, lambda: self.state_checked(running))
            except (tk.TclError, RuntimeError):
                pass   # the window closed meanwhile
        threading.Thread(target=check, daemon=True).start()
        self.after(2000, self.refresh)

    def show_state(self, running):
        # probe_tlou.py deleted the file at the start: the menu's choices go back once it runs.
        if running and not self.was_running and self.disabled:
            self.after(3000, lambda: write_toggles(toggle_mask(self.disabled)))
        self.was_running = running
        if self.ready_message:
            self.canvas.itemconfigure(self.status, text=self.ready_message, fill=ERROR)
            self.play_button.config(state="disabled", text=self.t("play"), bg=DISABLED)
        elif self.update_busy and self.update_note:
            self.canvas.itemconfigure(self.status, text=self.note(), fill=MUTED)
            self.play_button.config(state="disabled", text=self.t("play"), bg=DISABLED)
        elif running:
            self.canvas.itemconfigure(self.status, text=self.t("running").capitalize(), fill=MUTED)
            self.play_button.config(state="disabled", text=self.t("running"), bg=DISABLED)
        elif self.update_note:
            self.canvas.itemconfigure(self.status, text=self.note(), fill=ACCENT)
            self.play_button.config(state="normal", text=self.t("play"), bg=ACCENT)
        else:
            self.canvas.itemconfigure(self.status, text=self.t("ready"), fill=MUTED)
            self.play_button.config(state="normal", text=self.t("play"), bg=ACCENT)
        self.layout()   # the status line may take more or fewer lines

    def play(self):
        self.save()
        game = game_folder(self.folders)
        if merged_with_base_executable(game):
            messagebox.showerror(self.title(), self.t("merged_old_exe").format(game.name), parent=self)
            return
        self.play_button.config(state="disabled", text=self.t("starting"), bg=DISABLED)
        env = game_env(self.switches(), overrides=self.overrides, folders=self.folders)
        if self.profile.get():
            Path(PROFILE_ENV["GOW3_DUMP_DIR"]).mkdir(parents=True, exist_ok=True)
        RUN_LOG.parent.mkdir(parents=True, exist_ok=True)
        # 0x08000000 is CREATE_NO_WINDOW: a Windows flag, and POSIX refuses a nonzero creationflags.
        kwargs = {"creationflags": 0x08000000} if sys.platform == "win32" else {}
        with RUN_LOG.open("w", encoding="utf-8") as output:
            self.process = subprocess.Popen(
                game_command(python_exe(), self.folders, self.seconds), cwd=ROOT, env=env,
                stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT, **kwargs)

    def note(self):
        key, *values = self.update_note
        return self.t(key).format(*values)

    def check_updates(self):
        """Looks for a newer release in the background; a copy run from the source tree (no VERSION)
        is never updated, nor one RecompLauncher started (it updates the port itself). Offline or
        GitHub's rate limit: nothing is shown."""
        current = updater.installed_version(ROOT)
        if current is None or self.update_busy or updater.managed():
            return
        result = []

        def work():
            try:
                result.append(updater.latest_release(current))
            except Exception:   # offline, rate limit, a bad answer: try again next start
                result.append(False)

        def done():
            if not result:
                self.after(250, done)
                return
            if result[0] is False and not self.update_busy:
                self.update_note = ("no_updates",)
                self.show_state(self.process is not None and self.process.poll() is None)
            if result[0] and not self.update_busy:
                self.update_release = result[0]
                self.update_note = ("update_available", updater.version_text(result[0]["version"]))
                self.sync_update_button()
                self.show_state(self.process is not None and self.process.poll() is None)
        threading.Thread(target=work, daemon=True).start()
        self.after(250, done)

    def sync_update_button(self):
        """Shows the update button beside PLAY once a newer release was found (also after build())."""
        if self.update_release:
            self.update_button.config(
                text=self.t("update_button").format(updater.version_text(self.update_release["version"])),
                state="disabled" if self.update_busy else "normal")
        self.layout()

    def install_update(self):
        release = self.update_release
        if not release or self.update_busy:
            return
        if self.process is not None and self.process.poll() is None or game_running():
            messagebox.showinfo(self.title(), self.t("update_close_game"), parent=self)
            return
        version = updater.version_text(release["version"])
        if not messagebox.askyesno(self.title(), self.t("update_confirm").format(version, round(release["size"] / 1e6))
                                   + f"\n\n{release['page']}", parent=self):
            return
        self.save()   # settings live in analysis/, which the update never touches
        self.update_busy = True
        self.update_note = ("update_downloading", "0%")
        self.sync_update_button()
        self.show_state(False)
        state = {"progress": (0, release["size"]), "error": None, "staged": None}

        def progress(done, total):
            state["progress"] = (done, total)

        def work():
            try:
                archive = updater.download(release, ROOT, progress)
                state["staged"] = updater.stage(archive, ROOT, release["version"])
            except Exception as error:
                state["error"] = str(error) or error.__class__.__name__

        def tick():
            if state["error"]:
                self.update_busy = False
                self.update_note = ("update_available", version)
                self.sync_update_button()
                self.show_state(False)
                messagebox.showerror(self.title(), self.t("update_failed").format(state["error"]), parent=self)
                return
            if state["staged"]:
                self.update_note = ("update_installing",)
                self.show_state(False)
                try:
                    updater.start_apply(ROOT, state["staged"])
                except OSError as error:
                    state["error"] = str(error)
                    tick()
                    return
                self.destroy()   # apply_update.py waits for this process to exit
                return
            done, total = state["progress"]
            self.update_note = ("update_downloading", f"{100 * done / total:.0f}%" if total else f"{done / 1e6:.0f} MB")
            self.show_state(False)
            self.after(200, tick)

        threading.Thread(target=work, daemon=True).start()
        self.after(200, tick)

    def open_debug(self):
        if self.debug_window is not None and self.debug_window.winfo_exists():
            self.debug_window.lift()
            return
        self.debug_window = window = tk.Toplevel(self, bg=BG)
        window.title(self.t("debug"))
        self.place_window(window, 640, 640, 40, 20)
        tk.Label(window, text=self.t("warn"), bg=BG, fg=ERROR, font=("Segoe UI", 10)).pack(anchor="w", padx=14, pady=(12, 8))
        tabs = ttk.Notebook(window)
        tabs.pack(fill="both", expand=True, padx=14)
        self.live_tab(tabs)
        self.startup_tab(tabs)

    def scroll_area(self, tabs, title, note):
        outer = tk.Frame(tabs, bg=PANEL)
        tabs.add(outer, text=title)
        tk.Label(outer, text=note, bg=PANEL, fg=MUTED, font=("Segoe UI", 9), justify="left").pack(anchor="w", padx=10, pady=(8, 4))
        canvas = tk.Canvas(outer, bg=PANEL, highlightthickness=0)
        bar = ttk.Scrollbar(outer, orient="vertical", command=canvas.yview)
        body = tk.Frame(canvas, bg=PANEL)
        body.bind("<Configure>", lambda _: canvas.configure(scrollregion=canvas.bbox("all")))
        canvas.create_window((0, 0), window=body, anchor="nw")
        canvas.configure(yscrollcommand=bar.set)
        canvas.bind("<Enter>", lambda _: canvas.bind_all(
            "<MouseWheel>", lambda e: canvas.winfo_exists() and canvas.yview_scroll(-e.delta // 120, "units")))
        bar.pack(side="right", fill="y")
        canvas.pack(side="left", fill="both", expand=True, padx=(10, 0), pady=(0, 8))
        return outer, body

    def debug_text(self, text):
        """A debug or controls window text in the launcher's language."""
        table = DEBUG_TEXT if text in DEBUG_TEXT else CONTROL_TEXT
        if self.language in DEBUG_LANGUAGES and text in table:
            return table[text][DEBUG_LANGUAGES.index(self.language)]
        return text

    def group(self, body, title):
        tk.Label(body, text=self.debug_text(title), bg=PANEL, fg=ACCENT, font=("Segoe UI Semibold", 10)).pack(anchor="w", pady=(8, 2))

    def option(self, body, text, variable, command):
        tk.Checkbutton(body, text=self.debug_text(text), variable=variable, command=command, bg=PANEL, fg=TEXT, selectcolor=BG,
                       activebackground=PANEL, activeforeground=TEXT, font=("Segoe UI", 10), bd=0,
                       highlightthickness=0, anchor="w").pack(anchor="w")

    def reset_link(self, outer, command):
        button = tk.Button(outer, text=self.t("reset"), command=command, bg=BG, fg=TEXT, bd=0, cursor="hand2",
                           activebackground=BG, activeforeground=ACCENT, font=("Segoe UI", 9))
        button.place(relx=1.0, x=-30, y=6, anchor="ne")

    def live_tab(self, tabs):
        outer, body = self.scroll_area(tabs, self.t("tab_live"), self.t("note_live"))
        variables = {}

        def apply(bit):
            (self.disabled.discard if variables[bit].get() else self.disabled.add)(bit)
            write_toggles(toggle_mask(self.disabled))

        for title, items in TOGGLES:
            self.group(body, title)
            for text, bit in items:
                variables[bit] = tk.BooleanVar(value=bit not in self.disabled)
                self.option(body, text, variables[bit], lambda b=bit: apply(b))

        def reset():
            self.disabled.clear()
            write_toggles(0)
            for variable in variables.values():
                variable.set(True)

        self.reset_link(outer, reset)

    def startup_tab(self, tabs):
        outer, body = self.scroll_area(tabs, self.t("tab_startup"), self.t("note_startup"))
        variables = {}

        def apply(option):
            name, on_value, off_value, default = option[1:]
            wanted = variables[name].get()
            if wanted == default:
                self.overrides.pop(name, None)
            else:
                self.overrides[name] = on_value if wanted else off_value
            self.save()

        for title, items in STARTUP:
            self.group(body, title)
            for option in items:
                text, name, on_value, _, default = option
                current = self.overrides.get(name)
                variables[name] = tk.BooleanVar(value=default if current is None else current == on_value)
                self.option(body, text, variables[name], lambda o=option: apply(o))

        def reset():
            self.overrides.clear()
            self.save()
            for _, items in STARTUP:
                for _, name, _, _, default in items:
                    variables[name].set(default)

        self.reset_link(outer, reset)

    def open_controls(self):
        if self.controls_window is not None and self.controls_window.winfo_exists():
            self.controls_window.lift()
            return
        self.controls_window = window = tk.Toplevel(self, bg=BG)
        window.title(self.t("controls"))
        self.place_window(window, 780, 940, 40, 20)   # the Controller tab's cards fit at 940
        tabs = ttk.Notebook(window)
        tabs.pack(fill="both", expand=True, padx=14, pady=14)
        # Aim assist (aim_assist in tlou.ini; tools/probe_tlou.py patches the game's aim settings
        # at start): one switch, shown in the Controller and Mouse tabs.
        self.aim_assist = tk.BooleanVar(value=read_ini().get("aim_assist", "1") != "0")
        self.pad_tab(window, tabs)
        self.keys_tab(window, tabs)
        self.mouse_tab(tabs)

    def save_aim_assist(self):
        write_ini({"aim_assist": int(self.aim_assist.get())})

    def pad_tab(self, window, tabs):
        """A drawn controller that follows the controller (SDL3, while the tab is shown) and the bound keys
        and mouse buttons, and the controller's vibration (vibration in tlou.ini, runtime_pad.c)."""
        outer = tk.Frame(tabs, bg=PANEL)
        tabs.add(outer, text=self.debug_text("Controle"))
        column = ScrollView(outer, PANEL)
        column.pack(fill="both", expand=True)
        body = column.body
        tk.Label(body, text=self.debug_text("Mexa no controle ou aperte as teclas e os botões do mouse configurados: "
                                             "o desenho mostra cada comando."),
                 bg=PANEL, fg=MUTED, font=("Segoe UI", 9), wraplength=560, justify="left").pack(anchor="w", padx=10, pady=(8, 2))
        view = PadView(body)
        view.canvas.pack(padx=10, pady=(6, 0))
        status = tk.Label(body, bg=PANEL, fg=MUTED, font=("Segoe UI", 9))
        status.pack(pady=(2, 0))

        card = tk.Frame(body, bg=BG, highlightthickness=1, highlightbackground="#262626")
        card.pack(fill="x", padx=10, pady=(16, 0))
        tk.Label(card, text=self.debug_text("Vibração").upper(), bg=BG, fg=ACCENT,
                 font=("Segoe UI Semibold", 9)).pack(anchor="w", padx=14, pady=(10, 2))
        row = tk.Frame(card, bg=BG)
        row.pack(anchor="w", fill="x", padx=12, pady=(0, 12))
        vibration = tk.BooleanVar(value=read_ini().get("vibration", "1") != "0")
        state = {"reader": None, "held": set(), "flash": {}, "lookup": {}, "walk_toggle": False, "walk_speed": 0.75,
                 "walking": False, "walk_was": False, "job": None}

        def test():
            view.shake(0.6)
            if state["reader"]:
                state["reader"].rumble(0.6)

        def save():
            write_ini({"vibration": int(vibration.get())})
            tester.config(state="normal" if vibration.get() else "disabled")

        tk.Checkbutton(row, text=self.debug_text("Vibração do controle"), variable=vibration, command=save, bg=BG,
                       fg=TEXT, selectcolor=PANEL, activebackground=BG, activeforeground=TEXT, font=("Segoe UI", 10),
                       bd=0, highlightthickness=0, takefocus=0).pack(side="left")
        tester = tk.Button(row, text=self.debug_text("Testar vibração"), command=test, bg=PANEL, fg=TEXT, bd=0,
                           cursor="hand2", activebackground="#222", activeforeground=ACCENT, font=("Segoe UI", 9),
                           padx=12, pady=3, takefocus=0, disabledforeground="#555")
        tester.pack(side="left", padx=(14, 0))
        tk.Label(row, text=self.debug_text("Vale na próxima vez que o jogo abrir."), bg=BG, fg=MUTED,
                 font=("Segoe UI", 9)).pack(side="left", padx=(14, 0))
        tester.config(state="normal" if vibration.get() else "disabled")

        # Aim assist and the flashlight side by side: the tab fits in the window.
        pair = tk.Frame(body, bg=PANEL)
        pair.pack(fill="x", padx=10, pady=(10, 0))
        pair.columnconfigure((0, 1), weight=1, uniform="pair")
        aim_card = tk.Frame(pair, bg=BG, highlightthickness=1, highlightbackground="#262626")
        aim_card.grid(row=0, column=0, sticky="nsew", padx=(0, 5))
        tk.Label(aim_card, text=self.debug_text("Mira").upper(), bg=BG, fg=ACCENT,
                 font=("Segoe UI Semibold", 9)).pack(anchor="w", padx=14, pady=(10, 2))
        tk.Checkbutton(aim_card, text=self.debug_text("Assistência de mira"), variable=self.aim_assist,
                       command=self.save_aim_assist, bg=BG, fg=TEXT, selectcolor=PANEL, activebackground=BG,
                       activeforeground=TEXT, font=("Segoe UI", 10), bd=0, highlightthickness=0,
                       takefocus=0).pack(anchor="w", padx=12)
        tk.Label(aim_card, text=self.debug_text("Desligada: o jogo não ajuda a mira a seguir os inimigos. "
                                                "Vale na próxima vez que o jogo abrir."),
                 bg=BG, fg=MUTED, font=("Segoe UI", 9), wraplength=330, justify="left").pack(anchor="w", padx=14,
                                                                                              pady=(0, 10))

        # Flashlight (flashlight_fix in tlou.ini; tools/probe_tlou.py applies the "Flashlight Does Not
        # Turn Off" cheat at start when on, the default).
        flashlight = tk.BooleanVar(value=read_ini().get("flashlight_fix", "1") != "0")

        def save_flashlight():
            write_ini({"flashlight_fix": int(flashlight.get())})

        light_card = tk.Frame(pair, bg=BG, highlightthickness=1, highlightbackground="#262626")
        light_card.grid(row=0, column=1, sticky="nsew", padx=(5, 0))
        tk.Label(light_card, text=self.debug_text("Lanterna").upper(), bg=BG, fg=ACCENT,
                 font=("Segoe UI Semibold", 9)).pack(anchor="w", padx=14, pady=(10, 2))
        tk.Checkbutton(light_card, text=self.debug_text("Lanterna nunca falha"), variable=flashlight,
                       command=save_flashlight, bg=BG, fg=TEXT, selectcolor=PANEL, activebackground=BG,
                       activeforeground=TEXT, font=("Segoe UI", 10), bd=0, highlightthickness=0,
                       takefocus=0).pack(anchor="w", padx=12)
        tk.Label(light_card, text=self.debug_text("Ligada: a lanterna não pisca nem apaga, sem precisar agitar o "
                                                  "controle. Vale na próxima vez que o jogo abrir."),
                 bg=BG, fg=MUTED, font=("Segoe UI", 9), wraplength=330, justify="left").pack(anchor="w", padx=14,
                                                                                              pady=(0, 10))

        # DirectInput controllers (dinput in tlou.ini; the buttons and sticks in open_dinput).
        dinput_card = tk.Frame(body, bg=BG, highlightthickness=1, highlightbackground="#262626")
        dinput_card.pack(fill="x", padx=10, pady=(10, 0))
        tk.Label(dinput_card, text=self.debug_text("Controle DirectInput").upper(), bg=BG, fg=ACCENT,
                 font=("Segoe UI Semibold", 9)).pack(anchor="w", padx=14, pady=(10, 2))
        dinput_row = tk.Frame(dinput_card, bg=BG)
        dinput_row.pack(anchor="w", fill="x", padx=12)
        mode = read_ini().get("dinput", "1").strip().lower()
        dinput = tk.StringVar(value=mode if mode in ("1", "force", "0") else "1")

        def save_dinput():
            write_ini({"dinput": dinput.get()})
            if state["reader"]:   # the drawing reads the controller as the game will
                state["reader"].close()
                state["reader"] = GameReader(dinput.get())

        for value, text in (("1", "Só controles não reconhecidos"), ("force", "Todos os controles"),
                            ("0", "Desligado")):
            tk.Radiobutton(dinput_row, text=self.debug_text(text), variable=dinput, value=value, command=save_dinput,
                           bg=BG, fg=TEXT, selectcolor=PANEL, activebackground=BG, activeforeground=TEXT,
                           font=("Segoe UI", 10), bd=0, highlightthickness=0, takefocus=0).pack(side="left", padx=(0, 12))
        tk.Button(dinput_row, text=self.debug_text("Remapear…"), command=lambda: self.open_dinput(window), bg=PANEL,
                  fg=TEXT, bd=0, cursor="hand2", activebackground="#222", activeforeground=ACCENT, font=("Segoe UI", 9),
                  padx=12, pady=3, takefocus=0).pack(side="right")
        tk.Label(dinput_card, text=self.debug_text("Para controles que o jogo não reconhece. \"Todos os controles\" usa "
                                                   "este mapeamento também nos reconhecidos (sem vibração). Vale na "
                                                   "próxima vez que o jogo abrir."),
                 bg=BG, fg=MUTED, font=("Segoe UI", 9), wraplength=560, justify="left").pack(anchor="w", padx=14,
                                                                                              pady=(2, 10))

        # Button icons (prompts in tlou.ini, gow3_settings.cpp; the in-game menu has the same choice):
        # auto follows the device used last, the others are fixed.
        icons_card = tk.Frame(body, bg=BG, highlightthickness=1, highlightbackground="#262626")
        icons_card.pack(fill="x", padx=10, pady=(10, 0))
        tk.Label(icons_card, text=self.debug_text("Ícones dos botões").upper(), bg=BG, fg=ACCENT,
                 font=("Segoe UI Semibold", 9)).pack(anchor="w", padx=14, pady=(10, 2))
        icons_row = tk.Frame(icons_card, bg=BG)
        icons_row.pack(anchor="w", padx=12)
        known_icons = ("auto", "keyboard", "playstation", "xbox", "controller")
        older = {"1": "keyboard", "0": "controller", "gamepad": "controller"}   # GOW3_PROMPTS's older values
        current = read_ini().get("prompts", "auto").strip().lower()
        current = older.get(current, current)
        icons = tk.StringVar(value=current if current in known_icons else "auto")
        for value, text in (("auto", "Automático"), ("keyboard", "Teclado e mouse"), ("playstation", "PlayStation"),
                            ("xbox", "Xbox"), ("controller", "Do controle conectado")):
            tk.Radiobutton(icons_row, text=self.debug_text(text), variable=icons, value=value,
                           command=lambda: write_ini({"prompts": icons.get()}), bg=BG, fg=TEXT, selectcolor=PANEL,
                           activebackground=BG, activeforeground=TEXT, font=("Segoe UI", 10), bd=0,
                           highlightthickness=0, takefocus=0).pack(side="left", padx=(0, 12))
        tk.Label(icons_card, text=self.debug_text(
                     'Automático troca entre teclado e controle conforme o que você usa. "Do controle conectado" segue o '
                     'tipo do controle (letras da Nintendo, por exemplo). Vale na próxima vez que o jogo abrir.'),
                 bg=BG, fg=MUTED, font=("Segoe UI", 9), wraplength=560, justify="left").pack(anchor="w", padx=14,
                                                                                              pady=(2, 10))

        def shown():
            return outer.winfo_exists() and tabs.select() == str(outer)

        def source_key(kind, name):
            return kind, name.lower()

        def load_bindings():
            ini = read_ini()
            state["lookup"] = {source_key(*source): action for action, sources in read_controls(ini).items()
                               for source in sources if source}
            state["walk_toggle"] = ini.get("walk_toggle", "0") == "1"
            try:
                state["walk_speed"] = min(max(float(ini.get("walk_speed", "0.75")), 0.1), 1.0)
            except ValueError:
                state["walk_speed"] = 0.75

        def key_press(event):
            name = key_from_event(event.keysym, event.keycode)
            if name:
                state["held"].add(source_key("key", name))
            return "break"    # no focus moves, no Space on a button, no Alt menu while trying keys

        def key_release(event):
            name = key_from_event(event.keysym, event.keycode)
            if name:
                state["held"].discard(source_key("key", name))
            return "break"

        def mouse(event, down):
            name = MOUSE_BUTTONS.get(event.num)
            if name:
                (state["held"].add if down else state["held"].discard)(source_key("mouse", name))
            view.canvas.focus_set()

        def wheel(event):
            state["flash"][source_key("mouse", "wheel_up" if event.delta > 0 else "wheel_down")] = time.monotonic() + 0.15

        canvas = view.canvas
        canvas.bind("<KeyPress>", key_press)
        canvas.bind("<KeyRelease>", key_release)
        canvas.bind("<ButtonPress>", lambda e: mouse(e, True))
        canvas.bind("<ButtonRelease>", lambda e: mouse(e, False))
        canvas.bind("<MouseWheel>", wheel)
        canvas.bind("<FocusOut>", lambda _: state["held"].clear())
        column.ready()   # after the drawing's own bindings: the wheel lights up there and scrolls

        def axis(actions, negative, positive):
            return (positive in actions) - (negative in actions)

        def tick():
            state["job"] = None
            if not shown():
                return
            now = time.monotonic()
            state["flash"] = {s: until for s, until in state["flash"].items() if until > now}
            actions = {state["lookup"][s] for s in state["held"] | set(state["flash"]) if s in state["lookup"]}
            pad = state["reader"].state() if state["reader"] else None
            pressed, (lx, ly, rx, ry), (l2, r2) = (pad[1], pad[2], pad[3]) if pad else (set(), (0, 0, 0, 0), (0, 0))
            pressed = set(pressed) | (actions & {"cross", "circle", "square", "triangle", "l1", "r1", "l3", "r3",
                                                 "options", "touchpad_left", "touchpad_right", "up", "down", "left",
                                                 "right"})
            if "touchpad" in pressed:
                pressed |= {"touchpad_left", "touchpad_right"}
            if "share" in pressed:      # Back/View/Share: the right side of the touchpad (runtime_pad.c)
                pressed.add("touchpad_right")
            l2, r2 = max(l2, 1.0 if "l2" in actions else 0.0), max(r2, 1.0 if "r2" in actions else 0.0)
            lx, ly = lx + axis(actions, "ls_left", "ls_right"), ly + axis(actions, "ls_up", "ls_down")
            rx, ry = rx + axis(actions, "rs_left", "rs_right"), ry + axis(actions, "rs_up", "rs_down")
            walk_held = "walk" in actions
            if state["walk_toggle"]:
                if walk_held and not state["walk_was"]:
                    state["walking"] = not state["walking"]
            else:
                state["walking"] = walk_held
            state["walk_was"] = walk_held
            sticks = {}
            for side, x, y, limit in (("l", lx, ly, state["walk_speed"] if state["walking"] else 1.0), ("r", rx, ry, 1.0)):
                length = (x * x + y * y) ** 0.5
                scale = limit / length if length > limit else 1.0
                sticks[side] = (x * scale, y * scale)
            if "shake" in actions or "shake" in pressed:
                view.shake(0.1)
            view.show(pressed, sticks, {"l2": l2, "r2": r2}, state["walk_speed"] if state["walking"] else None,
                      connected=bool(pad))
            if state["reader"] is None or not state["reader"].ready:
                if sys.platform == "win32":
                    text = self.debug_text("Leitura do controle indisponível (SDL3.dll não encontrado).")
                else:
                    text = self.debug_text("Leitura do controle indisponível (biblioteca SDL3 não encontrada).")
            elif pad:
                text = self.debug_text("Controle conectado: {}").format(pad[0] or "?")
                if getattr(state["reader"], "through_map", False):
                    text += " (DirectInput)"
            else:
                text = self.debug_text("Nenhum controle conectado.")
            if status.cget("text") != text:
                status.config(text=text)
            state["job"] = outer.after(16, tick)

        def stop():
            if state["job"]:
                outer.after_cancel(state["job"])
                state["job"] = None
            if state["reader"]:
                state["reader"].close()
                state["reader"] = None
            state["held"].clear()

        def changed(_=None):
            if shown():
                load_bindings()
                if state["reader"] is None:
                    state["reader"] = GameReader(dinput.get())
                canvas.after_idle(canvas.focus_set)
                if state["job"] is None:
                    tick()
            else:
                stop()

        tabs.bind("<<NotebookTabChanged>>", changed, add="+")
        outer.after_idle(changed)
        outer.bind("<Destroy>", lambda e: stop() if e.widget is outer else None)

        def reset():
            vibration.set(True)
            save()
            self.aim_assist.set(True)
            self.save_aim_assist()
            flashlight.set(True)
            save_flashlight()
            dinput.set("1")
            save_dinput()
            icons.set("auto")
            write_ini({"prompts": "auto"})

        self.reset_link(outer, reset)
        window.pad_view, window.pad_state = view, state   # (tests)

    def open_dinput(self, parent):
        """The DirectInput controller's buttons and sticks (dinput_buttons, dinput_axes in tlou.ini): click
        a box, then press the controller's button or move its stick (Esc cancels, Delete clears)."""
        if getattr(self, "dinput_window", None) is not None and self.dinput_window.winfo_exists():
            self.dinput_window.lift()
            return
        self.dinput_window = window = tk.Toplevel(parent, bg=PANEL)
        window.title(self.debug_text("Remapear controle DirectInput"))
        self.place_window(window, 560, 820, parent.winfo_rootx() - self.winfo_rootx() + 60,
                          parent.winfo_rooty() - self.winfo_rooty() + 20)
        ini = read_ini()
        buttons = dinput_buttons(ini.get("dinput_buttons", ""))
        axes = dinput_axes(ini.get("dinput_axes", ""))
        reader = JoystickReader()
        state = {"capture": None, "base": None, "job": None}
        labels = {action: text for _, rows in CONTROLS for action, text, _ in rows}

        tk.Label(window, text=self.debug_text("Clique numa caixa e aperte o botão do controle, ou mova o stick. "
                                              "Esc cancela, Delete limpa. O direcional do controle é sempre o "
                                              "direcional."),
                 bg=PANEL, fg=MUTED, font=("Segoe UI", 9), wraplength=500, justify="left").pack(anchor="w", padx=14,
                                                                                                pady=(10, 4))
        status = tk.Label(window, bg=PANEL, fg=TEXT, font=("Segoe UI", 9), wraplength=500, justify="left")
        status.pack(anchor="w", padx=14)
        live = tk.Label(window, bg=PANEL, fg=MUTED, font=("Consolas", 9), justify="left")
        live.pack(anchor="w", padx=14, pady=(2, 6))
        column = ScrollView(window, PANEL)
        column.pack(fill="both", expand=True, padx=14)
        body = column.body
        boxes, names = {}, {}

        # L2 and R2 take a button or a trigger axis (dinput_axes 4 and 5): many pads have analog triggers.
        # The shake takes a button or an axis that moves when the controller is shaken (dinput_axes 6).
        trigger_axes = DINPUT_AXIS_ACTIONS
        shake_seen = ShakeDetector(2.5)
        motion_seen = ShakeDetector(1.2)

        def box_text(key):
            if state["capture"] == key:
                if key[0] == "axis":
                    return self.debug_text("Mova o stick…")
                if key[1] == "shake":
                    return self.debug_text("Aperte um botão ou mexa o eixo…")
                return self.debug_text("Aperte um botão ou gatilho…" if key[1] in trigger_axes else
                                       "Aperte um botão…")
            if key[0] == "button":
                if key[1] in trigger_axes and axes[trigger_axes[key[1]]] >= 0:
                    return self.debug_text("Eixo {}").format(axes[trigger_axes[key[1]]])
                index = buttons.get(key[1])
                if index is None and key[1] in DINPUT_DPAD:
                    return self.debug_text("Direcional (hat)")
                return "—" if index is None else self.debug_text("Botão {}").format(index)
            index = axes[key[1]]
            return "—" if index < 0 else self.debug_text("Eixo {}").format(index)

        def show():
            for key, box in boxes.items():
                box.config(text=box_text(key), fg=ACCENT if state["capture"] == key else TEXT)

        def save():
            write_ini({"dinput_buttons": dinput_buttons_text(buttons), "dinput_axes": ",".join(map(str, axes))})
            show()

        def start(key):
            state["capture"] = None if state["capture"] == key else key
            state["base"] = None   # taken at the next read
            show()
            window.focus_set()

        def row(parent_frame, key, text):
            line = tk.Frame(parent_frame, bg=PANEL)
            line.pack(fill="x", pady=1)
            names[key] = tk.Label(line, text=self.debug_text(text), width=30, anchor="w", bg=PANEL, fg=TEXT,
                                  font=("Segoe UI", 10))
            names[key].pack(side="left")
            boxes[key] = tk.Button(line, width=18, command=lambda: start(key), bg=BG, fg=TEXT, bd=0, cursor="hand2",
                                   activebackground="#222", activeforeground=ACCENT, font=("Segoe UI", 9), takefocus=0)
            boxes[key].pack(side="left")

        self.group(body, "Botões")
        for action in DINPUT_ACTIONS:
            if action not in DINPUT_DPAD:
                row(body, ("button", action), labels[action])
        self.group(body, "Direcional")
        for action in DINPUT_DPAD:
            row(body, ("button", action), labels[action])
        self.group(body, "Sticks")
        for i, text in enumerate(DINPUT_STICKS[:4]):
            row(body, ("axis", i), text)
        column.ready()

        def key(event):
            capture = state["capture"]
            if not capture:
                return
            if event.keysym == "Escape":
                state["capture"] = None
                show()
            elif event.keysym == "Delete":
                if capture[0] == "button":
                    buttons.pop(capture[1], None)
                    if capture[1] in trigger_axes:
                        axes[trigger_axes[capture[1]]] = -1
                else:
                    axes[capture[1]] = -1
                state["capture"] = None
                save()

        window.bind("<Key>", key)

        def tick():
            state["job"] = None
            if not window.winfo_exists():
                return
            read = reader.state() if reader.ready else None
            if not reader.ready:
                status.config(text=self.debug_text("Leitura do controle indisponível (SDL3.dll não encontrado)."))
            elif read is None:
                status.config(text=self.debug_text("Nenhum controle conectado."))
                live.config(text="")
            else:
                name, mapped, values, pressed, hat = read
                # A recognized controller's accelerometer: shaken, the game already counts the shake
                # (runtime_pad.c), so there is nothing to map. Said only once a shake was seen: some
                # clones report a sensor that never moves.
                motion_shaking = reader.motion is not None and motion_seen.update(reader.motion)
                if motion_shaking:
                    state["motion_ok"] = True
                    if state["capture"] == ("button", "shake"):
                        state["capture"] = None
                        show()
                note = self.debug_text("O jogo reconhece este controle: o mapeamento só vale para ele com \"Todos "
                                       "os controles\".") if mapped else ""
                if state.get("motion_ok"):
                    note += "\n" + self.debug_text("Sensor de movimento funcionando: agitar o controle já conserta a "
                                                   "lanterna no jogo, sem mapear nada (menos com \"Todos os "
                                                   "controles\").")
                status.config(text=f"{name}  ({len(values)} {self.debug_text('eixos')}, "
                                   f"{reader_buttons(read)} {self.debug_text('botões')})\n{note}".strip())
                live.config(text=self.debug_text("Apertados agora: {}").format(
                    " ".join(map(str, sorted(pressed))) or "—") + "\n" +
                    "  ".join(f"{i}:{v:+.2f}" for i, v in enumerate(values)))
                hat_actions = {a for bit, a in ((1, "up"), (2, "right"), (4, "down"), (8, "left")) if hat & bit}
                for action in DINPUT_ACTIONS:
                    index = buttons.get(action)
                    lit = (index is not None and index in pressed) or action in hat_actions
                    if action == "shake" and motion_shaking:
                        lit = True
                    if action in trigger_axes:
                        axis_index = axes[trigger_axes[action]]
                        if not 0 <= axis_index < len(values):
                            pass
                        elif action == "shake":   # lit while the axis swings as the game counts a shake
                            lit = shake_seen.update(values[axis_index]) or lit
                        else:   # a trigger may rest at -1: it lights up past the middle
                            lit = lit or values[axis_index] > 0.2
                    names[("button", action)].config(fg=ACCENT if lit else TEXT)
                for i, index in enumerate(axes[:4]):
                    moved = 0 <= index < len(values) and abs(values[index]) > 0.5
                    names[("axis", i)].config(fg=ACCENT if moved else TEXT)
                capture = state["capture"]
                if capture:
                    if state["base"] is None:
                        state["base"] = (set(pressed), list(values))
                        state["hat"] = hat
                    held, rest = state["base"]
                    if capture[0] == "button" and capture[1] in DINPUT_DPAD and hat and hat != state["hat"]:
                        # The hat: the d-pad direction comes from it again (no button).
                        buttons.pop(capture[1], None)
                        state["capture"] = None
                        save()
                        capture = None
                    state["hat"] = hat
                if capture:
                    if capture[0] == "button":
                        state["base"] = (held & pressed, rest)   # buttons held at the click count once released
                        fresh = sorted(pressed - held)
                        moves = [(abs(v - rest[i]), i) for i, v in enumerate(values) if i < len(rest)]
                        if fresh:
                            for action in [a for a, i in buttons.items() if i == fresh[0]]:
                                del buttons[action]
                            buttons[capture[1]] = fresh[0]
                            if capture[1] in trigger_axes:
                                axes[trigger_axes[capture[1]]] = -1
                            state["capture"] = None
                            save()
                        elif capture[1] in trigger_axes and moves and max(moves)[0] > 0.6:
                            # An analog trigger: its axis, and no button.
                            axes[trigger_axes[capture[1]]] = max(moves)[1]
                            buttons.pop(capture[1], None)
                            state["capture"] = None
                            save()
                    else:
                        moves = [(abs(v - rest[i]), i) for i, v in enumerate(values) if i < len(rest)]
                        if moves and max(moves)[0] > 0.6:
                            axes[capture[1]] = max(moves)[1]
                            state["capture"] = None
                            save()
            state["job"] = window.after(30, tick)

        def reader_buttons(read):
            return PadReader.sdl.SDL_GetNumJoystickButtons(reader.stick) if reader.stick else len(read[3])

        def reset():
            buttons.clear()
            buttons.update(dinput_buttons(""))
            axes[:] = DINPUT_DEFAULT_AXES
            state["capture"] = None
            save()

        def closed(event):
            if event.widget is window:
                if state["job"]:
                    window.after_cancel(state["job"])
                reader.close()

        window.bind("<Destroy>", closed, add="+")
        self.reset_link(window, reset)
        show()
        tick()

    def keys_tab(self, window, tabs):
        """Two keys or mouse buttons per action: click a box, then press it (Esc cancels, Delete clears)."""
        outer, body = self.scroll_area(tabs, self.debug_text("Teclado e mouse"), self.debug_text(
            "Clique numa caixa e pressione a tecla ou o botão do mouse. Esc cancela, Delete limpa.\n"
            "Movimento e câmera aceitam só teclas. Vale na próxima vez que o jogo abrir."))
        bindings = read_controls(read_ini())
        keys_only = {action for _, rows in CONTROLS for action, _, only in rows if only}
        boxes = {}
        capture = []   # [action, slot] while a box waits for its key or button

        def show():
            for (action, slot), box in boxes.items():
                source = bindings[action][slot]
                if source is None:
                    box.config(text="—", fg=MUTED)
                else:
                    kind, name = source
                    box.config(text=self.debug_text(MOUSE_NAMES[name] if kind == "mouse" else key_label(name)), fg=TEXT)

        def assign(source):
            action, slot = capture
            capture.clear()
            if source is not None:   # a key or button does one thing: it leaves the action that had it
                same = (source[0], source[1].lower())
                for sources in bindings.values():
                    sources[:] = [None if s and (s[0], s[1].lower()) == same else s for s in sources]
            bindings[action][slot] = source
            write_ini(dict(zip(("key_map", "mouse_map"), control_maps(bindings))))
            show()

        def press_box(event, action, slot):
            if capture:
                return press_mouse(MOUSE_BUTTONS.get(event.num))
            if event.num == 1:
                capture[:] = [action, slot]
                boxes[action, slot].config(text=self.debug_text("Pressione..."), fg=ACCENT)
                boxes[action, slot].focus_set()
            return "break"

        def press_mouse(name):
            if not capture:
                return None
            if name is not None and capture[0] not in keys_only:
                assign(("mouse", name))
            return "break"

        def press_key(event):
            if not capture:
                return None
            if event.keysym == "Escape":
                capture.clear()
                show()
            elif event.keysym == "Delete":
                assign(None)
            else:
                name = key_from_event(event.keysym, event.keycode)
                if name:
                    assign(("key", name))
            return "break"

        for title, rows in CONTROLS:
            self.group(body, title)
            for action, text, _ in rows:
                row = tk.Frame(body, bg=PANEL)
                row.pack(anchor="w", pady=1)
                tk.Label(row, text=self.debug_text(text), width=32, anchor="w", bg=PANEL, fg=TEXT,
                         font=("Segoe UI", 10)).pack(side="left")
                for slot in range(CONTROL_SLOTS):
                    box = tk.Label(row, width=26, bg=BG, fg=TEXT, font=("Segoe UI", 9), cursor="hand2", pady=2,
                                   highlightthickness=1, highlightbackground="#2c2c2c")
                    box.pack(side="left", padx=(6, 0))
                    box.bind("<ButtonPress>", lambda e, a=action, s=slot: press_box(e, a, s))
                    boxes[action, slot] = box
        window.bind("<KeyPress>", press_key)
        window.bind("<ButtonPress>", lambda e: press_mouse(MOUSE_BUTTONS.get(e.num)))
        window.bind("<MouseWheel>", lambda e: press_mouse("wheel_up" if e.delta > 0 else "wheel_down"))
        walk_toggle, walk_speed, save_walk = self.walk_options(body)

        def reset():
            capture.clear()
            write_ini({"key_map": "", "mouse_map": ""})
            bindings.clear()
            bindings.update(read_controls({}))
            walk_toggle.set(0)
            walk_speed.set(75)
            save_walk()
            show()

        self.reset_link(outer, reset)
        show()
        window.press_key, window.press_box = press_key, press_box   # (tests)

    def walk_options(self, body):
        """The walk key (runtime_pad.c "walk"): held or toggled by each press (walk_toggle), and how far
        the left stick goes while walking (walk_speed). Returns the variables and their save."""
        ini = read_ini()
        try:
            speed = round(float(ini.get("walk_speed", "0.75")) * 100)
        except ValueError:
            speed = 75
        toggle = tk.IntVar(value=1 if ini.get("walk_toggle", "0") == "1" else 0)
        speed = tk.IntVar(value=min(max(speed, 10), 100))
        pending = []

        def save():
            write_ini({"walk_toggle": toggle.get(), "walk_speed": f"{speed.get() / 100:.2f}"})

        def save_later(_=None):   # the slider writes once it rests
            for job in pending:
                self.after_cancel(job)
            pending[:] = [self.after(300, save)]

        self.group(body, "Tecla de andar")
        for value, text in ((0, "Segurar a tecla"), (1, "Alternar ao apertar")):
            tk.Radiobutton(body, text=self.debug_text(text), variable=toggle, value=value, command=save, bg=PANEL,
                           fg=TEXT, selectcolor=BG, activebackground=PANEL, activeforeground=TEXT,
                           font=("Segoe UI", 10), bd=0, highlightthickness=0, anchor="w").pack(anchor="w")
        self.group(body, "Velocidade ao andar (quanto o analógico esquerdo vai)")
        row = tk.Frame(body, bg=PANEL)
        row.pack(anchor="w")
        tk.Scale(row, from_=10, to=100, resolution=5, orient="horizontal", length=420, variable=speed,
                 showvalue=False, command=save_later, bg=PANEL, fg=TEXT, troughcolor=BG, activebackground=ACCENT,
                 highlightthickness=0, bd=0).pack(side="left")
        tk.Label(row, textvariable=speed, width=5, anchor="e", bg=PANEL, fg=TEXT, font=("Segoe UI", 10)).pack(side="left")
        tk.Label(row, text="%", bg=PANEL, fg=MUTED, font=("Segoe UI", 10)).pack(side="left")
        return toggle, speed, save

    def mouse_tab(self, tabs):
        outer, body = self.scroll_area(tabs, self.debug_text("Mouse"), self.debug_text("Vale na próxima vez que o jogo abrir."))
        ini = read_ini()

        def percent(key, default=1.0):
            try:
                return round(float(ini.get(key, str(default))) * 100)
            except ValueError:
                return round(default * 100)

        enabled = tk.BooleanVar(value=ini.get("mouse", "1") != "0")
        invert = tk.BooleanVar(value=ini.get("mouse_invert", "0") == "1")
        invert_x = tk.BooleanVar(value=ini.get("mouse_invert_x", "0") == "1")
        sens, aim = tk.IntVar(value=percent("mouse_sens")), tk.IntVar(value=percent("mouse_aim_sens"))
        scope = tk.IntVar(value=percent("mouse_scope_sens"))
        scope_on = tk.BooleanVar(value=ini.get("mouse_scope_on", "1") != "0")
        push_classic = tk.BooleanVar(value=ini.get("push_steer_classic", "0") == "1")
        pending = []

        def save():
            write_ini({"mouse": int(enabled.get()), "mouse_sens": f"{sens.get() / 100:.2f}",
                       "mouse_aim_sens": f"{aim.get() / 100:.2f}", "mouse_scope_sens": f"{scope.get() / 100:.2f}",
                       "mouse_scope_on": int(scope_on.get()),
                       "mouse_invert": int(invert.get()),
                       "mouse_invert_x": int(invert_x.get()), "push_steer_classic": int(push_classic.get())})

        def save_later(_=None):   # a slider writes once it rests
            for job in pending:
                self.after_cancel(job)
            pending[:] = [self.after(300, save)]

        tk.Frame(body, bg=PANEL, height=6).pack()
        self.option(body, "Usar o mouse", enabled, save)
        for text, variable, bottom, top in (("Sensibilidade do mouse", sens, 10, 500), ("Sensibilidade ao mirar", aim, 10, 500),
                                            ("Sensibilidade com luneta", scope, 10, 200)):
            self.group(body, text)
            row = tk.Frame(body, bg=PANEL)
            row.pack(anchor="w")
            tk.Scale(row, from_=bottom, to=top, resolution=5, orient="horizontal", length=420, variable=variable,
                     showvalue=False, command=save_later, bg=PANEL, fg=TEXT, troughcolor=BG, activebackground=ACCENT,
                     highlightthickness=0, bd=0).pack(side="left")
            tk.Label(row, textvariable=variable, width=5, anchor="e", bg=PANEL, fg=TEXT, font=("Segoe UI", 10)).pack(side="left")
            tk.Label(row, text="%", bg=PANEL, fg=MUTED, font=("Segoe UI", 10)).pack(side="left")
        self.option(body, "Sensibilidade própria com luneta", scope_on, save)
        tk.Label(body, text=self.debug_text("Desligada: a luneta usa a mesma sensibilidade de quando se mira."),
                 bg=PANEL, fg=MUTED, font=("Segoe UI", 9), wraplength=520, justify="left").pack(anchor="w", padx=(22, 0))
        tk.Frame(body, bg=PANEL, height=8).pack()
        self.option(body, "Inverter eixo vertical", invert, save)
        self.option(body, "Inverter eixo horizontal", invert_x, save)
        tk.Frame(body, bg=PANEL, height=8).pack()
        # GitHub #211: off (default) = Part I style free camera while pushing (src/runtime_mouselook.c).
        self.option(body, "Direção antiga de pallets e lixeiras", push_classic, save)
        tk.Label(body, text=self.debug_text("Ligada: ao empurrar, o mouse vira o objeto e a câmera o segue (como antes). "
                                            "Desligada: a câmera fica livre e o objeto vira para onde ela olha, como no Part I."),
                 bg=PANEL, fg=MUTED, font=("Segoe UI", 9), wraplength=520, justify="left").pack(anchor="w", padx=(22, 0))
        tk.Frame(body, bg=PANEL, height=8).pack()
        self.option(body, "Assistência de mira", self.aim_assist, self.save_aim_assist)
        tk.Label(body, text=self.debug_text("Desligada: o jogo não ajuda a mira a seguir os inimigos. "
                                            "Vale na próxima vez que o jogo abrir."),
                 bg=PANEL, fg=MUTED, font=("Segoe UI", 9), wraplength=520, justify="left").pack(anchor="w", padx=(22, 0))

        def reset():
            enabled.set(True)
            invert.set(False)
            invert_x.set(False)
            push_classic.set(False)
            sens.set(100)
            aim.set(100)
            scope.set(100)
            scope_on.set(True)
            save()

        self.reset_link(outer, reset)

    def save_post_effects(self):
        """Only this key: the game writes the file too (PC SETTINGS), so the launcher's other
        saves leave it alone."""
        write_ini({"post_effects_off": ",".join(n for n in POST_EFFECTS if n in self.post_off) or "none"})
        self.save()

    def open_post_effects(self):
        """The post-processing effects, one switch each (ticked: the game draws it)."""
        if self.post_window is not None and self.post_window.winfo_exists():
            self.post_window.lift()
            return
        self.post_window = window = tk.Toplevel(self, bg=BG)
        window.title(self.t("post_effects").rstrip("."))
        window.resizable(False, False)
        column = ScrollView(window, BG)
        body = column.body
        # The game may have changed them (PC SETTINGS) since the launcher started.
        self.post_off = post_effects_off(read_ini(), self.switches())
        tk.Label(body, text=self.t("post_note"), bg=BG, fg=MUTED, font=("Segoe UI", 9), justify="left",
                 wraplength=420).grid(row=0, column=0, sticky="w", padx=16, pady=(14, 6))
        window.switches = {}
        for row, name in enumerate(POST_EFFECTS, start=1):
            variable = tk.BooleanVar(value=name not in self.post_off)

            def changed(name=name, variable=variable):
                if variable.get():
                    self.post_off.discard(name)
                else:
                    self.post_off.add(name)
                self.save_post_effects()

            tk.Checkbutton(body, text=self.t("post_" + name), variable=variable, command=changed, bg=BG, fg=TEXT,
                           selectcolor=PANEL, activebackground=BG, activeforeground=TEXT, font=("Segoe UI", 10), bd=0,
                           highlightthickness=0, anchor="w").grid(row=row, column=0, sticky="w", padx=16)
            window.switches[name] = variable    # (tests)
        tk.Frame(body, bg=BG, height=12).grid(row=len(POST_EFFECTS) + 1, column=0)
        self.fit_window(window, column)

    def open_light_options(self):
        """The PS4 Pro's shadows, the camera-ray volumetric light and the extra shadows, each with
        what it does (the main screen's info texts) under it."""
        if self.light_window is not None and self.light_window.winfo_exists():
            self.light_window.lift()
            return
        self.light_window = window = tk.Toplevel(self, bg=BG)
        window.title(self.t("light_options").rstrip("."))
        window.resizable(False, False)
        column = ScrollView(window, BG)
        body = column.body
        tk.Label(body, text=self.t("light_note"), bg=BG, fg=MUTED, font=("Segoe UI", 9), justify="left",
                 wraplength=460).grid(row=0, column=0, sticky="w", padx=16, pady=(14, 6))
        infos = INFO_TEXT.get(self.language, INFO_TEXT["en"])
        variables = {"pro_shadows": self.pro_shadows, "volumetric_rays": self.volumetric_rays,
                     "extra_shadows": self.extra_shadows}
        for index, name in enumerate(LIGHT_OPTIONS):
            tk.Checkbutton(body, text=self.t(name), variable=variables[name], command=self.save, bg=BG, fg=TEXT,
                           selectcolor=PANEL, activebackground=BG, activeforeground=TEXT, font=("Segoe UI", 10), bd=0,
                           highlightthickness=0, anchor="w").grid(row=1 + 2 * index, column=0, sticky="w", padx=16,
                                                                  pady=(6, 0))
            tk.Label(body, text=infos.get(name) or INFO_TEXT["en"].get(name, ""), bg=BG, fg=MUTED,
                     font=("Segoe UI", 9), justify="left", wraplength=460).grid(row=2 + 2 * index, column=0,
                                                                                sticky="w", padx=(40, 16))
        window.switches = variables    # (tests)
        tk.Frame(body, bg=BG, height=12).grid(row=2 + 2 * len(LIGHT_OPTIONS), column=0)
        self.fit_window(window, column)

    def open_folders(self):
        if self.folders_window is not None and self.folders_window.winfo_exists():
            self.folders_window.lift()
            return
        self.folders_window = window = tk.Toplevel(self, bg=BG)
        window.title(self.t("folders"))
        window.resizable(False, False)
        column = ScrollView(window, BG)
        body = column.body
        body.columnconfigure(0, weight=1)
        for row, (key, (text, default)) in enumerate(FOLDERS.items()):
            self.folder_row(window, body, row, key, text, default)
        tk.Label(body, text=self.t("folders_note"), bg=BG, fg=MUTED, font=("Segoe UI", 9), justify="left",
                 wraplength=640).grid(row=len(FOLDERS), column=0, columnspan=3, sticky="w", padx=16, pady=(4, 14))
        self.fit_window(window, column)

    def change_game(self, folder):
        """The game folder the unpacking made."""
        self.folders["game"] = folder
        self.save()
        self.art = load_art(*self.view, game_folder(self.folders))
        self.set_icon()
        self.build()

    def folder_row(self, window, body, row, key, text, default):
        area = tk.Frame(body, bg=BG)
        area.grid(row=row, column=0, sticky="ew", padx=16, pady=(12, 4))
        area.columnconfigure(0, weight=1)
        tk.Label(area, text=text and self.t(text), bg=BG, fg=ACCENT, font=("Segoe UI Semibold", 9)).grid(row=0, column=0, sticky="w")
        shown = tk.StringVar(value=self.folders.get(key) or str(default))
        tk.Entry(area, textvariable=shown, state="readonly", readonlybackground=PANEL, fg=TEXT, bd=0, width=70,
                 font=("Segoe UI", 10)).grid(row=1, column=0, sticky="ew", ipady=4)
        error = tk.Label(area, bg=BG, fg=ERROR, font=("Segoe UI", 9), justify="left", wraplength=560)
        error.grid(row=2, column=0, sticky="w")

        def change(value):
            if key == "game" and value and not (Path(value) / "eboot.bin").is_file():
                error.config(text=self.t("no_eboot"), fg=ERROR)
                return
            error.config(text="", fg=ERROR)
            if value:
                self.folders[key] = value
            else:
                self.folders.pop(key, None)
            shown.set(value or str(default))
            self.save()
            if key == "game":
                self.art = load_art(*self.view, game_folder(self.folders))
                self.set_icon()
                self.build()
            if key == "game" and getattr(window, "game_status", None):
                window.game_status()

        if key == "game":
            status = tk.Label(area, font=("Segoe UI Semibold", 9), bg=BG, justify="left", wraplength=560)
            status.grid(row=3, column=0, columnspan=3, sticky="w", pady=(2, 0))

            def game_status():
                """Green when the game's executable is 1.11's or update 1.11 sits next to it, else red."""
                found = game_has_update(self.folders)
                status.config(text=self.t("game_update_found" if found else "game_update_missing"),
                              fg=OK if found else ERROR)

            window.game_status = game_status
            game_status()

        def browse():
            chosen = filedialog.askdirectory(parent=window, initialdir=shown.get())
            if chosen:
                change(str(Path(chosen)))

        def clear():
            if game_running():
                error.config(text=self.t("clear_running"), fg=ERROR)
                return
            entries = cache_entries(shown.get())
            if not entries:
                error.config(text=self.t("clear_empty"), fg=MUTED)
                return
            if not messagebox.askyesno(self.t("cache_folder"), self.t("clear_confirm"), parent=window):
                return
            ok = recycle(entries)
            error.config(text=self.t("clear_done" if ok else "clear_failed"), fg=MUTED if ok else ERROR)

        buttons = [(self.t("browse"), browse), (self.t("default_folder"), lambda: change(""))]
        if key == "game" and sys.platform == "win32":   # PkgTool is a Windows program

            def unpack():
                window.destroy()   # its game folder is the one chosen before
                self.unpack_pkgs(self.change_game)
            buttons.insert(0, (self.t("unpack") + "…", unpack))
        if key == "cache":
            buttons.append((self.t("clear_cache"), clear))
        for column, (label, command) in enumerate(buttons):
            tk.Button(area, text=label, command=command, bg=PANEL, fg=TEXT, bd=0, cursor="hand2", activebackground="#222",
                      activeforeground=ACCENT, font=("Segoe UI", 9), padx=10).grid(row=1, column=column + 1, padx=(6, 0), ipady=2)
        area.change = change    # (tests)


OWN = frozenset(globals())


def launcher(shared):
    """The old look's window class, over tlou_launcher.pyw's names (its globals(): the file is run, not
    imported, so they cannot be imported from here)."""
    globals().update({name: value for name, value in shared.items() if name not in OWN and name != "OWN"
                      and name != "launcher" and not name.startswith("__")})
    # The messages and the unpacking window are the new look's (GameReports), in its dark theme.
    for name, value in vars(shared["GameReports"]).items():
        if not name.startswith("__"):
            setattr(Launcher, name, value)
    Launcher.current_theme, Launcher.reduced_motion = shared["THEMES"]["dark"], False
    Launcher._active_tooltip, Launcher.set_active_tooltip = None, shared["Launcher"].set_active_tooltip
    return Launcher
