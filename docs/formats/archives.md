# Archives — `.rvi` / `.rvr` / `.rvm` (owner copy, probed 2026-11-17)

Clean-room observation notes (L1-FMT) from an installed GOG 1.22L Revenant directory
(OWN-1 manifests). All evidence below was
produced with `tools/rvn_fmt_probe` (ZIP central-directory walk) — see repo `tools/`.
No third-party tool schemas were used.

## Container identity

`imagery.rvi`, `resources.rvr` and every `Modules/*.rvm` start with `50 4b 03 04`
and carry a valid ZIP End-of-Central-Directory plus central directory. They are
plain **ZIP archives** with `.rvi/.rvr/.rvm` extensions. This independently confirms
the community claim (research-notes.md S12/S14) for the owner copy (OPEN-003 part).

## Compression: none, ever

Central-directory census over all four probed archives — **every entry is method 0
(stored), zero entries deflate/shrink/other**:

| Archive | Entries (files+dirs) | Uncompressed | methods |
|---|---|---|---|
| `imagery.rvi` | 6101 (6073 f, 28 d) | 145,257,124 B | `[0]=6101` |
| `resources.rvr` | 1178 (1175 f, 3 d) | 105,050,355 B | `[0]=1178` |
| `Modules/Ahkuilon.rvm` | 9816 (9812 f, 4 d) | 127,681,882 B | `[0]=9816` |
| `Modules/Deathmatch1.rvm` | 148 (146 f, 2 d) | 1,091,283 B | `[0]=148` |

Engine consequence for our VFS: these archives are **flat byte-range containers** —
a native reader needs EOCD/central-directory parsing but no decompressor for the
shipped corpus. A robust reader should still accept method 8 (deflate) for
mod-authored archives, but nothing in the retail data requires it. Entry sizes are
far below ZIP64 thresholds in the probed corpus; probe reports ZIP64 markers if a
future file exceeds them (none seen).

Archive provenance details: entries carry FAT attributes, DOS timestamps
(1997–1999) and mixed-case names (`Map/44_13_8.dat` lowercase vs
`Map/3_5_12.DAT` uppercase in the same archive) — the VFS must be
**case-preserving, case-insensitive with defined collision behavior** (no collision
observed in probed paths, but mixed case within one directory is real).

## Content census (by extension, central-directory count)

| Archive | Contents |
|---|---|
| `imagery.rvi` | `.tn`=2786 (thumbnails), `.i2d`=2655 (sprites), `.i3d`=622 (models), `.3ds`=1 (left-in 3D Studio source asset, notable as authoring provenance, not used by the game), `.bmp`=4, `.def`=4, `.dat`=1 |
| `resources.rvr` | `.wav`=1057, `.dat`=88 (UI resources incl. `sysfont.dat`, `dlgfont(s).dat`, `editor.dat`, `*.dat` screens), `.def`=22 (`rules.def`, `options.def`, `spell.def`, `statpane.def`, …), `.mp3`=6, `.s`=2 (`multiplayer.s`, `keep.s`) |
| `Modules/Ahkuilon.rvm` | `.dat`=4896 (`Map/` world sectors), `.bmp`=3157 (`Automaps/`), `.mp3`=1743 (`Sound/english/` speech), `.s`=9 (area scripts), `.def`=6, `.sav`=1 (`newgame.sav`) |
| `Modules/DeathmatchN.rvm` (1 probed) | `.bmp`=77, `.dat`=60, `.chr`=4 (pre-made MP characters), `.def`=4, `.s`=1 |

Top-level layout inside archives uses forward-slash paths; `sound/`, `Sound/`
(casing differs between archives), `Map/`, `Automaps/`, `Thumbnails/…/`,
`Imagery/<Set>/` group families. `resources.rvr` additionally holds loose
screen/UI `.dat` and text `.def`/`.s` at archive root.

## Module family on disk

- `Modules/Ahkuilon.rvm` — campaign module (the singleplayer world).
- `Modules/Deathmatch1..6.rvm` — six multiplayer modules; `Deathmatch6/` also
  exists as a **loose directory** next to the archive (only `area.def` present in
  the probed listing) — module overrides may be loose-directory based, follow-up
  slice must establish search order (OPEN).
- `Modules/Demo/` — fully loose module: `Map/*.DAT` sectors (314 files),
  `area.def`, `demo.s`, `english.def`, `exit.def`, `location.def`, `master.s`,
  `newgame.sav`. A module therefore works unpacked; the engine's module loader
  accepts both `.rvm` (ZIP) and plain directories.
- Runtime save tree (created empty by the installer): `app/Save/Chars/`,
  `app/Save/Multi/`, `app/Save/Single/` — see `saves-characters.md`.

## Open questions (bounded)

- OPEN-003 residue: encryption flags, extra-field usage and comment fields were
  not yet enumerated (probe ignores extras; no encrypted-entry flag observed in
  census walk — entries decoded as stored/plain).
- Search/mount order between `resources.rvr`, `imagery.rvi`, module archive and
  loose directories (`Modules/Demo`, `Modules/Deathmatch6`, `Curmap/`) — needs a
  runtime observation pass (OWN-2) or further RE; do not assume.
- `Curmap/*.DAT` (top level, 100+ sector-shaped files, `MAP ` magic, version 15)
  appear to be a runtime cache of current-world sectors; write timing/triggers
  unresolved (see `maps.md`).

## L2-01 status

`src/vfs/vfs.c` indexes stored ZIPs and loose directories for read-only access.
Paths preserve case, lookups fold ASCII case, and later mounts override earlier ones.
The VFS rejects unsafe paths and ambiguous entries, skips loose symlinks, and bounds reads.
Under D-005, Linux builds pin regular files with `O_PATH` and reopen them via
`/proc/self/fd`, failing closed with `RVN_VFS_ERR_IO` if procfs is unavailable.
Platforms without `O_PATH` compile and link cleanly. The OOM `--wrap=malloc`
hooks in `tests/CMakeLists.txt` are enabled only when the linker supports them.
Without `O_PATH`, ZIP mounts and loose-file reads fail closed with
`RVN_VFS_ERR_UNSUPPORTED`, as covered by `tests/test_vfs.c`.

Loose-file reads verify the indexed `(st_dev, st_ino, st_size, st_mtim, st_ctim)`
on open and after reading. ZIP mounts verify the same tuple after indexing, and
ZIP reads verify it before reading the local file header, when local-header
validation fails, and after reading the payload before verifying its CRC.
Metadata mismatches, including in-place replacements, return `RVN_VFS_ERR_IO`.
Local-header or payload CRC corruption with matching metadata returns
`RVN_VFS_ERR_FORMAT`.
ZIP EOCD selection scans forward and prefers an enclosing outer archive over a
complete valid ZIP stored inside an outer member record (local extra field,
payload, or spanning both) or in central directory metadata. If the enclosing
archive fails path, format, or feature validation, its error takes precedence
and the inner entries remain inaccessible.
ZIPs with a prefix support adjusted absolute or unadjusted ZIP-relative offsets.
Enclosure probes scan the full central directory bounds even when the entry count
is too low or too high, and account for spans across records and data descriptors.
Once an outermost nonempty archive starting at byte 0 is validated, the scan
stops without probing trailing comment candidates.
For prefixed archives, trailing comment central directory entries are
deduplicated across the tail window. When trailing comment probes exhaust the
budget, bounded backward recovery checks the remaining EOCDs for enclosure
before keeping a validated archive. If recovery runs out of checks, it returns
`RVN_VFS_ERR_LIMIT`.
A later valid nonempty archive can supersede unverified malformed candidates
in a leading prefix stub.
Empty-EOCD-plus-disjoint-ZIP polyglots fail closed with `RVN_VFS_ERR_FORMAT`.
