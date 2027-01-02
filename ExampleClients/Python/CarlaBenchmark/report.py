# Copyright Tempo Simulation, LLC. All Rights Reserved

"""Prints a table of the runs in a folder: python report.py results"""
import glob
import json
import os
import statistics
import sys

import rig


def report(out):
    runs = {}
    for path in sorted(glob.glob(os.path.join(out, "*.json"))):
        with open(path) as f:
            run = json.load(f)
        if run["valid"]:
            runs.setdefault(run["column"], []).append(run)
        else:
            print(f"left out {os.path.basename(path)}: {run.get('error')}")
    if not runs:
        raise SystemExit(f"no finished runs in {out}")
    median = {c: statistics.median(r["ms_per_tick"] for r in rows) for c, rows in runs.items()}
    print(f"{'':50s}{'ms per tick':>12s}{'real time':>11s}   every round, ms per tick")
    for c in (c for c in rig.COLUMNS if c in runs):
        rounds = ", ".join(f"{r['ms_per_tick']:.1f}" for r in sorted(runs[c], key=lambda r: r["round"]))
        print(f"{rig.COLUMNS[c].title:50s}{median[c]:12.1f}{rig.DT * 1e3 / median[c]:10.1f}x   {rounds}")
    rows = [r for group in runs.values() for r in group]
    print()
    print("CARLA's cube faces, pixels:", *sorted({str(r["face_size"]) for r in rows if "face_size" in r}) or ["-"])
    clocks = [r["lowest_gpu_clocks_mhz"] for r in rows if r.get("lowest_gpu_clocks_mhz")]
    if clocks:
        core, memory = zip(*clocks)
        print(f"lowest GPU clocks in each run: {min(core):.0f} to {max(core):.0f} MHz core, {min(memory):.0f} to {max(memory):.0f} MHz memory")
        if min(core) < 0.9 * max(core) or min(memory) < 0.9 * max(memory):
            print("WARNING: the GPU slowed its clocks in some runs, so they can't be compared. See docs/guides/carla-benchmark.md")
    for c, group in runs.items():
        for r in group:
            before = r.get("cpu_percent_before")
            if r["ms_per_tick"] > 1.15 * median[c] or (before or 0.0) > 10.0:
                print(f"WARNING: {c}, round {r['round'] + 1}, took {r['ms_per_tick']:.1f} ms per tick"
                      + (f", with {before:.0f}% of the CPU in use before it" if before is not None else "") + ". Was something else running?")
    print(f"farthest any car was from the recorded drive: {max(r['farthest_from_route_m'] for r in rows) * 1000:.1f} mm")


if __name__ == "__main__":
    report(sys.argv[1] if len(sys.argv) > 1 else "results")
