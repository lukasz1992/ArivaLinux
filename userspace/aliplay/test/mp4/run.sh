#!/bin/bash
# run.sh [WORKDIR]: host test of sources/mp4.c (MP4 / MOV -> TS remuxer).  Builds mp4_test (-Wall -Wextra -Werror, and
# with -fsanitize=address,undefined), makes the test files with ffmpeg, then for each file: remux to TS, ffmpeg decodes
# the TS without a single message, ffprobe shows the codecs / size / duration (+-0.1 s), mp4_test check (PCR, PES, ADTS,
# IDR prefix).  Seek tests (0, 1000, 4321, 9000 and near the end): the returned sync time, the output's first video
# access unit (IDR with SPS PPS) and the audio start.  Fuzz: damaged copies (ASAN).  Prints one line per test; exit 1
# on any failure.  Scratch files go to WORKDIR (default /var/tmp/alisdk/mp4, never /tmp).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$HERE/../../sources
WORK=${1:-/var/tmp/alisdk/mp4}
P=${FFMPEG_PREFIX:-/usr}			# the directory with bin/ffmpeg and bin/ffprobe
[ "$P" = /usr ] || { L=$P/lib/x86_64-linux-gnu; export LD_LIBRARY_PATH=$L:$L/pulseaudio; }
FF="$P/bin/ffmpeg -hide_banner -loglevel error"
FP="$P/bin/ffprobe -v error"
mkdir -p "$WORK/files" || exit 1
export TMPDIR=$WORK		# the compiler's temporary files too (not /tmp)
cd "$WORK/files" || exit 1

pass=0
fails=0
ok() { echo "PASS $1"; pass=$((pass + 1)); }
bad() { echo "FAIL $1"; fails=$((fails + 1)); }

CFLAGS="-Wall -Wextra -Werror -I$SRC -I$SRC/../core -I$HERE"
gcc $CFLAGS -O2 -o "$WORK/mp4_test" "$HERE/mp4_test.c" "$SRC/mp4.c" "$SRC/tsmux.c" "$SRC/remote.c" "$SRC/../core/state.c" && ok "build (-Wall -Wextra -Werror)" || bad "build"
gcc $CFLAGS -g -O1 -fsanitize=address,undefined -o "$WORK/mp4_test_asan" "$HERE/mp4_test.c" "$SRC/mp4.c" "$SRC/tsmux.c" "$SRC/remote.c" "$SRC/../core/state.c" \
	&& ok "build (ASAN, UBSAN)" || bad "build ASAN"
T=$WORK/mp4_test_asan

# ---- the test files (the ffmpeg commands of the task) ----
$FF -f lavfi -i testsrc2=size=640x360:rate=25:duration=10 -f lavfi -i sine=frequency=440:duration=10 -c:v libx264 -preset veryfast -g 50 -bf 2 -c:a aac -b:a 128k -y bf2.mp4
$FF -f lavfi -i testsrc2=size=640x360:rate=25:duration=10 -f lavfi -i sine=frequency=440:duration=10 -c:v libx264 -preset veryfast -bf 0 -g 25 -c:a aac -b:a 128k -movflags +faststart -y start.mp4
$FF -f lavfi -i testsrc2=size=640x360:rate=25:duration=10 -f lavfi -i sine=frequency=440:duration=10 -c:v libx264 -preset veryfast -bf 0 -g 25 -c:a aac -b:a 128k -y end.mp4
$FF -f lavfi -i testsrc2=size=640x360:rate=25:duration=10 -f lavfi -i sine=frequency=440:duration=10 -c:v libx264 -preset veryfast -bf 0 -g 25 -c:a aac -b:a 128k -f mov -y q.mov
$FF -f lavfi -i testsrc2=size=1280x720:rate=25:duration=10 -f lavfi -i sine=frequency=440:duration=10 -c:v libx264 -preset veryfast -g 50 -c:a ac3 -b:a 192k -y ac3.mp4
$FF -f lavfi -i sine=frequency=440:duration=10 -c:a aac -b:a 128k -vn -y audio.m4a
$FF -f lavfi -i testsrc2=size=640x360:rate=25:duration=10 -c:v libx264 -preset veryfast -g 50 -an -y video.mp4
$FF -f lavfi -i testsrc2=size=1920x1080:rate=25:duration=10 -f lavfi -i sine=frequency=440:duration=10 -c:v libx264 -preset veryfast -b:v 20M -g 50 -c:a aac -b:a 128k -y hi.mp4
$FF -f lavfi -i testsrc2=size=720x576:rate=25:duration=10 -f lavfi -i sine=frequency=440:duration=10 -vf scale=720:576,setsar=16/11 -c:v libx264 -preset veryfast -flags +ildct+ilme -g 50 -c:a aac -b:a 128k -y interlaced.mp4
$FF -f lavfi -i testsrc2=size=640x360:rate=25:duration=10 -f lavfi -i sine=frequency=440:duration=10 -c:v libx264 -preset veryfast -g 50 -c:a libmp3lame -b:a 128k -y mp3.mp4
[ -s mp3.mp4 ] && ok "ffmpeg made the test files" || bad "ffmpeg made the test files"

# name : expected video (codec WxH) : expected audio codec : (video GOP ms, for the seek test)
TESTS="bf2.mp4:h264:640x360:aac:2000
start.mp4:h264:640x360:aac:1000
end.mp4:h264:640x360:aac:1000
q.mov:h264:640x360:aac:1000
ac3.mp4:h264:1280x720:ac3:2000
audio.m4a:-:-:aac:0
video.mp4:h264:640x360:-:2000
hi.mp4:h264:1920x1080:aac:2000
interlaced.mp4:h264:720x576:aac:2000
mp3.mp4:h264:640x360:mp3:2000"

for t in $TESTS; do
	IFS=: read -r f vc vsz ac gop <<<"$t"
	b=${f%.*}
	# ---- remux, decode, probe, check ----
	if ! "$T" remux "$f" "$b.ts" > "$b.remux.log" 2>&1; then
		bad "$f remux: $(tail -1 "$b.remux.log")"
		continue
	fi
	if $FF -v error -i "$b.ts" -f null - 2> "$b.dec.err" && [ ! -s "$b.dec.err" ]; then
		ok "$f: ffmpeg decodes the TS without errors"
	else
		bad "$f: ffmpeg decode errors: $(head -2 "$b.dec.err")"
	fi
	probe=$($FP -show_entries stream=codec_name,codec_type,width,height -of csv=p=0 "$b.ts" | tr -d '\r' | sort -u)
	dur=$($FP -show_entries format=duration -of csv=p=0 "$b.ts")
	vgot=$(echo "$probe" | awk -F, '$2=="video"{print $1","$3"x"$4}')
	agot=$(echo "$probe" | awk -F, '$2=="audio"{print $1}')
	[ "$vc" = "-" ] && vwant="" || vwant="h264,$vsz"
	[ "$ac" = "-" ] && awant="" || awant="$ac"
	[ "$vgot" = "$vwant" ] && ok "$f: video $vwant" || bad "$f: video '$vgot' want '$vwant'"
	[ "$agot" = "$awant" ] && ok "$f: audio ${awant:-none}" || bad "$f: audio '$agot' want '$awant'"
	if awk -v d="$dur" 'BEGIN{exit !(d >= 9.9 && d <= 10.1)}'; then
		ok "$f: duration $dur s"
	else
		bad "$f: duration $dur s (want 10 +-0.1)"
	fi
	"$T" check "$b.ts" > "$b.check" 2>&1
	if grep -q "RESULT OK" "$b.check"; then
		ok "$f: PCR, PES, ADTS, IDR checks ($(grep '^packets' "$b.check" | cut -d' ' -f1-4))"
	else
		bad "$f: check: $(grep -v '^packets\|^video\|^audio' "$b.check" | head -3 | tr '\n' ' ')"
	fi

	# ---- seek: 0, 1000, 4321, 9000 and near the end (9900) ----
	for ms in 0 1000 4321 9000 9900; do
		out="seek_${b}_$ms.ts"
		line=$("$T" seek "$f" "$ms" "$out" 2>&1 | grep '^requested_ms=')
		req=$(echo "$line" | sed 's/.*requested_ms=\([0-9]*\).*/\1/')
		ret=$(echo "$line" | sed 's/.*returned_ms=\([0-9]*\).*/\1/')
		if [ -z "$ret" ]; then
			bad "$f seek $ms: no result"
			continue
		fi
		if [ "$ret" -le "$req" ] && { [ "$gop" = 0 ] || [ $((req - ret)) -lt "$gop" ]; }; then
			ok "$f seek $ms -> $ret"
		else
			bad "$f seek $ms -> $ret (GOP ${gop} ms)"
		fi
		if [ "$gop" = 0 ]; then
			continue
		fi
		chk=$("$T" check "$out" 2>&1)
		idr=$(echo "$chk" | sed -n 's/.*first_is_idr=\([01]\).*/\1/p')
		nals=$(echo "$chk" | sed -n 's/.*first_nals=\([0-9]*\).*/\1/p')
		diffms=$(echo "$chk" | sed -n 's/^av_start_diff_ms=\(-*[0-9]*\).*/\1/p')
		if [ -n "$diffms" ] && [ "${diffms#-}" -gt 100 ]; then
			bad "$f seek $ms: audio starts $diffms ms from the video"
		elif echo "$chk" | grep -q "RESULT OK" && [ "$idr" = 1 ] && [ "${nals:0:2}" = 78 ]; then
			ok "$f seek $ms: first video AU is an IDR with SPS PPS, audio start ${diffms:-n/a} ms from video"
		else
			bad "$f seek $ms: first video not IDR with SPS PPS (idr=$idr nals=$nals): $(echo "$chk" | grep -v '^packets' | head -2 | tr '\n' ' ')"
		fi
		if $FF -v error -i "$out" -f null - 2> "$out.err" && [ ! -s "$out.err" ]; then :; else
			bad "$f seek $ms: ffmpeg decode errors: $(head -1 "$out.err")"
		fi
	done
done

# ---- the same movie in the other table forms (co64, stz2, version 1 mvhd / mdhd / elst): identical TS ----
python3 "$HERE/mkvariants.py" end.mp4 endv > /dev/null
"$T" remux end.mp4 end.ts > /dev/null 2>&1
for v in co64 stz2 v1; do
	"$T" remux "endv_$v.mp4" "endv_$v.ts" > /dev/null 2>&1
	if cmp -s end.ts "endv_$v.ts"; then ok "end.mp4 as $v: same TS as the original"; else bad "end.mp4 as $v: TS differs"; fi
done

# ---- an audio sample declared 70000 bytes long (the sample is skipped: no truncated PES length field) ----
python3 "$HERE/mkbigaud.py" ac3.mp4 bigaud.mp4 > /dev/null
if "$T" remux bigaud.mp4 bigaud.ts > /dev/null 2>&1 && "$T" check bigaud.ts > bigaud.check 2>&1 && grep -q "RESULT OK" bigaud.check; then
	ok "bigaud.mp4 (an audio sample of 70000 bytes): PES lengths and AC-3 frames check"
else
	bad "bigaud.mp4: $(grep -v '^packets' bigaud.check | head -2 | tr '\n' ' ')"
fi

# ---- the files that must be refused (or ignored) with a message ----
$FF -f lavfi -i testsrc2=size=320x240:rate=25:duration=2 -f lavfi -i sine=duration=2 -c:v libx264 -preset veryfast -c:a aac -movflags frag_keyframe+empty_moov -y frag.mp4
$FF -f lavfi -i testsrc2=size=320x240:rate=25:duration=2 -c:v mpeg4 -an -y m4v.mp4
$FF -f lavfi -i sine=duration=2 -c:a pcm_s16le -y pcm.mov
# an empty first edit (the video starts 0.5 s late): the source plays 5.52 s
$FF -itsoffset 0.5 -f lavfi -i testsrc2=size=320x240:rate=25:duration=5 -f lavfi -i sine=duration=5 -c:v libx264 -preset veryfast -g 25 -c:a aac -map 0:v -map 1:a -y emptyedit.mp4

$FF -f lavfi -i testsrc2=size=320x240:rate=25:duration=2 -c:v libx265 -preset ultrafast -t 2 -y hevc.mp4 2>/dev/null
expect_err() { # file, text: the source refuses the file with that message
	if "$T" remux "$1" /dev/null 2>&1 | grep -q "$2"; then ok "$1 refused: $2"; else bad "$1: no '$2'"; fi
}
if "$T" remux emptyedit.mp4 emptyedit.ts > /dev/null 2>&1 && $FF -v error -i emptyedit.ts -f null - 2> emptyedit.err && [ ! -s emptyedit.err ]; then
	d=$($FP -show_entries format=duration -of csv=p=0 emptyedit.ts)
	if awk -v d="$d" 'BEGIN{exit !(d >= 5.4 && d <= 5.6)}'; then ok "emptyedit.mp4 (empty first edit): decodes, duration $d s"; else bad "emptyedit duration $d"; fi
else
	bad "emptyedit.mp4: remux or decode"
fi
if "$T" remux frag.mp4 frag.ts > /dev/null 2>&1 && $FF -v error -i frag.ts -f null - 2> frag.err && [ ! -s frag.err ]; then
	ok "frag.mp4 (fragmented, both tracks): remux and decode"
else
	bad "frag.mp4: remux or decode"
fi
expect_err m4v.mp4 "MPEG-4 / MPEG-2 video is not supported"
expect_err hevc.mp4 "HEVC video is not supported"
expect_err pcm.mov "no supported track"
if "$T" remux "$b.ts" /dev/null 2>&1 | grep -q "NULL: not an MP4 file"; then ok "a TS file is not MP4 (NULL, no message)"; else bad "TS file accepted as MP4"; fi

# ---- fuzz: damaged copies, ASAN ----
for f in bf2.mp4 start.mp4 end.mp4 q.mov ac3.mp4 audio.m4a; do
	res=$("$T" fuzz "$f" 150 1234 "$WORK" 2>&1 | tail -1)
	case "$res" in
	*"bad=0"*) ok "fuzz $f: $res" ;;
	*) bad "fuzz $f: $res" ;;
	esac
done

echo "== $pass passed, $fails failed"
[ "$fails" = 0 ]
