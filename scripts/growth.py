#!/usr/bin/env python3
"""Runs bench/growth.cc for several log sizes and prints the median of each
metric. Raw rows go to --csv. Uses only the standard library."""
import argparse
import statistics
import subprocess
from collections import defaultdict

COLUMNS = [("log_mib", "log MiB"), ("durable_put_p50_ms", "put p50"),
           ("durable_put_p99_ms", "put p99"), ("cold_open_ms", "cold open"),
           ("warm_open_ms", "warm open"), ("compact_ms", "compact"),
           ("longest_put_during_compact_ms", "longest put"),
           ("compacted_mib", "after MiB"), ("cold_open_after_compact_ms", "open after"),
           ("peak_rss_mib", "peak RSS")]

ap = argparse.ArgumentParser()
ap.add_argument("--bin", default="build/logkv_growth")
ap.add_argument("--csv", default="results/growth.csv")
ap.add_argument("--sizes", type=int, nargs="+", default=[32, 128, 512, 1024])
ap.add_argument("--runs", type=int, default=3)
ap.add_argument("--dir", default="/tmp")
args = ap.parse_args()

rows, values = ["log_target_mib,run,metric,value"], defaultdict(list)
for run in range(args.runs):  # sizes interleaved, so drift doesn't favor one
    for size in args.sizes:
        out = subprocess.run([args.bin, "--log-mib", str(size), "--run", str(run), "--dir", args.dir],
                             capture_output=True, text=True, check=True).stdout
        for line in out.split():
            rows.append(line)
            _, _, metric, value = line.split(",")
            values[size, metric].append(float(value))
with open(args.csv, "w") as f:
    f.write("\n".join(rows) + "\n")

print(f"20,000 live keys, 1 KiB values, median of {args.runs} runs; times in ms, sizes in MiB")
print("".join(f"{title:>13}" for _, title in COLUMNS))
for size in args.sizes:
    print("".join(f"{statistics.median(values[size, m]):>13.1f}" for m, _ in COLUMNS))
worst = max(v for size in args.sizes for v in values[size, "cached_before_cold_open"])
print(f"share of the log still in the page cache before a cold open: {worst:.1%} at most")
