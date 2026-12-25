#!/bin/bash
# extras/build.sh DRIVER [clean] [make variables...] - build an out-of-tree driver of extras/ (ntfs, rtl8xxxu)
# against the SDK kernel, e.g.  extras/build.sh rtl8xxxu RTL8XXXU_CHIPS="8188f 8192e"
#
# The kernel tree is the one scripts/30-kernel.sh left in $BUILD_DIR/linux (override with KDIR=...): it must have been
# built (vmlinux + Module.symvers).  The sources are copied to $BUILD_DIR/extras/DRIVER and built there, so the driver
# repository stays clean; the stripped modules (what goes on the box) end up in $OUT_DIR/extras/DRIVER/.
#
# scripts/30-kernel.sh builds the drivers named in EXTRAS (sdk.conf) by itself, with this script, and installs them
# into the module tree (modules.list then picks what goes into the initramfs); run it by hand for a quick rebuild.
#
# CONFIG_TRIM_UNUSED_KSYMS: the SDK kernel exports only the symbols its modules use.  After the build this script
# writes $OUT_DIR/extras/DRIVER/ksyms.txt (every kernel symbol the modules import; 30-kernel.sh adds these to the kept
# exports) and fails if the kernel does not export one of them (the module would not load: "Unknown symbol") -- the
# kernel was built without this driver in EXTRAS: add it and run scripts/30-kernel.sh.  KSYMS_CHECK=0: only list them
# (30-kernel.sh, first pass on the untrimmed kernel).  Symbols one module of the driver exports to another are not
# listed.
set -e
. "$(dirname "${BASH_SOURCE[0]}")/../scripts/lib.sh"      # sdk.conf, upstream_src
DRV="${1:?usage: extras/build.sh DRIVER [clean] [VAR=value...]}"; shift
SRC="$SDK_ROOT/extras/$DRV"
# sources: extras/DRIVER/upstream (the directory of the linux-$UPSTREAM_VER tarball the driver is taken from) +
# extras/DRIVER/patches/*.patch (what the 4.4 kernel needs, new files included), or plain sources with a Makefile in
# extras/DRIVER itself
[ -f "$SRC/upstream" ] || [ -f "$SRC/Makefile" ] || { echo "extras/build.sh: no driver $DRV" >&2; exit 1; }
KDIR="${KDIR:-$BUILD_DIR/linux}"
OBJ="${OBJ:-$BUILD_DIR/extras/$DRV}"
DEST="$OUT_DIR/extras/$DRV"
if [ "${1:-}" = clean ]; then rm -rf "$OBJ" "$OBJ.src" "$DEST"; exit 0; fi
[ -f "$KDIR/Module.symvers" ] || { echo "extras/build.sh: $KDIR is not a built kernel tree (run scripts/30-kernel.sh)" >&2; exit 1; }
M=(make -C "$KDIR" ARCH=mips CROSS_COMPILE="$KCROSS" KCFLAGS="$KFLAGS" M="$OBJ" "$@")
mkdir -p "$OBJ"
SRCDIR="$SRC"
if [ -f "$SRC/upstream" ]; then SRCDIR="$OBJ.src"; upstream_src "$DRV" "$SRCDIR"; fi
# copy the sources (not .git); build products in $OBJ are kept, so make rebuilds only what changed
rsync -a --delete --exclude=.git --filter="P *.o" --filter="P *.ko" --filter="P .*.cmd" --filter="P *.mod*" \
      --filter="P ids-*.h" --filter="P build.log" --filter="P Module.symvers" --filter="P modules.order" \
      --filter="P .tmp_versions" "$SRCDIR/" "$OBJ/"
"${M[@]}" -k -j"$JOBS" modules > "$OBJ/build.log" 2>&1 || true
grep -E 'error|warning' "$OBJ/build.log" | grep -v '^WARNING: ".*" \[.*\] undefined!$' || true   # undefined: listed below
mods=$(sed "s|.*/||; s|\.o$|.ko|; s|^|$OBJ/|" "$OBJ/modules.order" 2>/dev/null)
[ -n "$mods" ] && ! grep -qE '(error|Error)[: ]' "$OBJ/build.log" || { echo "extras/build.sh: $DRV: build failed (log: $OBJ/build.log)" >&2; exit 1; }
rm -rf "$DEST"; mkdir -p "$DEST"
for k in $mods; do
    [ -f "$k" ] || { echo "extras/build.sh: missing $k" >&2; exit 1; }
    "${KCROSS}strip" --strip-unneeded -R .comment -R .pdr -R .mdebug.abi32 -R .gnu.attributes -o "$DEST/${k##*/}" "$k"
    printf '  %-24s %7d B file, text/data/bss %s\n' "${k##*/}" "$(stat -c%s "$DEST/${k##*/}")" \
        "$("${KCROSS}size" "$k" | awk 'NR==2{print $1"/"$2"/"$3}')"
done
# kernel symbols the modules import (not those one module of the driver exports to another)
for k in $mods; do "${KCROSS}nm" "$k" | awk '$NF ~ /^__ksymtab_/ {s=$NF; sub(/^__ksymtab_/, "", s); print s}'; done | sort -u > "$OBJ/own-exports"
for k in $mods; do "${KCROSS}nm" -u "$k" | awk '{print $2}'; done | sort -u | comm -23 - "$OBJ/own-exports" > "$DEST/ksyms.txt"
miss=$(awk '{print $2}' "$KDIR/Module.symvers" | sort -u | comm -23 "$DEST/ksyms.txt" -)
echo "extras/build.sh: $DRV: modules in $DEST"
if [ -n "$miss" ] && [ "${KSYMS_CHECK:-1}" != 0 ]; then
    echo "extras/build.sh: $DRV: the kernel does not export $(echo "$miss" | wc -l) symbols the modules need" \
         "(add $DRV to EXTRAS in sdk.conf and run scripts/30-kernel.sh):" >&2
    echo "$miss" | sed 's/^/    /' >&2
    exit 1
fi
