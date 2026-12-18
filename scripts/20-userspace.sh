#!/bin/bash
# 20: userspace (static PIE, musl): busybox, programs from userspace/*/ + rootfs/skeleton -> $OUT_DIR/rootfs (initramfs tree)
# Note: initramfs is compiled into vmlinux, so this stage precedes 30-kernel.sh.
. "$(dirname "$0")/lib.sh"; need make tar bzip2 readelf openssl
"$SDK_ROOT/scripts/00-fetch.sh"; make_cc
R="$OUT_DIR/rootfs"; rm -rf "$R"; mkdir -p "$R/bin" "$R/sbin"
src="$BUILD_DIR/busybox-$BUSYBOX_VER"; rm -rf "$src"; mkdir -p "$BUILD_DIR"
tar -xjf "$DL_DIR/busybox-$BUSYBOX_VER.tar.bz2" -C "$BUILD_DIR"
cd "$src"
make -s defconfig >/dev/null; merge_frag .config "$SDK_ROOT/configs/busybox.frag"; (set +o pipefail; yes "" | make -s oldconfig >/dev/null)
make -j"$JOBS" CROSS_COMPILE="$TC/bin/$MUSL_PREFIX" CC="$SDK_CC" AR="$TC/bin/${MUSL_PREFIX}gcc-ar" HOSTCC=gcc busybox >"$BUILD_DIR/busybox.log" 2>&1 \
    || { tail -30 "$BUILD_DIR/busybox.log"; die "busybox: build error"; }
cp busybox "$R/bin/busybox"
# BearSSL (static library for programs from userspace/)
# (the snapshot's top directory is BearSSL-<commit>: unpacked into bearssl-$BEARSSL_VER whatever it is called)
BS="$BUILD_DIR/bearssl-$BEARSSL_VER"; rm -rf "$BS"; mkdir -p "$BS"; tar -xzf "$DL_DIR/bearssl-$BEARSSL_VER.tar.gz" -C "$BS" --strip-components=1
( cd "$BS" && for c in $(find src -name '*.c'); do o="obj/${c#src/}"; o="${o%.c}.o"; mkdir -p "${o%/*}"
      "$SDK_CC" -c -Iinc -Isrc "$c" -o "$o" || exit 1; done && "$TC/bin/${MUSL_PREFIX}ar" rcs libbearssl.a $(find obj -name '*.o') ) \
    || die "BearSSL: build error"
DIAG="$OUT_DIR/diag"; rm -rf "$DIAG"; mkdir -p "$DIAG"
for d in "$SDK_ROOT"/userspace/*/; do
    [ -f "$d/Makefile" ] || continue
    n=$(basename "$d"); o="$R/bin"
    case " $USERSPACE_DIAG " in *" $n "*) o="$DIAG";; esac      # diagnostic tools: built, not in the image
    log "userspace: $n${o#$R/bin}"
    make -C "$d" CC="$SDK_CC" OUT="$o" BEARSSL="$BS" install && make -C "$d" clean >/dev/null || die "userspace: $n: build error"
done
# layout: /sbin = daemons (PID 1 initd and what it or the user starts for good), /bin = clients, tools, busybox.
# Every userspace/*/ installs into bin/; the daemons are moved here, one list.
for d in initd networkd aliplayerd diskd pvrd; do [ ! -e "$R/bin/$d" ] || mv "$R/bin/$d" "$R/sbin/$d"; done
[ -x "$R/sbin/initd" ] || die "no sbin/initd: the kernel starts it (rdinit=/sbin/initd)"
# strip: the binaries live in RAM (initramfs); the checks above ran on the unstripped files
for b in "$R"/bin/* "$R"/sbin/* "$DIAG"/*; do [ -e "$b" ] || continue; [ -L "$b" ] || "$TC/bin/${MUSL_PREFIX}strip" $SDK_STRIP "$b" || die "strip failed: $b"; done
# initramfs tree: skeleton, links for applets invoked by path (exec from init/telnetd and from the kernel),
# empty directories, /etc/shadow (SHA-512 hash; salt derived from the password = reproducible image)
cp -a "$SDK_ROOT/rootfs/skeleton/." "$R/"
[ ! -d "$BOARD_DIR/rootfs" ] || cp -a "$BOARD_DIR/rootfs/." "$R/"      # board overlay (files only this board has)
printf '%s\n' "${BOARD_HOSTNAME:-alilinux}" > "$R/etc/hostname"             # generated at build time, not a fixed file
for a in sh login reboot mount umount; do ln -s busybox "$R/bin/$a"; done
mkdir -p "$R/proc" "$R/sys" "$R/dev" "$R/mnt" "$R/tmp" "$R/run" "$R/var/log" "$R/root"
chmod -R go-w "$R"; chmod 700 "$R/root"
if [ -n "$ROOT_PASSWORD" ]; then
    salt=$(printf 'alilinux:%s' "$ROOT_PASSWORD" | sha256sum | cut -c1-16)
    hash=$(openssl passwd -6 -salt "$salt" "$ROOT_PASSWORD")
else
    hash=""                                  # empty field: busybox login does not ask for a password
fi
printf 'root:%s:20000:0:99999:7:::\n' "$hash" > "$R/etc/shadow"
chmod 600 "$R/etc/shadow"
log "rootfs OK: $(cd "$R" && find . -type f | sort | tr '\n' ' ')"
