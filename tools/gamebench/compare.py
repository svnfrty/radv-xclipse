#!/usr/bin/env python3
"""Compare gamebench drivers: the median over rounds of each scenario/metric, per driver, and the
change against the first driver. Lower is better for every metric except gpu_mhz (shown for
context: compare GPU times only at similar clocks).

usage: compare.py results/<run>/all.csv [more.csv ...]
"""
import csv
import statistics
import sys
from collections import OrderedDict, defaultdict


def main():
    if len(sys.argv) < 2:
        print(__doc__.strip())
        return 2
    vals = defaultdict(list)          # (scenario, metric, driver) -> per-round medians
    drivers = OrderedDict()
    keys = OrderedDict()
    for path in sys.argv[1:]:
        with open(path, newline="") as f:
            for row in csv.DictReader(f):
                k = (row["scenario"], row["metric"])
                keys[k] = None
                drivers[row["driver"]] = None
                vals[(k[0], k[1], row["driver"])].append(float(row["median"]))
    drivers = list(drivers)
    base = drivers[0]
    width = max(12, *(len(d) for d in drivers))
    head = f"{'scenario':<10} {'metric':<22}" + "".join(f" {d:>{width}}" for d in drivers)
    if len(drivers) > 1:
        head += "".join(f" {'vs ' + base[:8]:>{14}}" for d in drivers[1:])
    print(head)
    print("-" * len(head))
    last = None
    for scen, metric in keys:
        meds = []
        for d in drivers:
            v = vals.get((scen, metric, d))
            meds.append(statistics.median(v) if v else None)
        cells = "".join(f" {m:>{width}.3f}" if m is not None else f" {'-':>{width}}" for m in meds)
        deltas = ""
        for m in meds[1:]:
            if m is None or meds[0] in (None, 0):
                deltas += f" {'-':>14}"
            else:
                pct = (m / meds[0] - 1.0) * 100.0
                deltas += f" {pct:>+13.1f}%"
        print(f"{scen if scen != last else '':<10} {metric:<22}{cells}{deltas}")
        last = scen
    n = max(len(v) for v in vals.values()) if vals else 0
    print(f"\n{n} round(s) per driver; medians of per-run medians. Lower is better (not gpu_mhz).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
