#!/bin/bash
# run.sh: host test of sources/ps.c (the MPEG program stream source).  Builds ps_test (plain and with ASan/UBSan),
# makes the test media with ffmpeg (once, in WORK), and checks: the remux of each file (byte counts against an
# independent count of the source, TS sanity, PCR, codecs / size / duration by ffmpeg), the seeks (the first video
# after the seek starts with a sequence header, the returned time, ffmpeg decodes the video without errors) and
# fuzzed inputs (no crash, no endless read).  Prints one line per check; exit 1 if any fails.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$HERE/../../sources
WORK=${WORK:-/var/tmp/alisdk/ps}
P=${FFMPEG_PREFIX:-/usr}			# the directory with bin/ffmpeg and bin/ffprobe
[ "$P" = /usr ] || { L=$P/lib/x86_64-linux-gnu; export LD_LIBRARY_PATH=$L:$L/pulseaudio; }
F=$P/bin/ffmpeg
M=$WORK/media
FAIL=0
mkdir -p "$WORK" "$M" || exit 1

pass() { echo "PASS $*"; }
bad() { echo "FAIL $*"; FAIL=1; }

gcc -std=gnu99 -Wall -Wextra -O1 -g -I"$SRC" -o "$WORK/ps_test" "$HERE/ps_test.c" "$SRC/ps.c" "$SRC/tsmux.c" || exit 1
gcc -std=gnu99 -Wall -Wextra -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -I"$SRC" \
	-o "$WORK/ps_test_asan" "$HERE/ps_test.c" "$SRC/ps.c" "$SRC/tsmux.c" || exit 1

# ---- test media ----
mk() { # name, ffmpeg args...
	local name=$1
	shift
	[ -s "$M/$name" ] && return 0
	"$F" -hide_banner -loglevel error "$@" -y "$M/$name" || { echo "cannot make $name"; exit 1; }
}
mk a.vob -f lavfi -i testsrc2=size=720x576:rate=25:duration=10 -f lavfi -i sine=frequency=440:duration=10 \
	-c:v mpeg2video -b:v 4M -g 12 -bf 2 -c:a mp2 -b:a 192k -f vob
mk a_mpeg.mpg -f lavfi -i testsrc2=size=720x576:rate=25:duration=10 -f lavfi -i sine=frequency=440:duration=10 \
	-c:v mpeg2video -b:v 4M -g 12 -bf 2 -c:a mp2 -b:a 192k -f mpeg
mk m1.mpg -f lavfi -i testsrc2=size=352x288:rate=25:duration=10 -f lavfi -i sine=frequency=660:duration=10 \
	-c:v mpeg1video -b:v 2M -g 12 -bf 0 -c:a mp2 -b:a 128k -f mpeg
mk ac3.vob -f lavfi -i testsrc2=size=720x576:rate=25:duration=10 -f lavfi -i sine=frequency=880:duration=10 \
	-c:v mpeg2video -b:v 4M -g 12 -bf 2 -c:a ac3 -b:a 192k -f vob
mk hd.vob -f lavfi -i testsrc2=size=1920x1080:rate=25:duration=10 -c:v mpeg2video -b:v 15M -g 12 -bf 2 \
	-flags +ildct+ilme -an -f vob
mk vonly.vob -f lavfi -i testsrc2=size=720x576:rate=25:duration=10 -c:v mpeg2video -b:v 4M -g 12 -bf 2 -an -f vob
mk aonly.mpg -f lavfi -i sine=frequency=440:duration=10 -c:a mp2 -b:a 192k -f mpeg
mk h264.mpg -f lavfi -i testsrc2=size=720x576:rate=25:duration=10 -f lavfi -i sine=frequency=440:duration=10 \
	-c:v libx264 -preset ultrafast -g 12 -c:a mp2 -b:a 192k -f mpeg
mk long60.vob -f lavfi -i testsrc2=size=720x576:rate=25:duration=60 -f lavfi -i sine=frequency=440:duration=60 \
	-c:v mpeg2video -b:v 4M -g 12 -bf 2 -c:a mp2 -b:a 192k -f vob
mk b.vob -f lavfi -i testsrc2=size=720x576:rate=25:duration=8 -f lavfi -i sine=frequency=1000:duration=8 \
	-c:v mpeg2video -b:v 4M -g 12 -bf 2 -c:a mp2 -b:a 192k -f vob
[ -s "$M/ab.vob" ] || cat "$M/a.vob" "$M/b.vob" > "$M/ab.vob"

# ffmpeg's view of a file: "codec WxH duration"
info() {
	local f=$1 out v a d
	out=$("$F" -hide_banner -i "$f" 2>&1)
	v=$(echo "$out" | sed -n 's/.*Stream #[^:]*:[0-9]*[^:]*: Video: \([a-z0-9]*\).*, \([0-9]*x[0-9]*\)[ ,].*/\1 \2/p' | head -1)
	a=$(echo "$out" | sed -n 's/.*Stream #[^:]*:[0-9]*[^:]*: Audio: \([a-z0-9]*\).*/\1/p' | head -1)
	d=$(echo "$out" | sed -n 's/.*Duration: \([0-9:.]*\),.*/\1/p' | head -1)
	echo "$v|$a|$d"
}
secs() { # HH:MM:SS.ss -> seconds
	echo "$1" | awk -F: '{ print $1*3600 + $2*60 + $3 }'
}

# ---- remux ----
remux_check() { # file, expect-codec-video, expect-audio-codec ('none' for none), warnings allowed (0/1)
	local name=$1 vexp=$2 aexp=$3 warn_ok=${4:-0}
	local out="$WORK/out_${name%.*}.ts" r got res
	res=$("$WORK/ps_test" remux "$M/$name" "$out" 2>&1)
	r=$?
	echo "$res" | sed 's/^/    /' > "$WORK/log_${name%.*}.txt"
	if [ $r -ne 0 ]; then
		bad "remux $name rc=$r $(echo "$res" | tail -1)"
		return
	fi
	local tsok pcrok bytes
	tsok=$(echo "$res" | grep -o 'ts_mod188=0 bad_sync=0' | wc -l)
	pcrok=$(echo "$res" | grep -o 'pcr_back=0' | wc -l)
	bytes=$(echo "$res" | grep -o 'bytes_match=1 pes_match=1' | wc -l)
	local errs
	errs=$("$F" -v error -i "$out" -f null - 2>&1 | grep -c .)
	got=$(info "$out")
	local want_src
	want_src=$(info "$M/$name")
	local vgot agot dgot vwant awant dwant
	vgot=$(echo "$got" | cut -d'|' -f1); agot=$(echo "$got" | cut -d'|' -f2); dgot=$(echo "$got" | cut -d'|' -f3)
	vwant=$(echo "$want_src" | cut -d'|' -f1); awant=$(echo "$want_src" | cut -d'|' -f2); dwant=$(echo "$want_src" | cut -d'|' -f3)
	local dok=0
	if [ "$name" = ab.vob ]; then		# the sum of the two parts (ffmpeg reads the joined file short)
		dwant=$(awk -v a="$(secs "$(info "$M/a.vob" | cut -d'|' -f3)")" -v b="$(secs "$(info "$M/b.vob" | cut -d'|' -f3)")" \
			'BEGIN { printf "%02d:%02d:%06.3f", (a+b)/3600, ((a+b)%3600)/60, (a+b)%60 }')
	fi
	if [ -n "$dgot" ] && [ -n "$dwant" ]; then
		local dd
		dd=$(awk -v a="$(secs "$dgot")" -v b="$(secs "$dwant")" 'BEGIN { d = a - b; if (d < 0) d = -d; print (d <= 0.2) ? 1 : 0 }')
		[ "$dd" = 1 ] && dok=1
	fi
	local line="$name: $(echo "$res" | grep ts_bytes | cut -d' ' -f1-3) $(echo "$res" | grep pcr= | grep -o 'pcr_max_gap_ms=[0-9]*')"
	line="$line ffmpeg-msgs=$errs ours[v=$vgot a=$agot d=$dgot] src[v=$vwant a=$awant d=$dwant]"
	if [ "$tsok" = 1 ] && [ "$pcrok" = 1 ] && [ "$bytes" = 1 ] && [ "$vgot" = "$vwant" ] && [ "$agot" = "$awant" ] &&
	   [ $dok = 1 ] && { [ "$errs" = 0 ] || [ "$warn_ok" = 1 ]; }; then
		pass "remux $line"
	else
		bad "remux $line (ts=$tsok pcr=$pcrok bytes=$bytes dur=$dok)"
	fi
}
remux_check a.vob "mpeg2video" "mp2"
remux_check a_mpeg.mpg "mpeg2video" "mp2"
remux_check m1.mpg "mpeg1video" "mp2"
remux_check ac3.vob "mpeg2video" "ac3" 1
remux_check hd.vob "mpeg2video" "none"
remux_check vonly.vob "mpeg2video" "none"
remux_check aonly.mpg "none" "mp2"
remux_check h264.mpg "h264" "mp2"
remux_check long60.vob "mpeg2video" "mp2"
remux_check ab.vob "mpeg2video" "mp2" 1

# small buffers: the same bytes
r=$("$WORK/ps_test" remux "$M/a.vob" "$WORK/out_small.ts" 4096 | grep -c 'bytes_match=1 pes_match=1')
cmp -s "$WORK/out_small.ts" "$WORK/out_a.ts" && [ "$r" = 1 ] && pass "remux a.vob with 4 KB reads: same output" || bad "remux small reads differ"

# ---- a seek with a PCR pending (the read returned early, after a PSI): the first PCR after it is at the new position ----
gcc -std=gnu99 -Wall -Wextra -Werror -O1 -I"$SRC" -o "$WORK/pcr_seek_test" "$HERE/pcr_seek_test.c" "$SRC/tsmux.c" || exit 1
"$WORK/pcr_seek_test" "$M/a.vob" > "$WORK/pcr_seek.log" 2>&1 && pass "$(cat "$WORK/pcr_seek.log")" || bad "$(cat "$WORK/pcr_seek.log")"

# ---- seek (60 s file) ----
for ms in 0 10000 33333 59000; do
	res=$("$WORK/ps_test" seek "$M/long60.vob" $ms "$WORK/seek_$ms.ts" 2>&1)
	ret=$(echo "$res" | sed -n 's/.*seek_returned_ms=\([-0-9]*\).*/\1/p')
	seq=$(echo "$res" | sed -n 's/.*first_video_starts_with_seq=\([01]\).*/\1/p')
	dd=$((ret - ms))
	errs=$("$F" -v error -i "$WORK/seek_$ms.ts" -map 0:v -f null - 2>&1 | grep -c .)
	if [ "$seq" = 1 ] && [ $dd -ge 0 ] && [ $dd -le 1500 ] && [ "$errs" = 0 ]; then
		pass "seek $ms: returned $ret ms, video starts with a sequence header, video decodes clean"
	else
		bad "seek $ms: returned=$ret seq=$seq video-msgs=$errs"
	fi
done
# the seek data itself: all the audio the decoder gets after the seek (messages are reported, not failed)
echo "INFO seek 33333 audio messages from ffmpeg: $("$F" -v error -i "$WORK/seek_33333.ts" -map 0:a -f null - 2>&1 | grep -c .)"

# ---- fuzz (plain and sanitized) ----
for args in "a.vob 200 777" "h264.mpg 100 4242" "ac3.vob 100 99" "aonly.mpg 100 5" "m1.mpg 100 31337"; do
	set -- $args
	res=$(timeout 900 "$WORK/ps_test_asan" fuzz "$M/$1" "$2" "$3" "$WORK" 2>&1)
	r=$?
	if [ $r -eq 0 ] && echo "$res" | grep -q '^fuzz iterations='; then
		pass "fuzz $1 seed $3: $(echo "$res" | tail -1)"
	else
		bad "fuzz $1 seed $3 rc=$r: $(echo "$res" | tail -2 | tr '\n' ' ')"
	fi
done

# ---- sanitized remux and seek ----
r=$("$WORK/ps_test_asan" remux "$M/ab.vob" "$WORK/out_asan.ts" 2>&1 | grep -c 'bytes_match=1 pes_match=1')
s=$("$WORK/ps_test_asan" seek "$M/long60.vob" 33333 "$WORK/seek_asan.ts" 2>&1 | grep -c 'first_video_starts_with_seq=1')
[ "$r" = 1 ] && [ "$s" = 1 ] && pass "ASan/UBSan: remux ab.vob and seek 33333 clean" || bad "ASan/UBSan remux or seek"

echo "RESULT $([ $FAIL = 0 ] && echo ALL PASS || echo FAILURES)"
exit $FAIL
