#!/bin/sh
# run.sh: builds the host test of decoders/mp3.c and runs it on a set of encoded files; the references are ffmpeg's
# decoding (the same bitstreams).  Prints PASS/FAIL per file (SNR >= 75 dB), then the fuzz and timing runs.
# The files and the build go to $MP3_WORK (default /var/tmp/alisdk/mp3/work), never /tmp.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
DEC=$(cd "$HERE/../../decoders" && pwd)
WORK=${MP3_WORK:-/var/tmp/alisdk/mp3/work}
P=${FFMPEG_PREFIX:-/usr}			# the directory with bin/ffmpeg and bin/ffprobe
[ "$P" = /usr ] || { L=$P/lib/x86_64-linux-gnu; export LD_LIBRARY_PATH=$L:$L/pulseaudio; }
FF=$P/bin/ffmpeg
FFOPT="-hide_banner -loglevel error"
mkdir -p "$WORK/set" || exit 2
cd "$WORK/set" || exit 2

CFLAGS="-std=gnu11 -Wall -Wextra -I$DEC"
gcc $CFLAGS -O2 -o "$WORK/mp3test" "$DEC/mp3.c" "$DEC/mp3_tab.c" "$DEC/mp2_tab.c" "$DEC/synth32.c" "$HERE/mp3test.c" -lm || exit 2
gcc $CFLAGS -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -o "$WORK/mp3test_asan" \
    "$DEC/mp3.c" "$DEC/mp3_tab.c" "$DEC/mp2_tab.c" "$DEC/synth32.c" "$HERE/mp3test.c" -lm || exit 2

# the sources: music-like (pink noise, gated tones) and clicks (short blocks)
SRC='[0:a][1:a]amix=inputs=2:weights=1 1,volume=0.9,aformat=sample_fmts=s16:channel_layouts=stereo'
$FF $FFOPT -f lavfi -i "anoisesrc=d=3:c=pink:a=0.2:r=44100" \
    -f lavfi -i "aevalsrc=0.6*sin(2*PI*(300+200*t)*t)*lt(mod(t\,0.25)\,0.012)+0.3*sin(2*PI*440*t)*exp(-8*mod(t\,0.5)):d=3:s=44100" \
    -filter_complex "$SRC" -ar 44100 -ac 2 -y src44.wav || exit 2
$FF $FFOPT -f lavfi -i "aevalsrc=if(lt(mod(t\,0.1)\,0.002)\,0.9*sin(2*PI*3000*t)\,0.02*random(0)):d=3:s=44100" \
    -ar 44100 -ac 2 -y clicks44.wav || exit 2
$FF $FFOPT -f lavfi -i "anoisesrc=d=60:c=pink:a=0.2:r=44100" \
    -f lavfi -i "aevalsrc=0.6*sin(2*PI*(300+200*t)*t)*lt(mod(t\,0.25)\,0.012)+0.3*sin(2*PI*440*t)*exp(-8*mod(t\,0.5)):d=60:s=44100" \
    -filter_complex "[0:a][1:a]amix=inputs=2:weights=1 1,volume=0.9,aformat=sample_fmts=s16:channel_layouts=stereo" \
    -ar 44100 -ac 2 -y src60.wav || exit 2

# name | source | ffmpeg encoder options
SET="
st44_128|src44|-ar 44100 -ac 2 -b:a 128k
st44_lr|src44|-ar 44100 -ac 2 -joint_stereo 0 -b:a 128k
st44_ms|src44|-ar 44100 -ac 2 -joint_stereo 1 -b:a 128k
st44_vbr|src44|-ar 44100 -ac 2 -q:a 2
st44_noxing|src44|-ar 44100 -ac 2 -write_xing 0 -b:a 128k
st44_320|src44|-ar 44100 -ac 2 -b:a 320k
st44_64|src44|-ar 44100 -ac 2 -b:a 64k
mono44|src44|-ar 44100 -ac 1 -b:a 128k
st48|src44|-ar 48000 -ac 2 -b:a 128k
mono48|src44|-ar 48000 -ac 1 -b:a 96k
st32|src44|-ar 32000 -ac 2 -b:a 128k
mono32|src44|-ar 32000 -ac 1 -b:a 64k
st22|src44|-ar 22050 -ac 2 -b:a 64k
mono22|src44|-ar 22050 -ac 1 -b:a 32k
st24|src44|-ar 24000 -ac 2 -b:a 64k
st16|src44|-ar 16000 -ac 2 -b:a 32k
st11|src44|-ar 11025 -ac 2 -b:a 32k
st12|src44|-ar 12000 -ac 2 -b:a 32k
st8|src44|-ar 8000 -ac 2 -b:a 16k
mono8|src44|-ar 8000 -ac 1 -b:a 16k
clicks44|clicks44|-ar 44100 -ac 2 -b:a 128k
"
echo "$SET" | while IFS='|' read -r name src opts; do
    [ -z "$name" ] && continue
    # shellcheck disable=SC2086
    $FF $FFOPT -i "$src.wav" -c:a libmp3lame $opts -y "$name.mp3" || { echo "$name: encode failed"; continue; }
    $FF $FFOPT -i "$name.mp3" -f s16le -acodec pcm_s16le -y "$name.pcm" || { echo "$name: reference failed"; continue; }
done

FAILS=0
TOTAL=0
echo "== compare with ffmpeg (SNR >= 75 dB)"
for f in "$WORK"/set/*.mp3; do
    [ -f "${f%.mp3}.pcm" ] || continue      # the timing input has no reference
    TOTAL=$((TOTAL + 1))
    "$WORK/mp3test" cmp "$f" "${f%.mp3}.pcm" || FAILS=$((FAILS + 1))
done
echo "== the same under ASan + UBSan"
for f in "$WORK"/set/*.mp3; do
    [ -f "${f%.mp3}.pcm" ] || continue
    "$WORK/mp3test_asan" cmp "$f" "${f%.mp3}.pcm" > /dev/null 2> "$WORK/asan.log" || {
        echo "ASAN/UBSAN or mismatch: $f"; head -5 "$WORK/asan.log"; FAILS=$((FAILS + 1)); }
    if grep -q "runtime error\|AddressSanitizer" "$WORK/asan.log"; then
        echo "sanitizer report for $f"; head -5 "$WORK/asan.log"; FAILS=$((FAILS + 1))
    fi
done
echo "== fuzz (corrupted and truncated frames, ASan + UBSan)"
for f in st44_128 mono22 st8 clicks44; do
    if ! "$WORK/mp3test_asan" fuzz "$WORK/set/$f.mp3" 20000 7 2> "$WORK/asan.log"; then
        echo "fuzz $f: failed"; head -5 "$WORK/asan.log"; FAILS=$((FAILS + 1))
    fi
    if grep -q "runtime error\|AddressSanitizer" "$WORK/asan.log"; then
        echo "sanitizer report in fuzz of $f"; head -5 "$WORK/asan.log"; FAILS=$((FAILS + 1))
    fi
done
echo "== timing (host, O2)"
$FF $FFOPT -i src60.wav -c:a libmp3lame -ar 44100 -ac 2 -b:a 128k -y src60.mp3
"$WORK/mp3test" time src60.mp3 3
echo "== summary: $((TOTAL - FAILS)) of $TOTAL files PASS, failures $FAILS"
[ "$FAILS" -eq 0 ]
