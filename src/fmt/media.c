/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "media.h"

#include "core/core.h"

#include <stdbool.h>
#include <string.h>

static uint16_t read_u16_le(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_u32_le(const uint8_t *p)
{
    return read_u16_le(p) | ((uint32_t)read_u16_le(p + 2) << 16);
}

static int32_t read_i32_le(const uint8_t *p)
{
    uint32_t value = read_u32_le(p);

    if (value <= INT32_MAX)
        return (int32_t)value;
    return -1 - (int32_t)(UINT32_MAX - value);
}

static uint64_t read_u64_le(const uint8_t *p)
{
    return read_u32_le(p) | ((uint64_t)read_u32_le(p + 4) << 32);
}

static uint32_t read_u32_be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

const char *rvn_media_strerror(enum rvn_media_err err)
{
    switch (err) {
    case RVN_MEDIA_OK: return "success";
    case RVN_MEDIA_ERR_ARG: return "invalid argument";
    case RVN_MEDIA_ERR_FORMAT: return "invalid media format";
    case RVN_MEDIA_ERR_UNSUPPORTED: return "unsupported media format";
    case RVN_MEDIA_ERR_LIMIT: return "media size limit exceeded";
    }
    return "unknown media error";
}

enum rvn_media_err rvn_wav_parse(const uint8_t *buf, size_t len, struct rvn_wav_info *out)
{
    struct rvn_wav_info tmp = {0};
    bool seen_fmt = false;
    bool seen_data = false;

    if (!buf || !out)
        return RVN_MEDIA_ERR_ARG;
    if (len > RVN_MEDIA_MAX_BYTES)
        return RVN_MEDIA_ERR_LIMIT;
    if (len < 12u || memcmp(buf, "RIFF", 4) || memcmp(buf + 8, "WAVE", 4))
        return RVN_MEDIA_ERR_FORMAT;

    uint32_t riff_size = read_u32_le(buf + 4);
    if (riff_size < 4u || riff_size > len - 8u)
        return RVN_MEDIA_ERR_FORMAT;
    size_t riff_end = 8u + (size_t)riff_size;

    for (size_t pos = 12u; pos < riff_end;) {
        if (riff_end - pos < 8u)
            return RVN_MEDIA_ERR_FORMAT;
        const uint8_t *chunk = buf + pos;
        uint32_t ck_size = read_u32_le(chunk + 4);
        pos += 8u;
        if (ck_size > riff_end - pos)
            return RVN_MEDIA_ERR_FORMAT;
        size_t step = (size_t)ck_size + (ck_size & 1u);
        if (step > riff_end - pos)
            return RVN_MEDIA_ERR_FORMAT;

        if (memcmp(chunk, "fmt ", 4) == 0) {
            if (seen_fmt || ck_size < 16u)
                return RVN_MEDIA_ERR_FORMAT;
            seen_fmt = true;
            const uint8_t *fmt = buf + pos;
            tmp.format_tag = read_u16_le(fmt);
            if (tmp.format_tag != 1u)
                return RVN_MEDIA_ERR_UNSUPPORTED;

            tmp.channels = read_u16_le(fmt + 2);
            tmp.sample_rate = read_u32_le(fmt + 4);
            tmp.byte_rate = read_u32_le(fmt + 8);
            tmp.block_align = read_u16_le(fmt + 12);
            tmp.bits_per_sample = read_u16_le(fmt + 14);
            if (tmp.channels < 1u || tmp.channels > 8u || tmp.sample_rate == 0u ||
                (tmp.bits_per_sample != 8u && tmp.bits_per_sample != 16u &&
                 tmp.bits_per_sample != 24u && tmp.bits_per_sample != 32u) ||
                tmp.block_align != (uint16_t)(tmp.channels * (tmp.bits_per_sample / 8u)) ||
                (uint64_t)tmp.byte_rate != (uint64_t)tmp.sample_rate * tmp.block_align)
                return RVN_MEDIA_ERR_FORMAT;
        } else if (memcmp(chunk, "data", 4) == 0) {
            if (seen_data || !seen_fmt)
                return RVN_MEDIA_ERR_FORMAT;
            seen_data = true;
            tmp.data_offset = (uint32_t)pos;
            tmp.data_size = ck_size;
        }
        pos += step;
    }

    if (!seen_fmt || !seen_data || tmp.data_size % tmp.block_align != 0u)
        return RVN_MEDIA_ERR_FORMAT;
    tmp.sample_frames = tmp.data_size / tmp.block_align;
    *out = tmp;
    return RVN_MEDIA_OK;
}

static uint32_t ieee_crc32(const uint8_t *p, size_t len)
{
    uint32_t crc = UINT32_C(0xffffffff);
    for (size_t i = 0; i < len; ++i) {
        crc ^= p[i];
        for (unsigned bit = 0; bit < 8u; ++bit)
            crc = (crc >> 1) ^ ((crc & 1u) ? UINT32_C(0xedb88320) : 0u);
    }
    return crc ^ UINT32_C(0xffffffff);
}

static enum rvn_media_err parse_id3v2(const uint8_t *buf, size_t len, uint32_t *out_size)
{
    uint8_t ver = buf[3];
    if (ver < 2u || ver > 4u || buf[4] == 0xffu)
        return RVN_MEDIA_ERR_FORMAT;
    uint8_t bad_flags = ver == 2u ? 0x3fu : (ver == 3u ? 0x1fu : 0x0fu);
    if ((buf[5] & bad_flags) != 0u ||
        ((buf[6] | buf[7] | buf[8] | buf[9]) & 0x80u) != 0u)
        return RVN_MEDIA_ERR_FORMAT;
    uint32_t tag_size = ((uint32_t)buf[6] << 21) | ((uint32_t)buf[7] << 14) |
                        ((uint32_t)buf[8] << 7) | buf[9];
    if ((ver == 2u && (buf[5] & 0x40u) != 0u) ||
        (buf[5] & 0x80u) != 0u)
        return RVN_MEDIA_ERR_UNSUPPORTED;

    bool has_footer = ver == 4u && (buf[5] & 0x10u) != 0u;
    uint32_t id3_total = 10u + tag_size + (has_footer ? 10u : 0u);
    if (id3_total > len)
        return RVN_MEDIA_ERR_FORMAT;

    uint32_t frames_start = 10u;
    uint32_t decl_pad = 0u;
    bool has_decl_pad = false;
    bool has_ext_crc = false;
    uint32_t expected_crc = 0;
    if (ver == 3u && (buf[5] & 0x40u) != 0u) {
        if (tag_size < 10u)
            return RVN_MEDIA_ERR_FORMAT;
        uint32_t ext_sz = read_u32_be(buf + 10u);
        uint16_t ext_flags = (uint16_t)(((uint16_t)buf[14] << 8) | buf[15]);
        if ((ext_flags & 0x7fffu) != 0u ||
            ext_sz != ((ext_flags & 0x8000u) ? 10u : 6u) || 4u + ext_sz > tag_size)
            return RVN_MEDIA_ERR_FORMAT;
        decl_pad = read_u32_be(buf + 16u);
        if (decl_pad > tag_size - (4u + ext_sz))
            return RVN_MEDIA_ERR_FORMAT;
        if ((ext_flags & 0x8000u) != 0u) {
            has_ext_crc = true;
            expected_crc = read_u32_be(buf + 20u);
        }
        frames_start += 4u + ext_sz;
        has_decl_pad = true;
    } else if (ver == 4u && (buf[5] & 0x40u) != 0u) {
        if (tag_size < 6u || ((buf[10] | buf[11] | buf[12] | buf[13]) & 0x80u) != 0u ||
            buf[14] != 1u || (buf[15] & 0x8fu) != 0u)
            return RVN_MEDIA_ERR_FORMAT;
        uint32_t ext_sz = ((uint32_t)buf[10] << 21) | ((uint32_t)buf[11] << 14) |
                          ((uint32_t)buf[12] << 7) | buf[13];
        if (ext_sz < 6u || ext_sz > tag_size)
            return RVN_MEDIA_ERR_FORMAT;
        uint32_t need = 6u;
        if ((buf[15] & 0x40u) != 0u) {
            if (ext_sz < need + 1u || buf[10u + need] != 0u)
                return RVN_MEDIA_ERR_FORMAT;
            need += 1u;
        }
        if ((buf[15] & 0x20u) != 0u) {
            if (ext_sz < need + 6u || buf[10u + need] != 5u ||
                buf[10u + need + 1u] > 0x0fu ||
                ((buf[10u + need + 2u] | buf[10u + need + 3u] |
                  buf[10u + need + 4u] | buf[10u + need + 5u]) & 0x80u) != 0u)
                return RVN_MEDIA_ERR_FORMAT;
            has_ext_crc = true;
            expected_crc = ((uint32_t)buf[10u + need + 1u] << 28) |
                           ((uint32_t)buf[10u + need + 2u] << 21) |
                           ((uint32_t)buf[10u + need + 3u] << 14) |
                           ((uint32_t)buf[10u + need + 4u] << 7) |
                           (uint32_t)buf[10u + need + 5u];
            need += 6u;
        }
        if ((buf[15] & 0x10u) != 0u) {
            if (ext_sz < need + 2u || buf[10u + need] != 1u)
                return RVN_MEDIA_ERR_FORMAT;
            need += 2u;
        }
        if (ext_sz != need)
            return RVN_MEDIA_ERR_FORMAT;
        frames_start += ext_sz;
    }

    uint32_t end = 10u + tag_size;
    if (has_footer && (memcmp(buf + end, "3DI", 3) != 0 ||
                       memcmp(buf + end + 3u, buf + 3u, 7u) != 0))
        return RVN_MEDIA_ERR_FORMAT;

    uint32_t id_len = ver == 2u ? 3u : 4u;
    uint32_t hdr_len = ver == 2u ? 6u : 10u;
    uint32_t frame_count = 0u, actual_pad = 0u;
    for (uint32_t f = frames_start; f < end;) {
        if (buf[f] == 0u) {
            if (has_footer || frame_count == 0u)
                return RVN_MEDIA_ERR_FORMAT;
            for (uint32_t i = f; i < end; ++i) {
                if (buf[i] != 0u)
                    return RVN_MEDIA_ERR_FORMAT;
            }
            actual_pad = end - f;
            break;
        }
        if (end - f < hdr_len)
            return RVN_MEDIA_ERR_FORMAT;
        for (uint32_t i = 0u; i < id_len; ++i) {
            uint8_t c = buf[f + i];
            if (!(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9'))
                return RVN_MEDIA_ERR_FORMAT;
        }
        uint32_t frame_sz;
        if (ver == 2u) {
            frame_sz = ((uint32_t)buf[f + 3u] << 16) |
                       ((uint32_t)buf[f + 4u] << 8) | buf[f + 5u];
        } else if (ver == 3u) {
            frame_sz = read_u32_be(buf + f + 4u);
            if ((buf[f + 8u] & 0x1fu) != 0u || (buf[f + 9u] & 0x1fu) != 0u)
                return RVN_MEDIA_ERR_FORMAT;
        } else {
            if (((buf[f + 4u] | buf[f + 5u] | buf[f + 6u] | buf[f + 7u]) & 0x80u) != 0u ||
                (buf[f + 8u] & 0x8fu) != 0u || (buf[f + 9u] & 0xb0u) != 0u)
                return RVN_MEDIA_ERR_FORMAT;
            frame_sz = ((uint32_t)buf[f + 4u] << 21) | ((uint32_t)buf[f + 5u] << 14) |
                       ((uint32_t)buf[f + 6u] << 7) | buf[f + 7u];
        }
        if (frame_sz < 1u || frame_sz > end - (f + hdr_len))
            return RVN_MEDIA_ERR_FORMAT;
        if (ver == 3u) {
            uint8_t f9 = buf[f + 9u];
            uint32_t extra = ((f9 & 0x80u) ? 4u : 0u) +
                             ((f9 & 0x40u) ? 1u : 0u) + ((f9 & 0x20u) ? 1u : 0u);
            if (frame_sz <= extra ||
                ((f9 & 0x80u) != 0u && read_u32_be(buf + f + hdr_len) < 1u))
                return RVN_MEDIA_ERR_FORMAT;
        } else if (ver == 4u) {
            uint8_t f9 = buf[f + 9u];
            if ((f9 & 0x08u) != 0u && (f9 & 0x01u) == 0u)
                return RVN_MEDIA_ERR_FORMAT;
            uint32_t dli_skip = ((f9 & 0x40u) ? 1u : 0u) + ((f9 & 0x04u) ? 1u : 0u);
            uint32_t extra = dli_skip + ((f9 & 0x01u) ? 4u : 0u);
            if (frame_sz <= extra)
                return RVN_MEDIA_ERR_FORMAT;
            if ((f9 & 0x01u) != 0u) {
                const uint8_t *dli = buf + f + hdr_len + dli_skip;
                if (((dli[0] | dli[1] | dli[2] | dli[3]) & 0x80u) != 0u)
                    return RVN_MEDIA_ERR_FORMAT;
                uint32_t dli_val = ((uint32_t)dli[0] << 21) | ((uint32_t)dli[1] << 14) |
                                   ((uint32_t)dli[2] << 7) | dli[3];
                if (dli_val < 1u || ((f9 & 0x0eu) == 0u && dli_val != frame_sz - extra))
                    return RVN_MEDIA_ERR_FORMAT;
            }
            if ((f9 & 0x02u) != 0u)
                return RVN_MEDIA_ERR_UNSUPPORTED;
        }
        f += hdr_len + frame_sz;
        ++frame_count;
    }
    if (frame_count == 0u || (has_decl_pad && actual_pad != decl_pad))
        return RVN_MEDIA_ERR_FORMAT;
    uint32_t crc_end = (ver == 3u) ? (end - actual_pad) : end;
    if (has_ext_crc && ieee_crc32(buf + frames_start, crc_end - frames_start) != expected_crc)
        return RVN_MEDIA_ERR_FORMAT;

    *out_size = id3_total;
    return RVN_MEDIA_OK;
}

enum rvn_media_err rvn_mp3_probe(const uint8_t *buf, size_t len, struct rvn_mp3_info *out)
{
    static const uint16_t mpeg1_kbps[3][14] = {
        {32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
        {32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},
        {32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320}
    };
    static const uint16_t mpeg2_kbps[2][14] = {
        {32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},
        {8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160}
    };
    static const uint32_t sample_rates[4][3] = {
        {11025, 12000, 8000},
        {0, 0, 0},
        {22050, 24000, 16000},
        {44100, 48000, 32000}
    };
    static const uint8_t versions[] = {25, 0, 2, 1};
    struct rvn_mp3_info tmp = {0};
    size_t off = 0;

    if (!buf || !out)
        return RVN_MEDIA_ERR_ARG;
    if (len > RVN_MEDIA_MAX_BYTES)
        return RVN_MEDIA_ERR_LIMIT;

    if (len >= 10u && memcmp(buf, "ID3", 3) == 0) {
        enum rvn_media_err err = parse_id3v2(buf, len, &tmp.id3_size);
        if (err != RVN_MEDIA_OK)
            return err;
        off = tmp.id3_size;
    }

    if (len - off < 4u)
        return RVN_MEDIA_ERR_FORMAT;
    uint32_t h = read_u32_be(buf + off);
    uint32_t ver_bits = (h >> 19) & 3u;
    uint32_t layer_bits = (h >> 17) & 3u;
    uint32_t bitrate_idx = (h >> 12) & 0xfu;
    uint32_t sr_idx = (h >> 10) & 3u;
    uint32_t padding = (h >> 9) & 1u;
    uint32_t emphasis = h & 3u;
    uint8_t channel_mode = (uint8_t)((h >> 6) & 3u);
    if ((h >> 21) != 0x7ffu || ver_bits == 1u || layer_bits == 0u ||
        bitrate_idx < 1u || bitrate_idx > 14u || sr_idx >= 3u || emphasis == 2u)
        return RVN_MEDIA_ERR_FORMAT;

    tmp.mpeg_version = versions[ver_bits];
    tmp.layer = (uint8_t)(4u - layer_bits);
    tmp.sample_rate = sample_rates[ver_bits][sr_idx];
    uint32_t kbps = tmp.mpeg_version == 1u
        ? mpeg1_kbps[tmp.layer - 1u][bitrate_idx - 1u]
        : mpeg2_kbps[tmp.layer != 1u][bitrate_idx - 1u];
    if (tmp.mpeg_version == 1u && tmp.layer == 2u) {
        if ((channel_mode == 3u && kbps >= 224u) ||
            (channel_mode != 3u && (kbps == 32u || kbps == 48u || kbps == 56u || kbps == 80u)))
            return RVN_MEDIA_ERR_FORMAT;
    }
    tmp.bitrate_bps = kbps * 1000u;
    if (tmp.layer == 1u) {
        tmp.frame_bytes = (12u * tmp.bitrate_bps / tmp.sample_rate + padding) * 4u;
    } else {
        uint32_t factor = (tmp.layer == 2u || tmp.mpeg_version == 1u) ? 144u : 72u;
        tmp.frame_bytes = factor * tmp.bitrate_bps / tmp.sample_rate + padding;
    }
    tmp.has_crc = (uint8_t)(((h >> 16) & 1u) == 0u);
    tmp.channel_mode = channel_mode;
    uint32_t min_bytes = 4u + (tmp.has_crc ? 2u : 0u);
    if (tmp.layer == 1u) {
        uint32_t mode_ext = (h >> 4) & 3u;
        min_bytes += (channel_mode == 3u ? 16u :
                      (channel_mode == 1u ? 16u + (mode_ext + 1u) * 2u : 32u));
    } else if (tmp.layer == 3u) {
        min_bytes += (tmp.mpeg_version == 1u ? (channel_mode == 3u ? 17u : 32u)
                                            : (channel_mode == 3u ? 9u : 17u));
    }
    if (tmp.frame_bytes < min_bytes || tmp.frame_bytes > len - off)
        return RVN_MEDIA_ERR_FORMAT;

    tmp.frame_offset = (uint32_t)off;
    *out = tmp;
    return RVN_MEDIA_OK;
}

enum rvn_media_err rvn_ogg_probe(const uint8_t *buf, size_t len, struct rvn_ogg_info *out)
{
    struct rvn_ogg_info tmp = {0};
    size_t total_body = 0;
    size_t pkt0_len = 0;
    bool pkt0_complete = false;

    if (!buf || !out)
        return RVN_MEDIA_ERR_ARG;
    if (len > RVN_MEDIA_MAX_BYTES)
        return RVN_MEDIA_ERR_LIMIT;
    if (len < 58u || memcmp(buf, "OggS", 4) || buf[4] != 0u ||
        buf[5] != 0x02u || read_u64_le(buf + 6) != 0u ||
        read_u32_le(buf + 18) != 0u)
        return RVN_MEDIA_ERR_FORMAT;

    size_t page_segments = buf[26];
    size_t body_offset = 27u + page_segments;
    if (page_segments == 0u || body_offset > len)
        return RVN_MEDIA_ERR_FORMAT;

    for (size_t i = 0; i < page_segments; ++i) {
        if (pkt0_complete)
            return RVN_MEDIA_ERR_FORMAT;
        uint8_t seg = buf[27u + i];
        total_body += seg;
        pkt0_len += seg;
        pkt0_complete = seg < 255u;
    }
    if (!pkt0_complete || pkt0_len != 30u || total_body > len - body_offset)
        return RVN_MEDIA_ERR_FORMAT;

    uint32_t crc = 0;
    for (size_t i = 0; i < body_offset + total_body; ++i) {
        uint32_t byte = (i >= 22u && i <= 25u) ? 0u : buf[i];
        crc ^= byte << 24;
        for (unsigned bit = 0; bit < 8u; ++bit)
            crc = (crc << 1) ^ ((crc & UINT32_C(0x80000000)) ? UINT32_C(0x04c11db7) : 0u);
    }
    if (crc != read_u32_le(buf + 22))
        return RVN_MEDIA_ERR_FORMAT;

    const uint8_t *pkt = buf + body_offset;
    if (pkt[0] != 1u || memcmp(pkt + 1, "vorbis", 6))
        return RVN_MEDIA_ERR_FORMAT;

    tmp.vorbis_version = read_u32_le(pkt + 7);
    tmp.channels = pkt[11];
    tmp.sample_rate = read_u32_le(pkt + 12);
    tmp.blocksize_0_log2 = pkt[28] & 0x0fu;
    tmp.blocksize_1_log2 = pkt[28] >> 4;
    if (tmp.vorbis_version != 0u || tmp.channels == 0u || tmp.sample_rate == 0u ||
        tmp.blocksize_0_log2 < 6u || tmp.blocksize_0_log2 > tmp.blocksize_1_log2 ||
        tmp.blocksize_1_log2 > 13u || (pkt[29] & 1u) == 0u)
        return RVN_MEDIA_ERR_FORMAT;

    tmp.bitrate_max = read_i32_le(pkt + 16);
    tmp.bitrate_nom = read_i32_le(pkt + 20);
    tmp.bitrate_min = read_i32_le(pkt + 24);
    tmp.serial_no = read_u32_le(buf + 14);
    *out = tmp;
    return RVN_MEDIA_OK;
}

enum rvn_media_err rvn_smk_probe(const uint8_t *buf, size_t len, struct rvn_smk_info *out)
{
    struct rvn_smk_info tmp = {0};

    if (!buf || !out)
        return RVN_MEDIA_ERR_ARG;
    if (len > RVN_MEDIA_MAX_BYTES)
        return RVN_MEDIA_ERR_LIMIT;
    if (len < RVN_SMK_HDR_SIZE)
        return RVN_MEDIA_ERR_FORMAT;
    if (memcmp(buf, "SMK2", 4) == 0)
        tmp.version = 2;
    else if (memcmp(buf, "SMK4", 4) == 0)
        tmp.version = 4;
    else
        return RVN_MEDIA_ERR_FORMAT;

    tmp.width = read_u32_le(buf + 4);
    tmp.height = read_u32_le(buf + 8);
    tmp.frames = read_u32_le(buf + 12);
    if (tmp.width < 1u || tmp.width > 4096u ||
        tmp.height < 1u || tmp.height > 4096u || tmp.frames == 0u)
        return RVN_MEDIA_ERR_FORMAT;

    tmp.frame_rate = read_i32_le(buf + 16);
    tmp.flags = read_u32_le(buf + 20);
    tmp.trees_size = read_u32_le(buf + 0x34u);
    for (size_t i = 0; i < 7u; ++i) {
        if ((read_u32_le(buf + 0x48u + i * 4u) & (UINT32_C(1) << 30)) != 0u)
            ++tmp.audio_track_count;
    }
    *out = tmp;
    return RVN_MEDIA_OK;
}

uint64_t rvn_media_hash_wav(const struct rvn_wav_info *w)
{
    struct rvn_hash hash;

    if (!w)
        return 0;
    rvn_hash_init(&hash);
    rvn_hash_u16(&hash, w->format_tag);
    rvn_hash_u16(&hash, w->channels);
    rvn_hash_u16(&hash, w->block_align);
    rvn_hash_u16(&hash, w->bits_per_sample);
    rvn_hash_u32(&hash, w->sample_rate);
    rvn_hash_u32(&hash, w->byte_rate);
    rvn_hash_u32(&hash, w->data_offset);
    rvn_hash_u32(&hash, w->data_size);
    rvn_hash_u32(&hash, w->sample_frames);
    return rvn_hash_digest(&hash);
}

uint64_t rvn_media_hash_mp3(const struct rvn_mp3_info *m)
{
    struct rvn_hash hash;

    if (!m)
        return 0;
    rvn_hash_init(&hash);
    rvn_hash_u32(&hash, m->id3_size);
    rvn_hash_u32(&hash, m->frame_offset);
    rvn_hash_u32(&hash, m->frame_bytes);
    rvn_hash_u32(&hash, m->sample_rate);
    rvn_hash_u32(&hash, m->bitrate_bps);
    rvn_hash_bytes(&hash, &m->mpeg_version, 1);
    rvn_hash_bytes(&hash, &m->layer, 1);
    rvn_hash_bytes(&hash, &m->channel_mode, 1);
    rvn_hash_bytes(&hash, &m->has_crc, 1);
    return rvn_hash_digest(&hash);
}

uint64_t rvn_media_hash_ogg(const struct rvn_ogg_info *o)
{
    struct rvn_hash hash;

    if (!o)
        return 0;
    rvn_hash_init(&hash);
    rvn_hash_u32(&hash, o->vorbis_version);
    rvn_hash_u32(&hash, o->sample_rate);
    rvn_hash_u32(&hash, (uint32_t)o->bitrate_max);
    rvn_hash_u32(&hash, (uint32_t)o->bitrate_nom);
    rvn_hash_u32(&hash, (uint32_t)o->bitrate_min);
    rvn_hash_u32(&hash, o->serial_no);
    rvn_hash_bytes(&hash, &o->channels, 1);
    rvn_hash_bytes(&hash, &o->blocksize_0_log2, 1);
    rvn_hash_bytes(&hash, &o->blocksize_1_log2, 1);
    return rvn_hash_digest(&hash);
}

uint64_t rvn_media_hash_smk(const struct rvn_smk_info *s)
{
    struct rvn_hash hash;

    if (!s)
        return 0;
    rvn_hash_init(&hash);
    rvn_hash_u32(&hash, s->version);
    rvn_hash_u32(&hash, s->width);
    rvn_hash_u32(&hash, s->height);
    rvn_hash_u32(&hash, s->frames);
    rvn_hash_u32(&hash, s->flags);
    rvn_hash_u32(&hash, s->trees_size);
    rvn_hash_u32(&hash, (uint32_t)s->frame_rate);
    rvn_hash_bytes(&hash, &s->audio_track_count, 1);
    return rvn_hash_digest(&hash);
}
