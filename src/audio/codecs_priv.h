/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_AUDIO_CODECS_PRIV_H
#define RVN_AUDIO_CODECS_PRIV_H

#include <stddef.h>
#include <stdint.h>

struct rvn_codec_ogg;

int rvn_codec_mp3_decode_all(const uint8_t *buf, size_t len, uint32_t max_frames,
                             int16_t **out_pcm, uint32_t *out_frames,
                             uint32_t *out_rate, uint32_t *out_ch);
struct rvn_codec_ogg *rvn_codec_ogg_open_file(const char *path, uint32_t *out_rate,
                                              uint32_t *out_ch);
struct rvn_codec_ogg *rvn_codec_ogg_open_mem(const uint8_t *buf, size_t len,
                                             uint32_t *out_rate, uint32_t *out_ch);
uint32_t rvn_codec_ogg_read_stereo(struct rvn_codec_ogg *o, int16_t *out_stereo,
                                   uint32_t frames);
int rvn_codec_ogg_seek(struct rvn_codec_ogg *o, uint32_t frame);
void rvn_codec_ogg_close(struct rvn_codec_ogg *o);

#endif /* RVN_AUDIO_CODECS_PRIV_H */
