#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu

SELF_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd -P)
if [ -d "$SELF_DIR/../../manifests" ]; then
    REPO_ROOT=$(CDPATH='' cd -- "$SELF_DIR/../.." && pwd -P)
elif [ -d "$SELF_DIR/manifests" ]; then
    REPO_ROOT=$SELF_DIR
else
    REPO_ROOT=$(pwd -P)
fi

usage() {
    cat <<'USAGE'
Usage: revenantport-install.sh --source PATH [options]
       revenantport-install.sh --uninstall [--dest DIR]

  --source PATH        Unpacked GOG data or offline installer EXE (RVN_SOURCE)
  --dest DIR           Data directory (RVN_DATA_DIR)
  --bindir DIR         Binary directory (RVN_BIN_DIR)
  --prebuilt           Install revenantport and revenant-editor
  --manifest FILE      SHA-256 manifest for the unpacked tree
  --resolution WxH     Initial window size (default 640x480)
  --fullscreen         Enable fullscreen in new settings
  --uninstall          Remove data from a marked installation
  --yes, -y, --non-interactive
                       Proceed without an interactive prompt
  --help, -h           Show this help
USAGE
}

fail() {
    printf '%s\n' "$2" >&2
    exit "$1"
}

validate_rel_path() {
    case $1 in
        ''|/*|*/|*[[:cntrl:]]*) return 1 ;;
    esac
    case /$1/ in
        */../*|*/./*) return 1 ;;
    esac
}

reject_symlinks() {
    cur=$1
    components=$2
    while [ -n "$components" ]; do
        cur=$cur/${components%%/*}
        [ ! -L "$cur" ] || fail 1 "Symlink in path: $cur"
        case $components in
            */*) components=${components#*/} ;;
            *) break ;;
        esac
    done
}

# Resolve an existing directory or a path whose trailing directories are missing.
resolve_dir() (
    if [ -d "$1" ]; then
        CDPATH='' cd -- "$1" && pwd -P
        exit
    fi
    [ ! -e "$1" ] && [ ! -L "$1" ] || exit 1
    parent=$(resolve_dir "$(dirname -- "$1")") || exit 1
    leaf=$(basename -- "$1") || exit 1
    case $leaf in
        .) printf '%s\n' "$parent" ;;
        ..) dirname -- "$parent" ;;
        *) printf '%s/%s\n' "${parent%/}" "$leaf" ;;
    esac
)

source_path=${RVN_SOURCE:-}
dest=${RVN_DATA_DIR:-${XDG_DATA_HOME:-$HOME/.local/share}/revenantport}
bindir=${RVN_BIN_DIR:-$HOME/.local/bin}
manifest=$REPO_ROOT/manifests/gog-1.22l-en-installed.sha256
resolution=640x480
fullscreen=0
prebuilt=0
uninstall=0
yes=0

while [ "$#" -gt 0 ]; do
    case $1 in
        --source|--dest|--bindir|--manifest|--resolution)
            [ "$#" -ge 2 ] && [ -n "$2" ] || fail 2 "Missing value for $1"
            case $1 in
                --source) source_path=$2 ;;
                --dest) dest=$2 ;;
                --bindir) bindir=$2 ;;
                --manifest) manifest=$2 ;;
                --resolution) resolution=$2 ;;
            esac
            shift 2
            ;;
        --prebuilt) prebuilt=1; shift ;;
        --fullscreen) fullscreen=1; shift ;;
        --uninstall) uninstall=1; shift ;;
        --yes|-y|--non-interactive) yes=1; shift ;;
        --help|-h) usage; exit 0 ;;
        *) fail 2 "Unknown option: $1" ;;
    esac
done

case $resolution in
    *x*) width=${resolution%x*}; height=${resolution##*x} ;;
    *) fail 2 "Invalid resolution: $resolution" ;;
esac
for dimension in "$width" "$height"; do
    case $dimension in
        ''|*[!0123456789]*) fail 2 "Invalid resolution: $resolution" ;;
        *[123456789]*) ;;
        *) fail 2 "Invalid resolution: $resolution" ;;
    esac
done

case $dest in /*) ;; *) dest=./$dest ;; esac
resolved_dest=$(resolve_dir "$dest") || fail 1 "Invalid data directory: $dest"
dest=$resolved_dest
[ "$dest" != / ] || fail 2 "The data directory cannot be the filesystem root"
marker=$dest/.rvn-installed-by-revenantport
ini=$dest/revenant.ini

if [ "$uninstall" -eq 1 ]; then
    [ -f "$marker" ] && [ ! -L "$marker" ] ||
        fail 1 "Installation marker missing: $marker"
    LC_ALL=C tr -d '\000' < "$marker" | cmp -s "$marker" - ||
        fail 1 'Invalid installation marker'
    while IFS= read -r rel || [ -n "$rel" ]; do
        [ -n "$rel" ] || continue
        validate_rel_path "$rel" || fail 1 "Invalid installed path: $rel"
        case $rel in
            revenant.ini|revenant.ini/*|.rvn-installed-by-revenantport|.rvn-installed-by-revenantport/*)
                fail 1 "Invalid installed path: $rel" ;;
            */*) reject_symlinks "$dest" "${rel%/*}" ;;
        esac
    done < "$marker"
    while IFS= read -r rel || [ -n "$rel" ]; do
        [ -n "$rel" ] || continue
        rm -f -- "$dest/$rel"
        dir=$(dirname -- "$dest/$rel")
        while :; do
            case $dir in "$dest"/*) ;; *) break ;; esac
            rmdir -- "$dir" 2>/dev/null || break
            dir=$(dirname -- "$dir")
        done
    done < "$marker"
    rm -f -- "$marker"
    exit 0
fi

[ -n "$source_path" ] || fail 2 'Specify --source PATH or set RVN_SOURCE'
case $source_path in /*) ;; *) source_path=$PWD/$source_path ;; esac
case $manifest in /*) ;; *) manifest=$PWD/$manifest ;; esac
[ -f "$manifest" ] || fail 1 "Manifest missing: $manifest"
command -v sha256sum >/dev/null 2>&1 || fail 3 'Missing dependency: sha256sum'

extract_dir=
list_file=
marker_tmp=
cleanup() {
    if [ -n "$marker_tmp" ]; then rm -f -- "$marker_tmp" || :; fi
    if [ -n "$list_file" ]; then rm -f -- "$list_file" || :; fi
    if [ -n "$extract_dir" ]; then rm -rf -- "$extract_dir" || :; fi
}
trap cleanup 0
trap 'exit 1' HUP INT TERM
temp_base=${TMPDIR:-$HOME}

if [ -d "$source_path" ]; then
    src_root=$(resolve_dir "$source_path") || fail 1 "Cannot read source: $source_path"
    case $dest/ in "${src_root%/}"/*) fail 2 'The data directory overlaps the source' ;; esac
    case $src_root/ in "$dest"/*) fail 2 'The data directory overlaps the source' ;; esac
else
    [ -f "$source_path" ] || fail 1 "Source missing: $source_path"
    case $source_path in
        *.[eE][xX][eE]) ;;
        *) fail 2 "Expected a source directory or EXE: $source_path" ;;
    esac
    source_parent=$(resolve_dir "$(dirname -- "$source_path")") ||
        fail 1 "Cannot read source: $source_path"
    case $source_parent/ in "$dest"/*) fail 2 'The data directory contains the source EXE' ;; esac
    command -v innoextract >/dev/null 2>&1 || fail 3 'Missing dependency: innoextract'
    extract_dir=$(mktemp -d -- "$temp_base/.rvn-extract.XXXXXX") ||
        fail 1 'Cannot create extraction directory'
    src_root=$extract_dir
    innoextract --extract --output-dir "$src_root" "$source_path" ||
        fail 1 "Cannot extract source: $source_path"
fi

list_file=$(mktemp -- "$temp_base/.rvn-manifest.XXXXXX") ||
    fail 1 'Cannot create manifest path list'
LC_ALL=C tr -d '\000' < "$manifest" | cmp -s "$manifest" - ||
    fail 1 'Malformed SHA-256 manifest'
while IFS= read -r line || [ -n "$line" ]; do
    case $line in ''|\#*) continue ;; esac
    hash=${line%% *}
    case $hash in
        *[!0123456789abcdefABCDEF]*) fail 1 'Malformed SHA-256 manifest' ;;
    esac
    [ "${#hash}" -eq 64 ] || fail 1 'Malformed SHA-256 manifest'
    case $line in
        "$hash  "*) rel=${line#"$hash  "} ;;
        "$hash *"*) rel=${line#"$hash *"} ;;
        *) fail 1 'Malformed SHA-256 manifest' ;;
    esac
    rel=${rel#./}
    validate_rel_path "$rel" || fail 1 "Invalid manifest path: $rel"
    reject_symlinks "$src_root" "$rel"
    [ -f "$src_root/$rel" ] && [ ! -L "$src_root/$rel" ] ||
        fail 1 "Manifest path is not a regular file: $rel"
    printf '%s\n' "$rel"
done < "$manifest" > "$list_file"

(cd "$src_root" && sha256sum -c "$manifest") || fail 1 'SHA-256 verification failed'

if [ "$prebuilt" -eq 1 ]; then
    for binary in revenantport revenant-editor; do
        if [ -f "$REPO_ROOT/$binary" ]; then
            binary_path=$REPO_ROOT/$binary
        elif [ -f "$REPO_ROOT/bin/$binary" ]; then
            binary_path=$REPO_ROOT/bin/$binary
        else
            fail 1 "Prebuilt binary missing: $binary"
        fi
        case $binary in
            revenantport) client_path=$binary_path ;;
            revenant-editor) editor_path=$binary_path ;;
        esac
    done
    case $bindir in /*) ;; *) bindir=./$bindir ;; esac
    resolved_bindir=$(resolve_dir "$bindir") || fail 1 "Invalid binary directory: $bindir"
    bindir=$resolved_bindir
    case $bindir/ in "$src_root"/*) fail 2 'The binary directory overlaps the source' ;; esac
fi

if [ "$yes" -eq 0 ] && [ -t 0 ]; then
    printf 'Install Revenant data in %s? [y/N] ' "$dest" >&2
    IFS= read -r answer || answer=
    case $answer in y|Y|yes|YES|Yes) ;; *) exit 0 ;; esac
fi

if [ -d "$dest" ]; then
    dest_entries=$(ls -Aq -- "$dest" 2>/dev/null) || fail 1 "Cannot read destination: $dest"
    if [ -n "$dest_entries" ]; then
        [ -f "$marker" ] && [ ! -L "$marker" ] ||
            fail 2 'Destination is non-empty and not managed by revenantport'
    fi
fi
while IFS= read -r rel; do
    case $rel in
        revenant.ini|.rvn-installed-by-revenantport) continue ;;
        revenant.ini/*|.rvn-installed-by-revenantport/*) fail 1 "Invalid manifest path: $rel" ;;
    esac
    reject_symlinks "$dest" "$rel"
    [ ! -e "$dest/$rel" ] || [ -f "$dest/$rel" ] ||
        fail 1 "Invalid destination file: $dest/$rel"
done < "$list_file"

mkdir -p -- "$dest"
marker_tmp=$(mktemp -- "$dest/.rvn-installed-by-revenantport.XXXXXX") ||
    fail 1 'Cannot create installation marker'
while IFS= read -r rel; do
    case $rel in revenant.ini|.rvn-installed-by-revenantport) continue ;; esac
    mkdir -p -- "$(dirname -- "$dest/$rel")"
    cp -p -- "$src_root/$rel" "$dest/$rel"
    printf '%s\n' "$rel"
done < "$list_file" > "$marker_tmp"
mv -f -- "$marker_tmp" "$marker"
marker_tmp=

if [ ! -e "$ini" ] && [ ! -L "$ini" ]; then
    cat > "$ini" <<EOF_INI
[video]
width = $width
height = $height
fullscreen = $fullscreen
renderer = auto

[audio]
master_vol = 80
music_vol = 70
EOF_INI
fi

if [ "$prebuilt" -eq 1 ]; then
    mkdir -p -- "$bindir"
    install -m 755 -- "$client_path" "$bindir/revenantport"
    install -m 755 -- "$editor_path" "$bindir/revenant-editor"
fi
