#!/usr/bin/env python3
"""Checks res/lang/*.txt: en.txt (what every language falls back to) has a text for each key the sources use; the other
languages are told what they miss or have too much.

    python3 tools/mklang.py
"""
import glob
import re
import sys

tables = {}
for path in sorted(glob.glob("res/lang/*.txt")):
    table = tables[path[-6:-4]] = {}
    for n, line in enumerate(open(path, encoding="utf-8"), 1):
        line = line.rstrip("\n")
        if not line or line.startswith("#"):
            continue
        key, eq, text = line.partition("=")
        if not eq or key in table:
            sys.exit("%s:%d: bad or repeated line" % (path, n))
        table[key] = text

used = set()
for path in glob.glob("app/*.c"):
    for key in re.findall(r'"((?:[a-z]+)\.(?:[a-z0-9_]+))["|]|[|"]((?:val|lang|track)\.[a-z_]+)', open(path).read()):
        used.update(k for k in key if k)
used -= {k for k in used if k.endswith((".bin", ".txt", ".sock", ".h", ".c", ".mkv", ".mp4", ".mp3", ".ts", ".sat", ".sid"))}
missing = sorted(used - set(tables["en"]))
if missing:
    sys.exit("en.txt has no text for: " + " ".join(missing))
for code, table in sorted(tables.items()):
    print("%s: %d texts; missing: %s; unknown: %s" % (code, len(table), " ".join(sorted(set(tables["en"]) - set(table))) or "none",
                                                      " ".join(sorted(set(table) - set(tables["en"]))) or "none"))
