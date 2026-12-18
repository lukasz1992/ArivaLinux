#!/bin/bash
# verify-kernel-tree.sh - checks the kernel layer (kernel/README.md) without building anything:
#   * kernel/files and boards/$BOARD/files only ADD files (no path that exists in the CIP tree),
#   * kernel/patches only change files that exist in CIP (no new/deleted/renamed files, nothing from files/),
#   * boards/$BOARD/patches change CIP files or files from kernel/files (never board files: those are edited in place),
#   * every patch applies cleanly (git apply, no fuzz) onto CIP + files, in order.
# Options:
#   -k DIR            keep the resulting tree in DIR (must not exist); default: a temporary directory, removed
#   -c REF            also compare the tree with a reference: REF is either a kernel tree (directory with a Makefile)
#                     or a directory of an older patch series (REF/*.patch applied onto plain CIP; with -b BREF also
#                     BREF/*.patch after it); compared with diff -r and the file modes/types (find -printf %m %y)
#   -b BREF           board patches of the reference series (with -c)
# e.g. scripts/verify-kernel-tree.sh -c backups/old-kernel-patches/patches-kernel -b backups/old-kernel-patches/boards-ferguson-ariva54-patches
. "$(dirname "$0")/lib.sh"; need tar xz git diff find
KEEP="" REF="" BREF=""
while getopts k:c:b: o; do case $o in k) KEEP=$OPTARG;; c) REF=$(realpath "$OPTARG");; b) BREF=$(realpath "$OPTARG");; *) die "usage: $0 [-k DIR] [-c REF [-b BREF]]";; esac; done
"$SDK_ROOT/scripts/00-fetch.sh" >/dev/null
W=$(mktemp -d "${TMPDIR:-/tmp}/verify-kernel.XXXXXX"); trap 'rm -rf "$W"' EXIT
CF="$SDK_ROOT/kernel/files" CP="$SDK_ROOT/kernel/patches" BF="$BOARD_DIR/files" BP="$BOARD_DIR/patches"
fail=0; bad() { printf '\033[1;31m[verify]\033[0m %s\n' "$*" >&2; fail=1; }

mkdir "$W/cip"; tar -xJf "$DL_DIR/linux-cip-$CIP_VER.tar.xz" -C "$W/cip" --strip-components=1
(cd "$W/cip" && find . -mindepth 1 \( -type f -o -type l \) -printf '%P\n' | sort) > "$W/cip.list"
lsfiles() { [ -d "$1" ] && (cd "$1" && find . -mindepth 1 ! -type d -printf '%P\n' | sort) || true; }
lsfiles "$CF" > "$W/cf.list"; lsfiles "$BF" > "$W/bf.list"
comm -12 "$W/cip.list" "$W/cf.list" | sed 's/^/kernel\/files overrides a CIP file: /' > "$W/err"
comm -12 "$W/cip.list" "$W/bf.list" | sed "s|^|boards/$BOARD/files overrides a CIP file: |" >> "$W/err"
comm -12 "$W/cf.list" "$W/bf.list" | sed "s|^|boards/$BOARD/files overrides a kernel/files file (patch it instead): |" >> "$W/err"
while read -r l; do bad "$l"; done < "$W/err"

# paths a patch touches; flags new/deleted/renamed/mode changes
check_patch() { # patch allowed-list what
    local p=$1 ok=$2 f
    grep -qE '^(new file mode|deleted file mode|rename from|copy from|old mode|GIT binary patch)' "$p" \
        && bad "$(basename "$p"): adds/deletes/renames files or changes modes (new files belong in files/)"
    sed -n 's|^diff --git a/\([^ ]*\) b/.*|\1|p' "$p" | sort -u | while read -r f; do
        grep -qxF "$f" "$ok" || echo "$(basename "$p"): $f is not a $3 file"
    done > "$W/perr"; while read -r l; do bad "$l"; done < "$W/perr"
}
for p in "$CP"/0*.patch; do [ -e "$p" ] && check_patch "$p" "$W/cip.list" "CIP"; done
sort -u "$W/cip.list" "$W/cf.list" > "$W/cipcf.list"
for p in "$BP"/0*.patch; do [ -e "$p" ] && check_patch "$p" "$W/cipcf.list" "CIP or kernel/files"; done

T=${KEEP:-$W/new}; [ ! -e "$T" ] || die "$T exists"
cp -a "$W/cip" "$T"
for d in "$CF" "$BF"; do [ ! -d "$d" ] || cp -a "$d/." "$T/"; done
n=0; for p in "$CP"/0*.patch "$BP"/0*.patch; do
    [ -e "$p" ] || continue; n=$((n+1))
    (cd "$T" && git apply --whitespace=nowarn "$p") || bad "does not apply: ${p#"$SDK_ROOT"/}"
done
log "verify: $(wc -l < "$W/cf.list") common + $(wc -l < "$W/bf.list") $BOARD files, $n patches -> $T"

if [ -n "$REF" ]; then
    if [ -f "$REF/Makefile" ]; then R=$REF; else
        R=$W/ref; cp -a "$W/cip" "$R"
        for p in "$REF"/0*.patch ${BREF:+"$BREF"/0*.patch}; do (cd "$R" && git apply --whitespace=nowarn "$p") || die "reference patch does not apply: $p"; done
    fi
    diff -r --no-dereference "$R" "$T" > "$W/diff" || { head -40 "$W/diff" >&2; bad "tree differs from the reference ($(grep -c '' "$W/diff") lines of diff)"; }
    (cd "$R" && find . -printf '%m %y %P\n' | sort -k3) > "$W/ref.modes"; (cd "$T" && find . -printf '%m %y %P\n' | sort -k3) > "$W/new.modes"
    diff "$W/ref.modes" "$W/new.modes" > "$W/mdiff" || { head -20 "$W/mdiff" >&2; bad "file modes/types differ from the reference"; }
    [ $fail = 1 ] || log "verify: identical to the reference (diff -r and modes)"
fi
[ $fail = 0 ] || die "verify: FAILED"
log "verify: OK"
