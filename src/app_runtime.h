/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_APP_RUNTIME_H
#define RVN_APP_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#include "ai/ai.h"
#include "audio/audio.h"
#include "fmt/smk.h"
#include "input/input.h"
#include "render/render.h"
#include "render/sprite.h"
#include "render/vfx.h"
#include "sim/campaign.h"
#include "sim/combat.h"
#include "sim/coop.h"
#include "sim/endless.h"
#include "sim/item.h"
#include "sim/mp.h"
#include "sim/nav.h"
#include "sim/persist.h"
#include "sim/spell.h"
#include "sim/walkmap.h"
#include "sim/world.h"
#include "ui/screen.h"
#include "ui/ui.h"
#include "vfs/vfs.h"

#define RVN_APP_MAX_NPCS 64u
#define RVN_APP_MAX_PENDING_SPELLS 8u
#define RVN_APP_EXTRA_SFX_CAP 64u
#define RVN_APP_SFX_MISS_CAP 32u

enum rvn_app_seat_archetype {
    RVN_APP_HERO_LOCKE = 0,
    RVN_APP_HERO_NAVARRO = 1,
    RVN_APP_HERO_MORGANNA = 2,
    RVN_APP_HERO_BAYNE = 3
};

enum rvn_app_save_op {
    RVN_APP_SAVE_OP_NONE = 0,
    RVN_APP_SAVE_OP_SAVE = 1,
    RVN_APP_SAVE_OP_LOAD = 2
};

struct rvn_hud_art;
struct rvn_vfx_system;

struct rvn_app_pending_spell {
    uint8_t active;
    uint8_t seat;
    uint32_t variant_idx;
    int32_t tx, ty, radius, max_hits;
    int32_t target_idx;
    uint8_t has_target_identity;
    uint32_t target_world_entity;
    int32_t target_char_idx;
    char target_name[48];
    uint32_t delay_ticks;
    uint32_t interval_ticks;
    uint32_t remaining_pulses;
    int64_t bonus_damage;
};

struct rvn_app_vfx_anchor {
    uint8_t active;
    uint8_t is_seat;
    uint8_t attach_multiple;
    uint32_t seat_or_idx;
    uint32_t variant_idx;
    int32_t off_x, off_y, off_z;
};

enum rvn_app_sfx {
    RVN_SFX_SWING = 0,
    RVN_SFX_HIT,
    RVN_SFX_BLOCK,
    RVN_SFX_CAST,
    RVN_SFX_STEP,
    RVN_SFX_DRAW,
    RVN_SFX_COUNT
};

struct rvn_app_live_cfg {
    int enable_menu;
    enum rvn_screen_id initial_screen;
    uint32_t coop_seats; /* 1..4 */
    int endless_on;
    int endless_hardcore;
    enum rvn_endless_tier endless_tier;
    uint32_t endless_players_n;
    uint32_t abyssal_depth;
    const char *data_dir;
    const char *endless_module_path;
    const char *save_dir;
    const char *movie_path;
    uint32_t tick_rate_hz;
    int versus_on; /* 0 off, 1 local PK all, 2 selectable PK */
    const char *mp_module_path;
};

struct rvn_app_runtime {
    struct rvn_app_live_cfg cfg;
    struct rvn_screen_mgr screen;
    struct rvn_campaign *campaign;
    uint32_t campaign_gen;
    const struct rvn_char_catalog *char_catalog; /* Borrowed, read-only. */
    struct rvn_coop_world coop;
    struct rvn_combatant coop_combatants[RVN_ENDLESS_MAX_SEATS];
    int coop_active;
    struct rvn_mp_session mp;
    struct rvn_chr mp_chr_templates[RVN_MP_SEATS];
    uint8_t mp_chr_template_valid[RVN_MP_SEATS];
    int mp_active;
    uint8_t versus_pking;
    uint8_t versus_p1_sync_pending;
    uint8_t versus_p1_preserve_effects;
    uint8_t versus_p1_name_sync_pending;
    uint8_t versus_p1_nav_sync_pending;
    uint8_t p1_coop_revive_pending;
    struct rvn_combatant pre_versus_seats[RVN_MP_SEATS];
    uint8_t has_pre_versus_p1;
    uint8_t has_pre_versus_coop;
    uint8_t p1_coop_restore_pending;
    uint32_t seat_kills[RVN_MP_SEATS], seat_deaths[RVN_MP_SEATS];
    uint32_t seat_respawn_ticks[RVN_MP_SEATS];
    uint8_t seat_pvp_ko_mask;
    struct rvn_combat_rules last_combat_rules;
    uint8_t has_last_combat_rules;
    const struct rvn_walkmap *live_walkmap; /* Borrowed alongside char_catalog. */
    int require_module_level;
    struct rvn_nav_actor live_spawn_nav;
    uint8_t has_live_spawn;
    int32_t seat_move_x[RVN_ENDLESS_MAX_SEATS];
    int32_t seat_move_y[RVN_ENDLESS_MAX_SEATS];

    struct rvn_ai_agent ai_agents[RVN_APP_MAX_NPCS];
    uint8_t ai_valid[RVN_APP_MAX_NPCS];
    uint32_t ai_placement_idx[RVN_APP_MAX_NPCS];
    uint32_t npc_combatant_idx[RVN_APP_MAX_NPCS];
    uint32_t tracked_npc_count;

    struct rvn_endless_gate_result gate;
    struct rvn_endless_loot_db loot_db;
    struct rvn_endless_template_pool pool;
    struct rvn_endless_floor floor;
    struct rvn_endless_session session;
    struct rvn_endless_char hero[RVN_ENDLESS_MAX_SEATS];
    struct rvn_endless_combat_mods seat_gear_mods[RVN_ENDLESS_MAX_SEATS];
    struct rvn_endless_mastery_bonus seat_mastery_bonus[RVN_ENDLESS_MAX_SEATS];
    struct rvn_endless_fallen_entry fallen_sample[4];
    uint32_t fallen_sample_count;
    uint8_t pending_hc_death_mask;
    struct rvn_endless_fallen_entry pending_hc_entries[RVN_ENDLESS_MAX_SEATS];
    uint32_t npc_elite_mods[RVN_APP_MAX_NPCS];
    uint8_t npc_rarity[RVN_APP_MAX_NPCS];
    int endless_ready;
    int abyssal_installed;

    struct rvn_audio_mixer audio;
    struct rvn_audio_device *audio_dev;
    struct rvn_hud_art *hud_art;
    struct rvn_audio_area_map *area_music;
    struct rvn_audio_stream music_streams[2];
    uint8_t music_slot_open[2];
    uint8_t music_active_slot;
    uint32_t music_track_no;
    char music_area[RVN_AUDIO_NAME_CAP];
    struct rvn_audio_clip sfx[RVN_SFX_COUNT];
    uint8_t sfx_loaded[RVN_SFX_COUNT];
    struct rvn_vfx_spawn_params pending_vfx[16];
    uint32_t pending_vfx_count;
    struct rvn_app_vfx_anchor vfx_anchors[16];
    uint32_t vfx_anchor_evict;
    uint32_t selected_spell_variant;
    struct rvn_audio_clip extra_sfx[RVN_APP_EXTRA_SFX_CAP];
    char extra_sfx_name[RVN_APP_EXTRA_SFX_CAP][32];
    uint32_t extra_sfx_count;
    uint32_t extra_sfx_evict;
    char sfx_miss_name[RVN_APP_SFX_MISS_CAP][32];
    uint32_t sfx_miss_count;
    uint32_t sfx_miss_cursor;
    struct rvn_vfs *sfx_dir_vfs;
    struct rvn_vfs *sfx_rvr_vfs;
    struct rvn_vfs *speech_rvm_vfs;
    struct rvn_audio_clip speech_clip;
    uint32_t speech_voice_id;
    struct rvn_smk *movie;
    uint8_t *movie_rgba;
    uint32_t movie_w, movie_h;
    uint64_t movie_frame_us, movie_accum_us;
    int movie_active_intro;
    struct rvn_audio_movie_buf *movie_pcm;
    uint32_t movie_audio_track;
    uint8_t movie_has_audio;

    enum rvn_app_save_op pending_save_op;
    uint32_t pending_save_slot;
    char toast[96];
    uint32_t toast_ticks;
    uint32_t seat_spell_cooldown[RVN_ENDLESS_MAX_SEATS];
    struct rvn_combatant *saved_roster;
    uint32_t saved_roster_count;
    struct rvn_combatant saved_coop_roster[RVN_ENDLESS_MAX_SEATS];
    int has_saved_roster;
    uint32_t last_player_hits_landed;
    int32_t *prev_combatant_hp;
    uint32_t prev_combatant_count;
    struct rvn_combatant *combat_scratch;
    uint32_t combat_scratch_cap;
    uint64_t last_combat_step_tick;
    uint64_t total_procs;
    struct rvn_app_pending_spell pending_spells[RVN_APP_MAX_PENDING_SPELLS];
    uint64_t runtime_digest;
    char pending_player_summon[48];
    uint8_t pending_player_teleport; /* 1=short forward teleport, 2=recall to Keep */
    int32_t pending_special_mana_cost;
};

/* Create the runtime for the given configuration and viewport. */
struct rvn_app_runtime *rvn_app_runtime_create(const struct rvn_app_live_cfg *cfg,
                                               int vw, int vh);

/* Release the runtime and its owned resources. */
void rvn_app_runtime_destroy(struct rvn_app_runtime *rt);
int rvn_app_runtime_flush_pending_deaths(struct rvn_app_runtime *rt);

/* Initialize world-dependent state and report failures through err_buf. */
int rvn_app_runtime_init_world(struct rvn_app_runtime *rt,
                               const struct rvn_world *world_opt,
                               const struct rvn_walkmap *wm_opt,
                               const struct rvn_catalog *cat_opt,
                               const struct rvn_char_catalog *chars_opt,
                               const struct rvn_nav_actor *spawn_nav_opt,
                               int audio_enable, char *err_buf, size_t err_cap);

int rvn_app_runtime_prepare_abyssal_floor(struct rvn_app_runtime *rt,
                                         struct rvn_world *world,
                                         struct rvn_walkmap *walkmap,
                                         const struct rvn_catalog *cat_opt,
                                         struct rvn_nav_actor *nav_opt,
                                         char *err_buf, size_t err_cap);

/* Report whether the active menu blocks gameplay. */
int rvn_app_runtime_menu_blocks_gameplay(const struct rvn_app_runtime *rt);

/* Dispatch a command to the runtime. */
int rvn_app_runtime_handle_cmd(struct rvn_app_runtime *rt, const struct rvn_cmd *cmd,
                               struct rvn_combatant *combatants,
                               uint32_t combatant_count,
                               struct rvn_nav_actor *nav_opt, struct rvn_rng *rng);

/* Dispatch a pointer event to the runtime. */
int rvn_app_runtime_handle_pointer(struct rvn_app_runtime *rt, int32_t x, int32_t y,
                                   enum rvn_dev_kind kind, int pressed);

/* Advance runtime state by one fixed tick. */
void rvn_app_runtime_tick(struct rvn_app_runtime *rt, uint64_t tick_index,
                          const struct rvn_walkmap *wm_opt,
                          struct rvn_combatant *combatants, uint32_t combatant_count,
                          const struct rvn_char_catalog *chars_opt,
                          struct rvn_nav_actor *nav_opt, struct rvn_rng *rng);

/* Advance combat for seat 0, NPCs, and active co-op seats together. */
void rvn_app_runtime_step_combat(struct rvn_app_runtime *rt, uint64_t tick_index,
                                 struct rvn_combatant *combatants,
                                 uint32_t combatant_count,
                                 const struct rvn_combat_rules *rules,
                                 const struct rvn_char_catalog *chars,
                                 struct rvn_rng *rng);

/* Apply runtime overlays to the world sprites. */
void rvn_app_runtime_apply_overlays(const struct rvn_app_runtime *rt,
                                    struct rvn_world_sprite *sprites,
                                    uint32_t sprite_count,
                                    const struct rvn_combatant *combatants,
                                    uint32_t combatant_count);

/* Draw the runtime UI into the frame. */
void rvn_app_runtime_draw_ui(const struct rvn_app_runtime *rt, struct rvn_frame *fb,
                             const struct rvn_ui_font *font_opt,
                             uint32_t vw, uint32_t vh);

/* Write a quick save to path. */
int rvn_app_runtime_quick_save(struct rvn_app_runtime *rt,
                               const struct rvn_combatant *combatants, uint32_t combatant_count,
                               const struct rvn_nav_actor *nav_opt, const char *path);

/* Restore a quick save atomically. Active Abyssal floors require world and walkmap targets. */
int rvn_app_runtime_export_retail_sav(const struct rvn_app_runtime *rt, const char *path);
int rvn_app_runtime_import_retail_sav(struct rvn_app_runtime *rt, const char *path);
int rvn_app_runtime_export_retail_sav_live(const struct rvn_app_runtime *rt,
    const struct rvn_combatant *combatants, uint32_t combatant_count,
    const struct rvn_nav_actor *nav_opt, const char *path);
/* Returns 0 on same-level success, 1 on level change (rebuild the world view
 * and combatant roster, then call rvn_app_runtime_apply_combat_roster), or -1 on error. */
int rvn_app_runtime_import_retail_sav_live(struct rvn_app_runtime *rt, struct rvn_world *world_opt,
    struct rvn_walkmap *wm_opt, const struct rvn_catalog *cat_opt,
    struct rvn_combatant *combatants, uint32_t combatant_count,
    struct rvn_nav_actor *nav_opt, const char *path);
int rvn_app_runtime_export_retail_chr(const struct rvn_app_runtime *rt, const char *path);
int rvn_app_runtime_import_retail_chr(struct rvn_app_runtime *rt, const char *path);
int rvn_app_runtime_export_retail_chr_live(const struct rvn_app_runtime *rt,
    const struct rvn_combatant *combatants, uint32_t combatant_count,
    const struct rvn_nav_actor *nav_opt, const char *path);
/* Imports a portable retail .chr character (name, stats, skills, resources, inventory)
 * into the active campaign; when nav != NULL the live map level and player position are preserved. */
int rvn_app_runtime_import_retail_chr_live(struct rvn_app_runtime *rt,
    struct rvn_combatant *combatants, uint32_t combatant_count,
    struct rvn_nav_actor *nav_opt, const char *path);
int rvn_app_runtime_versus_set_pk_opt_in(struct rvn_app_runtime *rt, uint8_t seat, int opt_in);
int rvn_app_runtime_versus_loot_corpse(struct rvn_app_runtime *rt, uint8_t looter_seat,
                                       uint8_t dead_seat);
int rvn_app_runtime_quick_load(struct rvn_app_runtime *rt,
                               struct rvn_world *world_opt,
                               struct rvn_walkmap *wm_opt,
                               const struct rvn_catalog *cat_opt,
                               struct rvn_combatant *combatants, uint32_t combatant_count,
                               struct rvn_nav_actor *nav_opt, const char *path);

/* Process a queued menu operation. Returns -1 on failure, 0 for no op or save,
 * 1 for a successful load, or 2 if the load also changed the world. */
int rvn_app_runtime_process_save_op(struct rvn_app_runtime *rt,
                                    struct rvn_world *world_opt,
                                    struct rvn_walkmap *wm_opt,
                                    const struct rvn_catalog *cat_opt,
                               struct rvn_combatant *combatants, uint32_t combatant_count,
                                    struct rvn_nav_actor *nav_opt);

/* Reapply the last loaded roster after rebuilding the live combatants. */
void rvn_app_runtime_apply_combat_roster(struct rvn_app_runtime *rt,
                                        struct rvn_combatant *combatants, uint32_t combatant_count);

/* Return the current runtime digest. */
uint64_t rvn_app_runtime_digest(const struct rvn_app_runtime *rt);

/* Sync area OGG music track for the given world area name (safe if absent). */
void rvn_app_runtime_sync_area_music(struct rvn_app_runtime *rt, const char *area_name);

/* Trigger a loaded combat/spell/footstep sound effect via the software mixer. */
void rvn_app_runtime_play_sfx(struct rvn_app_runtime *rt, enum rvn_app_sfx sfx);

/* Play a retail dialogue voice clip (Sound/english/<tag>.mp3) if present.
 * Stops any prior speech line first. Returns clip duration in 30 Hz ticks (0 if unavailable). */
uint32_t rvn_app_runtime_play_speech_mp3(struct rvn_app_runtime *rt, const char *dialog_tag);
/* Stop any currently playing dialogue speech voice line. */
void rvn_app_runtime_stop_speech(struct rvn_app_runtime *rt);

int rvn_app_runtime_cast_npc_spell(struct rvn_app_runtime *rt,
                                   struct rvn_combatant *caster,
                                   struct rvn_combatant *target,
                                   const char *spell_name,
                                   const struct rvn_char_catalog *chars,
                                   struct rvn_rng *rng,
                                   char *out_summon_char, size_t summon_cap);

/* Play an SMK movie by filename or relative path (searching data_dir and Disk2/). */
int rvn_app_runtime_play_movie(struct rvn_app_runtime *rt, const char *filename_or_path);

void rvn_app_runtime_queue_vfx(struct rvn_app_runtime *rt,
                               const struct rvn_vfx_spawn_params *params);
int rvn_app_runtime_pop_vfx(struct rvn_app_runtime *rt, struct rvn_vfx_spawn_params *out);
void rvn_app_runtime_sync_vfx(struct rvn_app_runtime *rt, struct rvn_vfx_system *vfx,
                              const struct rvn_combatant *combatants, size_t combatant_count,
                              const struct rvn_nav_actor *nav_opt);
void rvn_app_runtime_select_spell(struct rvn_app_runtime *rt, uint32_t variant_idx);
void rvn_app_runtime_cycle_spell(struct rvn_app_runtime *rt, int32_t delta);
void rvn_app_runtime_play_effect_wav(struct rvn_app_runtime *rt, const char *effect_name);
void rvn_app_runtime_play_effect_wav_at(struct rvn_app_runtime *rt, const char *effect_name,
                                       int32_t dx, int32_t dy, int32_t max_dist, uint8_t base_gain);

#endif
