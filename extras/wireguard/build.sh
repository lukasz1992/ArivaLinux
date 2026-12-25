#!/bin/bash
# extras/wireguard: out-of-tree WireGuard module (wireguard-linux-compat, tagged release) for the C3503D kernel.
# Not part of the image: the result goes to extras/wireguard/out/ and is installed into the overlay (README.md).
#   extras/wireguard/build.sh                 KDIR=$BUILD_DIR/linux (default)
#   KDIR=/path/to/kernel/tree extras/wireguard/build.sh
# KDIR must be a built kernel tree: .config, include/generated, Module.symvers (30-kernel.sh leaves one in $BUILD_DIR/linux).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/../../scripts/lib.sh"          # SDK_ROOT, sdk.conf (KCROSS, KFLAGS, BUILD_DIR, DL_DIR, JOBS), log/die/need

WG_VER="1.0.20220627"                    # wireguard-linux-compat release tag v1.0.20220627
WG_NAME="wireguard-linux-compat-$WG_VER.tar.gz"
WG_URL="https://github.com/WireGuard/wireguard-linux-compat/archive/refs/tags/v$WG_VER.tar.gz"
WG_SHA256="7bd8ea9407804faad721a66affab1c9e5f190151420b807a8259bd24db9836d0"   # sha256 of that tarball (this file, not scripts/checksums.sha256)
KDIR="${KDIR:-$BUILD_DIR/linux}"
OUT="$HERE/out"
need make tar curl sha256sum patch "${KCROSS}strip" "${KCROSS}nm"

# 1) source: download (checksum) into $DL_DIR, unpack into a clean build tree
mkdir -p "$DL_DIR"
dst="$DL_DIR/$WG_NAME"
if [ ! -f "$dst" ] || [ "$(sha256sum "$dst" | cut -d' ' -f1)" != "$WG_SHA256" ]; then
    log "downloading $WG_NAME"
    curl -sS -L -f --retry 3 -o "$dst.part" "$WG_URL" && mv "$dst.part" "$dst"
fi
[ "$(sha256sum "$dst" | cut -d' ' -f1)" = "$WG_SHA256" ] || die "bad sha256 checksum: $WG_NAME"
W="$BUILD_DIR/wireguard"; rm -rf "$W"; mkdir -p "$W"
tar -xzf "$dst" -C "$W" --strip-components=1
SRC="$W/src"

# 2) patches for this kernel (none needed so far: the compat code is guarded by IS_ENABLED(CONFIG_IPV6))
for p in "$HERE"/patches/*.patch; do
    [ -e "$p" ] || continue
    log "patch: $(basename "$p")"
    (cd "$W" && patch -p1 -s --batch < "$p") || die "patch does not apply: $(basename "$p")"
done

# 3) the kernel tree must be built (symbols + headers of the same config)
for f in .config include/generated/autoconf.h Module.symvers; do
    [ -f "$KDIR/$f" ] || die "KDIR=$KDIR has no $f: build the kernel first (scripts/30-kernel.sh)"
done
for c in NET_UDP_TUNNEL NET_IP_TUNNEL DST_CACHE; do
    grep -q "^CONFIG_$c=y" "$KDIR/.config" || die "kernel needs CONFIG_$c=y (configs/kernel.frag)"
done
grep -q '^CONFIG_IPV6=y' "$KDIR/.config" && log "note: kernel has IPv6; the module still builds (IPv6 paths are compiled in)"
M=(make -C "$KDIR" ARCH=mips CROSS_COMPILE="$KCROSS" KCFLAGS="$KFLAGS")
KREL=$("${M[@]}" -s kernelrelease)
log "kernel $KREL in $KDIR, module from wireguard-linux-compat $WG_VER"

# 4) build (out-of-tree, compat headers come with the module's Kbuild)
"${M[@]}" M="$SRC" WIREGUARD_VERSION="$WG_VER" -j"$JOBS" modules >"$BUILD_DIR/wireguard.log" 2>&1 \
    || { grep -E 'error|Error|undefined' "$BUILD_DIR/wireguard.log" | head -30; die "wireguard: build error (log: $BUILD_DIR/wireguard.log)"; }
KO="$SRC/wireguard.ko"
[ -f "$KO" ] || die "wireguard.ko not produced (log: $BUILD_DIR/wireguard.log)"

# 5) symbols the module imports: 30-kernel.sh keeps them in the trimmed exports when WIREGUARD=on
"${KCROSS}nm" -u "$KO" | awk 'NF==2{print $2}' | grep -v -e '^__this_module$' -e '^_mcount$' -e '^_gp_disp$' -e '^__gnu_local_gp$' \
    | sort -u > "$HERE/ksyms.txt"
if grep -q -i -e 'ipv6' -e 'inet6' "$HERE/ksyms.txt"; then
    cat "$HERE/ksyms.txt"; die "wireguard imports IPv6 symbols: this kernel has no IPv6 (see ksyms.txt)"
fi
log "ksyms.txt: $(wc -l < "$HERE/ksyms.txt") symbols"

# 6) install layout (overlay: /lib/modules/<krel>/extra/wireguard.ko), stripped debug
rm -rf "$OUT"; D="$OUT/lib/modules/$KREL/extra"; mkdir -p "$D"
"${KCROSS}strip" --strip-debug -o "$D/wireguard.ko" "$KO"
log "wireguard.ko: $(stat -c%s "$D/wireguard.ko") B -> $D/wireguard.ko"
