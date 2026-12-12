#!/usr/bin/env python3
"""Summarize an NDGI call trace (GOW3_NDGI_TRACE, gow3_pc/src/runtime_ndgi_trace.h).

Usage: python tools/ndgi_trace_read.py ndgi-trace.bin [TLOUDecomp checkout] [--frames N] [--dump N]

Prints the calls per entry point (with the TLOUDecomp name and source file when the checkout is
given), the calling source files, the threads, and the frame boundaries (the entry point called
once per frame on the render thread). --dump N lists the first N calls of one frame in order.
"""
import argparse
import bisect
import collections
import csv
import struct
from pathlib import Path

RECORD = struct.Struct("<QIIQ6Q2Q2Q")


def load(path):
    data = Path(path).read_bytes()
    magic, version, count, entries = struct.unpack_from("<4I", data, 0)
    if magic != 0x5447444E or version != 2:
        raise SystemExit("not an NDGI trace")
    offsets = struct.unpack_from(f"<{entries}I", data, 16)
    base = 16 + 4 * entries
    records = []
    for i in range(count):
        tsc, eid, thread, caller, *rest = RECORD.unpack_from(data, base + i * RECORD.size)
        if tsc:
            records.append((tsc, offsets[eid], thread, caller, rest[:6], rest[6:8], rest[8:]))
    records.sort()
    return records


def load_names(decomp):
    names, tus = {}, []
    if not decomp:
        return names, lambda a: ""
    root = Path(decomp) / "db" / "curated"
    for row in csv.DictReader(open(root / "curation.csv", encoding="utf-8")):
        names[int(row["addr"], 16)] = row["name"]
    for row in csv.DictReader(open(root / "tu_modules.csv", encoding="utf-8")):
        tus.append((int(row["first_addr"], 16), int(row["last_end"], 16),
                    row["source_path"] or f'tu{row["tu"]} {row["module"]}'))
    tus.sort()
    starts = [t[0] for t in tus]

    def source(addr):
        i = bisect.bisect_right(starts, addr) - 1
        return tus[i][2] if i >= 0 and addr < tus[i][1] else "?"
    return names, source


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("trace")
    ap.add_argument("decomp", nargs="?")
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--dump", type=int, default=0)
    ap.add_argument("--draws", action="store_true",
                    help="list the pixel shaders drawn with, per calling source file")
    args = ap.parse_args()
    records = load(args.trace)
    names, source = load_names(args.decomp)

    def label(addr):
        return f"{addr:#09x} {names.get(addr, '')}".rstrip()

    span = (records[-1][0] - records[0][0]) if records else 0
    print(f"{len(records)} calls, {span / 1e6:.1f} M TSC ticks")
    threads = collections.Counter(r[2] for r in records)
    print("Threads:", ", ".join(f"{t}: {n}" for t, n in threads.most_common()))

    per_entry = collections.Counter(r[1] for r in records)
    # Frame boundary: among the entries called on the busiest thread, the one with the fewest
    # calls (at least 3) whose calls are evenly spaced.
    main_thread = threads.most_common(1)[0][0]
    candidates = []
    by_entry_times = collections.defaultdict(list)
    for r in records:
        by_entry_times[r[1]].append(r[0])
    for entry, times in by_entry_times.items():
        if len(times) < 5 or len(times) > 30:
            continue
        gaps = [b - a for a, b in zip(times, times[1:])]
        mean = sum(gaps) / len(gaps)
        spread = max(gaps) / mean if mean else 99
        candidates.append((spread, len(times), entry))
    candidates.sort()
    print("\nOnce-per-frame candidates (count, max gap / mean gap):")
    for spread, n, entry in candidates[:8]:
        print(f"  {label(entry)}  {n} calls, {spread:.2f}  [{source(entry)}]")
    frames = candidates[0][1] - 1 if candidates else 1

    print(f"\nTop entry points (calls per frame over {frames} frames):")
    for entry, n in per_entry.most_common(args.top):
        print(f"  {n / frames:9.0f}  {label(entry)}  [{source(entry)}]")

    callers = collections.Counter(source(r[3]) for r in records)
    print("\nCalls by calling source file (per frame):")
    for src, n in callers.most_common(25):
        print(f"  {n / frames:9.0f}  {src}")

    if args.draws:
        # Shader binds (cached SetVs/SetPs, extra = code address, OrbShdr hash) per context (rdi);
        # draws: 0xb301c0 (auto) and the indexed draw tails.
        draw_entries = {0xb301c0, 0xb32e20, 0xb30230}
        ps, vs = {}, {}
        table = collections.Counter()
        for r in records:
            if r[1] == 0xb4c580:
                ps[r[4][0]] = r[6][1]
            elif r[1] == 0xb4c540:
                vs[r[4][0]] = r[6][1]
            elif r[1] in draw_entries:
                table[(source(r[3]).split("/")[-1], vs.get(r[4][0], 0), ps.get(r[4][0], 0))] += 1
        print(f"\nDraws by caller and shaders (per frame over {frames} frames):")
        for (src, v, p), n in sorted(table.items(), key=lambda kv: -kv[1])[:60]:
            print(f"  {n / frames:8.1f}  vs {v:016x} ps {p:016x}  {src}")

    if args.dump and candidates:
        marker = candidates[0][2]
        times = by_entry_times[marker]
        lo, hi = times[1], times[2]
        print(f"\nFrame between calls 2 and 3 of {label(marker)}:")
        shown = 0
        for r in records:
            if lo <= r[0] < hi:
                a = ", ".join(f"{x:#x}" for x in r[4][:4])
                print(f"  t{r[2]} {label(r[1])}  ({a})  from {r[3]:#x} [{source(r[3])}]")
                shown += 1
                if shown >= args.dump:
                    break


if __name__ == "__main__":
    main()
