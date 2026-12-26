#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu

SELF_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd -P)
REPO_ROOT=$(CDPATH='' cd -- "$SELF_DIR/.." && pwd -P)
work=$(mktemp -d "${TMPDIR:-$PWD}/rvn-inst.XXXXXX")
trap 'rm -rf -- "$work"' 0
trap 'exit 1' HUP INT TERM

for script in "$REPO_ROOT/tools/install.sh" "$REPO_ROOT/tools/install/revenantport-install.sh"; do
    "$script" --help > "$work/help"
    grep -q '^Usage:' "$work/help"
done

source_dir=$work/source
dest=$work/data
manifest=$work/fixture.sha256
installer=$REPO_ROOT/tools/install.sh
mkdir -p "$source_dir/subdir"
printf '%s\n' ABC > "$source_dir/first"
printf '%s\n' DEF > "$source_dir/subdir/second"
printf '%s\n' unlisted > "$source_dir/extra-unlisted.txt"
(cd "$source_dir" && sha256sum ./first && sha256sum -b ./subdir/second) > "$manifest"

"$installer" --source "$source_dir" --dest "$dest" \
    --manifest "$manifest" --yes --resolution 800x600
[ -f "$dest/.rvn-installed-by-revenantport" ]
[ ! -e "$dest/extra-unlisted.txt" ]
ini=$dest/revenant.ini
grep -qx 'width = 800' "$ini"
grep -qx 'height = 600' "$ini"
(cd "$source_dir" && sha256sum -c "$manifest")
(cd "$dest" && sha256sum -c "$manifest")

release=$work/release
bindir=$work/bin
mkdir -p "$release/tools/install" "$release/manifests" "$release/bin"
cp "$REPO_ROOT/tools/install/revenantport-install.sh" "$release/tools/install/"
printf '#!/bin/sh\nexit 0\n' > "$release/revenantport"
printf '#!/bin/sh\nexit 0\n' > "$release/bin/revenant-editor"
chmod 755 "$release/revenantport" "$release/bin/revenant-editor"

"$release/tools/install/revenantport-install.sh" --source "$source_dir" \
    --dest "$dest" --manifest "$manifest" --bindir "$bindir" --prebuilt --yes
[ -x "$bindir/revenantport" ]
[ -x "$bindir/revenant-editor" ]
cmp "$release/revenantport" "$bindir/revenantport"
cmp "$release/bin/revenant-editor" "$bindir/revenant-editor"
grep -qx 'width = 800' "$ini"

expect_install_failure() {
    status=0
    "$installer" --source "$source_dir" --dest "$2" --manifest "$manifest" \
        --yes > "$work/failed-install" 2>&1 || status=$?
    if [ "$status" -ne "$1" ]; then
        cat "$work/failed-install" >&2
        printf 'Expected install at %s to exit %s, got %s\n' "$2" "$1" "$status" >&2
        exit 1
    fi
}

mkdir -- "$work/unmanaged"
printf '%s\n' unmanaged > "$work/unmanaged/existing"
expect_install_failure 2 "$work/unmanaged"

mv -- "$source_dir/first" "$source_dir/first-target"
ln -s first-target "$source_dir/first"
expect_install_failure 1 "$work/symlink-data"
rm -- "$source_dir/first"
mv -- "$source_dir/first-target" "$source_dir/first"

printf '%s\n' XBC > "$source_dir/first"
expect_install_failure 1 "$work/bad-data"

cp "$ini" "$work/saved.ini"
printf '%s\n' 'User note' > "$dest/user-note.txt"
"$installer" --uninstall --dest "$dest"
[ ! -e "$dest/first" ]
[ ! -e "$dest/subdir" ]
[ ! -e "$dest/.rvn-installed-by-revenantport" ]
cmp "$work/saved.ini" "$ini"
grep -qx 'User note' "$dest/user-note.txt"
