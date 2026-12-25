#!/bin/bash
# 10: toolchain musl (userland). Prebuilt ($MUSL_TC) -> nothing to do; missing -> build musl-cross-make.
. "$(dirname "$0")/lib.sh"; need make tar curl readelf
if have_musl_tc; then log "toolchain $TC: present"; exit 0; fi
log "building musl-cross-make (GCC 16.2 + binutils 2.47 + musl) — this will take a while"
mkdir -p "$BUILD_DIR"
avail=$(df -BG --output=avail "$BUILD_DIR" 2>/dev/null | tail -1 | tr -dc 0-9 || echo 0)
[ "${avail:-0}" -ge 12 ] || die "not enough space in BUILD_DIR=$BUILD_DIR (${avail:-?} GB < 12 GB): point BUILD_DIR to a disk"
"$SDK_ROOT/scripts/00-fetch.sh"
src="$BUILD_DIR/mcm"; rm -rf "$src"; mkdir -p "$src"
tar -xzf "$DL_DIR/musl-cross-make-${MCM_COMMIT:0:7}.tar.gz" -C "$src" --strip-components=1
cp -r "$SDK_ROOT"/toolchain/patches/* "$src/patches/"; cp "$SDK_ROOT"/toolchain/hashes/* "$src/hashes/"
sed -e "s|^OUTPUT = .*|OUTPUT = $MUSL_TC|" -e "s| -march=native -mtune=native||" "$SDK_ROOT/toolchain/config.mak.example" > "$src/config.mak"
cat >> "$src/config.mak" <<EOF
GNU_SITE = https://ftp.gnu.org/gnu
GCC_SITE = https://gcc.gnu.org/pub/gcc/releases
BINUTILS_SITE = https://sourceware.org/pub/binutils/releases
EOF
make -C "$src" -j"$JOBS" && make -C "$src" install
# strip the installed toolchain: host executables/shared objects fully, target libraries/objects of debug info only
# (a full strip would break archives and crt*.o)
log "stripping the toolchain in $MUSL_TC"
find "$MUSL_TC" -type f \( -perm -u+x -o -name '*.so*' \) ! -name '*.a' ! -name '*.o' | while read -r f; do
    [ "$(head -c4 "$f" 2>/dev/null | od -An -c | tr -d ' ')" = '177ELF' ] || continue
    readelf -h "$f" 2>/dev/null | grep -q 'Machine:.*MIPS' && continue   # target binaries (e.g. musl ld.so): handled below
    strip --strip-unneeded "$f" 2>/dev/null || true
done
find "$MUSL_TC" -type f \( -name '*.a' -o -name '*.o' \) -exec "$MUSL_TC/bin/${MUSL_PREFIX}strip" --strip-debug {} + 2>/dev/null || true
find "$MUSL_TC" -type f -name '*.so*' -exec "$MUSL_TC/bin/${MUSL_PREFIX}strip" --strip-unneeded {} + 2>/dev/null || true
# the build tree (GCC, binutils, musl sources and objects, several GB) is not needed once installed; KEEP_TC_BUILD=1 keeps it
if [ "${KEEP_TC_BUILD:-0}" != 1 ]; then
    [ -x "$MUSL_TC/bin/${MUSL_PREFIX}gcc" ] || die "toolchain not installed in $MUSL_TC, build tree kept in $src"
    log "removing the toolchain build tree $src"
    rm -rf "$src"
fi
log "toolchain $MUSL_TC: installed"
