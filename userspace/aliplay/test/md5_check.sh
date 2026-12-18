#!/bin/bash
# md5_check.sh WORKDIR: host build of the audio drivers against the frozen decoders (test/frozen/: the decoders of
# the old tsplay, kept only as this test's reference) and against the
# aliplay/ decoders; decodes the same streams with both and compares the PCM md5 (must be identical).
set -eu
W=${1:?workdir}; mkdir -p "$W"
ALI=$(cd "$(dirname "$0")/../.." && pwd)    # userspace/
# the test streams (not part of the SDK): CORPUS=DIR holding mp1test/, fate-suite/, frtest/, ac3test/, aactest/
CORPUS=${CORPUS:?set CORPUS to the directory with the test streams (mp1test fate-suite frtest ac3test aactest)}
OLD=$ALI/aliplay/test/frozen; NEW=$ALI/aliplay/decoders; TST=$ALI/aliplay/test
CF="-std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function"
for c in mp2 ac3 aac; do
  gcc $CF -I"$OLD" -o "$W/old_$c" "$TST/drv_$c.c" "$TST/shim_frozen.c" \
      "$OLD/mp2.c" "$OLD/ac3.c" "$OLD/aac.c" "$OLD/aac_sbr.c" "$OLD/aac_ps.c" "$OLD/aac_tab.c"
  gcc $CF -I"$NEW" -o "$W/new_$c" "$TST/drv_$c.c" "$NEW/audio_dec.c" \
      "$NEW/mp2.c" "$NEW/mp2_tab.c" "$NEW/synth32.c" "$NEW/ac3.c" "$NEW/ac3_tab.c" "$NEW/aac.c" "$NEW/aac_sbr.c" "$NEW/aac_ps.c" "$NEW/aac_tab.c"
done

# decode every stream with the frozen decoders and with the aliplay/ ones; compare the PCM md5 (empty output counts:
# both sides must then be empty as well)
MP2S=$CORPUS/mp1test/streams
ACS="$CORPUS/fate-suite/ac3/*.ac3 $CORPUS/fate-suite/eac3/*.e* $CORPUS/frtest/fr82.ec3 $CORPUS/ac3test/out/great_wall_core.ac3"
cmp_one() {  # codec label input [kind]
  local c=$1 label=$2 in=$3 kind=${4:-}
  if [ "$c" = aac ]; then
    "$W/old_$c" "$kind" "$in" "$W/o.pcm" >/dev/null 2>&1 || true
    "$W/new_$c" "$kind" "$in" "$W/n.pcm" >/dev/null 2>&1 || true
  else
    "$W/old_$c" "$in" "$W/o.pcm" >/dev/null 2>&1 || true
    "$W/new_$c" "$in" "$W/n.pcm" >/dev/null 2>&1 || true
  fi
  local mo mn
  mo=$(md5sum < "$W/o.pcm" | cut -c1-32); mn=$(md5sum < "$W/n.pcm" | cut -c1-32)
  if [ "$mo" = "$mn" ]; then R=SAME; else R=DIFF; fi
  printf '%-5s %-44s %s %s bytes=%s\n' "$c" "$label" "$R" "$mo" "$(stat -c %s "$W/n.pcm")"
}
for f in $MP2S/*.mp1; do cmp_one mp2 "$(basename "$f")" "$f"; done
for f in $ACS; do [ -f "$f" ] && cmp_one ac3 "$(basename "$f")" "$f"; done
for d in $CORPUS/aactest/data/*/; do
  if [ -f "$d/adts.bin" ]; then cmp_one aac "$(basename "$d")" "$d/adts.bin" adts
  else cmp_one aac "$(basename "$d")" "$d/latm.bin" latm; fi
done
