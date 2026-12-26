/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "audio/audio.h"
#include "audio/codecs_priv.h"
#include "core/core.h"
#include "fmt/def.h"
#include "fmt/media.h"
#include "vfs/vfs.h"
#include <SDL.h>
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *rvn_audio_component(void) { return "audio"; }

const char *rvn_audio_strerror(enum rvn_audio_err err)
{
  switch (err) {
    case RVN_AUDIO_OK: return "success";
    case RVN_AUDIO_ERR_ARG: return "invalid argument";
    case RVN_AUDIO_ERR_FORMAT: return "invalid audio format";
    case RVN_AUDIO_ERR_UNSUPPORTED: return "unsupported audio format";
    case RVN_AUDIO_ERR_LIMIT: return "audio limit exceeded";
    case RVN_AUDIO_ERR_OOM: return "out of memory";
    case RVN_AUDIO_ERR_IO: return "audio I/O error";
    case RVN_AUDIO_ERR_STATE: return "SDL audio error";
  }
  return "unknown audio error";
}

void rvn_audio_clip_init(struct rvn_audio_clip *clip)
{
  if (clip) *clip = (struct rvn_audio_clip){0};
}

void rvn_audio_clip_free(struct rvn_audio_clip *clip)
{
  if (clip) {
    free(clip->samples);
    rvn_audio_clip_init(clip);
  }
}

static enum rvn_audio_err map_media_err(enum rvn_media_err e)
{
  switch (e) {
    case RVN_MEDIA_OK: return RVN_AUDIO_OK;
    case RVN_MEDIA_ERR_ARG: return RVN_AUDIO_ERR_ARG;
    case RVN_MEDIA_ERR_UNSUPPORTED: return RVN_AUDIO_ERR_UNSUPPORTED;
    case RVN_MEDIA_ERR_LIMIT: return RVN_AUDIO_ERR_LIMIT;
    default: return RVN_AUDIO_ERR_FORMAT;
  }
}

static enum rvn_audio_err resample_to_44100_stereo(const int16_t *src, uint32_t src_frames,
                                                  uint32_t src_rate, uint32_t src_ch,
                                                  struct rvn_audio_clip *out)
{
  if (!src || !out || !src_frames || !src_rate || src_ch < 1 || src_ch > 8)
    return RVN_AUDIO_ERR_ARG;
  uint64_t dst_frames64 = src_rate == RVN_AUDIO_RATE ? src_frames :
    ((uint64_t)src_frames * RVN_AUDIO_RATE + src_rate - 1u) / src_rate;
  if (!dst_frames64 || dst_frames64 > RVN_AUDIO_MAX_PCM_FRAMES ||
      dst_frames64 > SIZE_MAX / (2u * sizeof(int16_t)))
    return RVN_AUDIO_ERR_LIMIT;

  int16_t *pcm = malloc((size_t)dst_frames64 * 2u * sizeof *pcm);
  if (!pcm) return RVN_AUDIO_ERR_OOM;
  uint64_t step = ((uint64_t)src_rate << 16) / RVN_AUDIO_RATE;
  for (size_t i = 0; i < dst_frames64; ++i) {
    uint64_t pos = i * step;
    size_t frame = (size_t)(pos >> 16);
    if (frame >= src_frames) frame = src_frames - 1u;
    size_t next = frame + 1u < src_frames ? frame + 1u : frame;
    int32_t frac = (int32_t)(pos & 0xffffu);
    for (size_t ch = 0; ch < 2; ++ch) {
      size_t input_ch = src_ch == 1 ? 0 : ch;
      int32_t a = src[frame * src_ch + input_ch];
      int32_t b = src[next * src_ch + input_ch];
      pcm[i * 2u + ch] = (int16_t)(a + (int32_t)(((int64_t)(b - a) * frac) >> 16));
    }
  }
  rvn_audio_clip_free(out);
  *out = (struct rvn_audio_clip){
    .samples = pcm,
    .frame_count = (uint32_t)dst_frames64,
    .sample_rate = RVN_AUDIO_RATE,
    .orig_sample_rate = src_rate,
    .orig_channels = src_ch
  };
  return RVN_AUDIO_OK;
}

enum rvn_audio_err rvn_audio_decode_wav(const uint8_t *buf, size_t len,
                                       struct rvn_audio_clip *out)
{
  if (!out || !buf) return RVN_AUDIO_ERR_ARG;
  struct rvn_wav_info info;
  enum rvn_media_err err = rvn_wav_parse(buf, len, &info);
  if (err != RVN_MEDIA_OK) return map_media_err(err);
  if (!info.sample_frames || !info.sample_rate || !info.channels || info.channels > 8)
    return RVN_AUDIO_ERR_FORMAT;
  if ((uint64_t)info.sample_frames * RVN_AUDIO_RATE >
      (uint64_t)RVN_AUDIO_MAX_PCM_FRAMES * info.sample_rate ||
      info.sample_frames > SIZE_MAX / sizeof(int16_t) / info.channels)
    return RVN_AUDIO_ERR_LIMIT;
  if (info.data_offset > len || info.data_size > len - info.data_offset)
    return RVN_AUDIO_ERR_FORMAT;

  if (info.format_tag != 1 ||
      (info.bits_per_sample != 8 && info.bits_per_sample != 16 &&
       info.bits_per_sample != 24 && info.bits_per_sample != 32))
    return RVN_AUDIO_ERR_UNSUPPORTED;
  unsigned bytes = info.bits_per_sample / 8u;
  if (info.block_align < bytes * info.channels ||
      info.sample_frames > info.data_size / info.block_align)
    return RVN_AUDIO_ERR_FORMAT;

  int16_t *pcm = malloc((size_t)info.sample_frames * info.channels * sizeof *pcm);
  if (!pcm) return RVN_AUDIO_ERR_OOM;
  const uint8_t *frame = buf + info.data_offset;
  for (size_t f = 0; f < info.sample_frames; ++f, frame += info.block_align) {
    for (size_t ch = 0; ch < info.channels; ++ch) {
      const uint8_t *p = frame + ch * bytes;
      uint32_t word = bytes == 1 ? ((uint32_t)p[0] ^ 0x80u) << 8 :
        (uint32_t)p[bytes - 2u] | ((uint32_t)p[bytes - 1u] << 8);
      int32_t sample = (int32_t)word - (word >= 0x8000u ? 65536 : 0);
      pcm[f * info.channels + ch] = (int16_t)sample;
    }
  }
  enum rvn_audio_err result =
    resample_to_44100_stereo(pcm, info.sample_frames, info.sample_rate, info.channels, out);
  free(pcm);
  return result;
}

enum rvn_audio_err rvn_audio_decode_mp3(const uint8_t *buf, size_t len, struct rvn_audio_clip *out)
{
  if (!buf || !out) return RVN_AUDIO_ERR_ARG;
  struct rvn_mp3_info info;
  enum rvn_media_err me = rvn_mp3_probe(buf, len, &info);
  if (me != RVN_MEDIA_OK) return map_media_err(me);
  uint32_t max_src = info.sample_rate > RVN_AUDIO_RATE ?
    (uint32_t)(((uint64_t)RVN_AUDIO_MAX_PCM_FRAMES * info.sample_rate) / RVN_AUDIO_RATE) :
    RVN_AUDIO_MAX_PCM_FRAMES;
  int16_t *pcm = NULL;
  uint32_t frames = 0, rate = 0, ch = 0;
  int rc = rvn_codec_mp3_decode_all(buf, len, max_src, &pcm, &frames, &rate, &ch);
  if (rc == -2) return RVN_AUDIO_ERR_LIMIT;
  if (rc == -3) return RVN_AUDIO_ERR_OOM;
  if (rc != 0) return RVN_AUDIO_ERR_FORMAT;
  enum rvn_audio_err err = resample_to_44100_stereo(pcm, frames, rate, ch, out);
  free(pcm);
  return err;
}

enum rvn_audio_err rvn_audio_decode_ogg(const uint8_t *buf, size_t len, struct rvn_audio_clip *out)
{
  if (!buf || !out) return RVN_AUDIO_ERR_ARG;
  struct rvn_ogg_info info;
  enum rvn_media_err me = rvn_ogg_probe(buf, len, &info);
  if (me != RVN_MEDIA_OK) return map_media_err(me);
  uint32_t rate = 0, ch = 0, frames = 0, capacity = 0;
  void *ogg = rvn_codec_ogg_open_mem(buf, len, &rate, &ch);
  if (!ogg) return RVN_AUDIO_ERR_FORMAT;
  uint32_t max_src = rate > RVN_AUDIO_RATE ?
    (uint32_t)(((uint64_t)RVN_AUDIO_MAX_PCM_FRAMES * rate) / RVN_AUDIO_RATE) :
    RVN_AUDIO_MAX_PCM_FRAMES;
  int16_t *pcm = NULL, chunk[2048 * 2];
  enum rvn_audio_err err = RVN_AUDIO_OK;
  for (uint32_t n; (n = rvn_codec_ogg_read_stereo(ogg, chunk, 2048u)) != 0;) {
    if (n > max_src - frames) {
      err = RVN_AUDIO_ERR_LIMIT;
      goto done;
    }
    if (frames + n > capacity) {
      capacity = capacity > max_src / 2u ? max_src : capacity * 2u;
      if (capacity < frames + n) capacity = frames + n;
      int16_t *grown = realloc(pcm, (size_t)capacity * 2u * sizeof *pcm);
      if (!grown) {
        err = RVN_AUDIO_ERR_OOM;
        goto done;
      }
      pcm = grown;
    }
    memcpy(pcm + (size_t)frames * 2u, chunk, (size_t)n * 2u * sizeof *pcm);
    frames += n;
  }
done:
  rvn_codec_ogg_close(ogg);
  if (err == RVN_AUDIO_OK)
    err = frames ? resample_to_44100_stereo(pcm, frames, rate, 2u, out) : RVN_AUDIO_ERR_FORMAT;
  free(pcm);
  if (err == RVN_AUDIO_OK) out->orig_channels = ch;
  return err;
}

uint64_t rvn_audio_pcm_digest(const int16_t *pcm, uint32_t frames)
{
  struct rvn_hash h;
  rvn_hash_init(&h);
  rvn_hash_u32(&h, frames);
  if (pcm)
    for (size_t i = 0; i < (size_t)frames * 2u; ++i)
      rvn_hash_u16(&h, (uint16_t)pcm[i]);
  return rvn_hash_digest(&h);
}

uint64_t rvn_audio_clip_digest(const struct rvn_audio_clip *c)
{
  if (!c) return 0;
  struct rvn_hash h;
  rvn_hash_init(&h);
  rvn_hash_u32(&h, c->frame_count);
  rvn_hash_u32(&h, c->sample_rate);
  rvn_hash_u32(&h, c->orig_sample_rate);
  rvn_hash_u32(&h, c->orig_channels);
  if (c->samples)
    for (size_t i = 0; i < (size_t)c->frame_count * 2u; ++i)
      rvn_hash_u16(&h, (uint16_t)c->samples[i]);
  return rvn_hash_digest(&h);
}

void rvn_audio_stream_init(struct rvn_audio_stream *s)
{
  if (s) *s = (struct rvn_audio_stream){0};
}

void rvn_audio_stream_close(struct rvn_audio_stream *s)
{
  if (!s) return;
  if (s->ogg) rvn_codec_ogg_close(s->ogg);
  free(s->ogg_buf);
  rvn_audio_clip_free(&s->mem_clip);
  rvn_audio_stream_init(s);
}

enum rvn_audio_err rvn_audio_stream_open_ogg_file(struct rvn_audio_stream *s, const char *path, int loop)
{
  if (!s || !path || !*path) return RVN_AUDIO_ERR_ARG;
  FILE *f = fopen(path, "rb");
  if (!f) return RVN_AUDIO_ERR_IO;
  uint8_t hdr[4096];
  size_t n = fread(hdr, 1, sizeof hdr, f);
  int io_err = ferror(f);
  fclose(f);
  if (io_err) return RVN_AUDIO_ERR_IO;
  struct rvn_ogg_info info;
  enum rvn_media_err me = rvn_ogg_probe(hdr, n, &info);
  if (me != RVN_MEDIA_OK) return map_media_err(me);
  uint32_t rate = 0, ch = 0;
  void *ogg = rvn_codec_ogg_open_file(path, &rate, &ch);
  if (!ogg) return RVN_AUDIO_ERR_IO;
  rvn_audio_stream_close(s);
  *s = (struct rvn_audio_stream){.kind = 1, .ogg = ogg, .src_rate = rate, .src_ch = ch, .loop = loop ? 1 : 0};
  return RVN_AUDIO_OK;
}

enum rvn_audio_err rvn_audio_stream_open_ogg_mem(struct rvn_audio_stream *s, const uint8_t *buf, size_t len, int loop)
{
  if (!s || !buf) return RVN_AUDIO_ERR_ARG;
  if (len > RVN_MEDIA_MAX_BYTES) return RVN_AUDIO_ERR_LIMIT;
  struct rvn_ogg_info info;
  enum rvn_media_err me = rvn_ogg_probe(buf, len, &info);
  if (me != RVN_MEDIA_OK) return map_media_err(me);
  uint8_t *copy = malloc(len);
  if (!copy) return RVN_AUDIO_ERR_OOM;
  memcpy(copy, buf, len);
  uint32_t rate = 0, ch = 0;
  void *ogg = rvn_codec_ogg_open_mem(copy, len, &rate, &ch);
  if (!ogg) {
    free(copy);
    return RVN_AUDIO_ERR_FORMAT;
  }
  rvn_audio_stream_close(s);
  *s = (struct rvn_audio_stream){.kind = 1, .ogg = ogg, .ogg_buf = copy,
    .src_rate = rate, .src_ch = ch, .loop = loop ? 1 : 0};
  return RVN_AUDIO_OK;
}

enum rvn_audio_err rvn_audio_stream_open_mp3_mem(struct rvn_audio_stream *s, const uint8_t *buf, size_t len, int loop)
{
  if (!s || !buf) return RVN_AUDIO_ERR_ARG;
  struct rvn_audio_clip clip = {0};
  enum rvn_audio_err err = rvn_audio_decode_mp3(buf, len, &clip);
  if (err != RVN_AUDIO_OK) return err;
  rvn_audio_stream_close(s);
  *s = (struct rvn_audio_stream){.kind = 2, .mem_clip = clip,
    .src_rate = RVN_AUDIO_RATE, .src_ch = 2u, .loop = loop ? 1 : 0};
  return RVN_AUDIO_OK;
}

enum rvn_audio_err rvn_audio_stream_seek(struct rvn_audio_stream *s, uint32_t frame)
{
  if (!s || !s->kind) return RVN_AUDIO_ERR_STATE;
  s->eof = 0;
  s->frac_pos = 0;
  s->resamp_valid = 0;
  if (s->kind == 2) {
    if (frame > s->mem_clip.frame_count) return RVN_AUDIO_ERR_ARG;
    s->pos = frame;
    return RVN_AUDIO_OK;
  }
  uint64_t sf = s->src_rate == RVN_AUDIO_RATE ? frame : ((uint64_t)frame * s->src_rate) / RVN_AUDIO_RATE;
  if (sf > UINT32_MAX) return RVN_AUDIO_ERR_ARG;
  return rvn_codec_ogg_seek(s->ogg, (uint32_t)sf) == 0 ? RVN_AUDIO_OK : RVN_AUDIO_ERR_STATE;
}

static int ogg_next_stereo(struct rvn_audio_stream *s, int16_t lr[2])
{
  if (rvn_codec_ogg_read_stereo(s->ogg, lr, 1u)) return 1;
  return s->loop && rvn_codec_ogg_seek(s->ogg, 0) == 0 &&
    rvn_codec_ogg_read_stereo(s->ogg, lr, 1u) != 0;
}

uint32_t rvn_audio_stream_read(struct rvn_audio_stream *s, int16_t *out_stereo, uint32_t frames)
{
  if (!out_stereo || !frames) return 0;
  memset(out_stereo, 0, (size_t)frames * 2u * sizeof *out_stereo);
  if (!s || !s->kind || s->eof) return 0;
  uint32_t done = 0;
  if (s->kind == 2) {
    for (; done < frames; ++done) {
      if (s->pos >= s->mem_clip.frame_count) {
        if (!s->loop || !s->mem_clip.frame_count) { s->eof = 1; break; }
        s->pos = 0;
      }
      memcpy(out_stereo + (size_t)done * 2u,
             s->mem_clip.samples + (size_t)s->pos++ * 2u, 2u * sizeof *out_stereo);
    }
  } else if (s->src_rate == RVN_AUDIO_RATE) {
    while (done < frames) {
      int16_t *dst = out_stereo + (size_t)done * 2u;
      uint32_t got = rvn_codec_ogg_read_stereo(s->ogg, dst, frames - done);
      if (!got && s->loop && rvn_codec_ogg_seek(s->ogg, 0) == 0)
        got = rvn_codec_ogg_read_stereo(s->ogg, dst, frames - done);
      if (!got) { s->eof = 1; break; }
      done += got;
    }
  } else {
    uint64_t step = ((uint64_t)s->src_rate << 16) / RVN_AUDIO_RATE;
    if (!s->resamp_valid) {
      if (!ogg_next_stereo(s, s->resamp_prev)) { s->eof = 1; return 0; }
      s->resamp_valid = ogg_next_stereo(s, s->resamp_curr) ? 1 : 2;
    }
    for (; done < frames && !s->eof; ++done) {
      int64_t f = (int64_t)(s->frac_pos & 0xffffu);
      for (size_t ch = 0; ch < 2; ++ch) {
        int64_t a = s->resamp_prev[ch];
        int64_t b = s->resamp_valid == 2 ? a : s->resamp_curr[ch];
        out_stereo[(size_t)done * 2u + ch] =
          (int16_t)((a * (65536 - f) + b * f) / 65536);
      }
      uint64_t pos = s->frac_pos + step;
      while (pos >= 65536u) {
        if (s->resamp_valid == 2) { s->eof = 1; break; }
        pos -= 65536u;
        memcpy(s->resamp_prev, s->resamp_curr, 2u * sizeof *s->resamp_prev);
        s->resamp_valid = ogg_next_stereo(s, s->resamp_curr) ? 1 : 2;
      }
      s->frac_pos = (uint32_t)(pos & 0xffffu);
    }
  }
  return done;
}

enum { MOVIE_BUF_MAX_FRAMES = 262144u };

struct rvn_audio_movie_buf {
  size_t capacity, read_pos, queued;
  uint32_t src_rate, frac_pos;
  int16_t prev_l, prev_r;
  int16_t *samples;
};

struct rvn_audio_movie_buf *rvn_audio_movie_buf_create(uint32_t capacity_frames)
{
  if (capacity_frames < 1024u) capacity_frames = 1024u;
  if (capacity_frames > MOVIE_BUF_MAX_FRAMES) capacity_frames = MOVIE_BUF_MAX_FRAMES;
  struct rvn_audio_movie_buf *b = malloc(sizeof *b);
  if (!b) return NULL;
  int16_t *samples = malloc((size_t)capacity_frames * 2u * sizeof *samples);
  if (!samples) {
    free(b);
    return NULL;
  }
  *b = (struct rvn_audio_movie_buf){.capacity = capacity_frames, .samples = samples};
  return b;
}

void rvn_audio_movie_buf_destroy(struct rvn_audio_movie_buf **b)
{
  if (!b || !*b) return;
  free((*b)->samples);
  free(*b);
  *b = NULL;
}

void rvn_audio_movie_buf_clear(struct rvn_audio_movie_buf *b)
{
  if (b) *b = (struct rvn_audio_movie_buf){.capacity = b->capacity, .samples = b->samples};
}

size_t rvn_audio_movie_buf_queued(const struct rvn_audio_movie_buf *b)
{
  return b ? b->queued : 0;
}

static int16_t movie_sample(const uint8_t *pcm, uint8_t bits)
{
  if (bits == 8u) return (int16_t)(((int32_t)pcm[0] - 128) * 256);
  int32_t sample = (int32_t)pcm[0] + (int32_t)pcm[1] * 256;
  return (int16_t)(sample > INT16_MAX ? sample - 65536 : sample);
}

static int movie_buf_write(struct rvn_audio_movie_buf *b, int16_t l, int16_t r)
{
  if (b->queued == b->capacity) {
    if (b->capacity == MOVIE_BUF_MAX_FRAMES) return -1;
    size_t new_capacity = b->capacity * 2u;
    if (new_capacity > MOVIE_BUF_MAX_FRAMES) new_capacity = MOVIE_BUF_MAX_FRAMES;
    int16_t *samples = malloc(new_capacity * 2u * sizeof *samples);
    if (!samples) return -1;
    size_t first = b->capacity - b->read_pos;
    memcpy(samples, b->samples + b->read_pos * 2u, first * 2u * sizeof *samples);
    memcpy(samples + first * 2u, b->samples, (b->queued - first) * 2u * sizeof *samples);
    free(b->samples);
    b->samples = samples;
    b->capacity = new_capacity;
    b->read_pos = 0;
  }
  size_t pos = b->read_pos + b->queued;
  if (pos >= b->capacity) pos -= b->capacity;
  b->samples[pos * 2u] = l;
  b->samples[pos * 2u + 1u] = r;
  ++b->queued;
  return 0;
}

int rvn_audio_movie_buf_push(struct rvn_audio_movie_buf *b, const uint8_t *pcm, size_t len,
                            uint32_t src_rate, uint8_t channels, uint8_t bits)
{
  if (!b || !pcm || (channels != 1u && channels != 2u) ||
      (bits != 8u && bits != 16u) || src_rate < 4000u || src_rate > 96000u) return -1;

  const uint32_t unit = 65536u;
  uint32_t step = (uint32_t)(((uint64_t)src_rate * unit) / RVN_AUDIO_RATE);
  size_t sample_bytes = bits / 8u;
  size_t frame_bytes = channels * sample_bytes;
  size_t src_frames = len / frame_bytes;
  /* Advance the resampler even if the remaining output cannot be queued. */
  int failed = 0;
  for (size_t frame = 0; frame < src_frames; ++frame, pcm += frame_bytes) {
    int16_t l = movie_sample(pcm, bits);
    int16_t r = channels == 1u ? l : movie_sample(pcm + sample_bytes, bits);
    if (b->src_rate != src_rate) {
      /* Start a new interpolation interval on the first frame or a rate change. */
      b->src_rate = src_rate;
      b->frac_pos = step;
      if (!failed) failed = movie_buf_write(b, l, r);
    } else {
      /* Positions are relative to the previous input frame, even across pushes. */
      while (b->frac_pos <= unit) {
        if (!failed) {
          int64_t f = b->frac_pos, prev = unit - f;
          failed = movie_buf_write(b, (int16_t)((b->prev_l * prev + l * f) / unit),
                                        (int16_t)((b->prev_r * prev + r * f) / unit));
        }
        b->frac_pos += step;
      }
      b->frac_pos -= unit;
    }
    b->prev_l = l;
    b->prev_r = r;
  }
  return failed;
}

static void movie_buf_pop(struct rvn_audio_movie_buf *b, int16_t *out, size_t frames)
{
  size_t count = frames < b->queued ? frames : b->queued;
  size_t first = b->capacity - b->read_pos;
  if (first > count) first = count;
  size_t second = count - first;
  memcpy(out, b->samples + b->read_pos * 2u, first * 2u * sizeof *out);
  memcpy(out + first * 2u, b->samples, second * 2u * sizeof *out);
  memset(out + count * 2u, 0, (frames - count) * 2u * sizeof *out);
  b->read_pos += count;
  if (b->read_pos >= b->capacity) b->read_pos -= b->capacity;
  b->queued -= count;
}

void rvn_audio_compute_spatial(int32_t dx, int32_t dy, int32_t max_dist, uint8_t base_gain,
                               uint8_t *out_gain, int8_t *out_pan)
{
  if (max_dist <= 0) {
    if (out_gain) *out_gain = base_gain;
    if (out_pan) *out_pan = 0;
    return;
  }
  if (out_gain) {
    /* Each square fits int64_t. Their sum may reach 2^63. */
    uint64_t dist_sq = (uint64_t)((int64_t)dx * dx) + (uint64_t)((int64_t)dy * dy);
    uint64_t max_sq = (uint64_t)((int64_t)max_dist * max_dist);
    double gain = dist_sq >= max_sq ? 0.0 :
      base_gain * (max_dist - sqrt((double)dist_sq)) / max_dist;
    *out_gain = gain > 255.0 ? 255u : (uint8_t)gain;
  }
  if (out_pan) {
    int64_t pan = (int64_t)dx * 100 / max_dist;
    *out_pan = (int8_t)(pan < -100 ? -100 : pan > 100 ? 100 : pan);
  }
}

void rvn_audio_eax_reverb_params(int32_t eax_env, uint8_t *out_wet, uint8_t *out_decay)
{
  static const uint8_t params[][2] = {
    {26, 42}, /* Generic */
    {14, 28}, /* PaddedCell */
    {22, 38}, /* Room */
    {28, 44}, /* Bathroom */
    {18, 30}, /* LivingRoom */
    {34, 50}, /* StoneRoom */
    {36, 54}, /* Auditorium */
    {40, 56}, /* ConcertHall */
    {50, 64}, /* Cave */
    {42, 56}, /* Arena */
    {42, 58}, /* Hangar */
    {16, 32}, /* CarpetedHallway */
    {28, 46}, /* Hallway */
    {34, 52}, /* StoneCorridor */
    { 8, 25}, /* Alley */
    { 0,  0}, /* Forest */
    { 0,  0}, /* City */
    { 8, 25}, /* Mountains */
    { 8, 25}, /* Quarry */
    { 0,  0}, /* Plain */
    { 8, 25}, /* ParkingLot */
    {48, 62}, /* SewerPipe */
    {46, 58}, /* Underwater */
    {50, 64}, /* Drugged */
    {54, 68}, /* Dizzy */
    {58, 72}, /* Psychotic */
  };
  int valid = eax_env >= 0 && (size_t)eax_env < sizeof params / sizeof params[0];
  if (out_wet) *out_wet = valid ? params[eax_env][0] : 0;
  if (out_decay) *out_decay = valid ? params[eax_env][1] : 0;
}

void rvn_audio_mixer_init(struct rvn_audio_mixer *m)
{
  if (m) *m = (struct rvn_audio_mixer){.master_vol = 80, .sfx_vol = 100,
                                    .music_vol = 70, .next_id = 1};
}

void rvn_audio_mixer_set_volumes(struct rvn_audio_mixer *m, uint8_t master,
                                 uint8_t sfx, uint8_t music)
{
  if (!m) return;
  m->master_vol = master > 100u ? 100u : master;
  m->sfx_vol = sfx > 100u ? 100u : sfx;
  m->music_vol = music > 100u ? 100u : music;
}

enum rvn_audio_err rvn_audio_mixer_play(struct rvn_audio_mixer *m,
                                       const struct rvn_audio_clip *clip, uint8_t gain,
                                       int8_t pan, int loop, uint32_t *out_id)
{
  if (!m || !clip || !clip->samples || !clip->frame_count) return RVN_AUDIO_ERR_ARG;
  for (size_t i = 0; i < sizeof m->voices / sizeof m->voices[0]; ++i) {
    struct rvn_audio_voice *v = &m->voices[i];
    if (v->active) continue;
    uint32_t id = m->next_id++;
    if (!id) id = m->next_id++;
    *v = (struct rvn_audio_voice){.clip = clip, .id = id, .loop = loop != 0,
                                 .gain = gain > 100u ? 100u : gain,
                                 .pan = pan < -100 ? -100 : pan > 100 ? 100 : pan,
                                 .active = 1};
    if (out_id) *out_id = id;
    return RVN_AUDIO_OK;
  }
  return RVN_AUDIO_ERR_LIMIT;
}

void rvn_audio_mixer_stop(struct rvn_audio_mixer *m, uint32_t id)
{
  if (!m || !id) return;
  for (size_t i = 0; i < sizeof m->voices / sizeof m->voices[0]; ++i)
    if (m->voices[i].id == id) m->voices[i].active = 0;
}

void rvn_audio_mixer_stop_all(struct rvn_audio_mixer *m)
{
  if (!m) return;
  memset(m->voices, 0, sizeof m->voices);
  memset(m->rev_l, 0, sizeof m->rev_l);
  memset(m->rev_r, 0, sizeof m->rev_r);
  m->rev_pos = 0u;
  m->rev_tail_frames = 0u;
}

void rvn_audio_mixer_set_music(struct rvn_audio_mixer *m, struct rvn_audio_stream *music)
{
  if (!m) return;
  m->music = music;
  m->music_fade_from = NULL;
  m->music_fade_pos = 0u;
  m->music_fade_len = 0u;
}

void rvn_audio_mixer_set_movie_buf(struct rvn_audio_mixer *m, struct rvn_audio_movie_buf *b)
{
  if (m) m->movie_pcm = b;
}

void rvn_audio_mixer_set_reverb(struct rvn_audio_mixer *m, uint8_t wet_pct, uint8_t decay_pct)
{
  if (!m) return;
  if (wet_pct == 0u || (m->reverb_wet == 0u && wet_pct > 0u)) {
    memset(m->rev_l, 0, sizeof m->rev_l);
    memset(m->rev_r, 0, sizeof m->rev_r);
    m->rev_pos = 0u;
    m->rev_tail_frames = 0u;
  }
  m->reverb_wet = wet_pct > 100u ? 100u : wet_pct;
  m->reverb_decay = decay_pct > 85u ? 85u : decay_pct;
}

void rvn_audio_mixer_crossfade_music(struct rvn_audio_mixer *m,
                                    struct rvn_audio_stream *next_music, uint32_t fade_frames)
{
  if (!m) return;
  if (fade_frames == 0u || !m->music || m->music == next_music) {
    rvn_audio_mixer_set_music(m, next_music);
    return;
  }
  m->music_fade_from = m->music;
  m->music = next_music;
  m->music_fade_pos = 0u;
  m->music_fade_len = fade_frames;
}

int rvn_audio_mixer_music_fading(const struct rvn_audio_mixer *m)
{
  return m && m->music_fade_from != NULL && m->music_fade_pos < m->music_fade_len;
}

static int16_t clamp_sample(int32_t sample)
{
  return (int16_t)(sample < INT16_MIN ? INT16_MIN : sample > INT16_MAX ? INT16_MAX : sample);
}

static int32_t clamp_i32(int64_t v)
{
  return (int32_t)(v < INT32_MIN ? INT32_MIN : v > INT32_MAX ? INT32_MAX : v);
}

static int16_t soft_limit_sample(int32_t s)
{
  const int32_t knee = 28000;
  if (s > knee) s = knee + (s - knee) / 4;
  else if (s < -knee) s = -knee + (s + knee) / 4;
  return clamp_sample(s);
}

static void mixer_reverb(struct rvn_audio_mixer *m, int32_t *acc, size_t frames)
{
  const uint16_t tail_check_interval = 2048u;
  const size_t samples = frames * 2u;
  size_t i = 0;
  while (i < samples && acc[i] == 0)
    ++i;
  if (i < samples) {
    m->rev_tail_frames = tail_check_interval;
  } else if (m->rev_tail_frames == 0u) {
    m->rev_pos = (uint16_t)((m->rev_pos + frames) & 1023u);
    return;
  } else {
    m->rev_tail_frames = frames < m->rev_tail_frames ?
                        (uint16_t)(m->rev_tail_frames - frames) : 0u;
  }

  uint32_t pos = m->rev_pos;
  int32_t wet = m->reverb_wet, decay = m->reverb_decay;
  for (size_t f = 0; f < frames; ++f) {
    int32_t l = acc[f * 2u];
    int32_t r = acc[f * 2u + 1u];
    int32_t tap_l = ((int32_t)m->rev_l[(pos + 1024u - 997u) & 1023u] +
                    m->rev_l[(pos + 1024u - 673u) & 1023u]) / 2;
    int32_t tap_r = ((int32_t)m->rev_r[(pos + 1024u - 1013u) & 1023u] +
                    m->rev_r[(pos + 1024u - 701u) & 1023u]) / 2;
    m->rev_l[pos] = soft_limit_sample(clamp_i32((int64_t)l + (int64_t)tap_l * decay / 100));
    m->rev_r[pos] = soft_limit_sample(clamp_i32((int64_t)r + (int64_t)tap_r * decay / 100));
    int64_t mix_l = ((int64_t)l * (100 - wet) + (int64_t)tap_l * wet) / 100;
    int64_t mix_r = ((int64_t)r * (100 - wet) + (int64_t)tap_r * wet) / 100;
    acc[f * 2u] = clamp_i32(mix_l);
    acc[f * 2u + 1u] = clamp_i32(mix_r);
    pos = (pos + 1u) & 1023u;
  }
  m->rev_pos = (uint16_t)pos;
  /* Feedback can outlast the check interval. Skip only with empty delay lines. */
  if (m->rev_tail_frames == 0u) {
    for (size_t k = 0; k < sizeof m->rev_l / sizeof m->rev_l[0]; ++k) {
      if (m->rev_l[k] != 0 || m->rev_r[k] != 0) {
        m->rev_tail_frames = tail_check_interval;
        break;
      }
    }
  }
}

void rvn_audio_mixer_render(struct rvn_audio_mixer *m, int16_t *out_stereo, uint32_t frames)
{
  if (!out_stereo || !frames) return;
  memset(out_stereo, 0, (size_t)frames * 2u * sizeof *out_stereo);
  if (!m) return;
  int32_t mv = m->master_vol, sv = m->sfx_vol, musv = m->music_vol;
  if (mv > 100) mv = 100;
  if (sv > 100) sv = 100;
  if (musv > 100) musv = 100;
  for (uint32_t done = 0; done < frames;) {
    uint32_t count = frames - done > 256u ? 256u : frames - done;
    int32_t acc[512] = {0};
    int16_t mus[512];
    if (rvn_audio_mixer_music_fading(m)) {
      int16_t old_mus[512];
      rvn_audio_stream_read(m->music_fade_from, old_mus, count);
      if (m->music) rvn_audio_stream_read(m->music, mus, count);
      else memset(mus, 0, (size_t)count * 2u * sizeof *mus);
      for (size_t f = 0; f < count; ++f) {
        if (m->music_fade_pos < m->music_fade_len) {
          uint32_t w_new = (uint32_t)(((uint64_t)m->music_fade_pos * 1024u) / m->music_fade_len);
          if (w_new > 1024u) w_new = 1024u;
          uint32_t w_old = 1024u - w_new;
          for (size_t ch = 0; ch < 2u; ++ch) {
            size_t k = f * 2u + ch;
            int32_t s = (int32_t)(((int64_t)old_mus[k] * w_old + (int64_t)mus[k] * w_new) >> 10);
            acc[k] = (s * mv * musv) / 10000;
          }
          ++m->music_fade_pos;
        } else {
          for (size_t ch = 0; ch < 2u; ++ch) {
            size_t k = f * 2u + ch;
            acc[k] = ((int32_t)mus[k] * mv * musv) / 10000;
          }
        }
      }
      if (m->music_fade_pos >= m->music_fade_len) {
        m->music_fade_from = NULL;
        m->music_fade_pos = 0u;
        m->music_fade_len = 0u;
      }
    } else if (m->music) {
      rvn_audio_stream_read(m->music, mus, count);
      for (size_t k = 0; k < (size_t)count * 2u; ++k)
        acc[k] = ((int32_t)mus[k] * mv * musv) / 10000;
    }
    for (size_t i = 0; i < sizeof m->voices / sizeof m->voices[0]; ++i) {
      struct rvn_audio_voice *v = &m->voices[i];
      if (!v->active) continue;
      if (!v->clip || !v->clip->samples) { v->active = 0; continue; }
      int64_t v_scale = (int64_t)mv * sv * v->gain;
      int64_t l_w = 100 - (int64_t)v->pan, r_w = 100 + (int64_t)v->pan;
      for (size_t k = 0; k < (size_t)count * 2u; k += 2u) {
        if (v->pos >= v->clip->frame_count) {
          v->active = 0;
          break;
        }
        const int16_t *samples = v->clip->samples + (size_t)v->pos++ * 2u;
        acc[k] += (int32_t)(samples[0] * v_scale * l_w / 100000000);
        acc[k + 1u] += (int32_t)(samples[1] * v_scale * r_w / 100000000);
        if (v->pos == v->clip->frame_count) {
          if (!v->loop) { v->active = 0; break; }
          v->pos = 0;
        }
      }
    }
    if (m->reverb_wet > 0) mixer_reverb(m, acc, count);
    if (m->movie_pcm) {
      movie_buf_pop(m->movie_pcm, mus, count);
      for (size_t k = 0; k < (size_t)count * 2u; ++k)
        acc[k] += ((int32_t)mus[k] * mv) / 100;
    }
    for (size_t k = 0; k < (size_t)count * 2u; ++k)
      out_stereo[(size_t)done * 2u + k] = mv == 0 ? 0 : soft_limit_sample(acc[k]);
    done += count;
  }
  m->frames_rendered += frames;
}

static int eq_ci(const char *a, const char *b)
{
  if (!a || !b) return 0;
  while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { ++a; ++b; }
  return *a == *b;
}

static void copy_str(char *dst, size_t cap, const char *src)
{
  size_t i = 0;
  for (; i + 1 < cap && src && src[i]; ++i) dst[i] = src[i];
  if (cap) dst[i] = '\0';
}

static int parse_i32_tok(const char *tok, int32_t *out)
{
  if (!tok || !*tok) return 0;
  char *end;
  long long value = strtoll(tok, &end, 10);
  if (end == tok || *end || value < INT32_MIN || value > INT32_MAX) return 0;
  *out = (int32_t)value;
  return 1;
}

enum rvn_audio_err rvn_audio_parse_area_playlists(const struct rvn_vfs *module_vfs,
                                                 const char *area_def_path,
                                                 struct rvn_audio_area_map *out)
{
  if (!module_vfs || !area_def_path || !*area_def_path || !out) return RVN_AUDIO_ERR_ARG;
  memset(out, 0, sizeof *out);
  uint8_t *buf = NULL;
  size_t len = 0;
  enum rvn_vfs_err ve = rvn_vfs_read(module_vfs, area_def_path, RVN_DEF_MAX_BYTES, &buf, &len);
  if (ve != RVN_VFS_OK) return ve == RVN_VFS_ERR_OOM ? RVN_AUDIO_ERR_OOM :
    ve == RVN_VFS_ERR_LIMIT ? RVN_AUDIO_ERR_LIMIT : RVN_AUDIO_ERR_IO;

  struct rvn_def def;
  rvn_def_init(&def);
  enum rvn_def_err de = rvn_def_parse(buf, len, RVN_DEF_F_EOL_QUOTES | RVN_DEF_F_LINE_CONT, &def);
  free(buf);
  if (de == RVN_DEF_OK && def.node_count) {
    for (uint32_t i = def.nodes[0].first_child; i && i < def.node_count; i = def.nodes[i].next_sibling) {
      const struct rvn_def_node *n = &def.nodes[i];
      if (n->kind != RVN_DEF_NODE_BLOCK || n->tok_count < 2 ||
          !eq_ci(rvn_def_tok_text(&def, n->first_tok), "AREA")) continue;
      if (out->count == RVN_AUDIO_MAX_AREAS) { de = RVN_DEF_ERR_LIMIT; out->count = 0; break; }
      struct rvn_audio_area_playlist *area = &out->areas[out->count++];
      copy_str(area->area_name, sizeof area->area_name, rvn_def_tok_text(&def, n->first_tok + 1));
      for (uint32_t j = n->first_child; j && j < def.node_count; j = def.nodes[j].next_sibling) {
        const struct rvn_def_node *stmt = &def.nodes[j];
        if (stmt->kind != RVN_DEF_NODE_STMT || stmt->tok_count < 2) continue;
        const char *key = rvn_def_tok_text(&def, stmt->first_tok);
        const char *arg = rvn_def_tok_text(&def, stmt->first_tok + 1);
        if (eq_ci(key, "AUDIOENV")) parse_i32_tok(arg, &area->audio_env);
        if (!eq_ci(key, "CDPLAYLIST")) continue;
        for (uint32_t k = eq_ci(arg, "TRACKS") ? 2u : 1u;
             k < stmt->tok_count && area->track_count < RVN_AUDIO_MAX_TRACKS; ++k) {
          int32_t track;
          if (parse_i32_tok(rvn_def_tok_text(&def, stmt->first_tok + k), &track) && track > 0)
            area->tracks[area->track_count++] = (uint32_t)track;
        }
      }
    }
  }
  rvn_def_free(&def);
  return de == RVN_DEF_OK ? RVN_AUDIO_OK : de == RVN_DEF_ERR_OOM ? RVN_AUDIO_ERR_OOM :
    de == RVN_DEF_ERR_LIMIT ? RVN_AUDIO_ERR_LIMIT : RVN_AUDIO_ERR_FORMAT;
}

const struct rvn_audio_area_playlist *rvn_audio_find_area_playlist(const struct rvn_audio_area_map *map,
                                                                   const char *area_name)
{
  if (map)
    for (uint32_t i = 0; i < map->count && i < RVN_AUDIO_MAX_AREAS; ++i)
      if (area_name && memchr(map->areas[i].area_name, '\0', RVN_AUDIO_NAME_CAP) &&
          eq_ci(map->areas[i].area_name, area_name)) return &map->areas[i];
  return NULL;
}

int rvn_audio_track_filename(uint32_t track_no, char *out, size_t cap)
{
  if (track_no == 0 || track_no > 99u || !out || !cap) return -1;
  int n = snprintf(out, cap, "Music/Track%02u.ogg", (unsigned)track_no);
  return n >= 0 && (size_t)n < cap ? 0 : -1;
}

struct rvn_audio_device { struct rvn_audio_mixer *mixer; SDL_AudioDeviceID dev; };

static void sdl_audio_cb(void *userdata, Uint8 *stream, int len)
{
  if (!stream || len <= 0) return;
  struct rvn_audio_device *d = userdata;
  uint32_t frames = (uint32_t)len / (uint32_t)(RVN_AUDIO_CHANNELS * sizeof(int16_t));
  size_t used = (size_t)frames * RVN_AUDIO_CHANNELS * sizeof(int16_t);
  if (d && d->mixer && frames) {
    rvn_audio_mixer_render(d->mixer, (int16_t *)(void *)stream, frames);
    if ((size_t)len > used) memset(stream + used, 0, (size_t)len - used);
  } else {
    memset(stream, 0, (size_t)len);
  }
}

enum rvn_audio_err rvn_audio_device_open(struct rvn_audio_mixer *mixer, struct rvn_audio_device **out)
{
  if (!mixer || !out) return RVN_AUDIO_ERR_ARG;
  *out = NULL;
  if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
    return RVN_AUDIO_ERR_STATE;
  struct rvn_audio_device *d = calloc(1, sizeof *d);
  if (!d) return RVN_AUDIO_ERR_OOM;
  SDL_AudioSpec want = { .freq = RVN_AUDIO_RATE, .format = AUDIO_S16SYS,
    .channels = RVN_AUDIO_CHANNELS, .samples = 1024, .callback = sdl_audio_cb, .userdata = d };
  d->mixer = mixer;
  d->dev = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
  if (!d->dev) { free(d); return RVN_AUDIO_ERR_STATE; }
  SDL_PauseAudioDevice(d->dev, 0);
  *out = d;
  return RVN_AUDIO_OK;
}

void rvn_audio_device_lock(struct rvn_audio_device *dev) { if (dev && dev->dev) SDL_LockAudioDevice(dev->dev); }
void rvn_audio_device_unlock(struct rvn_audio_device *dev) { if (dev && dev->dev) SDL_UnlockAudioDevice(dev->dev); }

void rvn_audio_device_close(struct rvn_audio_device **dev)
{
  if (!dev || !*dev) return;
  if ((*dev)->dev) SDL_CloseAudioDevice((*dev)->dev);
  free(*dev);
  *dev = NULL;
}
