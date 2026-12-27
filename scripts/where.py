#!/usr/bin/env python3
"""Name the places in slow-frames.txt: which functions the main thread was in.

    scripts/where.py slow-frames.txt DIR...

DIR: where the libraries of that very build are, not stripped: for a Pi 4,
output-pi4/build/rhl-engine-0.1/inst and output-pi4/build/rhl-gamecode-*/build;
for a PC, build-pc/run and build-pc/system. Needs nm (any will do).
"""
import bisect
import collections
import pathlib
import re
import subprocess
import sys

text = open(sys.argv[1], errors="replace").read()
text = text[text.index("Where the main thread was"):]
names = dict(re.findall(r" (\w)=(\S+)", text[text.index("modules:"):]))
symbols = {}
for key, name in names.items():
    found = [p for d in sys.argv[2:] for p in pathlib.Path(d).rglob(name)]
    table = []
    for path in found:
        out = subprocess.run(["nm", "-C", "--defined-only", path], capture_output=True, text=True).stdout
        table = max(table, sorted((int(a, 16), n) for a, k, n in re.findall(r"^([0-9a-f]+) (\w) (.*)$", out, re.M) if k in "tTwWiI"), key=len)
    symbols[key] = table

for block in re.split(r"\n(?=\w+, \d+ frames, \d+ notes:)", text)[1:]:
    head = re.match(r"(\w+), (\d+) frames, (\d+) notes:", block)
    seen = collections.Counter()
    for key, place, count in re.findall(r"\b([a-z])([0-9a-f]+):(\d+)", block.split("modules:")[0][head.end():]):
        table = symbols.get(key) or []
        i = bisect.bisect_right(table, (int(place, 16) + 32, "~")) - 1
        seen[table[i][1] if i >= 0 else names.get(key, key)] += int(count)
    total, frames = int(head[3]), int(head[2])
    print(f"{head[1]}: {frames} frames, {total / frames:.1f} ms each")
    for name, count in seen.most_common(40):
        print(f"  {count / frames:5.2f} ms {100 * count / total:5.1f}%  {name}")
