/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "audio/codecs_priv.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define MINIMP3_NO_SIMD
#define MINIMP3_IMPLEMENTATION
#include "../../third_party/minimp3/minimp3.h"

int rvn_codec_mp3_decode_all(const uint8_t *buf, size_t len, uint32_t max_frames,
                            int16_t **out_pcm, uint32_t *out_frames,
                            uint32_t *out_rate, uint32_t *out_ch)
{
    if (!buf || !len || len > (size_t)INT_MAX ||
        !out_pcm || !out_frames || !out_rate || !out_ch) return -1;
    mp3dec_t *dec = malloc(sizeof *dec);
    if (!dec) return -3;
    mp3dec_init(dec);
    int16_t frame_buf[MINIMP3_MAX_SAMPLES_PER_FRAME], *pcm = NULL;
    uint32_t total_frames = 0, cap = 0, rate = 0, ch = 0;
    int result = -1;
    for (size_t pos = 0; pos < len;) {
        mp3dec_frame_info_t info = {0};
        int samples = mp3dec_decode_frame(dec, buf + pos, (int)(len - pos), frame_buf, &info);
        if (!info.frame_bytes) break;
        pos += (size_t)info.frame_bytes;
        if (samples <= 0) continue;
        if (info.channels < 1 || info.channels > 2 || info.hz <= 0) goto done;
        if (!total_frames) {
            rate = (uint32_t)info.hz;
            ch = (uint32_t)info.channels;
        }
        if (rate != (uint32_t)info.hz || ch != (uint32_t)info.channels) goto done;
        if ((uint32_t)samples > max_frames - total_frames) {
            result = -2;
            goto done;
        }
        uint32_t next_frames = total_frames + (uint32_t)samples;
        if (next_frames > cap) {
            uint32_t next_cap = cap ? (cap <= max_frames / 2u ? cap * 2u : max_frames) : 4096u;
            if (next_cap > max_frames) next_cap = max_frames;
            if (next_cap < next_frames) next_cap = next_frames;
            if (next_cap > SIZE_MAX / sizeof *pcm / ch) goto done;
            int16_t *grown = realloc(pcm, (size_t)next_cap * ch * sizeof *pcm);
            if (!grown) { result = -3; goto done; }
            pcm = grown;
            cap = next_cap;
        }
        memcpy(pcm + (size_t)total_frames * ch, frame_buf, (size_t)samples * ch * sizeof *pcm);
        total_frames = next_frames;
    }
    if (total_frames) {
        *out_pcm = pcm;
        *out_frames = total_frames;
        *out_rate = rate;
        *out_ch = ch;
        result = 0;
    }
done:
    free(dec);
    if (result) free(pcm);
    return result;
}
