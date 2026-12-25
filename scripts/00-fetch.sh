#!/bin/bash
# 00: fetching sources (with sha256 verification). Idempotent.
. "$(dirname "$0")/lib.sh"; need curl sha256sum
fetch "https://cdn.kernel.org/pub/linux/kernel/projects/cip/4.4/linux-cip-$CIP_VER.tar.xz" "linux-cip-$CIP_VER.tar.xz"
fetch "https://busybox.net/downloads/busybox-$BUSYBOX_VER.tar.bz2" "busybox-$BUSYBOX_VER.tar.bz2"
fetch "https://www.bearssl.org/gitweb/?p=BearSSL;a=snapshot;h=$BEARSSL_COMMIT;sf=tgz" "bearssl-$BEARSSL_VER.tar.gz"
# extras whose source is a directory of a newer kernel (extras/<name>/upstream): only when one of them is on
if needs_upstream; then
    fetch "https://cdn.kernel.org/pub/linux/kernel/v${UPSTREAM_VER%%.*}.x/linux-$UPSTREAM_VER.tar.xz" "linux-$UPSTREAM_VER.tar.xz"
fi
fetch "https://github.com/richfelker/musl-cross-make/archive/$MCM_COMMIT.tar.gz" "musl-cross-make-${MCM_COMMIT:0:7}.tar.gz"
FW="https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain"
for f in $(awk '$2 ~ /^firmware\//{print $2}' "$SDK_ROOT/scripts/checksums.sha256"); do
    fetch "$FW/${f#firmware/}?id=$FIRMWARE_TAG" "$f"
done
# firmware of the optional extras (extras/<name>/firmware.sha256): only for those in EXTRAS
for x in $EXTRAS; do
    [ -f "$SDK_ROOT/extras/$x/firmware.sha256" ] || continue
    for f in $(awk '{print $2}' "$SDK_ROOT/extras/$x/firmware.sha256"); do
        fetch "$FW/${f#firmware/}?id=$FIRMWARE_TAG" "$f"
    done
done
log "sources in $DL_DIR OK"
