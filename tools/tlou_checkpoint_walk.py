#!/usr/bin/env python3
"""Walks The Last of Us Remastered's checkpoints to grow the shipped shader list over the whole game.

The game's tasks (its checkpoints, bin/dc1/tasks.bin) are read from the game files. For each one the
game is told to list that task alone in Story > Chapters (GOW3_START_TASK=@<file>, read again each
time the file changes: src/runtime_start_task.h), and the tool drives the menus with the pad file
(analysis/tlou-user/probe-pad.txt): Chapters > the one chapter > its one sub-chapter > Normal >
Continue without saving > Yes. Once the level runs it turns the camera around and walks a little,
then quits to the main menu (pause > Quit to main menu) and goes on with the next task, in the same
game. A task that does not load in time, or a game that stops, restarts the game; the walk resumes
where it was (the progress file in the cache folder lists the tasks done).

The game runs on a copy of a test profile (its saves give the menu its Continue row; nothing is
saved) and on a shader cache of its own, prepared from the shipped list at the first start, with
every translation's inputs recorded (GOW3_VARIANT_RECORD=1). Then --export writes the new list
from that cache (steps 2 and 3 of gow3_pc/shaders/README.md):

  python tools/tlou_checkpoint_walk.py --list                 the tasks, without starting the game
  python tools/tlou_checkpoint_walk.py                        walk every task (resumes)
  python tools/tlou_checkpoint_walk.py --every 4 --only bil-  every 4th task whose name starts with bil-
  python tools/tlou_checkpoint_walk.py --export [--install]   list + location index from the cache

A task takes about 1.5 to 2 minutes (menus, load, a look around, quit): the 572 tasks outside the
cutscene-only ones take most of a day; --every N walks a sample. Written on 6 Dec 2026.
"""
import argparse
import re
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import tlou_find_shader  # noqa: E402  (PSARC reader)
import tlou_replay  # noqa: E402  (the launcher's environment)

OUT = ROOT / "analysis/tlou"
USER = ROOT / "analysis/tlou-user"
LOG = OUT / "boot.log"
PAD = USER / "probe-pad.txt"
PID = OUT / "probe.pid"
TARGET = USER / "start-task.txt"
RECORD_TAG = 0x1F8C6762
CHAPTER_START = 0x10


def sid32(name):
    crc = 0
    for byte in name.encode():
        crc ^= byte << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if crc & 0x80000000 else (crc << 1) & 0xFFFFFFFF
    return crc


def read_tasks(game):
    """(name, starts a sub-chapter, level const name) of every task in the task graph, in the file's
    order."""
    data = None
    for package, wanted in ((game.parent / f"{game.name}-patch/patch.psarc", "build/ps4/main/bin/dc1/tasks.bin"),
                            (game / "build/ps4/main/bin.psarc", "dc1/tasks.bin")):
        if not package.exists():
            continue
        for name, read in tlou_find_shader.psarc_entries(package):
            if name == wanted:
                data = read()
                break
        if data:
            break
    if not data:
        sys.exit("tasks.bin not found in the game files (patch.psarc, bin.psarc)")
    tasks = []
    for at in range(16, len(data) - 0x110, 8):
        if struct.unpack_from("<I", data, at - 4)[0] != RECORD_TAG:
            continue
        pointer = struct.unpack_from("<Q", data, at)[0]
        if not 0 < pointer < len(data):
            continue
        end = data.find(b"\0", pointer, pointer + 128)
        if end <= pointer:
            continue
        name = data[pointer:end].decode("ascii", "replace")
        if struct.unpack_from("<I", data, at + 8)[0] != sid32(name):
            continue
        level = struct.unpack_from("<Q", data, at + 0x18)[0]
        level_end = data.find(b"\0", level, level + 128) if 0 < level < len(data) else -1
        level = data[level:level_end].decode("ascii", "replace") if level_end > level else ""
        tasks.append((name, bool(data[at + 0x88] & CHAPTER_START), level))
    return tasks


class Game:
    """The game on the walk's profile and cache, and its log."""

    def __init__(self, args, env):
        self.args, self.env = args, env
        self.probe = None
        self.pid = ""
        self.seen = 0

    def start(self):
        profile = ROOT / "analysis/tlou-test-walk"
        if profile.exists():
            shutil.rmtree(profile)
        # copytree keeps the saves' times: Continue (the menu's first row) picks the newest.
        shutil.copytree(ROOT / "analysis" / self.args.profile, profile)
        PID.unlink(missing_ok=True)
        LOG.unlink(missing_ok=True)  # the last game's lines would answer the waits below
        PAD.write_text("", encoding="ascii")
        extra = ["--capture", "99999"] if self.args.shots else []
        self.out = open(OUT / "walk.probe.txt", "w", encoding="utf-8")
        self.probe = subprocess.Popen([sys.executable, str(ROOT / "tools/probe_tlou.py"), "--boot",
                                       "--seconds", "0", "--saves", str(profile)] + extra,
                                      env=self.env, stdout=self.out, stderr=subprocess.STDOUT)
        for _ in range(900):
            if PID.exists() and (pid := PID.read_text().strip()):
                self.pid = pid
                break
            if self.probe.poll() is not None:
                break
            time.sleep(0.2)
        self.seen = 0
        if not self.pid or not self.wait_for(r"Frame stats", 300):
            print("  the game did not start")
            return False
        time.sleep(self.args.title_wait)
        try:
            log = LOG.read_text(encoding="utf-8", errors="replace")
        except OSError:
            log = ""
        if self.env.get("GOW3_START_TASK") and "Start task" not in log:
            # Now and then (2 boots in 30) no stub page near the image is found and the DC module
            # hooks are left out ("Render settings: overrides unavailable"): GOW3_START_TASK
            # cannot work in that game.
            print("  the start task hooks are not in (" +
                  next((l for l in log.splitlines() if l.startswith("Render settings:")), "no reason in the log") + ")")
            return False
        return self.alive()

    def stop(self):
        if self.pid:
            subprocess.run(["taskkill", "/PID", self.pid, "/F"], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
        if self.probe:
            try:
                self.probe.wait(timeout=60)
            except subprocess.TimeoutExpired:
                self.probe.kill()
            self.out.close()
        self.probe, self.pid = None, ""

    def alive(self):
        return self.probe is not None and self.probe.poll() is None

    def new_lines(self):
        # Counted in bytes: a decoded "replace" character is 3 bytes for one invalid byte, and
        # the offset drifted into the middle of later lines (7 Dec: a "^..." wait never matched).
        try:
            data = LOG.read_bytes()[self.seen:]
        except OSError:
            return ""
        cut = data.rfind(b"\n") + 1
        self.seen += cut
        return data[:cut].decode("utf-8", "replace")

    def wait_for(self, pattern, seconds):
        """The first new log line matching pattern, or None after seconds (or when the game stops)."""
        regex = re.compile(pattern)
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            for line in self.new_lines().splitlines():
                if regex.search(line):
                    return line
                if line.startswith("Fault:") or "Device lost" in line:
                    print(f"  {line.strip()}")
                    return None
            if not self.alive():
                return None
            time.sleep(0.5)
        return None


def press(tokens, seconds=0.12):
    PAD.write_text(" ".join(tokens), encoding="ascii")
    time.sleep(seconds)
    PAD.write_text("", encoding="ascii")
    time.sleep(0.25)


def steps(*items):
    """Pad steps: a token string is pressed (tokens joined with +), a number waits."""
    for item in items:
        if isinstance(item, (int, float)):
            time.sleep(item)
        else:
            press(item.split("+"))


def shot(game, name):
    captures = OUT / "captures"
    folders = [p for p in captures.iterdir() if p.is_dir()] if captures.exists() else []
    if not folders:
        return
    folder = max(folders, key=lambda p: p.stat().st_mtime)
    before = set(folder.glob("output*.raw"))
    (folder / "trigger").touch()
    for _ in range(50):
        time.sleep(0.2)
        new = set(folder.glob("output*.raw")) - before
        if new:
            time.sleep(0.5)
            raw = sorted(new)[-1]
            try:
                from PIL import Image
                w, h = map(int, re.search(r"_(\d+)x(\d+)\.raw$", raw.name).groups())
                image = Image.frombytes("RGBA", (w, h), raw.read_bytes()[:w * h * 4]).convert("RGB")
                image.thumbnail((640, 360))
                shots = game.args.cache / "walk-shots"
                shots.mkdir(exist_ok=True)
                image.save(shots / f"{name}.jpg", quality=80)
                raw.unlink()
            except (ImportError, AttributeError, ValueError, OSError):
                pass
            return


def walk_task(game, name):
    """'ok <world>', or why not."""
    TARGET.write_text(name + "\n", encoding="ascii")
    time.sleep(0.6)  # the game reads the file within 0.2 s
    line = game.wait_for(r"Start task: ", 5)
    if not line or not line.rstrip().endswith("one sub-chapter, " + name):
        return f"not set ({line.strip() if line else 'no answer'})"
    # Title > THE LAST OF US > Chapters > the one chapter > its sub-chapter > Normal (the
    # selection the menu keeps) > Continue without saving > Yes.
    steps("cross", 3, "cross", 2, "down", 0.7, "down", 0.7, "cross", 2, "cross", 2, "cross", 2,
          "cross", 6, "square", 3, "left", 0.5, "cross")
    # Without a chapter for the task, the menu has no Chapters row and the same buttons open Load
    # game (chapter_levels keeps such tasks out; this is the check).
    line = game.wait_for(r"Switching world: from core to (world-\S+)|SaveDataDialog list \(Load game\)",
                         game.args.load_timeout)
    if not line:
        return "did not load"
    if "Load game" in line:
        return "no Chapters row (the menu opened Load game)"
    world = re.search(r"to (world-\S+)", line).group(1)
    time.sleep(game.args.settle)
    # A look around: a full turn, then a few steps forward while turning back.
    press(["rx=255"], 4.0)
    press(["ly=0", "rx=0"], 3.0)
    press(["ry=0"], 1.0)
    press(["ry=255"], 1.5)
    press(["ry=0"], 0.7)
    time.sleep(2)
    if game.args.shots:
        shot(game, name)
    if not game.alive():
        return f"the game stopped in {world}"
    # Pause > Quit to main menu (8th row) > Yes.
    steps("options", 2, *(["down", 0.4] * 7), "cross", 2, "left", 0.5, "cross")
    if not game.wait_for(r"Switching world: from world-\S+ to core", 60):
        return f"did not quit ({world})"
    time.sleep(game.args.title_wait / 2)
    return f"ok {world}"


def export(args, env):
    """Steps 2 and 3 of gow3_pc/shaders/README.md on the walk's cache."""
    codes = args.cache / "codes.bin"
    folder = ROOT / "gow3_pc/shaders" if args.install else args.cache
    shader_list = folder / "tlou_shader_list.bin"
    index = folder / "shader_locations_CUSA00552.txt"
    env = dict(env, GOW3_VARIANT_CHECK_CACHE="1", GOW3_VARIANT_CODE_DUMP=str(codes),
               GOW3_SHADER_LIST_EXPORT=str(shader_list), GOW3_SHADER_PREP="0")
    # GOW3_VARIANT_RECORD stays on: shaders the title screen compiles before the warm-up has
    # loaded them write their metas again, and without it each export lost ~75 records (7 Dec).
    env.pop("GOW3_START_TASK", None)
    args.shots = False
    game = Game(args, env)
    game.start()
    line = game.wait_for(r"^Shader list: ", 3600)
    check = [l for l in LOG.read_text(encoding="utf-8", errors="replace").splitlines()
             if l.startswith(("Variant check: ", "Variant check from"))][-2:]
    game.stop()
    for l in check:
        print(l)
    if not line or "NOT written" in line:
        print(f"No shader list written ({line.strip() if line else 'the game said nothing'})")
        return 1
    print(line.strip())
    print("Writing the location index (scans the game's packages, a few minutes)...")
    return subprocess.call([sys.executable, str(ROOT / "tools/tlou_shader_locations.py"), "--codes", str(codes),
                            "--only-codes", "--index", str(index)])


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--game", type=Path, default=ROOT.parent / "CUSA00552")
    parser.add_argument("--cache", type=Path, default=ROOT / "analysis/tlou-cache-walk",
                        help="the walk's shader cache (kept between runs; holds the progress file)")
    parser.add_argument("--profile", default="tlou-test-replay-pristine",
                        help="test profile under analysis/ whose saves the game starts with (a copy)")
    parser.add_argument("--only", default="", help="tasks whose name starts with this (comma separated)")
    parser.add_argument("--every", type=int, default=1, help="every Nth task of the list")
    parser.add_argument("--movies", action="store_true", help="also the cutscene-only tasks (movie-*)")
    parser.add_argument("--retry", action="store_true", help="walk again the tasks that failed")
    parser.add_argument("--limit", type=int, default=0, help="stop after this many tasks")
    parser.add_argument("--shots", action="store_true", help="a picture per task in <cache>/walk-shots")
    parser.add_argument("--title-wait", type=float, default=55, help="seconds from the first frame to the title")
    parser.add_argument("--load-timeout", type=float, default=150)
    parser.add_argument("--settle", type=float, default=12, help="seconds in the level before looking around")
    parser.add_argument("--list", action="store_true", help="print the tasks and exit")
    parser.add_argument("--export", action="store_true", help="write the list and the index from the cache")
    parser.add_argument("--install", action="store_true", help="with --export: into gow3_pc/shaders")
    parser.add_argument("vars", nargs="*", help="NAME=value for the game's environment")
    args = parser.parse_args()
    args.cache = args.cache.resolve()

    tasks = read_tasks(args.game)
    # Only tasks in a level area with chapters: Story > Chapters has a row for those alone (the
    # training and test levels, "menu" and the level-less tasks have none).
    chapter_levels = {level for _, start, level in tasks if start}
    chosen = [n for n, _, level in tasks
              if level in chapter_levels and (args.movies or not n.startswith("movie-"))]
    if args.only:
        chosen = [n for n in chosen if n.startswith(tuple(args.only.split(",")))]
    chosen = chosen[::max(1, args.every)]
    if args.list:
        for name, start, level in tasks:
            print(f"{name}  ({level or 'no level'}" + (", starts a sub-chapter)" if start else ")")
                  + ("" if level in chapter_levels else "  [no chapter: skipped]"))
        print(f"{len(tasks)} tasks, {len(chosen)} chosen")
        return 0
    if subprocess.run(["tasklist"], capture_output=True, text=True).stdout.lower().count("gow3-probe"):
        print("A game is running: close it first")
        return 2

    args.cache.mkdir(parents=True, exist_ok=True)
    env = tlou_replay.launcher_env()
    import os
    env = dict(os.environ, **env)
    # GOW3_SHADER_PREP: the walk's cache starts from the current list, so the new one holds it.
    env.update(GOW3_GPU_CACHE_DIR=str(args.cache), GOW3_SEED_CACHE="0", GOW3_VARIANT_RECORD="1",
               GOW3_SHADER_PREP="1",
               GOW3_START_TASK="@" + str(TARGET))
    for item in args.vars:
        key, _, value = item.partition("=")
        env[key] = value
    if args.export:
        return export(args, env)

    progress = args.cache / "walk-progress.txt"
    done = {}
    if progress.exists():
        for line in progress.read_text(encoding="utf-8").splitlines():
            name, _, result = line.partition(" ")
            done[name] = result
    todo = [n for n in chosen if n not in done or (args.retry and not done[n].startswith("ok"))]
    if args.limit:
        todo = todo[:args.limit]
    print(f"{len(tasks)} tasks, {len(chosen)} chosen, {len(todo)} to walk (cache {args.cache})")
    TARGET.write_text("", encoding="ascii")
    game = Game(args, env)
    started = time.monotonic()
    try:
        for i, name in enumerate(todo, 1):
            if not game.alive():
                game.stop()
                if not game.start():
                    game.stop()
                    if not game.start():
                        print("The game does not start twice in a row: stopping")
                        return 1
            began = time.monotonic()
            result = walk_task(game, name)
            took = time.monotonic() - began
            left = (time.monotonic() - started) / i * (len(todo) - i)
            print(f"[{i}/{len(todo)}] {name}: {result} ({took:.0f} s; about {left / 60:.0f} min left)", flush=True)
            with progress.open("a", encoding="utf-8") as f:
                f.write(f"{name} {result}\n")
            if not result.startswith("ok"):
                game.stop()  # a fresh game for the next task
    finally:
        TARGET.write_text("", encoding="ascii")
        game.stop()
    ok = sum(1 for line in progress.read_text(encoding="utf-8").splitlines() if " ok " in f"{line} ")
    print(f"Done: {ok} tasks walked so far. Next: python tools/tlou_checkpoint_walk.py --export")
    return 0


if __name__ == "__main__":
    sys.exit(main())
