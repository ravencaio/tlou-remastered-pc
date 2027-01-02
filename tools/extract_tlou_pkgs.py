"""Unpacks the player's own PKGs of The Last of Us Remastered into the folders the port reads.

Takes a folder with the game's PKG (a repack with the update merged in works too) and, when there
are any, the update's and the DLCs' PKGs. The port ships no game files: this only unpacks files the
player supplies, with PkgTool (tools/install_update.py, tools/pkgtool). In the
launcher it is Folders > "Unpack PKG files" (launcher/tlou_launcher.pyw). By hand:

    python tools/extract_tlou_pkgs.py <folder with PKGs> <output folder> [--english-only]
    python tools/extract_tlou_pkgs.py <folder with PKGs> <output folder> --dry-run
    python tools/extract_tlou_pkgs.py <folder with PKGs> <output folder> --verify-only

Output:
    <output>/<title id>/uroot           the game: the folder to choose in the launcher
    <output>/<title id>-patch/uroot     the update, when it is a PKG of its own
    <output>/DLC_extracted/<PKG name>   the DLCs
"""
from __future__ import annotations

import argparse
import re
import shutil
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Dict, List, Optional, Tuple

from install_update import UpdateError, entries, extract_pkg, run_tool, sfo_values

# Unencrypted PKG metadata entries mapped to paths under uroot/sce_sys/.
BASE_METADATA: Dict[str, str] = {
    "PARAM_SFO": "param.sfo",
    "PLAYGO_CHUNK_DAT": "playgo-chunk.dat",
    "PLAYGO_CHUNK_SHA": "playgo-chunk.sha",
    "PLAYGO_MANIFEST_XML": "playgo-manifest.xml",
    "PRONUNCIATION_XML": "pronunciation.xml",
    "PRONUNCIATION_SIG": "pronunciation.sig",
    "SHAREPARAM_JSON": "shareparam.json",
    "ICON0_PNG": "icon0.png",
    "ICON0_DDS": "icon0.dds",
    "PIC0_PNG": "pic0.png",
    "PIC0_DDS": "pic0.dds",
    "PIC1_PNG": "pic1.png",
    "PIC1_DDS": "pic1.dds",
    "SND0_AT9": "snd0.at9",
    "CHANGEINFO__CHANGEINFO_XML": "changeinfo/changeinfo.xml",
    "TROPHY__TROPHY00_TRP": "trophy/trophy00.trp",
}

DLC_METADATA: Dict[str, str] = {
    "PARAM_SFO": "param.sfo",
    "ICON0_PNG": "icon0.png",
}

# Locale-specific PKG entry names (e.g. ICON0_08_PNG, CHANGEINFO__CHANGEINFO_08_XML).
LOCALE_ENTRY_RE = re.compile(r"^(ICON0|PIC0|PIC1)_(\d{2})_(PNG|DDS)$|^CHANGEINFO__CHANGEINFO_(\d{2})_XML$")
LOCALE_FILE_RE = re.compile(r"^(?:icon0|pic0|pic1)_\d{2}\.(?:png|dds)$|^changeinfo_\d{2}\.xml$", re.IGNORECASE)

REQUIRED_BASE_FILES = ("eboot.bin", "sce_sys/param.sfo", "data.psarc", "build")
REQUIRED_UPDATE_FILES = ("eboot.bin", "sce_sys/param.sfo", "patch.psarc")

MAGIC_CHECKS: Dict[str, bytes] = {
    "eboot.bin": b"\x4f\x15\x3d\x1d",
    "data.psarc": b"PSAR",
    "patch.psarc": b"PSAR",
    "build/ps4/main/bin.psarc": b"PSAR",
    "sce_sys/param.sfo": b"\x00PSF",
}


@dataclass
class PkgInfo:
    """Classified metadata for a single PS4 PKG file."""

    path: Path
    category: str
    title_id: str
    version: str
    content_id: str
    entries: Dict[str, Tuple[str, int, bool]]


def inspect_pkg(pkg: Path) -> PkgInfo:
    """Inspect a PKG's entries and PARAM_SFO metadata."""
    listing = entries(pkg)
    if "PARAM_SFO" not in listing:
        raise UpdateError(f"Not a valid PS4 package (missing PARAM_SFO): {pkg}.")

    index, _, encrypted = listing["PARAM_SFO"]
    if encrypted:
        raise UpdateError(f"PKG is encrypted (retail store PKG). Supply a decrypted fake PKG: {pkg}.")

    with tempfile.TemporaryDirectory() as tmp_dir:
        sfo_path = Path(tmp_dir) / "param.sfo"
        run_tool("pkg_extractentry", pkg, index, sfo_path)
        sfo = sfo_values(sfo_path)

    return PkgInfo(
        path=pkg.resolve(),
        category=str(sfo.get("CATEGORY", "")).lower(),
        title_id=str(sfo.get("TITLE_ID", pkg.stem)).strip(),
        version=str(sfo.get("VERSION", "?")).strip(),
        content_id=str(sfo.get("CONTENT_ID", "")).strip(),
        entries=listing,
    )


def discover_pkgs(input_dir: Path) -> List[Path]:
    """Find all .pkg files recursively under input_dir in deterministic order."""
    if not input_dir.is_dir():
        raise UpdateError(f"Input directory does not exist: {input_dir}.")
    return sorted(p.resolve() for p in input_dir.rglob("*.pkg") if p.is_file())


def check_free_space(target_parent: Path, pkg_size: int, multiplier: float = 1.45) -> None:
    """Ensure the destination drive has enough space before extraction."""
    target_parent.mkdir(parents=True, exist_ok=True)
    needed = int(pkg_size * multiplier) + (1 << 30)
    free = shutil.disk_usage(target_parent).free
    if free < needed:
        raise UpdateError(
            f"Not enough free disk space on {target_parent}: "
            f"{needed / 2**30:.1f} GB needed, {free / 2**30:.1f} GB free."
        )


def extract_metadata_entries(
    info: PkgInfo,
    sce_sys_dir: Path,
    english_only: bool,
    is_dlc: bool = False,
) -> int:
    """Extract unencrypted metadata entries into sce_sys_dir and return the count extracted."""
    extracted = 0
    mapping = DLC_METADATA if is_dlc else BASE_METADATA
    for entry_name, rel_path in mapping.items():
        if entry_name not in info.entries:
            continue
        index, _, encrypted = info.entries[entry_name]
        if encrypted:
            continue
        dest = sce_sys_dir / rel_path
        dest.parent.mkdir(parents=True, exist_ok=True)
        run_tool("pkg_extractentry", info.path, index, dest)
        extracted += 1

    if is_dlc or english_only:
        return extracted

    for entry_name, (index, _, encrypted) in info.entries.items():
        if encrypted:
            continue
        match = LOCALE_ENTRY_RE.match(entry_name)
        if not match:
            continue
        if match.group(4):
            rel_path = f"changeinfo/changeinfo_{match.group(4)}.xml"
        else:
            rel_path = f"{match.group(1).lower()}_{match.group(2)}.{match.group(3).lower()}"
        dest = sce_sys_dir / rel_path
        dest.parent.mkdir(parents=True, exist_ok=True)
        run_tool("pkg_extractentry", info.path, index, dest)
        extracted += 1

    return extracted


def remove_non_english_files(uroot: Path) -> Tuple[List[Path], int]:
    """Delete non-English speech dubs and locale-suffixed sce_sys metadata duplicates."""
    removed: List[Path] = []
    freed_bytes = 0

    speech_dir = uroot / "build" / "ps4" / "main" / "sound1" / "streams" / "speech"
    if speech_dir.is_dir():
        for item in sorted(speech_dir.iterdir()):
            if not item.is_file():
                continue
            name_lower = item.name.lower()
            if name_lower.endswith(("-sp.psarc", "-mp.psarc")) and not name_lower.startswith("english-"):
                freed_bytes += item.stat().st_size
                item.unlink()
                removed.append(item)

    sce_sys_dir = uroot / "sce_sys"
    if sce_sys_dir.is_dir():
        for item in sorted(sce_sys_dir.rglob("*")):
            if not item.is_file():
                continue
            if LOCALE_FILE_RE.match(item.name):
                freed_bytes += item.stat().st_size
                item.unlink()
                removed.append(item)

    return removed, freed_bytes


def extract_game_or_update(
    info: PkgInfo,
    output_dir: Path,
    passcode: Optional[str],
    english_only: bool,
    is_update: bool,
    log: Callable[[str], None] = print,
) -> Path:
    """Extract a base/repack or update PKG atomically into output_dir."""
    folder_name = f"{info.title_id}-patch" if is_update else info.title_id
    target = output_dir / folder_name
    partial = output_dir / f"{folder_name}.partial"

    if target.exists() and (target / "uroot" / "eboot.bin").is_file():
        log(f"Skipping existing {'update' if is_update else 'game'} folder: {target}.")
        return target / "uroot"
    if target.exists() and (not target.is_dir() or any(target.iterdir())):   # the player's: never replaced
        raise UpdateError(f"{target} already exists with other files. Choose another destination, or move that folder.")

    multiplier = 2.3 if is_update else 1.45
    check_free_space(output_dir, info.path.stat().st_size, multiplier=multiplier)
    shutil.rmtree(partial, ignore_errors=True)
    partial.mkdir(parents=True, exist_ok=True)

    try:
        label = "update" if is_update else "game"
        log(f"Extracting {label} {info.title_id} (version {info.version}) from {info.path.name}.")
        extract_pkg(info.path, partial, passcode)

        uroot = partial / "uroot"
        if not uroot.is_dir():
            raise UpdateError(f"The PKG contained no uroot directory: {info.path.name}.")

        log(f"Extracting sce_sys metadata for {info.title_id}.")
        count = extract_metadata_entries(info, uroot / "sce_sys", english_only=english_only)
        log(f"Extracted {count} metadata entries into {uroot / 'sce_sys'}.")

        if english_only:
            removed, freed = remove_non_english_files(uroot)
            if removed:
                log(f"Removed {len(removed)} non-English files ({freed / 2**20:.2f} MB freed).")

        required = REQUIRED_UPDATE_FILES if is_update else REQUIRED_BASE_FILES
        missing = [name for name in required if not (uroot / name).exists()]
        if missing:
            raise UpdateError(f"Extracted {label} is missing required files: {', '.join(missing)}.")

        if target.exists():   # empty
            target.rmdir()
        partial.rename(target)
        log(f"Completed extraction to {target / 'uroot'}.")
        return target / "uroot"
    except BaseException:
        shutil.rmtree(partial, ignore_errors=True)
        raise


def extract_dlc(
    info: PkgInfo,
    output_dir: Path,
    passcode: Optional[str],
    log: Callable[[str], None] = print,
) -> Path:
    """Extract a DLC PKG (metadata and any PFS payload) into output_dir/DLC_extracted/."""
    dlc_root = output_dir / "DLC_extracted" / info.path.stem
    sce_sys_dir = dlc_root / "sce_sys"
    sce_sys_dir.mkdir(parents=True, exist_ok=True)

    extract_metadata_entries(info, sce_sys_dir, english_only=True, is_dlc=True)
    extract_pkg(info.path, dlc_root, passcode)
    log(f"Extracted DLC {info.path.stem} ({info.content_id}).")
    return dlc_root


def verify_uroot(uroot: Path, is_update: bool = False) -> List[str]:
    """Verify required files and header magic bytes inside an extracted uroot folder."""
    problems: List[str] = []
    required = REQUIRED_UPDATE_FILES if is_update else REQUIRED_BASE_FILES
    for rel in required:
        if not (uroot / rel).exists():
            problems.append(f"Missing required path: {rel}.")

    for rel, expected_magic in MAGIC_CHECKS.items():
        path = uroot / rel
        if not path.is_file():
            continue
        with path.open("rb") as handle:
            actual = handle.read(len(expected_magic))
        if actual != expected_magic:
            problems.append(f"Invalid magic header in {rel}: expected {expected_magic!r}, got {actual!r}.")

    return problems


def inspect_folder(input_dir: Path) -> Dict[str, List[PkgInfo]]:
    """The PKGs under input_dir by PARAM_SFO category: gd (game), gp (update), ac (DLC)."""
    found: Dict[str, List[PkgInfo]] = {"gd": [], "gp": [], "ac": []}
    for pkg in discover_pkgs(input_dir):
        info = inspect_pkg(pkg)
        found.setdefault(info.category, []).append(info)
    return found


def unpack(
    found: Dict[str, List[PkgInfo]],
    output_dir: Path,
    passcode: Optional[str] = None,
    english_only: bool = False,
    skip_dlc: bool = False,
    log: Callable[[str], None] = print,
) -> List[Path]:
    """Extract and verify everything inspect_folder found; the uroot folders, the game's first."""
    output_dir.mkdir(parents=True, exist_ok=True)
    roots = []
    for category in ("gd", "gp"):
        is_update = category == "gp"
        for item in found[category]:
            uroot = extract_game_or_update(item, output_dir, passcode, english_only, is_update, log)
            problems = verify_uroot(uroot, is_update)
            if problems:
                raise UpdateError(f"Verification failed for {uroot}: " + " ".join(problems))
            roots.append(uroot)
    for item in [] if skip_dlc else found["ac"]:
        extract_dlc(item, output_dir, passcode, log)
    return roots


def build_parser() -> argparse.ArgumentParser:
    """Build the command-line argument parser."""
    parser = argparse.ArgumentParser(
        description="Extracts The Last of Us Remastered PS4 PKGs (game, updates, DLCs) for tlou-remastered-pc.",
    )
    parser.add_argument("input_dir", type=Path, help="Directory containing PS4 .pkg files.")
    parser.add_argument("output_dir", type=Path, help="Destination directory for extracted folders.")
    parser.add_argument(
        "--passcode",
        help="32-character passcode of the PKGs (default: PkgTool's own way, then 32 zeros).",
    )
    parser.add_argument(
        "--english-only",
        action="store_true",
        help="Keep only English speech dubs and skip/remove non-English locale metadata duplicates.",
    )
    parser.add_argument(
        "--skip-dlc",
        action="store_true",
        help="Skip extracting DLC (CATEGORY=ac) packages.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Inspect and classify PKGs without extracting or deleting files.",
    )
    parser.add_argument(
        "--verify-only",
        action="store_true",
        help="Verify already-extracted folders in output_dir without extracting PKGs.",
    )
    return parser


def main(argv: Optional[List[str]] = None) -> int:
    """Run the extraction and verification workflow."""
    args = build_parser().parse_args(argv)
    input_dir = args.input_dir.resolve()
    output_dir = args.output_dir.resolve()

    try:
        found = inspect_folder(input_dir)
        if not any(found.values()):
            raise UpdateError(f"No .pkg files found under {input_dir}.")

        games, updates, dlcs = found["gd"], found["gp"], found["ac"]
        others = [item for category, items in found.items() if category not in ("gd", "gp", "ac") for item in items]
        print(f"Found {len(games)} game, {len(updates)} update, {len(dlcs)} DLC, {len(others)} other PKG files.")
        for items in found.values():
            for item in items:
                print(f"  [{item.category}] {item.title_id} v{item.version} {item.path.name}")

        if args.dry_run:
            print("Dry run complete. No files were changed.")
            return 0

        if args.verify_only:
            all_problems: List[str] = []
            for item in games:
                uroot = output_dir / item.title_id / "uroot"
                problems = verify_uroot(uroot, is_update=False)
                if problems:
                    all_problems.extend(f"[{item.title_id}] {p}" for p in problems)
                else:
                    print(f"Verified game folder: {uroot}.")
            for item in updates:
                uroot = output_dir / f"{item.title_id}-patch" / "uroot"
                problems = verify_uroot(uroot, is_update=True)
                if problems:
                    all_problems.extend(f"[{item.title_id}-patch] {p}" for p in problems)
                else:
                    print(f"Verified update folder: {uroot}.")
            if not args.skip_dlc and dlcs:
                for item in dlcs:
                    sfo = output_dir / "DLC_extracted" / item.path.stem / "sce_sys" / "param.sfo"
                    if not sfo.is_file():
                        all_problems.append(f"[DLC] Missing extracted param.sfo: {sfo}.")
                print(f"Checked {len(dlcs)} DLC folders under {output_dir / 'DLC_extracted'}.")
            if all_problems:
                for problem in all_problems:
                    print(f"ERROR: {problem}", file=sys.stderr)
                return 1
            print("All extracted files verified successfully.")
            return 0

        for uroot in unpack(found, output_dir, args.passcode, args.english_only, args.skip_dlc):
            print(f"Folder for the launcher: {uroot}")
        print("Extraction and verification complete.")
        return 0
    except UpdateError as error:
        print(f"Error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
