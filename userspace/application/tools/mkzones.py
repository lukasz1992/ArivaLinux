#!/usr/bin/env python3
"""The system's time zone database -> res/zones.txt, one "Name RULE" line per zone, RULE being the POSIX TZ string at the
end of the zone's file (what holds from now on, summer time included).

    python3 tools/mkzones.py [/usr/share/zoneinfo]
"""
import sys

base = sys.argv[1] if len(sys.argv) > 1 else "/usr/share/zoneinfo"
# a receiver for Europe: its zones, the Atlantic islands that belong to it, Cyprus
ALSO = {"Asia/Nicosia", "Asia/Famagusta", "Atlantic/Azores", "Atlantic/Canary", "Atlantic/Faroe", "Atlantic/Madeira"}
names = [l.split("\t")[2].strip() for l in open(base + "/zone1970.tab", encoding="utf-8") if not l.startswith("#")]
names = [n for n in names if n.startswith("Europe/") or n in ALSO]
with open("res/zones.txt", "w") as out:
    for name in sorted(set(names)) + ["Etc/UTC"]:
        rule = open("%s/%s" % (base, name), "rb").read().rstrip(b"\n").rsplit(b"\n", 1)[1].decode()
        out.write("%s %s\n" % (name, rule))
