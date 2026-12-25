#!/bin/bash
# Puts the kernel modules (the last 30-kernel.sh build: $BUILD_DIR/modroot, extras included) into the rootfs tree
# $OUT_DIR/rootfs.  Called by 30-kernel.sh after it built them and by 20-userspace.sh at its end, so that rebuilding only
# the userspace does not leave the rootfs (and the squashfs made from it) without modules.  Nothing to do (and no error)
# when there is no modroot yet: 30-kernel.sh has not run.
. "$(dirname "$0")/lib.sh"
[ -d "$BUILD_DIR/modroot/lib/modules" ] || { log "modules: no $BUILD_DIR/modroot yet (30-kernel.sh not run): none packed"; exit 0; }
KREL=$(ls "$BUILD_DIR/modroot/lib/modules" | head -n1)
# the board's list + the list of every extra that is switched on (EXTRAS): its module and firmware go into the image only then
lists=("$BOARD_DIR/modules.list")
for x in $EXTRAS; do [ ! -f "$SDK_ROOT/extras/$x/modules.list" ] || lists+=("$SDK_ROOT/extras/$x/modules.list"); done
python3 -I "$SDK_ROOT/scripts/pack-modules.py" "$BUILD_DIR/modroot" "$KREL" "$OUT_DIR/rootfs" "$DL_DIR/firmware" "${lists[@]}" | sed 's/^/[sdk] /'
[ "${PIPESTATUS[0]}" = 0 ] || die "pack-modules failed"
