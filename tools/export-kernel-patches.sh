#!/bin/bash
# Export a kernel tree made by tools/kernel-tree.sh back into the SDK (layout: kernel/README.md):
#   commit "SDK files: kernel/files"           -> kernel/files/        (the files it adds, as they are at that commit)
#   commits up to "SDK files: boards/B/files"  -> kernel/patches/      (renumbered 0001.. in commit order)
#   commit "SDK files: boards/B/files"         -> boards/B/files/
#   the commits after it                       -> boards/B/patches/
# Refuses patches that add, delete or rename files (new files go into a files/ commit) and common patches that touch
# a file of kernel/files (change the file in the files commit instead).  Run scripts/verify-kernel-tree.sh afterwards.
# usage: export-kernel-patches.sh KERNEL_TREE [BOARD]
set -euo pipefail
K=${1:?kernel tree}; BOARD=${2:-ferguson-ariva54}
SDK="$(cd "$(dirname "$0")/.." && pwd)"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
g() { git -C "$K" "$@"; }
cf=$(g log --format=%H --grep='^SDK files: kernel/files$' pristine..HEAD); bf=$(g log --format=%H --grep="^SDK files: boards/$BOARD/files\$" pristine..HEAD)
[ -n "$cf" ] && [ -n "$bf" ] || { echo "no 'SDK files' commits in $K (made by tools/kernel-tree.sh?)" >&2; exit 1; }
g merge-base --is-ancestor "$cf" "$bf" || { echo "the kernel/files commit must come before the board files commit" >&2; exit 1; }
[ "$(g rev-list --count pristine.."$cf")" = 1 ] || { echo "the kernel/files commit must be the first after pristine" >&2; exit 1; }
# new files must only be added by the two files commits
for c in $(g rev-list "$cf..$bf^"; g rev-list "$bf..HEAD"); do
    bad=$(g diff-tree --no-commit-id -r -M --diff-filter=ADRCT --name-status "$c")
    [ -z "$bad" ] || { echo "commit $(g log -1 --format='%h %s' "$c") adds/deletes/renames files (put them in a files commit):" >&2; echo "$bad" >&2; exit 1; }
done
g diff-tree --no-commit-id -r --name-only "$cf" | sort > "$T/cf.list"
for c in $(g rev-list "$cf".."$bf"^); do
    hit=$(g diff-tree --no-commit-id -r --name-only "$c" | sort | comm -12 - "$T/cf.list")
    [ -z "$hit" ] || { echo "common commit $(g log -1 --format='%h %s' "$c") changes kernel/files content ($hit): fold it into the files commit" >&2; exit 1; }
done
export_files() { # commit dest
    rm -rf "$2"; mkdir -p "$2"
    g diff-tree --no-commit-id -r --diff-filter=AM --name-only -z "$1" | (cd "$K" && xargs -0 -r git archive --format=tar "$1" --) | tar -xf - -C "$2"
}
export_patches() { # range dest
    rm -rf "$T/p"; mkdir "$T/p"; g -c core.abbrev=8 format-patch -q --zero-commit -U2 --minimal -N --no-signature "$1" -o "$T/p"
    rm -rf "$2"; mkdir -p "$2"; for f in "$T"/p/0*.patch; do [ -e "$f" ] && cp "$f" "$2/"; done; ls "$2" | wc -l
}
export_files "$cf" "$SDK/kernel/files"
export_files "$bf" "$SDK/boards/$BOARD/files"
n=$(export_patches "$cf..$bf^" "$SDK/kernel/patches")
m=$(export_patches "$bf..HEAD" "$SDK/boards/$BOARD/patches")
echo "exported: kernel/files $(wc -l < "$T/cf.list") files, $n common patches; boards/$BOARD/files, $m board patches"
