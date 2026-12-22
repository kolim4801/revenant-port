# World sectors / map format — `MAP ` `.DAT` (editor foundation)

Clean-room observation notes (L1-FMT / L1-FMT-2 / L1-FMT-7 / L1-FMT-8), owner
GOG 1.22L copy, probed 2026-11-17 with `tools/rvn_fmt_probe`,
`tools/rvn_map_census` and `tools/rvn_map_records` (full-corpus census: Ahkuilon
4896 + Demo 314 + Curmap 151 sectors). Little-endian. These notes
are the seed of the editor workstream's read/write contract (MASTER-PLAN §6);
nothing here is complete yet.

## Where sectors live

- Campaign: `Modules/Ahkuilon.rvm` → `Map/<level>_<x>_<y>.DAT`, **4896 entries**
  (mixed case extensions in-archive). Largest probed: `Map/44_13_8.dat`, 36,860 B.
- Demo module: `Modules/Demo/Map/*.DAT`, 314 loose files.
- Deathmatch modules: `Map/` inside each `.rvm` (60 in Deathmatch1).
- Runtime cache: top-level `Curmap/<l>_<x>_<y>.DAT`, 151 files — see
  "Curmap runtime cache" below.

Naming: `<level>_<x>_<y>.DAT`. Level numbers ≥ 0; **x/y ≥ 0 in every `Map/`
corpus** (negatives exist only in the Automaps BMP twin names, e.g.
`Automaps/0_-9_38.bmp`); out-of-order case variants occur. Automap twin bitmaps
share the coordinate triple (`Automaps/<l>_<x>_<y>.bmp`, 3157 files in Ahkuilon).

## Version census (all sectors, rvn_map_census)

| Corpus | versions observed |
|---|---|
| Ahkuilon 4896 | 15 ×4684, 14 ×139, 13 ×35, 1 ×27, 12 ×9, 10 ×2 |
| Demo 314 | 15 ×171, 14 ×118, 12 ×25 |
| Curmap 151 | 15 ×151 |

The retail campaign archive mixes several writer generations (v1/10/12/13 pockets,
e.g. all 27 v1 sectors cluster on levels 41–46 around x 21–24). The Demo is *not*
uniformly v14 as first sampled — it is v15/v14/v12 mixed. Reader accepts all of
{1,10,12,13,14,15}; writer targets 15.

## Header (16 bytes, all observed sector files)

| Offset | Type | Meaning (observed) |
|---|---|---|
| 0x00 | char[4] | `MAP ` (0x20 trailing blank) |
| 0x04 | u32 | version — see census above; reader accepts {1,10,12,13,14,15}, writer targets 15 |
| 0x08 | u32 | **opaque per-sector value — verified NOT a content checksum** (see below); reader preserves, writer round-trips verbatim |
| 0x0c | u32 | **record count** — number of payload records (see cadence below) |

### u32@0x08 is not a checksum (verified negative, L1-FMT-2)

`rvn_map_census` trialled 8 hash families (CRC-32/IEEE, Adler-32, FNV-1a-32,
FNV-1-32, FNV-1a-64 lo/hi, byte-sum-32, word-XOR-32) over 5 ranges
(`[0x10,size)`, `[0x0c,size)`, `[0x00,size)`, whole file with the field zeroed,
payload with u16@0x14 zeroed) plus raw/lowercased filename variants. The only
matches in the whole corpus are **degenerate empty-payload stub hits**: the 34
twelve-byte v13 stubs carry field 0, which equals CRC-32/sum-32/XOR-32 of an
empty range (34 hits each), and the single fourteen-byte v12 stub carries field
1, which equals Adler-32 of an empty range (1 hit). For **every file with a
non-empty payload — and for the FNV variants over every file including stubs —
there are 0 hits** in all ranges and name variants. No real sector's field is
reproduced by any tried algorithm.
Decisive evidence beyond the trial sweep:

- the 3819 byte-identical 16-byte Ahkuilon stubs (payloads all empty, files
  differing only in this field) carry **different @0x08 values** — a content
  checksum would be constant there;
- `Curmap/2_0_0.DAT` vs `Map/2_0_0.dat` are copies of the same sector with a
  largely identical payload (common prefix through the record area) and
  **different @0x08** (0x6BABEFB2 vs 0x91F9F111).

Sample values look flag/stamp-like (0xF9F6DFAD, 0x6BABEFB2, 0x0130001B; 0 in the
12-byte v13 stubs). Treat as opaque per-sector metadata (flags / write stamp /
seed family — exact semantics OPEN); the round-trip writer must copy it through
unchanged.

### u32@0x0c = record count (decoded)

- Empty payload ⇔ count 0 in **every** corpus (3819 + 190 + 123 stubs; no
  exceptions, and no non-empty file with count 0).
- Anchor triples (below) are **never more than count** in any file; the anchored
  0x00090000-family is a subset of records, other record types carry other tags.
- payload/count clusters around ~48 (top ratio 48, spread 39–54) → variable-length
  records, not a fixed-size array. Example: `44_13_8.dat` 936 records / 36,844 B
  payload ≈ 39.4 avg; `Curmap/2_0_0.DAT` 13 records / 777 B.

## Stub classes (three shapes)

1. **16-byte stub** (v14/15): full header, @0x0c = 0 — 3819 Ahkuilon / 190 Demo /
   123 Curmap. "Sector exists, empty".
2. **12-byte stub** (v13, 34 files, all `.DAT` uppercase): `MAP `, ver 13,
   u32@0x08 = 0, **no count field** — older writer generation.
3. **14-byte stub** (v12, 1 file: `90_11_0.dat`): `MAP `, ver 12, u32@0x08 = 1,
   trailing `ff ff`.

Sector presence in the module archive is itself world data; all three shapes must
round-trip byte-exact.

## Record cadence after 0x10 (L1-FMT-2 census)

The recurring anchor triple — u32 `0x00090000` @o, u32 `36` @o+8, u32
`0x04000100` @o+12 — identifies one record family. Corpus-wide (rvn_map_census):

- First anchor sits at file offset **0x10 in 606/979 anchored Ahkuilon sectors**;
  when it does not (first anchor at 64/68/87/120/154…), other record types
  precede it — the payload interleaves several record families.
- Consecutive-anchor gaps (931 distinct values corpus-wide): **dominant 48**
  (62,917 occurrences in Ahkuilon; likewise top in Demo and Curmap), then a
  ladder of even steps 50/52/54/56/58/60 and composites (96, 100, 119, 152,
  190…). Records of this family are variable-length,
  even-sized, base 48 B: the u32 36 @o+8 reads as the fixed body length and
  12 B tag header (0x00090000 + u16 + u16 + len) + 36 B body = 48 B minimum
  stride, with variable trailing data (embedded name strings) extending it in
  2-byte units.
- Anchors ≤ count in every file; anchored records are a subset of the @0x0c
  record total. Non-anchored families (tile/height/collision candidates, smaller
  than 48 B) bring the average below 48 in object-heavy sectors.

`strings` over the big sector surfaces embedded ASCII names — observed:
`shadow minion`, `dark revenant`, `combat`-prefixed tokens — i.e. sectors embed
**resource/monster references by name**, matching the imagery/sound namespaces.
The record grammar itself is now decoded at walker level — see "Record stream
grammar (L1-FMT-7)" below; `tools/rvn_map_records` walks **every** sector of
all three corpora to exact EOF with zero parse errors.

## Record stream grammar (L1-FMT-7, tools/rvn_map_records)

Little-endian. The record stream starts right after the version-specific
header and is a sequence of self-delimiting records plus 2-byte tombstones:

| Version | Header | First record at | Record head |
|---|---|---|---|
| v15/v14 | 16 B (magic, ver, opaque, count32) | 0x10 | 12 B: `u32 tag, u16 seq, u16 aux, u16 A, u16 B` |
| v13/v12/v10 | 12 B (magic, ver, count32) | 0x0c | 10 B: `u32 tag, u16 seq, u16 aux, u16 bodylen` |
| v1 | 10 B (magic, ver, count16) | 0x0a | 8 B: `u32 tag, u16 seq, u16 aux` — **no length field** |

Body length law (empirical, corpus-validated by exact EOF landing on all
4896 + 314 sector files):

- v13/v12/v10: body = `bodylen` bytes; stride = 10 + bodylen.
- v15/v14: **body = A − B bytes**; when `B ≠ 0` a **4-byte trailer** follows
  the body before the next record (stride = 12 + (A−B) + 4). When `B = 0`
  (the overwhelming majority) the pair is simply the plain length
  (`u32@+8 == A`, stride 12 + A). Example `44_13_8.dat` rec@5254:
  tag 0x000c0004, A=306, B=76 → 230-byte body + 4-byte trailer `01 00 00 00`.
  Semantics of (A, B) — arena end/start pointers of the original writer are
  the best guess — OPEN.
- **Tombstones:** `ff ff` at a record start is a 2-byte deleted/emptied record
  slot, **counted in @0x0c**. Proof `0_0_14.dat`: 16-B header + 68 B of `ff`
  (34 tombstones) + 2 live records = count 36, payload ends exactly at EOF.
  The 14-byte v12 shape (`90_11_0.dat`) is one tombstone with count 1 — not a
  special stub class but the same grammar.
- v1 (27 Ahkuilon files): records delimited by the family-{09,0a} state-byte
  tag scan — see "v1 delimiter (L1-FMT-8)" below; count-corroborated on
  19/27 files, 8 remain **v1-unresolved** (counted, round-trip verbatim;
  grammar OPEN).

Walker validation gates (all hold on the full corpus, exit 0): bounds-checked
heads/bodies, walk lands **exactly on EOF**, adversarial truncations
(4/100 B, bad count, empty file) exit 3 with reasons;
gcc `-std=c11 -pedantic -O2 -Wall -Wextra` zero warnings, ASan+UBSan-clean
over all corpora and the adversarial set.

### Tag families (Ahkuilon census, 368 distinct tag/bodylen/subtype triples)

| records | tag | bodylen | subtype u32@body+0 | reading (evidence level) |
|---|---|---|---|---|
| 73,884 | 0x00090000 | 36 | 0x04000100 | **base/wall/tile record** — the documented 48-B record |
| 13,353 | 0x00090000 | 59 | 0x04c10500 | base + 23-B extension (ends `ff ff ff ff 0c 00`) |
| 6,825 | 0x00090000 | 36 | 0x04200100 | base variant |
| 6,314 | 0x00190000 | 40 | 0x04c00100 | second-most family (props/doors?) |
| 1,273 | 0x000f0000 | 40 | 0x04c10100 | **object/monster records** — carry inline names |
| 1,009 | 0x00090000 | 44 | 0xf2efc608 | base variant (noisy subtype) |
| 852 | 0x00080000 | 60 | 0x04c00000 | shared global record (byte-identical head across files: seq 0x0068, aux 0x4ec8) |
| 748 | 0x000c0004 | 230 | 0x28000001 | **script/trigger records** — inline names at body+192 (`combat`) |
| 327/317 | 0x00050000 | 112/100 | 0x04800000/0x04000100 | light records (7 RGBA-like u32s in body) |
| 256 | 0x00150000 | 60 | 0x05c00800 | — |
| 224 | 0x00120000 | 60 | 0x04c00000 | — |
| 120 | 0x000d0000 | 72 | 0x04c00100 | — |
| 119 | 0x00040000 | 60 | 0x04c00000 | — |
| 77 | 0x00020000 | 52 | 0x04c00000 | — |

The old "anchor triple" (0x00090000/36/0x04000100) is simply the dominant
family. All tags are `0x00XX0000`-shaped (u16 family + zero u16) except
0x000c0004. `seq u16@+4` is a per-tag index: constant or irregular within a
file (const=76 / mixed=910 files for 0x00090000), occasionally +1-stepped —
**not** a global sequence number.

### Name/reference strings (inline, inside bodies)

- 0x000c0004 records: name at **body+192**, 6–8 chars (`combat`, 411+224+119
  occurrences at len 6/7/8).
- 0x000f0000 object records: variable tail with `u8/u16 len + name` blocks
  (`shadow minion`); the v10 form is `u8 len` + name at body+0
  (`DunCutWallRt`).
- 0x00090000 body+30..31 ASCII-looking hits (2,172+1,365×) coincide with the
  4-B reference/hash field at body+30 — mostly binary, occasionally readable;
  treat as a **resource-name reference id**, exact encoding OPEN.

### 48-byte base record layout (dump-verified, field semantics provisional)

```
head  +0  u32 tag 0x00090000      +4 u16 seq    +6 u16 aux    +8 u16 A=36  +10 u16 B=0
body  +0  u32 subtype 0x04XX0100  +4 u32 coord1 (24-bit-ish)  +8 u32 coord2
      +12 u32 size/state          +16..+22 7x 0xff default    +28 u32 0
      +30 u32 resource ref / name hash                          +34 u16 0
```

### Count semantics (L1-FMT-8: slot law PINNED, corpus-proven)

`rvn_map_records --slots` (Ahkuilon 4869 non-v1 + Demo 314 = 5183 files):

- **`walked − count == Σ trailer-u32-values` holds on 5183/5183 files, zero
  exceptions.** The 4-byte trailer word after a B≠0 record body is a small
  count v ∈ 1..8 (histogram 1:720 2:338 3:25 5:5 6:3 4:2 8:1 over 1094
  trailer records), and @0x0c is exactly the walked record count minus the
  per-file sum of these words.
- Direction is one-sided: walked ≥ count in every file (never below); deltas
  run 1..8. B≠0 trailer records occur **only** in the 519 delta files — all
  4664 files without trailers have walked == count.
- The weaker law "delta == number of B≠0 records" fails on 293 files
  (4890/5183) precisely when a trailer value ≥ 2 — the residual histogram
  (delta−trailers: 0:4890 1:210 2:53 … 8:1) mirrors the trailer-value spread.
- Interpretation of v (writer slot/arena accounting — e.g. slots subsumed or
  credited elsewhere by the original writer) stays OPEN; the law itself is
  the editor's validation invariant: reader asserts
  `walked − count == Σ v`, writer copies @0x0c verbatim on round-trip.

### (A,B) pair semantics (L1-FMT-8: pointers REFUTED, preserved verbatim)

Histograms over all 1094 B≠0 records (`--slots`): `B − payload-rel body
start`, `A − payload-rel body end`, and four more linear candidates each
spread over 926+ distinct values (top: 64×29, 136×11, 12×8 — no constant).
(A,B) are **not** self-referential file/payload/arena pointers relative to
their own record; both are u16 and `A − B == bodylen` exactly (the walk law).
Exact semantics OPEN — the byte-exact writer needs none: it preserves A, B
and the trailer word verbatim.

### v1 delimiter (L1-FMT-8: tag family + state byte decoded, 19/27 pinned)

Hexdump evidence (43_21_8, 41_22_11, 41_23_10) + `--slots` trials over all
27 v1 files:

- v1 records carry **no usable length field**: all four length-field grammar
  trials (head8+len32, len32-stride, head10+len16, head6+len16) fail the
  exact-EOF walk on **every** file (0/27).
- Real v1 head is 12 B `{ tag u32, seq u16, aux u16, … }` with the tag shaped
  **`0x00XX00YY`** — the LOW byte YY is a free per-record state byte
  (0x00 on the file's first record, 0xff on subsequent ones: family 09
  ff×1535/00×34, family 0a ff×7/00×2), which is why the old strict
  `0x00XX0000` scan missed most records; ~49 B dominant stride (variable,
  49/51 observed), coordinates marching by −0x60 across consecutive records.
- Delimitation law: scan u32s with `(t & 0xff00ff00) == 0` and family byte
  XX ∈ {09, 0a} → equals the header count u16@8 on **19/27 files** ({09}
  alone: 17/27; head-constant gate `+8/+10 == 0x0100/0x0000`: 14/27 — the
  pair is not universal; relaxed mask without family filter: 0/27, drowned
  by `00 XX 00 YY`-shaped coordinate bytes in bodies).
- Remaining **8 v1-unresolved** files (41_23_11, 41_23_9, 42_23_8/9,
  42_24_8/9/10, 46_23_9) are short by 2–14 records; the deficits coincide
  with sums of strict body-hit families (e.g. 42_23_8 short 14 =
  0x00900000×11 + 0x00220000×3) — either further real families with 00-state
  records or coordinate artifacts; grammar for these stays OPEN, they
  round-trip verbatim.

## Sector grid census (all `Map/` entries)

Ahkuilon campaign — **33 levels**: 0–6, 30–33, 36–37, 39, 41–49, 51–58, 66, 90
(level 90 = the single 14-byte v12 stub). Extents per level (n, x-range,
y-range — all x/y ≥ 0):

```
lvl  0: 363  x[0..31]  y[0..31]      lvl 30: 280  x[0..22] y[0..23]
lvl  1: 115  x[1..22]  y[4..28]      lvl 31: 222  x[0..22] y[0..18]
lvl  2: 161  x[0..18]  y[0..28]      lvl 32: 121  x[0..14] y[0..28]
lvl  3: 137  x[0..22]  y[3..20]      lvl 33:   9  x[5..7]  y[6..8]
lvl  4: 163  x[0..14]  y[1..28]      lvl 36: 215  x[0..21] y[1..28]
lvl  5: 415  x[1..30]  y[0..27]      lvl 37:  70  x[6..23] y[6..12]
lvl  6:  48  x[0..10]  y[2..25]      lvl 39: 300  x[0..25] y[0..28]
lvl 41: 192  x[0..25]  y[0..25]      lvl 48: 303  x[0..26] y[0..28]
lvl 42:  79  x[0..24]  y[0..16]      lvl 49:  89  x[0..16] y[2..12]
lvl 43:  95  x[0..24]  y[0..16]      lvl 51:  50  x[6..13] y[7..14]
lvl 44: 252  x[0..21]  y[0..23]      lvl 52: 104  x[0..15] y[0..24]
lvl 45: 248  x[0..21]  y[0..28]      lvl 53: 139  x[0..31] y[0..31]
lvl 46: 270  x[0..25]  y[0..25]      lvl 54: 109  x[0..15] y[5..31]
lvl 47:  20  x[6..10]  y[4..11]      lvl 55:  75  x[8..16] y[5..14]
                                    lvl 56:  72  x[6..15] y[7..14]
lvl 58:  28  x[8..12]  y[6..11]      lvl 57:  76  x[7..23] y[6..14]
                                    lvl 66:  46  x[2..13] y[8..26]
```

Footprints are **non-rectangular** (holes inside the bounding box are the norm —
sectors exist only where world geometry exists). No duplicate coordinate triples
in any corpus. Demo module: 3 levels — 10 (124 sectors, x[0..11] y[0..26]),
12 (35, x[1..11] y[6..20]), 30 (155, x[0..14] y[0..23]). Curmap cache: single
level-2 window x[0..16] y[0..15].

## Curmap runtime cache (write behaviour, static evidence)

151 files, all v15, one level-2 window around the start sector. Compared against
the Ahkuilon and Demo `Map/` corpora (`--curmap/--against` mode):

- **68 byte-identical** to the same-coordinate module sector — the cache holds
  plain copies of pristine sectors.
- **34 modified copies**: small in-place diffs against the module twin — e.g.
  `2_10_10.DAT` differs in exactly 3 single bytes at 100-byte record strides
  (0x61↔0x4a at record starts — per-record runtime state), `2_0_0.DAT` is 80 B
  shorter at the same record count 13 with some 0xFF bytes zeroed — records are
  edited in place during play. L1-FMT-7 attribution (`rvn_map_records
  --curmap`): the classification 68/34/49 reproduces byte-exactly; dominant
  module→curmap byte transitions are `ff→00` (1095×) and `00→ff` (1031×) —
  runtime clearing/setting of the ff-state region **spread across the whole
  base-record body and head**, not one dedicated byte (the 0x61↔0x4a pairs sit
  in the long tail of 1,825 distinct transitions); every modified file keeps
  its record count identical to the twin (140/140, 250/250 …) — pure in-place
  record edits, no slots added or removed.
- **49 empty 16-byte stubs at coordinates absent from every module `Map/` grid**
  — the cache creates placeholder sectors the archive never contained.

Conclusion: `Curmap/` is the **per-sector runtime working copy** of the currently
played area (written on sector load and mutated during play), not a mirror of the
module archive. Exact flush/load timing (per-tile-flush vs on-exit) is runtime
behaviour — needs OWN-2 reference play to pin down; the editor treats the
directory as disposable cache, never as a source of truth.

## Automap bitmaps (`Automaps/*.bmp`)

Sample `Automaps/0_0_31.bmp` (4256 B): standard Windows BMP — `BM`, bfSize=4256,
pixel offset 158, BITMAPINFOHEADER 40 B, **64×64, 8 bpp, BI_RGB**, biClrUsed = 26
(palette truncated to 26 entries: 14+40+26·4 = 158 ✓), pixel area 4096 B. Automaps
are plain palettized BMPs — trivially readable; they are *minimap imagery only*,
not world geometry (research-notes.md §3 caveat stands).

## Editor consequences (seed contract)

- Reader must accept versions {1,10,12,13,14,15}, all three stub shapes
  (16/12/14 B), mixed-case names, and both packed (`Map/` inside `.rvm`) and
  loose (`Modules/Demo/Map`) storage.
- u32@0x08 is copied through verbatim (opaque, not a checksum — verified);
  u32@0x0c is the record count.
- Writer first milestone: byte-exact rewrite of an unmodified parsed sector
  (round-trip gate), before any field-level authoring; stub shapes round-trip
  byte-exact.
- Grid: world extents come from the census above (levels 0–90 in Ahkuilon
  incl. the lone level-90 stub, x/y ≥ 0, ≤ 31 per level in practice); the
  editor must tolerate holes and
  level gaps rather than assume rectangles. `Curmap/` is ignored as disposable
  runtime cache.
- Record grammar at walker level is **implemented and corpus-validated**
  (L1-FMT-7), the @0x0c slot law and v1 tag law are pinned corpus-wide
  (L1-FMT-8): reader stage 2 = `tools/rvn_map_records` walk (tags, tombstones,
  (A,B) length law) with the validation invariant
  `walked − count == Σ trailer-u32` and, for v1, the family-{09,0a}
  state-byte tag scan. Still OPEN: exact semantic reading of the trailer
  word and of (A,B)/seq/aux, v1 delimitation on the residual 8 files, field
  semantics inside the 48-byte base record body.

## L1-FMT-9 status

`src/fmt/map.c` reads and writes all six observed MAP versions byte-exactly.
Versions {10, 12, 13, 14, 15} decode into structured records with slot-count
validation and preservation of tombstones and trailers. Because v1 lacks wire
length fields, the codec validates every non-empty v1 payload with
`v1_header_valid` and preserves it verbatim with `v1_opaque = 1`, including all
27 Ahkuilon v1 sectors.
Synthetic gates run in ctest, with full owner-sector round-trip coverage when `RVN_OWNER_DIR` is set.
