#!/bin/sh
set -eu
umask 022
LC_ALL=C
export LC_ALL
repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
version= out= x86_client= x86_editor= arm_client= arm_editor= src= skip_x86=0 skip_arm=0 skip_src=0
while [ "$#" -gt 0 ]; do
    case $1 in
        --version|--out|--x86-client|--x86-editor|--arm64-client|--arm64-editor|--src-dir)
            [ "$#" -ge 2 ] || { echo "Missing argument for $1" >&2; exit 1; }; opt=$1; shift
            case $opt in --version) version=$1;; --out) out=$1;; --x86-client) x86_client=$1;; --x86-editor) x86_editor=$1;; --arm64-client) arm_client=$1;; --arm64-editor) arm_editor=$1;; --src-dir) src=$1;; esac;;
        --skip-x86) skip_x86=1;; --skip-arm64) skip_arm=1;; --skip-src) skip_src=1;;
        *) echo "Unknown argument: $1" >&2; exit 1;;
    esac
    shift
done
[ -n "$version" ] && [ -n "$out" ] || { echo 'Usage: make-release.sh --version VER --out DIR [options]' >&2; exit 1; }
case $version in *[!A-Za-z0-9._+-]*|.|..) echo 'Invalid version' >&2; exit 1;; esac
[ -d "$out" ] && [ ! -L "$out" ] || { echo 'Output must be an existing directory' >&2; exit 1; }
out=$(CDPATH= cd -- "$out" && pwd)
SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-$(git -C "$repo" log -1 --format=%ct 2>/dev/null || printf 0)}
case $SOURCE_DATE_EPOCH in ''|*[!0-9]*) echo 'Invalid SOURCE_DATE_EPOCH' >&2; exit 1;; esac
work=$(mktemp -d "$out/.release.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT HUP INT TERM
mkdir "$work/tree" "$work/archives"
docs='LICENSE LICENSE-docs LEGAL.md README.md CHANGELOG.md CREDITS.md THIRD_PARTY.md CLEAN_ROOM.md'
audit_tree() {
    if find "$1" ! -type f ! -type d -print | grep -q .; then echo 'Symlink or special file in archive' >&2; exit 1; fi
    if find "$1" -type f \( -iname '*.rvr' -o -iname '*.rvi' -o -iname '*.rvm' -o -iname '*.i2d' -o -iname '*.i3d' -o -iname '*.s' -o -iname '*.smk' -o -iname '*.wav' -o -iname '*.mp3' -o -iname '*.ogg' -o -iname '*.bmp' -o -iname '*.png' -o -iname '*.jpg' -o -iname '*.jpeg' -o -iname '*.exe' -o -iname '*.dll' -o -iname '*.so' -o -iname '*.a' -o -iname '*.o' -o -iname '*.py' -o -iname '*.cpp' \) -print | grep -q .; then echo 'Forbidden file extension' >&2; exit 1; fi
}
pack() {
    name=$1
    audit_tree "$work/tree/$name"
    find "$work/tree/$name" -type d -exec chmod 755 {} +
    find "$work/tree/$name" -type f -perm -u+x -exec chmod 755 {} +
    find "$work/tree/$name" -type f ! -perm -u+x -exec chmod 644 {} +
    tar -C "$work/tree" --sort=name --format=gnu --owner=0 --group=0 --numeric-owner --mtime="@$SOURCE_DATE_EPOCH" -cf "$work/archive.tar" "$name"
    tar -tf "$work/archive.tar" > "$work/members"
    if grep -E '(^|/)\.\.(/|$)|^/' "$work/members" > /dev/null; then echo 'Unsafe archive member' >&2; exit 1; fi
    tar -tvf "$work/archive.tar" > "$work/verbose"
    if grep -v '^[d-]' "$work/verbose" > /dev/null; then echo 'Unsafe archive member type' >&2; exit 1; fi
    gzip -9n < "$work/archive.tar" > "$work/archives/$name.tar.gz"
    rm -rf -- "$work/tree/$name"
}
make_binary() {
    arch=$1 client=$2 editor=$3 stripper=$4
    [ -f "$client" ] && [ -f "$editor" ] || { echo "Missing $arch binaries" >&2; exit 1; }
    for bin in "$client" "$editor"; do
        description=$(file -bL -- "$bin")
        case $arch:$description in x86_64:*x86-64*|aarch64:*aarch64*|aarch64:*ARM\ aarch64*) :;; *) echo "Wrong architecture: $bin ($description)" >&2; exit 1;; esac
    done
    name=revenant-native-port-$version-linux-$arch
    mkdir "$work/tree/$name"
    for doc in $docs; do install -m 644 -- "$repo/$doc" "$work/tree/$name/$doc"; done
    install -m 755 -- "$client" "$work/tree/$name/revenantport"
    install -m 755 -- "$editor" "$work/tree/$name/revenant-editor"
    mkdir -p "$work/tree/$name/tools/install" "$work/tree/$name/manifests"
    install -m 755 -- "$repo/tools/install/revenantport-install.sh" "$work/tree/$name/tools/install/revenantport-install.sh"
    install -m 755 -- "$repo/tools/install.sh" "$work/tree/$name/install.sh"
    install -m 644 -- "$repo/manifests/gog-1.22l-en-installed.sha256" "$work/tree/$name/manifests/gog-1.22l-en-installed.sha256"
    "$stripper" "$work/tree/$name/revenantport" "$work/tree/$name/revenant-editor"
    pack "$name"
}
if [ "$skip_x86" -eq 0 ]; then make_binary x86_64 "$x86_client" "$x86_editor" strip; fi
if [ "$skip_arm" -eq 0 ]; then
    arm_strip=
    for candidate in aarch64-linux-musl-strip aarch64-linux-gnu-strip llvm-strip; do if command -v "$candidate" > /dev/null 2>&1; then arm_strip=$candidate; break; fi; done
    [ -n "$arm_strip" ] || { echo 'No aarch64 strip tool found' >&2; exit 1; }
    make_binary aarch64 "$arm_client" "$arm_editor" "$arm_strip"
fi
if [ "$skip_src" -eq 0 ]; then
    name=revenantport-$version-src
    mkdir "$work/tree/$name"
    if [ -n "$src" ]; then
        [ -d "$src" ] || { echo 'Source directory does not exist' >&2; exit 1; }
        tar -C "$src" --exclude='./.git' -cf "$work/source.tar" .
    else
        : "${GIT_AUTHOR_EMAIL:?GIT_AUTHOR_EMAIL is required when --src-dir is omitted}"
        GIT_AUTHOR_NAME="${GIT_AUTHOR_NAME:-Good Old Games Dev}" \
        GIT_AUTHOR_EMAIL="$GIT_AUTHOR_EMAIL" \
            sh "$repo/tools/export-public-source.sh" --out "$work/exported-src" --verify
        tar -C "$work/exported-src" --exclude='./.git' -cf "$work/source.tar" .
    fi
    tar -xf "$work/source.tar" -C "$work/tree/$name"
    grep -qx 'REVENANT_PORT_CLEAN_ROOM_SOURCE' "$work/tree/$name/CLEAN_ROOM.md"
    pack "$name"
fi
set -- "$work/archives/"*.tar.gz
[ -f "$1" ] || { echo 'No archives selected' >&2; exit 1; }
(cd "$work/archives" && sha256sum -- ./*.tar.gz | sed 's|  \./|  |' > "revenant-native-port-$version-SHA256SUMS.txt")
for artifact in "$work/archives/"*; do mv -f -- "$artifact" "$out/"; done
