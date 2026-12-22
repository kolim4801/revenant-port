/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L

#include "fmt/media.h"
#include "vfs/vfs.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

/* Stereo 16-bit PCM at 8 kHz, with one byte of JUNK and its pad byte. */
static const uint8_t wav[62] = {
    'R', 'I', 'F', 'F', 54, 0, 0, 0, 'W', 'A', 'V', 'E',
    'J', 'U', 'N', 'K', 1, 0, 0, 0, 42, 0,
    'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0, 0x40, 0x1f, 0, 0,
    0x00, 0x7d, 0, 0, 4, 0, 16, 0,
    'd', 'a', 't', 'a', 8, 0, 0, 0
};
static const uint8_t mp3[417] = {0xff, 0xfb, 0x90, 0};
static const uint8_t tagged_mp3[32 + 208] = {
    'I', 'D', '3', 4, 0, 0x10, 0, 0, 0, 12,
    'T', 'I', 'T', '2', 0, 0, 0, 2, 0, 0, 3, 'a',
    '3', 'D', 'I', 4, 0, 0x10, 0, 0, 0, 12,
    0xff, 0xf2, 0x80, 0xc0
};
static const uint8_t extended_tagged_mp3[38 + 208] = {
    'I', 'D', '3', 4, 0, 0x50, 0, 0, 0, 18,
    0, 0, 0, 6, 1, 0,
    'T', 'I', 'T', '2', 0, 0, 0, 2, 0, 0, 3, 'a',
    '3', 'D', 'I', 4, 0, 0x50, 0, 0, 0, 18,
    0xff, 0xf2, 0x80, 0xc0
};
static const uint8_t all_ext_flags_mp3[47 + 208] = {
    'I', 'D', '3', 4, 0, 0x50, 0, 0, 0, 27,
    0, 0, 0, 15, 1, 0x70, 0, 5, 1, 2, 3, 4, 5, 1, 0,
    'T', 'I', 'T', '2', 0, 0, 0, 2, 0, 0, 3, 'a',
    '3', 'D', 'I', 4, 0, 0x50, 0, 0, 0, 27,
    0xff, 0xf2, 0x80, 0xc0
};
static const uint8_t id3v23_mp3[34 + 208] = {
    'I', 'D', '3', 3, 0, 0x40, 0, 0, 0, 24,
    0, 0, 0, 6, 0, 0, 0, 0, 0, 2,
    'T', 'I', 'T', '2', 0, 0, 0, 2, 0, 0, 0, 'a',
    0, 0,
    0xff, 0xf2, 0x80, 0xc0
};
static const uint8_t id3v22_mp3[18 + 208] = {
    'I', 'D', '3', 2, 0, 0, 0, 0, 0, 8,
    'T', 'T', '2', 0, 0, 2, 0, 'a',
    0xff, 0xf2, 0x80, 0xc0
};
static const uint8_t ogg[58] = {
    'O', 'g', 'g', 'S', 0, 2, [14] = 0x12,
    [26] = 1, 30, 1, 'v', 'o', 'r', 'b', 'i', 's',
    [39] = 2, 0x44, 0xac, [48] = 0xf4, 1, [56] = 0xb8, 1
};
static const uint8_t smk[RVN_SMK_HDR_SIZE] = {
    'S', 'M', 'K', '2', 0x80, 2, 0, 0, 240, 0, 0, 0, 10, 0, 0, 0,
    0x18, 0xfc, 0xff, 0xff, 2,
    [0x34] = 64, [0x4b] = 0x40, [0x63] = 0x40, [0x67] = 0x40
};

static void stamp_ogg_crc(uint8_t *page, size_t len)
{
    uint32_t crc = 0;

    memset(page + 22, 0, 4);
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint32_t)page[i] << 24;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc << 1) ^ ((crc & UINT32_C(0x80000000)) ? UINT32_C(0x04c11db7) : 0u);
    }
    for (unsigned i = 0; i < 4; ++i)
        page[22 + i] = (uint8_t)(crc >> (8 * i));
}

static uint32_t ieee_crc32(const uint8_t *p, size_t len)
{
    uint32_t crc = ~0u;

    for (size_t i = 0; i < len; ++i) {
        crc ^= p[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1u) ? UINT32_C(0xedb88320) : 0u);
    }
    return crc ^ ~0u;
}

static void stamp_v24_crc(uint8_t *dst, const uint8_t *frame, size_t len)
{
    uint32_t crc = ieee_crc32(frame, len);
    dst[0] = (crc >> 28) & 0xf;
    dst[1] = (crc >> 21) & 0x7f;
    dst[2] = (crc >> 14) & 0x7f;
    dst[3] = (crc >> 7) & 0x7f;
    dst[4] = crc & 0x7f;
}

static void make_v24_ext(uint8_t *buf)
{
    memcpy(buf, all_ext_flags_mp3, sizeof all_ext_flags_mp3);
    stamp_v24_crc(buf + 18, buf + 25, 12);
}

static const uint8_t v24_padded_mp3[36 + 208] = {
    'I', 'D', '3', 4, 0, 0x40, 0, 0, 0, 26,
    0, 0, 0, 12, 1, 0x20, 5, 0, 0, 0, 0, 0,
    'T', 'I', 'T', '2', 0, 0, 0, 2, 0, 0, 0, 'A',
    0, 0,
    0xff, 0xf2, 0x80, 0xc0
};

static const uint8_t v24_dli_mp3[26 + 208] = {
    'I', 'D', '3', 4, 0, 0, 0, 0, 0, 16,
    'T', 'I', 'T', '2', 0, 0, 0, 6, 0, 0x01,
    0, 0, 0, 2, 0, 'A',
    0xff, 0xf2, 0x80, 0xc0
};

static void make_v23_crc(uint8_t *buf)
{
    memcpy(buf, id3v23_mp3, 20);
    memcpy(buf + 24, id3v23_mp3 + 20, sizeof id3v23_mp3 - 20);
    buf[9] = 28;
    buf[13] = 10;
    buf[14] = 0x80;
    uint32_t crc = ieee_crc32(buf + 24, 12);
    for (unsigned i = 0; i < 4; ++i)
        buf[20 + i] = (uint8_t)(crc >> (24 - 8 * i));
}

#define CHECK_HASH(kind, info, field) do { \
    uint64_t digest = rvn_media_hash_##kind(&(info)); \
    CHECK(digest != 0 && digest == rvn_media_hash_##kind(&(info))); \
    ++(info).field; \
    CHECK(digest != rvn_media_hash_##kind(&(info))); \
    CHECK(rvn_media_hash_##kind(NULL) == 0); \
} while (0)

static void synthetic(void)
{
    struct rvn_wav_info w;
    struct rvn_mp3_info m;
    struct rvn_ogg_info o;
    struct rvn_smk_info s;
    uint8_t ogg_buf[58];
    uint8_t smk4[sizeof smk];
    uint8_t v24_ext[sizeof all_ext_flags_mp3];
    uint8_t v24_padded[sizeof v24_padded_mp3];
    uint8_t v23_crc[38 + 208];

    CHECK(rvn_wav_parse(wav, sizeof wav, &w) == RVN_MEDIA_OK);
    CHECK(w.format_tag == 1 && w.channels == 2 && w.sample_rate == 8000);
    CHECK(w.bits_per_sample == 16 && w.block_align == 4 && w.byte_rate == 32000);
    CHECK(w.data_offset == 54 && w.data_size == 8 && w.sample_frames == 2);
    CHECK_HASH(wav, w, sample_frames);

    CHECK(rvn_mp3_probe(mp3, sizeof mp3, &m) == RVN_MEDIA_OK);
    CHECK(m.id3_size == 0 && m.frame_offset == 0 && m.frame_bytes == 417);
    CHECK(m.mpeg_version == 1 && m.layer == 3 && m.sample_rate == 44100);
    CHECK(m.bitrate_bps == 128000 && m.channel_mode == 0 && m.has_crc == 0);
    CHECK(rvn_mp3_probe(tagged_mp3, sizeof tagged_mp3, &m) == RVN_MEDIA_OK);
    CHECK(m.id3_size == 32 && m.frame_offset == 32 && m.frame_bytes == 208);
    CHECK(m.mpeg_version == 2 && m.layer == 3 && m.sample_rate == 22050);
    CHECK(m.bitrate_bps == 64000 && m.channel_mode == 3 && m.has_crc == 1);
    CHECK_HASH(mp3, m, frame_bytes);
    CHECK(rvn_mp3_probe(extended_tagged_mp3, sizeof extended_tagged_mp3, &m) == RVN_MEDIA_OK);
    CHECK(m.id3_size == 38 && m.frame_offset == 38);
    make_v24_ext(v24_ext);
    CHECK(rvn_mp3_probe(v24_ext, sizeof v24_ext, &m) == RVN_MEDIA_OK);
    CHECK(m.id3_size == 47 && m.frame_offset == 47);
    memcpy(v24_padded, v24_padded_mp3, sizeof v24_padded);
    stamp_v24_crc(v24_padded + 17, v24_padded + 22, 14);
    CHECK(rvn_mp3_probe(v24_padded, sizeof v24_padded, &m) == RVN_MEDIA_OK);
    CHECK(m.id3_size == 36 && m.frame_offset == 36);
    CHECK(rvn_mp3_probe(v24_dli_mp3, sizeof v24_dli_mp3, &m) == RVN_MEDIA_OK);
    make_v23_crc(v23_crc);
    CHECK(rvn_mp3_probe(v23_crc, sizeof v23_crc, &m) == RVN_MEDIA_OK);
    CHECK(m.id3_size == 38 && m.frame_offset == 38);
    CHECK(rvn_mp3_probe(id3v23_mp3, sizeof id3v23_mp3, &m) == RVN_MEDIA_OK);
    CHECK(m.id3_size == 34 && m.frame_offset == 34 && m.frame_bytes == 208);
    CHECK(rvn_mp3_probe(id3v22_mp3, sizeof id3v22_mp3, &m) == RVN_MEDIA_OK);
    CHECK(m.id3_size == 18 && m.frame_offset == 18 && m.frame_bytes == 208);

    memcpy(ogg_buf, ogg, sizeof ogg_buf);
    uint8_t *packet = ogg_buf + 28;
    memset(packet + 16, 0xff, 4);
    packet[20] = 0xf4;
    packet[21] = 0x01;
    memset(packet + 24, 0xff, 4);
    stamp_ogg_crc(ogg_buf, sizeof ogg_buf);
    CHECK(rvn_ogg_probe(ogg_buf, sizeof ogg_buf, &o) == RVN_MEDIA_OK);
    CHECK(o.vorbis_version == 0 && o.channels == 2 && o.sample_rate == 44100);
    CHECK(o.bitrate_max == -1 && o.bitrate_nom == 500 && o.bitrate_min == -1);
    CHECK(o.serial_no == 0x12 && o.blocksize_0_log2 == 8 && o.blocksize_1_log2 == 11);
    CHECK_HASH(ogg, o, serial_no);

    CHECK(rvn_smk_probe(smk, sizeof smk, &s) == RVN_MEDIA_OK);
    CHECK(s.version == 2 && s.width == 640 && s.height == 240 && s.frames == 10);
    CHECK(s.frame_rate == -1000 && s.flags == 2);
    CHECK(s.audio_track_count == 2 && s.trees_size == 64);
    CHECK_HASH(smk, s, audio_track_count);
    memcpy(smk4, smk, sizeof smk4);
    smk4[3] = '4';
    CHECK(rvn_smk_probe(smk4, sizeof smk4, &s) == RVN_MEDIA_OK);
    CHECK(s.version == 4 && s.audio_track_count == 2);
}

#define EXPECT_ERROR(probe, bytes, len, info, error) do { \
    unsigned char snapshot[sizeof(info)]; \
    memset(&(info), 0xa5, sizeof(info)); \
    memcpy(snapshot, &(info), sizeof snapshot); \
    CHECK(probe((bytes), (len), &(info)) == (error)); \
    CHECK(memcmp(&(info), snapshot, sizeof snapshot) == 0); \
} while (0)

#define CHECK_ARGUMENTS(probe, fixture, info) do { \
    CHECK(probe((fixture), sizeof(fixture), NULL) == RVN_MEDIA_ERR_ARG); \
    EXPECT_ERROR(probe, NULL, sizeof(fixture), info, RVN_MEDIA_ERR_ARG); \
    EXPECT_ERROR(probe, fixture, oversized, info, RVN_MEDIA_ERR_LIMIT); \
} while (0)

#define BAD_BYTE(probe, fixture, offset, value, info, error) do { \
    uint8_t changed[sizeof(fixture)]; \
    memcpy(changed, fixture, sizeof changed); \
    changed[offset] = (value); \
    EXPECT_ERROR(probe, changed, sizeof changed, info, error); \
} while (0)

#define BAD_OGG_BYTE(base, offset, value, info) do { \
    uint8_t changed[sizeof(base)]; \
    memcpy(changed, base, sizeof changed); \
    changed[offset] = (value); \
    stamp_ogg_crc(changed, 28u + changed[27]); \
    EXPECT_ERROR(rvn_ogg_probe, changed, sizeof changed, info, RVN_MEDIA_ERR_FORMAT); \
} while (0)

static void adversarial(void)
{
    struct rvn_wav_info w;
    struct rvn_mp3_info m;
    struct rvn_ogg_info o;
    struct rvn_smk_info s;
    const size_t oversized = (size_t)RVN_MEDIA_MAX_BYTES + 1u;
    uint8_t duplicate_fmt[sizeof wav + 24];
    uint8_t data_first[sizeof wav];
    uint8_t buf[12 + sizeof mp3];
    uint8_t v24_ext[sizeof all_ext_flags_mp3];
    uint8_t v24_padded[sizeof v24_padded_mp3];
    uint8_t v23_crc[38 + 208];
    const uint8_t v24_compressed[24 + 208] = {
        'I', 'D', '3', 4, 0, 0, 0, 0, 0, 14,
        'T', 'I', 'T', '2', 0, 0, 0, 4, 0, 0x09, 0, 0, 0, 2,
        0xff, 0xf2, 0x80, 0xc0
    };
    const uint8_t v23_compressed[24 + 208] = {
        'I', 'D', '3', 3, 0, 0, 0, 0, 0, 14,
        'T', 'I', 'T', '2', 0, 0, 0, 4, 0, 0x80, 0, 0, 0, 2,
        0xff, 0xf2, 0x80, 0xc0
    };
    uint8_t layer2[731] = {0xff, 0xfd, 0xb0, 0xc0};
    const uint8_t empty_tag_mp3[20 + 208] = {
        'I', 'D', '3', 4, 0, 0x10, 0, 0, 0, 0,
        '3', 'D', 'I', 4, 0, 0x10, 0, 0, 0, 0,
        0xff, 0xf2, 0x80, 0xc0
    };
    const uint8_t empty_extended_tag_mp3[26 + 208] = {
        'I', 'D', '3', 4, 0, 0x50, 0, 0, 0, 6,
        0, 0, 0, 6, 1, 0,
        '3', 'D', 'I', 4, 0, 0x50, 0, 0, 0, 6,
        0xff, 0xf2, 0x80, 0xc0
    };
    const uint8_t padding_only_tag_mp3[22 + 208] = {
        'I', 'D', '3', 4, 0, 0, 0, 0, 0, 12,
        [22] = 0xff, 0xf2, 0x80, 0xc0
    };
    uint8_t valid_ogg[sizeof ogg];
    uint8_t multi_packet_ogg[59];

    CHECK_ARGUMENTS(rvn_wav_parse, wav, w);
    CHECK_ARGUMENTS(rvn_mp3_probe, mp3, m);
    CHECK_ARGUMENTS(rvn_ogg_probe, ogg, o);
    CHECK_ARGUMENTS(rvn_smk_probe, smk, s);

    BAD_BYTE(rvn_wav_parse, wav, 30, 2, w, RVN_MEDIA_ERR_UNSUPPORTED);
    EXPECT_ERROR(rvn_wav_parse, wav, sizeof wav - 1, w, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_wav_parse, wav, 42, 2, w, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_wav_parse, wav, 38, 1, w, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_wav_parse, wav, 50, 7, w, RVN_MEDIA_ERR_FORMAT);
    memcpy(duplicate_fmt, wav, sizeof wav);
    memcpy(duplicate_fmt + sizeof wav, wav + 22, 24);
    duplicate_fmt[4] += 24;
    EXPECT_ERROR(rvn_wav_parse, duplicate_fmt, sizeof duplicate_fmt, w, RVN_MEDIA_ERR_FORMAT);
    memcpy(data_first, wav, 22);
    memcpy(data_first + 22, wav + 46, 16);
    memcpy(data_first + 38, wav + 22, 24);
    EXPECT_ERROR(rvn_wav_parse, data_first, sizeof data_first, w, RVN_MEDIA_ERR_FORMAT);

    BAD_BYTE(rvn_mp3_probe, tagged_mp3, 9, 0x82, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, tagged_mp3, 3, 3, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, tagged_mp3, 3, 5, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, tagged_mp3, 24, 'X', m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, tagged_mp3, 31, 1, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, tagged_mp3, 10, 0, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, extended_tagged_mp3, 13, 5, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, extended_tagged_mp3, 13, 19, m, RVN_MEDIA_ERR_FORMAT);
    EXPECT_ERROR(rvn_mp3_probe, empty_tag_mp3, sizeof empty_tag_mp3, m,
                 RVN_MEDIA_ERR_FORMAT);
    EXPECT_ERROR(rvn_mp3_probe, empty_extended_tag_mp3, sizeof empty_extended_tag_mp3, m,
                 RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, extended_tagged_mp3, 15, 0x20, m, RVN_MEDIA_ERR_FORMAT);
    make_v24_ext(v24_ext);
    BAD_BYTE(rvn_mp3_probe, v24_ext, 18, 0x80, m, RVN_MEDIA_ERR_FORMAT);
    EXPECT_ERROR(rvn_mp3_probe, padding_only_tag_mp3, sizeof padding_only_tag_mp3,
                 m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, id3v23_mp3, 13, 4, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, v24_ext, 22, v24_ext[22] ^ 1, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, v24_ext, 18, 0x10, m, RVN_MEDIA_ERR_FORMAT);
    memcpy(v24_padded, v24_padded_mp3, sizeof v24_padded);
    stamp_v24_crc(v24_padded + 17, v24_padded + 22, 12);
    EXPECT_ERROR(rvn_mp3_probe, v24_padded, sizeof v24_padded, m,
                 RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, v24_dli_mp3, 23, 3, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, v24_dli_mp3, 19, 0x02, m, RVN_MEDIA_ERR_UNSUPPORTED);
    make_v23_crc(v23_crc);
    v23_crc[23] ^= 1;
    EXPECT_ERROR(rvn_mp3_probe, v23_crc, sizeof v23_crc, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, v24_compressed, 19, 0x08, m, RVN_MEDIA_ERR_FORMAT);
    EXPECT_ERROR(rvn_mp3_probe, v24_compressed, sizeof v24_compressed, m,
                 RVN_MEDIA_ERR_FORMAT);
    EXPECT_ERROR(rvn_mp3_probe, v23_compressed, sizeof v23_compressed, m,
                 RVN_MEDIA_ERR_FORMAT);
    /* Remove the extended header and set tag-level unsynchronisation. */
    memcpy(buf, id3v23_mp3, 10);
    memcpy(buf + 10, id3v23_mp3 + 20, sizeof id3v23_mp3 - 20);
    buf[5] = 0x80;
    buf[9] = 14;
    EXPECT_ERROR(rvn_mp3_probe, buf, sizeof id3v23_mp3 - 10, m,
                 RVN_MEDIA_ERR_UNSUPPORTED);
    memcpy(buf, tagged_mp3, 12);
    memcpy(buf + 12, mp3, sizeof mp3);
    buf[3] = 2;
    buf[5] = 0x20;
    EXPECT_ERROR(rvn_mp3_probe, buf, sizeof buf, m, RVN_MEDIA_ERR_FORMAT);
    buf[3] = 3;
    buf[5] = 0x10;
    EXPECT_ERROR(rvn_mp3_probe, buf, sizeof buf, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, mp3, 1, 0xeb, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, mp3, 1, 0xf9, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, mp3, 2, 0xf0, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, mp3, 2, 0x9c, m, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_mp3_probe, mp3, 3, 2, m, RVN_MEDIA_ERR_FORMAT);
    /* MPEG-1 Layer I at 32 kbps and 48 kHz. */
    uint8_t layer1[64] = {0xff, 0xff, 0x14, 0x00};
    EXPECT_ERROR(rvn_mp3_probe, layer1, sizeof layer1, m, RVN_MEDIA_ERR_FORMAT);
    layer1[3] = 0xc0;
    CHECK(rvn_mp3_probe(layer1, sizeof layer1, &m) == RVN_MEDIA_OK);
    CHECK(m.frame_bytes == 32);
    layer1[3] = 0x80;
    EXPECT_ERROR(rvn_mp3_probe, layer1, sizeof layer1, m, RVN_MEDIA_ERR_FORMAT);
    for (unsigned mode_ext = 0; mode_ext < 4; ++mode_ext) {
        layer1[3] = (uint8_t)(0x40u | (mode_ext << 4));
        layer1[1] = 0xff;
        CHECK(rvn_mp3_probe(layer1, sizeof layer1, &m) == RVN_MEDIA_OK &&
              m.frame_bytes == 32 && m.channel_mode == 1);
        layer1[1] = 0xfe;
        CHECK(rvn_mp3_probe(layer1, sizeof layer1, &m) == RVN_MEDIA_OK &&
              m.frame_bytes == 32 && m.channel_mode == 1);
    }

    /* MPEG-1 Layer II at 224 kbps mono and 32 kbps stereo. */
    EXPECT_ERROR(rvn_mp3_probe, layer2, sizeof layer2, m, RVN_MEDIA_ERR_FORMAT);
    layer2[2] = 0x10;
    layer2[3] = 0;
    EXPECT_ERROR(rvn_mp3_probe, layer2, sizeof layer2, m, RVN_MEDIA_ERR_FORMAT);
    EXPECT_ERROR(rvn_mp3_probe, mp3, sizeof mp3 - 1, m, RVN_MEDIA_ERR_FORMAT);

    memcpy(valid_ogg, ogg, sizeof valid_ogg);
    stamp_ogg_crc(valid_ogg, sizeof valid_ogg);
    BAD_OGG_BYTE(valid_ogg, 0, 'X', o);
    BAD_OGG_BYTE(valid_ogg, 5, 0, o);
    BAD_OGG_BYTE(valid_ogg, 5, 0x06, o);
    BAD_OGG_BYTE(valid_ogg, 5, 0x0a, o);
    BAD_OGG_BYTE(valid_ogg, 6, 1, o);
    BAD_OGG_BYTE(valid_ogg, 27, 29, o);
    BAD_OGG_BYTE(valid_ogg, 56, 0xb5, o);
    BAD_OGG_BYTE(valid_ogg, 57, 0, o);
    valid_ogg[22] ^= 1;
    EXPECT_ERROR(rvn_ogg_probe, valid_ogg, sizeof valid_ogg, o, RVN_MEDIA_ERR_FORMAT);
    valid_ogg[22] ^= 1;

    memcpy(multi_packet_ogg, valid_ogg, 28);
    multi_packet_ogg[26] = 2;
    multi_packet_ogg[27] = 30;
    multi_packet_ogg[28] = 0;
    memcpy(multi_packet_ogg + 29, valid_ogg + 28, 30);
    stamp_ogg_crc(multi_packet_ogg, sizeof multi_packet_ogg);
    EXPECT_ERROR(rvn_ogg_probe, multi_packet_ogg, sizeof multi_packet_ogg, o,
                 RVN_MEDIA_ERR_FORMAT);

    EXPECT_ERROR(rvn_smk_probe, smk, sizeof smk - 1, s, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_smk_probe, smk, 3, '3', s, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_smk_probe, smk, 5, 0x10, s, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_smk_probe, smk, 8, 0, s, RVN_MEDIA_ERR_FORMAT);
    BAD_BYTE(rvn_smk_probe, smk, 12, 0, s, RVN_MEDIA_ERR_FORMAT);
}

struct census {
    size_t wavs, mp3s, oggs, smks;
};

static int ascii_tolower(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static int has_extension(const char *path, const char *extension)
{
    const char *suffix = strrchr(path, '.');
    if (!suffix)
        return 0;
    while (*suffix && ascii_tolower((unsigned char)*suffix) == *extension) {
        ++suffix;
        ++extension;
    }
    return *suffix == '\0' && *extension == '\0';
}

static int is_media_path(const char *path)
{
    return (has_extension(path, ".wav") || has_extension(path, ".mp3") ||
            has_extension(path, ".ogg") || has_extension(path, ".smk"));
}

static char *join_path(const char *dir, const char *name)
{
    size_t size = strlen(dir) + strlen(name) + 2;
    char *path = malloc(size);
    CHECK(path);
    snprintf(path, size, "%s/%s", dir, name);
    return path;
}

static void count_media(const char *path, const uint8_t *bytes, size_t len,
                        struct census *count)
{
    enum rvn_media_err err;
    if (has_extension(path, ".wav")) {
        struct rvn_wav_info info;
        err = rvn_wav_parse(bytes, len, &info);
        ++count->wavs;
    } else if (has_extension(path, ".mp3")) {
        struct rvn_mp3_info info;
        err = rvn_mp3_probe(bytes, len, &info);
        ++count->mp3s;
    } else if (has_extension(path, ".ogg")) {
        struct rvn_ogg_info info;
        err = rvn_ogg_probe(bytes, len, &info);
        ++count->oggs;
    } else {
        struct rvn_smk_info info;
        CHECK(has_extension(path, ".smk"));
        err = rvn_smk_probe(bytes, len, &info);
        ++count->smks;
    }
    if (err != RVN_MEDIA_OK)
        fprintf(stderr, "%s: %s\n", path, rvn_media_strerror(err));
    CHECK(err == RVN_MEDIA_OK);
}

static struct census scan_archive_under(struct rvn_vfs *vfs, const char *root,
                                        const char *rel_path)
{
    struct census count = {0};
    struct rvn_vfs_entry_info *entries = NULL;
    size_t entry_count = 0;

    rvn_vfs_init(vfs);
    CHECK(rvn_vfs_mount_zip_under(vfs, root, rel_path) == RVN_VFS_OK);
    CHECK(rvn_vfs_list(vfs, "", &entries, &entry_count) == RVN_VFS_OK);
    for (size_t i = 0; i < entry_count; ++i) {
        const char *name = entries[i].path;
        if (!is_media_path(name))
            continue;
        uint8_t *bytes = NULL;
        size_t len = 0;
        CHECK(rvn_vfs_read(vfs, name, RVN_MEDIA_MAX_BYTES, &bytes, &len) == RVN_VFS_OK);
        count_media(name, bytes, len, &count);
        free(bytes);
    }
    free(entries);
    rvn_vfs_destroy(vfs);
    return count;
}

static void scan_file_at(int dir_fd, const char *name, const char *label,
                         struct census *count)
{
    int fd = openat(dir_fd, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    CHECK(fd >= 0);
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && S_ISREG(st.st_mode));
    FILE *file = fdopen(fd, "rb");
    CHECK(file);
    if (has_extension(name, ".smk")) {
        uint8_t header[RVN_SMK_HDR_SIZE];
        CHECK(fread(header, 1, sizeof header, file) == sizeof header);
        count_media(label, header, sizeof header, count);
    } else {
        CHECK(fseek(file, 0, SEEK_END) == 0);
        long size = ftell(file);
        CHECK(size >= 0 && size <= RVN_MEDIA_MAX_BYTES);
        CHECK(fseek(file, 0, SEEK_SET) == 0);
        uint8_t *bytes = malloc((size_t)size + 1);
        CHECK(bytes);
        CHECK(fread(bytes, 1, (size_t)size, file) == (size_t)size);
        count_media(label, bytes, (size_t)size, count);
        free(bytes);
    }
    CHECK(fclose(file) == 0);
}

static struct census scan_directory_at(int root_fd, const char *subdir)
{
    struct census count = {0};
    int sub_fd = openat(root_fd, subdir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    CHECK(sub_fd >= 0);
    DIR *dir = fdopendir(sub_fd);
    CHECK(dir);
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            CHECK(errno == 0);
            break;
        }
        if (is_media_path(entry->d_name)) {
            char *label = join_path(subdir, entry->d_name);
            scan_file_at(dirfd(dir), entry->d_name, label, &count);
            free(label);
        }
    }
    CHECK(closedir(dir) == 0);
    return count;
}

static void owner_corpus(const char *root)
{
    int root_fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(root_fd >= 0);
    struct rvn_vfs *vfs = malloc(sizeof *vfs);
    CHECK(vfs);
    struct census resources = scan_archive_under(vfs, root, "resources.rvr");
    CHECK(resources.wavs == 1057 && resources.mp3s == 6 &&
          resources.oggs == 0 && resources.smks == 0);

    struct census loose = {0};
    scan_file_at(root_fd, "open.wav", "open.wav", &loose);
    CHECK(loose.wavs == 1 && loose.mp3s == 0 && loose.oggs == 0 && loose.smks == 0);

    struct census module = scan_archive_under(vfs, root, "Modules/Ahkuilon.rvm");
    free(vfs);
    CHECK(module.wavs == 0 && module.mp3s == 1743 && module.oggs == 0 && module.smks == 0);

    struct census disk = scan_directory_at(root_fd, "Disk2");
    CHECK(disk.wavs == 0 && disk.mp3s == 3 && disk.oggs == 0 && disk.smks == 4);

    struct census music = scan_directory_at(root_fd, "Music");
    CHECK(music.wavs == 0 && music.mp3s == 0 && music.oggs == 13 && music.smks == 0);

    size_t wavs = resources.wavs + loose.wavs + module.wavs + disk.wavs + music.wavs;
    size_t mp3s = resources.mp3s + loose.mp3s + module.mp3s + disk.mp3s + music.mp3s;
    size_t oggs = resources.oggs + loose.oggs + module.oggs + disk.oggs + music.oggs;
    size_t smks = resources.smks + loose.smks + module.smks + disk.smks + music.smks;
    CHECK(wavs == 1058 && mp3s == 1752 && oggs == 13 && smks == 4);
    CHECK(close(root_fd) == 0);
}

int main(int argc, char **argv)
{
    const char *owner = argc > 1 && argv[1][0] ? argv[1] : getenv("RVN_OWNER_DIR");

    synthetic();
    adversarial();
    if (owner && *owner)
        owner_corpus(owner);
    return EXIT_SUCCESS;
}
