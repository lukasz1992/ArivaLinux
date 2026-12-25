#!/bin/bash
# 30: kernel: CIP + kernel/files + kernel/patches + boards/$BOARD/files + boards/$BOARD/patches (see kernel/README.md) (+ EXTRA_PATCHES, EXTRA_FRAG: optional, e.g. diagnostics) + modules (+ EXTRAS, extras/build.sh) into the rootfs tree (from 20-userspace) -> $OUT_DIR/kernel
. "$(dirname "$0")/lib.sh"; need make tar xz git "${KCROSS}gcc"
"$SDK_ROOT/scripts/00-fetch.sh"
[ -x "$OUT_DIR/rootfs/bin/busybox" ] || die "missing $OUT_DIR/rootfs — run 20-userspace.sh"
B="$BUILD_DIR/linux"; rm -rf "$B"; mkdir -p "$B"
tar -xJf "$DL_DIR/linux-cip-$CIP_VER.tar.xz" -C "$B" --strip-components=1
cd "$B"
# (1) new files, copied 1:1 (common, then the board overlay); (2) patches on the existing CIP files (common, then board)
for d in "$SDK_ROOT/kernel/files" "$BOARD_DIR/files"; do [ ! -d "$d" ] || cp -a "$d/." . || die "cannot copy $d"; done
# OPT_NTFS=1: NTFS is built into the kernel like FAT.  the source is fs/ntfs of Linux $UPSTREAM_VER (upstream_src); the compat patch
# (extras/ntfs/patches: compat/, reduced Makefile, stub headers, NTFS_SDK #ifs) makes it build on 4.4 without MMU and
# replaces the old fs/ntfs of 4.4 (CONFIG_NTFS_FS=y in configs/ntfs.frag)
if [ "${OPT_NTFS:-0}" = 1 ]; then
    upstream_src ntfs "$B/fs/ntfs"
fi
# OPT_EXFAT=1: the same with extras/exfat; 4.4 has no exFAT, so its lines in fs/Kconfig and fs/Makefile are added
if [ "${OPT_EXFAT:-0}" = 1 ]; then
    upstream_src exfat "$B/fs/exfat"
    sed -i '/^source "fs\/fat\/Kconfig"$/a source "fs/exfat/Kconfig"' fs/Kconfig
    sed -i '/^obj-$(CONFIG_FAT_FS)/a obj-$(CONFIG_EXFAT_FS)\t\t+= exfat/' fs/Makefile
    grep -q fs/exfat/Kconfig fs/Kconfig && grep -q CONFIG_EXFAT_FS fs/Makefile || die "extras/exfat: fs/Kconfig, fs/Makefile not changed"
fi
for p in "$SDK_ROOT"/kernel/patches/0*.patch "$BOARD_DIR"/patches/0*.patch ${EXTRA_PATCHES:-}; do
    [ -e "$p" ] || continue; GIT_CEILING_DIRECTORIES="$(dirname "$B")" git apply --whitespace=nowarn "$p" || die "patch does not apply: $(basename "$p")"; done
log "kernel: $(find "$SDK_ROOT/kernel/files" -type f | wc -l) common + $(find "$BOARD_DIR/files" -type f 2>/dev/null | wc -l) $BOARD files, $(ls "$SDK_ROOT"/kernel/patches/0*.patch | wc -l) common + $(ls "$BOARD_DIR"/patches/0*.patch 2>/dev/null | wc -l) $BOARD patches OK"
# No initramfs: the kernel mounts the squashfs "rootfs" (after the maincode chunk, docs/rootfs-layout.md) as / and runs
# /sbin/initd, which puts the jffs2 overlay on top.  The tree from 20-userspace ($OUT_DIR/rootfs) becomes that squashfs
# (90-abs.sh); the modules go into it below.
M=(make ARCH=mips CROSS_COMPILE="$KCROSS" KCFLAGS="$KFLAGS"
   HOSTCFLAGS="-Wall -Wmissing-prototypes -Wstrict-prototypes -O2 -fomit-frame-pointer -std=gnu89 $HOSTFLAGS_EXTRA")
"${M[@]}" -s "$BOARD_DEFCONFIG" >/dev/null
merge_frag .config "$SDK_ROOT/configs/kernel.frag"
[ "${OPT_NTFS:-0}" != 1 ] || merge_frag .config "$SDK_ROOT/configs/ntfs.frag"
[ "${OPT_EXFAT:-0}" != 1 ] || merge_frag .config "$SDK_ROOT/configs/exfat.frag"
[ "${OPT_WIREGUARD:-0}" != 1 ] || merge_frag .config "$SDK_ROOT/configs/wireguard.frag"
[ ! -f "$BOARD_DIR/kernel.frag" ] || merge_frag .config "$BOARD_DIR/kernel.frag"
[ -z "${EXTRA_FRAG:-}" ] || merge_frag .config "$EXTRA_FRAG"   # optional: extra fragment (e.g. configs/debug-early.frag)
"${M[@]}" -s olddefconfig >/dev/null
"${M[@]}" -j"$JOBS" >"$BUILD_DIR/kernel.log" 2>&1 || { grep -E 'error|Error' "$BUILD_DIR/kernel.log" | head; die "kernel: build error (log: $BUILD_DIR/kernel.log)"; }
# Modules: built after vmlinux (modpost needs its symbols), the ones the board names go into the initramfs tree
# (/lib/modules), then vmlinux is relinked so the initramfs holds them.
if grep -q '^CONFIG_MODULES=y' .config; then
    "${M[@]}" -j"$JOBS" modules >>"$BUILD_DIR/kernel.log" 2>&1 || { grep -E 'error|Error' "$BUILD_DIR/kernel.log" | head; die "kernel: modules build error (log: $BUILD_DIR/kernel.log)"; }
    # CONFIG_TRIM_UNUSED_KSYMS: export only what the built modules use (+ configs/ksyms-keep.txt), build again, and make
    # sure no module lost a symbol (modpost: 'undefined!')
    # out-of-tree drivers (EXTRAS): a first build on the untrimmed kernel only lists the symbols they import
    keep="$BUILD_DIR/ksyms-keep.txt"; cp "$SDK_ROOT/configs/ksyms-keep.txt" "$keep"
    [ "${OPT_WIREGUARD:-0}" != 1 ] || cat "$SDK_ROOT/extras/wireguard/ksyms.txt" >> "$keep"
    for x in $EXTRAS; do
        KSYMS_CHECK=0 "$SDK_ROOT/extras/build.sh" "$x" >"$BUILD_DIR/extras-$x.log" 2>&1 || { tail -15 "$BUILD_DIR/extras-$x.log"; die "kernel: extras/$x does not build"; }
        cat "$OUT_DIR/extras/$x/ksyms.txt" >> "$keep"
    done
    if grep -q '^CONFIG_TRIM_UNUSED_KSYMS=y' .config; then
        n=$(scripts/adjust_autoksyms.sh "${KCROSS}nm" "$keep") || die "kernel: adjust_autoksyms failed"
        log "kernel: exports trimmed to the $n symbols the modules use, rebuilding"
        "${M[@]}" -j"$JOBS" >"$BUILD_DIR/kernel-trim.log" 2>&1 && "${M[@]}" -j"$JOBS" modules >>"$BUILD_DIR/kernel-trim.log" 2>&1 \
            || { grep -E 'error|Error' "$BUILD_DIR/kernel-trim.log" | head; die "kernel: build error after trimming (log: $BUILD_DIR/kernel-trim.log)"; }
        ! grep -E 'undefined!' "$BUILD_DIR/kernel-trim.log" || die "kernel: a module needs a symbol the trimmed kernel does not export"
        cat "$BUILD_DIR/kernel-trim.log" >> "$BUILD_DIR/kernel.log"
    fi
    KREL=$("${M[@]}" -s kernelrelease)
    rm -rf "$BUILD_DIR/modroot"
    "${M[@]}" -s modules_install INSTALL_MOD_PATH="$BUILD_DIR/modroot" INSTALL_MOD_STRIP=1 DEPMOD=true >>"$BUILD_DIR/kernel.log" 2>&1 || die "kernel: modules_install failed"
    # the EXTRAS again, now against the final (trimmed) kernel: fails if it does not export a symbol they need
    for x in $EXTRAS; do
        "$SDK_ROOT/extras/build.sh" "$x" | sed 's/^/[sdk] /' || die "kernel: extras/$x"
        mkdir -p "$BUILD_DIR/modroot/lib/modules/$KREL/extra"
        cp "$OUT_DIR/extras/$x/"*.ko "$BUILD_DIR/modroot/lib/modules/$KREL/extra/"
    done
    "$SDK_ROOT/scripts/pack-modules.sh" || die "kernel: pack-modules failed"      # also run at the end of 20-userspace.sh
fi
K="$OUT_DIR/kernel"; mkdir -p "$K"
${KCROSS}objcopy -O binary vmlinux "$K/vmlinux.bin"; cp vmlinux System.map .config "$K/"
log "kernel OK: $K/vmlinux.bin ($(stat -c%s "$K/vmlinux.bin") B)"
