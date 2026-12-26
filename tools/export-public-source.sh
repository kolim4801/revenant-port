#!/bin/sh
set -eu
umask 022
repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out= ref=HEAD verify=0
while [ "$#" -gt 0 ]; do
    case $1 in
        --out|--ref) [ "$#" -ge 2 ] || { echo "Missing argument for $1" >&2; exit 1; }; opt=$1; shift; case $opt in --out) out=$1;; --ref) ref=$1;; esac;;
        --verify) verify=1;;
        *) echo "Unknown argument: $1" >&2; exit 1;;
    esac
    shift
done
[ -n "$out" ] || { echo 'Usage: export-public-source.sh --out DIR [--ref REF] [--verify]' >&2; exit 1; }
: "${GIT_AUTHOR_EMAIL:?GIT_AUTHOR_EMAIL is required}"
GIT_AUTHOR_NAME=${GIT_AUTHOR_NAME:-Good Old Games Dev}
GIT_COMMITTER_NAME=${GIT_COMMITTER_NAME:-$GIT_AUTHOR_NAME}
GIT_COMMITTER_EMAIL=${GIT_COMMITTER_EMAIL:-$GIT_AUTHOR_EMAIL}
export GIT_AUTHOR_NAME GIT_AUTHOR_EMAIL GIT_COMMITTER_NAME GIT_COMMITTER_EMAIL
[ ! -L "$out" ] || { echo 'Output must not be a symlink' >&2; exit 1; }
if [ -e "$out" ]; then
    [ -d "$out" ] && [ -z "$(ls -A -- "$out")" ] || { echo 'Output must be an empty directory' >&2; exit 1; }
fi
parent=$(dirname -- "$out")
base=$(basename -- "$out")
[ "$base" != . ] && [ "$base" != .. ] || { echo 'Invalid output directory' >&2; exit 1; }
work=$(mktemp -d "$parent/.${base}.export.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT HUP INT TERM
stage=$work/stage
mkdir "$stage"
git -C "$repo" archive --format=tar "$ref" > "$work/source.tar"
tar -xf "$work/source.tar" -C "$stage"
rm -rf -- "$stage/AGENTS.md" "$stage/BACKLOG.md" "$stage/DECISIONS.md" "$stage/ROADMAP.md"
if [ -d "$stage/manifests" ]; then
    find "$stage/manifests/." ! -name . -prune \
        ! -name .gitkeep ! -name gog-1.22l-en-installed.sha256 -exec rm -rf -- {} +
fi
if [ "$verify" -eq 1 ]; then
    if find "$stage" -type f \( -iname '*.rvr' -o -iname '*.rvi' -o -iname '*.rvm' -o -iname '*.i2d' -o -iname '*.i3d' -o -iname '*.s' -o -iname '*.smk' -o -iname '*.wav' -o -iname '*.mp3' -o -iname '*.ogg' -o -iname '*.bmp' -o -iname '*.png' -o -iname '*.jpg' -o -iname '*.jpeg' -o -iname '*.exe' -o -iname '*.dll' -o -iname '*.so' -o -iname '*.a' -o -iname '*.o' -o -iname '*.py' -o -iname '*.cpp' \) -print | grep -q .; then echo 'Forbidden file extension' >&2; exit 1; fi
    for name in README.md LICENSE LICENSE-docs LEGAL.md CREDITS.md THIRD_PARTY.md CHANGELOG.md CLEAN_ROOM.md; do
        [ -f "$stage/$name" ] || { echo "Missing required file: $name" >&2; exit 1; }
    done
    grep -qx 'REVENANT_PORT_CLEAN_ROOM_SOURCE' "$stage/CLEAN_ROOM.md"
    srv_pat='/srv/'"storage/"
    root_pat='/ro'"ot/"
    if grep -r -a -l -e "$srv_pat" -e "$root_pat" "$stage" > /dev/null; then echo 'Internal path found in source' >&2; exit 1; fi
fi
git -C "$stage" init -q -b main
git -C "$stage" add -A
ver=$(sed -n 's/^#define RVN_VERSION_STR "\(.*\)"/\1/p' "$stage/src/core/version.h")
[ -n "$ver" ] || { echo 'Missing RVN_VERSION_STR in src/core/version.h' >&2; exit 1; }
git -C "$stage" -c core.hooksPath=/dev/null commit -q -m "Release revenantport v$ver (clean-room C11 source)"
if [ -d "$out" ]; then rmdir -- "$out"; fi
mv -- "$stage" "$out"
