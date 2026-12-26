# Saves & characters — `PLYR` `.chr`, `newgame.sav`, `app/Save/`

Clean-room observation notes (L1-FMT), owner GOG 1.22L copy, probed 2026-11-17 with
`tools/rvn_fmt_probe`. Little-endian.

## Corpus available to us

- Pre-made multiplayer characters: `Modules/Deathmatch1.rvm` → 4 `.chr` files
  (sample: `Kate.chr`, 3,066 B). Other Deathmatch modules likely carry their own —
  census pending.
- Module initial state: `Modules/Ahkuilon.rvm:newgame.sav` (2,396 B, read-only
  attribute in-archive) and `Modules/Demo/newgame.sav`.
- Runtime save tree created empty by the installer: `app/Save/Chars/`,
  `app/Save/Multi/`, `app/Save/Single/` — **no actual session saves exist on this
  install yet** (game never run). Producing real `.sav`/`.chr` samples for the
  session-save layout needs reference play (OWN-2) or is blocked until then;
  pre-made `.chr` + `newgame.sav` are the clean-room basis for now.

## `PLYR` character files (`.chr`)

Sample `Kate.chr` (3,066 B):

| Offset | Type | Observed |
|---|---|---|
| 0x00 | char[4] | `PLYR` |
| 0x04 | u32 | version **15** (matches MAP/Curmap version family — one engine format generation) |
| 0x08 | u16 | 14 |
| 0x0a | u16 | 11 |
| 0x0c | u16 | 130 (0x82) |
| 0x10… | — | stat-like small integers (0x0be6, 0x07c8, packed bytes 04 01 00 04 …), 0x2030/0x2a60/0x0130 u32s, name/equipment payload deeper in file (ASCII strings present) |

Beyond the 16-byte probed window the layout (name offset, portrait reference,
attribute block, inventory/equipment encoding, password hash for MP characters —
manual describes password-protected characters) is **OPEN-007**. Kate is one of
the selectable multiplayer roster entries (research §5); the deathmatch `.chr`
corpus doubles as the roster census source for F-033.

## `newgame.sav` (module initial state)

Sample `Modules/Ahkuilon.rvm:newgame.sav` (2,396 B): **no magic**. Probed bytes:

- 0x00: u32 `0x000060d7` (24,791) — count or embedded size (unresolved)
- 0x04..0x17: zero padding
- 0x18: u32 `2`
- 0x1c: u32 `15` (version, consistent with the MAP/PLYR generation)
- 0x20: ASCII `"ahkuilon"` zero-padded — module name the state belongs to

Interpretation: a serialized world/session state for module start (campaign
checkpoint baseline). Field grammar OPEN-007; correlate with CHR/PLYR and MAP
record layouts in follow-up slices — shared primitives (fixed-width names,
u32-versioned records) are likely.

## Port consequences

- Save family versioning observed: **15** across MAP / PLYR / sav — one
  engine-wide format generation stamp; readers branch on it, writer emits 15.
- `app/Save/{Chars,Multi,Single}` confirms the manual's session vs character
  persistence split (research §5): character files vs single-player vs
  multiplayer session saves live in separate directories. Exact filenames
  produced at runtime: unresolved until reference play produces samples
  (OWN-2 dependency, tracked not blocking CHR/newgame RE).
- `newgame.sav` being read-only in the archive suggests the engine copies (not
  edits) it when starting a campaign — verify during OWN-2.

## Verified v15 binary layouts (L1-FMT-12a)

The corpus across `Modules/Ahkuilon.rvm`, `Modules/Deathmatch1..6.rvm`, and
`Modules/Demo` contains 24 `.chr` files and 2 `.sav` files.

| Save | Size | `module_name` | Variables |
|---|---:|---|---:|
| `Modules/Ahkuilon.rvm:newgame.sav` | 2,396 B | `"ahkuilon"` | 82 |
| `Modules/Demo/newgame.sav` | 3,686 B | `""` | 61 |

All multibyte fields are little-endian.

### `.chr` (`PLYR`)

| Offset | Layout |
|---|---|
| 0x00 | `"PLYR"` |
| 0x04 | `u32 version = 15` |
| 0x08 | `u16 hdr_u16[4]` |
| 0x10 | `u16 body_size == len - 20` |
| 0x12 | `u16 primary_size`, with `20 + name_len <= primary_size <= body_size` |
| 0x14 | `pre[3]` |
| 0x17 | `u8 name_len` |
| 0x18 | `name_len` bytes XOR-encoded with `0x80`, with no embedded NUL after decoding |
| `0x18 + name_len` | `u32 obj_flags`, followed by `i32 x, y, z` |
| `0x28 + name_len` | Verbatim `tail` through EOF |

| Offset within `tail` | Layout |
|---|---|
| 36 | `u8 stat_count`, observed as 90 in all 24 retail characters from `Deathmatch1..6.rvm` |
| 37 | `stat_count` consecutive 8-byte records, each with a little-endian `i32 value` followed by a four-byte tag XOR-encoded bytewise with `0x80` |
| `37 + stat_count * 8` | Optional animation state with a marker byte of `1`, a `u8 anim_len`, and `anim_len` plain printable ASCII bytes (`0x20..0x7e`) |

Decoded tags contain one to four characters from `[A-Z0-9]` followed by NUL
padding to four bytes. Examples include `HLT`, `MAN`, and `STRN`. The animation
bytes must fit in the remaining tail. For example, `walk` uses length 4.
The writer serializes the tail verbatim. Editing a stat replaces only its
four value bytes.

### `.sav`

| Offset | Layout |
|---|---|
| 0x00 | `u32 flags_or_seed` |
| 0x04 | `reserved0[20]` |
| 0x18 | `u32 slot_or_mode` |
| 0x1c | `u32 version = 15` |
| 0x20 | 96-byte NUL-terminated, zero-padded printable ASCII (0x20..0x7e) `module_name` |
| 0x80 | `u32 var_count` |
| 0x84 | `var_count` records of `u8 name_len`, `name_len` bytes XOR-encoded with `0x80`, and `i32 value`. Decoded names contain no embedded NUL. |
| After the last record | Verbatim `tail` through EOF |

API limits are `RVN_SAVE_MAX_BYTES` (16 MiB), `RVN_SAV_MAX_VARS` (65,536),
`RVN_CHR_MAX_NAME` (255), and `RVN_CHR_MAX_STATS` (255).
