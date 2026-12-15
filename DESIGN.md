# Design

Purpose: how the launcher UI looks, scales, navigates, and behaves. Read when: changing any user-facing UI in `launcher/tlou_launcher.pyw`.
Last verified: 2026-12-15.

## Tokens

Palette lives exclusively in `THEMES` inside `launcher/tlou_launcher.pyw` (no raw hex values outside `THEMES`).

| Role | Dark | Light | Contrast Target |
| --- | --- | --- | --- |
| `bg` | `#0c0d0c` | `#f3f0e8` | Window canvas background |
| `surface` | `#161816` | `#fcfbf8` | Elevated card and modal surface |
| `surface_alt` | `#202320` | `#e7e2d6` | Interactive control fill and hover surface |
| `border` | `#3a3f3a` | `#9c9689` | Control outlines and section dividers |
| `text` | `#edeae2` | `#191a18` | Primary text (14.4:1+ on `surface`) |
| `muted` | `#a3a298` | `#595850` | Secondary metadata (5.6:1+ on `surface_alt`) |
| `accent` | `#d49234` | `#985708` | Primary CTA, active nav, focus rings (5.8:1+ button text) |
| `accent_hot` | `#eab056` | `#7d4604` | Hover and pressed accent state |
| `danger` | `#ea7665` | `#b82e1f` | Errors, missing game/update alerts (5.4:1+) |
| `success` | `#74c978` | `#1f6e33` | Verified game and update readiness (5.6:1+) |

- Typography: single sans-serif family (`Segoe UI` on Windows, `DejaVu Sans` fallback on Linux) with four sizes (`22pt` display title, `14pt` section/modal heading, `11pt` body/control label, `10pt` metadata/shortcut badge) plus monospace (`Consolas` / `DejaVu Sans Mono` `10pt`) for live controller axis telemetry only.
- Spacing scale: `4px`, `8px`, `12px`, `16px`, `24px`. Interactive rows maintain at least `40px` height with `8px` spacing between adjacent controls.
- Breakpoints (resizable window, min `360x560`, default `1160x800`):
  - Compact (`< 720px`, tested at `375x812`): single-column scrollable layout, stacked header actions, full-width primary button in sticky footer.
  - Medium (`720px..999px`, tested at `768x1024`): single-column padded layout (`max-width: 680px`), 2-up sub-cards where wide enough, full sticky footer bar.
  - Wide (`>= 1000px`, tested at `1440x900`): two-column workspace with scrollable settings on the left and live Readiness + Artwork + Quick Summary card on the right.

## Components

Built directly on Tkinter `tk.Canvas` and `tk.Frame` with full keyboard support (`takefocus=True`, `2px` `accent` focus ring) and 180ms eased transitions:

- `VectorButton`: primary (`accent`), secondary (`surface_alt`), ghost, and danger variants with optional leading 16px vector icon and trailing keyboard shortcut badge.
- `SwitchControl`: 44x24px pill toggle with smooth thumb interpolation, `Space`/`Return` activation, and full-row clickable label.
- `SelectControl`: custom dropdown button + `Escape`-dismissible themed `Toplevel` listbox supporting `Up`/`Down`/`Home`/`End`/`Enter` selection.
- `SliderControl`: canvas track + active fill + circular thumb supporting mouse drag and `Left`/`Right`/`Home`/`End` keyboard steps.
- `SegmentedControl`: horizontal pill group with `Left`/`Right` arrow key roving focus.
- `TabBar`: in-window view switcher (`Video & Display`, `Game & Shaders`, `Controls`, `Folders`, `Diagnostics`) with active indicator bar, icons, and `Left`/`Right` arrow navigation.
- `HoverFocusTooltip`: custom `Toplevel` tooltip triggered on mouse `<Enter>` and keyboard `<FocusIn>`, hoverable, dismissed on `<Leave>`/`<FocusOut>`/`<Escape>`, showing Title Case Name, Action Description, and Shortcut Badge.
- `CustomDialog`: focus-trapped modal dialog replacing native `messagebox`, with `Escape` cancel, `Enter` confirm, and focus restoration to trigger widget.
- `PadView`: interactive DualShock 4 vector canvas using `THEMES` tokens for idle/lit states, trigger bars, stick travel, and shake animation.

## Patterns

- **Icons:** one cohesive 1.6px-stroke geometric vector icon set drawn via `draw_icon()` across navigation tabs, buttons, cards, status alerts, and info triggers. No emoji or mixed packs.
- **Navigation and Hierarchy:** Level 1 is the Brand Header + active Page Title + sticky Launch Game primary CTA (`Ctrl+P`). Level 2 is section headings, key video/gameplay controls, and readiness status. Level 3 is inline descriptions, shortcut badges, and diagnostic actions. Sub-tasks (`Post-Processing Effects`, `Graphics Enhancements`, `DirectInput Remap`, `Keyboard Shortcuts`) display breadcrumbs (`Section / Sub-View`) and restore focus when closed.
- **Motion:** 180ms eased color and position interpolation via `after(16, ...)`, disabled immediately when `Reduced Motion` is active.
- **Copy:** strict Title Case for all English user-facing strings (headings, tabs, buttons, labels, tooltips, badges, errors, empty states), typographic quotes/apostrophes, real ellipsis `…` only on actions that open another step, and zero exclamation marks or all-caps words beyond official acronyms (`PC`, `PS4`, `FPS`, `GPU`, `VRAM`, `FSR`, `DLSS`, `XeSS`, `TAA`, `VSync`, `LUT`).
- **Signature Idea:** an integrated Readiness and Input Stage that keeps game/update verification, current video profile, and dump artwork visible beside settings on wide screens and in a clean collapsible status strip on narrow viewports, paired with the live DualShock 4 visualizer.

## Decisions

- Custom Tkinter Canvas/Frame component system over `ttk.clam` or third-party GUI libraries: preserves zero-install packaging (`tools/copy_python.py`) while eliminating unstyled borders, native `messagebox` dialogs, and keyboard dead ends (see `RESEARCH.md#launcher-ui-architecture-and-visual-references-2026-12-15`).
- Unified single-window tabbed workspace with modal/breadcrumb sub-views over multiple detached `Toplevel` windows: prevents off-screen clipping on 768px/Steam Deck screens and keeps the Launch CTA and status anchored across every screen.
- Persistent `theme` (`dark` | `light`) and `reduced_motion` keys in `launcher.json`: allows instant theme switching (`Ctrl+T`) and motion sensitivity support without touching `tlou.ini`.
