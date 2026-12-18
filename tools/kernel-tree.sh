#!/bin/bash
# kernel-tree.sh DIR [BOARD] - a git tree of the kernel to work on the kernel layer (kernel/README.md).
# Commits, in the order scripts/30-kernel.sh applies them:
#   pristine                       linux-cip-$CIP_VER                           (branch `pristine`)
#   "SDK files: kernel/files"      the common new files, one commit             (tag sdk-files)
#   kernel/patches/0*.patch        one commit each (git am)
#   "SDK files: boards/B/files"    the board's new files, one commit            (tag sdk-board-files)
#   boards/B/patches/0*.patch      one commit each
# Change the commits (rebase -i, commit --fixup, amend the two "SDK files" commits for new/changed files), then
# write everything back with  tools/export-kernel-patches.sh DIR [BOARD]
. "$(dirname "$0")/../scripts/lib.sh"; need git tar xz
DIR=${1:?usage: kernel-tree.sh DIR [BOARD]}; BOARD=${2:-$BOARD}
BDIR="$SDK_ROOT/boards/$BOARD"; [ -f "$BDIR/board.conf" ] || die "unknown board $BOARD"
[ ! -e "$DIR/.git" ] || die "$DIR already holds a git tree"
"$SDK_ROOT/scripts/00-fetch.sh"
mkdir -p "$DIR"; tar -xJf "$DL_DIR/linux-cip-$CIP_VER.tar.xz" -C "$DIR" --strip-components=1
cd "$DIR"
git init -q; git config user.name "${GIT_AUTHOR_NAME:-ALiLinux SDK}"; git config user.email "${GIT_AUTHOR_EMAIL:-sdk@localhost}"
git add -A; git commit -q -m "pristine: linux-cip-$CIP_VER"; git branch pristine
files_commit() { # dir subject tag
    [ -d "$1" ] && cp -a "$1/." . ; git add -A; git commit -q --allow-empty -m "$2"; git tag -f "$3" >/dev/null
}
files_commit "$SDK_ROOT/kernel/files" "SDK files: kernel/files" sdk-files
for p in "$SDK_ROOT"/kernel/patches/0*.patch; do [ -e "$p" ] || continue; git am -q --whitespace=nowarn "$p" || die "git am failed: $(basename "$p")"; done
files_commit "$BDIR/files" "SDK files: boards/$BOARD/files" sdk-board-files
for p in "$BDIR"/patches/0*.patch; do [ -e "$p" ] || continue; git am -q --whitespace=nowarn "$p" || die "git am failed: $(basename "$p")"; done
log "kernel tree $DIR: $(git rev-list --count pristine..HEAD) commits on pristine (2 'SDK files' + patches)"
