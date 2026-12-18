#!/bin/bash
# 30: kernel: CIP + kernel/files + kernel/patches + boards/$BOARD/files + boards/$BOARD/patches (see kernel/README.md) (+ EXTRA_PATCHES, EXTRA_FRAG: optional, e.g. diagnostics) + firmware + initramfs (from 20-userspace) -> $OUT_DIR/kernel
. "$(dirname "$0")/lib.sh"; need make tar xz git "${KCROSS}gcc"
"$SDK_ROOT/scripts/00-fetch.sh"
[ -x "$OUT_DIR/rootfs/bin/busybox" ] || die "missing $OUT_DIR/rootfs — run 20-userspace.sh"
B="$BUILD_DIR/linux"; rm -rf "$B"; mkdir -p "$B"
tar -xJf "$DL_DIR/linux-cip-$CIP_VER.tar.xz" -C "$B" --strip-components=1
cd "$B"
# (1) new files, copied 1:1 (common, then the board overlay); (2) patches on the existing CIP files (common, then board)
for d in "$SDK_ROOT/kernel/files" "$BOARD_DIR/files"; do [ ! -d "$d" ] || cp -a "$d/." . || die "cannot copy $d"; done
for p in "$SDK_ROOT"/kernel/patches/0*.patch "$BOARD_DIR"/patches/0*.patch ${EXTRA_PATCHES:-}; do
    [ -e "$p" ] || continue; git apply --whitespace=nowarn "$p" || die "patch does not apply: $(basename "$p")"; done
log "kernel: $(find "$SDK_ROOT/kernel/files" -type f | wc -l) common + $(find "$BOARD_DIR/files" -type f 2>/dev/null | wc -l) $BOARD files, $(ls "$SDK_ROOT"/kernel/patches/0*.patch | wc -l) common + $(ls "$BOARD_DIR"/patches/0*.patch 2>/dev/null | wc -l) $BOARD patches OK"
# initramfs = tree from 20-userspace (rootfs/skeleton + binaries); the kernel sees it through a link
ln -sfn "$OUT_DIR/rootfs" arch/mips/ali-c3503d/rootfs
M=(make ARCH=mips CROSS_COMPILE="$KCROSS" KCFLAGS="$KFLAGS"
   HOSTCFLAGS="-Wall -Wmissing-prototypes -Wstrict-prototypes -O2 -fomit-frame-pointer -std=gnu89 $HOSTFLAGS_EXTRA")
"${M[@]}" -s "$BOARD_DEFCONFIG" >/dev/null
merge_frag .config "$SDK_ROOT/configs/kernel.frag"
[ ! -f "$BOARD_DIR/kernel.frag" ] || merge_frag .config "$BOARD_DIR/kernel.frag"
[ -z "${EXTRA_FRAG:-}" ] || merge_frag .config "$EXTRA_FRAG"   # optional: extra fragment (e.g. configs/debug-early.frag)
# files in out/rootfs belong to the builder: root in the cpio
printf 'CONFIG_INITRAMFS_ROOT_UID=%s\nCONFIG_INITRAMFS_ROOT_GID=%s\n' "$(id -u)" "$(id -g)" > "$BUILD_DIR/uid.frag"
merge_frag .config "$BUILD_DIR/uid.frag"; "${M[@]}" -s olddefconfig >/dev/null
"${M[@]}" -j"$JOBS" >"$BUILD_DIR/kernel.log" 2>&1 || { grep -E 'error|Error' "$BUILD_DIR/kernel.log" | head; die "kernel: build error (log: $BUILD_DIR/kernel.log)"; }
# Modules: built after vmlinux (modpost needs its symbols), the ones the board names go into the initramfs tree
# (/lib/modules, /etc/modules), then vmlinux is relinked so the initramfs holds them.
if grep -q '^CONFIG_MODULES=y' .config; then
    "${M[@]}" -j"$JOBS" modules >>"$BUILD_DIR/kernel.log" 2>&1 || { grep -E 'error|Error' "$BUILD_DIR/kernel.log" | head; die "kernel: modules build error (log: $BUILD_DIR/kernel.log)"; }
    # CONFIG_TRIM_UNUSED_KSYMS: export only what the built modules use (and configs/ksyms-keep.txt); build again, and
    # make sure no module lost a symbol (modpost: 'undefined!')
    if grep -q '^CONFIG_TRIM_UNUSED_KSYMS=y' .config; then
        n=$(scripts/adjust_autoksyms.sh "${KCROSS}nm" "$SDK_ROOT/configs/ksyms-keep.txt") || die "kernel: adjust_autoksyms failed"
        log "kernel: exports trimmed to the $n symbols the modules use, rebuilding"
        "${M[@]}" -j"$JOBS" >"$BUILD_DIR/kernel-trim.log" 2>&1 && "${M[@]}" -j"$JOBS" modules >>"$BUILD_DIR/kernel-trim.log" 2>&1 \
            || { grep -E 'error|Error' "$BUILD_DIR/kernel-trim.log" | head; die "kernel: build error after trimming (log: $BUILD_DIR/kernel-trim.log)"; }
        ! grep -E 'undefined!' "$BUILD_DIR/kernel-trim.log" || die "kernel: a module needs a symbol the trimmed kernel does not export"
        cat "$BUILD_DIR/kernel-trim.log" >> "$BUILD_DIR/kernel.log"
    fi
    KREL=$("${M[@]}" -s kernelrelease)
    rm -rf "$BUILD_DIR/modroot"
    "${M[@]}" -s modules_install INSTALL_MOD_PATH="$BUILD_DIR/modroot" INSTALL_MOD_STRIP=1 DEPMOD=true >>"$BUILD_DIR/kernel.log" 2>&1 || die "kernel: modules_install failed"
    python3 -I "$SDK_ROOT/scripts/pack-modules.py" "$BUILD_DIR/modroot" "$KREL" "$OUT_DIR/rootfs" "$BOARD_DIR/modules.list" "$DL_DIR/firmware" | sed 's/^/[sdk] /'
    "${M[@]}" -j"$JOBS" >>"$BUILD_DIR/kernel.log" 2>&1 || { grep -E 'error|Error' "$BUILD_DIR/kernel.log" | head; die "kernel: relink error (log: $BUILD_DIR/kernel.log)"; }
fi
K="$OUT_DIR/kernel"; mkdir -p "$K"
${KCROSS}objcopy -O binary vmlinux "$K/vmlinux.bin"; cp vmlinux System.map .config "$K/"
log "kernel OK: $K/vmlinux.bin ($(stat -c%s "$K/vmlinux.bin") B)"
