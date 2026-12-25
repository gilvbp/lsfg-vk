#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare runs recorded with LSFGVK_STATS_CSV: one GPU against two over NVLink.

usage: compare-stats.py FILE.csv [FILE.csv ...]

Takes the summary of every process, the longest one if it had several swapchains,
and prints the median of the runs of each mode. Gains are 100 * (dual / single - 1).
"""
import csv
import statistics
import sys

COLUMNS = [
    ("real_fps", "real fps"),
    ("total_fps", "total fps"),
    ("interval_p99_ms", "p99 of intervals, ms"),
    ("real_1pct_low_fps", "1% low, real fps"),
    ("previous_avg_ms", "waiting for the previous frame, ms"),
    ("generation_avg_ms", "generation, ms"),
    ("send_ms_per_real_frame", "send, ms"),
    ("return_ms_per_real_frame", "return, ms"),
]
SETTINGS = ["width_px", "height_px", "format", "multiplier"]


def main(paths):
    runs = {}
    for path in paths:
        with open(path, newline="") as file:
            for row in csv.DictReader(file):
                if row["record"] != "summary":
                    continue
                best = runs.get(row["run_id"])
                if not best or float(row["duration_s"]) > float(best["duration_s"]):
                    runs[row["run_id"]] = row

    modes = {}
    for row in runs.values():
        modes.setdefault(row["transport"], []).append(row)
    if not modes:
        sys.exit("no summaries found")
    for name, rows in modes.items():
        print(f"{name}: {len(rows)} runs, "
              + ", ".join(f"{float(r['duration_s']):.0f} s" for r in rows))
        lost = sum(int(r["lost_frame_samples"]) for r in rows)
        if lost:
            print(f"  warning: {lost} frames were not recorded")
    if len({tuple(r[s] for s in SETTINGS) for r in runs.values()}) > 1:
        print("warning: resolution, format or multiplier differ between runs")

    def median(mode, column):
        values = [float(r[column]) for r in modes.get(mode, []) if r[column]]
        return statistics.median(values) if values else None

    names = list(modes)
    print("\n" + "median".ljust(36) + "".join(n.rjust(10) for n in names))
    for column, label in COLUMNS:
        cells = [median(n, column) for n in names]
        print(label.ljust(36) + "".join(("-" if c is None else f"{c:.2f}").rjust(10) for c in cells))

    if "single" in modes and "nvlink" in modes:
        print()
        for column, label in COLUMNS[:2]:
            single, dual = median("single", column), median("nvlink", column)
            if single and dual is not None:
                print(f"gain in {label}: {100 * (dual / single - 1):+.1f}%")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    main(sys.argv[1:])
