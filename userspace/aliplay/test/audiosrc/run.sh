#!/bin/bash
# run.sh [WORKDIR]: host test of sources/mp3_src.c and sources/wav.c (remux to TS, seeking, robustness), with the
# files made by ffmpeg in WORKDIR (default /var/tmp/alisdk/audiosrc).  SAN=1: build with address + undefined sanitizers.
# MIPS=1 (default): also cross-compile both files for MIPS and print the sizes.  Exit 0 when every check passed.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ALI=$(cd "$HERE/../.." && pwd)			# userspace/aliplay
W=${1:-/var/tmp/alisdk/audiosrc}
P=${FFMPEG_PREFIX:-/usr}			# the directory with bin/ffmpeg and bin/ffprobe
[ "$P" = /usr ] || { L=$P/lib/x86_64-linux-gnu; export LD_LIBRARY_PATH=$L:$L/pulseaudio; }
FF=$P/bin/ffmpeg
FP=$P/bin/ffprobe
mkdir -p "$W" && cd "$W" || exit 1
SANF=""
[ "${SAN:-0}" = 1 ] && SANF="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
gcc -std=gnu11 -Wall -Wextra -O1 -g $SANF -I"$ALI/sources" -I"$HERE" -o audiosrc_test \
    "$HERE/audiosrc_test.c" "$ALI/sources/mp3_src.c" "$ALI/sources/wav.c" "$ALI/sources/tsmux.c" || { echo "BUILD FAILED"; exit 1; }
T=$W/audiosrc_test
PASS=0; FAILN=0
RES=$W/results.txt
: > "$RES"

ok()  { PASS=$((PASS+1)); printf 'PASS  %-34s %s\n' "$1" "$2" | tee -a "$RES"; }
bad() { FAILN=$((FAILN+1)); printf 'FAIL  %-34s %s\n' "$1" "$2" | tee -a "$RES"; }
# a sanitizer or crash message in a run's stderr is a failure
noerr() { ! grep -q -E "runtime error|AddressSanitizer|LeakSanitizer" "$1"; }
ff() { "$FF" -hide_banner -loglevel error "$@"; }
dur_ms() { awk -v d="$("$FP" -v error -show_entries format=duration -of csv=p=0 "$1")" 'BEGIN{printf "%d", d*1000}'; }

# ---------------------------------------------------------------- inputs (ffmpeg, the source files of the tests)
gen_mp3() { ff -f lavfi -i "sine=frequency=1000:duration=10" "$@" -y; }
mk() { [ -s "$1" ] || { echo "make $1" >&2; return 1; }; }
[ -s cbr128_44.mp3 ] || gen_mp3 -ar 44100 -ac 2 -c:a libmp3lame -b:a 128k -write_xing 0 cbr128_44.mp3
[ -s cbr128_48.mp3 ] || gen_mp3 -ar 48000 -ac 2 -c:a libmp3lame -b:a 128k -write_xing 0 cbr128_48.mp3
[ -s cbr96_32.mp3 ]  || gen_mp3 -ar 32000 -ac 2 -c:a libmp3lame -b:a 96k -write_xing 0 cbr96_32.mp3
[ -s mono64_22.mp3 ] || gen_mp3 -ar 22050 -ac 1 -c:a libmp3lame -b:a 64k -write_xing 0 mono64_22.mp3
[ -s mono64_24.mp3 ] || gen_mp3 -ar 24000 -ac 1 -c:a libmp3lame -b:a 64k -write_xing 0 mono64_24.mp3
[ -s mono32_16.mp3 ] || gen_mp3 -ar 16000 -ac 1 -c:a libmp3lame -b:a 32k -write_xing 0 mono32_16.mp3
[ -s vbr_q2.mp3 ]    || gen_mp3 -ar 44100 -ac 2 -c:a libmp3lame -q:a 2 vbr_q2.mp3
[ -s mp2.mp2 ]       || gen_mp3 -ar 44100 -ac 2 -c:a mp2 -b:a 128k -f mp2 mp2.mp2
# a VBR file of varying content (tone and noise, one second each): the TOC seek has real work to do
[ -s vbr_var.mp3 ]   || ff -f lavfi -i "aevalsrc=exprs='if(mod(floor(t),2),0.3*(random(0)*2-1),sin(2*PI*1000*t))':s=44100:d=10" \
                          -ac 2 -c:a libmp3lame -q:a 4 -y vbr_var.mp3
# tags: ID3v2 of 100 KB (syncsafe size), APE footer, ID3v1 at the end
python3 -I - "$W" <<'EOF'
import os, sys
W = sys.argv[1]
src = open(os.path.join(W, 'cbr128_44.mp3'), 'rb').read()
def syncsafe(n):
    return bytes([(n >> 21) & 0x7f, (n >> 14) & 0x7f, (n >> 7) & 0x7f, n & 0x7f])
id3v2 = b'ID3\x03\x00\x00' + syncsafe(102400) + b'\x00' * 102400
ape = b'APETAGEX' + (2000).to_bytes(4, 'little') + (32).to_bytes(4, 'little') + (0).to_bytes(4, 'little') \
      + (0).to_bytes(4, 'little') + bytes(8)
id3v1 = b'TAG' + b'title'.ljust(30, b' ') + b'artist'.ljust(30, b' ') + b'album'.ljust(30, b' ') + b'2026' \
        + b'comment'.ljust(30, b' ') + b'\x00'
assert len(id3v1) == 128 and len(ape) == 32
def w(name, data):
    open(os.path.join(W, name), 'wb').write(data)
if not os.path.exists(os.path.join(W, 'id3v2.mp3')):
    w('id3v2.mp3', id3v2 + src)
if not os.path.exists(os.path.join(W, 'tags.mp3')):
    w('tags.mp3', id3v2 + src + ape + id3v1)
if not os.path.exists(os.path.join(W, 'cut5000.mp3')):
    w('cut5000.mp3', src[:100000] + src[105000:])
if not os.path.exists(os.path.join(W, 'trunc.mp3')):
    w('trunc.mp3', src[:100001])
EOF
# WAV set
gen_wav() { ff -f lavfi -i "sine=frequency=1000:duration=10" "$@" -y; }
[ -s w_s16_8000_m.wav ]   || gen_wav -ar 8000 -ac 1 -c:a pcm_s16le w_s16_8000_m.wav
[ -s w_s16_22050_m.wav ]  || gen_wav -ar 22050 -ac 1 -c:a pcm_s16le w_s16_22050_m.wav
[ -s w_s16_44100_s.wav ]  || gen_wav -ar 44100 -ac 2 -c:a pcm_s16le w_s16_44100_s.wav
[ -s w_s16_48000_s.wav ]  || gen_wav -ar 48000 -ac 2 -c:a pcm_s16le w_s16_48000_s.wav
[ -s w_s16_88200_s.wav ]  || gen_wav -ar 88200 -ac 2 -c:a pcm_s16le w_s16_88200_s.wav
[ -s w_s16_96000_s.wav ]  || gen_wav -ar 96000 -ac 2 -c:a pcm_s16le w_s16_96000_s.wav
[ -s w_s16_176400_s.wav ] || gen_wav -ar 176400 -ac 2 -c:a pcm_s16le w_s16_176400_s.wav
[ -s w_s16_192000_s.wav ] || gen_wav -ar 192000 -ac 2 -c:a pcm_s16le w_s16_192000_s.wav
[ -s w_u8_44100_s.wav ]   || gen_wav -ar 44100 -ac 2 -c:a pcm_u8 w_u8_44100_s.wav
[ -s w_s24_22050_m.wav ]  || gen_wav -ar 22050 -ac 1 -c:a pcm_s24le w_s24_22050_m.wav
[ -s w_s32_48000_6.wav ]  || gen_wav -ar 48000 -ac 6 -c:a pcm_s32le w_s32_48000_6.wav
[ -s w_f32_44100_s.wav ]  || gen_wav -ar 44100 -ac 2 -c:a pcm_f32le w_f32_44100_s.wav
[ -s w_s16_44100_s.wav ] && [ -s w_list.wav ] || python3 -I - "$W" <<'EOF'
import os, sys
W = sys.argv[1]
d = open(os.path.join(W, 'w_s16_44100_s.wav'), 'rb').read()
assert d[:4] == b'RIFF' and d[8:12] == b'WAVE'
p = 12; fmt = data = None
while p + 8 <= len(d):
    cid = d[p:p+4]; sz = int.from_bytes(d[p+4:p+8], 'little')
    if cid == b'fmt ': fmt = d[p:p+8+sz+(sz & 1)]
    if cid == b'data': data = d[p:p+8+sz]
    p += 8 + sz + (sz & 1)
lst = b'LIST' + (5).to_bytes(4, 'little') + b'INFOX' + b'\x00'        # odd size, padded
body = b'WAVE' + fmt + lst + data
open(os.path.join(W, 'w_list.wav'), 'wb').write(b'RIFF' + len(body).to_bytes(4, 'little') + body)
EOF

# ---------------------------------------------------------------- MP3
mp3_case() {  # name file tailbytes(expected bytes after the audio) want_pcm(1: CBR, decode compare)
  local name=$1 f=$2 tail=$3 pcm=$4 log=$W/$1.log out=$W/$1.ts
  "$T" conv mp3 "$f" "$out" "$W/$1.es" > "$log" 2>&1; local rc=$?
  local line; line=$(grep '^conv' "$log" | tail -1)
  local dur; dur=$(grep -o 'duration_ms=[0-9]*' "$log" | head -1 | cut -d= -f2)
  local tsms; tsms=$(echo "$line" | grep -o 'ts_ms=[0-9]*' | cut -d= -f2)
  local sdur; sdur=$(dur_ms "$f")
  local k; k=$("$T" cmpes "$f" "$W/$1.es" | grep -o 'k=[0-9-]*' | cut -d= -f2)
  local cm; cm=$("$T" cmpes "$f" "$W/$1.es" | grep -o 'match=[01]')
  local len; len=$(stat -c %s "$W/$1.es")
  local osz; osz=$(stat -c %s "$f")
  local exp lenok=0
  if [ "$tail" = x ]; then      # truncated: the partial last frame is dropped
    exp=$((osz - k)); [ "$len" -le "$exp" ] && [ "$len" -ge $((exp - 1441)) ] && lenok=1
  else
    exp=$((osz - k - tail)); [ "$len" = "$exp" ] && lenok=1
  fi
  local dec=""
  if [ "$pcm" = 1 ]; then
    local a b
    a=$(ff -i "$f" -f s16le -ac 2 - | md5sum | cut -c1-32)
    b=$(ff -i "$W/$1.ts" -f s16le -ac 2 - | md5sum | cut -c1-32)
    [ "$a" = "$b" ] && dec="decode=same" || dec="decode=DIFF"
  fi
  local dd; dd=$(ff -v error -i "$W/$1.ts" -f null - 2>&1 | wc -c)
  local tsok=0
  if [ "$rc" = 0 ] && [ "$dd" = 0 ] && noerr "$log" && [ -n "$tsms" ] && \
     [ "$(( ${tsms} - ${sdur} ))" -ge -100 ] && [ "$(( ${tsms} - ${sdur} ))" -le 100 ] && \
     [ "$(( ${dur} - ${sdur} ))" -ge -100 ] && [ "$(( ${dur} - ${sdur} ))" -le 100 ] && \
     [ "$cm" = match=1 ] && [ $lenok = 1 ]; then tsok=1; fi
  if [ "$pcm" = 1 ] && [ "$dec" != decode=same ]; then tsok=0; fi
  local info="dur=${dur}ms src=${sdur}ms ts=${tsms}ms es=${len}B k=${k} ffmpeg_err=${dd} ${dec} ${cm}"
  if [ $tsok = 1 ]; then ok "mp3 $name" "$info"; else bad "mp3 $name" "$info rc=$rc"; fi
}
mp3_case cbr128_44   cbr128_44.mp3 0 1
mp3_case cbr128_48   cbr128_48.mp3 0 1
mp3_case cbr96_32    cbr96_32.mp3 0 1
mp3_case mono64_22   mono64_22.mp3 0 1
mp3_case mono64_24   mono64_24.mp3 0 1
mp3_case mono32_16   mono32_16.mp3 0 1
mp3_case vbr_q2_xing vbr_q2.mp3 0 0
mp3_case vbr_var_xing vbr_var.mp3 0 0
mp3_case id3v2       id3v2.mp3 0 1
mp3_case tags_id3v1_ape tags.mp3 160 1
mp3_case trunc       trunc.mp3 x 0

# the ES of the 5000-byte cut: no ffmpeg errors, and the frames around the cut are the only loss
"$T" conv mp3 cut5000.mp3 /dev/null "$W/cut5000.es" > "$W/cut5000.log" 2>&1; rc=$?
cs=$(stat -c %s "$W/cut5000.es"); x=$(( $(stat -c %s cbr128_44.mp3) - 5000 ))
if [ "$rc" = 0 ] && [ "$cs" -ge $((x - 2*1441 - 44)) ] && [ "$cs" -le "$x" ]; then
  ok "mp3 cut5000 ES size" "es=${cs}B source-after-cut=${x}B"; else bad "mp3 cut5000 ES size" "es=${cs}B expect~${x}B rc=$rc"; fi

# refusals: not an MP3 (no error text), Layer II
"$T" conv mp3 mp2.mp2 /dev/null > "$W/mp2.log" 2>&1; rc=$?
if [ "$rc" = 2 ] && grep -q 'err=(none)' "$W/mp2.log"; then ok "mp3 refuses Layer II" "$(cat "$W/mp2.log")"; else bad "mp3 refuses Layer II" "rc=$rc $(cat "$W/mp2.log")"; fi
"$T" conv mp3 w_s16_44100_s.wav /dev/null > "$W/mp3refwav.log" 2>&1; rc=$?
if [ "$rc" = 2 ] && grep -q 'err=(none)' "$W/mp3refwav.log"; then ok "mp3 refuses a WAV" "$(cat "$W/mp3refwav.log")"; else bad "mp3 refuses a WAV" "rc=$rc"; fi

# seeks: 0, 3333, 9000 and the end (CBR: 0.1 s; VBR with TOC: 1 s)
seek_case() {  # name file fmt tol
  local name=$1 f=$2 fmt=$3 tol=$4 log=$W/seek_$1.log
  local dur; dur=$("$T" conv "$fmt" "$f" /dev/null /dev/null 2>/dev/null | grep -o 'duration_ms=[0-9]*' | cut -d= -f2)
  "$T" seek "$fmt" "$f" "$W/sk_$name" 0 3333 9000 "$dur" > "$log" 2>&1; local rc=$?
  local good=1 req ret dpts fails ft
  while read -r _ rq rt dp _ fl ftk; do
    req=${rq#req=}; ret=${rt#ret=}; dpts=${dp#dpts=}; fails=${fl#fails=}; ft=${ftk#frame_ticks=}
    [ "$fails" = 0 ] || good=0
    local dr=$(( ret - req )); [ $dr -lt 0 ] && dr=$(( -dr ))
    [ $dr -le $tol ] || good=0
    local dp2=$dpts; [ $dp2 -lt 0 ] && dp2=$(( -dp2 ))
    if [ "$req" != "$dur" ] && [ "$ft" -gt 0 ]; then [ $dp2 -le $(( ft + 90 )) ] || good=0; fi
    if [ "$fmt" = mp3 ] && [ -s "$W/sk_${name}_${req}.ts" ]; then
      [ -z "$(ff -v error -i "$W/sk_${name}_${req}.ts" -f null - 2>&1)" ] || good=0
    fi
  done < <(grep '^seek' "$log")
  if [ $rc = 0 ] && [ $good = 1 ]; then ok "seek $name" "$(grep '^seek' "$log" | tr '\n' ' ' | tr -s ' ')"
  else bad "seek $name" "rc=$rc $(grep -v '^$' "$log" | tr '\n' ' ')"; fi
}
seek_case cbr  cbr128_44.mp3 mp3 100
seek_case vbr  vbr_q2.mp3 mp3 1000
seek_case vbr_var vbr_var.mp3 mp3 1000
seek_case tags tags.mp3 mp3 100
seek_case mono mono64_22.mp3 mp3 100

# ---------------------------------------------------------------- WAV
wav_case() {  # name file mode(pcm|dec2|dec4|pcm6) rate_out channels
  local name=$1 f=$2 mode=$3 log=$W/$1.log
  "$T" conv wav "$f" "$W/$1.ts" "$W/$1.pcm" random > "$log" 2>&1; local rc=$?
  local line; line=$(grep '^conv' "$log" | tail -1)
  local dur; dur=$(grep -o 'duration_ms=[0-9]*' "$log" | head -1 | cut -d= -f2)
  local sdur; sdur=$(dur_ms "$f")
  local tsms; tsms=$(echo "$line" | grep -o 'ts_ms=[0-9]*' | cut -d= -f2)
  local refsrc="$W/$1.ref"
  local pan=""
  local ch; ch=$("$FP" -v error -select_streams a:0 -show_entries stream=channels -of csv=p=0 "$f")
  case "$ch" in
    1) pan='pan=stereo|c0=c0|c1=c0' ;;	# the spec: mono to both channels at full level (ffmpeg's upmix is -3 dB)
    6) pan='pan=stereo|c0=c0|c1=c1' ;;	# the front pair
  esac
  if [ -n "$pan" ]; then ff -i "$f" -af "$pan" -f s16le -y "$refsrc"; else ff -i "$f" -f s16le -ac 2 -y "$refsrc"; fi
  local dec=1
  case $mode in dec2) dec=2 ;; dec4) dec=4 ;; esac
  local cmp; cmp=$("$T" cmppcm "$refsrc" "$W/$1.pcm" $dec)
  local cm_rc=$?
  local good=0
  # the TS ends with the padded last APCM frame: up to one frame (1024 samples) longer than the source
  local fms=$(( 1024 * 1000 / $(echo "$line" | grep -o 'rate=[0-9]*' | cut -d= -f2) + 5 ))
  local tol=100; [ $fms -gt $tol ] && tol=$fms
  if [ "$rc" = 0 ] && noerr "$log" && [ -n "$tsms" ] && [ "$(( ${dur} - ${sdur} ))" -ge -100 ] && \
     [ "$(( ${dur} - ${sdur} ))" -le 100 ] && [ "$(( ${tsms} - ${sdur} ))" -ge -100 ] && \
     [ "$(( ${tsms} - ${sdur} ))" -le $tol ] && echo "$cmp" | grep -q 'tail_nonzero=0' && \
     echo "$cmp" | grep -q -E 'maxdiff_l=[01] maxdiff_r=[01]'; then good=1; fi
  local info="dur=${dur}ms src=${sdur}ms ts=${tsms}ms | ${cmp#cmppcm }"
  if [ $good = 1 ]; then ok "wav $name" "$info"; else bad "wav $name" "$info rc=$rc"; fi
}
wav_case s16_8000_m   w_s16_8000_m.wav   pcm
wav_case s16_22050_m  w_s16_22050_m.wav  pcm
wav_case s16_44100_s  w_s16_44100_s.wav  pcm
wav_case s16_48000_s  w_s16_48000_s.wav  pcm
wav_case s16_88200_s  w_s16_88200_s.wav  dec2
wav_case s16_96000_s  w_s16_96000_s.wav  dec2
wav_case s16_176400_s w_s16_176400_s.wav dec4
wav_case s16_192000_s w_s16_192000_s.wav dec4
wav_case u8_44100_s   w_u8_44100_s.wav   pcm
wav_case s24_22050_m  w_s24_22050_m.wav  pcm
wav_case s32_48000_6  w_s32_48000_6.wav  pcm
wav_case list_chunk   w_list.wav         pcm

# refusal: float
"$T" conv wav w_f32_44100_s.wav /dev/null > "$W/f32.log" 2>&1; rc=$?
if [ "$rc" = 2 ] && grep -q 'WAV is not PCM' "$W/f32.log"; then ok "wav refuses float" "$(cat "$W/f32.log")"
else bad "wav refuses float" "rc=$rc $(cat "$W/f32.log")"; fi
"$T" conv wav mp3 /dev/null > /dev/null 2>&1; rc=$?   # a not-WAV file given to the wav source
"$T" conv wav cbr128_44.mp3 /dev/null > "$W/wavrefmp3.log" 2>&1; rc=$?
if [ "$rc" = 2 ] && grep -q 'err=(none)' "$W/wavrefmp3.log"; then ok "wav refuses an MP3" "$(cat "$W/wavrefmp3.log")"
else bad "wav refuses an MP3" "rc=$rc"; fi

# WAV seeks: 0, 3333, 9000 and the end: sample-exact frame start, PTS = origin + frame * 1024 * 90000 / rate
seek_case wav44 w_s16_44100_s.wav wav 100
seek_case wav96 w_s16_96000_s.wav wav 100

# ---------------------------------------------------------------- robustness: truncation and corruption, no crash, no loop
python3 -I - "$W" <<'EOF'
import os, random, sys
W = sys.argv[1]
random.seed(7)
srcs = ['cbr128_44.mp3', 'vbr_q2.mp3', 'tags.mp3', 'w_s16_44100_s.wav', 'w_s24_22050_m.wav', 'w_list.wav']
for s in srcs:
    d = open(os.path.join(W, s), 'rb').read()
    for i in range(6):
        e = bytearray(d)
        if i == 0:
            e = e[:random.randrange(1, len(d))]              # truncation
        else:
            for _ in range(random.choice([5, 200, 1000])):    # corruption of random bytes
                e[random.randrange(len(e))] = random.randrange(256)
        open(os.path.join(W, 'rob_%d_%s' % (i, s)), 'wb').write(bytes(e))
EOF
rob_fail=0; rob_n=0
for f in "$W"/rob_*.mp3 "$W"/rob_*.wav; do
  rob_n=$((rob_n+1))
  case "$(basename "$f")" in *.wav|*_w*) fmt=wav ;; *) fmt=mp3 ;; esac
  timeout 60 "$T" conv $fmt "$f" "$f.ts" "$f.es" random > "$f.log" 2>&1; rc=$?
  if [ $rc -ne 0 ] && [ $rc -ne 1 ] && [ $rc -ne 2 ]; then rob_fail=$((rob_fail+1)); echo "  crash/timeout rc=$rc $(basename "$f")"; fi
  noerr "$f.log" || { rob_fail=$((rob_fail+1)); echo "  sanitizer: $(basename "$f")"; }
done
if [ $rob_fail = 0 ]; then ok "robustness ($rob_n inputs)" "no crash, no hang, no sanitizer report"; else bad "robustness" "$rob_fail problems"; fi

# ---------------------------------------------------------------- MIPS build (the SDK compiler, -Os)
if [ "${MIPS:-1}" = 1 ]; then
  M=$W/mips; mkdir -p "$M"
  SDK=$(cd "$ALI/../.." && pwd); MC=$SDK/out/ferguson-ariva54/bin
  PATH=$MC:$PATH mipsel-sdk-cc -Os -Wall -Wextra -c -I"$ALI/sources" "$ALI/sources/mp3_src.c" -o "$M/mp3_src.o" && \
  PATH=$MC:$PATH mipsel-sdk-cc -Os -Wall -Wextra -c -I"$ALI/sources" "$ALI/sources/wav.c" -o "$M/wav.o" && \
  PATH=$MC:$PATH mipsel-sdk-cc -Os -Wall -Wextra -c -I"$ALI/sources" "$ALI/sources/tsmux.c" -o "$M/tsmux.o" && \
  ok "mips build (mipsel-sdk-cc -Os -Wall -Wextra)" "$("${MUSL_TC:-$SDK/out/toolchain}/bin/mipsel-linux-musl-size" "$M/mp3_src.o" "$M/wav.o" "$M/tsmux.o" | tr -s ' ' | tr '\n' ' ')" \
  || bad "mips build" "compile failed"
fi

echo "---- $PASS passed, $FAILN failed (details: $RES)"
[ $FAILN = 0 ]
