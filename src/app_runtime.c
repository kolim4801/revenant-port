/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include "app_runtime.h"
#include "core/core.h"
#include "fmt/save.h"
#include "ui/hud_art.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const uint64_t endless_seed = UINT64_C(0x454e444c);
static const char *const seat_names[RVN_ENDLESS_MAX_SEATS] = {
    "Locke", "Navarro", "Morganna", "Bayne"
};

static void retry_pending_hardcore_deaths(struct rvn_app_runtime *rt);

static int report_error(char *buf, size_t cap, const char *msg)
{
    if (buf && cap)
        snprintf(buf, cap, "%s", msg);
    return -1;
}

static uint8_t effective_players(uint32_t seats, uint32_t requested)
{
    if (requested > RVN_ENDLESS_SOLO_PLAYERS_MAX)
        requested = RVN_ENDLESS_SOLO_PLAYERS_MAX;
    return rvn_endless_effective_players((uint8_t)seats, (uint8_t)requested);
}

static uint8_t seat_mask(const struct rvn_app_runtime *rt)
{
    return (uint8_t)((1u << rt->cfg.coop_seats) - 1u);
}

struct rvn_app_runtime *rvn_app_runtime_create(const struct rvn_app_live_cfg *cfg,
                                               int vw, int vh)
{
    if (!cfg)
        return NULL;
    struct rvn_app_runtime *rt = calloc(1, sizeof *rt);
    if (!rt)
        return NULL;

    rt->cfg = *cfg;
    if (!rt->cfg.tick_rate_hz)
        rt->cfg.tick_rate_hz = 30u;
    if (!rt->cfg.coop_seats)
        rt->cfg.coop_seats = 1;
    if (rt->cfg.coop_seats > RVN_ENDLESS_MAX_SEATS)
        rt->cfg.coop_seats = RVN_ENDLESS_MAX_SEATS;
    rt->cfg.endless_players_n = effective_players(rt->cfg.coop_seats,
                                                  cfg->endless_players_n);
    if ((unsigned)rt->cfg.endless_tier > RVN_ENDLESS_TIER_HELL)
        rt->cfg.endless_tier = RVN_ENDLESS_TIER_NORMAL;

    rvn_screen_init(&rt->screen, vw, vh);
    rt->screen.endless_enabled = cfg->endless_on != 0;
    rt->screen.endless_hardcore = cfg->endless_hardcore != 0;
    rt->screen.endless_tier = (uint8_t)rt->cfg.endless_tier;
    rt->screen.endless_players_idx = (uint8_t)(rt->cfg.endless_players_n - 1u);
    enum rvn_screen_id initial = cfg->enable_menu &&
        cfg->initial_screen != RVN_SCREEN_STARTUP &&
        (unsigned)cfg->initial_screen < RVN_SCREEN_COUNT
        ? cfg->initial_screen : RVN_SCREEN_GAMEPLAY;
    rvn_screen_push(&rt->screen, initial);
    rvn_audio_mixer_init(&rt->audio);
    rvn_audio_stream_init(&rt->music_streams[0]);
    rvn_audio_stream_init(&rt->music_streams[1]);
    rt->hud_art = rvn_hud_art_create();
    rt->area_music = calloc(1, sizeof *rt->area_music);
    rt->last_combat_step_tick = UINT64_MAX;
    rt->runtime_digest = rvn_app_runtime_digest(rt);
    return rt;
}

static int intro_visible(const struct rvn_app_runtime *rt)
{
    return rt->movie && rt->movie_rgba &&
           rvn_screen_current(&rt->screen) == RVN_SCREEN_STARTUP;
}

static void close_movie_video(struct rvn_app_runtime *rt)
{
    rt->movie_has_audio = 0u;
    rt->movie_audio_track = 0u;
    rvn_smk_close(&rt->movie);
    free(rt->movie_rgba);
    rt->movie_rgba = NULL;
    rt->movie_w = rt->movie_h = 0;
    rt->movie_frame_us = rt->movie_accum_us = 0;
    if (rt->movie_active_intro) {
        rt->movie_active_intro = 0;
        if (rvn_screen_current(&rt->screen) == RVN_SCREEN_STARTUP && rt->screen.depth > 1)
            rvn_screen_pop(&rt->screen); /* Also syncs the input context. */
    }
}

static void close_movie_audio(struct rvn_app_runtime *rt)
{
    rvn_audio_device_lock(rt->audio_dev);
    rvn_audio_mixer_set_movie_buf(&rt->audio, NULL);
    rvn_audio_device_unlock(rt->audio_dev);
    rvn_audio_movie_buf_destroy(&rt->movie_pcm);
}

static void close_movie(struct rvn_app_runtime *rt)
{
    close_movie_video(rt);
    close_movie_audio(rt);
}

static void advance_campaign_gen(struct rvn_app_runtime *rt)
{
    if (++rt->campaign_gen == 0u)
        ++rt->campaign_gen;
}

static void close_campaign(struct rvn_app_runtime *rt)
{
    memset(rt->vfx_anchors, 0, sizeof rt->vfx_anchors);
    memset(rt->pending_spells, 0, sizeof rt->pending_spells);
    rt->pending_player_summon[0] = '\0';
    rt->pending_player_teleport = 0u;
    rt->pending_special_mana_cost = 0;
    rt->vfx_anchor_evict = 0u;
    rt->pending_vfx_count = 0u;
    if (rt->campaign) {
        rvn_campaign_free(rt->campaign);
        free(rt->campaign);
        rt->campaign = NULL;
        advance_campaign_gen(rt);
    }
}

void rvn_app_runtime_destroy(struct rvn_app_runtime *rt)
{
    if (!rt)
        return;
    rvn_app_runtime_stop_speech(rt);
    rvn_audio_device_close(&rt->audio_dev);
    rvn_audio_mixer_set_music(&rt->audio, NULL);
    for (unsigned i = 0; i < 2u; ++i) {
        if (rt->music_slot_open[i]) {
            rvn_audio_stream_close(&rt->music_streams[i]);
            rt->music_slot_open[i] = 0u;
        }
    }
    rt->music_track_no = 0u;
    memset(rt->vfx_anchors, 0, sizeof rt->vfx_anchors);
    memset(rt->pending_spells, 0, sizeof rt->pending_spells);
    rt->pending_player_summon[0] = '\0';
    rt->pending_player_teleport = 0u;
    rt->pending_special_mana_cost = 0;
    rt->vfx_anchor_evict = 0u;
    rt->pending_vfx_count = 0u;
    if (rvn_app_runtime_flush_pending_deaths(rt) != 0)
        fprintf(stderr, "revenantport: unpersisted hardcore death(s) mask=0x%x\n",
                (unsigned)rt->pending_hc_death_mask);
    for (unsigned i = 0; i < RVN_SFX_COUNT; ++i) {
        if (rt->sfx_loaded[i]) {
            rvn_audio_clip_free(&rt->sfx[i]);
            rt->sfx_loaded[i] = 0;
        }
    }
    for (uint32_t i = 0; i < rt->extra_sfx_count && i < RVN_APP_EXTRA_SFX_CAP; ++i)
        rvn_audio_clip_free(&rt->extra_sfx[i]);
    rt->extra_sfx_count = 0u;
    rt->extra_sfx_evict = 0u;
    rvn_audio_clip_free(&rt->speech_clip);
    rvn_vfs_destroy(rt->sfx_dir_vfs);
    free(rt->sfx_dir_vfs);
    rt->sfx_dir_vfs = NULL;
    rvn_vfs_destroy(rt->sfx_rvr_vfs);
    free(rt->sfx_rvr_vfs);
    rt->sfx_rvr_vfs = NULL;
    if (rt->speech_rvm_vfs) {
        rvn_vfs_destroy(rt->speech_rvm_vfs);
        free(rt->speech_rvm_vfs);
        rt->speech_rvm_vfs = NULL;
    }
    free(rt->area_music);
    rt->area_music = NULL;
    rvn_hud_art_destroy(rt->hud_art);
    rt->hud_art = NULL;
    close_movie(rt);
    close_campaign(rt);
    rvn_endless_loot_db_free(&rt->loot_db);
    rvn_endless_pool_free(&rt->pool);
    free(rt->saved_roster);
    free(rt->prev_combatant_hp);
    free(rt->combat_scratch);
    rt->combat_scratch = NULL;
    rt->combat_scratch_cap = 0;
    free(rt);
}

static uint64_t smk_frame_us(int32_t frame_rate)
{
    uint64_t us = 100000u;
    if (frame_rate > 0)
        us = (uint64_t)frame_rate * 1000u;
    else if (frame_rate < 0)
        us = (uint64_t)(-(int64_t)frame_rate) * 10u;
    if (us < 1000u)
        return 1000u;
    if (us > 10000000u)
        return 10000000u;
    return us;
}

static void queue_movie_frame_audio(struct rvn_app_runtime *rt)
{
    if (!rt->movie || !rt->movie_pcm || !rt->movie_has_audio)
        return;
    struct rvn_smk_audio_info ainfo;
    if (!rvn_smk_get_audio_info(rt->movie, rt->movie_audio_track, &ainfo))
        return;
    size_t alen;
    const uint8_t *bytes = rvn_smk_audio_bytes(rt->movie, rt->movie_audio_track, &alen);
    if (!bytes || alen == 0u)
        return;

    rvn_audio_device_lock(rt->audio_dev);
    int result = rvn_audio_movie_buf_push(rt->movie_pcm, bytes, alen, ainfo.sample_rate,
                                         ainfo.channels, ainfo.bits);
    rvn_audio_device_unlock(rt->audio_dev);
    if (result != 0) {
        rvn_log(RVN_LOG_WARN, "audio", "movie audio buffer overflow/OOM");
        rt->movie_has_audio = 0u;
    }
}

static void tick_movie(struct rvn_app_runtime *rt)
{
    if (!rt->movie) {
        if (rt->movie_pcm) {
            rvn_audio_device_lock(rt->audio_dev);
            size_t queued = rvn_audio_movie_buf_queued(rt->movie_pcm);
            rvn_audio_device_unlock(rt->audio_dev);
            if (!rt->audio_dev || queued == 0u)
                close_movie_audio(rt);
        }
        return;
    }
    uint64_t tick_us = UINT64_C(1000000) /
                       (rt->cfg.tick_rate_hz ? rt->cfg.tick_rate_hz : 30u);
    rt->movie_accum_us += tick_us;
    int advanced = 0;
    while (rt->movie && rt->movie_accum_us >= rt->movie_frame_us) {
        rt->movie_accum_us -= rt->movie_frame_us;
        int result = rvn_smk_next_frame(rt->movie);
        if (result != RVN_SMK_OK) {
            if (result == RVN_SMK_ERR_EOF && rt->audio_dev && rt->movie_pcm) {
                rvn_audio_device_lock(rt->audio_dev);
                size_t queued = rvn_audio_movie_buf_queued(rt->movie_pcm);
                rvn_audio_device_unlock(rt->audio_dev);
                if (queued > 0u) {
                    close_movie_video(rt);
                    return;
                }
            }
            close_movie(rt);
            return;
        }
        queue_movie_frame_audio(rt);
        advanced = 1;
    }
    if (advanced && rt->movie &&
        rvn_smk_copy_rgba(rt->movie, rt->movie_rgba, rt->movie_w, rt->movie_h) != RVN_SMK_OK)
        close_movie(rt);
}

static int find_movie_path(const char *data_dir, const char *name_or_path, char *out, size_t out_cap, int allow_direct)
{
    if (allow_direct) {
        struct stat st;
        size_t len = strlen(name_or_path);
        if (len < out_cap && stat(name_or_path, &st) == 0 && S_ISREG(st.st_mode)) {
            memcpy(out, name_or_path, len + 1u);
            return 1;
        }
    } else {
        if (name_or_path[0] == '/' || name_or_path[0] == '\\' || strstr(name_or_path, "..") != NULL)
            return 0;
    }

    if (!data_dir || !*data_dir)
        return 0;

    const char *base = strrchr(name_or_path, '/');
    const char *base2 = strrchr(name_or_path, '\\');
    if (base2 > base) base = base2;
    if (base) base++; else base = name_or_path;

    const char *dirs[] = { "", "Disk2", "Movies", "DATA" };

    for (size_t i = 0; i < 4; ++i) {
        char path[PATH_MAX];
        int n = snprintf(path, sizeof path, "%s/%s", data_dir, dirs[i]);
        if (n < 0 || (size_t)n >= sizeof path) continue;
        DIR *d = opendir(path);
        if (!d) continue;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcasecmp(ent->d_name, base) == 0) {
                size_t plen = strlen(path), flen = strlen(ent->d_name);
                if (plen + 1u + flen < out_cap) {
                    memcpy(out, path, plen);
                    out[plen] = '/';
                    memcpy(out + plen + 1u, ent->d_name, flen + 1u);
                    closedir(d);
                    return 1;
                }
            }
        }
        closedir(d);
    }
    return 0;
}

static int open_movie_file_resolved(struct rvn_app_runtime *rt, const char *path_or_name, int allow_direct)
{
    if (!path_or_name || !*path_or_name)
        return -1;
    if (rt->movie || rt->movie_pcm)
        close_movie(rt);
    char resolved[PATH_MAX];
    if (!find_movie_path(rt->cfg.data_dir, path_or_name, resolved, sizeof resolved, allow_direct))
        return -1;
    if (rvn_smk_open_file(resolved, &rt->movie) != RVN_SMK_OK)
        return -1;

    struct rvn_smk_info info;
    struct rvn_frame frame;
    rvn_smk_get_info(rt->movie, &info);
    if (rvn_frame_alloc(&frame, info.width, info.height) != 0) {
        close_movie(rt);
        return -1;
    }
    rt->movie_rgba = frame.px;
    rt->movie_w = frame.w;
    rt->movie_h = frame.h;
    rt->movie_frame_us = smk_frame_us(info.frame_rate);
    rt->movie_accum_us = 0;
    if (rvn_smk_next_frame(rt->movie) != RVN_SMK_OK ||
        rvn_smk_copy_rgba(rt->movie, rt->movie_rgba, rt->movie_w, rt->movie_h) != RVN_SMK_OK) {
        close_movie(rt);
        return -1;
    }
    if (rvn_screen_current(&rt->screen) != RVN_SCREEN_STARTUP &&
        rvn_screen_push(&rt->screen, RVN_SCREEN_STARTUP) != 0) {
        close_movie(rt);
        return -1;
    }
    rt->movie_active_intro = 1;
    for (uint32_t t = 0; t < 7u; ++t) {
        struct rvn_smk_audio_info ainfo;
        if (!rvn_smk_get_audio_info(rt->movie, t, &ainfo) || !ainfo.present ||
            ainfo.channels < 1u || ainfo.channels > 2u ||
            (ainfo.bits != 8u && ainfo.bits != 16u) ||
            !(ainfo.sample_rate >= 4000u && ainfo.sample_rate <= 96000u))
            continue;
        rt->movie_pcm = rvn_audio_movie_buf_create(RVN_AUDIO_RATE * 2u);
        if (rt->movie_pcm) {
            rvn_audio_device_lock(rt->audio_dev);
            rvn_audio_mixer_set_movie_buf(&rt->audio, rt->movie_pcm);
            rvn_audio_device_unlock(rt->audio_dev);
            rt->movie_audio_track = t;
            rt->movie_has_audio = 1u;
            queue_movie_frame_audio(rt);
        }
        break;
    }
    return 0;
}

static void open_movie(struct rvn_app_runtime *rt)
{
    (void)open_movie_file_resolved(rt, rt->cfg.movie_path, 1);
}

int rvn_app_runtime_play_movie(struct rvn_app_runtime *rt, const char *filename_or_path)
{
    return (!rt || !filename_or_path || !*filename_or_path) ? -1 : open_movie_file_resolved(rt, filename_or_path, 0);
}

static void load_campaign(struct rvn_app_runtime *rt)
{
    const char *dir = rt->cfg.data_dir;
    if (!dir || !*dir)
        return;
    struct rvn_vfs *mounts = malloc(3u * sizeof *mounts);
    if (!mounts)
        return;
    for (size_t i = 0; i < 3; ++i)
        rvn_vfs_init(&mounts[i]);

    struct rvn_vfs *module = &mounts[0], *resources = &mounts[1], *imagery = &mounts[2];
    enum rvn_vfs_err module_result = rvn_vfs_mount_zip_under(module, dir, "Modules/Ahkuilon.rvm");
    if (module_result == RVN_VFS_ERR_NOT_FOUND)
        module_result = rvn_vfs_mount_zip_under(module, dir, "Ahkuilon.rvm");
    if (module_result == RVN_VFS_ERR_NOT_FOUND)
        module_result = rvn_vfs_mount_dir(module, dir);
    rvn_vfs_mount_dir(resources, dir);
    rvn_vfs_mount_zip_under(resources, dir, "resources.rvr");
    int have_imagery = rvn_vfs_mount_zip_under(imagery, dir, "imagery.rvi") == RVN_VFS_OK;
    if (module_result == RVN_VFS_OK) {
        if (rt->area_music)
            (void)rvn_audio_parse_area_playlists(module, "area.def", rt->area_music);
        rt->campaign = malloc(sizeof *rt->campaign);
        if (rt->campaign) {
            advance_campaign_gen(rt);
            rvn_campaign_init(rt->campaign, "Ahkuilon", UINT64_C(1));
            if (rvn_campaign_load_vfs(rt->campaign, module, resources,
                                      have_imagery ? imagery : NULL, NULL) != RVN_CAMPAIGN_OK)
                close_campaign(rt);
        }
    }
    if (rt->hud_art)
        (void)rvn_hud_art_load_vfs(rt->hud_art, resources);
    {
        static const char *const sfx_paths[RVN_SFX_COUNT] = {
            "Sound/effects/dorswing1.wav",
            "Sound/effects/impact1sword.wav",
            "Sound/effects/block1sword.wav",
            "Sound/effects/fireflash.wav",
            "Sound/effects/step1l.wav",
            "Sound/effects/drawsword.wav"
        };
        for (unsigned i = 0; i < RVN_SFX_COUNT; ++i) {
            uint8_t *wav_buf = NULL;
            size_t wav_len = 0;
            if (rt->sfx_loaded[i]) {
                rvn_audio_clip_free(&rt->sfx[i]);
                rt->sfx_loaded[i] = 0;
            }
            if (rvn_vfs_read(resources, sfx_paths[i], 2u << 20, &wav_buf, &wav_len) == RVN_VFS_OK) {
                if (rvn_audio_decode_wav(wav_buf, wav_len, &rt->sfx[i]) == RVN_AUDIO_OK)
                    rt->sfx_loaded[i] = 1u;
                else
                    rvn_audio_clip_free(&rt->sfx[i]);
                free(wav_buf);
            }
        }
    }

    for (size_t i = 0; i < 3; ++i)
        rvn_vfs_destroy(&mounts[i]);
    free(mounts);
}

static void init_npc(struct rvn_app_runtime *rt, uint32_t slot, uint32_t placement,
                     int32_t x, int32_t y, int32_t z, int32_t hp,
                     const struct rvn_char_def *def_opt)
{
    struct rvn_ai_profile profile;
    if (def_opt)
        rvn_ai_profile_from_char_def(def_opt, &profile);
    else
        rvn_ai_profile_defaults(&profile);
    rvn_ai_agent_init(&rt->ai_agents[slot], &profile, x, y, z, hp);
    rt->ai_valid[slot] = 1;
    rt->ai_placement_idx[slot] = placement;
    rt->npc_combatant_idx[slot] = slot + 1;
}

static void track_world_npcs(struct rvn_app_runtime *rt, const struct rvn_world *world,
                             const struct rvn_catalog *catalog,
                             const struct rvn_char_catalog *chars)
{
    if (!world || !world->entities || !catalog)
        return;
    for (uint32_t i = 0; i < world->entity_count &&
                         rt->tracked_npc_count < RVN_APP_MAX_NPCS; ++i) {
        const struct rvn_world_entity *ent = &world->entities[i];
        const struct rvn_catalog_type *type = rvn_catalog_find_type(catalog, ent->type_id);
        if (!type)
            continue;
        const struct rvn_char_def *def = chars ? rvn_char_catalog_find(chars, type->name) : NULL;
        if (strcmp(type->class_name, "CHARACTER") != 0 && !def)
            continue;
        init_npc(rt, rt->tracked_npc_count++, i, ent->x, ent->y, ent->z, 100, def);
    }
}

static void roll_npc_rarity(struct rvn_app_runtime *rt, uint32_t slot)
{
    uint64_t id = slot + 1u;
    struct rvn_rng rng;
    rvn_rng_seed(&rng, rt->session.world_seed ^ id);
    uint32_t roll = rvn_rng_below(&rng, 3);
    rt->npc_rarity[slot] = roll == 0 ? RVN_RARITY_MAGIC :
                           roll == 1 ? RVN_RARITY_RARE : RVN_RARITY_UNIQUE;
    rt->npc_elite_mods[slot] = rvn_endless_roll_elite_pack(
        rt->session.world_seed, id, rt->npc_rarity[slot] == RVN_RARITY_UNIQUE);
}

static void update_hero_bonuses(struct rvn_app_runtime *rt, uint32_t seat)
{
    const struct rvn_endless_char *hero = &rt->hero[seat];
    rvn_endless_gear_summary(hero->eq, hero->eq_valid, RVN_ENDLESS_CHAR_EQ_SLOTS,
                             &rt->loot_db, &rt->seat_gear_mods[seat]);
    rvn_endless_mastery_bonuses(hero, &rt->seat_mastery_bonus[seat]);
}

static int fallen_contains(const struct rvn_endless_fallen_entry *fallen, size_t count,
                           uint64_t char_id)
{
    for (size_t i = 0; i < count; ++i)
        if (fallen[i].char_id == char_id)
            return 1;
    return 0;
}

static int read_run_id_counter(const char *dir, uint64_t *next_attempt);
static int write_run_id_counter(const char *dir, uint64_t next_attempt);
static int save_dir_slot_uses_ids(const char *dir, uint64_t sid, uint64_t cbase,
                                  const struct rvn_endless_manifest *manifest,
                                  struct rvn_endless_session *probe_ses,
                                  struct rvn_endless_char *probe_char);

static int select_endless_run_ids(const char *dir,
                                  uint64_t *out_session_id, uint64_t *out_char_base)
{
    *out_session_id = endless_seed;
    *out_char_base = 1;
    if (!dir || !*dir)
        return 1;

    if (mkdir(dir, 0700) != 0 && errno != EEXIST)
        return 0;
    int dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (dir_fd < 0)
        return 0;
    /* Serialize the read, collision checks and counter publication. */
    int locked;
    do {
        locked = flock(dir_fd, LOCK_EX);
    } while (locked < 0 && errno == EINTR);
    uint64_t start_attempt;
    if (locked < 0 || read_run_id_counter(dir, &start_attempt) < 0) {
        close(dir_fd);
        return 0;
    }

    struct rvn_endless_fallen_entry *fallen = NULL;
    size_t fallen_count = 0;
    struct rvn_endless_session *probe_ses = malloc(sizeof *probe_ses);
    struct rvn_endless_char *probe_char = malloc(sizeof *probe_char);
    struct rvn_endless_manifest *manifest = malloc(sizeof *manifest);
    int found = 0;
    if (!probe_ses || !probe_char || !manifest)
        goto cleanup;
    rvn_endless_manifest_init(manifest);
    enum rvn_endless_err err = rvn_endless_fallen_load(dir, &fallen, &fallen_count);
    if (err != RVN_ENDLESS_OK && err != RVN_ENDLESS_ERR_IO)
        goto cleanup;

    for (uint64_t offset = 0; offset < 1024; ++offset) {
        /* Bound the whole character-ID range before multiplying. */
        if (start_attempt > (UINT64_MAX - RVN_ENDLESS_MAX_SEATS) /
                            RVN_ENDLESS_MAX_SEATS - offset)
            break;
        uint64_t attempt = start_attempt + offset;
        uint64_t sid = endless_seed + attempt;
        uint64_t cbase = 1u + attempt * RVN_ENDLESS_MAX_SEATS;
        if (rvn_endless_session_load(dir, sid, manifest,
                                     probe_ses, NULL, 0) != RVN_ENDLESS_ERR_IO)
            continue;
        uint32_t i = 0;
        for (; i < RVN_ENDLESS_MAX_SEATS; ++i) {
            uint64_t char_id = cbase + i;
            if (fallen_contains(fallen, fallen_count, char_id) ||
                rvn_endless_char_load(dir, char_id, probe_char) != RVN_ENDLESS_ERR_IO)
                break;
        }
        if (i == RVN_ENDLESS_MAX_SEATS) {
            int slot_used = save_dir_slot_uses_ids(dir, sid, cbase, manifest,
                                                  probe_ses, probe_char);
            if (slot_used < 0)
                break;
            if (slot_used)
                continue;
            if (!write_run_id_counter(dir, attempt + 1) || fsync(dir_fd) != 0)
                break;
            *out_session_id = sid;
            *out_char_base = cbase;
            found = 1;
            break;
        }
    }

cleanup:
    free(manifest);
    free(probe_char);
    free(probe_ses);
    free(fallen);
    close(dir_fd);
    return found;
}

static void init_endless_heroes(struct rvn_app_runtime *rt, uint64_t char_id_base)
{
    struct rvn_rng rng;
    rvn_rng_seed(&rng, endless_seed);
    for (uint32_t i = 0; i < RVN_ENDLESS_MAX_SEATS; ++i) {
        struct rvn_endless_char *hero = &rt->hero[i];
        enum rvn_endless_archetype arch = (enum rvn_endless_archetype)i;
        rvn_endless_char_create(hero, char_id_base + i, seat_names[i], arch,
                                rt->cfg.endless_hardcore);
        hero->unlocked_tier = (uint8_t)rt->cfg.endless_tier;
        if (i < rt->cfg.coop_seats)
            rt->session.seat_char_ids[i] = hero->char_id;
        rvn_endless_grant_xp(hero, rvn_endless_xp_for_level(30), NULL);
        for (uint8_t slot = 0; slot < RVN_ENDLESS_MAX_MASTERY; ++slot) {
            const struct rvn_endless_mastery_node_info *node =
                rvn_endless_mastery_node_meta(arch, slot);
            if (node)
                rvn_endless_mastery_allocate(hero, slot, 1);
        }
        hero->eq_valid[0] = rvn_endless_roll_item(&rt->loot_db, &rng, 9002,
            RVN_EBASE_WEAPON, 30, 0, RVN_RARITY_RARE, &hero->eq[0]) == RVN_ENDLESS_OK;
        update_hero_bonuses(rt, i);
    }
}

static void disable_endless(struct rvn_app_runtime *rt)
{
    if (rt->endless_ready && rt->pending_hc_death_mask)
        return;
    rt->endless_ready = 0;
    rt->abyssal_installed = 0;
    rt->total_procs = 0;
    rt->fallen_sample_count = 0;
    memset(rt->fallen_sample, 0, sizeof rt->fallen_sample);
    rt->pending_hc_death_mask = 0;
    memset(rt->pending_hc_entries, 0, sizeof rt->pending_hc_entries);
    rt->toast_ticks = 0;
    rt->toast[0] = '\0';
    rvn_endless_loot_db_free(&rt->loot_db);
    rvn_endless_pool_free(&rt->pool);
    memset(rt->seat_gear_mods, 0, sizeof rt->seat_gear_mods);
    memset(rt->seat_mastery_bonus, 0, sizeof rt->seat_mastery_bonus);
    memset(rt->seat_spell_cooldown, 0, sizeof rt->seat_spell_cooldown);
    memset(rt->pending_spells, 0, sizeof rt->pending_spells);
    rt->pending_player_summon[0] = '\0';
    rt->pending_player_teleport = 0u;
    rt->pending_special_mana_cost = 0;
    memset(rt->npc_rarity, 0, sizeof rt->npc_rarity);
    memset(rt->npc_elite_mods, 0, sizeof rt->npc_elite_mods);
}

static int init_endless(struct rvn_app_runtime *rt, char *err, size_t cap)
{
    if (rt->cfg.endless_hardcore && (!rt->cfg.save_dir || !*rt->cfg.save_dir))
        return report_error(err, cap, "Hardcore mode requires a save directory");

    struct rvn_endless_gate_result gate;
    const char *path = rt->cfg.endless_module_path;
    char *default_path = NULL;
    if ((!path || !*path) && rt->cfg.data_dir && *rt->cfg.data_dir) {
        static const char suffix[] = "/Modules/Endless.rvm";
        size_t len = strlen(rt->cfg.data_dir);
        if (len > SIZE_MAX - sizeof suffix || !(default_path = malloc(len + sizeof suffix)))
            return report_error(err, cap, "Could not allocate Endless module path");
        memcpy(default_path, rt->cfg.data_dir, len);
        memcpy(default_path + len, suffix, sizeof suffix);
        path = default_path;
    }

    enum rvn_endless_err gate_result = rvn_endless_gate_check(1, path, &gate);
    if (gate_result != RVN_ENDLESS_OK) {
        free(default_path);
        return report_error(err, cap, gate.diag);
    }

    struct rvn_vfs *vfs = malloc(sizeof *vfs);
    if (!vfs) {
        free(default_path);
        return report_error(err, cap, "Could not allocate Endless VFS");
    }
    rvn_vfs_init(vfs);
    int mounted = rvn_vfs_mount_zip(vfs, path) == RVN_VFS_OK;
    free(default_path);
    struct rvn_endless_loot_db loot_db = {0};
    struct rvn_endless_template_pool pool = {0};
    enum rvn_endless_err loot_result = RVN_ENDLESS_ERR_IO, pool_result = RVN_ENDLESS_ERR_IO;
    if (mounted) {
        loot_result = rvn_endless_loot_db_load_vfs(&loot_db, vfs, "endless.def");
        if (loot_result != RVN_ENDLESS_OK)
            loot_result = rvn_endless_loot_db_load_vfs(&loot_db, vfs, "Endless/endless.def");
        pool_result = rvn_endless_pool_load_vfs(&pool, vfs, "templates.def");
        if (pool_result != RVN_ENDLESS_OK)
            pool_result = rvn_endless_pool_load_vfs(&pool, vfs, "Endless/templates.def");
    }
    rvn_vfs_destroy(vfs);
    free(vfs);

    if (loot_result != RVN_ENDLESS_OK) {
        const char *def = rvn_endless_default_loot_def();
        loot_result = rvn_endless_loot_db_load_buf(&loot_db, (const uint8_t *)def, strlen(def));
    }
    if (pool_result != RVN_ENDLESS_OK)
        pool_result = rvn_endless_pool_load_default(&pool);
    struct rvn_endless_floor *floor = NULL;
    if (loot_result != RVN_ENDLESS_OK || pool_result != RVN_ENDLESS_OK) {
        report_error(err, cap, rvn_endless_strerror(
            loot_result != RVN_ENDLESS_OK ? loot_result : pool_result));
        goto failed;
    }

    if (rt->cfg.abyssal_depth) {
        floor = malloc(sizeof *floor);
        if (!floor) {
            report_error(err, cap, "Could not allocate Endless floor");
            goto failed;
        }
        enum rvn_endless_err result = rvn_endless_stitch_floor(&pool, RVN_ETILE_CAVE,
            rt->cfg.endless_tier, endless_seed, rt->cfg.abyssal_depth, 0, 0, floor, err, cap);
        if (result != RVN_ENDLESS_OK)
            goto failed;
    }

    uint64_t sid, char_id_base;
    if (!select_endless_run_ids(rt->cfg.save_dir, &sid, &char_id_base)) {
        report_error(err, cap, "Could not reserve unused Endless run IDs");
        goto failed;
    }
    rvn_endless_loot_db_free(&rt->loot_db);
    rvn_endless_pool_free(&rt->pool);
    rt->loot_db = loot_db;
    rt->pool = pool;
    rt->gate = gate;
    rvn_endless_session_init(&rt->session, sid, endless_seed, rt->cfg.endless_tier,
                             rt->cfg.endless_hardcore, 0);
    rt->session.active_seat_mask = seat_mask(rt);
    rt->session.players_n = (uint8_t)rt->cfg.endless_players_n;
    init_endless_heroes(rt, char_id_base);
    rvn_endless_compute_surge(&rt->session, 90, rt->hero, RVN_ENDLESS_MAX_SEATS, NULL);

    if (floor) {
        rt->floor = *floor;
        free(floor);
        rt->session.current_floor = rt->cfg.abyssal_depth;
        rt->session.active_floor_depth = rt->cfg.abyssal_depth;
    }

    for (uint32_t i = 0; i < rt->tracked_npc_count; ++i)
        roll_npc_rarity(rt, i);
    rt->endless_ready = 1;
    return 0;

failed:
    free(floor);
    rvn_endless_pool_free(&pool);
    rvn_endless_loot_db_free(&loot_db);
    return -1;
}

static int32_t abyssal_cell_center(int32_t cell)
{
    return cell * RVN_WALK_CELL_SIZE + RVN_WALK_CELL_SIZE / 2;
}

static void sync_coop_combatant_pose(struct rvn_app_runtime *rt, uint8_t seat)
{
    const struct rvn_nav_actor *nav = &rt->coop.seats[seat].nav;
    struct rvn_combatant *actor = &rt->coop_combatants[seat];
    actor->x = nav->walker.x;
    actor->y = nav->walker.y;
    actor->z = nav->walker.z;
    if (actor->state != RVN_COMBAT_WINDUP)
        actor->facing = nav->facing;
}

static void sync_combatant_hp(struct rvn_app_runtime *rt,
                              const struct rvn_combatant *combatants, uint32_t count)
{
    if (!combatants || !count) {
        free(rt->prev_combatant_hp);
        rt->prev_combatant_hp = NULL;
        rt->prev_combatant_count = 0;
        return;
    }
    if (count != rt->prev_combatant_count) {
        int32_t *hp = calloc(count, sizeof *hp);
        free(rt->prev_combatant_hp);
        rt->prev_combatant_hp = hp;
        rt->prev_combatant_count = hp ? count : 0;
        if (!hp)
            return;
    }
    for (uint32_t i = 0; i < count; ++i)
        rt->prev_combatant_hp[i] = combatants[i].hp;
}

static void sync_coop_stats(struct rvn_coop_seat *seat, const struct rvn_combatant *actor)
{
    seat->hp = actor->hp;
    seat->max_hp = actor->max_hp;
    seat->mana = actor->mana;
    seat->max_mana = actor->max_mana;
    seat->stamina = actor->stamina;
    seat->max_stamina = actor->max_stamina;
    seat->alive = actor->hp > 0 && actor->state != RVN_COMBAT_DEAD;
}

static void restore_combatant(struct rvn_combatant *dst, const struct rvn_combatant *src)
{
    int32_t live_char = dst->char_idx;
    uint8_t live_player = dst->is_player;
    *dst = *src;
    dst->char_idx = live_char;
    dst->is_player = live_player;
}

void rvn_app_runtime_apply_combat_roster(struct rvn_app_runtime *rt,
                                        struct rvn_combatant *combatants, uint32_t combatant_count)
{
    if (!rt || !rt->saved_roster)
        return;
    if (combatants && combatant_count) {
        if (rt->has_saved_roster) {
            uint32_t count = combatant_count < rt->saved_roster_count ?
                combatant_count : rt->saved_roster_count;
            for (uint32_t i = 0; i < count; ++i)
                restore_combatant(&combatants[i], &rt->saved_roster[i]);
        }
        combatants[0].hp = rt->saved_roster[0].hp;
        combatants[0].max_hp = rt->saved_roster[0].max_hp;
        combatants[0].mana = rt->saved_roster[0].mana;
        combatants[0].max_mana = rt->saved_roster[0].max_mana;
        combatants[0].stamina = rt->saved_roster[0].stamina;
        combatants[0].max_stamina = rt->saved_roster[0].max_stamina;
        rt->last_player_hits_landed = combatants[0].hits_landed;
    }
    if (rt->coop_active) {
        if (combatants && combatant_count) {
            rt->coop_combatants[0] = combatants[0];
            sync_coop_stats(&rt->coop.seats[0], &combatants[0]);
        }
        for (uint8_t s = 1; rt->has_saved_roster && s < rt->cfg.coop_seats; ++s) {
            const struct rvn_combatant *actor = &rt->saved_coop_roster[s];
            if (!actor->max_hp)
                continue;
            restore_combatant(&rt->coop_combatants[s], actor);
            sync_coop_stats(&rt->coop.seats[s], &rt->coop_combatants[s]);
        }
        if (rt->endless_ready) {
            for (uint8_t s = 0; s < rt->cfg.coop_seats; ++s) {
                struct rvn_coop_seat *seat = &rt->coop.seats[s];
                seat->alive = (rt->session.active_seat_mask & (1u << s)) != 0 &&
                    (!rt->cfg.endless_hardcore || !rt->hero[s].hc_dead) ? 1 : 0;
                if (!seat->alive)
                    seat->hp = 0;
            }
        }
    }
    sync_combatant_hp(rt, combatants, combatant_count);
}

int rvn_app_runtime_init_world(struct rvn_app_runtime *rt,
                               const struct rvn_world *world_opt,
                               const struct rvn_walkmap *wm_opt,
                               const struct rvn_catalog *cat_opt,
                               const struct rvn_char_catalog *chars_opt,
                               const struct rvn_nav_actor *spawn_nav_opt,
                               int audio_enable, char *err_buf, size_t err_cap)
{
    if (!rt)
        return report_error(err_buf, err_cap, "Missing app runtime");
    if (err_buf && err_cap)
        err_buf[0] = '\0';

    close_movie(rt);
    close_campaign(rt);
    rt->char_catalog = chars_opt;
    free(rt->saved_roster);
    rt->saved_roster = NULL;
    rt->saved_roster_count = 0;
    rt->has_saved_roster = 0;
    sync_combatant_hp(rt, NULL, 0);
    rt->coop_active = 0;
    rt->last_player_hits_landed = 0;
    rt->last_combat_step_tick = UINT64_MAX;
    rt->tracked_npc_count = 0;
    memset(rt->ai_valid, 0, sizeof rt->ai_valid);
    load_campaign(rt);
    track_world_npcs(rt, world_opt, cat_opt, chars_opt);
    if (!rt->cfg.endless_on) {
        disable_endless(rt);
    } else if (!rt->endless_ready) {
        if (init_endless(rt, err_buf, err_cap) != 0)
            return -1;
    } else {
        for (uint32_t i = 0; i < rt->tracked_npc_count; ++i)
            roll_npc_rarity(rt, i);
    }

    open_movie(rt);
    if (rt->cfg.coop_seats > 1 && wm_opt && spawn_nav_opt) {
        const struct rvn_walker *spawn = &spawn_nav_opt->walker;
        rt->coop_active = rvn_coop_world_begin(&rt->coop, wm_opt, spawn_nav_opt->level,
            spawn->x, spawn->y, spawn->z, seat_mask(rt),
            (int32_t)(rt->screen.viewport_w > 0 ? rt->screen.viewport_w : 640),
            (int32_t)(rt->screen.viewport_h > 0 ? rt->screen.viewport_h : 480),
            16, 24) == 0;
        if (rt->coop_active && rt->abyssal_installed) {
            for (uint8_t s = 1; s < rt->cfg.coop_seats; ++s) {
                struct rvn_endless_pt pt = rt->floor.seat_spawns[s];
                rvn_nav_spawn(&rt->coop.seats[s].nav, wm_opt, spawn_nav_opt->level,
                              abyssal_cell_center(pt.gx), abyssal_cell_center(pt.gy), 0, 0);
            }
            rvn_coop_world_solve_camera(&rt->coop);
        }
    }
    if (rt->coop_active) {
        struct rvn_combat_rules rules;
        rvn_combat_rules_defaults(&rules);
        for (uint8_t s = 1; s < rt->cfg.coop_seats; ++s) {
            struct rvn_combatant *actor = &rt->coop_combatants[s];
            struct rvn_coop_seat *seat = &rt->coop.seats[s];
            rvn_combatant_init(actor, &rules, chars_opt, seat_names[s], 1, 1);
            sync_coop_combatant_pose(rt, s);
            seat->hp = actor->hp;
            seat->max_hp = actor->max_hp;
            seat->stamina = actor->stamina;
            seat->max_stamina = actor->max_stamina;
            seat->mana = actor->mana;
            seat->max_mana = actor->max_mana;
        }
    }
    if (rt->cfg.data_dir && rt->cfg.data_dir[0]) {
        int mounted = 0;
        if (!rt->sfx_dir_vfs) {
            rt->sfx_dir_vfs = calloc(1, sizeof *rt->sfx_dir_vfs);
            if (rt->sfx_dir_vfs) {
                rvn_vfs_init(rt->sfx_dir_vfs);
                if (rvn_vfs_mount_dir(rt->sfx_dir_vfs, rt->cfg.data_dir) == RVN_VFS_OK) {
                    mounted = 1;
                } else {
                    rvn_vfs_destroy(rt->sfx_dir_vfs);
                    free(rt->sfx_dir_vfs);
                    rt->sfx_dir_vfs = NULL;
                }
            }
        }
        if (!rt->sfx_rvr_vfs) {
            rt->sfx_rvr_vfs = calloc(1, sizeof *rt->sfx_rvr_vfs);
            if (rt->sfx_rvr_vfs) {
                rvn_vfs_init(rt->sfx_rvr_vfs);
                if (rvn_vfs_mount_zip_under(rt->sfx_rvr_vfs, rt->cfg.data_dir,
                                            "resources.rvr") == RVN_VFS_OK) {
                    mounted = 1;
                } else {
                    rvn_vfs_destroy(rt->sfx_rvr_vfs);
                    free(rt->sfx_rvr_vfs);
                    rt->sfx_rvr_vfs = NULL;
                }
            }
        }
        if (mounted)
            rt->sfx_miss_count = rt->sfx_miss_cursor = 0u;
    }
    if (audio_enable && !rt->audio_dev)
        rvn_audio_device_open(&rt->audio, &rt->audio_dev);
    if (!audio_enable && rt->audio_dev)
        rvn_audio_device_close(&rt->audio_dev);
    rt->runtime_digest = rvn_app_runtime_digest(rt);
    return 0;
}

static int abyssal_walkable(const struct rvn_endless_floor *floor, int32_t gx, int32_t gy)
{
    return (uint32_t)gx < RVN_EFLOOR_W && (uint32_t)gy < RVN_EFLOOR_H &&
           floor->cells[gy][gx] == 1;
}

static void add_abyssal_entity(struct rvn_world *world, struct rvn_endless_pt pt,
                               uint32_t type_id, uint8_t class_id, const char *name)
{
    struct rvn_world_entity *ent = &world->entities[world->entity_count++];
    ent->x = abyssal_cell_center(pt.gx);
    ent->y = abyssal_cell_center(pt.gy);
    ent->type_id = type_id;
    ent->class_id = class_id;
    ent->name_len = (uint8_t)strlen(name);
    memcpy(ent->name, name, (size_t)ent->name_len + 1u);
}

static int build_abyssal_world(const struct rvn_endless_floor *floor, uint32_t depth,
                              const struct rvn_catalog *cat_opt,
                              struct rvn_world *out_world, struct rvn_walkmap *out_walkmap,
                              char *err_buf, size_t err_cap)
{
    enum { max_entities = 280 };
    uint8_t *stamp = malloc((size_t)RVN_EFLOOR_W * RVN_EFLOOR_H);
    if (!stamp)
        return report_error(err_buf, err_cap, "Could not allocate Abyssal walkmap grid");
    for (uint32_t gy = 0; gy < RVN_EFLOOR_H; ++gy)
        for (uint32_t gx = 0; gx < RVN_EFLOOR_W; ++gx)
            stamp[gy * RVN_EFLOOR_W + gx] = floor->cells[gy][gx] == 1 ? 1u : UINT8_MAX;

    struct rvn_walkmap next_walkmap;
    rvn_walkmap_init(&next_walkmap);
    enum rvn_walk_err walk_err = rvn_walkmap_stamp_grid(&next_walkmap, 0, 0, -1,
        0, 0, 0, stamp, RVN_EFLOOR_W, RVN_EFLOOR_H);
    free(stamp);
    if (walk_err != RVN_WALK_OK) {
        rvn_walkmap_free(&next_walkmap);
        return report_error(err_buf, err_cap, rvn_walk_strerror(walk_err));
    }

    struct rvn_world next_world;
    rvn_world_init(&next_world);
    next_world.level = (int32_t)(depth <= (uint32_t)INT32_MAX ? depth : 1u);
    next_world.max_x = (int32_t)(RVN_EFLOOR_W * RVN_WALK_CELL_SIZE - 1u);
    next_world.max_y = (int32_t)(RVN_EFLOOR_H * RVN_WALK_CELL_SIZE - 1u);
    next_world.sectors = calloc(1, sizeof *next_world.sectors);
    next_world.entities = calloc(max_entities, sizeof *next_world.entities);
    if (!next_world.sectors || !next_world.entities) {
        rvn_world_free(&next_world);
        rvn_walkmap_free(&next_walkmap);
        return report_error(err_buf, err_cap, "Could not allocate Abyssal world");
    }
    next_world.sector_count = 1;
    next_world.sectors[0].is_opaque = 1;

    uint32_t char_type_id = 1, prop_type_id = 0;
    int found_char = 0, found_prop = 0;
    for (uint32_t i = 0; cat_opt && i < cat_opt->type_count && !(found_char && found_prop); ++i) {
        const struct rvn_catalog_type *type = &cat_opt->types[i];
        if (strcmp(type->class_name, "CHARACTER") == 0) {
            if (!found_char) {
                char_type_id = type->type_id;
                found_char = 1;
            }
        } else if (!found_prop && strcmp(type->class_name, "PLAYER") != 0) {
            prop_type_id = type->type_id;
            found_prop = 1;
        }
    }

    struct rvn_endless_pt guardian = floor->guardian_spawn;
    struct rvn_endless_pt seat = floor->seat_spawns[0];
    add_abyssal_entity(&next_world, guardian, char_type_id, 0x0e, "AbyssalGuardian");
    unsigned elites = 0;
    for (unsigned i = 0; i < RVN_ENDLESS_FLOOR_MAX_LOOT; ++i) {
        struct rvn_endless_pt pt = floor->loot_tiles[i];
        if (!abyssal_walkable(floor, pt.gx, pt.gy))
            continue;
        if (elites < 3 && (pt.gx != seat.gx || pt.gy != seat.gy) &&
            (pt.gx != guardian.gx || pt.gy != guardian.gy)) {
            add_abyssal_entity(&next_world, pt, char_type_id, 0x0e, "AbyssalElite");
            ++elites;
        } else {
            add_abyssal_entity(&next_world, pt, prop_type_id, 0x05, "AbyssalChest");
        }
    }
    add_abyssal_entity(&next_world, floor->entrance, prop_type_id, 0x05, "AbyssalEntrance");
    add_abyssal_entity(&next_world, floor->exit_tile, prop_type_id, 0x05, "AbyssalExit");
    for (int32_t gy = 0; gy < (int32_t)RVN_EFLOOR_H && next_world.entity_count < max_entities; ++gy) {
        for (int32_t gx = 0; gx < (int32_t)RVN_EFLOOR_W && next_world.entity_count < max_entities; ++gx) {
            if (floor->cells[gy][gx] == 0 &&
                (abyssal_walkable(floor, gx - 1, gy) || abyssal_walkable(floor, gx + 1, gy) ||
                 abyssal_walkable(floor, gx, gy - 1) || abyssal_walkable(floor, gx, gy + 1)))
                add_abyssal_entity(&next_world, (struct rvn_endless_pt){gx, gy},
                                   prop_type_id, 0x01, "AbyssalWall");
        }
    }
    next_world.sectors[0].entity_count = next_world.entity_count;

    *out_world = next_world;
    *out_walkmap = next_walkmap;
    return 0;
}

int rvn_app_runtime_prepare_abyssal_floor(struct rvn_app_runtime *rt,
                                         struct rvn_world *world,
                                         struct rvn_walkmap *walkmap,
                                         const struct rvn_catalog *cat_opt,
                                         struct rvn_nav_actor *nav_opt,
                                         char *err_buf, size_t err_cap)
{
    if (!rt || !world || !walkmap || !rt->cfg.endless_on || !rt->cfg.abyssal_depth)
        return report_error(err_buf, err_cap, "Abyssal floor requires Endless and a positive depth");
    if (err_buf && err_cap)
        err_buf[0] = '\0';
    if (!rt->endless_ready && init_endless(rt, err_buf, err_cap) != 0)
        return -1;

    const struct rvn_endless_floor *floor = &rt->floor;
    struct rvn_world next_world;
    struct rvn_walkmap next_walkmap;
    if (build_abyssal_world(floor, rt->cfg.abyssal_depth, cat_opt,
                            &next_world, &next_walkmap, err_buf, err_cap) != 0)
        return -1;

    if (nav_opt) {
        struct rvn_endless_pt seat = floor->seat_spawns[0];
        if (!abyssal_walkable(floor, seat.gx, seat.gy))
            seat = floor->entrance;
        enum rvn_walk_err walk_err = rvn_nav_spawn(nav_opt, &next_walkmap, next_world.level,
            abyssal_cell_center(seat.gx), abyssal_cell_center(seat.gy), 0, 0);
        if (walk_err != RVN_WALK_OK) {
            rvn_world_free(&next_world);
            rvn_walkmap_free(&next_walkmap);
            return report_error(err_buf, err_cap, rvn_walk_strerror(walk_err));
        }
    }

    rvn_world_free(world);
    *world = next_world;
    rvn_walkmap_free(walkmap);
    *walkmap = next_walkmap;
    rt->abyssal_installed = 1;
    rt->runtime_digest = rvn_app_runtime_digest(rt);
    return 0;
}

int rvn_app_runtime_menu_blocks_gameplay(const struct rvn_app_runtime *rt)
{
    return rt && !rvn_screen_is_gameplay_ctx(&rt->screen);
}

static void sync_menu_settings(struct rvn_app_runtime *rt)
{
    retry_pending_hardcore_deaths(rt);
    if (rt->endless_ready && rt->cfg.endless_hardcore && rt->pending_hc_death_mask &&
        (!rt->screen.endless_enabled || !rt->screen.endless_hardcore || rt->screen.should_quit)) {
        rt->screen.should_quit = 0;
        rt->screen.endless_enabled = 1;
        rt->screen.endless_hardcore = 1;
        rt->cfg.endless_on = 1;
        rt->cfg.endless_hardcore = 1;
        rvn_screen_show_error(&rt->screen, "Pending hardcore death save must finish first");
        rvn_screen_sync_input_ctx(&rt->screen);
        rt->runtime_digest = rvn_app_runtime_digest(rt);
        return;
    }
    if (rt->screen.endless_hardcore && (!rt->cfg.save_dir || !*rt->cfg.save_dir)) {
        rt->screen.endless_hardcore = 0;
        rt->cfg.endless_hardcore = 0;
        rvn_screen_show_error(&rt->screen, "Hardcore mode requires --save-dir");
    }
    rt->cfg.endless_hardcore = rt->screen.endless_hardcore;
    rt->cfg.endless_tier = (enum rvn_endless_tier)rt->screen.endless_tier;
    if (!(rt->endless_ready && rt->session.is_hardcore && rt->cfg.endless_hardcore &&
          rt->cfg.coop_seats > 1))
        rt->cfg.endless_players_n = effective_players(rt->cfg.coop_seats,
                                                       rt->screen.endless_players_idx + 1u);
    if (rt->screen.endless_enabled && rt->endless_ready &&
        rt->screen.endless_hardcore != rt->session.is_hardcore) {
        char err[RVN_ENDLESS_DIAG_CAP] = {0};
        if (init_endless(rt, err, sizeof err) != 0) {
            rt->screen.endless_hardcore = rt->session.is_hardcore;
            rt->cfg.endless_hardcore = rt->session.is_hardcore;
            rvn_screen_show_error(&rt->screen, err);
        }
    } else if (rt->screen.endless_enabled && !rt->endless_ready) {
        char err[RVN_ENDLESS_DIAG_CAP] = {0};
        if (init_endless(rt, err, sizeof err) == 0) {
            rt->cfg.endless_on = 1;
        } else {
            rt->screen.endless_enabled = 0;
            rt->cfg.endless_on = 0;
            disable_endless(rt);
            rvn_screen_show_error(&rt->screen, err);
        }
    } else if (!rt->screen.endless_enabled && (rt->endless_ready || rt->cfg.endless_on)) {
        rt->cfg.endless_on = 0;
        disable_endless(rt);
    }
    if (rt->endless_ready) {
        rt->session.ascension_tier = rt->cfg.endless_tier;
        rt->session.players_n = (uint8_t)rt->cfg.endless_players_n;
    }
    rvn_screen_sync_input_ctx(&rt->screen);
    rt->runtime_digest = rvn_app_runtime_digest(rt);
}

static struct rvn_combatant *nearest_enemy_from_ex(const struct rvn_char_catalog *chars,
                                                struct rvn_combatant *combatants,
                                                uint32_t count,
                                                const struct rvn_combatant *caster,
                                                int32_t range, int allow_flying_invuln)
{
    if (!combatants || !count || !caster)
        return NULL;

    const int32_t caster_char_idx =
        caster->char_idx >= 0 ? caster->char_idx : combatants[0].char_idx;
    const struct rvn_char_def *caster_def =
        chars && chars->chars && caster_char_idx >= 0 &&
        (uint32_t)caster_char_idx < chars->char_count ? &chars->chars[caster_char_idx] : NULL;
    struct rvn_combatant *nearest = NULL;
    int64_t best = (int64_t)range * range;
    for (uint32_t i = 1; i < count; ++i) {
        struct rvn_combatant *candidate = &combatants[i];
        if (candidate->hp <= 0 || candidate->state == RVN_COMBAT_DEAD || candidate->is_player ||
            ((candidate->boss_flags & RVN_CF_INVULNERABLE) != 0u &&
             !(allow_flying_invuln && (candidate->boss_flags & RVN_CF_FLYING) != 0u)))
            continue;
        const struct rvn_char_def *cand_def =
            chars && chars->chars && candidate->char_idx >= 0 &&
            (uint32_t)candidate->char_idx < chars->char_count
            ? &chars->chars[candidate->char_idx] : NULL;
        if (caster_def && (!cand_def || !rvn_char_is_hostile(caster_def, cand_def, 0)))
            continue;
        int64_t dx = (int64_t)candidate->x - caster->x;
        int64_t dy = (int64_t)candidate->y - caster->y;
        if (llabs(dx) > range || llabs(dy) > range)
            continue;
        int64_t distance = dx * dx + dy * dy;
        if (distance <= best && (!nearest || distance < best)) {
            nearest = candidate;
            best = distance;
        }
    }
    return nearest;
}

static struct rvn_combatant *nearest_enemy_from(const struct rvn_char_catalog *chars,
                                                struct rvn_combatant *combatants,
                                                uint32_t count,
                                                const struct rvn_combatant *caster,
                                                int32_t range)
{
    return nearest_enemy_from_ex(chars, combatants, count, caster, range, 0);
}

static struct rvn_combatant *melee_hit_target(const struct rvn_app_runtime *rt,
                                             struct rvn_combatant *combatants, uint32_t count)
{
    const struct rvn_combatant *player = &combatants[0];
    struct rvn_combatant *target = NULL;
    int64_t best_delta = 0;
    uint64_t best_distance = 0;
    int best_carry = 0;
    if (count > rt->prev_combatant_count)
        count = rt->prev_combatant_count;
    for (uint32_t i = 1; i < count; ++i) {
        struct rvn_combatant *candidate = &combatants[i];
        int64_t delta = (int64_t)rt->prev_combatant_hp[i] - candidate->hp;
        if (candidate->is_player || delta <= 0 || delta < best_delta)
            continue;
        uint64_t dx = (uint64_t)llabs((int64_t)candidate->x - player->x);
        uint64_t dy = (uint64_t)llabs((int64_t)candidate->y - player->y);
        uint64_t distance = dx * dx + dy * dy;
        /* Each square fits in 64 bits. Their sum can require one more bit. */
        int carry = distance < dx * dx;
        if (delta > best_delta || carry < best_carry ||
            (carry == best_carry && distance < best_distance)) {
            target = candidate;
            best_delta = delta;
            best_distance = distance;
            best_carry = carry;
        }
    }
    return target;
}

static int32_t clamp_vfx_coord(int64_t v)
{
    if (v < INT32_MIN)
        return INT32_MIN;
    if (v > INT32_MAX)
        return INT32_MAX;
    return (int32_t)v;
}

static int32_t clamp_coord(int64_t result)
{
    if (result > INT32_MAX)
        return INT32_MAX;
    if (result < INT32_MIN)
        return INT32_MIN;
    return (int32_t)result;
}

static int32_t offset_coord(int32_t origin, int32_t offset)
{
    return clamp_coord((int64_t)origin + offset);
}

static int spell_is_ice(const struct rvn_spell_def *sdef,
                        const struct rvn_spell_variant *var)
{
    static const char *const names[] = {
        "ice arrow", "icebolt", "ice storm", "priest ice bolt", "priest ice storm"
    };
    if (sdef && sdef->damage_type == RVN_DT_FREEZE)
        return 1;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i)
        if ((sdef && strcasecmp(sdef->name, names[i]) == 0) ||
            (var && strcasecmp(var->name, names[i]) == 0))
            return 1;
    return 0;
}

static int spell_is_drain(const struct rvn_spell_def *sdef,
                          const struct rvn_spell_variant *var)
{
    static const char *const names[] = {
        "Blood Drain", "Vampiric Drain", "Mana Drain",
        "Priest Mana Drain", "Essence Drain", "YMana Drain", "YManaDrain"
    };
    if (!var) return 0;
    if (strcasecmp(var->effect_name, "manadrain") == 0 ||
        strcasecmp(var->effect_name, "ymanadrain") == 0)
        return 1;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i)
        if (strcasecmp(var->name, names[i]) == 0 ||
            (sdef && strcasecmp(sdef->name, names[i]) == 0))
            return 1;
    return 0;
}

static int spell_is_self_target(const struct rvn_spell_def *sdef,
                                const struct rvn_spell_variant *var)
{
    if (!var)
        return 0;
    if (strcasecmp(var->name, "charm") == 0 ||
        (sdef && strcasecmp(sdef->name, "charm") == 0) ||
        strcasecmp(var->effect_name, "paralize1") == 0)
        return 0;
    static const char *const names[] = {"Heal", "Advanced healing", "Priest Heal",
        "HighPriest Heal", "Restore Life", "Revive", "Nourish", "CureP", "Cure Poison",
        "Invisible", "Invisibility", "Priest Invisibility", "Shield", "Magic Shield",
        "Protection", "Iron Skin", "Aura", "Light", "Illumination", "Globe of Light",
        "Teleport", "Teleporter", "Recall"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i)
        if (strcasecmp(var->name, names[i]) == 0 ||
            (sdef && strcasecmp(sdef->name, names[i]) == 0))
            return 1;
    if (var->max_dmg > 0 || var->hit_target ||
        (sdef && (sdef->damage_type >= 0 || sdef->poison_chance > 0)))
        return 0;
    return var->on_caster || var->follow ||
           strcasecmp(var->effect_name, "teleporter") == 0 ||
           strcasecmp(var->effect_name, "fizzle") == 0 ||
           strcasecmp(var->effect_name, "aura") == 0 ||
           strcasecmp(var->effect_name, "heal") == 0 ||
           strcasecmp(var->effect_name, "regeneration") == 0 ||
           strcasecmp(var->effect_name, "dexterity") == 0 ||
           strcasecmp(var->effect_name, "invisible") == 0 ||
           strcasecmp(var->effect_name, "createfood") == 0;
}

int rvn_app_runtime_cast_npc_spell(struct rvn_app_runtime *rt,
                                   struct rvn_combatant *caster,
                                   struct rvn_combatant *target,
                                   const char *spell_name,
                                   const struct rvn_char_catalog *chars,
                                   struct rvn_rng *rng,
                                   char *out_summon_char, size_t summon_cap)
{
    if (!rt || !rt->campaign || !caster || !spell_name || !*spell_name ||
        caster->hp <= 0 || caster->state != RVN_COMBAT_IDLE || caster->paralyze_ticks > 0)
        return 0;

    int summon = rvn_spell_is_summon_name(spell_name, out_summon_char, summon_cap);
    int32_t vidx = rvn_spell_find_variant_by_name(&rt->campaign->spells, spell_name);
    struct rvn_vfx_spawn_params vp = {0};
    vp.scale_mul = 1.0f;
    vp.frame_rate = 1.0f;
    if (summon) {
        if (vidx >= 0) {
            const struct rvn_spell_variant *var = &rt->campaign->spells.variants[vidx];
            if (var->mana_cost > 0 && caster->mana < var->mana_cost)
                return 0;
            if (var->mana_cost > 0)
                caster->mana -= var->mana_cost;
        }
        snprintf(vp.model_path, sizeof vp.model_path, "%s", "Imagery/Magic/teleportation.I3D");
        vp.x = caster->x;
        vp.y = caster->y;
        vp.z = clamp_vfx_coord((int64_t)caster->z + 8);
        vp.max_ticks = 36u;
        rvn_app_runtime_queue_vfx(rt, &vp);
        rvn_app_runtime_play_sfx(rt, RVN_SFX_CAST);
        return 2;
    }
    if (vidx < 0)
        return 0;
    const struct rvn_spell_variant *var = &rt->campaign->spells.variants[vidx];
    const struct rvn_spell_def *sdef = var->spell_idx >= 0 &&
        (uint32_t)var->spell_idx < rt->campaign->spells.spell_count
        ? &rt->campaign->spells.spells[var->spell_idx] : NULL;
    struct rvn_combatant *spell_target = spell_is_self_target(sdef, var) ? caster : target;
    if (!spell_target || (var->mana_cost > 0 && caster->mana < var->mana_cost))
        return 0;
    int is_seat0 = spell_target->is_player && (!rt->coop_active ||
        (spell_target != &rt->coop_combatants[1] &&
         spell_target != &rt->coop_combatants[2] &&
         spell_target != &rt->coop_combatants[3]));
    struct rvn_char_sheet *target_sheet = (is_seat0 && rt->campaign) ? &rt->campaign->sheet : NULL;
    if (rvn_spell_cast(caster, NULL, spell_target, target_sheet, &rt->campaign->spells,
                       (uint32_t)vidx, chars ? chars : &rt->campaign->chars, rng, NULL) != 0)
        return 0;
    if (!target_sheet && spell_target->is_player && sdef && sdef->poison_chance > 0 &&
        spell_target->hp > 0 && !spell_is_self_target(sdef, var) &&
        !(spell_target->boss_flags & (RVN_CF_MAGIC_IMMUNE | RVN_CF_INVULNERABLE))) {
        const struct rvn_char_def *def_char =
            rvn_char_catalog_find(chars ? chars : &rt->campaign->chars, spell_target->name);
        int32_t resistance = def_char ? def_char->damage_mods[RVN_DT_POISON] : 0;
        uint32_t roll = rng ? rvn_rng_below(rng, 100) : 0;
        if (roll < (uint32_t)sdef->poison_chance && resistance < 100) {
            int32_t dur = var->loop_ticks > 0 ? var->loop_ticks : 60;
            int64_t ticks = (int64_t)spell_target->poison_ticks + dur;
            spell_target->poison_ticks = ticks > INT32_MAX ? INT32_MAX : (int32_t)ticks;
        }
    }

    char vfx_path[128];
    enum rvn_spell_vfx_mode vmode = RVN_SPELL_VFX_NORMAL;
    rvn_spell_resolve_vfx(sdef, var, spell_name, vfx_path, sizeof vfx_path, &vmode);
    snprintf(vp.model_path, sizeof vp.model_path, "%s", vfx_path);
    vp.kind = vmode == RVN_SPELL_VFX_PROJECTILE ? RVN_VFX_PROJECTILE :
              vmode == RVN_SPELL_VFX_BEAM ? RVN_VFX_BEAM : RVN_VFX_NORMAL;
    const struct rvn_combatant *anchor =
        (vmode == RVN_SPELL_VFX_CASTER || vmode == RVN_SPELL_VFX_PROJECTILE ||
         vmode == RVN_SPELL_VFX_BEAM) ? caster : spell_target;
    vp.x = clamp_vfx_coord((int64_t)anchor->x + var->pos_x);
    vp.y = clamp_vfx_coord((int64_t)anchor->y + var->pos_y);
    vp.z = clamp_vfx_coord((int64_t)anchor->z + var->pos_z + var->height +
                           (vmode == RVN_SPELL_VFX_PROJECTILE || vmode == RVN_SPELL_VFX_BEAM ? 32 : 8));
    vp.target_x = spell_target->x;
    vp.target_y = spell_target->y;
    vp.target_z = clamp_vfx_coord((int64_t)spell_target->z + 32);
    vp.max_ticks = var->duration_ticks ? (var->duration_ticks > 120u ? 120u : var->duration_ticks) : 45u;
    if (sdef && (sdef->light_rgb[0] || sdef->light_rgb[1] || sdef->light_rgb[2])) {
        vp.has_light = 1u;
        vp.light_r = sdef->light_rgb[0];
        vp.light_g = sdef->light_rgb[1];
        vp.light_b = sdef->light_rgb[2];
        vp.light_intensity = sdef->light_intensity ? sdef->light_intensity : 180u;
        vp.light_radius = 240u;
        vp.light_mult = sdef->light_mult ? sdef->light_mult : 20u;
    }
    rvn_app_runtime_queue_vfx(rt, &vp);
    if (var->play_sfx[0])
        rvn_app_runtime_play_effect_wav(rt, var->play_sfx);
    rvn_app_runtime_play_sfx(rt, RVN_SFX_CAST);
    return 1;
}

static void apply_spell_aoe_pulse(struct rvn_app_runtime *rt, uint8_t seat,
                                  struct rvn_combatant *caster, struct rvn_char_sheet *sheet,
                                  const struct rvn_char_catalog *chars,
                                  struct rvn_combatant *combatants, uint32_t combatant_count,
                                  const struct rvn_combatant *skip_target, uint32_t variant_idx,
                                  int32_t tx, int32_t ty, int32_t radius, int32_t max_hits,
                                  int32_t only_target_idx, int64_t bonus_damage, struct rvn_rng *rng)
{
    if (max_hits == 0) return;
    const struct rvn_spell_variant *var = NULL;
    const struct rvn_spell_def *sdef = NULL;
    if (rt->campaign && variant_idx < rt->campaign->spells.variant_count) {
        var = &rt->campaign->spells.variants[variant_idx];
        if (var->spell_idx >= 0 && (uint32_t)var->spell_idx < rt->campaign->spells.spell_count)
            sdef = &rt->campaign->spells.spells[var->spell_idx];
    }
    int is_ice = spell_is_ice(sdef, var);
    int32_t ci = caster->char_idx >= 0 ? caster->char_idx :
        (combatants && combatant_count ? combatants[0].char_idx : -1);
    const struct rvn_char_def *cd = chars && chars->chars && ci >= 0 &&
        (uint32_t)ci < chars->char_count ? &chars->chars[ci] : NULL;
    int32_t hits = 0;
    uint32_t first = only_target_idx >= 1 ? (uint32_t)only_target_idx : 1u;
    uint32_t end = only_target_idx >= 1 && (uint32_t)only_target_idx < combatant_count
        ? (uint32_t)only_target_idx + 1u : (only_target_idx < 0 ? combatant_count : 0u);
    for (uint32_t i = first; combatants && i < end && (only_target_idx >= 1 || radius > 0); ++i) {
        if (max_hits > 0 && hits >= max_hits)
            break;
        struct rvn_combatant *c = &combatants[i];
        const struct rvn_char_def *d = chars && chars->chars && c->char_idx >= 0 &&
            (uint32_t)c->char_idx < chars->char_count ? &chars->chars[c->char_idx] : NULL;
        int64_t dx = (int64_t)c->x - tx, dy = (int64_t)c->y - ty;
        if (c == caster || c == skip_target || c->is_player || c->hp <= 0 ||
            c->state == RVN_COMBAT_DEAD ||
            ((c->boss_flags & RVN_CF_INVULNERABLE) != 0u &&
             !(is_ice && (c->boss_flags & RVN_CF_FLYING) != 0u)) ||
            (cd && (!d || !rvn_char_is_hostile(cd, d, 0))) ||
            (only_target_idx < 0 && (llabs(dx) > radius || llabs(dy) > radius ||
            dx * dx > (int64_t)radius * radius - dy * dy)))
            continue;
        if (rt->campaign && rt->campaign->spells.variant_count > 0 &&
            variant_idx < rt->campaign->spells.variant_count) {
            const struct rvn_spell_variant *v = &rt->campaign->spells.variants[variant_idx];
            int32_t saved_mana = caster->mana;
            uint32_t saved_cd = sheet ? sheet->spell_cooldown : 0u;
            char saved_anim[sizeof caster->anim_state];
            memcpy(saved_anim, caster->anim_state, sizeof saved_anim);
            int32_t min_mana = v->mana_cost > 0 ? v->mana_cost : 0;
            int32_t temp_mana = saved_mana < min_mana ? min_mana : saved_mana;
            caster->mana = temp_mana;
            if (sheet) sheet->spell_cooldown = 0u;
            int rc = rvn_spell_cast(caster, sheet, c, NULL, &rt->campaign->spells,
                                    variant_idx, &rt->campaign->chars, rng, NULL);
            int32_t mana_delta = rc == 0 ? caster->mana - (temp_mana - min_mana) : 0;
            caster->mana = saved_mana;
            if (mana_delta > 0) {
                int32_t cap = caster->max_mana > 0 ? caster->max_mana : INT32_MAX;
                int64_t mana = (int64_t)saved_mana + mana_delta;
                caster->mana = mana > cap ? cap : (int32_t)mana;
            }
            if (sheet) sheet->spell_cooldown = saved_cd;
            memcpy(caster->anim_state, saved_anim, sizeof saved_anim);
            if (seat > 0 && mana_delta > 0)
                rt->coop.seats[seat].mana = caster->mana;
        }
        if (bonus_damage > 0 && c->hp > 0) {
            c->hp = c->hp > bonus_damage ? (int32_t)(c->hp - bonus_damage) : 0;
            if (c->hp == 0) {
                c->state = RVN_COMBAT_DEAD;
                memcpy(c->anim_state, "death", sizeof "death");
            }
        }
        ++hits;
    }
}

int rvn_app_runtime_handle_cmd(struct rvn_app_runtime *rt, const struct rvn_cmd *cmd,
                               struct rvn_combatant *combatants,
                               uint32_t combatant_count, struct rvn_nav_actor *nav_opt,
                               struct rvn_rng *rng)
{
    (void)nav_opt;
    if (!rt || !cmd)
        return 0;

    if (intro_visible(rt) && cmd->edge == RVN_EDGE_PRESS &&
        (cmd->action == RVN_ACT_MENU_CONFIRM || cmd->action == RVN_ACT_MENU_BACK ||
         cmd->action == RVN_ACT_PAUSE)) {
        close_movie(rt);
        rt->runtime_digest = rvn_app_runtime_digest(rt);
        return 1;
    }

    int gameplay = rvn_screen_is_gameplay_ctx(&rt->screen);
    int pause = cmd->action == RVN_ACT_PAUSE && cmd->edge == RVN_EDGE_PRESS;
    if (gameplay && pause) {
        rvn_screen_push(&rt->screen, RVN_SCREEN_PAUSE);
        sync_menu_settings(rt);
        return 1;
    }
    if (!gameplay) {
        if (rt->coop_active && cmd->seat > 0 && cmd->seat < rt->cfg.coop_seats &&
            (cmd->edge == RVN_EDGE_RELEASE ||
             (cmd->edge == RVN_EDGE_HOLD && cmd->value == 0))) {
            if (cmd->action == RVN_ACT_MOVE_X)
                rt->seat_move_x[cmd->seat] = 0;
            else if (cmd->action == RVN_ACT_MOVE_Y)
                rt->seat_move_y[cmd->seat] = 0;
        }
        enum rvn_screen_id before = rvn_screen_current(&rt->screen);
        int prev_save_mode = rt->screen.save_mode;
        uint64_t prev_tr = rt->screen.transitions;
        uint32_t prev_focus = rt->screen.depth ? rt->screen.focus[rt->screen.depth - 1u] : 0u;
        uint32_t item_count = rvn_screen_items(&rt->screen, NULL, 0);
        int handled = rvn_screen_handle_cmd(&rt->screen, cmd);
        enum rvn_screen_id after = rvn_screen_current(&rt->screen);
        if (before == RVN_SCREEN_LOAD_SAVE && rt->screen.transitions != prev_tr &&
            cmd->edge == RVN_EDGE_PRESS && cmd->action == RVN_ACT_MENU_CONFIRM &&
            item_count > 0 && (prev_focus % item_count) < 4u) {
            rt->pending_save_op = prev_save_mode ? RVN_APP_SAVE_OP_SAVE : RVN_APP_SAVE_OP_LOAD;
            rt->pending_save_slot = rt->screen.selected_slot;
        }
        if (before != RVN_SCREEN_CREDITS && after == RVN_SCREEN_CREDITS &&
            rt->cfg.data_dir && *rt->cfg.data_dir)
            (void)rvn_app_runtime_play_movie(rt, "MIX_CREDITS.SMK");
        sync_menu_settings(rt);
        return pause ? 1 : handled;
    }

    if (rt->coop_active && cmd->seat > 0 && cmd->seat < rt->cfg.coop_seats &&
        (cmd->action == RVN_ACT_MOVE_X || cmd->action == RVN_ACT_MOVE_Y)) {
        int32_t val = cmd->edge == RVN_EDGE_RELEASE ? 0 : cmd->value;
        if (cmd->edge == RVN_EDGE_PRESS && (val == -1 || val == 1))
            val *= RVN_NAV_AXIS_MAX;
        if (cmd->action == RVN_ACT_MOVE_X)
            rt->seat_move_x[cmd->seat] = val;
        else
            rt->seat_move_y[cmd->seat] = val;
        if (rt->seat_move_x[cmd->seat] || rt->seat_move_y[cmd->seat])
            rvn_nav_clear_goal(&rt->coop.seats[cmd->seat].nav);
        return 1;
    }

    if (cmd->action == RVN_ACT_ATTACK && cmd->seat > 0) {
        uint8_t seat = cmd->seat;
        if (!rt->coop_active || seat >= rt->cfg.coop_seats)
            return 0;
        if (cmd->edge != RVN_EDGE_PRESS)
            return 1;
        struct rvn_combatant *attacker = &rt->coop_combatants[seat];
        if (attacker->hp <= 0 || attacker->state == RVN_COMBAT_DEAD ||
            (rt->endless_ready && rt->cfg.endless_hardcore && rt->hero[seat].hc_dead))
            return 1;
        if (attacker->char_idx < 0 && combatants && combatant_count > 0) {
            attacker->char_idx = combatants[0].char_idx;
            attacker->is_player = 1;
        }
        const struct rvn_char_catalog *chars = rt->char_catalog && rt->char_catalog->chars
            ? rt->char_catalog : (rt->campaign ? &rt->campaign->chars : NULL);
        struct rvn_combatant *target =
            nearest_enemy_from(chars, combatants, combatant_count, attacker, 192);
        int32_t dist = 32;
        if (target) {
            int64_t dx = (int64_t)target->x - attacker->x;
            int64_t dy = (int64_t)target->y - attacker->y;
            attacker->facing = rvn_nav_facing_from_delta(clamp_coord(dx), clamp_coord(dy));
            dist = (int32_t)sqrt((double)dx * (double)dx + (double)dy * (double)dy);
        }
        rvn_combat_start_attack(attacker, chars, 1, dist);
        return 1;
    }

    if (cmd->edge != RVN_EDGE_PRESS)
        return 0;
    if (cmd->action == RVN_ACT_CAST) {
        uint8_t seat = cmd->seat;
        if (seat >= rt->cfg.coop_seats || (seat > 0 && !rt->coop_active))
            return 0;
        struct rvn_combatant *caster = seat == 0
            ? (combatants && combatant_count ? &combatants[0] : NULL)
            : &rt->coop_combatants[seat];
        if (!caster || caster->hp <= 0 || caster->state == RVN_COMBAT_DEAD || caster->paralyze_ticks > 0 ||
            (rt->endless_ready && rt->hero[seat].hc_dead))
            return 0;
        if (rt->seat_spell_cooldown[seat])
            return 1;
        const struct rvn_char_catalog *chars = rt->char_catalog && rt->char_catalog->chars
            ? rt->char_catalog : (rt->campaign ? &rt->campaign->chars : NULL);

        uint32_t variant_idx = 0u;
        const struct rvn_spell_variant *var = NULL;
        const struct rvn_spell_def *sdef = NULL;
        if (rt->campaign && rt->campaign->spells.variant_count > 0u) {
            variant_idx = rt->selected_spell_variant % rt->campaign->spells.variant_count;
            var = &rt->campaign->spells.variants[variant_idx];
            if (var->spell_idx >= 0 &&
                (uint32_t)var->spell_idx < rt->campaign->spells.spell_count)
                sdef = &rt->campaign->spells.spells[var->spell_idx];
        }
        if (var && sdef) {
            char summon_buf[48];
            int summon = rvn_spell_is_summon_name(var->name, summon_buf, sizeof summon_buf) ||
                         rvn_spell_is_summon_name(sdef->name, summon_buf, sizeof summon_buf);
            int teleport = (strcasecmp(var->name, "Recall") == 0 ||
                            strcasecmp(sdef->name, "Recall") == 0) ? 2 :
                           (strcasecmp(var->name, "Teleport") == 0 ||
                            strcasecmp(sdef->name, "Teleport") == 0 ||
                            strcasecmp(var->name, "Teleporter") == 0 ||
                            strcasecmp(sdef->name, "Teleporter") == 0) ? 1 : 0;
            if (summon || teleport) {
                if (seat != 0) {
                    snprintf(rt->toast, sizeof rt->toast, "HOST ONLY SPELL");
                    rt->toast_ticks = 30u;
                    return 1;
                }
                struct rvn_char_sheet *sheet = &rt->campaign->sheet;
                if (sheet->spell_cooldown || sheet->skills[2] < var->req_skill ||
                    var->mana_cost < 0 || caster->mana < var->mana_cost)
                    return 1;
                caster->mana -= var->mana_cost;
                sheet->spell_cooldown = var->wait_ticks > 0 ? (uint32_t)var->wait_ticks : 10u;
                rt->seat_spell_cooldown[seat] = 18u;
                snprintf(caster->anim_state, sizeof caster->anim_state, "%s",
                         *sdef->anim_name ? sdef->anim_name : "invoke1");
                struct rvn_vfx_spawn_params vp = {0};
                snprintf(vp.model_path, sizeof vp.model_path, "%s", "Imagery/Magic/teleportation.I3D");
                vp.x = caster->x;
                vp.y = caster->y;
                vp.z = clamp_vfx_coord((int64_t)caster->z + 8);
                vp.scale_mul = 1.0f;
                vp.frame_rate = 1.0f;
                vp.max_ticks = 36u;
                rvn_app_runtime_queue_vfx(rt, &vp);
                rvn_app_runtime_play_sfx(rt, RVN_SFX_CAST);
                rt->pending_special_mana_cost = var->mana_cost;
                if (summon)
                    snprintf(rt->pending_player_summon, sizeof rt->pending_player_summon, "%s", summon_buf);
                else
                    rt->pending_player_teleport = (uint8_t)teleport;
                return 1;
            }
        }
        char vfx_path[128];
        enum rvn_spell_vfx_mode vmode = RVN_SPELL_VFX_NORMAL;
        rvn_spell_resolve_vfx(sdef, var, NULL, vfx_path, sizeof vfx_path, &vmode);

        int is_ice = spell_is_ice(sdef, var);
        struct rvn_combatant *target =
            nearest_enemy_from_ex(chars, combatants, combatant_count, caster, 320, is_ice);
        const int is_self_spell = spell_is_self_target(sdef, var);
        if (!target && !is_self_spell && spell_is_drain(sdef, var)) {
            rt->seat_spell_cooldown[seat] = 18;
            snprintf(rt->toast, sizeof rt->toast, "NO SPELL TARGET");
            rt->toast_ticks = 30;
            return 1;
        }
        const int is_aoe = var && (var->multiple_targets || var->radius >= 60 || var->range_dmg_radius > 0);
        const int delayed_cast = (!is_self_spell && var && var->wait_delay > 0);
        uint32_t init_pulses = (var && var->range_dmg_ticks > 0) ? (var->hits > 0 ? (uint32_t)(var->hits > 8 ? 8 : var->hits) : 3u) : 1u;
        const int needs_pending_slot = (!is_self_spell && var && (var->wait_delay > 0 || var->range_dmg_ticks > 0) && (is_aoe || target) && (delayed_cast || init_pulses > 1u));
        uint32_t pending_slot = RVN_APP_MAX_PENDING_SPELLS;
        if (needs_pending_slot) {
            for (uint32_t s = 0; s < RVN_APP_MAX_PENDING_SPELLS; ++s) {
                if (!rt->pending_spells[s].active) { pending_slot = s; break; }
            }
            if (pending_slot == RVN_APP_MAX_PENDING_SPELLS) {
                snprintf(rt->toast, sizeof rt->toast, "TOO MANY ACTIVE SPELLS");
                rt->toast_ticks = 30;
                return 1;
            }
        }
        int32_t fdx = 0, fdy = 0;
        rvn_nav_facing_unit((enum rvn_facing)caster->facing, &fdx, &fdy);
        int32_t step = fdx && fdy ? 127 : 180;
        int32_t vx = clamp_coord((int64_t)caster->x + fdx * step);
        int32_t vy = clamp_coord((int64_t)caster->y + fdy * step);
        struct rvn_combatant dummy = {.x = vx, .y = vy, .z = caster->z, .hp = 1000};
        struct rvn_combatant *spell_target = is_self_spell ? caster : (target ? target : &dummy);
        struct rvn_combatant *cast_target = delayed_cast ? &dummy : spell_target;
        int32_t tx = spell_target->x, ty = spell_target->y;
        struct rvn_char_sheet *sheet = seat == 0 && rt->campaign ? &rt->campaign->sheet : NULL;
        int64_t damage = 28 + rt->seat_mastery_bonus[seat].spell_chain_pct / 2;
        if (rt->campaign && rt->campaign->spells.variant_count > 0) {
            int32_t old_hp = caster->hp;
            int32_t old_mana = caster->mana;
            enum rvn_combat_state old_state = caster->state;
            char old_anim[sizeof caster->anim_state];
            memcpy(old_anim, caster->anim_state, sizeof old_anim);
            if (rvn_spell_cast(caster, sheet, cast_target, cast_target == caster ? sheet : NULL,
                               &rt->campaign->spells, variant_idx, &rt->campaign->chars,
                               rng, NULL) != 0)
                return 1;
            if (cast_target == &dummy) {
                if (caster->hp > old_hp) caster->hp = old_hp;
                int32_t cost = var && var->mana_cost > 0 ? var->mana_cost : 0;
                caster->mana = old_mana - cost;
            }
            if (is_self_spell && caster->hp < old_hp) {
                caster->hp = old_hp;
                caster->state = old_state;
                if (caster->hp > 0 && strcmp(caster->anim_state, "death") == 0)
                    memcpy(caster->anim_state, old_anim, sizeof old_anim);
            }
            damage = 0;
        }

        struct rvn_endless_proc_event ev = {0};
        if (rt->endless_ready && (target || is_self_spell)) {
            int32_t scaled = 0;
            rvn_endless_combat_on_spell(1, &rt->seat_gear_mods[seat], caster, sheet, 28,
                                       rng, &scaled, &ev);
            damage += scaled;
            ++rt->total_procs;
            rvn_endless_grant_xp(&rt->hero[seat], 450, NULL);
        }
        if (!delayed_cast && damage > 0 && spell_target != caster) {
            spell_target->hp = spell_target->hp > damage ? (int32_t)(spell_target->hp - damage) : 0;
            if (spell_target->hp == 0) {
                spell_target->state = RVN_COMBAT_DEAD;
                memcpy(spell_target->anim_state, "death", sizeof "death");
            }
        }
        int32_t aoe_radius = var ? (var->radius > var->range_dmg_radius ? var->radius : var->range_dmg_radius) : 0;
        int32_t secondary_hits = (var && var->multiple_targets && var->hits > 0) ? (target ? var->hits - 1 : var->hits) : -1;
        int32_t pulse_max_hits = is_aoe ? ((var && var->multiple_targets && var->hits > 0) ? var->hits : -1) : 1;
        if (var && var->multiple_targets && aoe_radius <= 0) aoe_radius = 192;
        if (!is_aoe) aoe_radius = aoe_radius > 0 ? aoe_radius : 64;
        else if (delayed_cast && aoe_radius <= 0) aoe_radius = 128;
        if (!is_self_spell && var && (var->wait_delay > 0 || var->range_dmg_ticks > 0) &&
            (is_aoe || target)) {
            uint32_t pulses = init_pulses;
            if (!delayed_cast) {
                if (is_aoe)
                    apply_spell_aoe_pulse(rt, seat, caster, sheet, chars, combatants, combatant_count,
                                          spell_target, variant_idx, tx, ty, aoe_radius,
                                          secondary_hits, -1, damage, rng);
                if (pulses > 0u) --pulses;
            }
            if (pulses > 0u && pending_slot < RVN_APP_MAX_PENDING_SPELLS) {
                struct rvn_app_pending_spell *ps = &rt->pending_spells[pending_slot];
                *ps = (struct rvn_app_pending_spell){
                    .active = 1u, .seat = seat, .variant_idx = variant_idx,
                    .tx = tx, .ty = ty, .radius = aoe_radius,
                    .max_hits = pulse_max_hits,
                    .target_idx = (!is_aoe && target && combatants && target >= combatants &&
                                   (size_t)(target - combatants) < combatant_count)
                        ? (int32_t)(target - combatants) : -1,
                    .delay_ticks = var->wait_delay > 0 ? (uint32_t)var->wait_delay : (uint32_t)var->range_dmg_ticks,
                    .interval_ticks = var->range_dmg_ticks > 0 ? (uint32_t)var->range_dmg_ticks : 0u,
                    .remaining_pulses = pulses,
                    .bonus_damage = delayed_cast ? damage : 0
                };
                if (!is_aoe && target) {
                    ps->has_target_identity = 1u;
                    ps->target_world_entity = target->world_entity;
                    ps->target_char_idx = target->char_idx;
                    snprintf(ps->target_name, sizeof ps->target_name, "%s", target->name);
                }
            }
        } else if (!is_self_spell && is_aoe) {
            apply_spell_aoe_pulse(rt, seat, caster, sheet, chars, combatants, combatant_count,
                                  spell_target, variant_idx, tx, ty, aoe_radius,
                                  secondary_hits, -1, damage, rng);
        }
        sync_combatant_hp(rt, combatants, combatant_count);
        if (seat > 0)
            rt->coop.seats[seat].mana = caster->mana;
        rt->seat_spell_cooldown[seat] = 18;

        struct rvn_vfx_spawn_params vp = {0};
        snprintf(vp.model_path, sizeof vp.model_path, "%s", vfx_path);
        vp.kind = (vmode == RVN_SPELL_VFX_PROJECTILE) ? RVN_VFX_PROJECTILE
                : (vmode == RVN_SPELL_VFX_BEAM) ? RVN_VFX_BEAM : RVN_VFX_NORMAL;
        const struct rvn_combatant *anchor = vmode == RVN_SPELL_VFX_NORMAL ? spell_target : caster;
        vp.x = clamp_vfx_coord((int64_t)anchor->x + (var ? (int64_t)var->pos_x : 0));
        vp.y = clamp_vfx_coord((int64_t)anchor->y + (var ? (int64_t)var->pos_y : 0));
        vp.z = clamp_vfx_coord((int64_t)anchor->z + (var ? (int64_t)var->pos_z : 0) +
               (var ? (int64_t)var->height : 0) +
               ((vmode == RVN_SPELL_VFX_PROJECTILE || vmode == RVN_SPELL_VFX_BEAM) ? 32 : 8));
        vp.target_x = spell_target->x;
        vp.target_y = spell_target->y;
        vp.target_z = clamp_vfx_coord((int64_t)spell_target->z + 32);
        vp.scale_mul = 1.0f;
        vp.frame_rate = 1.0f;
        if (var && (var->follow || var->attach || var->attach_multiple) && (vmode == RVN_SPELL_VFX_NORMAL || vmode == RVN_SPELL_VFX_CASTER) && anchor != &dummy) {
            const int is_seat = (anchor == caster);
            uint32_t seat_or_idx = 0u;
            int valid_anchor = 0;
            if (is_seat) {
                seat_or_idx = seat;
                valid_anchor = 1;
            } else if (combatants && anchor >= combatants &&
                       (size_t)(anchor - combatants) < combatant_count) {
                seat_or_idx = (uint32_t)(anchor - combatants);
                valid_anchor = 1;
            }
            if (valid_anchor) {
                size_t slot = 16u;
                if (!var->attach_multiple) {
                    for (size_t i = 0; i < 16u; ++i) {
                        if (rt->vfx_anchors[i].active &&
                            !rt->vfx_anchors[i].attach_multiple &&
                            rt->vfx_anchors[i].is_seat == (uint8_t)is_seat &&
                            rt->vfx_anchors[i].seat_or_idx == seat_or_idx &&
                            rt->vfx_anchors[i].variant_idx == variant_idx) {
                            slot = i;
                            break;
                        }
                    }
                }
                if (slot == 16u) {
                    for (size_t i = 0; i < 16u; ++i) {
                        if (!rt->vfx_anchors[i].active) {
                            slot = i;
                            break;
                        }
                    }
                }
                if (slot == 16u) {
                    slot = rt->vfx_anchor_evict % 16u;
                    rt->vfx_anchor_evict = (uint32_t)((slot + 1u) % 16u);
                }
                snprintf(vp.tag, sizeof vp.tag, "sp_anchor_%u", (unsigned)slot);
                rt->vfx_anchors[slot] = (struct rvn_app_vfx_anchor){
                    .active = 1u,
                    .is_seat = (uint8_t)is_seat,
                    .attach_multiple = var->attach_multiple ? 1u : 0u,
                    .seat_or_idx = seat_or_idx,
                    .variant_idx = variant_idx,
                    .off_x = var->pos_x,
                    .off_y = var->pos_y,
                    .off_z = clamp_vfx_coord((int64_t)var->pos_z + var->height + 8)
                };
            }
        }
        if (var && var->duration_ticks > 0u)
            vp.max_ticks = var->duration_ticks > 300u ? 300u : var->duration_ticks;
        if (var && var->duration_ticks > 120u)
            vp.loop = 1u;
        if (sdef && (sdef->light_rgb[0] || sdef->light_rgb[1] || sdef->light_rgb[2])) {
            vp.has_light = 1u;
            vp.light_r = sdef->light_rgb[0];
            vp.light_g = sdef->light_rgb[1];
            vp.light_b = sdef->light_rgb[2];
            vp.light_intensity = sdef->light_intensity ? sdef->light_intensity : 180u;
            vp.light_radius = 240u;
            vp.light_mult = sdef->light_mult ? sdef->light_mult : 20u;
        }
        if (var && var->attach_multiple && vp.tag[0]) {
            int shin = strstr(var->attach_bone_a, "shin") != NULL;
            int offset = shin ? 8 : 10;
            int zoff = shin ? 10 : 36;
            unsigned first = 0;
            if (sscanf(vp.tag, "sp_anchor_%u", &first) == 1 && first < 16u) {
                rt->vfx_anchors[first].off_x = clamp_vfx_coord((int64_t)var->pos_x - offset);
                rt->vfx_anchors[first].off_z = clamp_vfx_coord((int64_t)var->pos_z + var->height + zoff);
                vp.x = clamp_vfx_coord((int64_t)anchor->x + rt->vfx_anchors[first].off_x);
                vp.z = clamp_vfx_coord((int64_t)anchor->z + rt->vfx_anchors[first].off_z);
                if (var->duration_ticks) vp.loop = 1u;
                rvn_app_runtime_queue_vfx(rt, &vp);
                size_t second = 16u;
                for (size_t i = 0; i < 16u; ++i)
                    if (!rt->vfx_anchors[i].active) { second = i; break; }
                if (second == 16u) second = (first + 1u) % 16u;
                rt->vfx_anchors[second] = rt->vfx_anchors[first];
                rt->vfx_anchors[second].off_x = clamp_vfx_coord((int64_t)var->pos_x + offset);
                vp.x = clamp_vfx_coord((int64_t)anchor->x + rt->vfx_anchors[second].off_x);
                snprintf(vp.tag, sizeof vp.tag, "sp_anchor_%u", (unsigned)second);
            }
        }
        rvn_app_runtime_queue_vfx(rt, &vp);
        if ((var && (strcasecmp(var->name, "Meteor Storm") == 0 || strcasecmp(var->name, "Priest Meteor Storm") == 0)) ||
            (sdef && strcasecmp(sdef->name, "Meteor Storm") == 0)) {
            static const int8_t offsets[6][2] = {{0, 0}, {45, 0}, {30, 52}, {-30, 52}, {-60, 0}, {0, -90}};
            struct rvn_vfx_spawn_params meteor = {0};
            snprintf(meteor.model_path, sizeof meteor.model_path, "Imagery/Magic/comet.I3D");
            meteor.max_ticks = 90u;
            meteor.scale_mul = meteor.frame_rate = 1.0f;
            for (unsigned k = 0; k < 6u; ++k) {
                meteor.x = clamp_vfx_coord((int64_t)tx + offsets[k][0]);
                meteor.y = clamp_vfx_coord((int64_t)ty + offsets[k][1]);
                meteor.z = clamp_vfx_coord((int64_t)caster->z + 100 + k * 24);
                rvn_app_runtime_queue_vfx(rt, &meteor);
            }
        }
        if (var && var->play_sfx[0])
            rvn_app_runtime_play_effect_wav(rt, var->play_sfx);
        rvn_app_runtime_play_sfx(rt, RVN_SFX_CAST);
        snprintf(rt->toast, sizeof rt->toast, "%s",
                 ev.flags & RVN_EPROC_SPELL_WEAVE ? "SPELL WEAVE PROC"
                 : (var && var->name[0]) ? var->name : "ARCANE SURGE CAST");
        rt->toast_ticks = 45;
        return 1;
    }

    return 0;
}

int rvn_app_runtime_handle_pointer(struct rvn_app_runtime *rt, int32_t x, int32_t y,
                                   enum rvn_dev_kind kind, int pressed)
{
    if (rt && intro_visible(rt) && pressed && (kind == RVN_DEV_MOUSE || kind == RVN_DEV_TOUCH)) {
        close_movie(rt);
        rt->runtime_digest = rvn_app_runtime_digest(rt);
        return 1;
    }
    if (!rvn_app_runtime_menu_blocks_gameplay(rt))
        return 0;
    enum rvn_screen_id before = rvn_screen_current(&rt->screen);
    int prev_save_mode = rt->screen.save_mode;
    uint64_t prev_tr = rt->screen.transitions;
    uint32_t clicked_slot = UINT32_MAX;
    if (before == RVN_SCREEN_LOAD_SAVE && pressed) {
        int64_t px = x, py = y;
        if (kind == RVN_DEV_TOUCH) {
            int32_t vw = rt->screen.viewport_w > 0 ? rt->screen.viewport_w : 640;
            int32_t vh = rt->screen.viewport_h > 0 ? rt->screen.viewport_h : 480;
            px = px < 0 ? 0 : (px > 32767 ? 32767 : px);
            py = py < 0 ? 0 : (py > 32767 ? 32767 : py);
            px = px * vw / 32768;
            py = py * vh / 32768;
        }
        struct rvn_screen_item items[4];
        uint32_t count = rvn_screen_items(&rt->screen, items, 4);
        for (uint32_t i = 0; i < count && i < 4u; ++i) {
            struct rvn_screen_rect r = items[i].rect;
            if (px >= r.x && px < (int64_t)r.x + r.w &&
                py >= r.y && py < (int64_t)r.y + r.h) {
                clicked_slot = i;
                break;
            }
        }
    }
    int handled = rvn_screen_handle_pointer(&rt->screen, x, y, kind, pressed);
    enum rvn_screen_id after = rvn_screen_current(&rt->screen);
    if (before == RVN_SCREEN_LOAD_SAVE && pressed &&
        rt->screen.transitions != prev_tr && clicked_slot < 4u) {
        rt->pending_save_op = prev_save_mode ? RVN_APP_SAVE_OP_SAVE : RVN_APP_SAVE_OP_LOAD;
        rt->pending_save_slot = rt->screen.selected_slot;
    }
    if (before != RVN_SCREEN_CREDITS && after == RVN_SCREEN_CREDITS &&
        rt->cfg.data_dir && *rt->cfg.data_dir)
        (void)rvn_app_runtime_play_movie(rt, "MIX_CREDITS.SMK");
    if (handled)
        sync_menu_settings(rt);
    return handled;
}

static int persist_hardcore_death(const struct rvn_app_runtime *rt, uint8_t seat,
                                  const struct rvn_endless_fallen_entry *entry)
{
    const char *dir = rt->cfg.save_dir;
    if (!dir || !*dir || (mkdir(dir, 0700) != 0 && errno != EEXIST))
        return 0;

    struct rvn_endless_session *session = malloc(sizeof *session);
    struct rvn_endless_char *party = malloc((RVN_ENDLESS_MAX_SEATS + 1u) * sizeof *party);
    int ok = 0;
    if (!session || !party)
        goto cleanup;

    struct rvn_endless_char *probe = &party[RVN_ENDLESS_MAX_SEATS];
    enum rvn_endless_err victim_err = rvn_endless_char_load(dir, rt->hero[seat].char_id, probe);
    if (victim_err == RVN_ENDLESS_OK && probe->hc_dead) {
        ok = 1;
        goto cleanup;
    }

    /* The ledger validates the active roster as it stood before the death. */
    uint8_t before_mask = rt->session.active_seat_mask | rt->pending_hc_death_mask;
    uint8_t after_mask = (uint8_t)(before_mask & ~(1u << seat));
    enum rvn_endless_err err = rvn_endless_session_load(dir, rt->session.session_id,
        &rt->session.manifest, session, NULL, 0);
    int create = err == RVN_ENDLESS_ERR_IO;
    if (!create && (err != RVN_ENDLESS_OK || session->active_seat_mask != before_mask ||
        memcmp(session->seat_char_ids, rt->session.seat_char_ids,
               sizeof session->seat_char_ids) != 0))
        goto cleanup;
    uint64_t world_seq = create ? 0 : session->world_claim_seq;
    *session = rt->session;
    session->active_seat_mask = before_mask;
    session->world_claim_seq = world_seq;

    party[0] = rt->hero[seat];
    party[0].hc_dead = 0;
    size_t count = 1;
    for (uint8_t k = 0; k < rt->cfg.coop_seats; ++k) {
        if (after_mask & (1u << k)) {
            party[count] = rt->hero[k];
            party[count].hc_dead = 0;
            ++count;
        }
    }
    if (rt->cfg.coop_seats > 1)
        session->players_n = (uint8_t)count;

    for (size_t i = 0; i < count; ++i) {
        struct rvn_endless_char *hero = &party[i];
        err = i == 0 ? victim_err : rvn_endless_char_load(dir, hero->char_id, probe);
        if (err == RVN_ENDLESS_OK) {
            hero->char_claim_seq = probe->char_claim_seq;
            hero->last_stash_tx_seq = probe->last_stash_tx_seq;
        } else if (err == RVN_ENDLESS_ERR_IO) {
            hero->char_claim_seq = 0;
            hero->last_stash_tx_seq = 0;
            err = rvn_endless_char_save(dir, hero);
        }
        if (err != RVN_ENDLESS_OK && err != RVN_ENDLESS_ERR_COMMITTED_RECOVERY)
            goto cleanup;
    }
    if (create) {
        err = rvn_endless_session_create(dir, session);
        if (err != RVN_ENDLESS_OK && err != RVN_ENDLESS_ERR_COMMITTED_RECOVERY)
            goto cleanup;
    }
    /* A standalone death entry takes its tier from the victim copy. */
    if (!after_mask)
        party[0].unlocked_tier = entry->ascension_tier;
    err = rvn_endless_hc_kill(dir, after_mask ? session : NULL,
        &party[0], party + 1, count - 1, 0, entry->death_tick, entry->cause);
    ok = err == RVN_ENDLESS_OK || err == RVN_ENDLESS_ERR_COMMITTED_RECOVERY;

cleanup:
    free(party);
    free(session);
    return ok;
}

static void retry_pending_hardcore_deaths(struct rvn_app_runtime *rt)
{
    if (!rt || !rt->endless_ready || !rt->cfg.endless_hardcore || !rt->pending_hc_death_mask)
        return;

    for (uint8_t s = 0; s < rt->cfg.coop_seats; ++s) {
        if ((rt->pending_hc_death_mask & (1u << s)) &&
            persist_hardcore_death(rt, s, &rt->pending_hc_entries[s]))
            rt->pending_hc_death_mask &= (uint8_t)~(1u << s);
    }
    if (rt->pending_hc_death_mask != 0) {
        snprintf(rt->toast, sizeof rt->toast, "HARDCORE SAVE ERROR");
        rt->toast_ticks = 90;
    }
}

int rvn_app_runtime_flush_pending_deaths(struct rvn_app_runtime *rt)
{
    if (!rt)
        return 0;
    retry_pending_hardcore_deaths(rt);
    return (rt->endless_ready && rt->cfg.endless_hardcore && rt->pending_hc_death_mask) ? -1 : 0;
}

static void process_hardcore_deaths(struct rvn_app_runtime *rt, uint64_t tick_index,
                                     const struct rvn_combatant *player)
{
    for (uint8_t s = 0; s < rt->cfg.coop_seats; ++s) {
        struct rvn_endless_char *hero = &rt->hero[s];
        if (!(rt->session.active_seat_mask & (1u << s)) || hero->hc_dead)
            continue;
        const struct rvn_combatant *actor = s == 0 ? player :
            (rt->coop_active ? &rt->coop_combatants[s] : NULL);
        if (!actor || (actor->hp > 0 && actor->state != RVN_COMBAT_DEAD))
            continue;

        hero->hc_dead = 1;
        rt->session.active_seat_mask &= (uint8_t)~(1u << s);
        if (rt->cfg.coop_seats > 1) {
            uint8_t alive_count = 0;
            for (uint8_t k = 0; k < rt->cfg.coop_seats; ++k)
                alive_count += (rt->session.active_seat_mask & (1u << k)) != 0;
            if (alive_count > 0) {
                rt->session.players_n = alive_count;
                rt->cfg.endless_players_n = alive_count;
                rt->screen.endless_players_idx = (uint8_t)(alive_count - 1u);
            }
        }
        if (rt->coop_active) {
            rt->coop.seats[s].alive = 0;
            rt->coop.seats[s].hp = 0;
        }

        struct rvn_endless_fallen_entry entry = {
            .char_id = hero->char_id,
            .death_tick = tick_index,
            .xp = hero->xp,
            .level = hero->level,
            .archetype = hero->archetype,
            .ascension_tier = rt->session.ascension_tier,
            .cause = "slain"
        };
        snprintf(entry.name, sizeof entry.name, "%s", hero->name);
        if (rt->fallen_sample_count == sizeof rt->fallen_sample / sizeof rt->fallen_sample[0]) {
            --rt->fallen_sample_count;
            memmove(rt->fallen_sample, rt->fallen_sample + 1,
                    rt->fallen_sample_count * sizeof rt->fallen_sample[0]);
        }
        rt->fallen_sample[rt->fallen_sample_count++] = entry;
        rt->pending_hc_entries[s] = entry;
        rt->pending_hc_death_mask |= (uint8_t)(1u << s);
        snprintf(rt->toast, sizeof rt->toast, "%s HAS FALLEN", hero->name);
        rt->toast_ticks = 90;

        if (!rt->session.active_seat_mask)
            rvn_screen_push(&rt->screen, RVN_SCREEN_ENDLESS_FALLEN);
    }
    retry_pending_hardcore_deaths(rt);
}

static void step_coop_combat(struct rvn_app_runtime *rt, uint8_t seat,
                             struct rvn_combatant *combatants, uint32_t combatant_count,
                             const struct rvn_char_catalog *chars, struct rvn_rng *rng)
{
    struct rvn_combatant *attacker = &rt->coop_combatants[seat];
    if (attacker->char_idx < 0 && combatants && combatant_count > 0) {
        attacker->char_idx = combatants[0].char_idx;
        attacker->is_player = 1;
    }
    if (attacker->state == RVN_COMBAT_WINDUP && combatants && combatant_count > 1) {
        struct rvn_combatant *target =
            nearest_enemy_from(chars, combatants, combatant_count, attacker, 192);
        struct rvn_combatant pair[2] = {
            *attacker, target ? *target : (struct rvn_combatant){.state = RVN_COMBAT_DEAD}
        };
        uint32_t before_hits = attacker->hits_landed;
        uint32_t before_blocked = target ? target->hits_blocked : 0;
        rvn_combat_step(pair, target ? 2u : 1u, NULL, chars, rng, 0);
        *attacker = pair[0];
        int landed = attacker->hits_landed > before_hits;
        if (target && (landed || pair[1].hits_blocked > before_blocked))
            *target = pair[1];
        if (rt->endless_ready && landed && target) {
            uint8_t combo = attacker->combo_step ? attacker->combo_step : 1u;
            int finisher = combo >= 3u;
            int32_t base_dmg = attacker->weapon_damage > 0 ? attacker->weapon_damage : 24;
            struct rvn_endless_proc_event ev;
            rvn_endless_combat_on_hit(1, &rt->seat_gear_mods[seat], attacker, target, combo,
                                      finisher, base_dmg, rng, &ev);
            rvn_endless_grant_xp(&rt->hero[seat], finisher ? 300u : 120u, NULL);
            ++rt->total_procs;
        }
    } else {
        rvn_combat_step(attacker, 1u, NULL, chars, rng, 0);
    }
    sync_coop_stats(&rt->coop.seats[seat], attacker);
}

static void queue_combat_impact_vfx(struct rvn_app_runtime *rt,
                                    const struct rvn_combatant *target,
                                    int is_block)
{
    if (!rt || !target)
        return;
    if (is_block) {
        struct rvn_vfx_spawn_params spk = {
            .x = target->x, .y = target->y, .z = clamp_vfx_coord((int64_t)target->z + 36),
            .scale_mul = 1.0f, .frame_rate = 1.0f, .max_ticks = 14u
        };
        snprintf(spk.model_path, sizeof spk.model_path, "%s", "Imagery/Misc/sparks.i3d");
        rvn_app_runtime_queue_vfx(rt, &spk);
        return;
    }
    struct rvn_vfx_spawn_params imp = {
        .x = target->x, .y = target->y, .z = clamp_vfx_coord((int64_t)target->z + 34),
        .scale_mul = 1.0f, .frame_rate = 1.0f, .max_ticks = 16u
    };
    snprintf(imp.model_path, sizeof imp.model_path, "%s", "Imagery/Misc/impact.I3D");
    rvn_app_runtime_queue_vfx(rt, &imp);
    struct rvn_vfx_spawn_params bld = {
        .x = target->x, .y = target->y, .z = clamp_vfx_coord((int64_t)target->z + 28),
        .scale_mul = 1.0f, .frame_rate = 1.0f, .max_ticks = 18u
    };
    snprintf(bld.model_path, sizeof bld.model_path, "%s", "Imagery/Misc/blood.i3d");
    rvn_app_runtime_queue_vfx(rt, &bld);
}

void rvn_app_runtime_step_combat(struct rvn_app_runtime *rt, uint64_t tick_index,
                                 struct rvn_combatant *combatants,
                                 uint32_t combatant_count,
                                 const struct rvn_combat_rules *rules,
                                 const struct rvn_char_catalog *chars,
                                 struct rvn_rng *rng)
{
    if (!combatants || combatant_count == 0)
        return;
    int32_t hp_snap[64];
    uint32_t blk_snap[64];
    uint32_t snap_n = combatant_count < 64u ? combatant_count : 64u;
    for (uint32_t i = 0; i < snap_n; ++i) {
        hp_snap[i] = combatants[i].hp;
        blk_snap[i] = combatants[i].hits_blocked;
    }
    if (!rt || !rt->coop_active || rt->cfg.coop_seats <= 1)
        goto fallback;

    uint32_t extra = rt->cfg.coop_seats - 1u;
    if (combatant_count > UINT32_MAX - extra || rt->cfg.coop_seats > RVN_ENDLESS_MAX_SEATS)
        goto fallback;

    uint32_t total = combatant_count + extra;
    if (rt->combat_scratch_cap < total) {
        if (SIZE_MAX / total < sizeof *rt->combat_scratch)
            goto fallback;
        struct rvn_combatant *grown = realloc(rt->combat_scratch, (size_t)total * sizeof *grown);
        if (!grown)
            goto fallback;
        rt->combat_scratch = grown;
        rt->combat_scratch_cap = total;
    }

    struct rvn_combatant *scratch = rt->combat_scratch;
    memcpy(scratch, combatants, (size_t)combatant_count * sizeof *scratch);
    uint32_t before_hits[RVN_ENDLESS_MAX_SEATS] = {0};
    int64_t damaged_idx[RVN_ENDLESS_MAX_SEATS];
    for (uint8_t s = 0; s < RVN_ENDLESS_MAX_SEATS; ++s)
        damaged_idx[s] = -1;

    for (uint8_t s = 1; s < rt->cfg.coop_seats; ++s) {
        sync_coop_combatant_pose(rt, s);
        struct rvn_combatant *actor = &rt->coop_combatants[s];
        actor->is_player = 1;
        if (actor->char_idx < 0)
            actor->char_idx = combatants[0].char_idx;
        before_hits[s] = actor->hits_landed;
        struct rvn_combatant *entry = &scratch[combatant_count + (s - 1u)];
        *entry = *actor;
        if (!rt->coop.seats[s].active ||
            (rt->endless_ready && rt->cfg.endless_hardcore && rt->hero[s].hc_dead)) {
            entry->hp = 0;
            entry->state = RVN_COMBAT_DEAD;
        }
    }

    rvn_combat_step(scratch, total, rules, chars, rng, 0);

    for (uint8_t s = 1; s < rt->cfg.coop_seats; ++s) {
        const struct rvn_combatant *actor = &scratch[combatant_count + (s - 1u)];
        if (!rt->coop.seats[s].active || actor->hp <= 0 || actor->state == RVN_COMBAT_DEAD ||
            (rt->endless_ready && rt->cfg.endless_hardcore && rt->hero[s].hc_dead))
            continue;

        double best = 0.0;
        for (uint32_t i = 1; i < combatant_count; ++i) {
            if (scratch[i].is_player || scratch[i].hp >= combatants[i].hp)
                continue;
            int64_t dx = (int64_t)scratch[i].x - actor->x;
            int64_t dy = (int64_t)scratch[i].y - actor->y;
            double distance = (double)dx * (double)dx + (double)dy * (double)dy;
            if (damaged_idx[s] < 0 || distance < best) {
                best = distance;
                damaged_idx[s] = (int64_t)i;
            }
        }
    }

    memcpy(combatants, scratch, (size_t)combatant_count * sizeof *combatants);
    for (uint8_t s = 1; s < rt->cfg.coop_seats; ++s) {
        if (!rt->coop.seats[s].active ||
            (rt->endless_ready && rt->cfg.endless_hardcore && rt->hero[s].hc_dead))
            continue;

        struct rvn_combatant *actor = &rt->coop_combatants[s];
        *actor = scratch[combatant_count + (s - 1u)];
        if (rt->endless_ready && actor->hits_landed > before_hits[s]) {
            uint32_t hits = actor->hits_landed - before_hits[s];
            if (hits > 8u)
                hits = 8u;
            struct rvn_combatant *target = damaged_idx[s] >= 0
                ? &combatants[damaged_idx[s]]
                : nearest_enemy_from(chars, combatants, combatant_count, actor, 192);
            if (target) {
                uint8_t combo = actor->combo_step ? actor->combo_step : 1u;
                int finisher = combo >= 3u;
                int32_t base_dmg = actor->weapon_damage > 0 ? actor->weapon_damage : 24;
                for (uint32_t i = 0; i < hits; ++i) {
                    struct rvn_endless_proc_event ev;
                    rvn_endless_combat_on_hit(1, &rt->seat_gear_mods[s], actor, target, combo,
                                              finisher, base_dmg, rng, &ev);
                }
                rvn_endless_grant_xp(&rt->hero[s], (uint64_t)hits * (finisher ? 300u : 120u), NULL);
                rt->total_procs += hits;
            }
        }
        sync_coop_stats(&rt->coop.seats[s], actor);
    }
    rt->last_combat_step_tick = tick_index;
    for (uint32_t i = 0; rt && i < snap_n; ++i) {
        if (combatants[i].hp < hp_snap[i])
            queue_combat_impact_vfx(rt, &combatants[i], 0);
        else if (combatants[i].hits_blocked > blk_snap[i])
            queue_combat_impact_vfx(rt, &combatants[i], 1);
    }
    return;

fallback:
    rvn_combat_step(combatants, combatant_count, rules, chars, rng, 0);
    for (uint32_t i = 0; rt && i < snap_n; ++i) {
        if (combatants[i].hp < hp_snap[i])
            queue_combat_impact_vfx(rt, &combatants[i], 0);
        else if (combatants[i].hits_blocked > blk_snap[i])
            queue_combat_impact_vfx(rt, &combatants[i], 1);
    }
}

static int32_t resolve_pending_target_idx(const struct rvn_app_pending_spell *ps,
                                          const struct rvn_combatant *combatants,
                                          uint32_t combatant_count)
{
    if (!ps->has_target_identity) return -1;
    if (!combatants || combatant_count <= 1u) return 0;
    if (ps->target_world_entity != 0u) {
        for (uint32_t i = 1u; i < combatant_count; ++i) {
            const struct rvn_combatant *c = &combatants[i];
            if (c->world_entity == ps->target_world_entity &&
                c->char_idx == ps->target_char_idx &&
                strcmp(c->name, ps->target_name) == 0 &&
                !c->is_player && c->hp > 0 && c->state != RVN_COMBAT_DEAD)
                return (int32_t)i;
        }
        return 0;
    }
    if (ps->target_idx >= 1 && (uint32_t)ps->target_idx < combatant_count) {
        const struct rvn_combatant *c = &combatants[ps->target_idx];
        if (c->world_entity == 0u &&
            c->char_idx == ps->target_char_idx &&
            strcmp(c->name, ps->target_name) == 0 &&
            !c->is_player && c->hp > 0 && c->state != RVN_COMBAT_DEAD)
            return ps->target_idx;
    }
    return 0;
}

static void reap_inactive_music(struct rvn_app_runtime *rt)
{
    const uint8_t other = (uint8_t)(rt->music_active_slot ^ 1u);
    if (!rt->music_slot_open[other])
        return;
    rvn_audio_device_lock(rt->audio_dev);
    const int fading = rvn_audio_mixer_music_fading(&rt->audio);
    const struct rvn_audio_stream *from = rt->audio.music_fade_from;
    const struct rvn_audio_stream *cur = rt->audio.music;
    rvn_audio_device_unlock(rt->audio_dev);
    if ((fading && from == &rt->music_streams[other]) || cur == &rt->music_streams[other])
        return;
    rvn_audio_stream_close(&rt->music_streams[other]);
    rt->music_slot_open[other] = 0u;
}

void rvn_app_runtime_tick(struct rvn_app_runtime *rt, uint64_t tick_index,
                          const struct rvn_walkmap *wm_opt,
                          struct rvn_combatant *combatants, uint32_t combatant_count,
                          const struct rvn_char_catalog *chars_opt,
                          struct rvn_nav_actor *nav_opt, struct rvn_rng *rng)
{
    if (!rt)
        return;
    reap_inactive_music(rt);
    if (chars_opt)
        rt->char_catalog = chars_opt;
    retry_pending_hardcore_deaths(rt);
    if (intro_visible(rt)) {
        tick_movie(rt);
        rt->runtime_digest = rvn_app_runtime_digest(rt);
        return;
    }
    if (rvn_app_runtime_menu_blocks_gameplay(rt)) {
        rt->runtime_digest = rvn_app_runtime_digest(rt);
        return;
    }

    if (rt->toast_ticks)
        --rt->toast_ticks;
    for (uint8_t s = 0; s < RVN_ENDLESS_MAX_SEATS; ++s)
        if (rt->seat_spell_cooldown[s])
            --rt->seat_spell_cooldown[s];
    if (rt->campaign && rt->campaign->sheet.spell_cooldown)
        --rt->campaign->sheet.spell_cooldown;
    for (uint32_t i = 0; i < RVN_APP_MAX_PENDING_SPELLS; ++i) {
        struct rvn_app_pending_spell *ps = &rt->pending_spells[i];
        if (!ps->active) continue;
        int32_t resolved = -1;
        if (ps->has_target_identity) {
            resolved = resolve_pending_target_idx(ps, combatants, combatant_count);
            if (resolved <= 0) {
                ps->active = 0u;
                continue;
            }
            ps->target_idx = resolved;
        }
        if (ps->delay_ticks > 1u) { --ps->delay_ticks; continue; }
        struct rvn_combatant *caster = ps->seat == 0 ?
            (combatants && combatant_count ? &combatants[0] : NULL) :
            (ps->seat < RVN_ENDLESS_MAX_SEATS ? &rt->coop_combatants[ps->seat] : NULL);
        if (!caster || caster->hp <= 0 || caster->state == RVN_COMBAT_DEAD) {
            ps->active = 0u;
            continue;
        }
        apply_spell_aoe_pulse(rt, ps->seat, caster,
                              ps->seat == 0 && rt->campaign ? &rt->campaign->sheet : NULL,
                              rt->char_catalog && rt->char_catalog->chars ? rt->char_catalog :
                                  (rt->campaign ? &rt->campaign->chars : NULL),
                              combatants, combatant_count, NULL, ps->variant_idx, ps->tx, ps->ty,
                              ps->radius, ps->max_hits, resolved, ps->bonus_damage, rng);
        sync_combatant_hp(rt, combatants, combatant_count);
        --ps->remaining_pulses;
        if (ps->remaining_pulses == 0u) ps->active = 0u;
        else ps->delay_ticks = ps->interval_ticks > 0u ? ps->interval_ticks : 1u;
    }
    struct rvn_combatant *player = combatants && combatant_count ? &combatants[0] : NULL;
    if (!player)
        rt->last_player_hits_landed = 0;
    else if (!rt->endless_ready || player->hits_landed < rt->last_player_hits_landed)
        rt->last_player_hits_landed = player->hits_landed;

    if (rt->endless_ready && player && player->hits_landed > rt->last_player_hits_landed) {
        uint32_t hits = player->hits_landed - rt->last_player_hits_landed;
        if (hits > 8u)
            hits = 8u;
        rt->last_player_hits_landed = player->hits_landed;

        struct rvn_combatant *target = melee_hit_target(rt, combatants, combatant_count);
        if (target) {
            uint8_t combo = player->combo_step ? player->combo_step : 1u;
            uint8_t finisher = combo >= 3u;
            int32_t base_dmg = player->weapon_damage > 0 ? player->weapon_damage : 24;
            uint32_t flags = 0;
            for (uint32_t i = 0; i < hits; ++i) {
                struct rvn_endless_proc_event ev;
                rvn_endless_combat_on_hit(1, &rt->seat_gear_mods[0], player, target, combo,
                                          finisher, base_dmg, rng, &ev);
                flags |= ev.flags;
            }
            rt->total_procs += hits;
            rvn_endless_grant_xp(&rt->hero[0], (uint64_t)hits * (finisher ? 300u : 120u), NULL);
            snprintf(rt->toast, sizeof rt->toast, "%s", flags & RVN_EPROC_COMBO3_SPELL
                     ? "COMBO SPELL PROC" : finisher ? "FINISHER STRIKE" : "ENDLESS STRIKE");
            rt->toast_ticks = 36;
        }
    }
    if (rt->coop_active && nav_opt && wm_opt) {
        struct rvn_coop_seat *leader = &rt->coop.seats[0];
        if (nav_opt->level == leader->nav.level) {
            int32_t dx = clamp_coord((int64_t)nav_opt->walker.x - leader->nav.walker.x);
            int32_t dy = clamp_coord((int64_t)nav_opt->walker.y - leader->nav.walker.y);
            if (dx || dy)
                (void)rvn_coop_world_displace(&rt->coop, wm_opt, 0, dx, dy);
            leader->nav.facing = nav_opt->facing;
            leader->nav.moving = nav_opt->moving;
            leader->nav.anim_tick = nav_opt->anim_tick;
            nav_opt->walker = leader->nav.walker;
        } else {
            leader->nav = *nav_opt;
        }
        if (player)
            sync_coop_stats(leader, player);

        static const int32_t flank[][2] = {{-64, -32}, {64, -32}, {0, -76}};
        for (uint8_t s = 1; s < rt->cfg.coop_seats; ++s) {
            if (!rt->coop.seats[s].alive ||
                (rt->endless_ready && rt->cfg.endless_hardcore && rt->hero[s].hc_dead))
                continue;
            struct rvn_nav_actor *nav = &rt->coop.seats[s].nav;
            if (rt->coop_combatants[s].paralyze_ticks > 0) {
                nav->moving = 0u;
                continue;
            }
            int32_t mx = rt->seat_move_x[s];
            int32_t my = rt->seat_move_y[s];
            int controlled = mx != 0 || my != 0;
            int clear_formation_goal = 0;
            int32_t speed = 5;
            if (!controlled) {
                const uint32_t idx = (s - 1u) % 3u;
                const int32_t gx = offset_coord(nav_opt->walker.x, flank[idx][0]);
                const int32_t gy = offset_coord(nav_opt->walker.y, flank[idx][1]);
                const uint64_t dx = (uint64_t)llabs((int64_t)nav->walker.x - gx);
                const uint64_t dy = (uint64_t)llabs((int64_t)nav->walker.y - gy);
                const uint64_t d2 = dx * dx + dy * dy;
                /* A carry in the sum also means well outside the slot radius. */
                if (d2 < dx * dx || d2 > 24u * 24u) {
                    if (!nav->has_goal && rvn_nav_set_goal(nav, gx, gy) == 0)
                        clear_formation_goal = 1;
                    speed = (d2 < dx * dx || d2 > 96u * 96u) ? 6 : 5;
                } else if (!nav->has_goal) {
                    mx = my = speed = 0;
                    /* The co-op zero-speed path preserves nav animation state. */
                    nav->moving = 0u;
                    nav->anim_tick = 0u;
                }
            }
            rvn_coop_world_step_seat(&rt->coop, wm_opt, s, mx, my, speed);
            if (clear_formation_goal)
                rvn_nav_clear_goal(nav);
        }
        rvn_coop_world_policy(&rt->coop);
        (void)rvn_coop_world_solve_camera(&rt->coop);
    }
    if (rt->coop_active) {
        const struct rvn_char_catalog *chars = rt->char_catalog && rt->char_catalog->chars
            ? rt->char_catalog : (rt->campaign ? &rt->campaign->chars : NULL);
        for (uint8_t s = 1; s < rt->cfg.coop_seats; ++s) {
            sync_coop_combatant_pose(rt, s);
            if (rt->last_combat_step_tick != tick_index && rt->coop.seats[s].active &&
                !(rt->endless_ready && rt->cfg.endless_hardcore && rt->hero[s].hc_dead))
                step_coop_combat(rt, s, combatants, combatant_count, chars, rng);
        }
    }

    if (combatants && nav_opt) {
        const struct rvn_ai_target leader_target = {
            .x = nav_opt->walker.x,
            .y = nav_opt->walker.y,
            .z = nav_opt->walker.z,
            .has_los = 1,
            .is_alive = player && player->hp > 0
        };
        for (uint32_t i = 0; i < rt->tracked_npc_count; ++i) {
            uint32_t idx = rt->npc_combatant_idx[i];
            if (idx < combatant_count && combatants[idx].hp > 0) {
                struct rvn_ai_target target = leader_target;
                if (rt->coop_active) {
                    target.is_alive = 0;
                    double best = 0.0;
                    for (uint8_t s = 0; s < rt->cfg.coop_seats; ++s) {
                        if (rt->endless_ready && rt->cfg.endless_hardcore && rt->hero[s].hc_dead)
                            continue;
                        const struct rvn_coop_seat *seat = &rt->coop.seats[s];
                        if (s > 0 && (!seat->active || !seat->alive))
                            continue;
                        const struct rvn_combatant *actor = s == 0 ? player : &rt->coop_combatants[s];
                        if (!actor || actor->hp <= 0 || actor->state == RVN_COMBAT_DEAD)
                            continue;

                        const struct rvn_walker *walker = s == 0 ? &nav_opt->walker : &seat->nav.walker;
                        int64_t dx = (int64_t)walker->x - combatants[idx].x;
                        int64_t dy = (int64_t)walker->y - combatants[idx].y;
                        double distance = (double)dx * (double)dx + (double)dy * (double)dy;
                        if (!target.is_alive || distance < best) {
                            best = distance;
                            target.x = walker->x;
                            target.y = walker->y;
                            target.z = walker->z;
                            target.is_alive = 1;
                        }
                    }
                }
                struct rvn_ai_decision dec;
                rvn_ai_step(&rt->ai_agents[i], &target, rng, &dec);
            }
        }
    }
    if (rt->endless_ready) {
        rt->session.sim_tick = tick_index;
        if (tick_index % 90u == 0)
            rvn_endless_compute_surge(&rt->session, 90, rt->hero, RVN_ENDLESS_MAX_SEATS, NULL);
    }
    if (rt->endless_ready && rt->cfg.endless_hardcore)
        process_hardcore_deaths(rt, tick_index, player);
    sync_combatant_hp(rt, combatants, combatant_count);
    rt->runtime_digest = rvn_app_runtime_digest(rt);
}

void rvn_app_runtime_apply_overlays(const struct rvn_app_runtime *rt,
                                    struct rvn_world_sprite *sprites, uint32_t sprite_count,
                                    const struct rvn_combatant *combatants,
                                    uint32_t combatant_count)
{
    if (!rt || !rt->endless_ready || !sprites || !combatants)
        return;
    for (uint32_t i = 0; i < rt->tracked_npc_count; ++i) {
        uint32_t idx = rt->npc_combatant_idx[i];
        if (idx >= combatant_count || combatants[idx].hp <= 0)
            continue;
        const struct rvn_combatant *npc = &combatants[idx];
        for (uint32_t s = 0; s < sprite_count; ++s) {
            if (llabs((int64_t)sprites[s].x - npc->x) <= 24 &&
                llabs((int64_t)sprites[s].y - npc->y) <= 24 &&
                llabs((int64_t)sprites[s].z - npc->z) <= 64)
                rvn_endless_apply_rarity_overlay((enum rvn_endless_rarity)rt->npc_rarity[i],
                                                 &sprites[s]);
        }
    }
}

void rvn_app_runtime_draw_ui(const struct rvn_app_runtime *rt, struct rvn_frame *fb,
                             const struct rvn_ui_font *font_opt, uint32_t vw, uint32_t vh)
{
    if (!rt || !fb || !fb->px)
        return;
    if (vw > fb->w)
        vw = fb->w;
    if (vh > fb->h)
        vh = fb->h;
    if (!vw || !vh || vw > INT32_MAX || vh > INT32_MAX)
        return;

    if (intro_visible(rt)) {
        for (uint32_t y = 0; y < vh; ++y) {
            size_t sy = (uint64_t)y * rt->movie_h / vh;
            const uint8_t *src = rt->movie_rgba + sy * rt->movie_w * 4u;
            uint8_t *dst = fb->px + (size_t)y * fb->w * 4u;
            for (uint32_t x = 0; x < vw; ++x) {
                size_t sx = (uint64_t)x * rt->movie_w / vw;
                memcpy(dst + (size_t)x * 4u, src + sx * 4u, 4u);
            }
        }
        return;
    }

    if (!rvn_screen_is_gameplay_ctx(&rt->screen)) {
        if (rvn_screen_current(&rt->screen) == RVN_SCREEN_LOADING &&
            rvn_hud_art_has_loading(rt->hud_art)) {
            rvn_hud_art_draw_loading(rt->hud_art, fb, 100u, font_opt, "Loading...");
        } else if (rvn_screen_current(&rt->screen) == RVN_SCREEN_MAIN_MENU &&
            rvn_hud_art_has_menu(rt->hud_art)) {
            (void)rvn_hud_art_draw_menu(rt->hud_art, fb, &rt->screen, font_opt);
        } else if (rvn_hud_art_has_menu(rt->hud_art)) {
            (void)rvn_hud_art_draw_screen(rt->hud_art, fb, &rt->screen, font_opt);
        } else {
            rvn_ui_draw_rect(fb, 0, 0, (int32_t)vw, (int32_t)vh, 8, 10, 14, 210);
            rvn_screen_draw(&rt->screen, fb, font_opt);
        }
        return;
    }

    if (rvn_hud_art_has_hud(rt->hud_art))
        return;

    if (rt->coop_active && font_opt)
        rvn_ui_draw_coop_hud(fb, font_opt, &rt->coop);
    if (rt->endless_ready && font_opt) {
        static const char *const tiers[] = {"Normal", "Nightmare", "Hell"};
        unsigned tier = rt->session.ascension_tier;
        const char *area = rvn_endless_surge_area_name(rt->session.surge_area_idx);
        int32_t x = vw >= 270u ? (int32_t)vw - 270 : 0;
        char status[96];
        snprintf(status, sizeof status, "%s  %s +%d Lv",
                 tiers[tier < 3u ? tier : 0u], area ? area : "Surge",
                 (int)rt->session.surge_bonus_lvl);
        rvn_ui_draw_rect(fb, x, 8, 262, 34, 16, 20, 32, 224);
        rvn_ui_draw_text(fb, font_opt, x + 8, 10, 236, 222, 174, status);
        snprintf(status, sizeof status, "/p%u  Lv %u",
                 (unsigned)rt->session.players_n, (unsigned)rt->hero[0].level);
        rvn_ui_draw_text(fb, font_opt, x + 8, 25, 218, 227, 248, status);
        if (rt->toast_ticks) {
            uint32_t width = 0;
            rvn_ui_measure_text(font_opt, rt->toast, &width, NULL);
            rvn_ui_draw_rect(fb, x, 46, (int32_t)(width < 246u ? width + 16u : 262u),
                             22, 46, 31, 76, 232);
            rvn_ui_draw_text(fb, font_opt, x + 8, 49, 255, 227, 152, rt->toast);
        }
    }
}

static char *save_path_suffix(const char *path, const char *suffix)
{
    size_t len = strlen(path), suffix_size = strlen(suffix) + 1u;
    if (len > SIZE_MAX - suffix_size)
        return NULL;
    char *result = malloc(len + suffix_size);
    if (result) {
        memcpy(result, path, len);
        memcpy(result + len, suffix, suffix_size);
    }
    return result;
}

static char *parent_dir_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    if (!slash)
        return strdup(".");
    if (slash == path)
        return strdup("/");
    size_t len = (size_t)(slash - path);
    char *dir = malloc(len + 1);
    if (dir) {
        memcpy(dir, path, len);
        dir[len] = '\0';
    }
    return dir;
}

static int lock_slot_dir(const char *path)
{
    char *dir = parent_dir_of(path);
    if (!dir)
        return -1;
    int fd = open(dir, O_RDONLY | O_DIRECTORY);
    free(dir);
    if (fd < 0)
        return -1;

    int locked;
    do {
        locked = flock(fd, LOCK_EX);
    } while (locked < 0 && errno == EINTR);
    if (locked < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static const char *basename_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int valid_slot_base(const char *name)
{
    return *name && strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

static int same_locked_dir(int slot_lock, const char *dir)
{
    struct stat lock_st, dir_st;
    int fd = open(dir, O_RDONLY | O_DIRECTORY);
    if (fd < 0)
        return 0;
    int same = fstat(slot_lock, &lock_st) == 0 && fstat(fd, &dir_st) == 0 &&
        lock_st.st_dev == dir_st.st_dev && lock_st.st_ino == dir_st.st_ino;
    close(fd);
    return same;
}

static int sync_and_close(int fd)
{
    int ok = fsync(fd) == 0;
    if (close(fd) != 0)
        ok = 0;
    return ok;
}

static int write_all_fd(int fd, const uint8_t *buf, size_t len)
{
    while (len) {
        size_t chunk = len > (size_t)SSIZE_MAX ? (size_t)SSIZE_MAX : len;
        ssize_t written = write(fd, buf, chunk);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return 0;
        buf += written;
        len -= (size_t)written;
    }
    return 1;
}

enum {
    ENDLESS_SLOT_IDS_OFFSET = 4 + sizeof(uint64_t),
    ENDLESS_SLOT_DIGEST_OFFSET = ENDLESS_SLOT_IDS_OFFSET +
                                 RVN_ENDLESS_MAX_SEATS * sizeof(uint64_t),
    ENDLESS_SLOT_SIZE = ENDLESS_SLOT_DIGEST_OFFSET + sizeof(uint64_t)
};

static uint64_t endless_slot_digest(const uint8_t *record)
{
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_bytes(&hash, record, ENDLESS_SLOT_DIGEST_OFFSET);
    return rvn_hash_digest(&hash);
}

static int write_endless_slot_ids(const char *sidecar_dir, uint64_t session_id,
                                  const struct rvn_endless_char *heroes)
{
    uint8_t record[ENDLESS_SLOT_SIZE];
    memcpy(record, "RVNE", 4);
    memcpy(record + 4, &session_id, sizeof session_id);
    for (uint32_t s = 0; s < RVN_ENDLESS_MAX_SEATS; ++s)
        memcpy(record + ENDLESS_SLOT_IDS_OFFSET + s * sizeof(uint64_t),
               &heroes[s].char_id, sizeof(uint64_t));
    uint64_t digest = endless_slot_digest(record);
    memcpy(record + ENDLESS_SLOT_DIGEST_OFFSET, &digest, sizeof digest);

    char *id_path = save_path_suffix(sidecar_dir, "/slot.id");
    if (!id_path)
        return 0;
    int fd = -1;
    if (unlink(id_path) == 0 || errno == ENOENT)
        fd = open(id_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    free(id_path);
    if (fd == -1)
        return 0;
    int ok = write_all_fd(fd, record, sizeof record) && fsync(fd) == 0;
    if (close(fd) != 0)
        ok = 0;
    return ok;
}

/* Returns 0 for a legacy slot, 1 for valid IDs, or -1 on error. */
static int read_endless_slot_ids_at(int parent_fd, const char *name, uint64_t *out_session_id,
                                   uint64_t out_char_ids[RVN_ENDLESS_MAX_SEATS])
{
    int dir_fd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (dir_fd == -1)
        return -1;
    int fd = openat(dir_fd, "slot.id", O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    int missing = fd == -1 && errno == ENOENT;
    close(dir_fd);
    if (fd == -1)
        return missing ? 0 : -1;
    FILE *file = fdopen(fd, "rb");
    if (!file) {
        close(fd);
        return -1;
    }

    uint8_t record[ENDLESS_SLOT_SIZE];
    struct stat status;
    int ok = fstat(fd, &status) == 0 && S_ISREG(status.st_mode) &&
        status.st_size == ENDLESS_SLOT_SIZE &&
        fread(record, 1, sizeof record, file) == sizeof record &&
        fgetc(file) == EOF && !ferror(file) && memcmp(record, "RVNE", 4) == 0;
    if (fclose(file) != 0)
        ok = 0;
    if (!ok)
        return -1;
    uint64_t digest;
    memcpy(&digest, record + ENDLESS_SLOT_DIGEST_OFFSET, sizeof digest);
    if (digest != endless_slot_digest(record))
        return -1;
    memcpy(out_session_id, record + 4, sizeof *out_session_id);
    memcpy(out_char_ids, record + ENDLESS_SLOT_IDS_OFFSET,
           RVN_ENDLESS_MAX_SEATS * sizeof *out_char_ids);
    return 1;
}

static int save_endless_dir(const struct rvn_app_runtime *rt, const char *sidecar_dir,
                            struct rvn_endless_session *out_ses,
                            struct rvn_endless_char *out_heroes)
{
    struct rvn_endless_session *next_ses = malloc(sizeof *next_ses);
    struct rvn_endless_char *next_heroes = malloc(sizeof rt->hero);
    int ok = next_ses && next_heroes;
    int present = ok && rvn_endless_session_load(sidecar_dir, rt->session.session_id,
        &rt->session.manifest, next_ses, NULL, 0) == RVN_ENDLESS_OK;
    if (ok) {
        uint64_t world_seq = present ? next_ses->world_claim_seq : 0;
        *next_ses = rt->session;
        next_ses->world_claim_seq = world_seq;
        memcpy(next_heroes, rt->hero, sizeof rt->hero);
    }

    int disk_was_dead[RVN_ENDLESS_MAX_SEATS] = {0};
    if (present) {
        struct rvn_endless_char *touched = malloc(sizeof rt->hero);
        ok = touched != NULL;
        size_t n = 0;
        for (uint32_t s = 0; ok && s < RVN_ENDLESS_MAX_SEATS; ++s) {
            struct rvn_endless_char *disk_hero = &touched[n];
            ok = rvn_endless_char_load(sidecar_dir, next_heroes[s].char_id,
                disk_hero) == RVN_ENDLESS_OK;
            if (ok) {
                disk_was_dead[s] = disk_hero->hc_dead != 0;
                next_heroes[s].char_claim_seq = disk_hero->char_claim_seq;
                next_heroes[s].last_stash_tx_seq = disk_hero->last_stash_tx_seq;
                if (next_ses->active_seat_mask & (1u << s))
                    touched[n++] = next_heroes[s];
            }
        }
        if (ok) {
            ok = rvn_endless_session_commit_claim(sidecar_dir, next_ses,
                touched, n) == RVN_ENDLESS_OK;
            if (ok) {
                n = 0;
                for (uint32_t s = 0; s < RVN_ENDLESS_MAX_SEATS; ++s)
                    if (next_ses->active_seat_mask & (1u << s))
                        next_heroes[s] = touched[n++];
            }
        }
        free(touched);
    }
    for (uint32_t s = 0; ok && s < RVN_ENDLESS_MAX_SEATS; ++s) {
        if (!present) {
            next_heroes[s].char_claim_seq = 0;
            next_heroes[s].last_stash_tx_seq = 0;
        }
        if (!present || (!(next_ses->active_seat_mask & (1u << s)) && !disk_was_dead[s]))
            ok = rvn_endless_char_save(sidecar_dir, &next_heroes[s]) == RVN_ENDLESS_OK;
    }
    if (ok && !present)
        ok = rvn_endless_session_create(sidecar_dir, next_ses) == RVN_ENDLESS_OK;
    if (ok)
        ok = write_endless_slot_ids(sidecar_dir, next_ses->session_id, next_heroes);
    if (ok) {
        *out_ses = *next_ses;
        memcpy(out_heroes, next_heroes, sizeof rt->hero);
    }
    free(next_heroes);
    free(next_ses);
    return ok;
}

static int remove_tree(int parent_fd, const char *path)
{
    struct stat status;
    if ((parent_fd == AT_FDCWD ? lstat(path, &status) :
         fstatat(parent_fd, path, &status, AT_SYMLINK_NOFOLLOW)) != 0)
        return errno == ENOENT;
    if (!S_ISDIR(status.st_mode))
        return unlinkat(parent_fd, path, 0) == 0 || errno == ENOENT;
    int fd = openat(parent_fd, path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd == -1)
        return 0;
    DIR *dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        return 0;
    }
    int ok = 1;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno != 0)
                ok = 0;
            break;
        }
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
            if (!remove_tree(fd, entry->d_name))
                ok = 0;
    }
    if (closedir(dir) != 0)
        ok = 0;
    if (unlinkat(parent_fd, path, AT_REMOVEDIR) != 0 && errno != ENOENT)
        ok = 0;
    return ok;
}

enum { SIDECAR_COPY_BUFFER_SIZE = 4096, SIDECAR_COPY_MAX_DEPTH = 8 };

static int sync_tree(int parent_fd, const char *name, int depth)
{
    if (depth > SIDECAR_COPY_MAX_DEPTH)
        return 0;
    int fd = openat(parent_fd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd == -1)
        return 0;
    struct stat status;
    if (fstat(fd, &status) == 0) {
        if (S_ISREG(status.st_mode))
            return sync_and_close(fd);
        if (S_ISDIR(status.st_mode) && depth < SIDECAR_COPY_MAX_DEPTH) {
            DIR *dir = fdopendir(fd);
            if (dir) {
                int ok = 1;
                while (ok) {
                    errno = 0;
                    struct dirent *entry = readdir(dir);
                    if (!entry) {
                        ok = errno == 0;
                        break;
                    }
                    if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
                        ok = sync_tree(dirfd(dir), entry->d_name, depth + 1);
                }
                ok = ok && fsync(dirfd(dir)) == 0;
                if (closedir(dir) != 0)
                    ok = 0;
                return ok;
            }
        }
    }
    close(fd);
    return 0;
}

static int copy_sidecar_file(int src_fd, int dst_fd, const char *name, uint8_t *buf)
{
    int in = openat(src_fd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (in == -1)
        return 0;
    struct stat status;
    int out = -1;
    if (fstat(in, &status) == 0 && S_ISREG(status.st_mode))
        out = openat(dst_fd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);

    int ok = out != -1;
    while (ok) {
        ssize_t size = read(in, buf, SIDECAR_COPY_BUFFER_SIZE);
        if (size == 0)
            break;
        if (size < 0 && errno == EINTR)
            continue;
        ok = size > 0 && write_all_fd(out, buf, (size_t)size);
    }
    if (out != -1 && close(out) != 0)
        ok = 0;
    if (close(in) != 0)
        ok = 0;
    return ok;
}

static int copy_sidecar_dir(int src_parent, const char *src, int dst_parent,
                             const char *dst, uint8_t *buf, unsigned depth)
{
    if (depth > SIDECAR_COPY_MAX_DEPTH)
        return 0;
    const int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW;
    int src_fd = openat(src_parent, src, flags);
    if (src_fd == -1)
        return 0;
    DIR *dir = fdopendir(src_fd);
    if (!dir) {
        close(src_fd);
        return 0;
    }
    int dst_fd = openat(dst_parent, dst, flags);
    int ok = dst_fd != -1;
    while (ok) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            ok = errno == 0;
            break;
        }
        const char *name = entry->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        struct stat status;
        if (fstatat(src_fd, name, &status, AT_SYMLINK_NOFOLLOW) != 0)
            ok = 0;
        else if (S_ISDIR(status.st_mode))
            ok = depth < SIDECAR_COPY_MAX_DEPTH && mkdirat(dst_fd, name, 0700) == 0 &&
                copy_sidecar_dir(src_fd, name, dst_fd, name, buf, depth + 1);
        else
            ok = S_ISREG(status.st_mode) && copy_sidecar_file(src_fd, dst_fd, name, buf);
    }
    if (dst_fd != -1 && close(dst_fd) != 0)
        ok = 0;
    if (closedir(dir) != 0)
        ok = 0;
    return ok;
}

static int copy_dir_contents_at(int src_parent_fd, const char *src_name,
                                 int dst_parent_fd, const char *dst_name)
{
    uint8_t *buf = malloc(SIDECAR_COPY_BUFFER_SIZE);
    int ok = buf && copy_sidecar_dir(src_parent_fd, src_name, dst_parent_fd, dst_name, buf, 0);
    free(buf);
    return ok;
}

static int roster_bytes(FILE *file, struct rvn_hash *hash, void *out,
                        const void *in, size_t size)
{
    if (out ? fread(out, 1, size, file) != size : fwrite(in, 1, size, file) != size)
        return 0;
    rvn_hash_bytes(hash, out ? out : in, size);
    return 1;
}

static int write_roster(int fd, const struct rvn_combatant *actors,
                        uint32_t count, const struct rvn_app_runtime *rt)
{
    if (!count || SIZE_MAX / count < sizeof *actors) {
        close(fd);
        return 0;
    }
    FILE *file = fdopen(fd, "wb");
    if (!file) {
        close(fd);
        return 0;
    }
    uint32_t counts[] = {count, rt->coop_active ? rt->cfg.coop_seats : 0u};
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    int ok = roster_bytes(file, &hash, NULL, "RVNR", 4) &&
        roster_bytes(file, &hash, NULL, counts, sizeof counts) &&
        roster_bytes(file, &hash, NULL, actors, (size_t)count * sizeof *actors) &&
        roster_bytes(file, &hash, NULL, rt->coop_combatants,
                     counts[1] * sizeof *rt->coop_combatants);
    uint64_t digest = rvn_hash_digest(&hash);
    if (ok)
        ok = fwrite(&digest, sizeof digest, 1, file) == 1 &&
            fflush(file) == 0 && fsync(fileno(file)) == 0;
    if (fclose(file) != 0)
        ok = 0;
    return ok;
}

static int valid_roster_actor(const struct rvn_combatant *actor)
{
    return (unsigned)actor->state - RVN_COMBAT_IDLE <= RVN_COMBAT_DEAD - RVN_COMBAT_IDLE &&
        (unsigned)actor->facing <= RVN_FACE_NW;
}

/* Returns 0 for an older save without a roster, 1 for a roster, or -1 on error. */
static int read_roster_at(int dir_fd, const char *roster_name, struct rvn_combatant **actors,
                       uint32_t *count, struct rvn_combatant *coop)
{
    int fd = openat(dir_fd, roster_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd == -1)
        return errno == ENOENT ? 0 : -1;
    FILE *file = fdopen(fd, "rb");
    if (!file) {
        close(fd);
        return -1;
    }
    char magic[4];
    uint32_t counts[2];
    uint64_t digest;
    struct stat status;
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    int ok = fstat(fileno(file), &status) == 0 && S_ISREG(status.st_mode) &&
        roster_bytes(file, &hash, magic, NULL, sizeof magic) &&
        memcmp(magic, "RVNR", sizeof magic) == 0 &&
        roster_bytes(file, &hash, counts, NULL, sizeof counts) &&
        counts[0] && counts[1] <= RVN_ENDLESS_MAX_SEATS &&
        SIZE_MAX / counts[0] >= sizeof **actors &&
        (uintmax_t)status.st_size == sizeof magic + sizeof counts + sizeof digest +
            ((uintmax_t)counts[0] + counts[1]) * sizeof **actors;
    if (ok) {
        *actors = malloc((size_t)counts[0] * sizeof **actors);
        ok = *actors &&
            roster_bytes(file, &hash, *actors, NULL, (size_t)counts[0] * sizeof **actors) &&
            roster_bytes(file, &hash, coop, NULL, counts[1] * sizeof *coop) &&
            fread(&digest, sizeof digest, 1, file) == 1 && digest == rvn_hash_digest(&hash) &&
            fgetc(file) == EOF && !ferror(file);
    }
    for (uint32_t i = 0; ok && i < counts[0]; ++i)
        ok = valid_roster_actor(&(*actors)[i]);
    for (uint32_t s = 0; ok && s < counts[1]; ++s)
        ok = valid_roster_actor(&coop[s]);
    if (fclose(file) != 0)
        ok = 0;
    if (!ok) {
        free(*actors);
        *actors = NULL;
        return -1;
    }
    *count = counts[0];
    return 1;
}

static int save_target_exists_at(int dir_fd, const char *name, int *exists)
{
    struct stat status;
    *exists = fstatat(dir_fd, name, &status, AT_SYMLINK_NOFOLLOW) == 0;
    return *exists ? S_ISREG(status.st_mode) : errno == ENOENT;
}

static int read_snapshot_at(int dir_fd, const char *snap_name,
                            struct rvn_persist_snapshot *snap)
{
    int fd = openat(dir_fd, snap_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd == -1)
        return 0;
    struct stat status;
    int ok = fstat(fd, &status) == 0 && S_ISREG(status.st_mode) &&
        status.st_size > 0 && status.st_size <= RVN_PERSIST_MAX_BYTES;
    size_t len = ok ? (size_t)status.st_size : 0;
    uint8_t *buf = ok ? malloc(len) : NULL;
    ok = buf != NULL;
    size_t offset = 0;
    while (ok && offset < len) {
        ssize_t n = read(fd, buf + offset, len - offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            ok = 0;
        else
            offset += (size_t)n;
    }
    if (close(fd) != 0)
        ok = 0;
    ok = ok && rvn_persist_snapshot_decode(buf, len, snap) == RVN_PERSIST_OK;
    free(buf);
    return ok;
}

enum {
    TX_HAVE_ROSTER = 1u << 0,
    TX_HAVE_ENDLESS = 1u << 1,
    TX_OLD_ENDLESS = 1u << 2,
    TX_NAME_SIZE = 256,
    TX_DIGEST_OFFSET = 1032,
    TX_RECORD_SIZE = 1040
};

static int make_temp_name(const char *slot_base, const char *tag,
                          char out_name[TX_NAME_SIZE])
{
    static atomic_uint_fast64_t counter;
    static const char digits[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    size_t base_len = strlen(slot_base), tag_len = strlen(tag);
    if (base_len >= TX_NAME_SIZE || base_len + tag_len + 6u >= TX_NAME_SIZE)
        return 0;
    struct timespec now = {0};
    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t serial = atomic_fetch_add_explicit(&counter, 1, memory_order_relaxed);
    pid_t pid = getpid();
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_bytes(&hash, &serial, sizeof serial);
    rvn_hash_bytes(&hash, &pid, sizeof pid);
    rvn_hash_bytes(&hash, &now.tv_sec, sizeof now.tv_sec);
    rvn_hash_bytes(&hash, &now.tv_nsec, sizeof now.tv_nsec);
    uint64_t value = rvn_hash_digest(&hash);
    memcpy(out_name, slot_base, base_len);
    memcpy(out_name + base_len, tag, tag_len);
    char *suffix = out_name + base_len + tag_len;
    for (size_t i = 0; i < 6; ++i) {
        suffix[i] = digits[value % 62u];
        value /= 62u;
    }
    suffix[6] = '\0';
    return 1;
}

static int create_temp_file_at(int dir_fd, const char *slot_base, const char *tag,
                               char out_name[TX_NAME_SIZE], int *out_fd)
{
    for (unsigned attempt = 0; attempt < 256; ++attempt) {
        if (!make_temp_name(slot_base, tag, out_name))
            return 0;
        int fd = openat(dir_fd, out_name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            *out_fd = fd;
            return 1;
        }
        if (errno != EEXIST)
            break;
    }
    return 0;
}

static int create_temp_dir_at(int dir_fd, const char *slot_base, const char *tag,
                              char out_name[TX_NAME_SIZE])
{
    for (unsigned attempt = 0; attempt < 256; ++attempt) {
        if (!make_temp_name(slot_base, tag, out_name))
            return 0;
        if (mkdirat(dir_fd, out_name, 0700) == 0)
            return 1;
        if (errno != EEXIST)
            break;
    }
    return 0;
}

struct slot_tx_record {
    char magic[4];
    uint32_t flags;
    char snap_tmp[TX_NAME_SIZE];
    char roster_tmp[TX_NAME_SIZE];
    char sidecar_tmp[TX_NAME_SIZE];
    char old_sidecar_dir[TX_NAME_SIZE];
    uint64_t digest;
};

_Static_assert(offsetof(struct slot_tx_record, flags) == 4 &&
               offsetof(struct slot_tx_record, snap_tmp) == 8 &&
               offsetof(struct slot_tx_record, digest) == TX_DIGEST_OFFSET &&
               sizeof(struct slot_tx_record) == TX_RECORD_SIZE, "slot journal layout");

static uint64_t slot_tx_digest(const struct slot_tx_record *tx)
{
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_bytes(&hash, tx, TX_DIGEST_OFFSET);
    return rvn_hash_digest(&hash);
}

static int valid_tx_name(const char *slot_base, const char *tag, const char *name, int present)
{
    if (!present)
        return name[0] == '\0';
    if (!slot_base || !slot_base[0])
        return 0;
    const char *end = memchr(name, '\0', TX_NAME_SIZE);
    size_t base_len = strlen(slot_base);
    size_t tag_len = strlen(tag);
    if (!end || base_len >= TX_NAME_SIZE || base_len + tag_len + 6u >= TX_NAME_SIZE ||
        (size_t)(end - name) != base_len + tag_len + 6u ||
        memcmp(name, slot_base, base_len) != 0 ||
        memcmp(name + base_len, tag, tag_len) != 0)
        return 0;
    for (const char *p = name + base_len + tag_len; p < end; ++p) {
        char c = *p;
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
              (c >= 'a' && c <= 'z') || c == '-' || c == '_' || c == '.'))
            return 0;
    }
    return 1;
}

static int valid_slot_tx(const char *slot_base, const struct slot_tx_record *tx)
{
    return !(tx->flags & ~(TX_HAVE_ROSTER | TX_HAVE_ENDLESS | TX_OLD_ENDLESS)) &&
        valid_tx_name(slot_base, ".tmp.", tx->snap_tmp, 1) &&
        valid_tx_name(slot_base, ".roster.tmp.", tx->roster_tmp, tx->flags & TX_HAVE_ROSTER) &&
        valid_tx_name(slot_base, ".endless.tmp.", tx->sidecar_tmp, tx->flags & TX_HAVE_ENDLESS) &&
        valid_tx_name(slot_base, ".sbak.", tx->old_sidecar_dir, tx->flags & TX_OLD_ENDLESS);
}

/* Returns -1 if published but the directory sync failed, 0 before publication,
 * or 1 once the journal is durable. Published journals own the staged files. */
static int write_slot_tx_at(int dir_fd, const char *slot_base, const struct slot_tx_record *tx)
{
    if (!valid_slot_tx(slot_base, tx))
        return 0;
    char *txn_path = save_path_suffix(slot_base, ".txn");
    char txn_tmp[TX_NAME_SIZE];
    struct slot_tx_record *record = malloc(sizeof *record);
    int result = 0;
    int fd;
    if (txn_path && record && create_temp_file_at(dir_fd, slot_base, ".txn.tmp.", txn_tmp, &fd)) {
        *record = *tx;
        memcpy(record->magic, "RVNT", sizeof record->magic);
        record->digest = slot_tx_digest(record);
        int ok = write_all_fd(fd, (const uint8_t *)record, sizeof *record);
        if (!sync_and_close(fd))
            ok = 0;
        int exists;
        int published = ok && save_target_exists_at(dir_fd, txn_path, &exists) && !exists &&
            linkat(dir_fd, txn_tmp, dir_fd, txn_path, 0) == 0;
        (void)unlinkat(dir_fd, txn_tmp, 0);
        if (published)
            result = fsync(dir_fd) == 0 ? 1 : -1;
    }
    free(record);
    free(txn_path);
    return result;
}

static int read_slot_tx_at(int dir_fd, const char *slot_base, struct slot_tx_record *tx)
{
    char *txn_path = save_path_suffix(slot_base, ".txn");
    if (!txn_path)
        return -1;
    int fd = openat(dir_fd, txn_path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    int open_errno = errno;
    free(txn_path);
    if (fd == -1)
        return open_errno == ENOENT ? 0 : -1;
    FILE *file = fdopen(fd, "rb");
    if (!file) {
        close(fd);
        return -1;
    }
    struct stat status;
    int ok = fstat(fd, &status) == 0 && S_ISREG(status.st_mode) &&
        status.st_size == TX_RECORD_SIZE &&
        fread(tx, 1, sizeof *tx, file) == sizeof *tx &&
        fgetc(file) == EOF && !ferror(file) &&
        memcmp(tx->magic, "RVNT", sizeof tx->magic) == 0 &&
        tx->digest == slot_tx_digest(tx) && valid_slot_tx(slot_base, tx);
    if (fclose(file) != 0)
        ok = 0;
    return ok ? 1 : -1;
}

static int slot_dir_exists_at(int dir_fd, const char *name, int *exists)
{
    struct stat status;
    *exists = fstatat(dir_fd, name, &status, AT_SYMLINK_NOFOLLOW) == 0;
    return *exists ? S_ISDIR(status.st_mode) : errno == ENOENT;
}

static int slot_entry_exists_at(int dir_fd, const char *name, int *exists)
{
    struct stat status;
    *exists = fstatat(dir_fd, name, &status, AT_SYMLINK_NOFOLLOW) == 0;
    return *exists || errno == ENOENT;
}

static int unlink_slot_entry_at(int dir_fd, const char *name)
{
    return unlinkat(dir_fd, name, 0) == 0 || errno == ENOENT;
}

static int apply_slot_tx_at(int dir_fd, const char *slot_base, const struct slot_tx_record *tx)
{
    if (!valid_slot_tx(slot_base, tx))
        return 0;
    char *roster = save_path_suffix(slot_base, ".roster");
    char *sidecar = save_path_suffix(slot_base, ".endless");
    char *txn_name = save_path_suffix(slot_base, ".txn");
    const char *roster_tmp = tx->flags & TX_HAVE_ROSTER ? tx->roster_tmp : NULL;
    const char *sidecar_tmp = tx->flags & TX_HAVE_ENDLESS ? tx->sidecar_tmp : NULL;
    const char *old_dir = tx->flags & TX_OLD_ENDLESS ? tx->old_sidecar_dir : NULL;
    int snap_present = 0, roster_present = 0, sidecar_present = 0;
    int staged_present = 0, old_dir_present = 0;
    int ok = roster && sidecar && txn_name &&
        save_target_exists_at(dir_fd, tx->snap_tmp, &snap_present) &&
        (!roster_tmp || save_target_exists_at(dir_fd, roster_tmp, &roster_present)) &&
        (sidecar_tmp ? slot_dir_exists_at(dir_fd, sidecar, &sidecar_present) :
                       slot_entry_exists_at(dir_fd, sidecar, &sidecar_present)) &&
        (!sidecar_tmp || slot_dir_exists_at(dir_fd, sidecar_tmp, &staged_present)) &&
        (!old_dir || slot_dir_exists_at(dir_fd, old_dir, &old_dir_present));
    int move_old = ok && old_dir && sidecar_present && (!sidecar_tmp || staged_present);
    ok = ok && (!move_old || old_dir_present) &&
        (roster_tmp ? (!roster_present || renameat(dir_fd, roster_tmp, dir_fd, roster) == 0) :
                      unlink_slot_entry_at(dir_fd, roster)) &&
        (!snap_present || renameat(dir_fd, tx->snap_tmp, dir_fd, slot_base) == 0);
    if (ok && old_dir_present) {
        int old_fd = openat(dir_fd, old_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        ok = old_fd >= 0;
        if (ok) {
            if (move_old)
                ok = renameat(dir_fd, sidecar, old_fd, "endless") == 0;
            if (!sync_and_close(old_fd))
                ok = 0;
        }
    }
    if (ok && staged_present)
        ok = renameat(dir_fd, sidecar_tmp, dir_fd, sidecar) == 0;
    ok = ok && fsync(dir_fd) == 0;
    if (ok && old_dir_present)
        ok = remove_tree(dir_fd, old_dir) && fsync(dir_fd) == 0;
    ok = ok && unlink_slot_entry_at(dir_fd, txn_name) && fsync(dir_fd) == 0;
    free(txn_name);
    free(sidecar);
    free(roster);
    return ok;
}

static int recover_slot_tx_at(int dir_fd, const char *slot_base)
{
    struct slot_tx_record *tx = malloc(sizeof *tx);
    if (!tx)
        return 0;
    int result = read_slot_tx_at(dir_fd, slot_base, tx);
    /* A previous save may have published the journal before its sync failed. */
    int ok = result == 0 ||
        (result == 1 && fsync(dir_fd) == 0 && apply_slot_tx_at(dir_fd, slot_base, tx));
    free(tx);
    return ok;
}

enum {
    RUN_ID_DIGEST_OFFSET = 4 + sizeof(uint64_t),
    RUN_ID_RECORD_SIZE = RUN_ID_DIGEST_OFFSET + sizeof(uint64_t)
};

static uint64_t run_id_digest(const uint8_t *record)
{
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_bytes(&hash, record, RUN_ID_DIGEST_OFFSET);
    return rvn_hash_digest(&hash);
}

static int read_run_id_counter(const char *dir, uint64_t *next_attempt)
{
    int dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (dir_fd == -1)
        return errno == ENOENT ? (*next_attempt = 0, 0) : -1;
    int fd = openat(dir_fd, "run_ids.bin", O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    int open_errno = errno;
    close(dir_fd);
    if (fd == -1)
        return open_errno == ENOENT ? (*next_attempt = 0, 0) : -1;
    FILE *file = fdopen(fd, "rb");
    if (!file) {
        close(fd);
        return -1;
    }

    uint8_t record[RUN_ID_RECORD_SIZE];
    struct stat status;
    int ok = fstat(fd, &status) == 0 && S_ISREG(status.st_mode) &&
        status.st_size == RUN_ID_RECORD_SIZE &&
        fread(record, 1, sizeof record, file) == sizeof record &&
        fgetc(file) == EOF && !ferror(file);
    if (fclose(file) != 0 || !ok || memcmp(record, "RVNI", 4) != 0)
        return -1;
    uint64_t digest;
    memcpy(&digest, record + RUN_ID_DIGEST_OFFSET, sizeof digest);
    if (digest != run_id_digest(record))
        return -1;
    memcpy(next_attempt, record + 4, sizeof *next_attempt);
    return 1;
}

static int write_run_id_counter(const char *dir, uint64_t next_attempt)
{
    uint8_t record[RUN_ID_RECORD_SIZE];
    memcpy(record, "RVNI", 4);
    memcpy(record + 4, &next_attempt, sizeof next_attempt);
    uint64_t digest = run_id_digest(record);
    memcpy(record + RUN_ID_DIGEST_OFFSET, &digest, sizeof digest);

    char *tmp = save_path_suffix(dir, "/run_ids.tmp.XXXXXX");
    char *dst = save_path_suffix(dir, "/run_ids.bin");
    int fd = tmp && dst ? mkstemp(tmp) : -1;
    int ok = 0;
    if (fd != -1) {
        ok = write_all_fd(fd, record, sizeof record) && fsync(fd) == 0;
        if (close(fd) != 0)
            ok = 0;
        int exists;
        ok = ok && save_target_exists_at(AT_FDCWD, dst, &exists) && rename(tmp, dst) == 0;
        if (!ok)
            unlink(tmp);
    }
    free(tmp);
    free(dst);
    return ok;
}

static int save_dir_slot_uses_ids(const char *dir, uint64_t sid, uint64_t cbase,
                                  const struct rvn_endless_manifest *manifest,
                                  struct rvn_endless_session *probe_ses,
                                  struct rvn_endless_char *probe_char)
{
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (dfd == -1)
        return errno == ENOENT ? 0 : -1;
    DIR *d = fdopendir(dfd);
    if (!d) {
        close(dfd);
        return -1;
    }

    size_t dir_len = strlen(dir);
    int result = -1;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(d);
        if (!entry) {
            result = errno == 0 ? 0 : -1;
            break;
        }
        const char *name = entry->d_name;
        size_t len = strlen(name);
        if (len <= 8 || strcmp(name + len - 8, ".endless") != 0)
            continue;

        struct stat status;
        if (fstatat(dfd, name, &status, AT_SYMLINK_NOFOLLOW) != 0)
            break;
        if (!S_ISDIR(status.st_mode))
            continue;
        if (dir_len > SIZE_MAX - len - 2)
            break;
        size_t path_size = dir_len + len + 2;
        char *subpath = malloc(path_size);
        if (!subpath)
            break;
        int path_len = snprintf(subpath, path_size, "%s/%s", dir, name);
        uint64_t slot_sid;
        uint64_t slot_ids[RVN_ENDLESS_MAX_SEATS];
        int present = path_len >= 0 && (size_t)path_len < path_size
            ? read_endless_slot_ids_at(dirfd(d), name, &slot_sid, slot_ids) : -1;
        int legacy_used = 0;
        if (present == 0) {
            legacy_used = rvn_endless_session_load(subpath, sid, manifest,
                                                   probe_ses, NULL, 0) != RVN_ENDLESS_ERR_IO;
            for (uint32_t i = 0; !legacy_used && i < RVN_ENDLESS_MAX_SEATS; ++i)
                legacy_used = rvn_endless_char_load(subpath, cbase + i,
                                                    probe_char) != RVN_ENDLESS_ERR_IO;
        }
        free(subpath);
        if (present < 0)
            break;
        if (legacy_used) {
            result = 1;
            break;
        }
        if (!present)
            continue;
        if (slot_sid == sid) {
            result = 1;
            break;
        }
        for (size_t j = 0; j < RVN_ENDLESS_MAX_SEATS; ++j) {
            if (slot_ids[j] >= cbase && slot_ids[j] - cbase < RVN_ENDLESS_MAX_SEATS) {
                result = 1;
                goto done;
            }
        }
    }

done:
    closedir(d);
    return result;
}

static char *join_dir_name(const char *dir, const char *name)
{
    size_t dir_len = strlen(dir), name_len = strlen(name);
    if (dir_len > SIZE_MAX - name_len - 2u)
        return NULL;
    size_t size = dir_len + name_len + 2u;
    char *joined = malloc(size);
    if (joined)
        snprintf(joined, size, "%s/%s", dir, name);
    return joined;
}

int rvn_app_runtime_quick_save(struct rvn_app_runtime *rt,
                               const struct rvn_combatant *combatants, uint32_t combatant_count,
                               const struct rvn_nav_actor *nav_opt, const char *path)
{
    if (!rt || !path || !*path || (!rt->campaign && !nav_opt))
        return -1;
    if (rt->endless_ready && rt->cfg.endless_hardcore) {
        if (rt->pending_hc_death_mask)
            retry_pending_hardcore_deaths(rt);
        if (rt->pending_hc_death_mask || !rt->session.active_seat_mask)
            return -1;
    }
    int slot_lock = lock_slot_dir(path);
    if (slot_lock < 0)
        return -1;
    const char *slot_base = basename_of(path);
    if (!slot_base || !valid_slot_base(slot_base)) {
        close(slot_lock);
        return -1;
    }
    struct rvn_persist_snapshot *snap = recover_slot_tx_at(slot_lock, slot_base)
        ? calloc(1, sizeof *snap) : NULL;
    if (!snap) {
        close(slot_lock);
        return -1;
    }
    rvn_persist_snapshot_init(snap);
    int ok = !rt->campaign || rvn_campaign_to_snapshot(rt->campaign, snap) == RVN_CAMPAIGN_OK;
    if (!rt->campaign) {
        snprintf(snap->module_name, sizeof snap->module_name, "Ahkuilon");
        snprintf(snap->hero_name, sizeof snap->hero_name, "Locke");
        snap->rng_seed = UINT64_C(1);
        snap->char_level = 1;
    }
    if (nav_opt) {
        snap->level_id = nav_opt->level;
        snap->pos_x = nav_opt->walker.x;
        snap->pos_y = nav_opt->walker.y;
        snap->pos_z = nav_opt->walker.z;
        snap->facing = (uint8_t)nav_opt->facing;
    }

    int have_roster = combatants && combatant_count;
    if (have_roster) {
        snap->hp = combatants[0].hp;
        snap->max_hp = combatants[0].max_hp;
        snap->mana = combatants[0].mana;
        snap->max_mana = combatants[0].max_mana;
        snap->stamina = combatants[0].stamina;
        snap->max_stamina = combatants[0].max_stamina;
        if (rt->coop_active)
            rt->coop_combatants[0] = combatants[0];
    }
    if (rt->coop_active)
        for (uint8_t s = 0; s < rt->cfg.coop_seats; ++s)
            sync_coop_stats(&rt->coop.seats[s], &rt->coop_combatants[s]);

    char *roster_name = save_path_suffix(slot_base, ".roster");
    char *sidecar_name = save_path_suffix(slot_base, ".endless");
    struct rvn_endless_session *next_ses = NULL;
    struct rvn_endless_char *next_heroes = NULL;
    struct slot_tx_record *tx = calloc(1, sizeof *tx);
    int exists, sidecar_exists = 0;
    int snapshot_staged = 0, roster_staged = 0, sidecar_staged = 0, backup_created = 0;
    ok = ok && tx && roster_name && sidecar_name &&
        save_target_exists_at(slot_lock, slot_base, &exists) &&
        save_target_exists_at(slot_lock, roster_name, &exists);
    if (ok)
        ok = rt->endless_ready ? slot_dir_exists_at(slot_lock, sidecar_name, &sidecar_exists)
                               : slot_entry_exists_at(slot_lock, sidecar_name, &sidecar_exists);
    if (ok) {
        int snap_fd;
        ok = snapshot_staged = create_temp_file_at(slot_lock, slot_base, ".tmp.",
                                                   tx->snap_tmp, &snap_fd);
        if (snapshot_staged) {
            uint8_t *enc_buf = NULL;
            size_t enc_len = 0;
            ok = rvn_persist_snapshot_encode(snap, &enc_buf, &enc_len) == RVN_PERSIST_OK &&
                write_all_fd(snap_fd, enc_buf, enc_len);
            if (!sync_and_close(snap_fd))
                ok = 0;
            free(enc_buf);
        }
    }
    if (ok && have_roster) {
        int roster_fd;
        roster_staged = create_temp_file_at(slot_lock, slot_base, ".roster.tmp.",
                                            tx->roster_tmp, &roster_fd);
        ok = roster_staged && write_roster(roster_fd, combatants, combatant_count, rt);
    }
    if (ok && rt->endless_ready) {
        next_ses = malloc(sizeof *next_ses);
        next_heroes = malloc(sizeof rt->hero);
        ok = sidecar_staged = next_ses && next_heroes &&
            create_temp_dir_at(slot_lock, slot_base, ".endless.tmp.", tx->sidecar_tmp);
        if (ok && sidecar_exists) {
            uint64_t prev_sid, prev_ids[RVN_ENDLESS_MAX_SEATS];
            int ids = read_endless_slot_ids_at(slot_lock, sidecar_name, &prev_sid, prev_ids);
            ok = ids >= 0;
            if (ok && (ids == 0 || prev_sid == rt->session.session_id))
                ok = copy_dir_contents_at(slot_lock, sidecar_name, slot_lock, tx->sidecar_tmp);
        }
        if (ok) {
            char *dir = parent_dir_of(path);
            char *sidecar_tmp_path = dir && same_locked_dir(slot_lock, dir)
                ? join_dir_name(dir, tx->sidecar_tmp) : NULL;
            ok = sidecar_tmp_path && save_endless_dir(rt, sidecar_tmp_path, next_ses, next_heroes) &&
                sync_tree(slot_lock, tx->sidecar_tmp, 0);
            free(sidecar_tmp_path);
            free(dir);
        }
    }
    if (ok && sidecar_exists)
        ok = backup_created = create_temp_dir_at(slot_lock, slot_base, ".sbak.",
                                                 tx->old_sidecar_dir);
    int published = 0;
    /* Persist the staged names before the journal can appear on disk. */
    ok = ok && fsync(slot_lock) == 0;
    if (ok) {
        tx->flags = (have_roster ? TX_HAVE_ROSTER : 0u) |
            (rt->endless_ready ? TX_HAVE_ENDLESS : 0u) |
            (sidecar_exists ? TX_OLD_ENDLESS : 0u);
        published = write_slot_tx_at(slot_lock, slot_base, tx);
        ok = published == 1 && apply_slot_tx_at(slot_lock, slot_base, tx);
    }
    if (ok && rt->endless_ready) {
        rt->session = *next_ses;
        memcpy(rt->hero, next_heroes, sizeof rt->hero);
    }
    if (!published) {
        if (snapshot_staged)
            (void)unlinkat(slot_lock, tx->snap_tmp, 0);
        if (roster_staged)
            (void)unlinkat(slot_lock, tx->roster_tmp, 0);
        if (sidecar_staged)
            (void)remove_tree(slot_lock, tx->sidecar_tmp);
        if (backup_created)
            (void)remove_tree(slot_lock, tx->old_sidecar_dir);
    }
    free(tx);
    free(next_heroes);
    free(next_ses);
    free(sidecar_name);
    free(roster_name);

    rt->runtime_digest = rvn_app_runtime_digest(rt);
    rvn_persist_snapshot_free(snap);
    free(snap);
    close(slot_lock);
    return ok ? 0 : -1;
}

static int hardcore_roster_alive(const struct rvn_app_runtime *rt,
                                  const struct rvn_endless_session *ses,
                                  const struct rvn_endless_char *heroes)
{
    if (!ses->active_seat_mask || (ses->active_seat_mask & ~seat_mask(rt)) != 0)
        return 0;

    const char *dir = rt->cfg.save_dir;
    struct rvn_endless_char *probe = NULL;
    struct rvn_endless_fallen_entry *fallen = NULL;
    size_t fallen_count = 0;
    int alive = 0;
    if (dir && *dir) {
        probe = malloc(sizeof *probe);
        if (!probe)
            return 0;
        enum rvn_endless_err err = rvn_endless_fallen_load(dir, &fallen, &fallen_count);
        if (err != RVN_ENDLESS_OK && err != RVN_ENDLESS_ERR_IO)
            goto cleanup;
    }
    for (uint32_t s = 0; s < RVN_ENDLESS_MAX_SEATS; ++s) {
        if (!(ses->active_seat_mask & (1u << s)))
            continue;
        uint64_t char_id = heroes[s].char_id;
        if (!ses->seat_char_ids[s] || char_id != ses->seat_char_ids[s] || heroes[s].hc_dead)
            goto cleanup;
        for (uint32_t m = 0; m < RVN_ENDLESS_MAX_SEATS; ++m)
            if (rt->hero[m].char_id == char_id && rt->hero[m].hc_dead)
                goto cleanup;
        if (probe) {
            enum rvn_endless_err err = rvn_endless_char_load(dir, char_id, probe);
            if (!(err == RVN_ENDLESS_ERR_IO || (err == RVN_ENDLESS_OK && !probe->hc_dead)) ||
                fallen_contains(fallen, fallen_count, char_id))
                goto cleanup;
        }
    }
    alive = 1;

cleanup:
    free(fallen);
    free(probe);
    return alive;
}

int rvn_app_runtime_export_retail_sav(const struct rvn_app_runtime *rt, const char *path)
{
    if (!rt || !rt->campaign || !path || !*path) return -1;
    struct rvn_sav sav;
    rvn_sav_init(&sav);
    sav.version = RVN_SAVE_VERSION;
    int ok = snprintf(sav.module_name, sizeof sav.module_name, "%s",
                      rt->campaign->module_name) < (int)sizeof sav.module_name &&
        rvn_script_vm_export_sav(&rt->campaign->vm, &sav) == RVN_SCRIPT_OK &&
        rvn_persist_sav_save_file(path, &sav) == RVN_PERSIST_OK;
    rvn_sav_free(&sav);
    return ok ? 0 : -1;
}

int rvn_app_runtime_import_retail_sav(struct rvn_app_runtime *rt, const char *path)
{
    if (!rt || !rt->campaign || !path || !*path) return -1;
    struct rvn_sav sav;
    rvn_sav_init(&sav);
    int ok = rvn_persist_sav_load_file(path, &sav) == RVN_PERSIST_OK &&
        (!sav.module_name[0] || !rt->campaign->module_name[0] ||
         strcasecmp(sav.module_name, rt->campaign->module_name) == 0) &&
        rvn_script_vm_import_sav(&rt->campaign->vm, &sav) == RVN_SCRIPT_OK;
    rvn_sav_free(&sav);
    if (!ok) return -1;
    advance_campaign_gen(rt);
    return 0;
}

int rvn_app_runtime_quick_load(struct rvn_app_runtime *rt,
                               struct rvn_world *world_opt,
                               struct rvn_walkmap *wm_opt,
                               const struct rvn_catalog *cat_opt,
                               struct rvn_combatant *combatants, uint32_t combatant_count,
                               struct rvn_nav_actor *nav_opt, const char *path)
{
    if (!rt || !path || !*path || (!rt->campaign && !nav_opt))
        return -1;
    if (rt->endless_ready && rt->cfg.endless_hardcore && rt->pending_hc_death_mask) {
        retry_pending_hardcore_deaths(rt);
        if (rt->pending_hc_death_mask)
            return -1;
    }
    int slot_lock = lock_slot_dir(path);
    if (slot_lock < 0)
        return -1;
    const char *slot_base = basename_of(path);
    if (!slot_base || !valid_slot_base(slot_base)) {
        close(slot_lock);
        return -1;
    }
    struct rvn_persist_snapshot *snap = NULL;
    struct rvn_endless_session *ses = NULL;
    struct rvn_endless_char *heroes = NULL;
    struct rvn_endless_floor *staged_floor = NULL;
    char *sidecar = NULL;
    char *diag = NULL;
    struct rvn_world next_world = {0};
    struct rvn_walkmap next_walkmap = {0};
    struct rvn_coop_world *next_coop = NULL;
    char *roster_path = NULL;
    struct rvn_combatant *roster = NULL;
    struct rvn_combatant coop_roster[RVN_ENDLESS_MAX_SEATS] = {0};
    uint32_t roster_count = 0;
    struct rvn_nav_actor next_seats[RVN_ENDLESS_MAX_SEATS];
    int has_next_world = 0;
    int has_next_coop = 0;
    int floor_changed = 0;
    int reseat = 0;
    int result = -1;
    const int32_t vw = (int32_t)(rt->screen.viewport_w > 0 ? rt->screen.viewport_w : 640);
    const int32_t vh = (int32_t)(rt->screen.viewport_h > 0 ? rt->screen.viewport_h : 480);

    if (recover_slot_tx_at(slot_lock, slot_base))
        snap = calloc(1, sizeof *snap);
    if (!snap || !read_snapshot_at(slot_lock, slot_base, snap) ||
        snap->facing > RVN_FACE_NW)
        goto cleanup;

    roster_path = save_path_suffix(slot_base, ".roster");
    int has_roster = roster_path
        ? read_roster_at(slot_lock, roster_path, &roster, &roster_count, coop_roster) : -1;
    if (has_roster < 0)
        goto cleanup;
    if (!has_roster) {
        roster = calloc(1, sizeof *roster);
        if (!roster)
            goto cleanup;
        roster_count = 1;
    }
    roster[0].hp = snap->hp;
    roster[0].max_hp = snap->max_hp;
    roster[0].mana = snap->mana;
    roster[0].max_mana = snap->max_mana;
    roster[0].stamina = snap->stamina;
    roster[0].max_stamina = snap->max_stamina;

    if (rt->endless_ready) {
        ses = malloc(sizeof *ses);
        heroes = malloc(RVN_ENDLESS_MAX_SEATS * sizeof *heroes);
        staged_floor = calloc(1, sizeof *staged_floor);
        diag = malloc(RVN_ENDLESS_DIAG_CAP);
        if (!ses || !heroes || !staged_floor || !diag)
            goto cleanup;
        uint64_t load_sid = rt->session.session_id;
        uint64_t load_char_ids[RVN_ENDLESS_MAX_SEATS];
        for (uint32_t s = 0; s < RVN_ENDLESS_MAX_SEATS; ++s)
            load_char_ids[s] = rt->hero[s].char_id;
        char *sidecar_name = save_path_suffix(slot_base, ".endless");
        if (!sidecar_name)
            goto cleanup;
        int ids = read_endless_slot_ids_at(slot_lock, sidecar_name, &load_sid, load_char_ids);
        char *dir = parent_dir_of(path);
        int sidecar_exists = 0;
        if (ids >= 0 && dir && same_locked_dir(slot_lock, dir) &&
            slot_dir_exists_at(slot_lock, sidecar_name, &sidecar_exists) && sidecar_exists)
            sidecar = join_dir_name(dir, sidecar_name);
        free(dir);
        free(sidecar_name);
        if (!sidecar)
            goto cleanup;
        if (rvn_endless_session_load(sidecar, load_sid, &rt->session.manifest,
                                     ses, diag, RVN_ENDLESS_DIAG_CAP) != RVN_ENDLESS_OK)
            goto cleanup;
        if ((ses->is_hardcore != 0) != (rt->cfg.endless_hardcore != 0))
            goto cleanup;
        for (uint32_t s = 0; s < RVN_ENDLESS_MAX_SEATS; ++s) {
            if (ses->seat_char_ids[s] && ses->seat_char_ids[s] != load_char_ids[s])
                goto cleanup;
            if (rvn_endless_char_load(sidecar, load_char_ids[s], &heroes[s]) != RVN_ENDLESS_OK)
                goto cleanup;
        }
        if (ses->is_hardcore && !hardcore_roster_alive(rt, ses, heroes))
            goto cleanup;

        if (ses->active_floor_depth > 0) {
            if (!world_opt || !wm_opt ||
                rvn_endless_stitch_floor(&rt->pool, RVN_ETILE_CAVE,
                    (enum rvn_endless_tier)ses->ascension_tier, ses->world_seed,
                    ses->active_floor_depth, 0, 0, staged_floor, diag,
                    RVN_ENDLESS_DIAG_CAP) != RVN_ENDLESS_OK ||
                build_abyssal_world(staged_floor, ses->active_floor_depth, cat_opt,
                                    &next_world, &next_walkmap, diag, RVN_ENDLESS_DIAG_CAP) != 0)
                goto cleanup;
            has_next_world = 1;
            if (nav_opt) {
                int16_t z = rvn_walkmap_sample(&next_walkmap, snap->pos_x, snap->pos_y);
                if (z == RVN_WALK_VOID || z == RVN_WALK_BLOCKED)
                    goto cleanup;
            }

            floor_changed = rt->session.active_floor_depth != ses->active_floor_depth ||
                            !rt->abyssal_installed;
            reseat = rt->coop_active && (floor_changed ||
                rt->session.world_seed != ses->world_seed ||
                rt->session.ascension_tier != ses->ascension_tier);
            if (reseat) {
                for (uint8_t s = nav_opt ? 1 : 0; s < rt->cfg.coop_seats; ++s) {
                    struct rvn_endless_pt pt = staged_floor->seat_spawns[s];
                    if (rvn_nav_spawn(&next_seats[s], &next_walkmap, next_world.level,
                            abyssal_cell_center(pt.gx), abyssal_cell_center(pt.gy),
                            0, 0) != RVN_WALK_OK)
                        goto cleanup;
                }
            }
        }
    }

    int target_abyssal = rt->endless_ready && ses && ses->active_floor_depth > 0;
    if (!target_abyssal && (rt->abyssal_installed ||
                           (world_opt && snap->level_id != world_opt->level))) {
        const char *dir = rt->cfg.data_dir;
        if (!world_opt || !wm_opt || !cat_opt || !dir || !*dir)
            goto cleanup;
        if (rvn_world_load_dir(dir, snap->level_id, &next_world) != RVN_WORLD_OK)
            goto cleanup;
        has_next_world = 1;
        if (rvn_walkmap_build_dir(dir, &next_world, cat_opt, &next_walkmap) != RVN_WALK_OK)
            goto cleanup;
        floor_changed = 1;
        if (nav_opt) {
            int16_t z = rvn_walkmap_sample(&next_walkmap, snap->pos_x, snap->pos_y);
            if (z == RVN_WALK_VOID || z == RVN_WALK_BLOCKED)
                goto cleanup;
            if (rt->coop_active) {
                next_coop = malloc(sizeof *next_coop);
                if (!next_coop ||
                    rvn_coop_world_begin(next_coop, &next_walkmap, snap->level_id,
                        snap->pos_x, snap->pos_y, snap->pos_z, seat_mask(rt),
                        vw, vh, 16, 24) != 0)
                    goto cleanup;
                has_next_coop = 1;
            }
        }
    }

    if (rt->campaign && rvn_campaign_from_snapshot(rt->campaign, snap) != RVN_CAMPAIGN_OK)
        goto cleanup;
    if (rt->campaign)
        advance_campaign_gen(rt);

    /* All fallible operations are complete. */
    if (has_next_world) {
        rvn_world_free(world_opt);
        *world_opt = next_world;
        rvn_walkmap_free(wm_opt);
        *wm_opt = next_walkmap;
        rt->abyssal_installed = target_abyssal ? 1 : 0;
        if (floor_changed) {
            rt->tracked_npc_count = 0;
            memset(rt->ai_valid, 0, sizeof rt->ai_valid);
            track_world_npcs(rt, world_opt, cat_opt, NULL);
        }
    }
    if (has_next_coop) {
        rt->coop = *next_coop;
        for (uint8_t s = 1; s < rt->cfg.coop_seats; ++s)
            sync_coop_combatant_pose(rt, s);
    }
    if (rt->endless_ready) {
        rt->session = *ses;
        for (uint32_t s = 0; s < RVN_ENDLESS_MAX_SEATS; ++s) {
            rt->hero[s] = heroes[s];
            update_hero_bonuses(rt, s);
        }
        if (ses->active_floor_depth == 0)
            memset(&rt->floor, 0, sizeof rt->floor);
        else
            rt->floor = *staged_floor;
        rt->cfg.endless_tier = (enum rvn_endless_tier)ses->ascension_tier;
        rt->cfg.endless_hardcore = ses->is_hardcore;
        rt->cfg.endless_players_n = ses->players_n;
        rt->cfg.abyssal_depth = ses->active_floor_depth;
        rt->screen.endless_hardcore = ses->is_hardcore;
        rt->screen.endless_tier = ses->ascension_tier;
        rt->screen.endless_players_idx = (uint8_t)(ses->players_n - 1u);
        if (has_next_world) {
            for (uint32_t i = 0; i < rt->tracked_npc_count; ++i)
                roll_npc_rarity(rt, i);
        }
        if (reseat) {
            for (uint8_t s = nav_opt ? 1 : 0; s < rt->cfg.coop_seats; ++s)
                rt->coop.seats[s].nav = next_seats[s];
        }
    }
    if (nav_opt) {
        nav_opt->level = snap->level_id;
        nav_opt->walker.x = snap->pos_x;
        nav_opt->walker.y = snap->pos_y;
        nav_opt->walker.z = snap->pos_z;
        nav_opt->facing = (enum rvn_facing)snap->facing;
        nav_opt->moving = 0;
        nav_opt->anim_tick = 0;
        nav_opt->target_entity = RVN_NAV_TARGET_NONE;
        rvn_nav_clear_goal(nav_opt);
    }
    free(rt->saved_roster);
    rt->saved_roster = roster;
    roster = NULL;
    rt->saved_roster_count = roster_count;
    rt->has_saved_roster = has_roster;
    memcpy(rt->saved_coop_roster, coop_roster, sizeof coop_roster);
    memset(rt->seat_move_x, 0, sizeof rt->seat_move_x);
    memset(rt->seat_move_y, 0, sizeof rt->seat_move_y);
    rvn_app_runtime_apply_combat_roster(rt, combatants, combatant_count);
    if (rt->coop_active) {
        if (nav_opt)
            rt->coop.seats[0].nav = *nav_opt;
        for (uint8_t s = 1; s < rt->cfg.coop_seats; ++s) {
            const struct rvn_combatant *actor = &rt->coop_combatants[s];
            if (reseat) {
                sync_coop_combatant_pose(rt, s);
                /* The caller can reapply the roster after rebuilding the world view. */
                if (rt->has_saved_roster && rt->saved_coop_roster[s].max_hp)
                    rt->saved_coop_roster[s] = *actor;
            } else if (rt->has_saved_roster && rt->saved_coop_roster[s].max_hp) {
                struct rvn_nav_actor *nav = &rt->coop.seats[s].nav;
                nav->walker.x = actor->x;
                nav->walker.y = actor->y;
                nav->walker.z = actor->z;
                nav->facing = actor->facing;
                nav->moving = 0;
                nav->anim_tick = 0;
                nav->target_entity = RVN_NAV_TARGET_NONE;
                rvn_nav_clear_goal(nav);
            }
        }
        rt->coop.vw = vw;
        rt->coop.vh = vh;
        rvn_coop_world_policy(&rt->coop);
        (void)rvn_coop_world_solve_camera(&rt->coop);
    }
    rt->pending_hc_death_mask = 0;
    memset(rt->pending_hc_entries, 0, sizeof rt->pending_hc_entries);
    rt->last_combat_step_tick = UINT64_MAX;
    rt->pending_player_summon[0] = '\0';
    rt->pending_player_teleport = 0u;
    rt->pending_special_mana_cost = 0;
    rt->runtime_digest = rvn_app_runtime_digest(rt);
    result = 0;

cleanup:
    free(roster);
    free(roster_path);
    if (result != 0 && has_next_world) {
        rvn_world_free(&next_world);
        rvn_walkmap_free(&next_walkmap);
    }
    free(next_coop);
    free(diag);
    free(staged_floor);
    free(heroes);
    free(ses);
    free(sidecar);
    rvn_persist_snapshot_free(snap);
    free(snap);
    if (slot_lock >= 0)
        close(slot_lock);
    return result;
}

int rvn_app_runtime_process_save_op(struct rvn_app_runtime *rt,
                                    struct rvn_world *world_opt,
                                    struct rvn_walkmap *wm_opt,
                                    const struct rvn_catalog *cat_opt,
                                    struct rvn_combatant *combatants, uint32_t combatant_count,
                                    struct rvn_nav_actor *nav_opt)
{
    if (!rt || rt->pending_save_op == RVN_APP_SAVE_OP_NONE)
        return 0;

    enum rvn_app_save_op op = rt->pending_save_op;
    uint32_t slot = rt->pending_save_slot;
    rt->pending_save_op = RVN_APP_SAVE_OP_NONE;

    const char *dir = rt->cfg.save_dir;
    if (!dir || !*dir)
        dir = ".";
    unsigned number = (unsigned)slot + 1u;
    int len = snprintf(NULL, 0, "%s/slot%u.rvns", dir, number);
    char *path = len < 0 ? NULL : malloc((size_t)len + 1u);
    if (path)
        snprintf(path, (size_t)len + 1u, "%s/slot%u.rvns", dir, number);

    int result = -1;
    if (op == RVN_APP_SAVE_OP_SAVE) {
        if (path && (mkdir(dir, 0700) == 0 || errno == EEXIST) &&
            rvn_app_runtime_quick_save(rt, combatants, combatant_count, nav_opt, path) == 0) {
            snprintf(rt->toast, sizeof rt->toast, "SAVED SLOT %u", number);
            rt->toast_ticks = 45;
            result = 0;
        } else {
            rvn_screen_show_error(&rt->screen, "Quick-save failed");
        }
    } else if (op == RVN_APP_SAVE_OP_LOAD) {
        uint64_t world_before = world_opt ? rvn_world_hash(world_opt) : 0;
        int32_t level_before = world_opt ? world_opt->level : 0;
        uint32_t cnt_before = world_opt ? world_opt->entity_count : 0;
        if (path && rvn_app_runtime_quick_load(rt, world_opt, wm_opt, cat_opt,
                combatants, combatant_count, nav_opt, path) == 0) {
            if (rvn_screen_current(&rt->screen) == RVN_SCREEN_LOADING)
                rvn_screen_replace(&rt->screen, RVN_SCREEN_GAMEPLAY);
            snprintf(rt->toast, sizeof rt->toast, "LOADED SLOT %u", number);
            rt->toast_ticks = 45;
            result = (world_opt && (rvn_world_hash(world_opt) != world_before ||
                world_opt->level != level_before || world_opt->entity_count != cnt_before)) ? 2 : 1;
        } else {
            rvn_screen_show_error(&rt->screen, "Quick-load failed");
        }
    }
    free(path);
    rt->runtime_digest = rvn_app_runtime_digest(rt);
    return result;
}

uint64_t rvn_app_runtime_digest(const struct rvn_app_runtime *rt)
{
    if (!rt)
        return 0;

    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_u64(&hash, rvn_screen_digest(&rt->screen));
    rvn_hash_u64(&hash, rt->coop_active ? rvn_coop_world_digest(&rt->coop) : 0);
    if (rt->coop_active) {
        for (uint32_t s = 1; s < rt->cfg.coop_seats; ++s) {
            rvn_hash_u32(&hash, (uint32_t)rt->seat_move_x[s]);
            rvn_hash_u32(&hash, (uint32_t)rt->seat_move_y[s]);
        }
    }
    rvn_hash_u64(&hash, rt->campaign ? rvn_campaign_digest(rt->campaign) : 0);
    rvn_hash_u64(&hash, rt->endless_ready ? rvn_endless_session_digest(&rt->session) : 0);
    if (rt->endless_ready) {
        rvn_hash_u32(&hash, rt->fallen_sample_count);
        if (rt->pending_hc_death_mask)
            rvn_hash_u32(&hash, rt->pending_hc_death_mask);
        for (uint32_t s = 0; s < rt->cfg.coop_seats; ++s)
            rvn_hash_u64(&hash, rvn_endless_char_digest(&rt->hero[s]));
    } else {
        rvn_hash_u64(&hash, 0);
    }
    rvn_hash_u64(&hash, rt->total_procs);
    rvn_hash_u32(&hash, (uint32_t)rt->abyssal_installed);
    rvn_hash_u32(&hash, rt->toast_ticks);
    rvn_hash_u32(&hash, rt->tracked_npc_count);
    return rvn_hash_digest(&hash);
}

void rvn_app_runtime_play_sfx(struct rvn_app_runtime *rt, enum rvn_app_sfx sfx)
{
    if (!rt || (unsigned)sfx >= RVN_SFX_COUNT || !rt->sfx_loaded[sfx])
        return;
    (void)rvn_audio_mixer_play(&rt->audio, &rt->sfx[sfx], 210, 0, 0, NULL);
}

void rvn_app_runtime_queue_vfx(struct rvn_app_runtime *rt,
                               const struct rvn_vfx_spawn_params *params)
{
    if (!rt || !params)
        return;
    if (rt->pending_vfx_count >= 16u) {
        memmove(&rt->pending_vfx[0], &rt->pending_vfx[1],
                15u * sizeof rt->pending_vfx[0]);
        rt->pending_vfx_count = 15u;
    }
    rt->pending_vfx[rt->pending_vfx_count++] = *params;
}

int rvn_app_runtime_pop_vfx(struct rvn_app_runtime *rt, struct rvn_vfx_spawn_params *out)
{
    if (!rt || !out || !rt->pending_vfx_count)
        return 0;
    *out = rt->pending_vfx[0];
    if (--rt->pending_vfx_count > 0u) {
        memmove(&rt->pending_vfx[0], &rt->pending_vfx[1],
                rt->pending_vfx_count * sizeof rt->pending_vfx[0]);
    }
    return 1;
}

void rvn_app_runtime_sync_vfx(struct rvn_app_runtime *rt, struct rvn_vfx_system *vfx,
                              const struct rvn_combatant *combatants, size_t combatant_count,
                              const struct rvn_nav_actor *nav_opt)
{
    if (!rt || !vfx)
        return;
    struct rvn_vfx_spawn_params vp;
    while (rvn_app_runtime_pop_vfx(rt, &vp))
        (void)rvn_vfx_spawn(vfx, &vp);

    for (size_t i = 0; i < 16u; ++i) {
        struct rvn_app_vfx_anchor *a = &rt->vfx_anchors[i];
        int32_t ax, ay, az;
        if (!a->active)
            continue;
        if (a->is_seat) {
            if (a->seat_or_idx == 0u) {
                if (nav_opt) {
                    ax = nav_opt->walker.x; ay = nav_opt->walker.y; az = nav_opt->walker.z;
                } else if (combatants && combatant_count > 0) {
                    ax = combatants[0].x; ay = combatants[0].y; az = combatants[0].z;
                } else {
                    a->active = 0u;
                    continue;
                }
            } else if (a->seat_or_idx < RVN_ENDLESS_MAX_SEATS && rt->coop_active) {
                ax = rt->coop.seats[a->seat_or_idx].nav.walker.x;
                ay = rt->coop.seats[a->seat_or_idx].nav.walker.y;
                az = rt->coop.seats[a->seat_or_idx].nav.walker.z;
            } else {
                a->active = 0u;
                continue;
            }
        } else if (combatants && a->seat_or_idx < combatant_count) {
            ax = combatants[a->seat_or_idx].x;
            ay = combatants[a->seat_or_idx].y;
            az = combatants[a->seat_or_idx].z;
        } else {
            a->active = 0u;
            continue;
        }
        int32_t nx = clamp_vfx_coord((int64_t)ax + a->off_x);
        int32_t ny = clamp_vfx_coord((int64_t)ay + a->off_y);
        int32_t nz = clamp_vfx_coord((int64_t)az + a->off_z);
        char tag[24];
        snprintf(tag, sizeof tag, "sp_anchor_%u", (unsigned)i);
        if (rvn_vfx_move_tag(vfx, tag, nx, ny, nz, 0) <= 0)
            a->active = 0u;
    }
}

void rvn_app_runtime_select_spell(struct rvn_app_runtime *rt, uint32_t variant_idx)
{
    if (!rt || !rt->campaign || rt->campaign->spells.variant_count == 0u)
        return;
    uint32_t n = rt->campaign->spells.variant_count;
    rt->selected_spell_variant = variant_idx % n;
    const struct rvn_spell_variant *v = &rt->campaign->spells.variants[rt->selected_spell_variant];
    snprintf(rt->toast, sizeof rt->toast, "Spell: %.64s", v->name[0] ? v->name : "Unknown");
    rt->toast_ticks = 36u;
}

void rvn_app_runtime_cycle_spell(struct rvn_app_runtime *rt, int32_t delta)
{
    if (!rt || !rt->campaign || rt->campaign->spells.variant_count == 0u)
        return;
    uint32_t n = rt->campaign->spells.variant_count;
    int64_t next = ((int64_t)rt->selected_spell_variant + delta) % (int64_t)n;
    if (next < 0) next += (int64_t)n;
    rvn_app_runtime_select_spell(rt, (uint32_t)next);
}

void rvn_app_runtime_stop_speech(struct rvn_app_runtime *rt)
{
    if (!rt || !rt->speech_voice_id)
        return;
    if (rt->audio_dev)
        rvn_audio_device_lock(rt->audio_dev);
    rvn_audio_mixer_stop(&rt->audio, rt->speech_voice_id);
    rt->speech_voice_id = 0u;
    if (rt->audio_dev)
        rvn_audio_device_unlock(rt->audio_dev);
}

uint32_t rvn_app_runtime_play_speech_mp3(struct rvn_app_runtime *rt, const char *dialog_tag)
{
    rvn_app_runtime_stop_speech(rt);
    if (!rt || !rt->audio_dev || !rt->cfg.data_dir || !dialog_tag || !*dialog_tag)
        return 0u;

    const char trim[] = " \"'";
    dialog_tag += strspn(dialog_tag, trim);
    size_t tag_len = strlen(dialog_tag);
    while (tag_len && strchr(trim, dialog_tag[tag_len - 1u]))
        --tag_len;
    char clean[96];
    if (!tag_len || tag_len >= sizeof clean)
        return 0u;
    memcpy(clean, dialog_tag, tag_len);
    clean[tag_len] = '\0';
    if (strpbrk(clean, "/\\") || strstr(clean, ".."))
        return 0u;
    for (size_t i = 0; i < tag_len; ++i) {
        if (iscntrl((unsigned char)clean[i]))
            return 0u;
    }

    if (!rt->speech_rvm_vfs) {
        struct rvn_vfs *vfs = calloc(1, sizeof *vfs);
        if (vfs) {
            rvn_vfs_init(vfs);
            if (rvn_vfs_mount_zip_under(vfs, rt->cfg.data_dir, "Modules/Ahkuilon.rvm") == RVN_VFS_OK ||
                rvn_vfs_mount_zip_under(vfs, rt->cfg.data_dir, "Ahkuilon.rvm") == RVN_VFS_OK) {
                rt->speech_rvm_vfs = vfs;
            } else {
                rvn_vfs_destroy(vfs);
                free(vfs);
            }
        }
    }

    const int has_ext = tag_len >= 4u && clean[tag_len - 4u] == '.' &&
                        tolower((unsigned char)clean[tag_len - 3u]) == 'm' &&
                        tolower((unsigned char)clean[tag_len - 2u]) == 'p' &&
                        clean[tag_len - 1u] == '3';
    char rel[160];
    snprintf(rel, sizeof rel, "Sound/english/%s%s", clean, has_ext ? "" : ".mp3");
    uint8_t *buf = NULL;
    size_t len = 0u;
    const int got = (rt->sfx_dir_vfs &&
                     rvn_vfs_read(rt->sfx_dir_vfs, rel, 4u << 20, &buf, &len) == RVN_VFS_OK) ||
                    (rt->speech_rvm_vfs &&
                     rvn_vfs_read(rt->speech_rvm_vfs, rel, 4u << 20, &buf, &len) == RVN_VFS_OK);
    if (!got || !buf) {
        free(buf);
        return 0u;
    }

    struct rvn_audio_clip clip = {0};
    enum rvn_audio_err decoded = rvn_audio_decode_mp3(buf, len, &clip);
    free(buf);
    if (decoded != RVN_AUDIO_OK || clip.frame_count == 0u) {
        rvn_audio_clip_free(&clip);
        return 0u;
    }

    uint64_t ticks = ((uint64_t)clip.frame_count * 30u + RVN_AUDIO_RATE - 1u) / RVN_AUDIO_RATE;
    if (ticks < 1u)
        ticks = 1u;
    if (ticks > 1800u)
        ticks = 1800u;

    rvn_audio_device_lock(rt->audio_dev);
    struct rvn_audio_clip old = rt->speech_clip;
    rt->speech_clip = clip;
    enum rvn_audio_err play_err = rvn_audio_mixer_play(&rt->audio, &rt->speech_clip, 240, 0, 0, &rt->speech_voice_id);
    if (play_err != RVN_AUDIO_OK)
        rt->speech_voice_id = 0u;
    rvn_audio_device_unlock(rt->audio_dev);
    rvn_audio_clip_free(&old);
    if (play_err != RVN_AUDIO_OK)
        return 0u;
    return (uint32_t)ticks;
}

static void play_effect_wav_internal(struct rvn_app_runtime *rt, const char *effect_name,
                                     uint8_t gain, int8_t pan)
{
    if (!rt || !rt->audio_dev || !rt->cfg.data_dir || !effect_name || !*effect_name)
        return;
    rvn_audio_device_lock(rt->audio_dev);
    for (uint32_t i = 0; i < rt->extra_sfx_count && i < RVN_APP_EXTRA_SFX_CAP; ++i) {
        if (strcasecmp(rt->extra_sfx_name[i], effect_name) == 0) {
            (void)rvn_audio_mixer_play(&rt->audio, &rt->extra_sfx[i], gain, pan, 0, NULL);
            rvn_audio_device_unlock(rt->audio_dev);
            return;
        }
    }
    rvn_audio_device_unlock(rt->audio_dev);
    for (uint32_t i = 0; i < rt->sfx_miss_count; ++i) {
        if (strcasecmp(rt->sfx_miss_name[i], effect_name) == 0)
            return;
    }

    char rel[128];
    const int has_ext = strstr(effect_name, ".wav") != NULL || strstr(effect_name, ".WAV") != NULL;
    snprintf(rel, sizeof rel, has_ext ? "Sound/effects/%s" : "Sound/effects/%s.wav", effect_name);
    uint8_t *buf = NULL;
    size_t len = 0;
    const int got = (rt->sfx_dir_vfs &&
                     rvn_vfs_read(rt->sfx_dir_vfs, rel, 2u << 20, &buf, &len) == RVN_VFS_OK) ||
                    (rt->sfx_rvr_vfs &&
                     rvn_vfs_read(rt->sfx_rvr_vfs, rel, 2u << 20, &buf, &len) == RVN_VFS_OK);
    struct rvn_audio_clip clip = {0};
    const int decoded = got && buf && rvn_audio_decode_wav(buf, len, &clip) == RVN_AUDIO_OK;
    free(buf);
    if (!decoded) {
        rvn_audio_clip_free(&clip);
        const uint32_t miss = rt->sfx_miss_cursor % RVN_APP_SFX_MISS_CAP;
        snprintf(rt->sfx_miss_name[miss], sizeof rt->sfx_miss_name[miss], "%.31s", effect_name);
        ++rt->sfx_miss_cursor;
        if (rt->sfx_miss_count < RVN_APP_SFX_MISS_CAP)
            ++rt->sfx_miss_count;
        return;
    }

    struct rvn_audio_clip old_clip = {0};
    uint32_t slot;
    rvn_audio_device_lock(rt->audio_dev);
    if (rt->extra_sfx_count < RVN_APP_EXTRA_SFX_CAP) {
        slot = rt->extra_sfx_count++;
    } else {
        slot = rt->extra_sfx_evict % RVN_APP_EXTRA_SFX_CAP;
        uint32_t off;
        for (off = 0u; off < RVN_APP_EXTRA_SFX_CAP; ++off) {
            uint32_t cand = (rt->extra_sfx_evict + off) % RVN_APP_EXTRA_SFX_CAP;
            uint32_t i;
            for (i = 0u; i < RVN_AUDIO_MAX_VOICES; ++i) {
                const struct rvn_audio_voice *v = &rt->audio.voices[i];
                if (v->active && v->clip == &rt->extra_sfx[cand])
                    break;
            }
            if (i == RVN_AUDIO_MAX_VOICES) {
                slot = cand;
                break;
            }
        }
        if (off == RVN_APP_EXTRA_SFX_CAP) {
            for (uint32_t i = 0u; i < RVN_AUDIO_MAX_VOICES; ++i) {
                struct rvn_audio_voice *v = &rt->audio.voices[i];
                if (v->clip == &rt->extra_sfx[slot]) {
                    v->active = 0;
                    v->clip = NULL;
                }
            }
        }
        old_clip = rt->extra_sfx[slot];
        rt->extra_sfx_evict = (slot + 1u) % RVN_APP_EXTRA_SFX_CAP;
    }
    rt->extra_sfx[slot] = clip;
    snprintf(rt->extra_sfx_name[slot], sizeof rt->extra_sfx_name[slot], "%.31s", effect_name);
    (void)rvn_audio_mixer_play(&rt->audio, &rt->extra_sfx[slot], gain, pan, 0, NULL);
    rvn_audio_device_unlock(rt->audio_dev);
    rvn_audio_clip_free(&old_clip);
}

void rvn_app_runtime_play_effect_wav(struct rvn_app_runtime *rt, const char *effect_name)
{
    play_effect_wav_internal(rt, effect_name, 210, 0);
}

void rvn_app_runtime_play_effect_wav_at(struct rvn_app_runtime *rt, const char *effect_name,
                                       int32_t dx, int32_t dy, int32_t max_dist, uint8_t base_gain)
{
    uint8_t gain;
    int8_t pan;
    rvn_audio_compute_spatial(dx, dy, max_dist, base_gain, &gain, &pan);
    if (gain == 0u)
        return;
    play_effect_wav_internal(rt, effect_name, gain, pan);
}

static int str_contains_ci(const char *hay, const char *needle)
{
    for (; *hay; hay++) {
        const char *h = hay, *n = needle;
        while (*h && *n && tolower((unsigned char)*h) == tolower((unsigned char)*n)) {
            h++;
            n++;
        }
        if (!*n) return 1;
    }
    return !*needle;
}

void rvn_app_runtime_sync_area_music(struct rvn_app_runtime *rt, const char *area_name)
{
    if (!rt || !area_name || !*area_name)
        return;
    if (strcmp(rt->music_area, area_name) == 0)
        return;

    snprintf(rt->music_area, sizeof rt->music_area, "%s", area_name);
    const struct rvn_audio_area_playlist *pl =
        rvn_audio_find_area_playlist(rt->area_music, area_name);
    uint8_t wet = 0u, decay = 0u;
    if (pl)
        rvn_audio_eax_reverb_params(pl->audio_env, &wet, &decay);
    else if (str_contains_ci(area_name, "cave") || str_contains_ci(area_name, "crypt") ||
             str_contains_ci(area_name, "dungeon") || str_contains_ci(area_name, "mine") || str_contains_ci(area_name, "sewer"))
        rvn_audio_eax_reverb_params(8, &wet, &decay);
    else if (str_contains_ci(area_name, "keep") || str_contains_ci(area_name, "castle") ||
             str_contains_ci(area_name, "temple") || str_contains_ci(area_name, "hall") || str_contains_ci(area_name, "tomb"))
        rvn_audio_eax_reverb_params(5, &wet, &decay);
    rvn_audio_device_lock(rt->audio_dev);
    rvn_audio_mixer_set_reverb(&rt->audio, wet, decay);
    rvn_audio_device_unlock(rt->audio_dev);

    if (!rt->cfg.data_dir || !pl || pl->track_count == 0u || pl->tracks[0] == 0u)
        return;
    const uint32_t track_no = pl->tracks[0];
    if (track_no == rt->music_track_no && rt->music_slot_open[rt->music_active_slot])
        return;

    char rel[64];
    if (rvn_audio_track_filename(track_no, rel, sizeof rel) != 0)
        return;
    int path_len = snprintf(NULL, 0, "%s/%s", rt->cfg.data_dir, rel);
    if (path_len <= 0)
        return;
    char *full = malloc((size_t)path_len + 1u);
    if (!full)
        return;
    snprintf(full, (size_t)path_len + 1u, "%s/%s", rt->cfg.data_dir, rel);

    const uint8_t next = (uint8_t)(rt->music_active_slot ^ 1u);
    if (rt->music_slot_open[next]) {
        rvn_audio_device_lock(rt->audio_dev);
        if (rvn_audio_mixer_music_fading(&rt->audio) &&
            rt->audio.music_fade_from == &rt->music_streams[next]) {
            rvn_audio_mixer_set_music(&rt->audio, rt->music_slot_open[rt->music_active_slot]
                ? &rt->music_streams[rt->music_active_slot] : NULL);
        }
        rvn_audio_device_unlock(rt->audio_dev);
        rvn_audio_stream_close(&rt->music_streams[next]);
        rt->music_slot_open[next] = 0u;
    }
    rvn_audio_stream_init(&rt->music_streams[next]);
    if (rvn_audio_stream_open_ogg_file(&rt->music_streams[next], full, 1) == RVN_AUDIO_OK) {
        rvn_audio_device_lock(rt->audio_dev);
        rvn_audio_mixer_crossfade_music(&rt->audio, &rt->music_streams[next],
                                       (RVN_AUDIO_RATE * 2u) / 5u);
        rt->music_slot_open[next] = 1u;
        rt->music_active_slot = next;
        rt->music_track_no = track_no;
        rvn_audio_device_unlock(rt->audio_dev);
    }
    free(full);
}
