# Scripts & definitions — `.def` / `.s` (plain text)

Clean-room observation notes (L1-FMT), owner GOG 1.22L copy, 2026-11-17. Evidence:
byte inspection of `resources.rvr:rules.def`, `Modules/Demo/area.def`,
`Modules/Demo/demo.s` (token census only; no game script text is reproduced here
beyond command names needed as format facts).

## Identity

`.def` and `.s` files are **plain ASCII text** with `//` line comments; headers
self-identify as Revenant/Cinematix-authored definition and script files. This
confirms the community "editable rules.def / campaign scripts" reports (S08) for
the owner copy at syntax level. CR, LF, and CRLF line endings are now verified
in L1-FMT-11 below.

## Observed grammar elements (facts, not a complete grammar)

- `OBJECT "<name>"` … `BEGIN` … blocks with nested `BEGIN` sections.
- `CUBE x,y,z x2,y2,z2 h` — axis-aligned volume trigger (coordinates as plain
  integers, e.g. world-space rects with a height component).
- Statement-style commands inside blocks, observed token names include:
  `CONTROL`, `LOCKE.STOP` (actor-command namespace `<ACTOR>.<VERB>`),
  `FADESCCREENOUT` / `FADESCREENIN`, `WAIT SCREENFADE`, `WAIT <ticks>`.
- `area.def` additionally documents EAX environment constants (0..N mapping to
  Creative EAX presets) used with an `AUDIOENV` command family.

Locations: campaign scripts inside `Modules/Ahkuilon.rvm` (`.s`=9: per-area
scripts `arakna.s`, `cave.s`, `dungeon.s`, `forest.s`, `keep.s`, `labyrinth.s`,
`ruins.s`, `tower.s`, `town.s`), definitions at archive root (`area.def`,
`english.def`, `exit.def`, `location.def`, `master.s`, `state.def`,
`newgame.sav` neighbor). `resources.rvr` carries global `.def` (`rules.def`,
`options.def`, `spell.def`, `statpane.def`, `joingame.def`, `mpingame.def`, …)
and `.s` (`multiplayer.s`, `keep.s`).

## Consequences

- The script family is *text* → the port needs a deterministic tokenizer/parser
  (fixed-tick scheduling per MASTER-PLAN rule 6), not a binary decoder. Grammar,
  trigger scheduling semantics, persistent variables and the full command set
  remain **OPEN-006**; build the census by tokenizing the whole retail corpus
  (9 module `.s` + 22+ `.def`) — no original code involved, all owner bytes.
- `rules.def` (8,634 B) is the editable gameplay-parameter surface reported by
  the community; enumerate its parameter blocks as part of F-019.
- Localization: `english.def` suggests per-language definition overlays —
  census other language variants when cataloguing (GOG edition is EN/FR per
  research §1).

## Verified lexical and block grammar (L1-FMT-11)

The owner corpus contains 62 `.def` and 19 `.s` entries across 10 sources:
`imagery.rvi`, `resources.rvr`, `Modules/Ahkuilon.rvm`,
`Modules/Deathmatch1..6.rvm`, and `Modules/Demo`. These collapse to 44 `.def`
and 15 `.s` unique mounted VFS paths.

- CRLF (`\r\n`), lone CR (`\r`), and lone LF (`\n`) each count as one line
  ending. Embedded NUL bytes are rejected everywhere, including in strings
  and comments. Extended bytes, including UTF-8 in `english.def`, occur only
  in comments and strings.
- `//` starts a line comment. `/*` and `*/` delimit block comments, as
  observed in `area.def` and `options.def`.
- `#define NAME VALUE` is the only supported `#`-prefixed directive.
  The case-insensitive `#define` must be the first token on its physical line,
  followed by an `IDENT` name and one or more value tokens. Other
  `#identifier` directives, mid-line `#define`, and incomplete `#define`
  lines are rejected. Directive lines never open or close blocks.
- Identifiers match `[A-Za-z_][A-Za-z0-9_-]*`.
- Numbers include signed decimal integers, hexadecimal integers with a
  `0x` or `0X` prefix and at least one hexadecimal digit, and decimals
  such as `.5`, `+.5`, and `-.5`. A dot forms a float only when followed
  by an ASCII digit, so `1.foo` tokenizes as `1`, `.`, and `foo`.
- Double quotes delimit verbatim strings with literal backslashes. Seven
  strings in `char.def` reach the end of the line without a closing quote.
  Only opt-in `RVN_DEF_F_EOL_QUOTES` accepts those strings at CR or LF.
  An unclosed quote at EOF always fails.
- The 17 allowed ASCII punctuation characters outside strings and comments
  are `# % ( ) + , - . / : < = > \ { | }`.
- Case-insensitive `BEGIN` and `END` delimit blocks. The maximum nesting
  depth observed in the owner's corpus is 8. The reader enforces a maximum
  depth of 32 (`RVN_DEF_MAX_DEPTH`). A header can precede `BEGIN` on the same
  line or on the previous line. A bare `BEGIN` after a blank line starts an
  unnamed block. Dotted member expressions require identifiers on both sides
  of the dot. `BEGIN` and `END` remain identifiers on either side, as in
  `IDENT.BEGIN`, `IDENT.END`, `BEGIN.IDENT`, and `END.IDENT`.
