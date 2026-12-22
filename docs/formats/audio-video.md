# Audio & video — WAV / MP3 / OGG / SMK

Clean-room observation notes (L1-FMT), owner GOG 1.22L copy, probed 2026-11-17 with
`tools/rvn_fmt_probe` (RIFF chunk walk, MPEG header bits, Ogg page, Smacker header).

## Sound effects — WAV (plain PCM)

Corpus: `resources.rvr` → `sound/effects/*.wav` (1057 files) plus loose
`open.wav` (menu/opening effect, top level). Probed samples:

- `sound/effects/drabite1.wav` (40,520 B) and `open.wav` (392,974 B): RIFF/WAVE,
  `fmt ` tag **1 (PCM)**, **mono, 22,050 Hz, 16-bit**, block align 2, byte rate
  44,100, followed by `data` and a trailing `LIST` chunk (142/114 B — metadata,
  content not yet enumerated).
- No ADPCM/ACM or other codec tags observed in probed samples; full-corpus fmt-tag
  census is a cheap follow-up acceptance gate for the audio reader.

## Speech — MP3

Corpus: `Modules/Ahkuilon.rvm` → `Sound/english/*.mp3` (1743 files, naming like
`i10loc00.mp3`, `xiv3sab05.mp3`, `ii2jon13.mp3` — area/voice-tag patterns) and
`resources.rvr` `.mp3`=6. `Disk2/TRACK01.MP3` probed: **MPEG-1 Layer III,
44.1 kHz, stereo**, bitrate index 9 (128 kbps CBR at header), no ID3 prefix
(file starts directly with frame sync `ff fb`). Miles Sound System
(`mss32.dll`, `mp3dec.asi`) is the original decoder; for the port this is
standard MPEG audio — decode via existing native/SDL-adjacent decoding, no
original binaries (LEGAL).

## Music — OGG Vorbis

Corpus: top-level `Music/Track02..11.ogg` (GOG-specific replacement of the
original CD-audio/Disk2 MP3 tracks — both families ship in this install).
Probed `Music/Track02.ogg`: `OggS`, version 0, beginning-of-stream page,
identification header packet `"vorbis"` at page body start. Standard
Vorbis-in-Ogg. Disk2 `TRACK01..03.MP3` are the same music as MPEG-1 Layer III —
the game's CD-audio legacy. Mapping track numbers → in-game areas/contexts is
OWN-2/OPEN-008 residue.

## Movies — Smacker 2 (`.SMK`)

Corpus: `Disk2/MIX_FMV1.SMK`, `MIX_FMV2.SMK`, `Mix_fmv3english.smk`,
`MIX_CREDITS.SMK`. Probed `MIX_FMV1.SMK` (103,008,372 B):

- Magic `SMK2`; **640×240**; **2,325 frames**; u32@16 = `0xF0000FF6` — Smacker
  rate/flags word (HI/LO per-frame rate + y-interlace flag encoding; exact frame
  timing decode is follow-up); u32@20 flags = 0x00000002 (audio-track-present
  bit pattern; per-track sizes at 0x24+ not yet walked).
- Original decoder `smackw32.dll`. For the port: Smacker 2 is a documented
  public format with existing open decoders usable as *specification* references
  (libsmacker, BSD) — dependency/licence justification still required per
  AGENTS.md rule 4 before adoption; alternatively decode via ffmpeg at runtime
  is NOT acceptable (LEGAL §6 bundling stance) — decide in a DECISIONS entry
  when the L4 media slice lands.

## Consequences

- Audio codecs needed at parity: **PCM WAV, MPEG-1 Layer III audio, Vorbis**;
  video: **Smacker 2**. Nothing exotic beyond SMK.
- Effects at 22.05 kHz mono PCM 16-bit are directly mappable to SDL2 audio
  conversion; speech/music decode paths are the cost-relevant part on VIM1S
  (budget §7 unchanged).
- Follow-ups (bounded): fmt-tag census across all 1057 WAVs; SMK audio chunk and
  rate-word decode; `LIST` chunk contents; MP3 ID3/VBR census across modules;
  GOG OGG ↔ Disk2 MP3 track mapping table (OWN-2 assisted).

## Verified media header and stream census (L1-FMT-12b)

| Format | Total | Sources |
| --- | ---: | --- |
| PCM `.wav` | 1,058 | 1,057 in `resources.rvr` and 1 loose `open.wav` |
| `.mp3` | 1,752 | 1,743 in `Modules/Ahkuilon.rvm`, 6 in `resources.rvr`, and 3 in `Disk2/` |
| `.ogg` | 13 | `Music/*.ogg` |
| `.smk` | 4 | `Disk2/*.SMK` (case-insensitive extension) |

`fmt_media_gate` checks the census when given an owner directory via its first
argument or `RVN_OWNER_DIR`. Each parser or probe returns `ERR_ARG` for a null
input or output pointer and `ERR_LIMIT` for lengths above
`RVN_MEDIA_MAX_BYTES` (64 MiB). On any error the output stays untouched.
Structural failures return `ERR_FORMAT`, with the WAV codec exception below.

- **WAV** requires at least 12 bytes, `RIFF` and `WAVE` magic, and
  `riff_size >= 4` with `8 + riff_size <= len`. The parser walks the
  declared RIFF extent using 8-byte chunk headers and payload lengths rounded
  up to an even byte count. Each header, payload, and pad must fit that
  extent. It requires one `fmt ` chunk of at least 16 bytes before the single
  `data` chunk. A format tag other than PCM (1) returns `ERR_UNSUPPORTED`. Channels
  must be 1..8, sample rate must be nonzero, and bits per sample must be in
  `{8,16,24,32}`. The exact values are
  `block_align = channels * (bits_per_sample / 8)` and
  `byte_rate = sample_rate * block_align`. The data size must be divisible
  by `block_align`, and `sample_frames = data_size / block_align`.
- **MP3** recognizes an optional `ID3` prefix with at least 10 bytes.
  It accepts ID3v2.2, ID3v2.3, and ID3v2.4, with reserved flag masks
  `0x3f`, `0x1f`, and `0x0f`, respectively. Reserved flag bits must be zero,
  the revision byte must differ from `0xff`, and all four synchsafe size
  bytes must have their high bits clear.
  ID3v2.2 compression (flag `0x40`), tag-level unsynchronisation
  (flag `0x80` in ID3v2.2–ID3v2.4), and ID3v2.4 frame-level
  unsynchronisation (flag `0x02`) return `ERR_UNSUPPORTED`.
  Footer flag `0x10` is accepted only for ID3v2.4 (`major == 4`) and
  requires a matching 10-byte `3DI` footer that fits in the buffer and has
  the same version, revision, flags, and synchsafe size as the header.
  An optional ID3v2.3 extended header (flag `0x40`) has a big-endian
  `ext_sz` of 6 when the CRC flag `0x8000` is clear and 10 when it is set.
  The declared padding size `decl_pad` must match the actual trailing zero padding.
  An optional ID3v2.4 extended header (flag `0x40`) must have a synchsafe
  size in `6..tag_size`, a flag-byte count of 1, and zero reserved flag
  bits (mask `0x8f`). It validates the flag-data fields in order for each
  set flag. Update (`0x40`) requires length `0`, CRC (`0x20`) requires
  length `5` with five synchsafe bytes whose first byte must be at most
  `0x0f` to keep the CRC-32 within 32 bits, and restrictions (`0x10`)
  requires length `1`. The extended header size `ext_sz` must equal
  `6 + flag_data_bytes` exactly, counting each length byte and its payload.
  When a CRC is present (ID3v2.3 `ext_flags & 0x8000` or ID3v2.4
  `ext_flags & 0x20`), the probe verifies IEEE CRC-32 over the frames,
  excluding trailing padding in ID3v2.3 and including it in ID3v2.4.
  All ID3v2 tags undergo frame validation and must contain at least one valid
  frame. Frame IDs use `[A-Z0-9]`, and frame sizes must be nonzero and use
  the encoding for the tag version. Trailing all-zero padding is allowed only
  when there is no footer. Frame format flags determine the required metadata
  lengths, and `frame_sz` must strictly exceed the total metadata length.
  ID3v2.4 compression (`0x08`) requires the synchsafe data length indicator
  (`0x01`). The indicator requires `dli_val >= 1` and, for plain frames,
  exactly `dli_val == frame_sz - extra`, where `extra` is the total
  metadata length.
  Frame offset `off` is zero without a tag, or 10 plus the decoded size
  plus 10 if the footer is present. It must fit in the buffer.
  The four-byte header at `off` requires the 11-bit sync word, MPEG
  1/2/2.5 (`mpeg_version` 1/2/25), Layer I/II/III, bitrate index 1..14,
  and sample-rate index 0..2. It rejects reserved emphasis value 2 and
  forbidden MPEG-1 Layer II bitrate/channel-mode pairs. Bitrate and sample
  rate are looked up by version, layer where applicable, and header indices. Layer I uses
  `(12 * bitrate_bps / sample_rate + padding) * 4`. Layers II and III use
  `factor * bitrate_bps / sample_rate + padding`, with factor 144 for
  Layer II or MPEG-1 and 72 otherwise. Require
  `min_bytes <= frame_bytes <= len - off`, where
  `min_bytes = 4 + (has_crc ? 2 : 0) + overhead`. Layer I bit allocation
  requires 16 bytes for mono, 18, 20, 22, or 24 bytes for joint stereo according
  to mode extension 0..3 (bound 4, 8, 12, or 16 subbands), and 32 bytes for stereo
  or dual channel. Layer III side information requires 17 bytes for MPEG-1 mono and
  32 for MPEG-1 multichannel, or 9 bytes for MPEG-2/2.5 mono and 17 for
  MPEG-2/2.5 multichannel. Layer II uses zero overhead in this check.
- **OGG** requires at least 58 bytes and an `OggS` version 0 BOS page with
  `flags == 0x02` (BOS only), granule position 0, and `page_seq == 0`.
  The lacing table and body must fit in the buffer. The page must pass
  standard Ogg CRC-32 (`0x04c11db7` MSB-first) and carry exactly one 30-byte
  Vorbis identification packet with no extra segments or packets. Require
  type 1, `"vorbis"`, version 0, nonzero channels and sample rate,
  `6 <= bs0 <= bs1 <= 13`, and framing bit 1. Store Vorbis bitrate limits
  as signed `int32_t` values (`-1` means unset).
- **SMK** requires a 104-byte header (`RVN_SMK_HDR_SIZE`), `SMK2` or `SMK4`, dimensions in 1..4096, and `frames > 0`.
  Read the frame rate as signed 32-bit and `trees_size` at `0x34`. Count audio tracks 0..6 with bit 30 set in their little-endian descriptors at `0x48 + 4 * track` (bytes `0x48..0x63`).
  The corpus gate reads exactly the 104-byte header of each movie.
