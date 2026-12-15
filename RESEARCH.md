# Research

Purpose: dated evidence behind UI architecture and design decisions for the launcher. Read when: revisiting launcher UI toolkit, layout, controls, or visual system.
Last verified: 2026-12-15.

## Launcher UI Architecture and Visual References (2026-12-15)

**Brief:** Redesign the user-facing GUI in `launcher/tlou_launcher.pyw` under packaging constraints (`tools/package_windows.sh`, `tools/package_linux.sh`, `tools/copy_python.py`): zero external UI dependencies beyond Python 3.10+ stdlib Tkinter (`tkinter`, `ttk`) and optional Pillow (`PIL`), cross-platform Windows and Linux (including Steam Deck) support, 9 UI languages, and no bundled game assets.

**Scope:** Opened repository packaging scripts and test suite (`tools/copy_python.py`, `tools/package_windows.sh`, `tools/package_linux.sh`, `gow3_pc/tests/test_launcher_update.py`), plus web research on shipping PC port and game launchers (`RecompLauncher`, `Zelda 64: Recompiled`, `Prism Launcher`, `Ship of Harkinian`) and accessible custom Tkinter canvas widgets, searched 2026-12-15.

**Findings:**
- Packaging constraint (`tools/copy_python.py:11-13`): only `PIL` from `site-packages` plus Python stdlib `DLLs`/`tcl`/`Lib` are bundled into release archives. Adding Qt, CustomTkinter, or webview/Electron would break the zero-install packaging pipeline and `launcher/updater.py:36-43` file checks.
- RecompLauncher (`recomplauncher.com`, checked 2026-12-15): uses persistent sidebar/tab navigation, clear dump/ROM setup validation, visible update status, and responsive scaling for handhelds (Steam Deck). Multi-game catalog chrome is unnecessary for a single-title launcher.
- Zelda 64: Recompiled (`github.com/Zelda64Recomp/Zelda64Recomp`, checked 2026-12-15): pairs immediate binary validation with a clear primary Play action and categorized Graphics/Controls/Enhancements tabs, though it lacks a light mode and focus-triggered keyboard tooltips.
- Prism Launcher (`prismlauncher.org`, checked 2026-12-15): demonstrates dense, transparent settings organized by category tabs with light/dark theme tokens and non-destructive defaults reset, while avoiding buried toggles.
- Ship of Harkinian (`shipofharkinian.com`, checked 2026-12-15): separates console-authentic defaults from optional visual enhancements with clear controller input previews, though its default ImGui chrome lacks keyboard focus tooltips and contrast consistency.
- Tkinter accessibility pattern (searched 2026-12-15): standard `ttk` `clam` widgets expose jagged borders and lack hover/focus tooltips or smooth state transitions, whereas custom `tk.Canvas` + `tk.Frame` controls support `takefocus=True`, drawn `:focus-visible` rings, `Space`/`Return` activation, 180ms `after()` eased transitions, and `<Enter>`/`<FocusIn>`/`<Escape>` tooltips without extra packages.

**Decision:** Borrow the unified categorized workspace, clear readiness status, and persistent launch footer from RecompLauncher, Prism Launcher, Zelda 64: Recompiled, and Ship of Harkinian, and build a cohesive custom Tkinter Canvas/Frame control system (`SwitchControl`, `SelectControl`, `SliderControl`, `SegmentedControl`, `TabBar`, `VectorButton`, `HoverFocusTooltip`, `CustomDialog`) inside `launcher/tlou_launcher.pyw`. Rejected migrating to PySide6/Qt or an embedded browser UI because `tools/copy_python.py` and `launcher/updater.py` explicitly lock the runtime to stdlib Tkinter and optional Pillow.

**Sources:**
- Repository manifests: `tools/copy_python.py`, `tools/package_windows.sh`, `tools/package_linux.sh`, `launcher/updater.py`, `recomplauncher.json`.
- Product references: RecompLauncher (`recomplauncher.com`), Zelda 64: Recompiled (`github.com/Zelda64Recomp/Zelda64Recomp`), Prism Launcher (`prismlauncher.org`), Ship of Harkinian (`shipofharkinian.com`).
