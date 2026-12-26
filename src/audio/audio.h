/* SPDX-License-Identifier: GPL-3.0-or-later */
/* audio: Decoders/mixer, streamed music/video audio and presentation events (MASTER-PLAN §6). */
#ifndef RVN_AUDIO_H
#define RVN_AUDIO_H

#include <stddef.h>
#include <stdint.h>

#define RVN_AUDIO_RATE 44100u
#define RVN_AUDIO_CHANNELS 2u
#define RVN_AUDIO_MAX_VOICES 16u
#define RVN_AUDIO_MAX_TRACKS 8u
#define RVN_AUDIO_MAX_AREAS 64u
#define RVN_AUDIO_MAX_PCM_FRAMES (44100u * 300u)
#define RVN_AUDIO_NAME_CAP 64u

struct rvn_vfs;
struct rvn_hash;
struct rvn_codec_ogg;
struct rvn_audio_device;
struct rvn_audio_movie_buf;

enum rvn_audio_err {
    RVN_AUDIO_OK = 0,
    RVN_AUDIO_ERR_ARG,
    RVN_AUDIO_ERR_IO,
    RVN_AUDIO_ERR_FORMAT,
    RVN_AUDIO_ERR_UNSUPPORTED,
    RVN_AUDIO_ERR_LIMIT,
    RVN_AUDIO_ERR_OOM,
    RVN_AUDIO_ERR_STATE
};

/* Decoded sound normalized to canonical 44.1 kHz stereo S16LE PCM. */
struct rvn_audio_clip {
    int16_t *samples;
    uint32_t frame_count, sample_rate, orig_sample_rate, orig_channels;
};

/* Streaming Ogg Vorbis or decoded MP3 music source normalized to 44.1 kHz stereo. */
struct rvn_audio_stream {
    int kind;
    struct rvn_codec_ogg *ogg;
    uint8_t *ogg_buf;
    struct rvn_audio_clip mem_clip;
    uint32_t pos, src_rate, src_ch;
    int loop, eof, resamp_valid;
    uint64_t frac_pos;
    int16_t resamp_prev[2], resamp_curr[2];
};

struct rvn_audio_voice {
    const struct rvn_audio_clip *clip;
    uint32_t pos, id;
    uint8_t gain;
    int8_t pan;
    int loop, active;
};

/* Deterministic software stereo S16LE mixer for voices, music and movies. */
struct rvn_audio_mixer {
    uint8_t master_vol, sfx_vol, music_vol;
    uint32_t next_id;
    struct rvn_audio_voice voices[RVN_AUDIO_MAX_VOICES];
    struct rvn_audio_stream *music;
    struct rvn_audio_stream *music_fade_from;
    uint32_t music_fade_pos, music_fade_len;
    uint64_t frames_rendered;
    struct rvn_audio_movie_buf *movie_pcm;
    int16_t rev_l[1024], rev_r[1024];
    uint16_t rev_pos;
    uint16_t rev_tail_frames;
    uint8_t reverb_wet, reverb_decay;
};

struct rvn_audio_area_playlist {
    char area_name[RVN_AUDIO_NAME_CAP];
    int32_t audio_env;
    uint32_t track_count;
    uint32_t tracks[RVN_AUDIO_MAX_TRACKS];
};

struct rvn_audio_area_map {
    uint32_t count;
    struct rvn_audio_area_playlist areas[RVN_AUDIO_MAX_AREAS];
};

const char *rvn_audio_component(void);
const char *rvn_audio_strerror(enum rvn_audio_err err);
void rvn_audio_clip_init(struct rvn_audio_clip *c);
void rvn_audio_clip_free(struct rvn_audio_clip *c);
enum rvn_audio_err rvn_audio_decode_wav(const uint8_t *buf, size_t len, struct rvn_audio_clip *out);
enum rvn_audio_err rvn_audio_decode_mp3(const uint8_t *buf, size_t len, struct rvn_audio_clip *out);
enum rvn_audio_err rvn_audio_decode_ogg(const uint8_t *buf, size_t len, struct rvn_audio_clip *out);
uint64_t rvn_audio_clip_digest(const struct rvn_audio_clip *c);
void rvn_audio_stream_init(struct rvn_audio_stream *s);
void rvn_audio_stream_close(struct rvn_audio_stream *s);
enum rvn_audio_err rvn_audio_stream_open_ogg_file(struct rvn_audio_stream *s, const char *path, int loop);
enum rvn_audio_err rvn_audio_stream_open_ogg_mem(struct rvn_audio_stream *s, const uint8_t *buf, size_t len, int loop);
enum rvn_audio_err rvn_audio_stream_open_mp3_mem(struct rvn_audio_stream *s, const uint8_t *buf, size_t len, int loop);
enum rvn_audio_err rvn_audio_stream_seek(struct rvn_audio_stream *s, uint32_t frame);
uint32_t rvn_audio_stream_read(struct rvn_audio_stream *s, int16_t *out_stereo, uint32_t frames);
/* Use the audio device lock when accessing a buffer shared with its callback. */
struct rvn_audio_movie_buf *rvn_audio_movie_buf_create(uint32_t capacity_frames);
void rvn_audio_movie_buf_destroy(struct rvn_audio_movie_buf **b);
void rvn_audio_movie_buf_clear(struct rvn_audio_movie_buf *b);
size_t rvn_audio_movie_buf_queued(const struct rvn_audio_movie_buf *b);
/* Consume complete source frames. Return 0 on success or -1 on invalid arguments. */
int rvn_audio_movie_buf_push(struct rvn_audio_movie_buf *b, const uint8_t *pcm, size_t len,
                            uint32_t src_rate, uint8_t channels, uint8_t bits);
void rvn_audio_compute_spatial(int32_t dx, int32_t dy, int32_t max_dist, uint8_t base_gain,
                               uint8_t *out_gain, int8_t *out_pan);
void rvn_audio_eax_reverb_params(int32_t eax_env, uint8_t *out_wet, uint8_t *out_decay);
void rvn_audio_mixer_init(struct rvn_audio_mixer *m);
void rvn_audio_mixer_set_volumes(struct rvn_audio_mixer *m, uint8_t master, uint8_t sfx, uint8_t music);
enum rvn_audio_err rvn_audio_mixer_play(struct rvn_audio_mixer *m, const struct rvn_audio_clip *clip, uint8_t gain, int8_t pan, int loop, uint32_t *out_id);
void rvn_audio_mixer_stop(struct rvn_audio_mixer *m, uint32_t voice_id);
void rvn_audio_mixer_stop_all(struct rvn_audio_mixer *m);
void rvn_audio_mixer_set_music(struct rvn_audio_mixer *m, struct rvn_audio_stream *music_opt);
/* The mixer borrows the buffer. Detach it before destroying it. */
void rvn_audio_mixer_set_movie_buf(struct rvn_audio_mixer *m, struct rvn_audio_movie_buf *b);
void rvn_audio_mixer_set_reverb(struct rvn_audio_mixer *m, uint8_t wet_pct, uint8_t decay_pct);
void rvn_audio_mixer_crossfade_music(struct rvn_audio_mixer *m, struct rvn_audio_stream *next_music, uint32_t fade_frames);
int rvn_audio_mixer_music_fading(const struct rvn_audio_mixer *m);
void rvn_audio_mixer_render(struct rvn_audio_mixer *m, int16_t *out_stereo, uint32_t frames);
uint64_t rvn_audio_pcm_digest(const int16_t *pcm, uint32_t frames);
enum rvn_audio_err rvn_audio_parse_area_playlists(const struct rvn_vfs *module_vfs, const char *area_def_path, struct rvn_audio_area_map *out);
const struct rvn_audio_area_playlist *rvn_audio_find_area_playlist(const struct rvn_audio_area_map *map, const char *area_name);
int rvn_audio_track_filename(uint32_t track_no, char *out, size_t cap);
enum rvn_audio_err rvn_audio_device_open(struct rvn_audio_mixer *mixer, struct rvn_audio_device **out);
void rvn_audio_device_lock(struct rvn_audio_device *dev);
void rvn_audio_device_unlock(struct rvn_audio_device *dev);
void rvn_audio_device_close(struct rvn_audio_device **dev);

#endif
