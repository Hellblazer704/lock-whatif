#!/usr/bin/env python3
"""Compares predicted and measured speedups on randomly generated programs.

  bench/random_programs.py BIN_DIR FIRST_SEED LAST_SEED [--runs N] [--csv FILE]

Every seed is reported. None may be left out: that is the point of the exercise.
"""
import argparse
import csv
import pathlib
import re
import statistics
import subprocess
import tempfile
import time

p = argparse.ArgumentParser()
p.add_argument("bin", type=pathlib.Path)
p.add_argument("first", type=int)
p.add_argument("last", type=int)
p.add_argument("--runs", type=int, default=3)
p.add_argument("--csv", type=pathlib.Path)
a = p.parse_args()
tool, workload = str(a.bin / "lock-whatif"), str(a.bin / "lwi-workloads")


def out(*cmd):
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def seconds(*cmd):
    begin = time.perf_counter()
    subprocess.run(cmd, check=True)
    return time.perf_counter() - begin


rows = []
print(f"{'seed':>4} {'threads':>7} {'locks':>5} {'held us':>8} {'gap us':>7}  {'change':<9}{'predicted':>9} {'measured':>9} {'error':>7} {'on paper':>9} {'error':>7}")
with tempfile.TemporaryDirectory() as tmp:
    for seed in range(a.first, a.last + 1):
        name = f"random:{seed}"
        threads, others, hold, gap, change = out(workload, name, "describe").split()
        before, after = [], []
        for _ in range(a.runs):
            before.append(seconds(workload, name, "before"))
            after.append(seconds(workload, name, "after"))
        trace = f"{tmp}/t"
        out(tool, "record", "-o", trace, "--", workload, name, "before")
        flag = ["--split", "random_target=8"] if change == "split" else ["--move-out", "random_target=80%"]
        answer = out(tool, "predict", trace, *flag)
        predicted = float(re.search(r"Predicted speedup: ([\d.]+)x", answer)[1])
        paper = float(re.search(r"Estimate without simulating .*: ([\d.]+)x", answer)[1])
        measured = statistics.median(before) / statistics.median(after)
        error = (predicted / measured - 1) * 100
        rows.append((seed, threads, int(others) + 1, float(hold), float(gap), change, predicted, round(measured, 3), round(error, 1), paper, round((paper / measured - 1) * 100, 1)))
        print("{:>4} {:>7} {:>5} {:>8.2f} {:>7.1f}  {:<9}{:>8.2f}x {:>8.2f}x {:>+6.1f}% {:>8.2f}x {:>+6.1f}%".format(*rows[-1]), flush=True)


def summary(label, errors):
    if errors:
        e = sorted(abs(x) for x in errors)
        print(f"{label}: {len(e)} programs, mean error {statistics.mean(e):.1f}%, median {statistics.median(e):.1f}%, worst {e[-1]:.1f}%")


print()
changed = [r for r in rows if not 1 / 1.1 < r[7] < 1.1]
summary("simulated, all", [r[8] for r in rows])
summary("on paper,  all", [r[10] for r in rows])
# "No gain" is an easy answer when a lock hardly matters, so also look at the others alone.
summary("simulated, run time changed by 10% or more", [r[8] for r in changed])
summary("on paper,  run time changed by 10% or more", [r[10] for r in changed])
if a.csv:
    with a.csv.open("w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["seed", "threads", "locks", "held_us", "gap_us", "change", "predicted", "measured", "error_pct", "paper", "paper_error_pct"])
        w.writerows(rows)
