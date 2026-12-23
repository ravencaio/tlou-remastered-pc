#!/usr/bin/env python3
"""Walks The Last of Us Remastered's checkpoints to grow the shipped shader list over the whole game.

The game's tasks (its checkpoints, bin/dc1/tasks.bin) are read from the game files. The game jumps
to each one in turn without the menus (GOW3_GOTO_TASK=@<file>, src/runtime_start_task.h: every
change of the file queues the game's own "play" command for the named task node, from the title
screen or from a level), and the tool waits for the level: a world switch and its loading screen,
or, inside the same world, a fixed time while the area streams in. Then it turns the camera around
with the pad file (analysis/tlou-user/probe-pad.txt), walks a little, and jumps to the next task in
the same game. A task that does not load in time, or a game that stops, restarts the game; the walk
resumes where it was (the progress file in the cache folder lists the tasks done, with the shaders
each one translated).

Until 22 Dec 2026 the walk went through Story > Chapters (GOW3_START_TASK) and quit to the main menu
after each task; some checkpoints broke that menu path.

The game runs on a copy of a test profile (the game saves its checkpoints into the copy) and on a
shader cache of its own, prepared from the shipped list at the first start, with
every translation's inputs recorded (GOW3_VARIANT_RECORD=1). Then --export writes the new list
from that cache (steps 2 and 3 of gow3_pc/shaders/README.md):

  python tools/tlou_checkpoint_walk.py --list                 the tasks, without starting the game
  python tools/tlou_checkpoint_walk.py                        walk every task (resumes)
  python tools/tlou_checkpoint_walk.py --every 4 --only bil-  every 4th task whose name starts with bil-
  python tools/tlou_checkpoint_walk.py --export [--install]   list + location index from the cache

A task takes about a minute (load, a look around); --every N walks a sample. Written on 6 Dec 2026,
direct jumps on 22 Dec 2026.
"""
import argparse
import itertools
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
TARGET = USER / "goto-task.txt"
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
        self.pending = []  # lines read past the last wait's match
        self.world = ""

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
        self.seen, self.pending, self.world = 0, [], ""
        if not self.pid or not self.wait_for(r"Frame stats", 300):
            print("  the game did not start")
            return False
        time.sleep(self.args.title_wait)
        try:
            log = LOG.read_text(encoding="utf-8", errors="replace")
        except OSError:
            log = ""
        if self.env.get("GOW3_GOTO_TASK") and ("Start task: " not in log or "Go to task: ready" not in log):
            # Now and then (2 boots in 30) no stub page near the image is found and the DC module
            # hooks, which read the task nodes, are left out ("Render settings: overrides
            # unavailable"): GOW3_GOTO_TASK cannot work in that game.
            reason = [l for l in log.splitlines() if l.startswith(("Render settings:", "Go to task:"))]
            print("  the task hooks are not in (" + ("; ".join(reason) or "no reason in the log") + ")")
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
            lines = self.pending + self.new_lines().splitlines()
            self.pending = []
            for i, line in enumerate(lines):
                if regex.search(line):
                    self.pending = lines[i + 1:]  # for the next wait
                    return line
                if line.startswith("Fault:") or "Device lost" in line:
                    print(f"  {line.strip()}")
                    return None
            if not self.alive():
                return None
            time.sleep(0.5)
        return None


def shader_counts():
    """(shaders translated, shaders missing) so far in this game: the last "Runtime translations"
    line's totals (graphics and compute, new and variants) and the "Library miss" lines
    (GOW3_LIBRARY_ONLY=1). Their growth over a task is what the cache lacked for it."""
    try:
        log = LOG.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return 0, 0
    totals = re.findall(r"^Runtime translations .* in all (\d+)/(\d+)/(\d+)/(\d+)", log, re.M)
    translated = sum(int(n) for n in totals[-1]) if totals else 0
    return translated, log.count("\nLibrary miss: ")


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


REQUESTS = itertools.count(1)


def walk_task(game, name):
    """'ok <world>', or why not."""
    # A new content each time (the game reacts to changes of the file).
    TARGET.write_text(f"{name} {next(REQUESTS)}\n", encoding="ascii")
    line = game.wait_for(r"^Go to task: ", 5)
    if not line or "(play queued)" not in line:
        return f"not queued ({line.strip() if line else 'no answer'})"
    # Another world: its loading screen ends with a game frame. The same world: the area streams
    # in (a frame of about 2 s) and the player spawns; no line marks the end.
    line = game.wait_for(r"Switching world: from \S* to (world-\S+)", 6)
    if line:
        game.world = re.search(r"to (world-\S+)", line).group(1)
        if not game.wait_for(r"^Loading screen: [\d.]+ s,", game.args.load_timeout):
            return f"did not load ({game.world})"
    else:
        time.sleep(game.args.stream_wait)
    world = game.world or "the title's world"
    time.sleep(game.args.settle)
    # A look around: a full turn, then a few steps forward while turning back.
    press(["rx=255"], 4.0)
    press(["ly=0", "rx=0"], 3.0)
    press(["ry=0"], 1.0)
    press(["ry=255"], 1.5)
    press(["ry=0"], 0.7)
    press(["r1"], 2.5)  # listen mode: it draws the characters through walls with shaders of its own
    time.sleep(2)
    if game.args.shots:
        shot(game, name)
    if not game.alive():
        # Nothing reads the log during the look around: say what stopped it.
        faults = [l for l in LOG.read_text(encoding="utf-8", errors="replace").splitlines()
                  if l.startswith("Fault:") or "Device lost" in l or "HALT" in l]
        if faults:
            print(f"  {faults[-1].strip()}")
        return f"the game stopped in {world}"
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
    env.pop("GOW3_GOTO_TASK", None)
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
    parser.add_argument("--stream-wait", type=float, default=20,
                        help="seconds for a jump inside the same world (no loading screen)")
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
               GOW3_GOTO_TASK="@" + str(TARGET))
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
            counts = shader_counts()
            result = walk_task(game, name)
            took = time.monotonic() - began
            # What the cache lacked for this task: shaders translated, or skipped (library-only).
            translated, missing = (a - b for a, b in zip(shader_counts(), counts))
            shaders = f"{translated} translated" + (f", {missing} missing" if missing else "")
            left = (time.monotonic() - started) / i * (len(todo) - i)
            print(f"[{i}/{len(todo)}] {name}: {result} ({took:.0f} s, {shaders}; about {left / 60:.0f} min left)",
                  flush=True)
            with progress.open("a", encoding="utf-8") as f:
                f.write(f"{name} {result} ({shaders})\n")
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
