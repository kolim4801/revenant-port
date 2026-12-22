/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "audio/codecs_priv.h"
#include <limits.h>
#include <stdlib.h>

#define STB_VORBIS_NO_PUSHDATA_API
#include "../../third_party/stb_vorbis/stb_vorbis.c"

struct rvn_codec_ogg { stb_vorbis *v; };

static struct rvn_codec_ogg *ogg_open(stb_vorbis *v, uint32_t *out_rate, uint32_t *out_ch)
{
    if (!v) return NULL;
    stb_vorbis_info info = stb_vorbis_get_info(v);
    struct rvn_codec_ogg *o = NULL;
    if (info.sample_rate > 0 && info.channels > 0) o = malloc(sizeof *o);
    if (!o) {
        stb_vorbis_close(v);
        return NULL;
    }
    o->v = v;
    *out_rate = (uint32_t)info.sample_rate;
    *out_ch = (uint32_t)info.channels;
    return o;
}

struct rvn_codec_ogg *rvn_codec_ogg_open_file(const char *path, uint32_t *out_rate, uint32_t *out_ch)
{
    int err;
    if (!path || !out_rate || !out_ch) return NULL;
    return ogg_open(stb_vorbis_open_filename(path, &err, NULL), out_rate, out_ch);
}

struct rvn_codec_ogg *rvn_codec_ogg_open_mem(const uint8_t *buf, size_t len,
                                             uint32_t *out_rate, uint32_t *out_ch)
{
    int err;
    if (!buf || !len || len > (size_t)INT_MAX || !out_rate || !out_ch) return NULL;
    return ogg_open(stb_vorbis_open_memory(buf, (int)len, &err, NULL), out_rate, out_ch);
}

uint32_t rvn_codec_ogg_read_stereo(struct rvn_codec_ogg *o, int16_t *out_stereo, uint32_t frames)
{
    if (!o || !o->v || !out_stereo || !frames) return 0u;
    if (frames > (uint32_t)(INT_MAX / 2)) frames = (uint32_t)(INT_MAX / 2);
    int n = stb_vorbis_get_samples_short_interleaved(o->v, 2, out_stereo, (int)(frames * 2u));
    return n > 0 ? (uint32_t)n : 0u;
}

int rvn_codec_ogg_seek(struct rvn_codec_ogg *o, uint32_t frame)
{
    if (!o || !o->v) return -1;
    return stb_vorbis_seek(o->v, frame) ? 0 : -1;
}

void rvn_codec_ogg_close(struct rvn_codec_ogg *o)
{
    if (!o) return;
    stb_vorbis_close(o->v);
    free(o);
}
