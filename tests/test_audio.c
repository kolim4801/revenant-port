#include "audio/audio.h"
#include "fmt/media.h"
#include "vfs/vfs.h"
#include "core/core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
    exit(EXIT_FAILURE); \
} } while (0)

static int64_t pcm_energy(const int16_t *pcm, uint32_t frames)
{
    int64_t energy = 0;
    for (uint64_t i = 0; i < (uint64_t)frames * 2u; ++i)
        energy += abs(pcm[i]);
    return energy;
}

static void write_u16_le(uint8_t *dst, uint16_t value)
{
    dst[0] = (uint8_t)value;
    dst[1] = (uint8_t)(value >> 8);
}

static void write_u32_le(uint8_t *dst, uint32_t value)
{
    write_u16_le(dst, (uint16_t)value);
    write_u16_le(dst + 2, (uint16_t)(value >> 16));
}

enum { WAV_FRAMES = 1102, WAV_DATA_BYTES = WAV_FRAMES * 2 };

static void build_test_wav(uint8_t *wav)
{
    memcpy(wav, "RIFF", 4);
    write_u32_le(wav + 4, 36 + WAV_DATA_BYTES);
    memcpy(wav + 8, "WAVEfmt ", 8);
    write_u32_le(wav + 16, 16);
    write_u16_le(wav + 20, 1);
    write_u16_le(wav + 22, 1);
    write_u32_le(wav + 24, 22050);
    write_u32_le(wav + 28, 44100);
    write_u16_le(wav + 32, 2);
    write_u16_le(wav + 34, 16);
    memcpy(wav + 36, "data", 4);
    write_u32_le(wav + 40, WAV_DATA_BYTES);
    for (int i = 0; i < WAV_FRAMES; ++i)
        write_u16_le(wav + 44 + i * 2, (uint16_t)(int16_t)(((i % 64) - 32) * 500));
}

static void mixer_limiter_gate(void)
{
    int16_t samples[2] = {18000, 18000}, pcm[2];
    struct rvn_audio_clip clip = {
        .samples = samples, .frame_count = 1, .sample_rate = RVN_AUDIO_RATE,
        .orig_sample_rate = RVN_AUDIO_RATE, .orig_channels = 2,
    };
    struct rvn_audio_mixer m;
    uint32_t id;

    rvn_audio_mixer_init(&m);
    rvn_audio_mixer_set_volumes(&m, 100, 100, 100);
    CHECK(rvn_audio_mixer_play(&m, &clip, 100, 0, 0, &id) == RVN_AUDIO_OK);
    CHECK(rvn_audio_mixer_play(&m, &clip, 100, 0, 0, &id) == RVN_AUDIO_OK);
    rvn_audio_mixer_render(&m, pcm, 1);
    CHECK(pcm[0] == 30000 && pcm[1] == 30000);

    samples[0] = samples[1] = 20000;
    rvn_audio_mixer_set_reverb(&m, 20, 40);
    CHECK(rvn_audio_mixer_play(&m, &clip, 100, 0, 0, &id) == RVN_AUDIO_OK);
    CHECK(rvn_audio_mixer_play(&m, &clip, 100, 0, 0, &id) == RVN_AUDIO_OK);
    rvn_audio_mixer_render(&m, pcm, 1);
    CHECK(pcm[0] == 29000 && pcm[1] == 29000);
}

static void synthetic_gate(void)
{
    uint8_t wav[44 + WAV_DATA_BYTES];
    struct rvn_audio_clip clip, clip2;
    build_test_wav(wav);
    rvn_audio_clip_init(&clip);
    rvn_audio_clip_init(&clip2);
    CHECK(rvn_audio_decode_wav(wav, sizeof wav, &clip) == RVN_AUDIO_OK);
    CHECK(clip.sample_rate == RVN_AUDIO_RATE && clip.orig_sample_rate == 22050);
    CHECK(clip.orig_channels == 1 && clip.frame_count >= 2200);
    CHECK(pcm_energy(clip.samples, clip.frame_count) > 0);
    CHECK(rvn_audio_decode_wav(wav, sizeof wav, &clip2) == RVN_AUDIO_OK);
    uint64_t clip_digest = rvn_audio_clip_digest(&clip);
    CHECK(rvn_audio_clip_digest(&clip2) == clip_digest);
    const uint8_t *garbage = (const uint8_t *)"BAD!";
    CHECK(rvn_audio_decode_wav(garbage, 4, &clip2) != RVN_AUDIO_OK);
    CHECK(rvn_audio_clip_digest(&clip2) == clip_digest);
    CHECK(rvn_audio_decode_mp3(garbage, 4, &clip2) != RVN_AUDIO_OK);
    CHECK(rvn_audio_clip_digest(&clip2) == clip_digest);
    CHECK(rvn_audio_decode_ogg(garbage, 4, &clip2) != RVN_AUDIO_OK);
    CHECK(rvn_audio_clip_digest(&clip2) == clip_digest);

    struct rvn_audio_mixer m;
    int16_t pcm[512 * 2];
    uint32_t id1, id2;
    uint64_t mix_digest[2];
    for (unsigned run = 0; run < 2; ++run) {
        rvn_audio_mixer_init(&m);
        CHECK(rvn_audio_mixer_play(&m, &clip, 80, -100, 0, &id1) == RVN_AUDIO_OK);
        CHECK(rvn_audio_mixer_play(&m, &clip, 60, 100, 1, &id2) == RVN_AUDIO_OK);
        rvn_audio_mixer_render(&m, pcm, 512);
        CHECK(pcm_energy(pcm, 512) > 0);
        mix_digest[run] = rvn_audio_pcm_digest(pcm, 512);
    }
    CHECK(mix_digest[0] == mix_digest[1]);
    rvn_audio_mixer_set_volumes(&m, 0, 100, 100);
    rvn_audio_mixer_render(&m, pcm, 512);
    CHECK(pcm_energy(pcm, 512) == 0);

    int16_t hot_pcm[32];
    for (unsigned i = 0; i < 32; ++i)
        hot_pcm[i] = 30000;
    struct rvn_audio_clip hot = {
        .samples = hot_pcm, .frame_count = 16, .sample_rate = RVN_AUDIO_RATE,
        .orig_sample_rate = RVN_AUDIO_RATE, .orig_channels = 2,
    };
    rvn_audio_mixer_stop_all(&m);
    rvn_audio_mixer_set_volumes(&m, 100, 100, 100);
    CHECK(rvn_audio_mixer_play(&m, &hot, 100, 0, 0, &id1) == RVN_AUDIO_OK);
    CHECK(rvn_audio_mixer_play(&m, &hot, 100, 0, 0, &id2) == RVN_AUDIO_OK);
    rvn_audio_mixer_render(&m, pcm, 16);
    for (unsigned i = 0; i < 32; ++i)
        CHECK(pcm[i] == 32767);

    rvn_audio_mixer_stop_all(&m);
    for (unsigned i = 0; i < RVN_AUDIO_MAX_VOICES; ++i)
        CHECK(rvn_audio_mixer_play(&m, &clip, 100, 0, 1, &id1) == RVN_AUDIO_OK);
    CHECK(rvn_audio_mixer_play(&m, &clip, 100, 0, 1, &id2) == RVN_AUDIO_ERR_LIMIT);
    rvn_audio_mixer_stop(&m, id1);
    CHECK(rvn_audio_mixer_play(&m, &clip, 100, 0, 1, &id2) == RVN_AUDIO_OK);

    rvn_audio_mixer_stop_all(&m);
    struct rvn_audio_movie_buf *mb = rvn_audio_movie_buf_create(2048);
    CHECK(mb != NULL);
    uint8_t mono[128], stereo[3000 * 4];
    for (unsigned i = 0; i < sizeof mono; ++i)
        mono[i] = (uint8_t)(i * 255u / 127u);
    memset(stereo, 0x7f, sizeof stereo);
    CHECK(rvn_audio_movie_buf_push(mb, mono, sizeof mono, 22050, 1, 8) == 0);
    CHECK(rvn_audio_movie_buf_queued(mb) > 0);
    rvn_audio_mixer_set_movie_buf(&m, mb);
    rvn_audio_mixer_render(&m, pcm, 512);
    CHECK(pcm_energy(pcm, 512) > 0);
    CHECK(rvn_audio_movie_buf_push(mb, stereo, sizeof stereo, 44100, 2, 16) == 0);
    CHECK(rvn_audio_movie_buf_queued(mb) == 3000u);
    rvn_audio_movie_buf_clear(mb);
    CHECK(rvn_audio_movie_buf_queued(mb) == 0);
    CHECK(rvn_audio_movie_buf_push(NULL, mono, sizeof mono, 22050, 1, 8) == -1);
    CHECK(rvn_audio_movie_buf_push(mb, NULL, sizeof mono, 22050, 1, 8) == -1);
    CHECK(rvn_audio_movie_buf_push(mb, mono, sizeof mono, 0, 1, 8) == -1);
    CHECK(rvn_audio_movie_buf_push(mb, mono, sizeof mono, 22050, 0, 8) == -1);
    CHECK(rvn_audio_movie_buf_push(mb, mono, sizeof mono, 22050, 1, 24) == -1);
    CHECK(rvn_audio_movie_buf_queued(NULL) == 0);
    rvn_audio_movie_buf_clear(NULL);
    rvn_audio_movie_buf_destroy(NULL);
    rvn_audio_mixer_set_movie_buf(&m, NULL);
    rvn_audio_movie_buf_destroy(&mb);
    CHECK(mb == NULL);

    uint8_t gain, wet, decay;
    int8_t pan;
    rvn_audio_compute_spatial(0, 0, 500, 90, &gain, &pan);
    CHECK(gain == 90 && pan == 0);
    rvn_audio_compute_spatial(-250, 0, 500, 100, &gain, &pan);
    CHECK(pan < 0 && gain > 0 && gain < 100);
    rvn_audio_compute_spatial(250, 0, 500, 100, &gain, &pan);
    CHECK(pan > 0 && gain > 0 && gain < 100);
    rvn_audio_compute_spatial(500, 0, 500, 100, &gain, &pan);
    CHECK(gain == 0);
    rvn_audio_compute_spatial(INT32_MAX, INT32_MIN, 500, 100, &gain, &pan);
    CHECK(gain == 0);
    rvn_audio_compute_spatial(250, 0, 0, 90, &gain, &pan);
    CHECK(gain == 90 && pan == 0);
    rvn_audio_compute_spatial(0, 0, 500, 210, &gain, &pan);
    CHECK(gain == 210 && pan == 0);
    rvn_audio_compute_spatial(250, 0, 500, 210, &gain, &pan);
    CHECK(gain == 105 && pan == 50);

    for (int32_t env = 0; env < 26; ++env) {
        rvn_audio_eax_reverb_params(env, &wet, &decay);
        CHECK(wet <= 100 && decay <= 85);
        if (env == 15) CHECK(wet == 0);
        if (env == 8) CHECK(wet > 0 && decay > 0);
    }
    rvn_audio_eax_reverb_params(-1, &wet, &decay);
    CHECK(wet == 0 && decay == 0);
    rvn_audio_eax_reverb_params(99, &wet, &decay);
    CHECK(wet == 0 && decay == 0);

    rvn_audio_mixer_init(&m);
    CHECK(rvn_audio_mixer_play(&m, &clip, 100, 0, 0, &id1) == RVN_AUDIO_OK);
    rvn_audio_mixer_render(&m, pcm, 512);
    uint64_t dry_digest = rvn_audio_pcm_digest(pcm, 512);
    rvn_audio_mixer_init(&m);
    rvn_audio_mixer_set_reverb(&m, 0, 0);
    CHECK(rvn_audio_mixer_play(&m, &clip, 100, 0, 0, &id1) == RVN_AUDIO_OK);
    rvn_audio_mixer_render(&m, pcm, 512);
    CHECK(rvn_audio_pcm_digest(pcm, 512) == dry_digest);

    int16_t impulse_pcm[2] = {30000, 30000};
    struct rvn_audio_clip impulse = {
        .samples = impulse_pcm, .frame_count = 1, .sample_rate = RVN_AUDIO_RATE,
        .orig_sample_rate = RVN_AUDIO_RATE, .orig_channels = 2,
    };
    int16_t tail[2048 * 2];
    rvn_audio_mixer_init(&m);
    rvn_audio_eax_reverb_params(8, &wet, &decay);
    rvn_audio_mixer_set_reverb(&m, wet, decay);
    CHECK(rvn_audio_mixer_play(&m, &impulse, 100, 0, 0, &id1) == RVN_AUDIO_OK);
    for (unsigned i = 0; i < 8; ++i)
        rvn_audio_mixer_render(&m, pcm, 512);
    rvn_audio_mixer_render(&m, tail, 2048);
    CHECK(pcm_energy(tail, 2048) > 0);
    rvn_audio_mixer_stop_all(&m);
    rvn_audio_mixer_render(&m, tail, 2048);
    CHECK(pcm_energy(tail, 2048) == 0);

    char path[64];
    CHECK(rvn_audio_track_filename(2, path, sizeof path) >= 0);
    CHECK(strcmp(path, "Music/Track02.ogg") == 0);
    CHECK(rvn_audio_track_filename(14, path, sizeof path) >= 0);
    CHECK(strcmp(path, "Music/Track14.ogg") == 0);
    CHECK(rvn_audio_track_filename(0, path, sizeof path) == -1);
    CHECK(rvn_audio_track_filename(100, path, sizeof path) == -1);
    rvn_audio_clip_free(&clip);
    rvn_audio_clip_free(&clip2);
}

static int read_whole_file(const char *path, uint8_t **out_buf, size_t *out_len)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return -1;

    long length = -1;
    if (fseek(file, 0, SEEK_END) == 0)
        length = ftell(file);
    uint8_t *buf = NULL;
    if (length >= 0 && (uintmax_t)length <= RVN_MEDIA_MAX_BYTES &&
        fseek(file, 0, SEEK_SET) == 0)
        buf = malloc(length ? (size_t)length : 1);
    int ok = buf && fread(buf, 1, (size_t)length, file) == (size_t)length;
    if (fclose(file) != 0 || !ok) {
        free(buf);
        return -1;
    }
    *out_buf = buf;
    *out_len = (size_t)length;
    return 0;
}

static int ends_with_ci4(const char *name, const char *ext4)
{
    size_t len = strlen(name);
    if (len < 4)
        return 0;
    for (size_t i = 0; i < 4; ++i) {
        int a = name[len - 4 + i], b = ext4[i];
        if (a >= 'A' && a <= 'Z')
            a += 'a' - 'A';
        if (b >= 'A' && b <= 'Z')
            b += 'a' - 'A';
        if (a != b)
            return 0;
    }
    return 1;
}

static void check_vfs_audio(const struct rvn_vfs *vfs, const char *prefix,
                            const char *ext4, int is_mp3)
{
    struct rvn_vfs_entry_info *entries = NULL;
    size_t count, i = 0, len;
    uint8_t *buf = NULL;
    struct rvn_audio_clip clips[2];
    CHECK(rvn_vfs_list(vfs, prefix, &entries, &count) == RVN_VFS_OK);
    while (i < count && !ends_with_ci4(entries[i].path, ext4))
        ++i;
    CHECK(i < count &&
          rvn_vfs_read(vfs, entries[i].path, RVN_MEDIA_MAX_BYTES, &buf, &len) == RVN_VFS_OK);
    for (unsigned run = 0; run < 2; ++run) {
        rvn_audio_clip_init(&clips[run]);
        CHECK((is_mp3 ? rvn_audio_decode_mp3(buf, len, &clips[run])
                      : rvn_audio_decode_wav(buf, len, &clips[run])) == RVN_AUDIO_OK);
        CHECK(clips[run].frame_count > 0 && pcm_energy(clips[run].samples, clips[run].frame_count) > 0);
    }
    CHECK(rvn_audio_clip_digest(&clips[0]) == rvn_audio_clip_digest(&clips[1]));
    rvn_audio_clip_free(&clips[0]);
    rvn_audio_clip_free(&clips[1]);
    free(buf);
    free(entries);
}

static void owner_gate(const char *root)
{
    char tpath[4096], track[64];
    int written;
    uint8_t *buf = NULL;
    size_t len;
    struct rvn_audio_clip open_clip, second_clip;
    struct rvn_vfs res_vfs, mod_vfs;
    struct rvn_audio_area_map map = {0};
    struct rvn_audio_stream stream;
    struct rvn_audio_mixer m;
    int16_t pcm[4096 * 2];
    uint32_t vid;
    uint64_t mix_digest[2];
    int misthaven = 0, forest = 0;

    rvn_vfs_init(&res_vfs);
    rvn_vfs_init(&mod_vfs);
    rvn_audio_stream_init(&stream);

    written = snprintf(tpath, sizeof tpath, "%s/open.wav", root);
    CHECK(written >= 0 && (size_t)written < sizeof tpath);
    CHECK(read_whole_file(tpath, &buf, &len) == 0);
    rvn_audio_clip_init(&open_clip);
    rvn_audio_clip_init(&second_clip);
    CHECK(rvn_audio_decode_wav(buf, len, &open_clip) == RVN_AUDIO_OK);
    CHECK(open_clip.frame_count > 10000 && pcm_energy(open_clip.samples, open_clip.frame_count) > 0);
    CHECK(rvn_audio_decode_wav(buf, len, &second_clip) == RVN_AUDIO_OK);
    CHECK(rvn_audio_clip_digest(&second_clip) == rvn_audio_clip_digest(&open_clip));
    rvn_audio_clip_free(&second_clip);

    CHECK(rvn_vfs_mount_zip_under(&res_vfs, root, "resources.rvr") == RVN_VFS_OK);
    CHECK(rvn_vfs_mount_zip_under(&mod_vfs, root, "Modules/Ahkuilon.rvm") == RVN_VFS_OK);
    check_vfs_audio(&res_vfs, "Sound/effects/", ".wav", 0);
    check_vfs_audio(&res_vfs, "Sound/english/", ".mp3", 1);
    check_vfs_audio(&mod_vfs, "Sound/english/", ".mp3", 1);

    CHECK(rvn_audio_parse_area_playlists(&mod_vfs, "area.def", &map) == RVN_AUDIO_OK);
    CHECK(map.count >= 15);
    for (size_t i = 0; i < map.count; ++i) {
        if (strcmp(map.areas[i].area_name, "Misthaven") == 0) {
            CHECK(map.areas[i].track_count == 1 && map.areas[i].tracks[0] == 8);
            misthaven = 1;
        }
        if (strcmp(map.areas[i].area_name, "The Forest") == 0) {
            CHECK(map.areas[i].track_count == 2 && map.areas[i].tracks[0] == 3 &&
                  map.areas[i].tracks[1] == 4);
            forest = 1;
        }
        for (size_t j = 0; j < map.areas[i].track_count; ++j) {
            CHECK(rvn_audio_track_filename(map.areas[i].tracks[j], track, sizeof track) >= 0);
            written = snprintf(tpath, sizeof tpath, "%s/%s", root, track);
            CHECK(written >= 0 && (size_t)written < sizeof tpath);
            FILE *file = fopen(tpath, "rb");
            CHECK(file && fclose(file) == 0);
        }
    }
    CHECK(misthaven && forest);

    written = snprintf(tpath, sizeof tpath, "%s/Music/Track02.ogg", root);
    CHECK(written >= 0 && (size_t)written < sizeof tpath);
    CHECK(rvn_audio_stream_open_ogg_file(&stream, tpath, 1) == RVN_AUDIO_OK);
    CHECK(rvn_audio_stream_read(&stream, pcm, 4096) == 4096);
    CHECK(pcm_energy(pcm, 4096) > 0);
    uint64_t d1 = rvn_audio_pcm_digest(pcm, 4096);
    CHECK(rvn_audio_stream_seek(&stream, 0) == RVN_AUDIO_OK);
    CHECK(rvn_audio_stream_read(&stream, pcm, 4096) == 4096);
    CHECK(rvn_audio_pcm_digest(pcm, 4096) == d1);
    for (unsigned run = 0; run < 2; ++run) {
        CHECK(rvn_audio_stream_seek(&stream, 0) == RVN_AUDIO_OK);
        rvn_audio_mixer_init(&m);
        rvn_audio_mixer_set_music(&m, &stream);
        CHECK(rvn_audio_mixer_play(&m, &open_clip, 80, 0, 0, &vid) == RVN_AUDIO_OK);
        rvn_audio_mixer_render(&m, pcm, 2048);
        CHECK(pcm_energy(pcm, 2048) > 0);
        mix_digest[run] = rvn_audio_pcm_digest(pcm, 2048);
    }
    CHECK(mix_digest[0] == mix_digest[1]);
    rvn_audio_stream_close(&stream);
    rvn_audio_clip_free(&open_clip);
    free(buf);
    rvn_vfs_destroy(&mod_vfs);
    rvn_vfs_destroy(&res_vfs);
}

int main(int argc, char **argv)
{
    const char *root = argc > 1 && argv[1][0] ? argv[1] : getenv("RVN_OWNER_DIR");
    mixer_limiter_gate();
    synthetic_gate();
    if (root && root[0])
        owner_gate(root);
    return EXIT_SUCCESS;
}
