#!/usr/bin/env python3
"""res/operators.txt from the knowledge base of DVBPlay (sat-cli): for each operator its transponders and where its
channel numbers are.  usage: python3 tools/mkoperators.py ~/AI/sat-cli/android/app/src/main/assets/knowledge"""
import csv, json, os, sys

FEC = {"12": 1, "23": 2, "34": 3, "56": 4, "78": 5, "89": 6, "910": 7}   # others: auto
MOD = {"qpsk": 0, "8psk": 1, "16apsk": 2}
# file, name in the menu, satellite (found in the receiver's list by its position), transponder table
OPERATORS = [("polsat", "Polsat Box", "Hot Bird 13°E", "13e"), ("canal", "CANAL+", "Hot Bird 13°E", "13e"),
             ("tivusat", "TivùSat", "Hot Bird 13°E", "13e"), ("tntsat", "TNT SAT", "Astra 19.2°E", "19e2"),
             ("austriasat", "AustriaSat", "Astra 19.2°E", "19e2"), ("orfdigital", "ORF Digital", "Astra 19.2°E", "19e2")]


def main(base):
    here = os.path.dirname(os.path.abspath(__file__))
    out = ["# written by tools/mkoperators.py.  O|name|satellite|table|ids|descriptor: table 40 NIT, 4a BAT, bc FastScan",
           "# T|MHz|polarisation|kS/s|DVB-S2|modulation|FEC; the first transponder carries the numbers"]
    for name, title, sat, table in OPERATORS:
        d = json.load(open(f"{base}/providers/{name}.json", encoding="utf-8"))
        tps = {}
        for r in csv.DictReader(open(f"{base}/transponders/{table}.csv", encoding="utf-8")):
            tps[(int(float(r["freq_mhz"])), r["pol"])] = r
        n = d["numbering"]
        where = {"nit": "40", "bat": "4a", "private": "bc"}[n["from"]]
        ids = ([hex(n["network"])] if n["from"] == "nit" else n.get("bouquets", []))
        out.append("O|%s|%s|%s|%s|%x" % (title, sat, where, ",".join("%x" % int(str(i), 0) for i in ids),
                                       int(n["tag"], 0)))
        for mhz, pol, wait in sorted(d["transponders"], key=lambda t: t[2] == "none"):
            r = tps.get((mhz, pol))
            if not r:
                print(f"{title}: {mhz} {pol} is not in {table}.csv, left out", file=sys.stderr)
                continue
            out.append("T|%d|%s|%s|%d|%d|%d" % (mhz, pol, r["sr_ksyms"], r["msys"] == "dvbs2",
                                             MOD.get(r["mtype"], 0), FEC.get(r["fec"], 0)))
    open(os.path.join(here, "../res/operators.txt"), "w", encoding="utf-8").write("\n".join(out) + "\n")


main(sys.argv[1])
