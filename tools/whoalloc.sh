#!/bin/sh
# Names the places in the kernel's line "alloc: at +X ra +Y, stack: +Z ..." (kernel/patches/0017).
#   tools/whoalloc.sh PROGRAM-WITH-SYMBOLS alloc: at +1234 ra +5678, stack: +9abc ...
# PROGRAM-WITH-SYMBOLS: the same sources and flags as in the image, linked without -s (and best with -g).
# ADDR2LINE=mipsel-linux-musl-addr2line, READELF=mipsel-linux-musl-readelf (on the PATH by default).
elf=$1; shift
[ -f "$elf" ] || { echo "usage: $0 ELF alloc: ..." >&2; exit 1; }
addr2line=${ADDR2LINE:-mipsel-linux-musl-addr2line}
# the offsets are from the start of the executable segment
text=$(${READELF:-mipsel-linux-musl-readelf} -lW "$elf" | awk '$1 == "LOAD" && / E / { print $3; exit }')
for w in "$@"; do
	case $w in
	+ffff*) ;;		# not in the text (a register that held something else)
	+*) w=${w%,}; printf '%-8s ' "$w"; $addr2line -f -p -i -e "$elf" "$(printf '%x' $((text + 0x${w#+})))" ;;
	esac
done
