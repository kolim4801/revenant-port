/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_FMT_MEDIA_H
#define RVN_FMT_MEDIA_H

#include <stddef.h>
#include <stdint.h>

#define RVN_MEDIA_MAX_BYTES (64u * 1024u * 1024u)
#define RVN_SMK_HDR_SIZE 104u

enum rvn_media_err {
    RVN_MEDIA_OK = 0,
    RVN_MEDIA_ERR_ARG,
    RVN_MEDIA_ERR_FORMAT,
    RVN_MEDIA_ERR_UNSUPPORTED,
    RVN_MEDIA_ERR_LIMIT
};

struct rvn_wav_info {
    uint16_t format_tag, channels, block_align, bits_per_sample;
    uint32_t sample_rate, byte_rate, data_offset, data_size, sample_frames;
};

struct rvn_mp3_info {
    uint32_t id3_size, frame_offset, frame_bytes, sample_rate, bitrate_bps;
    uint8_t mpeg_version, layer, channel_mode, has_crc;
};

struct rvn_ogg_info {
    uint32_t vorbis_version, sample_rate;
    int32_t bitrate_max, bitrate_nom, bitrate_min;
    uint32_t serial_no;
    uint8_t channels, blocksize_0_log2, blocksize_1_log2;
};

struct rvn_smk_info {
    uint32_t version, width, height, frames, flags, trees_size;
    int32_t frame_rate;
    uint8_t audio_track_count;
};

const char *rvn_media_strerror(enum rvn_media_err err);

/* Updates *out only on RVN_MEDIA_OK and leaves it untouched on any error. */
enum rvn_media_err rvn_wav_parse(const uint8_t *buf, size_t len, struct rvn_wav_info *out);

/* Updates *out only on RVN_MEDIA_OK and leaves it untouched on any error. */
enum rvn_media_err rvn_mp3_probe(const uint8_t *buf, size_t len, struct rvn_mp3_info *out);

/* Updates *out only on RVN_MEDIA_OK and leaves it untouched on any error. */
enum rvn_media_err rvn_ogg_probe(const uint8_t *buf, size_t len, struct rvn_ogg_info *out);

/* Updates *out only on RVN_MEDIA_OK and leaves it untouched on any error. */
enum rvn_media_err rvn_smk_probe(const uint8_t *buf, size_t len, struct rvn_smk_info *out);

uint64_t rvn_media_hash_wav(const struct rvn_wav_info *w);
uint64_t rvn_media_hash_mp3(const struct rvn_mp3_info *m);
uint64_t rvn_media_hash_ogg(const struct rvn_ogg_info *o);
uint64_t rvn_media_hash_smk(const struct rvn_smk_info *s);

#endif /* RVN_FMT_MEDIA_H */
