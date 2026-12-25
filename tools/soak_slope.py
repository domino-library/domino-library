#!/usr/bin/env python3
# Copyright 2026 Shi-Zhong Chen
# Licensed under the PolyForm Small Business License 1.0.0
# SPDX-License-Identifier: PolyForm-Small-Business-1.0.0
# https://polyformproject.org/licenses/small-business/1.0.0
# Required Notice: Copyright 2026 Shi-Zhong Chen
"""
REQ: judge smart soak heap growth from soak.log; asan/tsan heap=0 is not a leak signal
usage: python3 tools/soak_slope.py soak.log.1 soak.log
exit: 0 slope ok; 1 slope > 2.5 KiB/iter; 2 not enough data / not a smart build
"""
import re, sys

WARM, MIN_N, LIMIT = 100, 400, 2.5  # iterations, iterations, KiB/iter
rows = []
for path in sys.argv[1:]:  # oldest first: soak.log.1 soak.log
    try:
        lines = open(path, errors="replace")
    except FileNotFoundError:
        continue
    for line in lines:
        if "initial_seed=" in line:
            rows = []  # soak.sh starts a new run
            continue
        m = re.search(r"iter=(\d+) .*heap=(\d+) nEv=\d+,(\d+),(\d+)", line)
        if not m: continue
        row = [float(x) for x in m.groups()]
        if rows and row[0] <= rows[-1][0]: rows = []  # a new run: keep the last one
        rows.append(row)
rows = [r for r in rows if r[0] >= WARM]
if len(rows) < MIN_N:
    print(f"not enough data: {len(rows)} < {MIN_N}", file=sys.stderr)
    sys.exit(2)
if not any(r[1] for r in rows):
    print("heap=0: not a smart/plain build", file=sys.stderr)
    sys.exit(2)

def dot(a, b): return sum(x * y for x, y in zip(a, b))
def without(v, basis):  # remove what the basis explains
    for b in basis:
        k = dot(v, b) / (dot(b, b) or 1)
        v = [x - k * y for x, y in zip(v, b)]
    return v

# heap = base + slope*iter + cost*live events; keep only the slope
it, heap, ev1, ev2 = zip(*rows)
basis = [[1.0] * len(rows)]
for ev in (ev1, ev2): basis.append(without(ev, basis))
t = without(it, basis)
slope = dot(t, heap) / dot(t, t) / 1024
print(f"n={len(rows)} heap slope={slope:.2f} KiB/iter limit={LIMIT}")
sys.exit(1 if slope > LIMIT else 0)
