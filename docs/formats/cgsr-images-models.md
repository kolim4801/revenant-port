# CGSR container: sprites (`.i2d`), models (`.i3d`), UI/resource `.dat`, `.tn`

Clean-room observation notes (L1-FMT-10 / L2-02a), based on the structure of
the owner's GOG 1.22L copy. Initial samples were probed 2026-11-17 with
`tools/rvn_fmt_probe`. All multibyte fields are little-endian.

## Shared `CGSR` header (observed)

| File offset | Type | Meaning |
|---|---|---|
| 0x00 | char[4] | `CGSR` magic |
| 0x04 | u16 | `n_offsets`, number of payload offsets |
| 0x06 | u16 | Flags, observed as `0x0100` |
| 0x08 | u32 | `l1`, declared payload length in bytes |
| 0x0c | u32 | `l2`, second length. Observed invariant `l1 == l2` for uncompressed containers |
| 0x10 | u32 | `hdr_size`, size in bytes of the following header block |
| 0x14 | bytes | Header block, empty when `hdr_size == 0` |
| `20 + hdr_size` | u32[`n_offsets`] | Monotonic offsets relative to `data_base = 20 + hdr_size + 4*n_offsets` |

The declared payload ends at `data_base + l1`. There are 44 observed `.i2d`
assets with slack bytes between that position and physical EOF. Container
lengths describe outer storage. Individual bitmap streams can be compressed.

The sprite/model header block starts with a u32 version and u32 `num_states`,
then `num_states * 76` bytes of state records. Optional walkmap bytes occupy
the remainder of the block, starting at file offset `20 + 8 + 76*num_states`.

| State-relative offset | Type | Meaning |
|---|---|---|
| 0x00 | char[32] | Zero-padded state name |
| 0x20 | u32 | Animation flags |
| 0x24 | u32 | Frame count |
| 0x28 | u16 | Animation flags |
| 0x2a | u16 | Animation frame/keyframe count |
| 0x2c, 0x2e | u16 each | Width, height |
| 0x30, 0x32 | i16 each | Registration origin x, y |
| 0x36, 0x38 | i16 each | Signed animation top-left offsets x, y from the anchor |
| 0x3c, 0x3e, 0x40 | i16 each | Walkmap registration origin `walk_regx`, `walk_regy`, `walk_regz` |
| 0x42, 0x44 | u16 each | Walkmap dimensions `walk_w`, `walk_h` |

States with two nonzero walkmap dimensions contribute `walk_w * walk_h`
bytes each, packed back-to-back in state order. The entire walkmap block
is padded to a 4-byte boundary, so `((sum + 3) & ~3) == walkmap_len`,
where `sum` is the unpadded byte count. This invariant was verified across
3,364 CGSR files, including 1,756 `.i2d` and 13 `.i3d` files with walkmaps.

Each cell covers 16×16 world units and occupies one byte. A value of `0`
is transparent, `1..254` is a height delta above the entity's `z`, and
`255` is a solid blocker.

The two initial wall/room sprite samples have one offset each and header
sizes of 92 and 100 B, giving data bases of 116 and 124 B. The UI font
`resources.rvr:sysfont.dat` has `hdr_size = 0` and 92 offsets to glyph records.

## `SBitmap` sub-records (`.i2d` and bitmap resources)

Each bitmap offset locates a 72-byte fixed record followed by its pixel stream.
Each bitmap's pixel stream and auxiliary descriptors stay within its slice
`[bm_off .. next_bm_off]`, with the declared payload end bounding the last bitmap.

When the world and animation bitmap counts use all offsets, states have no
inventory icons. The reader uses the validated `SBitmap` dimensions for
these files. In `imagery.rvi`, 209 such retail files have cropped or padded
bitmaps whose dimensions differ from the logical state bounds. For example,
`Imagery/Cave/cavdoor01.i2d` has a 148×182 state and a 200×187 bitmap, and
`Imagery/KeepInt/kinrug.i2d` has a 256×128 state and a 252×127 bitmap.

With surplus offsets, every state starts with one or more
inventory icons with positive dimensions and registration `(0, 0)`,
followed by its animation slice and any base world bitmap. Observed icon
sizes include 40×40, 40×39, and 44×44. The reader first seeks a unique
partition that uses all offsets and matches each base bitmap's width and
height to its state. If zero partitions match, the reader drops the
base-dimension requirement and accepts the relaxed partition only if it
is unique. When the animation top-left offsets apply,
the reader subtracts them from the bitmap registration, so offsets
`(+9, -51)` contribute registration `(-9, +51)`.

| Record-relative offset | Type | Meaning |
|---|---|---|
| 0x00, 0x04 | u32 each | Width, height |
| 0x08, 0x0c | i32 each | Registration origin x, y |
| 0x10 | u32 | Bitmap bitflags |
| 0x14 | u32 | Draw mode |
| 0x18 | u32 | Key color |
| 0x1c, 0x20 | u32 pair | `alias` byte length and relative offset |
| 0x24, 0x28 | u32 pair | `alpha` byte length and relative offset |
| 0x2c, 0x30 | u32 pair | `zbuf` byte length and relative offset |
| 0x34, 0x38 | u32 pair | `norm` byte length and relative offset |
| 0x3c, 0x40 | u32 pair | `pal` byte length and relative offset |
| 0x44 | u32 | Pixel stream byte length |
| 0x48 | bytes | Pixel stream begins here |

Each descriptor offset is relative to the address of its own offset word.
A length of zero denotes an absent stream. The `0x600`-byte palette contains
256 RGB555 words at palette offset `0x000`, followed by 256 four-byte BGRX
entries at `0x200`. RGB555 uses red in bits 14–10, green in 9–5, blue in 4–0.

| Bitmap bits | Meaning |
|---|---|
| `0x0001`, `0x0002`, `0x0004` | 8-, 15-, and 16-bit formats, respectively |
| `0x0020`, `0x0040`, `0x0080`, `0x0100` | Depth, normal, alias, and alpha planes, respectively |
| `0x0400` | Centered registration |
| `0x4000`, `0x8000` | Compressed and chunked, respectively |
| `0x10000` | ARGB4444 |

- **8-bit raw.** One palette index per pixel in row order.
- **8-bit RLE+LZ77.** Two leading bytes select the RLE and LZ77 escape values.
  Other bytes are literal indices. After the RLE escape, opcode zero ends the
  row only once all `rw` columns are accounted for. An opcode with its high
  bit set skips the low seven bits' worth of pixels, leaving their indices
  at zero. Any other opcode repeats the next byte that many times.
  After the LZ77 escape `e2`, a u8 count and u16 distance copy `count` raw
  bytes starting `dist` bytes before the `e2` byte in the compressed stream
  body. The source stays within `[stream_start .. e2_off)` and cannot overlap
  the escape token.
- **8-bit chunked.** Three u32 words give `ctype = 5`, columns and rows of
  64×64 chunks. A row-major u32 offset table follows. Each offset is relative
  to its own word, with zero marking an absent chunk. Each present chunk has
  its escape bytes at chunk offsets 4 and 5 and the same RLE+LZ77 tokens from
  offset 6. Each present chunk decodes to 64 rows of 64 pixels. Blitting
  clips to the image dimensions.
- **16-bit storage.** Each pixel is a u16 RGB555 or ARGB4444 word. ARGB4444
  stores alpha, red, green and blue from high to low nibble. Rows may be
  tightly packed or padded to a 4-byte boundary. An optional separate
  `alpha` plane supplies one 8-bit alpha value per RGB555 pixel in row order.

The bitmap header in `duntoutcol.i2d` has invalid dimensions. Recover width
and height from `state[0]` and check that dividing each dimension by 64
and rounding up yields the recorded chunk grid.

## Models and effects (`.i3d`)

These containers have `n_offsets = 0`, so the payload begins at
`20 + hdr_size`. A standard mesh payload begins with a 48-byte header
containing 8 bytes of u32 flags and version followed by five 8-byte
`(off, count)` pairs of u32 values. Each raw offset is relative to its own
word, giving the payload-relative offset `8 + 8*i + raw_off` for pair `i`.
The mesh signature requires nonzero flags and monotonically non-decreasing
offsets in `[48 .. l1]`, with offsets for nonempty tables 0 through 3 strictly
less than `l1`. On untextured helper models, table 4 may sit at `l1` with a
sentinel header count and zero readable bytes. The reader normalizes this
table to empty. Effect payloads form a
separate layout, as seen in `Imagery/Magic/warpb.i3d`.

For a `MODEL3D` with vertices, the vertex slice spans offsets 1 to 2 and
occupies exactly `8 + vertex_count * 32` bytes. The material slice spans
offsets 3 to 4 and occupies exactly `material_count * 80` bytes. The vertex
and material counts come from pairs 0 and 2, respectively. Both slices are
empty for vertexless models.

## `.tn` thumbnails (`imagery.rvi:Thumbnails/**`, 2,786 files)

Two entries are empty (0 B). The other 2,784 contain 768 B of headerless
RGB555 pixels in row order (24 × 16 u16 words).

## `HDRS` header indexes

The 12-byte prefix is `HDRS` magic, u32 version, and u32 entry count.
Entries are sequential. Each starts with an 80-byte NUL-terminated path
field and a u32 header length, followed by that many header bytes.

| File | Version | Entries | Entry suffix |
|---|---|---|---|
| `imagery.dat` | 1 | 2,454 | Entry ends after its header bytes |
| `quickload.dat` | 2 | 2,900 | u32 thumbnail byte length and inline thumbnail blob immediately after the header bytes |

## Consequences for the port

- Use one shared CGSR reader with bitmap, mesh and effect payload parsing.
- The retail census covers 2,655 `.i2d`, 622 `.i3d`, 2,786 `.tn` and
  88 UI `.dat` files. Reader coverage and pixel correctness are separate checks.

## Open questions (bounded)

- Individual bits in the shared `0x0100` flags, remaining state fields,
  and mesh table element and effect payload layouts.
- The single stray `.3ds` in `imagery.rvi` is outside this format specification.
