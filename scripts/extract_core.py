#!/usr/bin/env python3
"""Take the driver core out of the first patch. Usage: extract_core.py PATCH OUT_DIR"""
import pathlib, sys

want = {"ar8327_hnat.c", "ar8327_hnat.h", "ar8327_hnat_sim.h"}
name, lines = None, {}
for line in open(sys.argv[1], encoding="utf-8"):
    if line.startswith("diff --git "):
        name = line.split("/")[-1].strip()
    elif name in want and line.startswith("+") and not line.startswith("+++ "):
        lines.setdefault(name, []).append(line[1:])
assert set(lines) == want, "driver files missing in the patch"
for name, text in lines.items():
    pathlib.Path(sys.argv[2], name).write_text("".join(text))
