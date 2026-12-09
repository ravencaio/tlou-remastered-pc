"""The player data's root folder (the GOW3_DATA_DIR environment variable).

The player data (the run logs and the boot preparation in tlou/, the game's settings
tlou.ini, the launcher's launcher.json, the saves and the shader cache in tlou-user/)
lives in analysis/ in a repository checkout or an extracted package. Inside an AppImage
the package's own folder is read-only, so the AppImage's AppRun exports
GOW3_DATA_DIR (~/.local/share/tlou-remastered, or the player's own choice) and
everything follows it; the variable also relocates the data outside an AppImage (a
shared data folder, tests). The layout under the root is the same in every case:
  tlou/        the run logs, the boot preparation and the recordings (analysis/tlou)
  tlou-user/   tlou.ini, launcher.json, the saves and the shader cache (analysis/tlou-user)
RecompLauncher passes its own data folder for the game ({install}/recompdata) as
RECOMPLAUNCHER_DATA, which it moves, backs up and keeps through updates: without GOW3_DATA_DIR,
that one is used.
"""
import os
from pathlib import Path

DATA_DIR_ENV = "GOW3_DATA_DIR"
RECOMPLAUNCHER_DATA_ENV = "RECOMPLAUNCHER_DATA"


def data_root(top):
    """The data root for a checkout or package whose top folder is `top`."""
    override = os.environ.get(DATA_DIR_ENV) or os.environ.get(RECOMPLAUNCHER_DATA_ENV)
    if override:
        return Path(override).expanduser()
    return top / "analysis"


def release_text(top):
    """The port release in use: the package's VERSION ("0.6.5"); in a source tree, tools/VERSION
    with "-dev" and the checked-out commit ("0.6.5-dev f96a600"), or None when neither is found."""
    try:
        return (top / "VERSION").read_text(encoding="ascii").strip() or None
    except (OSError, UnicodeDecodeError):
        pass
    try:
        version = (top / "tools" / "VERSION").read_text(encoding="ascii").strip()
    except (OSError, UnicodeDecodeError):
        return None
    try:   # .git/HEAD read directly: no git process (pythonw would flash a console window)
        head = (top / ".git" / "HEAD").read_text(encoding="ascii").strip()
        if head.startswith("ref: "):
            ref = head[5:]
            ref_file = top / ".git" / ref
            if ref_file.is_file():
                head = ref_file.read_text(encoding="ascii").strip()
            else:
                packed = (top / ".git" / "packed-refs").read_text(encoding="ascii")
                head = next(line.split()[0] for line in packed.splitlines() if line.endswith(" " + ref))
        return f"{version}-dev {head[:7]}"
    except (OSError, UnicodeDecodeError, StopIteration, IndexError):
        return f"{version}-dev"
