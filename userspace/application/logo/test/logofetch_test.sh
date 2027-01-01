#!/bin/bash
# Host tests of logofetch: builds (production with -Werror; test build with ASan+UBSan, -DLF_TEST), then
#  1. the reference comparison: the captured stream -> files, byte for byte against ref.py (python3 -I), maps, frames;
#  2. the limit (-l 40): the sum of the directory stays under it, a second run writes nothing;
#  3. the resume (-l 192 twice, then a restart): the second run upgrades services, the third changes nothing;
#  4. the decoder of the files written by the program against the Python decoder (fuzzdrv sum);
#  5. fuzzing: ~2000 mutated inputs (png, lg, module, gzip/tar/pages, TS) in one process per mode.
# Usage: userspace/application/logo/test/logofetch_test.sh LOGOS_DIR TS_FILE [DB_FILE]
# The captures of the logo carousel and what ref.py made of them are not in the repository.  Runs as a normal user, in /dev/shm/logofetch-test.
set -uo pipefail
H="$(cd "$(dirname "$0")" && pwd)"
[ "$(id -u)" != 0 ] || { echo "run as a normal user"; exit 2; }
LOGOS=${1:?LOGOS_DIR TS_FILE [DB_FILE]}
TS=${2:?LOGOS_DIR TS_FILE [DB_FILE]}
DB=${3:-$LOGOS/pds/channels.sqlite}
W=/dev/shm/logofetch-test; rm -rf "$W"; mkdir -p "$W"
[ -f "$TS" ] || { echo "no TS: $TS (the captures, each cut to whole 188-byte packets, concatenated)"; exit 2; }
ASAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g -O1"
SRC="../carousel.c ../map.c ../ts.c ../png.c ../inflate.c ../lgenc.c ../lgdec.c ../mem.c pool.c -I.."
fails=0
ok()  { echo "ok   $1"; }
bad() { echo "FAIL $1"; fails=$((fails + 1)); }
cd "$H" || exit 2
# production build: no warnings allowed
cc -std=gnu99 -Wall -Wextra -Werror -O2 -o "$W/logofetch" $SRC ../fetch.c main.c 2>"$W/prod.log" && [ ! -s "$W/prod.log" ] \
    && ok "production build, -Wall -Wextra -Werror" || { cat "$W/prod.log"; bad "production build"; }
cc -std=gnu99 -Wall -Wextra -Werror $ASAN -DLF_TEST -o "$W/lf" $SRC ../fetch.c main.c 2>"$W/test.log" && [ ! -s "$W/test.log" ] \
    && ok "test build (ASan+UBSan, -DLF_TEST)" || { cat "$W/test.log"; bad "test build"; }
cc -std=gnu99 -Wall -Wextra -Werror $ASAN -DLF_TEST -o "$W/fuzzdrv" $SRC fuzzdrv.c 2>"$W/fz.log" && ok "fuzz driver built" || bad "fuzz driver"

# 1. reference comparison (both sizes, plates, map)
"$W/lf" -d "$W/full" -l 4096 -t 300 -f "$TS" > "$W/full.txt" 2>"$W/full.err"; rc=$?
grep -q "" "$W/full.err" && { cat "$W/full.err"; bad "1: run wrote to stderr"; }
[ $rc -le 3 ] && ok "1: run exit $rc (sanitizers silent)" || bad "1: run exit $rc"
grep -E "^end|^exit" "$W/full.txt"
python3 -I "$H/ref.py" "$TS" "$DB" "$W/full" "$W/full.txt" "$H/../logopal.h" > "$W/ref.txt" 2>&1
grep -qE "RESULT PASS" "$W/ref.txt" && ok "1: reference comparison" || { cat "$W/ref.txt"; bad "1: reference comparison"; }
sed -n '1,12p' "$W/ref.txt"

# 2. limit
"$W/lf" -d "$W/l40" -l 40 -t 300 -f "$TS" > "$W/l40a.txt" 2>&1
python3 -I -c "
import os, sys
sys.path.insert(0, '$H')
import ref
d = '$W/l40'; fs = os.listdir(d)
tot = sum(ref.cost(os.path.getsize(os.path.join(d, f)), len(f)) for f in fs)
tmp = [f for f in fs if f.endswith('.part')]
print('     limit 40 KB: directory cost %d bytes, %d files, %d temp files' % (tot, len(fs), len(tmp)))
sys.exit(0 if tot <= 40960 and not tmp and fs else 1)" && ok "2: sum within 40 KB, no temp files" || bad "2: limit"
"$W/lf" -d "$W/l40" -l 40 -t 300 -f "$TS" > "$W/l40b.txt" 2>&1
grep -qE "written full 0, written 80x60 0" "$W/l40b.txt" && ok "2: second run writes nothing" || { grep "^end" "$W/l40b.txt"; bad "2: second run wrote"; }

# 2b. only the services of the channel list; the files of others go
mkdir -p "$W/ev"; cp "$W/full"/*.lg "$W/ev/"; "$W/lf" -d "$W/ev" -l 4096 -e -f "$TS" > "$W/ev1.txt" 2>&1; "$W/lf" -d "$W/ev2" -l 4096 -e -f "$TS" > "$W/ev2.txt" 2>&1
cat "$W/ev1.txt" "$W/ev2.txt" | grep -qE "runtime error|Sanitizer" && bad "2b: sanitizer"
want=$(cd "$W/full" && ls | grep -E "[02468]\.lg$"); echo "     $(echo "$want" | wc -l) of $(ls "$W/full" | grep -c "\.lg$") services wanted"
[ -n "$want" ] && [ "$want" = "$(cd "$W/ev" && ls | grep "\.lg$")" ] && ok "2b: the unwanted files go, the others stay" || bad "2b: existing directory"
[ "$want" = "$(cd "$W/ev2" && ls | grep "\.lg$")" ] && ok "2b: only the wanted are written" || bad "2b: new directory"

# 3. resume: a run at 192 KB, a second one upgrades, a third changes nothing
"$W/lf" -d "$W/r" -l 192 -t 300 -f "$TS" > "$W/r1.txt" 2>&1
"$W/lf" -d "$W/r" -l 192 -t 300 -f "$TS" > "$W/r2.txt" 2>&1
"$W/lf" -d "$W/r" -l 192 -t 300 -f "$TS" > "$W/r3.txt" 2>&1
grep -E "^end" "$W/r1.txt" "$W/r2.txt" "$W/r3.txt" | cut -c1-260
grep -qE "written full 0, written 80x60 0" "$W/r3.txt" && ok "3: restart changes nothing" || bad "3: restart"

# 4. decoder of the written files against the Python decoder
"$W/fuzzdrv" sum "$W"/full/*.lg > "$W/sum.txt"
python3 -I -c "
import sys, os
sys.path.insert(0, '$H')
import lgref
def h(fr):
    x = 2166136261
    for r in fr:
        for v in r: x ^= v; x = (x * 16777619) & 0xffffffff
    return x
bad = 0; n = 0
for ln in open('$W/sum.txt'):
    name, a, b = ln.split(); n += 1
    d = open(os.path.join('$W/full', name), 'rb').read()
    if '%08x' % h(lgref.decode_lg2(d, 0)) != a[-8:] or '%08x' % h(lgref.decode_lg2(d, 1)) != b[-8:]: bad += 1
print('     decoder: %d files, %d differ from the Python decoder' % (n, bad))
sys.exit(1 if bad or n == 0 else 0)" && ok "4: C decoder = Python decoder" || bad "4: decoder"

# 5. fuzzing: mutated inputs from the captures, each mode in one process (ASan/UBSan; any report fails)
python3 -I "$H/genfuzz.py" "$LOGOS" "$TS" "$W/fuzz" || bad "5: no inputs"
for m in png lg mod gz ts; do
    timeout 120 "$W/fuzzdrv" $m "$W"/fuzz/$m/* > "$W/fz_$m.out" 2> "$W/fz_$m.err"; rc=$?
    if [ $rc = 0 ] && ! grep -qE "runtime error|Sanitizer" "$W/fz_$m.err"; then echo "     $(tail -1 "$W/fz_$m.out")"; else bad "5: fuzz $m rc=$rc"; grep -m3 -E "runtime error|Sanitizer" "$W/fz_$m.err"; fi
done
[ $fails = 0 ] && ok "5: fuzzing, no sanitizer report" || true

echo "fails: $fails"
[ $fails = 0 ]
