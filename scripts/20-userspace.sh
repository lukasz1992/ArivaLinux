#!/bin/bash
# 20: userspace (static PIE, musl): busybox, programs from userspace/*/ + rootfs/skeleton -> $OUT_DIR/rootfs (initramfs tree)
# Note: this stage precedes 30-kernel.sh; if the modules of an earlier kernel build exist, they are packed in at the end.
. "$(dirname "$0")/lib.sh"; need make tar bzip2 readelf openssl
"$SDK_ROOT/scripts/00-fetch.sh"; make_cc
R="$OUT_DIR/rootfs"; rm -rf "$R"; mkdir -p "$R/bin" "$R/sbin"
src="$BUILD_DIR/busybox-$BUSYBOX_VER"; rm -rf "$src"; mkdir -p "$BUILD_DIR"
tar -xjf "$DL_DIR/busybox-$BUSYBOX_VER.tar.bz2" -C "$BUILD_DIR"
cd "$src"
make -s defconfig >/dev/null; merge_frag .config "$SDK_ROOT/configs/busybox.frag"
(set +o pipefail; yes "" | make -s oldconfig >/dev/null)
make -j"$JOBS" CROSS_COMPILE="$TC/bin/$MUSL_PREFIX" CC="$SDK_CC" AR="$TC/bin/${MUSL_PREFIX}gcc-ar" HOSTCC=gcc busybox >"$BUILD_DIR/busybox.log" 2>&1 \
    || { tail -30 "$BUILD_DIR/busybox.log"; die "busybox: build error"; }
cp busybox "$R/bin/busybox"; make -s busybox.links >/dev/null 2>&1; cp busybox.links "$BUILD_DIR/busybox.links" || die "busybox: no busybox.links"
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
    case " $USERSPACE_SKIP " in *" $n "*) log "userspace: $n skipped (USERSPACE_SKIP)"; continue ;; esac
    case " $USERSPACE_DIAG " in *" $n "*) o="$DIAG";; esac      # diagnostic tools: built, not in the image
    log "userspace: $n${o#$R/bin}"
    make -C "$d" CC="$SDK_CC" OUT="$o" BEARSSL="$BS" install && make -C "$d" clean >/dev/null || die "userspace: $n: build error"
done
# layout: /sbin = daemons (PID 1 initd and what it or the user starts for good), /bin = clients, tools, busybox.
# Every userspace/*/ installs into bin/; the daemons are moved here, one list.
for d in initd modalias networkd aliplayerd diskd pvrd; do [ ! -e "$R/bin/$d" ] || mv "$R/bin/$d" "$R/sbin/$d"; done
[ -x "$R/sbin/initd" ] || die "no sbin/initd: the kernel starts it (rdinit=/sbin/initd)"
# no MIPS16 anywhere in the image: it faults on this CPU (SIGBUS at the first MIPS16 instruction); readelf shows it in the flags
for b in "$R"/bin/* "$R"/sbin/*; do [ -f "$b" ] && [ ! -L "$b" ] || continue
    ! readelf -h "$b" 2>/dev/null | grep -q 'Flags:.*mips16' || die "$b contains MIPS16 code (it faults on this CPU)"; done
# strip: the binaries are read by the kernel from the squashfs; the checks above ran on the unstripped files
for b in "$R"/bin/* "$R"/sbin/* "$DIAG"/*; do [ -e "$b" ] || continue; [ -L "$b" ] || "$TC/bin/${MUSL_PREFIX}strip" $SDK_STRIP "$b" || die "strip failed: $b"; done
# initramfs tree: skeleton, links for applets invoked by path (exec from init/telnetd and from the kernel),
# empty directories, the root password hash in /etc/passwd (MD5-crypt; salt derived from the password = reproducible image)
cp -a "$SDK_ROOT/rootfs/skeleton/." "$R/"
[ ! -d "$BOARD_DIR/rootfs" ] || cp -a "$BOARD_DIR/rootfs/." "$R/"      # board overlay (files only this board has)
printf '%s\n' "${BOARD_HOSTNAME:-alilinux}" > "$R/etc/hostname"             # generated at build time, not a fixed file
# busybox is built with FEATURE_SH_STANDALONE + PREFER_APPLETS (BUSYBOX_EXEC_PATH=/proc/self/exe): hush, xargs, find -exec, time,
# timeout... run an applet by its name without any file, and TAB completion lists the applets from the binary.  So only what other
# programs execute BY PATH needs a link: /bin/sh (shebangs, the login shell in /etc/passwd, musl system()/popen()) and /bin/login
# (initd: the UART console, telnetd).  Anything else that a script of yours runs by full path (#!/usr/bin/env, /bin/ls from a C
# program): add its name to BB_LINKS.  The full list of applets is in $BUILD_DIR/busybox.links.
BB_LINKS=" sh login "
while read -r l; do
    n="${l##*/}"; d="${l%/*}"; d="${d#/}"
    case "$BB_LINKS" in *" $n "*) ;; *) continue ;; esac
    [ -e "$R/$d/$n" ] || [ -L "$R/$d/$n" ] && continue
    mkdir -p "$R/$d"; t=busybox; [ "$d" = bin ] || t="$(echo "$d" | sed 's|[^/][^/]*|..|g')/bin/busybox"
    ln -s "$t" "$R/$d/$n"
done < "$BUILD_DIR/busybox.links"
mkdir -p "$R/proc" "$R/sys" "$R/dev" "$R/mnt" "$R/tmp" "$R/run" "$R/var/log" "$R/root"
chmod -R go-w "$R"; chmod 700 "$R/root"
# the password hash is in /etc/passwd (busybox without shadow support, and without SHA crypt: MD5-crypt $1$); empty: no password
if [ -n "$ROOT_PASSWORD" ]; then
    salt=$(printf 'alilinux:%s' "$ROOT_PASSWORD" | sha256sum | cut -c1-8)
    hash=$(openssl passwd -1 -salt "$salt" "$ROOT_PASSWORD")
    sed -i "s|^root::|root:${hash}:|" "$R/etc/passwd"
    grep -q '^root:\$1\$' "$R/etc/passwd" || die "root password: the hash did not get into /etc/passwd"
fi
log "rootfs OK: $(cd "$R" && find . -type f | sort | tr '\n' ' ')"
"$SDK_ROOT/scripts/pack-modules.sh"          # modules of the last kernel build (if any): the rootfs is wiped at the start
