/* SPDX-License-Identifier: GPL-3.0-or-later */
/* revenantport entry point (L0-2..L0-5): CLI, settings INI, logging, SDL2
 * window, fixed-tick run loop, the render present path, the input pipeline
 * (multi-seat registry, bindings, menus-only touch) and the determinism
 * gate (--replay: same scripted inputs => identical sim digest, D-009/D-010).
 * Game code and data arrive with later slices; the L0-1 component banner
 * lives on in tests/test_components.c. */
#include <inttypes.h>
#include <ctype.h>
#include <limits.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <SDL.h>

#include "ai/ai.h"
#include "app_runtime.h"
#include "core/core.h"
#include "core/version.h"
#include "fmt/cgsr.h"
#include "input/input.h"
#include "platform/platform.h"
#include "render/actor3d.h"
#include "render/render.h"
#include "render/sprite.h"
#include "render/vfx.h"
#include "ui/hud_art.h"
#include "sim/boss.h"
#include "sim/catalog.h"
#include "sim/combat.h"
#include "sim/campaign.h"
#include "sim/script.h"
#include "sim/nav.h"
#include "sim/sim.h"
#include "sim/walkmap.h"
#include "sim/world.h"
#include "ui/ui.h"
#include "vfs/vfs.h"

static void usage(FILE *out)
{
  fputs("revenantport — clean-room Revenant port\n\n"
        "usage: revenantport [--ticks N | --replay N] [--settings PATH]\n"
        "                    [--data DIR] [--level N] [--spawn LOCATION]\n"
        "                    [--log-level L] [--help] [--version]\n"
        "  --ticks N        run exactly N ticks headless (virtual clock), then exit\n"
        "  --replay N       determinism gate: run a fixed scripted input stream\n"
        "                   twice, print the FNV-1a/64 sim digest — identical\n"
        "                   inputs must yield an identical digest (MATCH)\n"
        "  --data DIR       load and render an installed world\n"
        "  --level N        level 0..9999 (requires --data, default: spawn level or 0)\n"
        "  --spawn LOCATION walk from a named location (requires --data)\n"
        "  --spawn-pos X,Y,Z override spawn coordinates (with --level or --spawn)\n"
        "  --settings PATH  settings INI (default: ./revenant.ini)\n"
        "  --log-level L    trace|debug|info|warn|error|off (overrides the INI)\n"
        "  --menu           open the main menu\n"
        "  --screen NAME    main|endless|altar|stash|mastery|challenge|fallen|mp|pause\n"
        "  --coop N         1..4 local seats (requires --data and a spawn)\n"
        "  --endless        enable Endless Mode (requires --data)\n"
        "  --endless-module PATH  load an Endless module\n"
        "  --endless-tier NAME    normal|nightmare|hell\n"
        "  --sword          equip sword stance & combos at spawn\n"
        "  --hardcore       enable Endless hardcore rules (requires --save-dir)\n"
        "  --players N      Endless player scaling, 1..8\n"
        "  --abyssal-depth N  Endless depth, 1..1000000\n"
        "  --save-dir DIR   runtime save directory\n"
        "  --movie PATH     play an intro movie\n"
        "\n"
        "settings INI: [video] renderer = auto|gles2|sw picks the present\n"
        "backend (default auto: GLES2 with software/null fallback)\n"
        "[input] bind.<kind>.<code> = <action> overlays the default bindings\n"
        "(kind: kb|mouse|pad|axis|touch — axis = pad axes; touch carries\n"
        "menu actions only)\n",
        out);
}

enum { RVN_PREFETCH_CAP = 48 };
enum { RVN_MAX_DYNAMIC_SUMMONS = 16u };
enum { RVN_LEVEL_FADE_TICKS = 12u };
enum { RVN_FOG_MAX_VM_ROWS = 2048u };

#define RVN_MAIN_SPRITE_CACHE_BYTES (22u * 1024u * 1024u)
#define RVN_MAIN_SPRITE_STAGING_BYTES (42u * 1024u * 1024u)
#define RVN_MAIN_CGSR_META_BYTES \
  ((size_t)RVN_CGSR_MAX_STATES * sizeof(struct rvn_cgsr_state) + \
   (size_t)RVN_CGSR_MAX_OFFSETS * sizeof(struct rvn_cgsr_bitmap))

#define RVN_MAIN_CGSR_PARSE_SCRATCH_BYTES \
  ((size_t)RVN_CGSR_MAX_STATES * ((size_t)RVN_CGSR_MAX_OFFSETS + 1u) * sizeof(uint16_t))

_Static_assert((size_t)RVN_MAIN_SPRITE_CACHE_BYTES +
                   (size_t)RVN_MAIN_SPRITE_STAGING_BYTES <=
               (size_t)RVN_SPRITE_MAX_BUDGET_BYTES,
               "sprite cache plus async staging must fit within 64 MiB budget");
_Static_assert(2u * (size_t)RVN_CGSR_MAX_BYTES + RVN_MAIN_CGSR_META_BYTES +
                   RVN_MAIN_CGSR_PARSE_SCRATCH_BYTES <=
               (size_t)RVN_MAIN_SPRITE_STAGING_BYTES,
               "async staging must fit peak CGSR parse buffers");
_Static_assert((size_t)RVN_MAIN_SPRITE_CACHE_BYTES + (size_t)RVN_CGSR_MAX_BYTES +
                   RVN_MAIN_CGSR_META_BYTES <=
               (size_t)RVN_MAIN_SPRITE_STAGING_BYTES,
               "async staging must fit max sprite RGBA/Z plus CGSR decode buffers");

struct prefetch_job {
  char path[RVN_SPRITE_PATH_MAX];
  struct rvn_sprite_bound *bound;
  size_t pixel_bytes;
  size_t raw_bytes;
  uint8_t want_pixels;
  uint8_t stat_done;
  uint8_t lookahead;
};

struct prefetch_done {
  char path[RVN_SPRITE_PATH_MAX];
  struct rvn_sprite_bound *bound;
  struct rvn_sprite_decoded decoded;
  uint8_t lookahead;
};

struct sprite_loader_arg {
  struct sprite_loader *loader;
  uint32_t id;
};

struct sprite_loader {
  struct rvn_mutex *mu;
  struct rvn_cond *cv;
  struct rvn_thread *threads[2];
  struct sprite_loader_arg args[2];
  const struct rvn_vfs *vfs;
  size_t max_sprite_bytes;
  size_t staging_budget;
  int stop;
  char inflight_path[2][RVN_SPRITE_PATH_MAX];
  struct prefetch_job pending[RVN_PREFETCH_CAP];
  uint32_t pending_count;
  struct prefetch_done done[RVN_PREFETCH_CAP];
  uint32_t done_count;
  size_t done_bytes;
  size_t inflight_bytes;
  size_t adopting_bytes;
};

static size_t loader_live_bytes(const struct sprite_loader *l)
{
  return l->done_bytes + l->inflight_bytes + l->adopting_bytes;
}

struct actor_frames {
  char last_good_key[RVN_SPRITE_PATH_MAX], pending_key[RVN_SPRITE_PATH_MAX];
  struct rvn_sprite_bound last_good_bound, pending_bound;
};

struct npc_render_slot {
  struct rvn_ai_agent ai;
  uint8_t allied_to_player;
  uint8_t script_ai_disabled;
  uint8_t in_combat_stance;
  uint8_t incidentals_off;
  uint8_t strafe_ticks;
  int8_t strafe_dir;
  int32_t home_x, home_y, home_z;
  int32_t prev_hp;
  int32_t prev_foley_hp;
  uint8_t prev_combat_state;
  uint32_t prev_hits_blocked;
  uint16_t incidental_ticks;
  int32_t forced_target_idx;
  int32_t current_target_idx;
  int32_t last_seen_x, last_seen_y;
  uint8_t has_last_seen;
  uint32_t retreat_ticks, alert_ticks, bow_wait_ticks, repath_ticks;
  struct rvn_nav_actor ai_nav;
  uint32_t cooldown, placement_idx, magic_cooldown;
  uint8_t cast_pending;
  uint8_t cast_ticks;
  int32_t cast_target_idx;
  char cast_spell[32];
  uint8_t deferred_knockback_ticks;
  int32_t summon_owner;
  char imagery_base[128], combat_key[RVN_SPRITE_PATH_MAX];
  struct rvn_sprite_bound combat_bound;
  struct actor_frames frames;
  struct rvn_actor3d_slot actor_slot;
  int32_t prev_x, prev_y, prev_z;
  uint8_t prev_pos_valid;
  float move_ramp, move_accum;
  float target_yaw;
  uint8_t target_yaw_init;
  uint8_t is_actor3d;
  uint8_t moving;
  uint8_t script_passive;
  uint8_t script_aggressive;
  uint8_t script_deleted;
  uint8_t script_invisible;
  uint8_t script_walk_active;
  uint8_t script_walk_blocking;
  uint16_t script_walk_timeout;
  int32_t script_walk_x, script_walk_y;
  char script_anim[32];
  uint32_t script_anim_ticks;
  uint8_t script_fade_alpha;
};

struct flame_fx {
  int32_t x, y, z;
  uint32_t phase;
};

struct sector_cell {
  int32_t sx, sy;
  int32_t min_x, max_x, min_y, max_y;
  int32_t min_z, max_z;
  int32_t pad_l, pad_r, pad_u, pad_d;
  uint32_t start, count;
};

/* L0-3 present path state: 640x480 logical presentation (ARCHITECTURE.md),
 * composed deterministically and pushed through the active backend. */
enum pending_game_act_kind {
  PACT_NONE = 0, PACT_ATTACK, PACT_BLOCK, PACT_BLOCK_RELEASE, PACT_BOW, PACT_CAST_SPELL,
  PACT_INTERACT, PACT_LOOT_NEARBY, PACT_LOOT_AT, PACT_BAG_USE, PACT_BAG_EQUIP, PACT_UNEQUIP,
  PACT_BAG_DROP, PACT_TRAIN_STAT, PACT_TRAIN_SKILL, PACT_TALISMAN_CAST, PACT_DEATH_ACTION
};
struct pending_game_act { enum pending_game_act_kind kind; int32_t a, b; uint32_t u; char text[8]; };

static struct render_ctx {
  SDL_Keycode block_key, block_hold_sym;
  struct pending_game_act pending_acts[16];
  uint32_t pending_act_count;
  struct blood_decal { uint8_t active, fatal; int32_t x, y, z; uint8_t radius; } blood_decals[32];
  uint32_t blood_decal_cursor;
  struct ground_loot_slot {
    uint8_t active;
    int32_t x, y, z;
    uint32_t type_id, count, gold;
    int32_t world_entity, drop_id;
    char label[48];
  } *ground_loot;
  size_t ground_loot_count, ground_loot_cap;
  struct world_chest_slot {
    uint8_t active, opened;
    int32_t world_entity, x, y, z;
    struct rvn_container box;
    uint8_t item_orig_slot[RVN_INV_CAP];
    char label[48];
  } *chests;
  size_t chest_count, chest_cap;
  struct rvn_app_runtime *runtime;
  struct rvn_present *pres;
  struct rvn_frame fb;
  struct rvn_frame hud_fb;
  int gpu_world_disabled;
  int32_t mouse_fb_x, mouse_fb_y;
  uint8_t mouse_in_window, drag_pending, drag_active, drag_from_equip;
  int32_t drag_start_x, drag_start_y, drag_slot;
  uint32_t drag_type_id;
  char drag_label[64];
  struct rvn_scene scene;
  int world_active;
  int headless;
  int have_spawn;
  uint8_t start_with_sword;
  struct rvn_ui_font hud_font;
  int have_hud_font;
  struct rvn_combat_rules combat_rules;
  struct rvn_char_catalog char_catalog;
  struct rvn_combatant *combatants;
  uint32_t combatant_count, combatant_cap, base_combatant_count;
  uint8_t *boss_masks;
  uint32_t boss_masks_cap;
  struct rvn_boss_system boss_sys;
  uint32_t *entity_placement_idx;
  int32_t *placement_to_entity;
  int32_t *placement_to_npc;
  uint32_t placement_to_entity_cap;
  int32_t *entity_script_state;
  uint8_t *entity_loot_hidden;
  int8_t *entity_script_locked;
  const char **entity_orig_imagery;
  struct rvn_sprite_bound **entity_orig_bound;
  struct rvn_sprite_bound break_table_bound;
  uint32_t entity_state_count;
  uint16_t arena_saved_weapon_mask;
  int32_t arena_saved_weapon_damage;
  uint8_t arena_weapons_stashed;
  struct rvn_item_stack arena_stashed_items[4];
  uint8_t arena_stashed_slots[4], arena_stashed_count;
  struct rvn_rng combat_rng;
  struct rvn_rng combat_sfx_rng;
  uint8_t footstep_side, hud_map_zoom;
  uint16_t ambient_sfx_ticks;
  struct fog_chunk {
    uint8_t used;
    int32_t level, cx, cy;
    uint32_t touch;
    uint8_t bits[128];
  } fog_chunks[256];
  uint32_t fog_touch_seq;
  uint32_t fog_campaign_gen;
  uint32_t fog_vm_rows;
  uint8_t fog_persist_warned;
  int32_t hud_fog_level;
  struct rvn_rng loot_rng;
  struct npc_render_slot *npcs;
  const struct rvn_catalog *catalog;
  const struct rvn_world *world_ptr;
  struct rvn_world *world_mut;
  struct rvn_walkmap *walkmap_mut;
  const struct rvn_catalog_type *player_type;
  const char *spawn_loc_name;
  struct rvn_world_sector_box *sector_boxes;
  uint32_t sector_box_count;
  struct rvn_world_marker *markers;
  struct rvn_vfs *imagery_vfs;
  struct rvn_sprite_cache *sprite_cache;
  struct sprite_loader loader;
  struct rvn_sprite_bound *type_bounds;
  struct rvn_sprite_placement *placements;
  uint32_t placement_count;
  struct sector_cell *sector_cells;
  uint32_t sector_cell_count;
  uint32_t *sector_items;
  uint32_t *placement_sector_pos;
  uint32_t *visible_indices;
  struct rvn_sprite_placement *visible_placements;
  struct placement_order *placement_sort_order;
  struct rvn_sprite_placement *placement_sort_tmp;
  size_t placement_sort_order_cap, placement_sort_tmp_cap;
  uint32_t visible_count;
  uint32_t *roof_entities;
  uint32_t roof_entity_count;
  uint32_t spawn_placement_idx;
  uint32_t coop_placement_idx[RVN_ENDLESS_MAX_SEATS];
  uint32_t coop_seat_count;
  char coop_sprite_paths[RVN_ENDLESS_MAX_SEATS][RVN_SPRITE_PATH_MAX];
  struct rvn_sprite_bound coop_bounds[RVN_ENDLESS_MAX_SEATS];
  char hero_bases[RVN_ENDLESS_MAX_SEATS][128];
  struct actor_frames hero_frames[RVN_ENDLESS_MAX_SEATS];
  struct rvn_actor3d_cache *actor3d;
  struct rvn_actor3d_slot hero_slots[RVN_ENDLESS_MAX_SEATS];
  uint8_t hero_is_actor3d[RVN_ENDLESS_MAX_SEATS];
  float hero_target_yaw[RVN_ENDLESS_MAX_SEATS];
  uint8_t hero_yaw_init[RVN_ENDLESS_MAX_SEATS];
  uint8_t hero_move_hold[RVN_ENDLESS_MAX_SEATS];
  uint8_t hud_tab, hud_stat_page, hud_selected_orb, hud_talisman_len;
  uint32_t hud_bag_scroll, hud_spell_scroll, hud_scroll_idx;
  int32_t hud_orb_spell[4];
  char hud_talisman_buf[8];
  uint8_t attack_buf_ticks, cast_buf_ticks;
  uint8_t attack_buf_button;
  uint8_t player_move_mode;
  uint8_t death_overlay_active, death_respawn_valid;
  uint16_t death_delay_ticks;
  int32_t death_focus;
  int32_t keep_respawn_level, keep_respawn_x, keep_respawn_y, keep_respawn_z;
  uint8_t has_keep_respawn;
  uint8_t prev_player_dead;
  uint8_t prev_player_combat_state;
  int32_t prev_player_hp;
  struct arrow_projectile {
    uint8_t active, is_player;
    int32_t shooter_idx, target_idx;
    double x, y, z, vx, vy, vz;
    double frames_left;
    int32_t weapon_damage, weapon_damage_mod, atk_damage_mod, attack_skill, weapon_skill, attack_mod, shooter_level;
  } arrows[16];
  float move_ramp, move_accum;
  float cam_fx, cam_fy, cam_fz;
  float cam_prev_fx, cam_prev_fy, cam_prev_fz;
  int32_t hero_prev_x[RVN_ENDLESS_MAX_SEATS];
  int32_t hero_prev_y[RVN_ENDLESS_MAX_SEATS];
  int32_t hero_prev_z[RVN_ENDLESS_MAX_SEATS];
  uint8_t interp_snap_valid;
  uint8_t cam_smooth_init;
  uint32_t level_fade_ticks;
  float tick_dt_frames;
  uint8_t mouse_steer_active;
  int32_t mouse_steer_x, mouse_steer_y;
  uint8_t (*vfx_flame_frames)[22u * 36u * 4u];
  struct rvn_vfx_system *vfx;
  uint32_t paperdoll_spin_tick;
  struct rvn_sprite_bound elev_bound;
  uint8_t *elev_tint_rgba;
  uint32_t elev_tint_w, elev_tint_h;
  int script_doc_idx;
  uint32_t script_active_trig;
  uint32_t script_last_cube;
  uint8_t script_last_cube_valid;
  uint8_t script_control_locked;
  uint8_t script_hero_invisible;
  uint8_t script_hero_walk;
  int32_t script_hero_walk_x, script_hero_walk_y;
  uint32_t script_walk_timeout;
  char script_hero_anim[32];
  uint32_t script_hero_anim_ticks;
  uint8_t script_cam_override;
  int32_t script_cam_x, script_cam_y;

  struct rvn_script_event script_ev_q[RVN_SCRIPT_MAX_EVENTS];
  uint32_t script_ev_trig[RVN_SCRIPT_MAX_EVENTS];
  uint32_t script_ev_head, script_ev_tail;
  char script_speaker[64];
  char script_speaker_model[128];
  char script_say_text[512];
  uint32_t script_say_ticks;
  uint8_t script_say_is_player;
  uint8_t script_say_fade;
  uint8_t script_say_blocking;
  int32_t script_choice_focus;
  uint8_t script_advance_req;
  uint8_t script_choose_req;
  int32_t script_choose_idx;
  int32_t script_last_activate_entity;
  uint8_t script_last_activate_valid;
  struct {
    uint8_t active, mode; /* 0 = buy, 1 = sell */
    int32_t focus;
    uint32_t scroll;
    char salesperson[64];
    char shop_type[32];
    char purchase_dlg[64];
    char nogold_dlg[64];
    char sell_names[RVN_INV_CAP][64];
    uint32_t sell_prices[RVN_INV_CAP];
    uint32_t sell_count, explicit_sell_count;
    uint32_t sell_eqslot_deny_mask;
    int32_t sell_minstr_filter;
    uint8_t sell_criteria_active;
    char buy_names[32][64];
    uint32_t buy_count;
    uint8_t buy_all_class;
    uint32_t buy_eqslot_allow_mask, buy_eqslot_deny_mask;
  } shop;
  struct rvn_sprite_placement *prefetch_placements;
  uint32_t prefetch_count;
  struct rvn_world_light *world_lights;
  uint32_t world_light_count;
  struct flame_fx *flame_fx;
  uint32_t flame_fx_count;
  struct rvn_world_light nearest_lights[RVN_SCENE_MAX_WORLD_LIGHTS];
  struct rvn_sprite_bound spawn_bound;
  char spawn_imagery_base[128];
  struct rvn_sprite_bound spawn_combat_bound;
  char spawn_combat_key[RVN_SPRITE_PATH_MAX];
  char last_area_name[64], prev_area_name[64];
  struct rvn_world_sprite *frame_sprites;
  struct rvn_world_marker *frame_markers;
  uint32_t *adopt_drawn_items;
  const char *data_dir;
  struct rvn_nav_actor *nav;
  const struct rvn_walkmap *walkmap;
  const struct rvn_world_marker *static_markers;
  struct rvn_world_marker *spawn_markers;
  const struct rvn_world_marker *base_markers;
  uint32_t base_marker_count;
  int32_t min_cam_x, max_cam_x, min_cam_y, max_cam_y;
  int32_t pan_x[RVN_SEAT_MAX], pan_y[RVN_SEAT_MAX];
  int failed; /* a present error occurred — run must exit nonzero */
  struct rvn_screen_options saved_opts;
  uint8_t saved_opts_valid;
  uint8_t settings_dirty;
  uint64_t frames_ok; /* frames successfully presented (survives teardown) */
} g_render = {.attack_buf_button = 1u, .hud_orb_spell = {-1, -1, -1, -1},
              .mouse_fb_x = -1, .mouse_fb_y = -1};

static void play_sfx_at_world(const char *name, int32_t sx, int32_t sy,
                              int32_t max_dist, uint8_t base_gain)
{
  if (!g_render.runtime) return;
  if (!g_render.nav) {
    rvn_app_runtime_play_effect_wav(g_render.runtime, name);
    return;
  }
  const int64_t dx = (int64_t)sx - (int64_t)g_render.nav->walker.x;
  const int64_t dy = (int64_t)sy - (int64_t)g_render.nav->walker.y;
  const int32_t cdx = (int32_t)(dx < INT32_MIN ? INT32_MIN : (dx > INT32_MAX ? INT32_MAX : dx));
  const int32_t cdy = (int32_t)(dy < INT32_MIN ? INT32_MIN : (dy > INT32_MAX ? INT32_MAX : dy));
  rvn_app_runtime_play_effect_wav_at(g_render.runtime, name, cdx, cdy, max_dist, base_gain);
}

static struct rvn_settings g_ini;
static const char *g_settings_path;
static int g_interactive_run;

/* L0-4 input run statistics (survive input teardown for the RESULT line). */
static struct {
  uint64_t cmds; /* tick-stamped commands drained across all seats */
} g_input;

/* ASCII case-insensitive [video] renderer parse; 0 on match/absent. */
static int parse_backend(const char *s, enum rvn_backend *out)
{
  static const struct {
    const char *name;
    enum rvn_backend backend;
  } tab[] = {
    { "auto", RVN_BACKEND_AUTO },  { "gles2", RVN_BACKEND_GLES2 },
    { "gl", RVN_BACKEND_GLES2 },   { "sw", RVN_BACKEND_SW },
    { "software", RVN_BACKEND_SW },
  };

  if (!s)
    return 0;
  for (size_t i = 0; i < sizeof tab / sizeof tab[0]; i++) {
    const char *a = s, *b = tab[i].name;
    while (*a && *b && (*a | 32) == (*b | 32)) {
      a++;
      b++;
    }
    if (*a == 0 && *b == 0) {
      *out = tab[i].backend;
      return 0;
    }
  }
  return -1;
}

static int64_t floor_div2(int64_t n)
{
  return n / 2 - (n % 2 < 0);
}

static int32_t clamp_camera(int64_t value, int32_t min, int32_t max)
{
  if (value < min)
    return min;
  if (value > max)
    return max;
  return (int32_t)value;
}

struct iso_bounds {
  int64_t min_u, max_u, min_v, max_v;
};

static void extend_iso_bounds(struct iso_bounds *b, int64_t x, int64_t y,
                              int64_t z)
{
  const int64_t u = x - y;
  const int64_t v = floor_div2(x + y) - z;
  if (u < b->min_u)
    b->min_u = u;
  if (u > b->max_u)
    b->max_u = u;
  if (v < b->min_v)
    b->min_v = v;
  if (v > b->max_v)
    b->max_v = v;
}

static void fit_world_camera(const struct rvn_world *w, uint32_t vw,
                             uint32_t vh, struct rvn_world_view *view)
{
  const int64_t size = RVN_WORLD_SECTOR_SIZE;

  if (!g_render.have_spawn)
    view->cam_z = 0;
  g_render.min_cam_x = clamp_camera(w->min_sx * size, INT32_MIN, INT32_MAX);
  g_render.max_cam_x = clamp_camera(((int64_t)w->max_sx + 1) * size,
                                    INT32_MIN, INT32_MAX);
  g_render.min_cam_y = clamp_camera(w->min_sy * size, INT32_MIN, INT32_MAX);
  g_render.max_cam_y = clamp_camera(((int64_t)w->max_sy + 1) * size,
                                    INT32_MIN, INT32_MAX);
  if (w->entity_count > 0) {
    if (w->min_x < g_render.min_cam_x)
      g_render.min_cam_x = w->min_x;
    if (w->max_x > g_render.max_cam_x)
      g_render.max_cam_x = w->max_x;
    if (w->min_y < g_render.min_cam_y)
      g_render.min_cam_y = w->min_y;
    if (w->max_y > g_render.max_cam_y)
      g_render.max_cam_y = w->max_y;
  }

  struct iso_bounds ground_b = { INT64_MAX, INT64_MIN, INT64_MAX, INT64_MIN };
  for (uint32_t i = 0; i < w->sector_count; i++) {
    const int64_t x = w->sectors[i].sx * size;
    const int64_t y = w->sectors[i].sy * size;
    extend_iso_bounds(&ground_b, x, y, 0);
    extend_iso_bounds(&ground_b, x + size, y, 0);
    extend_iso_bounds(&ground_b, x, y + size, 0);
    extend_iso_bounds(&ground_b, x + size, y + size, 0);
  }
  struct iso_bounds full_b = ground_b;
  for (uint32_t i = 0; i < w->entity_count; i++) {
    const struct rvn_world_entity *e = &w->entities[i];
    extend_iso_bounds(&ground_b, e->x, e->y, 0);
    extend_iso_bounds(&full_b, e->x, e->y, e->z);
  }

  const int64_t fit_w = vw > 32u ? (int64_t)(vw - 32u) : 0;
  const int64_t fit_h = vh > 32u ? (int64_t)(vh - 32u) : 0;
  const int64_t full_mid_u = (full_b.min_u + full_b.max_u) / 2;
  const int64_t full_mid_v = (full_b.min_v + full_b.max_v) / 2;
  const int64_t full_cx = full_mid_v + floor_div2(full_mid_u);
  const int64_t full_cy = full_mid_v - floor_div2(full_mid_u);
  const struct iso_bounds *b = &ground_b;

  if (full_b.max_u - full_b.min_u <= (fit_w << 8) &&
      full_b.max_v - full_b.min_v <= (fit_h << 8) &&
      full_cx >= INT32_MIN && full_cx <= INT32_MAX &&
      full_cy >= INT32_MIN && full_cy <= INT32_MAX) {
    b = &full_b;
    view->cam_x = (int32_t)full_cx;
    view->cam_y = (int32_t)full_cy;
    if (view->cam_x < g_render.min_cam_x)
      g_render.min_cam_x = view->cam_x;
    if (view->cam_x > g_render.max_cam_x)
      g_render.max_cam_x = view->cam_x;
    if (view->cam_y < g_render.min_cam_y)
      g_render.min_cam_y = view->cam_y;
    if (view->cam_y > g_render.max_cam_y)
      g_render.max_cam_y = view->cam_y;
  } else {
    const int64_t mid_u = (ground_b.min_u + ground_b.max_u) / 2;
    const int64_t mid_v = (ground_b.min_v + ground_b.max_v) / 2;
    view->cam_x = clamp_camera(mid_v + floor_div2(mid_u),
                               g_render.min_cam_x, g_render.max_cam_x);
    view->cam_y = clamp_camera(mid_v - floor_div2(mid_u),
                               g_render.min_cam_y, g_render.max_cam_y);
  }
  for (view->zoom_shift = 0; view->zoom_shift < 8; view->zoom_shift++) {
    if (b->max_u - b->min_u <= (fit_w << view->zoom_shift) &&
        b->max_v - b->min_v <= (fit_h << view->zoom_shift))
      break;
  }
}

static int32_t pan_step(int32_t value)
{
  return value / 4096;
}

struct placement_order {
  int64_t depth;
  int32_t z;
  uint32_t idx;
};

static int compare_placement_order(const void *lhs, const void *rhs)
{
  const struct placement_order *a = lhs;
  const struct placement_order *b = rhs;

  if (a->depth != b->depth)
    return a->depth < b->depth ? -1 : 1;
  if (a->z != b->z)
    return a->z < b->z ? -1 : 1;
  return (a->idx > b->idx) - (a->idx < b->idx);
}

static int placements_depth_sorted(const struct rvn_sprite_placement *p, uint32_t count)
{
  for (uint32_t i = 1; i < count; i++) {
    const int64_t prev = (int64_t)p[i - 1].x + (int64_t)p[i - 1].y;
    const int64_t depth = (int64_t)p[i].x + (int64_t)p[i].y;

    if (depth < prev || (depth == prev && p[i].z < p[i - 1].z))
      return 0;
  }
  return 1;
}

static int sort_placements_by_depth(struct rvn_sprite_placement *placements, uint32_t count,
                                    uint32_t *tracked_idx)
{
  if (count < 2 || placements_depth_sorted(placements, count))
    return 0;

  const size_t needed = count;
  struct placement_order *order = g_render.placement_sort_order;
  struct rvn_sprite_placement *sorted = g_render.placement_sort_tmp;
  if (needed > SIZE_MAX / sizeof *order || needed > SIZE_MAX / sizeof *sorted)
    return -1;
  if (needed > g_render.placement_sort_order_cap) {
    order = realloc(order, needed * sizeof *order);
    if (!order)
      return -1;
    g_render.placement_sort_order = order;
    g_render.placement_sort_order_cap = needed;
  }
  if (needed > g_render.placement_sort_tmp_cap) {
    sorted = realloc(sorted, needed * sizeof *sorted);
    if (!sorted)
      return -1;
    g_render.placement_sort_tmp = sorted;
    g_render.placement_sort_tmp_cap = needed;
  }
  for (uint32_t i = 0; i < count; i++) {
    order[i] = (struct placement_order){
      .depth = (int64_t)placements[i].x + (int64_t)placements[i].y,
      .z = placements[i].z, .idx = i
    };
  }
  qsort(order, count, sizeof *order, compare_placement_order);
  const uint32_t original_idx = tracked_idx ? *tracked_idx : 0;
  for (uint32_t i = 0; i < count; i++) {
    sorted[i] = placements[order[i].idx];
    if (tracked_idx && order[i].idx == original_idx)
      *tracked_idx = i;
    /* Reuse the sort key to map original indices to sorted indices. */
    order[order[i].idx].depth = i;
  }
  for (uint32_t i = 1; i < g_render.combatant_count; i++) {
    uint32_t *idx = &g_render.npcs[i - 1].placement_idx;
    if (*idx < count) *idx = (uint32_t)order[*idx].depth;
  }
  for (uint32_t s = 1; s < g_render.coop_seat_count; s++)
    g_render.coop_placement_idx[s] = (uint32_t)order[g_render.coop_placement_idx[s]].depth;
  for (uint32_t w = 0; w < g_render.entity_state_count; w++) {
    uint32_t *idx = &g_render.entity_placement_idx[w];
    if (*idx < count) *idx = (uint32_t)order[*idx].depth;
  }
  memcpy(placements, sorted, count * sizeof *sorted);
  return 0;
}

static void insert_sorted_marker(struct rvn_world_marker *markers, uint32_t *count,
                                 struct rvn_world_marker m)
{
  const int64_t m_depth = (int64_t)m.x + (int64_t)m.y;
  uint32_t lo = 0;
  uint32_t hi = *count;

  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2u;
    const int64_t d = (int64_t)markers[mid].x + (int64_t)markers[mid].y;

    if (d < m_depth || (d == m_depth && markers[mid].z <= m.z))
      lo = mid + 1u;
    else
      hi = mid;
  }
  if (lo < *count)
    memmove(&markers[lo + 1], &markers[lo], (*count - lo) * sizeof *markers);
  markers[lo] = m;
  (*count)++;
}

static int ascii_ieq(const char *a, const char *b)
{
  while (*a && *b) {
    const unsigned char ac = (unsigned char)*a++;
    const unsigned char bc = (unsigned char)*b++;

    if ((ac >= 'A' && ac <= 'Z' ? ac + ('a' - 'A') : ac) !=
        (bc >= 'A' && bc <= 'Z' ? bc + ('a' - 'A') : bc))
      return 0;
  }
  return *a == *b;
}

static int ascii_contains(const char *s, const char *needle)
{
  if (!s)
    return 0;
  for (; *s; s++) {
    const char *a = s, *b = needle;
    while (*a && *b) {
      unsigned char ac = (unsigned char)*a, bc = (unsigned char)*b;
      if (ac >= 'A' && ac <= 'Z') ac += 'a' - 'A';
      if (bc >= 'A' && bc <= 'Z') bc += 'a' - 'A';
      if (ac != bc) break;
      a++;
      b++;
    }
    if (!*b) return 1;
  }
  return 0;
}

static int is_editor_helper_entity(const char *class_name, const char *imagery)
{
  return (class_name && (ascii_ieq(class_name, "HELPER") ||
          ascii_ieq(class_name, "LIGHT") || ascii_ieq(class_name, "LIGHTSOURCE"))) ||
      ascii_contains(imagery, "twnlight.i2d") || ascii_contains(imagery, "dummy.i3d");
}

static int prepare_flame_frames(void)
{
  if (g_render.vfx_flame_frames || !g_render.flame_fx_count)
    return 0;
  g_render.vfx_flame_frames = calloc(8u, sizeof *g_render.vfx_flame_frames);
  if (!g_render.vfx_flame_frames)
    return -1;
  if (g_render.imagery_vfs) {
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    if (rvn_vfs_read(g_render.imagery_vfs, "imagery/magic/flame.i3d",
                     RVN_CGSR_MAX_BYTES, &raw, &raw_len) == RVN_VFS_OK && raw) {
      struct rvn_cgsr cgsr;
      rvn_cgsr_init(&cgsr);
      struct rvn_cgsr_i3d_tex_bank tb = {0};
      int decoded = 0;
      if (rvn_cgsr_parse(raw, raw_len, &cgsr) == RVN_CGSR_OK &&
          rvn_cgsr_i3d_tex_bank_decode(&cgsr, &tb) == RVN_CGSR_OK &&
          tb.count >= 1u && tb.rgba && tb.rgba[0] && tb.w && tb.h &&
          tb.w[0] >= 128u && tb.h[0] >= 128u) {
        const uint32_t cell_w = tb.w[0] / 4u;
        const uint32_t cell_h = tb.h[0] / 2u;
        const uint32_t stride = tb.w[0];
        for (unsigned frame = 0; frame < 8u; frame++) {
          const uint32_t row = frame / 4u;
          const uint32_t col = frame % 4u;
          const uint32_t x0_base = col * cell_w;
          const uint32_t y0_base = row * cell_h;
          for (unsigned y = 0; y < 36u; y++) {
            float fy = (float)(cell_h - 1u) - (((float)y + 0.5f) * (float)cell_h / 36.0f - 0.5f);
            if (fy < 0.0f) fy = 0.0f;
            if (fy > (float)(cell_h - 1u)) fy = (float)(cell_h - 1u);
            const uint32_t sy0 = (uint32_t)fy;
            const uint32_t sy1 = sy0 + 1u < cell_h ? sy0 + 1u : sy0;
            const float wy = fy - (float)sy0;
            for (unsigned x = 0; x < 22u; x++) {
              float fx = ((float)x + 0.5f) * (float)cell_w / 22.0f - 0.5f;
              if (fx < 0.0f) fx = 0.0f;
              if (fx > (float)(cell_w - 1u)) fx = (float)(cell_w - 1u);
              const uint32_t sx0 = (uint32_t)fx;
              const uint32_t sx1 = sx0 + 1u < cell_w ? sx0 + 1u : sx0;
              const float wx = fx - (float)sx0;
              const uint8_t *p00 = tb.rgba[0] + ((size_t)(y0_base + sy0) * stride + x0_base + sx0) * 4u;
              const uint8_t *p10 = tb.rgba[0] + ((size_t)(y0_base + sy0) * stride + x0_base + sx1) * 4u;
              const uint8_t *p01 = tb.rgba[0] + ((size_t)(y0_base + sy1) * stride + x0_base + sx0) * 4u;
              const uint8_t *p11 = tb.rgba[0] + ((size_t)(y0_base + sy1) * stride + x0_base + sx1) * 4u;
              uint8_t *dst = g_render.vfx_flame_frames[frame] + ((size_t)y * 22u + x) * 4u;
              for (unsigned c = 0; c < 4u; c++) {
                const float v0 = (float)p00[c] * (1.0f - wx) + (float)p10[c] * wx;
                const float v1 = (float)p01[c] * (1.0f - wx) + (float)p11[c] * wx;
                const float v = v0 * (1.0f - wy) + v1 * wy + 0.5f;
                dst[c] = (uint8_t)(v < 0.0f ? 0.0f : (v > 255.0f ? 255.0f : v));
              }
            }
          }
        }
        decoded = 1;
      }
      rvn_cgsr_i3d_tex_bank_free(&tb);
      rvn_cgsr_free(&cgsr);
      free(raw);
      if (decoded)
        return 0;
    } else {
      free(raw);
    }
  }
  for (unsigned frame = 0; frame < 8u; frame++) {
    const float phase = (float)frame * 0.7853981634f;
    for (unsigned y = 2u; y <= 32u; y++) {
      const float height = (32.0f - (float)y) / 30.0f;
      float centers[3], widths[3];
      for (unsigned tongue = 0; tongue < 3u; tongue++) {
        const float tip = tongue == 0u ? 1.0f :
            0.64f + 0.13f * sinf(phase + (float)tongue * 2.4f);
        const float h = height / tip;
        const float sway = sinf(phase + h * 7.0f + (float)tongue * 2.1f);
        centers[tongue] = 11.0f + (tongue == 0u ? 0.0f :
            tongue == 1u ? -3.5f : 3.5f) + h * h * (2.8f * sway +
            0.9f * sinf(phase * 2.0f - h * 13.0f));
        widths[tongue] = h >= 1.0f ? 0.0f :
            (tongue == 0u ? 7.5f : 2.7f) * (1.0f - h) *
            (1.0f + 0.12f * h * sinf(phase * 2.0f + h * 23.0f));
      }
      for (unsigned x = 0; x < 22u; x++) {
        float edge = 1.0f;
        float coverage = 0.0f;
        for (unsigned tongue = 0; tongue < 3u; tongue++) {
          if (widths[tongue] <= 0.0f)
            continue;
          const float distance = fabsf((float)x + 0.5f - centers[tongue]);
          edge = fminf(edge, distance / widths[tongue]);
          coverage = fmaxf(coverage, widths[tongue] - distance);
        }
        if (edge >= 1.0f)
          continue;
        const float core = fminf(1.0f, fmaxf(0.0f,
            (0.58f - edge) * 3.8f - height * 1.7f));
        uint8_t *p = g_render.vfx_flame_frames[frame] + ((size_t)y * 22u + x) * 4u;
        p[0] = 255u;
        p[1] = (uint8_t)(128.0f + 122.0f * core);
        p[2] = (uint8_t)(14.0f + 196.0f * core);
        /* Coverage only softens the silhouette's edge; there is no glow halo. */
        p[3] = (uint8_t)(255.0f * fminf(1.0f, coverage * 1.8f) *
            fminf(1.0f, (1.0f - height) * 6.0f));
      }
    }
  }
  return 0;
}

static void camera_hud_offset(int32_t zoom_shift, int32_t *ox, int32_t *oy)
{
  if (g_render.runtime && rvn_hud_art_has_hud(g_render.runtime->hud_art) &&
      !g_render.runtime->coop_active) {
    const int32_t s = (zoom_shift >= 0 && zoom_shift < 8) ? (1 << zoom_shift) : 1;
    *ox = 77 * s;
    *oy = -17 * s;
  } else {
    *ox = 0;
    *oy = 0;
  }
}

static int is_world_light_entity(const char *class_name, const char *imagery,
                                  uint8_t *r, uint8_t *g, uint8_t *b,
                                  uint8_t *intensity, uint32_t *radius)
{
  static const char *const warm[] = {
    "torch", "brazier", "fire", "lamp", "lantern", "candle", "forge", "lava", "flame"
  };
  for (size_t i = 0; i < sizeof warm / sizeof warm[0]; i++) {
    if (ascii_contains(class_name, warm[i]) || ascii_contains(imagery, warm[i])) {
      *r = 255; *g = 122; *b = 36; *intensity = 175; *radius = 235;
      return 1;
    }
  }
  if ((class_name && (ascii_ieq(class_name, "LIGHT") ||
                     ascii_ieq(class_name, "LIGHTSOURCE"))) ||
      ascii_contains(imagery, "twnlight")) {
    *r = 255; *g = 148; *b = 62; *intensity = 120; *radius = 215;
    return 1;
  }
  return 0;
}

static const struct rvn_catalog_type *select_heroes(const struct rvn_catalog *catalog)
{
  static const char *const names[] = {"Locke", "Bayne", "Morganna", "Navarro"};
  const struct rvn_catalog_type *first = NULL;
  memset(g_render.hero_bases, 0, sizeof g_render.hero_bases);
  for (uint32_t s = 0; s < RVN_ENDLESS_MAX_SEATS; s++) {
    const struct rvn_catalog_type *chosen = NULL;
    for (unsigned pass = 0; pass < 2 && !chosen; pass++) {
      for (uint32_t k = 0; k < catalog->type_count; k++) {
        const struct rvn_catalog_type *t = &catalog->types[k];
        if (!ascii_ieq(t->class_name, "PLAYER") || !t->imagery[0] ||
            (pass == 0 && !ascii_ieq(t->name, names[s]) &&
             !ascii_contains(t->imagery, names[s])))
          continue;
        uint32_t j = 0;
        while (j < s && !ascii_ieq(t->imagery, g_render.hero_bases[j])) j++;
        if (j == s) { chosen = t; break; }
      }
    }
    if (chosen) {
      memcpy(g_render.hero_bases[s], chosen->imagery, sizeof chosen->imagery);
      if (s == 0) first = chosen;
    } else {
      snprintf(g_render.hero_bases[s], sizeof g_render.hero_bases[s], "%s",
               first ? first->imagery : g_render.spawn_imagery_base);
    }
  }
  return first;
}

static int parse_spawn_pos(const char *s, int32_t pos[3])
{
  for (unsigned i = 0; i < 3; i++) {
    const char *digits = s;
    if (*digits == '-' || *digits == '+') digits++;
    if (*digits < '0' || *digits > '9') return -1;
    errno = 0;
    char *end;
    intmax_t n = strtoimax(s, &end, 10);
    if (errno == ERANGE || n < INT32_MIN || n > INT32_MAX ||
        *end != (i == 2 ? '\0' : ',')) return -1;
    pos[i] = (int32_t)n;
    s = end + (i != 2);
  }
  return 0;
}

static void sticky_frame(struct rvn_sprite_placement *p, struct actor_frames *f,
                           const char *key)
{
  const int cached = g_render.sprite_cache &&
      rvn_sprite_cache_peek(g_render.sprite_cache, g_render.imagery_vfs, key, NULL) == 1;
  if (!f->last_good_key[0] || cached) {
    if (strcmp(f->last_good_key, key) != 0) {
      strcpy(f->last_good_key, key);
      f->last_good_bound = strcmp(f->pending_key, key) == 0 ?
          f->pending_bound : (struct rvn_sprite_bound){0};
    }
    if (strcmp(f->pending_key, key) == 0) f->pending_key[0] = '\0';
  } else if (strcmp(f->last_good_key, key) != 0 && !f->pending_key[0]) {
    /* Finish one request before chasing a newer animation frame. */
    strcpy(f->pending_key, key);
    f->pending_bound = (struct rvn_sprite_bound){0};
  }
  if (f->pending_bound.state == 2) {
    f->pending_key[0] = '\0';
    f->pending_bound = (struct rvn_sprite_bound){0};
  }
  /* A completed request may be older than this tick's target. Display it
   * before requesting another frame, so moving actors cannot starve. */
  if (f->pending_key[0] && g_render.sprite_cache &&
      rvn_sprite_cache_peek(g_render.sprite_cache, g_render.imagery_vfs,
                            f->pending_key, NULL) == 1) {
    strcpy(f->last_good_key, f->pending_key);
    f->last_good_bound = f->pending_bound;
    f->pending_key[0] = '\0';
  }
  p->imagery = f->last_good_key;
  p->bound = &f->last_good_bound;
}

static uint64_t planar_distance_sq(int32_t ax, int32_t ay, int32_t bx, int32_t by)
{
  const uint64_t dx = (uint64_t)llabs((int64_t)ax - bx);
  const uint64_t dy = (uint64_t)llabs((int64_t)ay - by);
  const uint64_t x2 = dx * dx, y2 = dy * dy;
  return x2 > UINT64_MAX - y2 ? UINT64_MAX : x2 + y2;
}

static uint64_t world_distance_sq(int32_t ax, int32_t ay, int32_t az,
                                   int32_t bx, int32_t by, int32_t bz)
{
  const uint64_t xy2 = planar_distance_sq(ax, ay, bx, by);
  const uint64_t dz = (uint64_t)llabs((int64_t)az - bz);
  const uint64_t z2 = dz * dz;
  return xy2 > UINT64_MAX - z2 ? UINT64_MAX : xy2 + z2;
}

static int step_npc_toward(struct rvn_combatant *enemy, struct npc_render_slot *npc,
                           int32_t tx, int32_t ty)
{
  if (!g_render.walkmap)
    return 0;
  const int64_t dx = (int64_t)tx - enemy->x;
  const int64_t dy = (int64_t)ty - enemy->y;
  const double d = sqrt((double)dx * (double)dx + (double)dy * (double)dy);
  if (d < 1.0)
    return 0;
  int32_t step = 3;
  if (npc) {
    npc->move_ramp = fminf(1.0f, fmaxf(0.30f, npc->move_ramp + 0.16f * g_render.tick_dt_frames));
    npc->move_accum += 3.0f * g_render.tick_dt_frames * npc->move_ramp *
        (enemy->iced_ticks > 0 ? 0.35f : 1.0f);
    step = (int32_t)floorf(npc->move_accum);
    if (step < 0) step = 0;
    npc->move_accum -= (float)step;
    if (step == 0) {
      /* Keep accumulating while movement is below one world unit per tick. */
      if (!enemy->active_is_playanim || enemy->state != RVN_COMBAT_RECOVERY)
        npc->moving = 1u;
      return 0;
    }
  }
  int32_t sx = (int32_t)((double)dx * step / d + (dx >= 0 ? 0.5 : -0.5));
  int32_t sy = (int32_t)((double)dy * step / d + (dy >= 0 ? 0.5 : -0.5));
  if (!sx && !sy) {
    if (llabs(dx) >= llabs(dy)) sx = dx > 0 ? 1 : -1;
    else sy = dy > 0 ? 1 : -1;
  }
  const int16_t ground = rvn_walkmap_sample(g_render.walkmap, enemy->x, enemy->y);
  if (ground == RVN_WALK_VOID || ground == RVN_WALK_BLOCKED)
    return 0;
  const int32_t start_z =
      llabs((int64_t)ground - enemy->z) <= RVN_WALK_DEFAULT_STEP_DOWN ? ground : enemy->z;
  const struct rvn_walker start = {
    .x = enemy->x, .y = enemy->y, .z = start_z,
    .step_up = RVN_WALK_DEFAULT_STEP_UP, .step_down = RVN_WALK_DEFAULT_STEP_DOWN
  };
  struct rvn_walker w = start;
  (void)rvn_walker_step(&w, g_render.walkmap, sx, sy);
  if (w.x == start.x && w.y == start.y) {
    const int x_first = llabs(dx) >= llabs(dy);
    const int64_t rot_diff = ((int64_t)sx - sy) * 7;
    const int64_t rot_sum = ((int64_t)sx + sy) * 7;
    const int32_t diff = clamp_camera((rot_diff + (rot_diff < 0 ? -9 : 9)) / 10,
                                      -step, step);
    const int32_t sum = clamp_camera((rot_sum + (rot_sum < 0 ? -9 : 9)) / 10,
                                     -step, step);
    const int32_t slides[][2] = {
      {x_first ? sx : 0, x_first ? 0 : sy},
      {x_first ? 0 : sx, x_first ? sy : 0},
      {diff, sum},
      {sum, -diff},
      {(sy > 0) - (sy < 0), (sx < 0) - (sx > 0)}
    };
    const uint64_t start_dist = planar_distance_sq(start.x, start.y, tx, ty);
    for (size_t i = 0; i < sizeof slides / sizeof slides[0]; ++i) {
      if (!slides[i][0] && !slides[i][1]) continue;
      struct rvn_walker candidate = start;
      (void)rvn_walker_step(&candidate, g_render.walkmap, slides[i][0], slides[i][1]);
      if (candidate.x == start.x && candidate.y == start.y) continue;
      const int same_quadrant =
          (dx == 0 || (dx > 0 ? candidate.x >= start.x : candidate.x <= start.x)) &&
          (dy == 0 || (dy > 0 ? candidate.y >= start.y : candidate.y <= start.y));
      if (same_quadrant || planar_distance_sq(candidate.x, candidate.y, tx, ty) < start_dist) {
        w = candidate;
        break;
      }
    }
  }
  if (w.x == start.x && w.y == start.y)
    return 0;
  enemy->x = w.x;
  enemy->y = w.y;
  enemy->z = w.z;
  enemy->facing = rvn_nav_facing_from_delta(
      clamp_camera(dx, INT32_MIN, INT32_MAX),
      clamp_camera(dy, INT32_MIN, INT32_MAX));
  return 1;
}

static const char *hero_anim_state(const struct rvn_combatant *c, uint8_t moving,
                                  uint8_t move_mode)
{
  if (c && (c->hp <= 0 || c->state == RVN_COMBAT_DEAD))
    return "dead";
  if (c && c->state != RVN_COMBAT_IDLE)
    return c->anim_state[0] ? c->anim_state : "swing";
  const int armed = c && (c->weapon_mask & RVN_WM_SWORD) != 0u;
  if (moving)
    return move_mode == 2u ? "sneak" : move_mode == 1u ? "walk" : "run";
  return armed ? "combat_stand" : "stand";
}

static void sync_spawn_combatant(const struct rvn_nav_actor *nav)
{
  struct rvn_combatant *player = g_render.combatants;
  player->x = nav->walker.x;
  player->y = nav->walker.y;
  player->z = nav->walker.z;
  player->facing = nav->facing;
}

static const struct rvn_combatant *spawn_enemy(uint32_t preferred, uint64_t max_d2,
                                               uint64_t *distance_sq)
{
  const struct rvn_combatant *player = g_render.combatants;
  const struct rvn_char_catalog *chars = &g_render.char_catalog;
  const struct rvn_char_def *player_def =
      player->char_idx >= 0 && (uint32_t)player->char_idx < chars->char_count
          ? &chars->chars[player->char_idx] : NULL;
  const struct rvn_combatant *best = NULL;
  uint64_t best_d2 = max_d2;
  for (uint32_t i = 1; i < g_render.combatant_count; i++) {
    const struct rvn_combatant *enemy = &g_render.combatants[i];
    const struct npc_render_slot *sn = g_render.npcs ? &g_render.npcs[i - 1u] : NULL;
    if (sn && (sn->script_deleted || sn->script_invisible ||
               (sn->script_passive && !sn->script_aggressive)))
      continue;
    if (enemy->hp <= 0 || enemy->state == RVN_COMBAT_DEAD ||
        llabs((int64_t)enemy->z - player->z) > RVN_COMBAT_MAX_Z_REACH)
      continue;
    const uint64_t d2 = planar_distance_sq(player->x, player->y, enemy->x, enemy->y);
    if (d2 > max_d2 ||
        (player_def && (enemy->char_idx < 0 ||
                        (uint32_t)enemy->char_idx >= chars->char_count ||
                        (!(sn && sn->script_aggressive) && !rvn_char_is_hostile(player_def, &chars->chars[enemy->char_idx], 0)))))
      continue;
    if (enemy->world_entity == preferred) {
      best = enemy;
      best_d2 = d2;
      break;
    }
    if (!best || d2 < best_d2) {
      best = enemy;
      best_d2 = d2;
    }
  }
  if (distance_sq)
    *distance_sq = best_d2;
  return best;
}

static void set_placement_owners(uint32_t idx, int32_t entity, int32_t npc)
{
  if (idx < g_render.placement_to_entity_cap) {
    g_render.placement_to_entity[idx] = entity;
    g_render.placement_to_npc[idx] = npc;
  }
  if (entity >= 0)
    g_render.entity_placement_idx[entity] = idx;
  if (npc > 0)
    g_render.npcs[npc - 1].placement_idx = idx;
}

static void remap_placement_index(uint32_t from, uint32_t to)
{
  if (from < g_render.placement_to_entity_cap) {
    const int32_t entity = g_render.placement_to_entity[from];
    const int32_t npc = g_render.placement_to_npc[from];
    g_render.placement_to_entity[from] = -1;
    g_render.placement_to_npc[from] = -1;
    set_placement_owners(to, entity, npc);
    if (g_render.placement_sector_pos) {
      const uint32_t spos = g_render.placement_sector_pos[from];
      g_render.placement_sector_pos[from] = UINT32_MAX;
      if (spos != UINT32_MAX && to < g_render.placement_to_entity_cap) {
        g_render.sector_items[spos] = to;
        g_render.placement_sector_pos[to] = spos;
      }
    }
  }
  if (g_render.spawn_placement_idx == from)
    g_render.spawn_placement_idx = to;
  for (uint32_t s = 1; s < g_render.coop_seat_count; s++) {
    if (g_render.coop_placement_idx[s] == from)
      g_render.coop_placement_idx[s] = to;
  }
}

static int is_actor3d_hero_placement(uint32_t idx)
{
  if (g_render.placements[idx].imagery)
    return 0;
  if (g_render.hero_is_actor3d[0] && g_render.spawn_placement_idx == idx)
    return 1;
  for (uint32_t s = 1; s < g_render.coop_seat_count; s++) {
    if (g_render.hero_is_actor3d[s] && g_render.coop_placement_idx[s] == idx)
      return 1;
  }
  return 0;
}

static void expand_cell_pad_for_imagery(struct sector_cell *cell, const char *imagery,
                                       struct rvn_sprite_bound *bound)
{
  if (cell->pad_l < 2) cell->pad_l = 2;
  if (cell->pad_r < 2) cell->pad_r = 2;
  if (cell->pad_u < 2) cell->pad_u = 2;
  if (cell->pad_d < 2) cell->pad_d = 2;
  if (!imagery || !imagery[0])
    return;

  if (bound && bound->state == 0 && g_render.imagery_vfs)
    (void)rvn_sprite_bound_probe(g_render.imagery_vfs, imagery, RVN_MAIN_SPRITE_CACHE_BYTES, bound);

  const int64_t max_extent = (int64_t)RVN_SPRITE_MAX_REG + RVN_CGSR_MAX_DIM;
  if (bound && bound->state == 1) {
    int64_t l = bound->regx > 2 ? (int64_t)bound->regx : 2;
    int64_t r = (int64_t)bound->w - bound->regx;
    int64_t u = bound->regy > 2 ? (int64_t)bound->regy : 2;
    int64_t d = (int64_t)bound->h - bound->regy;
    if (r < 2) r = 2;
    if (d < 2) d = 2;
    if (l > max_extent) l = max_extent;
    if (r > max_extent) r = max_extent;
    if (u > max_extent) u = max_extent;
    if (d > max_extent) d = max_extent;
    if (cell->pad_l < l) cell->pad_l = (int32_t)l;
    if (cell->pad_r < r) cell->pad_r = (int32_t)r;
    if (cell->pad_u < u) cell->pad_u = (int32_t)u;
    if (cell->pad_d < d) cell->pad_d = (int32_t)d;
  } else if (!bound || bound->state == 0) {
    if (cell->pad_l < RVN_SPRITE_MAX_REG) cell->pad_l = RVN_SPRITE_MAX_REG;
    if (cell->pad_r < max_extent) cell->pad_r = (int32_t)max_extent;
    if (cell->pad_u < RVN_SPRITE_MAX_REG) cell->pad_u = RVN_SPRITE_MAX_REG;
    if (cell->pad_d < max_extent) cell->pad_d = (int32_t)max_extent;
  }
}

static void expand_sector_cell_for_pos(uint32_t spos, const struct rvn_sprite_placement *p)
{
  if (spos == UINT32_MAX || !g_render.sector_cells || g_render.sector_cell_count == 0)
    return;

  uint32_t lo = 0, hi = g_render.sector_cell_count;
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2u;
    struct sector_cell *cell = &g_render.sector_cells[mid];
    if (spos < cell->start) {
      hi = mid;
    } else if (spos - cell->start >= cell->count) {
      lo = mid + 1u;
    } else {
      if (p->x < cell->min_x) cell->min_x = p->x;
      if (p->x > cell->max_x) cell->max_x = p->x;
      if (p->y < cell->min_y) cell->min_y = p->y;
      if (p->y > cell->max_y) cell->max_y = p->y;
      if (p->z < cell->min_z) cell->min_z = p->z;
      if (p->z > cell->max_z) cell->max_z = p->z;
      expand_cell_pad_for_imagery(cell, p->imagery, p->bound);
      return;
    }
  }
}

static void expand_sector_cell_for_placement(uint32_t pidx)
{
  const uint32_t spos =
      (pidx < g_render.placement_to_entity_cap && g_render.placement_sector_pos) ?
      g_render.placement_sector_pos[pidx] : UINT32_MAX;
  if (spos != UINT32_MAX)
    expand_sector_cell_for_pos(spos, &g_render.placements[pidx]);
}

static void move_placement(uint32_t *index, struct rvn_sprite_placement p)
{
  struct rvn_sprite_placement *placements = g_render.placements;
  const int64_t depth = (int64_t)p.x + p.y;
  uint32_t idx = *index;
  uint32_t target = idx;
  const uint32_t mov_spos =
      (idx < g_render.placement_to_entity_cap && g_render.placement_sector_pos) ?
      g_render.placement_sector_pos[idx] : UINT32_MAX;

  /* The 3D hero placeholders can change depth in place. */
  for (uint32_t i = idx; i > 0;) {
    --i;
    if (is_actor3d_hero_placement(i))
      continue;
    if ((int64_t)placements[i].x + placements[i].y <= depth)
      break;
    target = i;
  }
  for (uint32_t i = idx + 1; target >= idx && i < g_render.placement_count; i++) {
    if (is_actor3d_hero_placement(i))
      continue;
    if ((int64_t)placements[i].x + placements[i].y >= depth)
      break;
    target = i;
  }
  if (target == idx) {
    placements[idx] = p;
    if (mov_spos != UINT32_MAX)
      expand_sector_cell_for_pos(mov_spos, &p);
    return;
  }

  const int32_t entity = g_render.placement_to_entity[idx];
  const int32_t npc = g_render.placement_to_npc[idx];
  /* Detach the moving owners before neighbors start filling the vacated slot.
   * The caller's index retains the address of the moving hero's forward entry. */
  remap_placement_index(idx, UINT32_MAX);
  while (idx > target) {
    placements[idx] = placements[idx - 1];
    remap_placement_index(idx - 1, idx);
    idx--;
  }
  while (idx < target) {
    placements[idx] = placements[idx + 1];
    remap_placement_index(idx + 1, idx);
    idx++;
  }
  placements[idx] = p;
  if (mov_spos != UINT32_MAX)
    expand_sector_cell_for_pos(mov_spos, &p);
  set_placement_owners(idx, entity, npc);
  if (mov_spos != UINT32_MAX && g_render.placement_sector_pos &&
      idx < g_render.placement_to_entity_cap) {
    g_render.sector_items[mov_spos] = idx;
    g_render.placement_sector_pos[idx] = mov_spos;
  }
  *index = idx;
}

static void sync_spawn_placement(void)
{
  const struct rvn_nav_actor *nav = g_render.nav;
  const struct rvn_walker *walker = &nav->walker;
  struct rvn_sprite_placement p = g_render.placements[g_render.spawn_placement_idx];

  p.x = walker->x;
  p.y = walker->y;
  p.z = walker->z;
  if (g_render.hero_is_actor3d[0]) {
    p.imagery = NULL;
    p.bound = NULL;
    g_render.placements[g_render.spawn_placement_idx] = p;
    return;
  }
  if (g_render.spawn_imagery_base[0]) {
    const struct rvn_combatant *player = g_render.combatants;
    const int in_combat = g_render.combatant_count > 0 && player->state != RVN_COMBAT_IDLE;
    if (in_combat || nav->moving || nav->facing != RVN_FACE_S) {
      char key[RVN_SPRITE_PATH_MAX];
      const char *state = in_combat ? player->anim_state : "stand";
      unsigned frame = in_combat ? (unsigned)(player->anim_frame % 8u) * 5u : 0u;
      if (!in_combat && nav->moving) {
        state = "walk";
        frame = ((nav->anim_tick / 2u) % 8u) * 5u;
      }
      snprintf(key, sizeof key, "%s#%s:%u@%u", g_render.spawn_imagery_base,
               state, frame, (unsigned)(nav->facing & 7u));
      if (strcmp(key, g_render.spawn_combat_key) != 0) {
        strcpy(g_render.spawn_combat_key, key);
        g_render.spawn_combat_bound = (struct rvn_sprite_bound){0};
      }
      sticky_frame(&p, &g_render.hero_frames[0], key);
    } else {
      sticky_frame(&p, &g_render.hero_frames[0], g_render.spawn_imagery_base);
    }
  }
  if (p.bound != &g_render.spawn_combat_bound)
    g_render.spawn_combat_key[0] = '\0';
  move_placement(&g_render.spawn_placement_idx, p);
}

static void sync_coop_camera(void)
{
  if (g_render.world_active && g_render.runtime && g_render.runtime->coop_active) {
    const struct rvn_coop_seat *leader =
        &g_render.runtime->coop.seats[g_render.runtime->coop.owner];
    int32_t ox = 0, oy = 0;
    camera_hud_offset(g_render.runtime->coop.zoom_shift, &ox, &oy);
    const float tx = (float)((int64_t)g_render.runtime->coop.cam_x + ox);
    const float ty = (float)((int64_t)g_render.runtime->coop.cam_y + oy);
    const float tz = (float)leader->nav.walker.z;
    const float dx = tx - g_render.cam_fx, dy = ty - g_render.cam_fy;
    if (!g_render.cam_smooth_init || dx * dx + dy * dy > 512.0f * 512.0f) {
      g_render.cam_prev_fx = g_render.cam_fx = tx;
      g_render.cam_prev_fy = g_render.cam_fy = ty;
      g_render.cam_prev_fz = g_render.cam_fz = tz;
      g_render.cam_smooth_init = 1u;
    } else {
      const float a_xy = 1.0f - powf(0.80f, g_render.tick_dt_frames);
      const float a_z = 1.0f - powf(0.88f, g_render.tick_dt_frames);
      g_render.cam_fx += dx * a_xy;
      g_render.cam_fy += dy * a_xy;
      g_render.cam_fz += (tz - g_render.cam_fz) * a_z;
    }
    g_render.scene.world.cam_x = clamp_camera(llroundf(g_render.cam_fx), INT32_MIN, INT32_MAX);
    g_render.scene.world.cam_y = clamp_camera(llroundf(g_render.cam_fy), INT32_MIN, INT32_MAX);
    g_render.scene.world.cam_z = clamp_camera(llroundf(g_render.cam_fz), INT32_MIN, INT32_MAX);
    g_render.scene.world.zoom_shift = g_render.runtime->coop.zoom_shift;
  }
}

static void copy_interp_positions(void)
{
  g_render.cam_prev_fx = g_render.cam_fx;
  g_render.cam_prev_fy = g_render.cam_fy;
  g_render.cam_prev_fz = g_render.cam_fz;
  if (g_render.have_spawn && g_render.nav) {
    const struct rvn_walker *walker = &g_render.nav->walker;
    g_render.hero_prev_x[0] = walker->x;
    g_render.hero_prev_y[0] = walker->y;
    g_render.hero_prev_z[0] = walker->z;
  }
  if (g_render.runtime && g_render.runtime->coop_active) {
    for (uint32_t s = 1; s < g_render.coop_seat_count && s < RVN_ENDLESS_MAX_SEATS; s++) {
      const struct rvn_walker *walker = &g_render.runtime->coop.seats[s].nav.walker;
      g_render.hero_prev_x[s] = walker->x;
      g_render.hero_prev_y[s] = walker->y;
      g_render.hero_prev_z[s] = walker->z;
    }
  }
  for (uint32_t i = 1; i < g_render.combatant_count; i++) {
    const struct rvn_combatant *enemy = &g_render.combatants[i];
    struct npc_render_slot *npc = &g_render.npcs[i - 1u];
    npc->prev_x = enemy->x;
    npc->prev_y = enemy->y;
    npc->prev_z = enemy->z;
    npc->prev_pos_valid = 1u;
  }
}

static void snap_interp_state(void)
{
  copy_interp_positions();
  g_render.interp_snap_valid = 1u;
}

static void capture_interp_prev(void)
{
  if (g_render.interp_snap_valid)
    copy_interp_positions();
  else
    snap_interp_state();
}

static void sync_coop_placements(void)
{
  if (!g_render.placements || !g_render.runtime || !g_render.runtime->coop_active)
    return;
  for (uint32_t s = 1; s < g_render.coop_seat_count; s++) {
    uint32_t *idx = &g_render.coop_placement_idx[s];
    if (*idx >= g_render.placement_count)
      continue;
    struct rvn_sprite_placement p = g_render.placements[*idx];
    const struct rvn_nav_actor *nav = &g_render.runtime->coop.seats[s].nav;
    char *path = g_render.coop_sprite_paths[s];
    const char *base = g_render.hero_bases[s];

    p.x = nav->walker.x;
    p.y = nav->walker.y;
    p.z = nav->walker.z;
    if (g_render.hero_is_actor3d[s]) {
      p.imagery = NULL;
      p.bound = NULL;
      g_render.placements[*idx] = p;
      continue;
    }
    if (base[0] && (nav->moving || nav->facing != RVN_FACE_S)) {
      snprintf(path, sizeof g_render.coop_sprite_paths[s], "%s#%s:%u@%u", base,
               nav->moving ? "walk" : "stand",
               nav->moving ? (unsigned)((nav->anim_tick / 2u) % 8u) * 5u : 0u,
               (unsigned)(nav->facing & 7u));
      sticky_frame(&p, &g_render.hero_frames[s], path);
    } else {
      sticky_frame(&p, &g_render.hero_frames[s], base);
    }
    move_placement(idx, p);
  }
}

static void sync_npc_placements(void)
{
  for (uint32_t i = 1; i < g_render.combatant_count; i++) {
    struct npc_render_slot *npc = &g_render.npcs[i - 1];
    const struct rvn_combatant *enemy = &g_render.combatants[i];
    if (npc->placement_idx >= g_render.placement_count) continue;
    struct rvn_sprite_placement *p = &g_render.placements[npc->placement_idx];
    if (enemy->state == RVN_COMBAT_DEAD)
      p->class_id = 0;
    if (npc->is_actor3d) {
      p->imagery = NULL;
      p->bound = NULL;
      continue;
    }
    if (!npc->imagery_base[0])
      continue;
    if (enemy->state != RVN_COMBAT_IDLE || enemy->facing != RVN_FACE_S) {
      char key[RVN_SPRITE_PATH_MAX];
      const char *state = enemy->state == RVN_COMBAT_IDLE ? "stand" : enemy->anim_state;
      const unsigned frame = enemy->state == RVN_COMBAT_DEAD ?
          35u : (enemy->state == RVN_COMBAT_IDLE ? 0u : (unsigned)(enemy->anim_frame % 8u) * 5u);
      snprintf(key, sizeof key, "%s#%s:%u@%u", npc->imagery_base,
               state, frame, (unsigned)(enemy->facing & 7u));
      if (strcmp(key, npc->combat_key) != 0) {
        strcpy(npc->combat_key, key);
        npc->combat_bound = (struct rvn_sprite_bound){0};
      }
      sticky_frame(p, &npc->frames, key);
    } else {
      npc->combat_key[0] = '\0';
      sticky_frame(p, &npc->frames, npc->imagery_base);
    }
  }
}

static void refresh_spawn_marker(void)
{
  const struct rvn_walker *walker = &g_render.nav->walker;
  const uint32_t count = g_render.base_marker_count;
  uint32_t n = count > 0 ? count - 1u : 0u;
  struct rvn_world_marker *markers = g_render.spawn_markers;

  if (n > 0)
    memcpy(markers, g_render.static_markers, n * sizeof *markers);
  for (uint32_t i = 1; i < g_render.combatant_count; i++) {
    const struct rvn_combatant *enemy = &g_render.combatants[i];
    if (enemy->state != RVN_COMBAT_DEAD)
      continue;
    for (uint32_t j = 0; j < n; j++) {
      if (markers[j].x == enemy->x && markers[j].y == enemy->y && markers[j].z == enemy->z)
        markers[j].class_id = 0;
    }
  }
  insert_sorted_marker(markers, &n, (struct rvn_world_marker){
    .x = walker->x, .y = walker->y, .z = walker->z, .class_id = 0x0f
  });
  if (g_render.have_spawn && g_render.placements &&
      g_render.spawn_placement_idx < g_render.placement_count) {
    sync_spawn_placement();
    sync_npc_placements();
  }
}

static enum rvn_walk_err spawn_nav(struct rvn_nav_actor *nav,
                                  const struct rvn_walkmap *walkmap,
                                  int32_t level, int32_t x, int32_t y, int32_t z)
{
  enum rvn_walk_err result = rvn_nav_spawn(nav, walkmap, level, x, y, z, 1);
  if (result == RVN_WALK_ERR_BLOCKED)
    result = rvn_nav_spawn(nav, walkmap, level, x, y, z, 0);
  return result;
}

static void rebuild_loaded_world_view(void);
static void attach_ambient_lighting(struct rvn_world_view *view, int32_t level,
                                    const struct rvn_catalog_area *area);

static float yaw_from_world_delta(float dx, float dy)
{
  const float tau = 6.28318530717958647692f;
  float yaw = atan2f(dx - dy, -(dx + dy));
  if (yaw < 0) yaw += tau;
  return yaw < tau ? yaw : 0;
}

static float yaw_from_retail_face(uint8_t face_256)
{
  const float tau = 6.28318530717958647692f;
  return (float)(((unsigned)face_256 + 32u) & 255u) * (tau / 256.0f);
}

static uint8_t retail_face_from_yaw(float yaw)
{
  const float tau = 6.28318530717958647692f;
  return (uint8_t)(((int)lrintf(yaw * (256.0f / tau)) - 32) & 255);
}

static void clear_mouse_steer(void)
{
  g_render.mouse_steer_active = 0;
  g_render.mouse_steer_x = g_render.mouse_steer_y = 0;
}

static int switch_world_level(int32_t next_lvl, int32_t x, int32_t y, int32_t z);

static int persist_arena_stash_to_vm(struct rvn_campaign *camp);
static void clear_arena_stash_runtime(void);
static void load_arena_stash_from_vm(struct rvn_campaign *camp);
static void load_hud_orbs_from_vm(struct rvn_campaign *camp);
static void restore_arena_weapons(void);
static void sync_hero_gear_visuals(void);
static void hud_set_toast(const char *msg);
static void script_get_item(struct rvn_campaign *camp, const char *name);
static int equip_hero_item(struct rvn_campaign *camp, const struct rvn_item_def *def);

static int arena_weapon(const struct rvn_item_def *def)
{
  return def && (def->item_class == RVN_ITEM_WEAPON ||
                 def->item_class == RVN_ITEM_RANGEDWEAPON || def->item_class == RVN_ITEM_AMMO);
}

static int has_dynamic_summon_slot(void);
static int32_t spawn_dynamic_summon(const char *char_name, int32_t x, int32_t y,
                                    int32_t z, int start_sleeping, int32_t owner_idx);
#include "script_live.inc.h"

static int resolve_keep_respawn(int32_t *out_lvl, int32_t *out_x, int32_t *out_y,
                                int32_t *out_z)
{
  const struct rvn_catalog_location *loc = NULL;
  if (g_render.catalog) {
    loc = rvn_catalog_find_location(g_render.catalog, "Ahkuilon Keep");
    if (!loc) loc = rvn_catalog_find_location(g_render.catalog, "Keep");
    if (!loc && g_render.spawn_loc_name) {
      loc = rvn_catalog_find_location(g_render.catalog, g_render.spawn_loc_name);
      if (loc && loc->level != 2) loc = NULL;
    }
    if (!loc && g_render.catalog->locations) {
      for (uint32_t i = 0; i < g_render.catalog->location_count; i++) {
        if (g_render.catalog->locations[i].level == 2) {
          loc = &g_render.catalog->locations[i];
          break;
        }
      }
    }
  }
  if (loc) {
    *out_lvl = loc->level; *out_x = loc->x; *out_y = loc->y; *out_z = loc->z;
    return 1;
  }
  if (g_render.has_keep_respawn) {
    *out_lvl = g_render.keep_respawn_level; *out_x = g_render.keep_respawn_x;
    *out_y = g_render.keep_respawn_y; *out_z = g_render.keep_respawn_z;
    return 1;
  }
  return 0;
}

static void death_perform_action(int32_t action)
{
  if (action == 0) {
    int32_t rlvl, rx, ry, rz;
    if (!g_render.have_spawn || !g_render.nav || !g_render.combatants ||
        g_render.combatant_count == 0 || !resolve_keep_respawn(&rlvl, &rx, &ry, &rz)) {
      g_render.death_overlay_active = 1u;
      hud_set_toast("Respawn failed");
      return;
    }
    int relocated = 0;
    if (g_render.nav->level != rlvl)
      relocated = (switch_world_level(rlvl, rx, ry, rz) == 0);
    else
      relocated = (spawn_nav(g_render.nav, g_render.walkmap, rlvl, rx, ry, rz) == RVN_WALK_OK);
    if (!relocated || !g_render.combatants || g_render.combatant_count == 0) {
      g_render.death_overlay_active = 1u;
      hud_set_toast("Respawn failed");
      return;
    }
    struct rvn_combatant *player = g_render.combatants;
    player->hp = player->max_hp > 0 ? player->max_hp : 100;
    player->mana = player->max_mana;
    player->stamina = player->max_stamina;
    player->state = RVN_COMBAT_IDLE;
    player->anim_state[0] = '\0';
    sync_spawn_combatant(g_render.nav);
    g_render.death_overlay_active = 0u;
    g_render.death_delay_ticks = 0u;
    g_render.death_focus = 0;
    g_render.prev_player_dead = 0u;
    g_render.prev_player_hp = player->hp;
    memset(g_render.arrows, 0, sizeof g_render.arrows);
    memset(g_render.pan_x, 0, sizeof g_render.pan_x);
    memset(g_render.pan_y, 0, sizeof g_render.pan_y);
    if (g_render.nav) rvn_nav_clear_goal(g_render.nav);
    g_render.attack_buf_ticks = g_render.cast_buf_ticks = 0u;
    clear_mouse_steer();
    hud_set_toast("Resurrected at Ahkuilon Keep");
  } else {
    if (action == 1 || action == 2) {
      memset(g_render.pan_x, 0, sizeof g_render.pan_x);
      memset(g_render.pan_y, 0, sizeof g_render.pan_y);
      if (g_render.nav) rvn_nav_clear_goal(g_render.nav);
    }
    g_render.death_overlay_active = 0u;
    g_render.death_delay_ticks = 0u;
    g_render.death_focus = 0;
    if (action == 1 && g_render.runtime) {
      g_render.runtime->screen.save_mode = 0;
      rvn_screen_push(&g_render.runtime->screen, RVN_SCREEN_LOAD_SAVE);
    } else if (action == 2 && g_render.runtime) {
      g_render.has_keep_respawn = 0u;
      for (int i = 0; i < 4; i++) g_render.hud_orb_spell[i] = -1;
      rvn_screen_replace(&g_render.runtime->screen, RVN_SCREEN_MAIN_MENU);
    }
  }
}

static int loot_item_class(enum rvn_item_class c)

{
  return c == RVN_ITEM_POTION || c == RVN_ITEM_FOOD || c == RVN_ITEM_TALISMAN ||
         c == RVN_ITEM_WEAPON || c == RVN_ITEM_ARMOR || c == RVN_ITEM_RANGEDWEAPON ||
         c == RVN_ITEM_AMMO || c == RVN_ITEM_LIGHTSOURCE;
}

static const struct rvn_item_def *loot_item_at(const struct rvn_item_catalog *cat, size_t start)
{
  for (size_t n = 0; n < cat->count; n++) {
    const struct rvn_item_def *def = &cat->items[(start + n) % cat->count];
    if (def->type_id && loot_item_class(def->item_class)) return def;
  }
  return NULL;
}

static int grow_loot_array(void **array, size_t *cap, size_t element_size)
{
  if (*cap > SIZE_MAX / 2u) return 0;
  size_t new_cap = *cap ? *cap * 2u : 64u;
  if (new_cap > SIZE_MAX / element_size) return 0;
  void *grown = realloc(*array, new_cap * element_size);
  if (!grown) return 0;
  *array = grown;
  *cap = new_cap;
  return 1;
}

static int spawn_ground_loot_id(int32_t x, int32_t y, int32_t z, uint32_t type_id,
                                 uint32_t count, uint32_t gold, int32_t world_entity,
                                 int32_t drop_id, const char *label)
{
  size_t i;
  for (i = 0; i < g_render.ground_loot_count; i++)
    if (!g_render.ground_loot[i].active) break;
  if (i == g_render.ground_loot_count) {
    if (i == g_render.ground_loot_cap) {
      void *array = g_render.ground_loot;
      if (!grow_loot_array(&array, &g_render.ground_loot_cap, sizeof *g_render.ground_loot)) return 0;
      g_render.ground_loot = array;
    }
    g_render.ground_loot_count++;
  }
  struct ground_loot_slot *s = &g_render.ground_loot[i];
  *s = (struct ground_loot_slot){.active = 1, .x = x, .y = y, .z = z,
      .type_id = type_id, .count = count, .gold = gold, .world_entity = world_entity,
      .drop_id = drop_id};
  snprintf(s->label, sizeof s->label, "%s", label ? label : "Loot");
  return 1;
}

static void spawn_ground_loot(int32_t x, int32_t y, int32_t z, uint32_t type_id,
                              uint32_t count, uint32_t gold, int32_t world_entity,
                              const char *label)
{
  spawn_ground_loot_id(x, y, z, type_id, count, gold, world_entity, -1, label);
}

static int32_t persist_dynamic_drop(struct rvn_campaign *camp, int32_t level,
                                   int32_t x, int32_t y, int32_t z, uint32_t type_id,
                                   uint32_t count, uint32_t gold)
{
  if (!camp || level < 0 || count > (uint32_t)INT32_MAX) return -1;
  if (gold > (uint32_t)INT32_MAX) gold = (uint32_t)INT32_MAX;
  int32_t drop_n = 0;
  (void)rvn_script_vm_get_var(&camp->vm, "__rvn_drop_n", &drop_n);
  if (drop_n < 0) return -1;
  int32_t id;
  char key[64];
  for (id = 0; id < drop_n; id++) {
    int32_t drop_level;
    snprintf(key, sizeof key, "__rvn_d%d_l", id);
    if (rvn_script_vm_get_var(&camp->vm, key, &drop_level) && drop_level == -1) break;
  }
  if (id == drop_n && drop_n >= INT32_MAX - 1) return -1;
  snprintf(key, sizeof key, "__rvn_d%d_l", id);
  if (rvn_script_vm_set_var(&camp->vm, key, -1) != RVN_SCRIPT_OK) return -1;
  const char *suffixes[] = {"x", "y", "z", "t", "c", "g"};
  int32_t values[] = {x, y, z, (int32_t)type_id, (int32_t)count, (int32_t)gold};
  for (size_t i = 0; i < 6; i++) {
    snprintf(key, sizeof key, "__rvn_d%d_%s", id, suffixes[i]);
    if (rvn_script_vm_set_var(&camp->vm, key, values[i]) != RVN_SCRIPT_OK) return -1;
  }
  if (id == drop_n &&
      rvn_script_vm_set_var(&camp->vm, "__rvn_drop_n", drop_n + 1) != RVN_SCRIPT_OK) return -1;
  snprintf(key, sizeof key, "__rvn_d%d_l", id);
  if (rvn_script_vm_set_var(&camp->vm, key, level) != RVN_SCRIPT_OK) {
    if (id == drop_n) (void)rvn_script_vm_set_var(&camp->vm, "__rvn_drop_n", drop_n);
    return -1;
  }
  return id;
}

static int clear_dynamic_drop(struct rvn_campaign *camp, int32_t drop_id)
{
  if (!camp || drop_id < 0) return 0;
  char key[64];
  int32_t drop_level;
  snprintf(key, sizeof key, "__rvn_d%d_l", drop_id);
  if (!rvn_script_vm_get_var(&camp->vm, key, &drop_level)) return 0;
  if (rvn_script_vm_set_var(&camp->vm, key, -1) != RVN_SCRIPT_OK) return 0;
  int32_t drop_n = 0;
  if (!rvn_script_vm_get_var(&camp->vm, "__rvn_drop_n", &drop_n)) return 1;
  int32_t prev_drop_n = drop_n;
  while (drop_n > 0) {
    snprintf(key, sizeof key, "__rvn_d%d_l", drop_n - 1);
    if (!rvn_script_vm_get_var(&camp->vm, key, &drop_level) || drop_level != -1) break;
    drop_n--;
  }
  if (drop_n != prev_drop_n) (void)rvn_script_vm_set_var(&camp->vm, "__rvn_drop_n", drop_n);
  return 1;
}

static void world_loot_var_key(int32_t level, int32_t world_entity, char *buf, size_t cap)
{
  snprintf(buf, cap, "__rvn_loot_%d_%d", level, world_entity);
}

static uint32_t get_world_loot_mask(const struct rvn_campaign *camp, int32_t level,
                                    int32_t world_entity)
{
  if (!camp || world_entity < 0) return 0u;
  char key[64];
  int32_t val;
  world_loot_var_key(level, world_entity, key, sizeof key);
  return rvn_script_vm_get_var(&camp->vm, key, &val) ? (uint32_t)val : 0u;
}

static int set_world_loot_mask(struct rvn_campaign *camp, int32_t level,
                               int32_t world_entity, uint32_t mask)
{
  if (world_entity < 0) return 1;
  if (!camp) return 0;
  char key[64];
  world_loot_var_key(level, world_entity, key, sizeof key);
  return rvn_script_vm_set_var(&camp->vm, key, (int32_t)mask) == RVN_SCRIPT_OK;
}

static void populate_world_loot_and_chests(void);

static void script_get_item(struct rvn_campaign *camp, const char *name)
{
  const int32_t widx = find_script_world_entity(name);
  const int32_t level = g_render.nav ? g_render.nav->level : camp->level_id;
  const struct rvn_item_def *it;
  if (widx >= 0) {
    if ((get_world_loot_mask(camp, level, widx) & 1u) ||
        (g_render.entity_loot_hidden && (uint32_t)widx < g_render.entity_state_count &&
         (g_render.entity_loot_hidden[widx] & 1u))) return;
    const struct rvn_world_entity *ent = &g_render.world_ptr->entities[widx];
    it = rvn_item_catalog_find_type(&camp->items, ent->type_id);
    if (!it && g_render.catalog) {
      const struct rvn_catalog_type *type = rvn_catalog_find_type(g_render.catalog, ent->type_id);
      if (type) it = rvn_item_catalog_find_name(&camp->items, type->name);
    }
  } else {
    it = rvn_item_catalog_find_name(&camp->items, name);
  }
  if (!it) return;
  struct rvn_inventory next = camp->inv;
  if (rvn_inv_add(&next, &camp->items, it->type_id, 1u) != 0) {
    hud_set_toast("Inventory full");
    return;
  }
  if (widx >= 0) {
    if (!set_world_loot_mask(camp, level, widx, 1u)) {
      hud_set_toast("Cannot record pickup");
      return;
    }
    const uint32_t pidx = placement_idx_for_entity(widx);
    if (pidx < g_render.placement_count) {
      g_render.placements[pidx].imagery = NULL;
      g_render.placements[pidx].bound = NULL;
    }
    if (g_render.entity_loot_hidden && (uint32_t)widx < g_render.entity_state_count)
      g_render.entity_loot_hidden[widx] |= 1u;
    for (size_t i = 0; i < g_render.ground_loot_count; ++i)
      if (g_render.ground_loot[i].world_entity == widx) g_render.ground_loot[i].active = 0;
  }
  camp->inv = next;
  char msg[96];
  snprintf(msg, sizeof msg, "Received %.70s", it->name);
  hud_set_toast(msg);
  snprintf(g_render.script_hero_anim, sizeof g_render.script_hero_anim, "pickup");
  g_render.script_hero_anim_ticks = 24u;
}

static int is_world_loot_entity_visible(int32_t world_entity)
{
  if (world_entity < 0) return 1;
  uint32_t pidx = placement_idx_for_entity(world_entity);
  return pidx < g_render.placement_count && g_render.placements &&
         g_render.placements[pidx].imagery != NULL;
}

static int32_t npc_eye_z(int32_t z);

static void queue_game_act(enum pending_game_act_kind kind, int32_t a, int32_t b)
{
  if (g_render.pending_act_count < 16u)
    g_render.pending_acts[g_render.pending_act_count++] = (struct pending_game_act){kind, a, b, 0u, {0}};
}

static int item_fits_equip_slot(const struct rvn_item_def *def, int32_t slot)
{
  return def && def->eq_slot >= 0 && def->eq_slot < RVN_EQ_SLOTS &&
      (arena_weapon(def) || def->item_class == RVN_ITEM_ARMOR || def->item_class == RVN_ITEM_LIGHTSOURCE) &&
      (slot < 0 || slot >= RVN_EQ_SLOTS || def->eq_slot == slot);
}

static void queue_bag_use(uint32_t type_id)
{
  if (g_render.pending_act_count < 16u)
    g_render.pending_acts[g_render.pending_act_count++] = (struct pending_game_act){PACT_BAG_USE, 0, 0, type_id, {0}};
}

static int has_loot_or_chest_at(int32_t wx, int32_t wy)
{
  if (!g_render.have_spawn || !g_render.nav || !g_render.runtime || !g_render.runtime->campaign)
    return 0;
  const int32_t x = g_render.nav->walker.x, y = g_render.nav->walker.y;
  const int32_t z = g_render.nav->walker.z;
  for (size_t i = 0; i < g_render.ground_loot_count; i++) {
    const struct ground_loot_slot *s = &g_render.ground_loot[i];
    if (s->active && is_world_loot_entity_visible(s->world_entity) && planar_distance_sq(x, y, s->x, s->y) <= 110u * 110u &&
        llabs((int64_t)s->z - z) <= 80 &&
        planar_distance_sq(wx, wy, s->x, s->y) <= 72u * 72u &&
        (!g_render.walkmap || rvn_ai_has_walkmap_los(g_render.walkmap, x, y, npc_eye_z(z),
                                                     s->x, s->y, npc_eye_z(s->z))))
      return 1;
  }
  for (size_t i = 0; i < g_render.chest_count; i++) {
    const struct world_chest_slot *c = &g_render.chests[i];
    if (c->active && !c->opened && is_world_loot_entity_visible(c->world_entity) && planar_distance_sq(x, y, c->x, c->y) <= 120u * 120u &&
        llabs((int64_t)c->z - z) <= 80 &&
        planar_distance_sq(wx, wy, c->x, c->y) <= 80u * 80u &&
        (!g_render.walkmap || rvn_ai_has_walkmap_los(g_render.walkmap, x, y, npc_eye_z(z),
                                                     c->x, c->y, npc_eye_z(c->z))))
      return 1;
  }
  return 0;
}

static void add_gold_sat(uint32_t *dst, uint32_t add)
{
  if (*dst > UINT32_MAX - add) *dst = UINT32_MAX;
  else *dst += add;
}

static int try_loot_or_open_chest(int32_t click_wx, int32_t click_wy, int use_click_pos)
{
  if (g_render.combatant_count > 0 && (g_render.combatants[0].hp <= 0 || g_render.combatants[0].state == RVN_COMBAT_DEAD)) return 0;
  if (!g_render.have_spawn || !g_render.nav || !g_render.runtime || !g_render.runtime->campaign)
    return 0;
  struct rvn_campaign *camp = g_render.runtime->campaign;
  int32_t level = g_render.nav ? g_render.nav->level : 0;
  const int32_t x = g_render.nav->walker.x, y = g_render.nav->walker.y;
  const int32_t pz = g_render.nav->walker.z;
  uint64_t best = UINT64_MAX;
  struct ground_loot_slot *loot = NULL;
  for (size_t i = 0; i < g_render.ground_loot_count; i++) {
    struct ground_loot_slot *s = &g_render.ground_loot[i];
    uint64_t d = planar_distance_sq(x, y, s->x, s->y);
    if (s->active && is_world_loot_entity_visible(s->world_entity) && d <= 110u * 110u && d < best &&
        llabs((int64_t)s->z - pz) <= 80 &&
        (!g_render.walkmap || rvn_ai_has_walkmap_los(g_render.walkmap, x, y, npc_eye_z(pz),
                                                     s->x, s->y, npc_eye_z(s->z))) &&
        (!use_click_pos || planar_distance_sq(click_wx, click_wy, s->x, s->y) <= 72u * 72u)) {
      best = d; loot = s;
    }
  }
  if (loot) {
    if (loot->world_entity >= 0 && !set_world_loot_mask(camp, level, loot->world_entity, 0u)) {
      hud_set_toast("Cannot record pickup"); return 1;
    }
    if (loot->drop_id >= 0) {
      char key[64];
      int32_t drop_level;
      snprintf(key, sizeof key, "__rvn_d%d_l", loot->drop_id);
      if (!rvn_script_vm_get_var(&camp->vm, key, &drop_level)) {
        hud_set_toast("Cannot record pickup"); return 1;
      }
    }
    if (loot->type_id && loot->count &&
        rvn_inv_add(&camp->inv, &camp->items, loot->type_id, loot->count) != 0) {
      hud_set_toast("Inventory full"); return 1;
    }
    int committed = 1;
    if (loot->world_entity >= 0)
      committed = set_world_loot_mask(camp, level, loot->world_entity, 1u);
    else if (loot->drop_id >= 0)
      committed = clear_dynamic_drop(camp, loot->drop_id);
    if (!committed) {
      if (loot->type_id && loot->count)
        (void)rvn_inv_remove(&camp->inv, loot->type_id, loot->count);
      hud_set_toast("Cannot record pickup");
      return 1;
    }
    add_gold_sat(&camp->inv.gold, loot->gold);
    loot->active = 0;
    if (loot->world_entity >= 0) {
      uint32_t pidx = placement_idx_for_entity(loot->world_entity);
      if (pidx < g_render.placement_count) {
        g_render.placements[pidx].imagery = NULL;
        g_render.placements[pidx].bound = NULL;
        if (g_render.entity_loot_hidden && (uint32_t)loot->world_entity < g_render.entity_state_count)
          g_render.entity_loot_hidden[loot->world_entity] |= 1u;
      }
    }
    rvn_app_runtime_play_effect_wav(g_render.runtime, loot->gold ? "gold" : "click1");
    char msg[80]; snprintf(msg, sizeof msg, "Picked up %s", loot->label); hud_set_toast(msg);
    return 1;
  }
  best = UINT64_MAX;
  struct world_chest_slot *chest = NULL;
  for (size_t i = 0; i < g_render.chest_count; i++) {
    struct world_chest_slot *c = &g_render.chests[i];
    uint64_t d = planar_distance_sq(x, y, c->x, c->y);
    if (c->active && !c->opened && is_world_loot_entity_visible(c->world_entity) && d <= 120u * 120u && d < best &&
        llabs((int64_t)c->z - pz) <= 80 &&
        (!g_render.walkmap || rvn_ai_has_walkmap_los(g_render.walkmap, x, y, npc_eye_z(pz),
                                                     c->x, c->y, npc_eye_z(c->z))) &&
        (!use_click_pos || planar_distance_sq(click_wx, click_wy, c->x, c->y) <= 80u * 80u)) {
      best = d; chest = c;
    }
  }
  if (!chest) return 0;
  uint32_t mask = get_world_loot_mask(camp, level, chest->world_entity);
  if (chest->world_entity >= 0 && (uint32_t)chest->world_entity < g_render.entity_state_count &&
      g_render.entity_script_locked) {
    if (g_render.entity_script_locked[chest->world_entity] > 0) {
      hud_set_toast("Chest is locked");
      return 1;
    }
    if (g_render.entity_script_locked[chest->world_entity] == 0)
      chest->box.locked = false;
  }
  if (chest->box.locked) {
    if (rvn_container_unlock(&chest->box, &camp->inv, &camp->items, &camp->sheet) != 0) {
      hud_set_toast("Locked (need key or lockpick)");
      return 1;
    }
    if (chest->world_entity >= 0 &&
        !set_world_loot_mask(camp, level, chest->world_entity, mask | (1u << 30))) {
      chest->box.locked = true;
      hud_set_toast("Cannot record unlock"); return 1;
    }
    mask |= 1u << 30;
    rvn_app_runtime_play_effect_wav(g_render.runtime, "click1");
  }
  if (chest->box.gold > 0) {
    if (chest->world_entity >= 0 &&
        !set_world_loot_mask(camp, level, chest->world_entity, mask | 1u)) {
      hud_set_toast("Cannot record loot"); return 1;
    }
    add_gold_sat(&camp->inv.gold, chest->box.gold);
    chest->box.gold = 0;
    mask |= 1u;
  }
  for (size_t i = 0; i < chest->box.count;) {
    uint32_t type = chest->box.items[i].type_id, count = chest->box.items[i].count;
    uint8_t orig_slot = chest->item_orig_slot[i];
    uint32_t bit = 1u << (1u + orig_slot);
    size_t prev_count = chest->box.count;
    struct rvn_container prev_box = chest->box;
    struct rvn_inventory prev_inv = camp->inv;
    if (rvn_container_take(&chest->box, &camp->inv, &camp->items, type, count) != 0) {
      i++; continue;
    }
    uint32_t next_mask = mask | bit;
    if (chest->world_entity >= 0 &&
        !set_world_loot_mask(camp, level, chest->world_entity, next_mask)) {
      (void)rvn_container_put(&chest->box, &camp->inv, &camp->items, type, count);
      chest->box = prev_box;
      camp->inv = prev_inv;
      hud_set_toast("Cannot record loot"); return 1;
    }
    mask = next_mask;
    if (chest->box.count < prev_count) {
      for (size_t k = i; k < chest->box.count; k++)
        chest->item_orig_slot[k] = chest->item_orig_slot[k + 1];
    } else {
      i++;
    }
  }
  if (chest->box.count > 0 || chest->box.gold > 0) {
    if (chest->box.count > 0) hud_set_toast("Inventory full");
    return 1;
  }
  chest->opened = 1;
  if (chest->world_entity >= 0 && (uint32_t)chest->world_entity < g_render.entity_state_count &&
      g_render.entity_script_state && (!g_render.entity_loot_hidden ||
      !(g_render.entity_loot_hidden[chest->world_entity] & 2u))) {
    g_render.entity_script_state[chest->world_entity]++;
    if (g_render.entity_loot_hidden)
      g_render.entity_loot_hidden[chest->world_entity] |= 2u;
  }
  rvn_app_runtime_play_effect_wav(g_render.runtime, "labchestopen");
  char msg[80]; snprintf(msg, sizeof msg, "Looted %s", chest->label); hud_set_toast(msg);
  return 1;
}

static int64_t loot_floor_div(int64_t v, int64_t divisor)
{
  return v >= 0 ? v / divisor : -1 - ((-1 - v) / divisor);
}

static void spawn_blood_decal(int32_t x, int32_t y, int32_t z, int fatal)
{
  if (g_render.runtime && g_render.runtime->screen.opts.violence_level == 0u) return;
  struct blood_decal *d = &g_render.blood_decals[g_render.blood_decal_cursor++ % 32u];
  *d = (struct blood_decal){1u, (uint8_t)(fatal != 0), x, y, z, fatal ? 11u : 6u};
}

static uint8_t blood_small_rgba[16u * 10u * 4u];
static uint8_t blood_fatal_rgba[30u * 16u * 4u];

static void ensure_blood_decal_sprites(void)
{
  static int initialized;
  if (initialized) return;
  for (int fatal = 0; fatal < 2; fatal++) {
    uint8_t *rgba = fatal ? blood_fatal_rgba : blood_small_rgba;
    const int w = fatal ? 30 : 16, h = fatal ? 16 : 10;
    const int cx = fatal ? 15 : 8, cy = fatal ? 8 : 5;
    const int rx = fatal ? 11 : 6, ry = fatal ? 6 : 3;
    for (int y = 0; y < h; y++) {
      for (int x = 0; x < w; x++) {
        const int dx = x - cx, dy = y - cy;
        if (dx * dx * ry * ry + dy * dy * rx * rx > rx * rx * ry * ry &&
            !(fatal && ((dx == -13 && dy == 2) || (dx == 14 && dy == -3) ||
                        (dx == 9 && dy == 6))))
          continue;
        uint8_t *pixel = &rgba[(y * w + x) * 4];
        pixel[0] = 105u; pixel[1] = 8u; pixel[2] = 24u; pixel[3] = 190u;
      }
    }
  }
  initialized = 1;
}

static void draw_ground_loot_markers(struct rvn_frame *fb)
{
  if (!g_render.have_spawn || !g_render.nav || !g_render.runtime) return;
  const struct rvn_world_view *v = &g_render.scene.world;
  if (v->zoom_shift < 0 || v->zoom_shift > 8) return;
  const int hud = rvn_hud_art_has_hud(g_render.runtime->hud_art);
  const int32_t max_x = hud ? (int32_t)((int64_t)fb->w * 452 / 640) : (int32_t)fb->w;
  const int32_t max_y = hud ? (int32_t)((int64_t)fb->h * 420 / 480) : (int32_t)fb->h;
  for (int is_chest = 0; is_chest < 2; is_chest++) {
   size_t count = is_chest ? g_render.chest_count : g_render.ground_loot_count;
   for (size_t i = 0; i < count; i++) {
    const struct ground_loot_slot *s = is_chest ? NULL : &g_render.ground_loot[i];
    const struct world_chest_slot *c = is_chest ? &g_render.chests[i] : NULL;
    if (is_chest ? (!c->active || c->opened) : !s->active) continue;
    if (!is_world_loot_entity_visible(is_chest ? c->world_entity : s->world_entity)) continue;
    int32_t x = is_chest ? c->x : s->x, y = is_chest ? c->y : s->y;
    int32_t z = is_chest ? c->z : s->z;
    uint64_t d = planar_distance_sq(g_render.nav->walker.x, g_render.nav->walker.y, x, y);
    if (d > 240u * 240u) continue;
    int64_t dx = (int64_t)x - v->cam_x, dy = (int64_t)y - v->cam_y;
    int64_t scale = INT64_C(1) << v->zoom_shift;
    int64_t sx = fb->w / 2u + loot_floor_div(dx - dy, scale);
    int64_t sy = fb->h / 2u + loot_floor_div(loot_floor_div(dx + dy, 2) - ((int64_t)z - v->cam_z), scale);
    if (sx < 4 || sy < 4 || sx + 4 >= max_x || sy + 4 >= max_y) continue;
    rvn_ui_draw_rect(fb, (int32_t)sx - 3, (int32_t)sy - 2, 7, 5, is_chest ? 50 : 160, is_chest ? 190 : 120, is_chest ? 190 : 20, 160);
    rvn_ui_draw_rect(fb, (int32_t)sx - 1, (int32_t)sy - 1, 3, 3, 255, 220, 100, 255);
    if (d <= 150u * 150u && g_render.have_hud_font) {
      const char *label = is_chest ? c->label : s->label;
      uint32_t text_w = 0, text_h = 0;
      rvn_ui_measure_text(&g_render.hud_font, label, &text_w, &text_h);
      if (sx + 5 + text_w < max_x && sy - 4 + text_h < max_y)
        rvn_ui_draw_text(fb, &g_render.hud_font, (int32_t)sx + 5, (int32_t)sy - 4,
                         255, 220, 140, label);
    }
   }
  }
}

static int has_dynamic_summon_slot(void)
{
  if (g_render.combatant_count < g_render.combatant_cap) return 1;
  for (uint32_t i = g_render.base_combatant_count; i < g_render.combatant_count; i++)
    if (g_render.combatants[i].hp <= 0 || g_render.combatants[i].state == RVN_COMBAT_DEAD ||
        g_render.npcs[i - 1u].script_deleted)
      return 1;
  return 0;
}

static int npc_can_summon(uint32_t owner)
{
  uint32_t live_summons = 0;
  for (uint32_t i = 1; i < g_render.combatant_count; i++)
    if (g_render.npcs[i - 1u].summon_owner == (int32_t)owner &&
        g_render.combatants[i].hp > 0 && !g_render.npcs[i - 1u].script_deleted &&
        ++live_summons >= 4u)
      return 0;
  return has_dynamic_summon_slot();
}

static int32_t spawn_dynamic_summon(const char *char_name, int32_t x, int32_t y,
                                    int32_t z, int start_sleeping, int32_t owner_idx)
{
  if (!char_name || !*char_name || !g_render.combatants || !g_render.npcs)
    return -1;
  const int16_t gz = rvn_walkmap_sample(g_render.walkmap, x, y);
  if (gz == RVN_WALK_VOID || gz == RVN_WALK_BLOCKED ||
      llabs((int64_t)gz - z) > RVN_WALK_DEFAULT_STEP_DOWN) {
    static const int8_t dirs[][2] = {
      {1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}, {0, -1}, {1, -1}
    };
    int found = 0;
    for (int32_t r = 16; r <= 64 && !found; r += 16) {
      for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        const int32_t offset = dirs[i][0] && dirs[i][1] ? r * 7 / 10 : r;
        const int64_t nx = (int64_t)x + dirs[i][0] * offset;
        const int64_t ny = (int64_t)y + dirs[i][1] * offset;
        if (nx < INT32_MIN || nx > INT32_MAX || ny < INT32_MIN || ny > INT32_MAX)
          continue;
        const int16_t nz = rvn_walkmap_sample(g_render.walkmap, (int32_t)nx, (int32_t)ny);
        if (nz == RVN_WALK_VOID || nz == RVN_WALK_BLOCKED ||
            llabs((int64_t)nz - z) > RVN_WALK_DEFAULT_STEP_DOWN)
          continue;
        x = (int32_t)nx;
        y = (int32_t)ny;
        z = nz;
        found = 1;
        break;
      }
    }
    if (!found)
      return -1;
  }
  uint32_t slot;
  for (slot = g_render.base_combatant_count; slot < g_render.combatant_count; slot++) {
    if (g_render.combatants[slot].hp <= 0 ||
        g_render.combatants[slot].state == RVN_COMBAT_DEAD ||
        g_render.npcs[slot - 1u].script_deleted)
      break;
  }
  if (slot == g_render.combatant_count) {
    if (g_render.combatant_count >= g_render.combatant_cap) return -1;
    g_render.combatant_count++;
  } else {
    for (uint32_t bi = 0; bi < g_render.boss_sys.boss_count && bi < RVN_BOSS_MAX_ACTIVE; bi++) {
      struct rvn_boss_state *boss = &g_render.boss_sys.bosses[bi];
      if (!boss->active) continue;
      for (uint32_t k = 0; k < RVN_BOSS_SOL_SUMMONS; k++)
        if (boss->summon_idx[k] == (int32_t)slot) boss->summon_idx[k] = -1;
    }
  }
  struct rvn_combatant *enemy = &g_render.combatants[slot];
  rvn_combatant_init(enemy, &g_render.combat_rules, &g_render.char_catalog, char_name, 1, 0);
  enemy->world_entity = UINT32_MAX;
  enemy->x = x; enemy->y = y; enemy->z = z;
  struct npc_render_slot *npc = &g_render.npcs[slot - 1u];
  rvn_actor3d_slot_free(&npc->actor_slot);
  memset(npc, 0, sizeof *npc);
  const struct rvn_char_def *sdef = rvn_char_catalog_find(&g_render.char_catalog, char_name);
  struct rvn_ai_profile aprof;
  if (sdef) rvn_ai_profile_from_char_def(sdef, &aprof);
  else rvn_ai_profile_defaults(&aprof);
  rvn_ai_agent_init(&npc->ai, &aprof, x, y, z, enemy->hp);
  npc->home_x = x;
  npc->home_y = y;
  npc->home_z = z;
  npc->prev_hp = enemy->hp;
  npc->prev_foley_hp = enemy->hp;
  npc->forced_target_idx = -1;
  npc->current_target_idx = -1;
  npc->prev_pos_valid = 0u;
  npc->placement_idx = UINT32_MAX;
  npc->summon_owner = owner_idx;
  npc->script_fade_alpha = 255u;
  npc->magic_cooldown = 60u;
  if (g_render.catalog) {
    for (uint32_t i = 0; i < g_render.catalog->type_count; i++) {
      const struct rvn_catalog_type *t = &g_render.catalog->types[i];
      if (ascii_ieq(t->class_name, "CHARACTER") && ascii_ieq(t->name, char_name)) {
        snprintf(npc->imagery_base, sizeof npc->imagery_base, "%s", t->imagery);
        break;
      }
    }
  }
  npc->is_actor3d = (g_render.actor3d && npc->imagery_base[0] &&
      rvn_actor3d_has_model(g_render.actor3d, npc->imagery_base)) ? 1u : 0u;
  if (start_sleeping) {
    enemy->boss_flags |= RVN_CF_NOAI;
    snprintf(enemy->anim_state, sizeof enemy->anim_state, "sleeping");
  }
  if (g_render.vfx) {
    struct rvn_vfx_spawn_params vp = {
      .model_path = "Imagery/Magic/teleportation.I3D", .x = x, .y = y,
      .z = clamp_camera((int64_t)z + 8, INT32_MIN, INT32_MAX),
      .scale_mul = 1.0f, .frame_rate = 1.0f, .max_ticks = 36u
    };
    (void)rvn_vfx_spawn(g_render.vfx, &vp);
  }
  return (int32_t)slot;
}

static void apply_boss_events(void)
{
  for (uint32_t ei = 0; ei < g_render.boss_sys.event_count; ei++) {
    const struct rvn_boss_event *e = &g_render.boss_sys.events[ei];
    const struct rvn_boss_state *bs = e->boss_idx < g_render.boss_sys.boss_count ?
        &g_render.boss_sys.bosses[e->boss_idx] : NULL;
    switch (e->kind) {
    case RVN_BOSS_EV_VFX:
      if (g_render.vfx && e->path[0]) {
        struct rvn_vfx_spawn_params vp = { .x = e->x, .y = e->y, .z = e->z,
          .scale_mul = 1.0f, .frame_rate = 1.0f, .max_ticks = e->ticks ? e->ticks : 45u };
        snprintf(vp.model_path, sizeof vp.model_path, "%s", e->path);
        (void)rvn_vfx_spawn(g_render.vfx, &vp);
      }
      break;
    case RVN_BOSS_EV_CAST_SPELL:
      if (bs && g_render.runtime && bs->combatant_idx < g_render.combatant_count &&
          g_render.combatant_count > 0)
        (void)rvn_app_runtime_cast_npc_spell(g_render.runtime, &g_render.combatants[bs->combatant_idx],
            &g_render.combatants[0], e->name, &g_render.char_catalog, &g_render.combat_rng, NULL, 0);
      break;
    case RVN_BOSS_EV_SPAWN_SUMMON:
      if (bs) {
        const uint8_t summoner_allied = g_render.npcs && bs->combatant_idx > 0 &&
            bs->combatant_idx < g_render.combatant_count ?
            g_render.npcs[bs->combatant_idx - 1u].allied_to_player : 0u;
        int32_t si = spawn_dynamic_summon(e->name, e->x, e->y, e->z, e->flags != 0,
                                          (int32_t)bs->combatant_idx);
        if (g_render.npcs && si > 0 && (uint32_t)si < g_render.combatant_count)
          g_render.npcs[si - 1u].allied_to_player = summoner_allied;
        if (si >= 0) rvn_boss_system_register_summon(&g_render.boss_sys, e->boss_idx, e->summon_slot, si);
      }
      break;
    case RVN_BOSS_EV_KILL_SUMMON:
      if (e->target_idx > 0 && (uint32_t)e->target_idx < g_render.combatant_count) {
        struct rvn_combatant *c = &g_render.combatants[e->target_idx];
        c->hp = 0; c->state = RVN_COMBAT_DEAD;
        snprintf(c->anim_state, sizeof c->anim_state, "death");
      }
      break;
    case RVN_BOSS_EV_PROP_STATE:
    case RVN_BOSS_EV_PROP_HIDE:
      if (e->entity_idx >= 0 && (uint32_t)e->entity_idx < g_render.entity_state_count) {
        uint32_t pidx = g_render.entity_placement_idx[e->entity_idx];
        if (e->kind == RVN_BOSS_EV_PROP_STATE)
          g_render.entity_script_state[e->entity_idx] = e->value;
        if (pidx < g_render.placement_count) {
          if (e->kind == RVN_BOSS_EV_PROP_STATE && ascii_ieq(e->name, "ForBreakTable") && e->value == 1) {
            g_render.placements[pidx].imagery = "Imagery/Forest/BreakTable.I2D#1:0";
            g_render.placements[pidx].bound = &g_render.break_table_bound;
            expand_sector_cell_for_placement(pidx);
          } else if (e->kind == RVN_BOSS_EV_PROP_HIDE && e->value != 0) {
            g_render.placements[pidx].imagery = NULL;
            g_render.placements[pidx].bound = NULL;
          }
        }
      }
      break;
    case RVN_BOSS_EV_AUDIENCE_ANIM:
      if (bs) for (uint32_t k = 0; k < bs->audience_count; k++) {
        int32_t ai = bs->audience_idx[k];
        if (ai > 0 && (uint32_t)ai < g_render.combatant_count) {
          struct npc_render_slot *npc = &g_render.npcs[ai - 1];
          const struct rvn_combatant *c = &g_render.combatants[ai];
          snprintf(npc->script_anim, sizeof npc->script_anim, "%.31s", e->name);
          npc->script_anim_ticks = 45u;
          npc->target_yaw = yaw_from_world_delta((float)((int64_t)e->look_x - c->x),
                                                  (float)((int64_t)e->look_y - c->y));
          npc->target_yaw_init = 1u;
        }
      }
      break;
    case RVN_BOSS_EV_PLAYER_ANIM:
      snprintf(g_render.script_hero_anim, sizeof g_render.script_hero_anim, "%.31s", e->name);
      g_render.script_hero_anim_ticks = e->ticks ? e->ticks : 45u;
      break;
    case RVN_BOSS_EV_PLAYER_KNOCKBACK:
      if (g_render.combatants && g_render.combatant_count > 0) {
        struct rvn_combatant *pl = &g_render.combatants[0];
        if (pl->boss_flags & RVN_CF_INVULNERABLE)
          break;
        int32_t dmg = e->value > 0 ? e->value : 0;
        int32_t min_hp = (pl->boss_flags & RVN_CF_NODIE) ? 1 : 0;
        pl->hp = pl->hp - min_hp >= dmg ? pl->hp - dmg : min_hp;
        if (pl->hp == 0) {
          pl->state = RVN_COMBAT_DEAD;
          snprintf(pl->anim_state, sizeof pl->anim_state, "death");
        } else {
          if (g_render.nav && g_render.walkmap) {
            double dx = (double)pl->x - (double)e->x;
            double dy = (double)pl->y - (double)e->y;
            double len = hypot(dx, dy);
            if (len == 0.0) { dx = 1.0; dy = 0.0; len = 1.0; }
            int32_t kx = (int32_t)(dx * 48.0 / len);
            int32_t ky = (int32_t)(dy * 48.0 / len);
            (void)rvn_walker_step(&g_render.nav->walker, g_render.walkmap, kx, ky);
            pl->x = g_render.nav->walker.x;
            pl->y = g_render.nav->walker.y;
            pl->z = g_render.nav->walker.z;
          }
          snprintf(g_render.script_hero_anim, sizeof g_render.script_hero_anim, "%.31s", e->name);
          g_render.script_hero_anim_ticks = 24u;
        }
      }
      break;
    }
  }
  rvn_boss_system_clear_events(&g_render.boss_sys);
}

static int32_t npc_target_light_vis(int32_t x, int32_t y, int32_t z)
{
  const int32_t level = g_render.nav->level;
  const int outdoor = level == 0 || level == 5;
  int32_t vis = outdoor ? 85 : 65;
  if (!g_render.world_ptr)
    return vis;

  /* Use the scene's lighting rules at the target, independent of render timing. */
  const struct rvn_catalog_area *area = g_render.catalog ?
      rvn_catalog_find_area(g_render.catalog, level, x, y) : NULL;
  struct rvn_world_view lighting = {0};
  attach_ambient_lighting(&lighting, level, area);
  if (lighting.ambient_enable) {
    const int32_t ambient = (lighting.ambient_r + lighting.ambient_g + lighting.ambient_b) / 3;
    vis = outdoor ? vis + (ambient - 56) / 2 : 30 + ambient * 70 / 255;
  }
  for (uint32_t i = 0; i < g_render.world_light_count && vis < 100; i++) {
    const struct rvn_world_light *light = &g_render.world_lights[i];
    const int64_t r = (int64_t)light->radius;
    const int64_t dx = (int64_t)x - light->x;
    const int64_t dy = (int64_t)y - light->y;
    const int64_t dz = (int64_t)z - light->z;
    if (dx <= -r || dx >= r || dy <= -r || dy >= r || dz <= -r || dz >= r)
      continue;
    const uint64_t radius_sq = (uint64_t)light->radius * light->radius;
    const uint64_t d2 = world_distance_sq(x, y, z, light->x, light->y, light->z);
    if (d2 < radius_sq) {
      const double falloff = 1.0 - sqrt((double)d2) / light->radius;
      vis += (int32_t)(40.0 * light->intensity / 255.0 * falloff);
    }
  }
  return clamp_camera(vis, 0, 100);
}

static int32_t npc_target_noise(const struct rvn_combatant *c, uint8_t moving)
{
  if (c && c->invis_ticks > 0) return 5;
  if (c && c->is_player) {
    if (moving && g_render.player_move_mode == 2u)
      return clamp_camera(20 - (int64_t)c->stealth_bonus, 10, 20);
  }
  if (c->state == RVN_COMBAT_WINDUP || c->state == RVN_COMBAT_RECOVERY)
    return 100;
  return moving ? 80 : 15;
}

static int npc_target_alive(uint32_t idx)
{
  const struct rvn_combatant *c = &g_render.combatants[idx];
  if (c->hp <= 0 || c->state == RVN_COMBAT_DEAD)
    return 0;
  if (idx == 0u)
    return 1;
  const struct npc_render_slot *npc = &g_render.npcs[idx - 1u];
  return !npc->script_deleted && !npc->script_invisible;
}

static int npc_has_ranged_opener(const struct rvn_char_catalog *chars,
                                const struct rvn_char_def *def,
                                const struct rvn_combatant *enemy, int32_t dist)
{
  if (def->first_attack >= chars->attack_count)
    return 0;
  const uint32_t available = chars->attack_count - def->first_attack;
  const uint32_t count = def->attack_count < available ? def->attack_count : available;
  for (uint32_t i = 0; i < count; i++) {
    const struct rvn_char_attack *atk = &chars->attacks[def->first_attack + i];
    if (atk->chain_name[0] || dist < atk->select_min_dist || dist > atk->select_max_dist ||
        (atk->flags & (RVN_CA_MAGICATTACK | RVN_CA_DEATH | RVN_CA_ACTION |
                       RVN_CA_ATTACKSTUN | RVN_CA_ATTACKDOWN)) ||
        ascii_ieq(atk->anim_name, "sunsetflipper"))
      continue;
    if (atk->flags & RVN_CA_PLAYANIM) {
      if (!enemy->last_was_playanim && atk->weight_pct > 0)
        return 1;
    } else if (atk->weapon_mask & enemy->weapon_mask) {
      return 1;
    }
  }
  return 0;
}

/* Preserve the rest of a walkmap push across the combat core's push pass. */
static uint8_t defer_knockback(struct rvn_combatant *actor)
{
  const uint8_t ticks = actor->knockback_ticks;
  actor->knockback_ticks = 0u;
  return ticks;
}

static int npc_share_group(const char *a, const char *b)
{
  for (a += strspn(a, ",\r\n \t"); *a; a += strspn(a, ",\r\n \t")) {
    const size_t alen = strcspn(a, ",\r\n");
    size_t an = alen;
    while (an && (a[an - 1u] == ' ' || a[an - 1u] == '\t')) --an;
    for (const char *p = b + strspn(b, ",\r\n \t"); *p; p += strspn(p, ",\r\n \t")) {
      const size_t plen = strcspn(p, ",\r\n");
      size_t pn = plen;
      while (pn && (p[pn - 1u] == ' ' || p[pn - 1u] == '\t')) --pn;
      if (an == pn && SDL_strncasecmp(a, p, an) == 0)
        return 1;
      p += plen;
    }
    a += alen;
  }
  return 0;
}

static void npc_alert_allies(uint32_t i, const struct rvn_char_def *enemy_def)
{
  if (!enemy_def || !enemy_def->groups[0])
    return;
  const struct rvn_combatant *enemy = &g_render.combatants[i];
  const struct rvn_char_catalog *chars = &g_render.char_catalog;
  for (uint32_t j = 1; j < g_render.combatant_count; j++) {
    struct npc_render_slot *ally = &g_render.npcs[j - 1u];
    const struct rvn_combatant *c = &g_render.combatants[j];
    if (j != i && !ally->alert_ticks && !ally->script_passive && !ally->script_ai_disabled &&
        !(c->boss_flags & RVN_CF_NOAI) && npc_target_alive(j) &&
        c->char_idx >= 0 && (uint32_t)c->char_idx < chars->char_count &&
        planar_distance_sq(enemy->x, enemy->y, c->x, c->y) <= 256u * 256u &&
        npc_share_group(enemy_def->groups, chars->chars[c->char_idx].groups))
      ally->alert_ticks = 150u;
  }
}

static void npc_step_goal(struct rvn_combatant *enemy, struct npc_render_slot *npc,
                          int32_t x, int32_t y)
{
  if (x != enemy->x || y != enemy->y)
    npc->target_yaw = yaw_from_world_delta((float)((int64_t)x - enemy->x),
                                          (float)((int64_t)y - enemy->y));
  if (step_npc_toward(enemy, npc, x, y))
    npc->moving = 1u;
}

static void npc_approach(uint32_t i, const struct rvn_combatant *target,
                         int32_t tx, int32_t ty)
{
  struct rvn_combatant *enemy = &g_render.combatants[i];
  struct npc_render_slot *npc = &g_render.npcs[i - 1u];
  struct rvn_nav_actor *nav = &npc->ai_nav;
  int32_t gx = tx, gy = ty;
  const double dx = (double)tx - enemy->x, dy = (double)ty - enemy->y;
  const double distance = hypot(dx, dy);
  if (distance == 0.0 || !g_render.walkmap)
    return;
  const double ux = dx / distance, uy = dy / distance;
  if (npc->strafe_ticks == 0u) {
    uint64_t nearest = 48u * 48u + 1u;
    const struct rvn_combatant *blocker = NULL;
    for (uint32_t j = 1; j < g_render.combatant_count; j++) {
      const struct rvn_combatant *c = &g_render.combatants[j];
      if (j == i || c == target || !npc_target_alive(j) ||
          llabs((int64_t)c->z - enemy->z) > RVN_COMBAT_MAX_Z_REACH)
        continue;
      const uint64_t d2 = planar_distance_sq(enemy->x, enemy->y, c->x, c->y);
      if (d2 >= nearest)
        continue;
      const double bx = (double)c->x - enemy->x, by = (double)c->y - enemy->y;
      const double ahead = bx * ux + by * uy;
      if (ahead > 0.0 && ahead < distance && fabs(ux * by - uy * bx) <= 24.0) {
        nearest = d2;
        blocker = c;
      }
    }
    if (blocker) {
      npc->strafe_dir = (int8_t)rvn_ai_flank_strafe_dir(
          enemy->x, enemy->y, tx, ty, blocker->x, blocker->y);
      if (!npc->strafe_dir) {
        const double side = ux * ((double)blocker->y - enemy->y) -
                            uy * ((double)blocker->x - enemy->x);
        npc->strafe_dir = side > 0.0 ? -1 : 1;
      }
      npc->strafe_ticks = 12u;
    }
  }
  if (npc->strafe_ticks && npc->strafe_dir) {
    const double forward = fmin(distance, 48.0);
    gx = clamp_camera(llround(enemy->x + ux * forward - uy * 48.0 * npc->strafe_dir),
                      INT32_MIN, INT32_MAX);
    gy = clamp_camera(llround(enemy->y + uy * forward + ux * 48.0 * npc->strafe_dir),
                      INT32_MIN, INT32_MAX);
  }

  if (nav->has_goal && planar_distance_sq(tx, ty, nav->goal_x, nav->goal_y) > 32u * 32u)
    rvn_nav_clear_goal(nav);
  while (nav->path_idx < nav->path_count &&
         planar_distance_sq(enemy->x, enemy->y, nav->path_x[nav->path_idx],
                            nav->path_y[nav->path_idx]) <= 4u * 4u)
    nav->path_idx++;
  if (nav->path_idx < nav->path_count) {
    npc_step_goal(enemy, npc, nav->path_x[nav->path_idx], nav->path_y[nav->path_idx]);
    if (npc->moving || npc->repath_ticks)
      return;
  } else {
    npc_step_goal(enemy, npc, gx, gy);
    if (npc->moving || npc->repath_ticks)
      return;
  }

  nav->walker = (struct rvn_walker){
    .x = enemy->x, .y = enemy->y, .z = enemy->z,
    .step_up = RVN_WALK_DEFAULT_STEP_UP, .step_down = RVN_WALK_DEFAULT_STEP_DOWN
  };
  (void)rvn_nav_plan_goal(nav, g_render.walkmap, tx, ty);
  npc->repath_ticks = 15u;
  if (nav->path_idx < nav->path_count)
    npc_step_goal(enemy, npc, nav->path_x[nav->path_idx], nav->path_y[nav->path_idx]);
}

static int32_t npc_eye_z(int32_t z)
{
  return clamp_camera((int64_t)z + 50, INT32_MIN, INT32_MAX);
}

static int spawn_arrow_projectile(int32_t shooter_idx, int32_t target_idx, int is_player,
    const struct rvn_combatant *shooter, int32_t tx, int32_t ty, int32_t tz,
    const struct rvn_char_attack *atk_opt)
{
  struct arrow_projectile *a = NULL;
  for (size_t i = 0; i < sizeof g_render.arrows / sizeof g_render.arrows[0]; i++)
    if (!g_render.arrows[i].active) { a = &g_render.arrows[i]; break; }
  if (!a) return 0;
  double dx = (double)tx - shooter->x, dy = (double)ty - shooter->y;
  double dz = (double)tz - shooter->z;
  double len = sqrt(dx * dx + dy * dy + dz * dz);
  if (len < 1.0) {
    int32_t fx, fy;
    rvn_nav_facing_unit(shooter->facing, &fx, &fy);
    dx = fx; dy = fy; dz = 0.0;
    len = sqrt(dx * dx + dy * dy);
    if (len < 1.0) { dx = 1.0; dy = 0.0; len = 1.0; }
  }
  *a = (struct arrow_projectile){
    .active = 1u, .is_player = (uint8_t)(is_player != 0),
    .shooter_idx = shooter_idx, .target_idx = target_idx,
    .x = shooter->x, .y = shooter->y, .z = (double)shooter->z + 50.0,
    .vx = dx * 24.0 / len, .vy = dy * 24.0 / len, .vz = dz * 24.0 / len,
    .frames_left = 60.0, .weapon_damage = shooter->weapon_damage > 0 ? shooter->weapon_damage : 10,
    .weapon_damage_mod = shooter->weapon_damage_mod,
    .atk_damage_mod = atk_opt ? atk_opt->damage_mod : 0,
    .attack_skill = atk_opt ? atk_opt->attack_skill : 0,
    .weapon_skill = atk_opt ? atk_opt->weapon_skill : 0,
    .attack_mod = shooter->attack_mod, .shooter_level = shooter->level
  };
  const struct rvn_vfx_spawn_params vfx = {
    .model_path = "Imagery/Misc/arrow.I3D", .kind = RVN_VFX_PROJECTILE,
    .x = shooter->x, .y = shooter->y, .z = npc_eye_z(shooter->z),
    .target_x = tx, .target_y = ty, .target_z = npc_eye_z(tz),
    .scale_mul = 1.0f, .frame_rate = 1.0f, .speed_per_frame = 24.0f, .max_ticks = 60u
  };
  if (g_render.vfx) (void)rvn_vfx_spawn(g_render.vfx, &vfx);
  if (g_render.runtime) {
    char name[32];
    snprintf(name, sizeof name, "bowshoot%u", 1u + rvn_rng_below(&g_render.combat_sfx_rng, 6u));
    play_sfx_at_world(name, shooter->x, shooter->y, 640, 92);
  }
  return 1;
}

static void play_actor_combat_sfx(const char *actor_name, int kind, int heavy)
{
  struct foley_set {
    const char *aliases;
    const char *sounds[5];
    unsigned counts[5];
  };
  static const struct foley_set sets[] = {
    {"locke|player", {"locattack", "locimpactlow", "locdeath", "loc1block", NULL}, {8, 8, 2, 2, 0}},
    {"druhg|urgg|slagg|sabu", {"druswing", "druimpact", "drudeath", "drublock", "druinc"}, {3, 7, 3, 2, 4}},
    {"skeleton", {"skechop", "skeimpact", "skedeath", "skeblock", NULL}, {4, 5, 1, 3, 0}},
    {"spider|arakna|widowett|recluse|artikulid|solifuge", {"araattack", "araimpact", NULL, NULL, "arahiss"}, {2, 1, 0, 0, 1}},
    {"issathi", {"issbite", "issimpact", "issdeath", "issblock", "issinc1_1"}, {3, 4, 2, 2, 1}},
    {"dorogar", {"dorswing", "dorimpact", "dordeath", NULL, "dorinc"}, {4, 7, 2, 0, 3}},
    {"lurker", {"lurswing", "lurimpact", NULL, NULL, NULL}, {1, 2, 0, 0, 0}},
    {"priest|acolyte|arcanist|druid|invoker|praetor|cinderate|sardok|yhagoro", {"priswing", "priimpact", "prideath", NULL, NULL}, {4, 6, 4, 0, 0}},
    {"jhaga", {"jhachop", NULL, "jhadeath", NULL, NULL}, {3, 0, 4, 0, 0}},
    {"demon|mage", {"demvoscratch", "demvoimpact", "demvodeath", NULL, NULL}, {3, 4, 3, 0, 0}},
    {"dragon", {"draattack", "draimpact", "dradeath", NULL, NULL}, {2, 6, 3, 0, 0}},
    {"hopper", {"hopattack", "hopbackup", "hopdeathheavy", NULL, "hoproar"}, {1, 1, 1, 0, 1}},
    {"kantha", {"kanbite", "kanimpact", "kandead", NULL, "kanbark"}, {1, 2, 1, 0, 1}},
    {"baez", {"baeslap", "baeimpact", "baedeath", NULL, "baeroar"}, {3, 4, 1, 0, 2}}
  };
  const struct foley_set *set = NULL;
  char name[32];
  if (!g_render.runtime || !actor_name || kind < 0 || kind > 4) return;
  for (size_t i = 0; i < sizeof sets / sizeof sets[0] && !set; i++) {
    const char *p = sets[i].aliases;
    while (*p) {
      const char *end = strchr(p, '|');
      size_t len = end ? (size_t)(end - p) : strlen(p);
      char alias[32];
      if (len >= sizeof alias) break;
      memcpy(alias, p, len);
      alias[len] = '\0';
      if (ascii_contains(actor_name, alias)) { set = &sets[i]; break; }
      if (!end) break;
      p = end + 1;
    }
  }
  if (!set) {
    if (kind == 1 || kind == 3) {
      unsigned count = kind == 1 ? 3u : 2u;
      snprintf(name, sizeof name, "%s%usword", kind == 1 ? "impact" : "block",
               1u + rvn_rng_below(&g_render.combat_sfx_rng, count));
      rvn_app_runtime_play_effect_wav(g_render.runtime, name);
    }
    return;
  }
  if (set == &sets[3] && kind == 2) {
    unsigned pick = rvn_rng_below(&g_render.combat_sfx_rng, 3u);
    if (pick == 2u) snprintf(name, sizeof name, "aradeath");
    else snprintf(name, sizeof name, "spideath%u", pick + 1u);
  } else {
    const char *base = set->sounds[kind];
    unsigned count = set->counts[kind];
    if (!base || !count) return;
    if (set == &sets[0] && kind == 1 && heavy) base = "locimpactheavy";
    if (count == 1u) snprintf(name, sizeof name, "%s", base);
    else snprintf(name, sizeof name, "%s%u", base,
                  1u + rvn_rng_below(&g_render.combat_sfx_rng, count));
  }
  rvn_app_runtime_play_effect_wav(g_render.runtime, name);
}

static void step_arrow_projectiles(void)
{
  const struct rvn_char_catalog *chars = &g_render.char_catalog;
  const struct rvn_combat_rules *rules = &g_render.combat_rules;
  const double dt = fmaxf(0.0f, g_render.tick_dt_frames);
  for (size_t j = 0; j < sizeof g_render.arrows / sizeof g_render.arrows[0]; j++) {
    struct arrow_projectile *a = &g_render.arrows[j];
    if (!a->active) continue;
    if (a->frames_left <= 0.0) { a->active = 0u; continue; }
    double step_dt = dt < a->frames_left ? dt : a->frames_left;
    const double old_x = a->x, old_y = a->y, old_z = a->z;
    const int32_t ox = clamp_camera((int64_t)a->x, INT32_MIN, INT32_MAX);
    const int32_t oy = clamp_camera((int64_t)a->y, INT32_MIN, INT32_MAX);
    const int32_t oz = clamp_camera((int64_t)a->z, INT32_MIN, INT32_MAX);
    a->x += a->vx * step_dt; a->y += a->vy * step_dt; a->z += a->vz * step_dt;
    const double new_x = a->x, new_y = a->y, new_z = a->z;
    a->frames_left -= step_dt;
    double seg_dx = new_x - old_x, seg_dy = new_y - old_y, seg_dz = new_z - old_z;
    double seg_len2 = seg_dx * seg_dx + seg_dy * seg_dy;
    int32_t hit_idx = -1;
    double best_t = 2.0;
    for (uint32_t i = 0; i < g_render.combatant_count; i++) {
      if (a->shooter_idx >= 0 && i == (uint32_t)a->shooter_idx) continue;
      if (a->is_player && i == 0u) continue;
      if (!a->is_player) {
        if (a->target_idx >= 0 && (uint32_t)a->target_idx < g_render.combatant_count) {
          if (i != (uint32_t)a->target_idx) continue;
        } else if (i != 0u || a->shooter_idx <= 0 ||
                   (uint32_t)a->shooter_idx >= g_render.combatant_count || !g_render.npcs ||
                   g_render.npcs[a->shooter_idx - 1].script_passive ||
                   g_render.npcs[a->shooter_idx - 1].script_deleted) continue;
      }
      struct rvn_combatant *t = &g_render.combatants[i];
      if (t->hp <= 0 || t->state == RVN_COMBAT_DEAD ||
          (a->is_player && (t->is_player || (g_render.npcs &&
           (g_render.npcs[i - 1u].script_deleted ||
            (g_render.npcs[i - 1u].script_passive && !g_render.npcs[i - 1u].script_aggressive)))))) continue;
      if (t->boss_flags & RVN_CF_INVULNERABLE) continue;
      double tx = t->x, ty = t->y, tz = t->z + 50.0;
      double fraction = seg_len2 > 1e-6 ?
          ((tx - old_x) * seg_dx + (ty - old_y) * seg_dy) / seg_len2 : 0.0;
      if (fraction < 0.0) fraction = 0.0;
      if (fraction > 1.0) fraction = 1.0;
      double cx = old_x + fraction * seg_dx, cy = old_y + fraction * seg_dy;
      double cz = old_z + fraction * seg_dz;
      double pdx = tx - cx, pdy = ty - cy;
      if (pdx * pdx + pdy * pdy <= 28.0 * 28.0 && fabs(tz - cz) <= 64.0 &&
          fraction < best_t && (!g_render.walkmap ||
          rvn_ai_has_walkmap_los(g_render.walkmap, ox, oy, oz,
              clamp_camera((int64_t)cx, INT32_MIN, INT32_MAX),
              clamp_camera((int64_t)cy, INT32_MIN, INT32_MAX),
              clamp_camera((int64_t)cz, INT32_MIN, INT32_MAX)))) {
        best_t = fraction;
        hit_idx = (int32_t)i;
      }
    }
    if (hit_idx >= 0) {
      struct rvn_combatant *t = &g_render.combatants[hit_idx];
      const int blocking = t->state == RVN_COMBAT_BLOCK;
      const int32_t scale = t->is_player ? rules->tohit_range_plyr : rules->tohit_range_char;
      int64_t chance = (int64_t)a->shooter_level * rules->tohit_range_char -
          (int64_t)t->level * scale + rules->tohit_center + a->attack_mod -
          (int64_t)t->defense_mod + a->attack_skill + a->weapon_skill;
      if (blocking) chance -= rules->tohit_block;
      const int hit = rvn_rng_below(&g_render.combat_rng, 100u) <
          (uint32_t)clamp_camera(chance, 5, 95);
      if (hit) {
        const struct rvn_char_def *def = t->char_idx >= 0 &&
            (uint32_t)t->char_idx < chars->char_count ? &chars->chars[t->char_idx] : NULL;
        const int64_t mod = 100 + (int64_t)a->atk_damage_mod + a->weapon_damage_mod -
            (def ? def->damage_mods[RVN_DT_PUNCTURE] : 0);
        int64_t damage = (int64_t)a->weapon_damage * (mod / 100) +
            (int64_t)a->weapon_damage * (mod % 100) / 100 - t->armor_prot;
        if (damage < 1) damage = 1;
        if (t->boss_flags & RVN_CF_HALFDAMAGE_PHYS) damage /= 2;
        if (t->boss_flags & RVN_CF_ARMORED) damage /= 7;
        t->hp = clamp_camera((int64_t)t->hp - damage,
                             (t->boss_flags & RVN_CF_NODIE) ? 1 : 0, INT32_MAX);
        if (a->shooter_idx >= 0 && (uint32_t)a->shooter_idx < g_render.combatant_count)
          g_render.combatants[a->shooter_idx].hits_landed++;
      } else if (blocking) t->hits_blocked++;
      if (g_render.runtime && (hit || blocking)) {
        char name[32];
        if (hit) snprintf(name, sizeof name, "impact%ubow", 1u + rvn_rng_below(&g_render.combat_sfx_rng, 3u));
        else snprintf(name, sizeof name, "block%usword", 1u + rvn_rng_below(&g_render.combat_sfx_rng, 2u));
        play_sfx_at_world(name, t->x, t->y, 640, 92);
      }
      a->active = 0u;
    } else if (g_render.walkmap && !rvn_ai_has_walkmap_los(g_render.walkmap, ox, oy, oz,
        clamp_camera((int64_t)new_x, INT32_MIN, INT32_MAX),
        clamp_camera((int64_t)new_y, INT32_MIN, INT32_MAX),
        clamp_camera((int64_t)new_z, INT32_MIN, INT32_MAX))) {
      a->active = 0u;
    }
    if (a->frames_left <= 0.0) a->active = 0u;
  }
}

static int npc_shoot(struct rvn_combatant *enemy, struct rvn_combatant *target,
                      int32_t x, int32_t y, int32_t z)
{
  const struct rvn_char_catalog *chars = &g_render.char_catalog;
  size_t slot;
  for (slot = 0; slot < sizeof g_render.arrows / sizeof g_render.arrows[0]; slot++)
    if (!g_render.arrows[slot].active) break;
  if (slot == sizeof g_render.arrows / sizeof g_render.arrows[0]) return 0;
  if (rvn_combat_start_named_attack(enemy, chars, "shoot") != 0) return 0;
  const struct rvn_char_attack *atk = &chars->attacks[enemy->active_attack];
  if (!spawn_arrow_projectile((int32_t)(enemy - g_render.combatants),
      (int32_t)(target - g_render.combatants), 0, enemy, x, y, z, atk)) return 0;
  enemy->state = RVN_COMBAT_RECOVERY;
  enemy->hit_resolved = 1u;
  return 1;
}

static int player_script_locked(void)
{
  return g_render.script_control_locked ||
      (g_render.runtime && g_render.runtime->campaign &&
       g_render.runtime->campaign->vm.state == RVN_SCRIPT_VM_WAIT_RESPONSE);
}

static void try_trigger_player_attack(struct rvn_nav_actor *nav, struct rvn_combatant *player, uint8_t button)
{
  sync_spawn_combatant(nav);
  nav->target_entity = rvn_nav_find_target(nav, g_render.world_ptr, g_render.catalog,
                                          "CHARACTER", RVN_NAV_DEFAULT_TARGET_DIST);
  uint64_t d2;
  int32_t dist = 32;
  if (spawn_enemy(RVN_NAV_TARGET_NONE, UINT64_MAX, &d2)) {
    dist = INT32_MAX;
    if (d2 < (uint64_t)INT32_MAX * INT32_MAX) {
      dist = (int32_t)sqrt((double)d2);
      if ((uint64_t)dist * dist > d2)
        dist--;
    }
  }
  if (rvn_boss_try_baez_finisher(&g_render.boss_sys, player, g_render.combatants,
                                g_render.combatant_count)) {
    apply_boss_events();
    return;
  }
  rvn_combat_start_attack(player, &g_render.char_catalog, button ? button : 1u, dist);
}

static void clamp_hud_scrolls(const struct rvn_campaign *camp);

static void try_trigger_player_bow(struct rvn_nav_actor *nav, struct rvn_combatant *player)
{
  if (!nav || player_script_locked() || player->state != RVN_COMBAT_IDLE || player->paralyze_ticks > 0) return;
  sync_spawn_combatant(nav);
  if ((player->weapon_mask & (RVN_WM_BOW | RVN_WM_CROSSBOW)) == 0u) {
    hud_set_toast("No bow equipped"); return;
  }
  struct rvn_campaign *camp = g_render.runtime ? g_render.runtime->campaign : NULL;
  int ammo_slot = -1;
  uint32_t ammo_type_id = 0u;
  if (camp) {
    int32_t want_mtyp = 0;
    for (size_t i = 0; i < RVN_EQ_SLOTS; i++) {
      if (!camp->inv.equipped_valid[i]) continue;
      const struct rvn_item_def *def = rvn_item_catalog_find_type(&camp->items, camp->inv.equipped[i].type_id);
      if (def && def->item_class == RVN_ITEM_RANGEDWEAPON) { want_mtyp = def->ammo_mtyp; break; }
    }
    for (size_t i = 0; i < RVN_EQ_SLOTS; i++) {
      if (!camp->inv.equipped_valid[i] || !camp->inv.equipped[i].count) continue;
      const struct rvn_item_def *def = rvn_item_catalog_find_type(&camp->items, camp->inv.equipped[i].type_id);
      if (def && def->item_class == RVN_ITEM_AMMO && (want_mtyp <= 0 || def->ammo_mtyp == want_mtyp)) {
        ammo_slot = (int)i; ammo_type_id = def->type_id; break;
      }
    }
    for (size_t i = 0; !ammo_type_id && i < camp->inv.bag_count; i++) {
      const struct rvn_item_def *def = rvn_item_catalog_find_type(&camp->items, camp->inv.bag[i].type_id);
      if (camp->inv.bag[i].count && def && def->item_class == RVN_ITEM_AMMO &&
          (want_mtyp <= 0 || def->ammo_mtyp == want_mtyp)) ammo_type_id = def->type_id;
    }
    if (!ammo_type_id) { hud_set_toast("Out of arrows"); return; }
  }
  const struct rvn_combatant *target = spawn_enemy(nav->target_entity, 420u * 420u, NULL);
  int32_t tx, ty, tz = player->z, target_idx = -1;
  if (target) {
    tx = target->x; ty = target->y; tz = target->z;
    target_idx = (int32_t)(target - g_render.combatants);
  } else {
    int32_t dx, dy;
    rvn_nav_facing_unit(nav->facing, &dx, &dy);
    double len = sqrt((double)dx * dx + (double)dy * dy);
    if (len < 1.0) { dx = 1; dy = 0; len = 1.0; }
    tx = clamp_camera((int64_t)player->x + (int64_t)(200.0 * dx / len), INT32_MIN, INT32_MAX);
    ty = clamp_camera((int64_t)player->y + (int64_t)(200.0 * dy / len), INT32_MIN, INT32_MAX);
  }
  if (rvn_combat_start_named_attack(player, &g_render.char_catalog, "shoot") != 0) {
    hud_set_toast("Cannot shoot bow"); return;
  }
  const struct rvn_char_attack *atk =
      ((uint32_t)player->active_attack < g_render.char_catalog.attack_count)
          ? &g_render.char_catalog.attacks[player->active_attack] : NULL;
  if (spawn_arrow_projectile(0, target_idx, 1, player, tx, ty, tz, atk)) {
    if (camp) {
      if (ammo_slot >= 0) {
        if (--camp->inv.equipped[ammo_slot].count == 0u) camp->inv.equipped_valid[ammo_slot] = false;
      } else (void)rvn_inv_remove(&camp->inv, ammo_type_id, 1u);
      clamp_hud_scrolls(camp);
    }
    player->invis_ticks = 0u;
    player->state = RVN_COMBAT_RECOVERY;
    player->hit_resolved = 1u;
  } else player->state = RVN_COMBAT_IDLE;
}

static void drain_pending_game_acts(uint64_t tick_index, int *teleported);

static int try_player_interact(struct rvn_nav_actor *nav, int *teleported)
{
  const struct rvn_catalog_exit *exit_def = NULL;
  if (!g_render.have_spawn)
    return 0;
  if (rvn_nav_try_exit(nav, g_render.world_ptr, g_render.catalog,
                       RVN_NAV_DEFAULT_INTERACT_DIST, &exit_def)) {
    if (exit_def->level == nav->level) {
      if (spawn_nav(nav, g_render.walkmap, nav->level,
                    exit_def->x, exit_def->y, exit_def->z) == RVN_WALK_OK)
        *teleported = 1;
    } else if (switch_world_level(exit_def->level, exit_def->x,
                                  exit_def->y, exit_def->z) == 0) {
      *teleported = 1;
    }
    return 1;
  }
  return script_live_try_interact() || try_loot_or_open_chest(0, 0, 0);
}

static int armor_has_material(const char *name)
{
  static const char *const words[] = {"crimson", "vampire", "black", "shadow", "obsidian",
    "fur", "leather", "animal", "gold", "gilded", "emerald", "green", "jade", "blue",
    "ice", "frost", "sapphire", "bone", "ivory", "steel", "iron", "plate", "chain"};
  for (size_t i = 0; i < sizeof words / sizeof words[0]; i++)
    if (ascii_contains(name, words[i])) return 1;
  return 0;
}

static void sync_hero_gear_visuals(void)
{
  const struct rvn_campaign *camp = g_render.runtime->campaign;
  const struct rvn_item_def *armor = NULL;
  g_render.hero_slots[0].equip_weapon_path[0] = '\0';
  g_render.hero_slots[0].has_armor_tint = 0u;
  for (size_t i = 0; i < RVN_EQ_SLOTS; i++) {
    if (!camp->inv.equipped_valid[i] || !camp->inv.equipped[i].count) continue;
    const struct rvn_item_def *def = rvn_item_catalog_find_type(&camp->items, camp->inv.equipped[i].type_id);
    if (!def) continue;
    if (def->item_class == RVN_ITEM_WEAPON || def->item_class == RVN_ITEM_RANGEDWEAPON)
      snprintf(g_render.hero_slots[0].equip_weapon_path, sizeof g_render.hero_slots[0].equip_weapon_path, "%s", def->imagery);
    if (def->item_class == RVN_ITEM_ARMOR &&
        (!armor || ((!ascii_contains(armor->name, "chest") && !ascii_contains(armor->name, "body")) &&
         (ascii_contains(def->name, "chest") || ascii_contains(def->name, "body") ||
          (!armor_has_material(armor->name) && armor_has_material(def->name))))))
      armor = def;
  }
  if (armor) {
    static const struct { const char *words[4]; uint8_t r, g, b; } colors[] = {
      {{"crimson", "vampire", NULL}, 168, 42, 42},
      {{"black", "shadow", "obsidian", NULL}, 48, 50, 58},
      {{"fur", "leather", "animal", NULL}, 132, 92, 58},
      {{"gold", "gilded", NULL}, 205, 168, 72},
      {{"emerald", "green", "jade", NULL}, 58, 128, 76},
      {{"blue", "ice", "frost", "sapphire"}, 68, 118, 178},
      {{"bone", "ivory", NULL}, 212, 204, 184},
      {{"steel", "iron", "plate", "chain"}, 148, 156, 168}
    };
    for (size_t i = 0; i < sizeof colors / sizeof colors[0]; i++)
      for (size_t j = 0; j < 4 && colors[i].words[j]; j++)
        if (ascii_contains(armor->name, colors[i].words[j])) {
          g_render.hero_slots[0].armor_tint_r = colors[i].r;
          g_render.hero_slots[0].armor_tint_g = colors[i].g;
          g_render.hero_slots[0].armor_tint_b = colors[i].b;
          g_render.hero_slots[0].has_armor_tint = 1u;
          return;
        }
  }
}

static int64_t fog_floor_div(int64_t a, int64_t b)
{
  int64_t q = a / b, r = a % b;
  return q - (r < 0);
}

static struct fog_chunk *fog_find_chunk(int32_t level, int64_t cx, int64_t cy, int create)
{
  if (cx < INT32_MIN || cx > INT32_MAX || cy < INT32_MIN || cy > INT32_MAX) return NULL;
  struct fog_chunk *slot = NULL, *oldest = NULL;
  for (size_t i = 0; i < 256u; i++) {
    struct fog_chunk *chunk = &g_render.fog_chunks[i];
    if (chunk->used && chunk->level == level && chunk->cx == cx && chunk->cy == cy) {
      slot = chunk;
      break;
    }
    if (!chunk->used && !slot) slot = chunk;
    if (chunk->used && (!oldest || chunk->touch < oldest->touch)) oldest = chunk;
  }
  if (!slot || !slot->used) {
    if (!create) return NULL;
    if (!slot) slot = oldest;
    memset(slot, 0, sizeof *slot);
    slot->used = 1u; slot->level = level; slot->cx = (int32_t)cx; slot->cy = (int32_t)cy;
  }
  if (g_render.fog_touch_seq == UINT32_MAX) {
    for (size_t i = 0; i < 256u; i++) g_render.fog_chunks[i].touch /= 2u;
    g_render.fog_touch_seq /= 2u;
  }
  slot->touch = ++g_render.fog_touch_seq;
  return slot;
}

static struct fog_chunk *fog_get_or_alloc_chunk(int32_t level, int32_t cx, int32_t cy)
{
  return fog_find_chunk(level, cx, cy, 1);
}

static void restore_fog_from_vm(const struct rvn_campaign *camp)
{
  memset(g_render.fog_chunks, 0, sizeof g_render.fog_chunks);
  g_render.fog_touch_seq = 0u;
  g_render.fog_vm_rows = 0u;
  g_render.fog_persist_warned = 0u;
  if (!camp) return;
  for (size_t i = 0; i < camp->vm.var_count; i++) {
    const struct rvn_script_var *var = &camp->vm.vars[i];
    int level, cx, cy;
    unsigned row;
    char extra;
    if (strncmp(var->name, "__rvn_fog_", 10) != 0 ||
        sscanf(var->name + 10, "%d_%d_%d_%u%c", &level, &cx, &cy, &row, &extra) != 4 || row >= 32u)
      continue;
    g_render.fog_vm_rows++;
    struct fog_chunk *chunk = fog_get_or_alloc_chunk(level, cx, cy);
    uint32_t word = (uint32_t)var->value;
    for (unsigned j = 0; j < 4u; j++)
      chunk->bits[row * 4u + j] |= (uint8_t)(word >> (j * 8u));
  }
}

static void fog_mark_cell(int32_t level, int64_t gx, int64_t gy)
{
  int64_t cx = fog_floor_div(gx, 32), cy = fog_floor_div(gy, 32);
  if (cx < INT32_MIN || cx > INT32_MAX || cy < INT32_MIN || cy > INT32_MAX) return;
  struct fog_chunk *chunk = fog_get_or_alloc_chunk(level, (int32_t)cx, (int32_t)cy);
  if (!chunk) return;
  unsigned ly = (unsigned)(gy - cy * 32), lx = (unsigned)(gx - cx * 32);
  size_t bit = (size_t)ly * 32u + lx;
  uint8_t mask = (uint8_t)(1u << (bit % 8u));
  if (chunk->bits[bit / 8u] & mask) return;
  struct rvn_campaign *camp = g_render.runtime ? g_render.runtime->campaign : NULL;
  char key[64];
  if (camp) {
    int32_t saved = 0;
    snprintf(key, sizeof key, "__rvn_fog_%d_%d_%d_%u", (int)level, (int)cx, (int)cy, ly);
    (void)rvn_script_vm_get_var(&camp->vm, key, &saved);
    for (unsigned j = 0; j < 4u; j++)
      chunk->bits[ly * 4u + j] |= (uint8_t)((uint32_t)saved >> (j * 8u));
  }
  if (chunk->bits[bit / 8u] & mask) return;
  chunk->bits[bit / 8u] |= mask;
  if (camp) {
    uint32_t word = 0u;
    for (unsigned j = 0; j < 4u; j++)
      word |= (uint32_t)chunk->bits[ly * 4u + j] << (j * 8u);
    int32_t existing = 0;
    int exists = rvn_script_vm_get_var(&camp->vm, key, &existing);
    if (!exists && (g_render.fog_vm_rows >= RVN_FOG_MAX_VM_ROWS ||
                    camp->vm.var_count >= RVN_PERSIST_MAX_VARS - 4096u)) {
      if (!g_render.fog_persist_warned) {
        g_render.fog_persist_warned = 1u;
        rvn_log(RVN_LOG_WARN, "fog", "fog persistence budget reached (%u rows)",
                g_render.fog_vm_rows);
      }
    } else {
      enum rvn_script_err err = rvn_script_vm_set_var(&camp->vm, key, (int32_t)word);
      if (err == RVN_SCRIPT_OK) {
        if (!exists) g_render.fog_vm_rows++;
      } else if (!g_render.fog_persist_warned) {
        g_render.fog_persist_warned = 1u;
        rvn_log(RVN_LOG_WARN, "fog", "could not persist fog row (%d)", (int)err);
      }
    }
  }
}

static int hud_fog_query(const void *ctx, int64_t wx, int64_t wy)
{
  int64_t gx = fog_floor_div(wx, 64), gy = fog_floor_div(wy, 64);
  int64_t cx = fog_floor_div(gx, 32), cy = fog_floor_div(gy, 32);
  struct fog_chunk *chunk = fog_find_chunk(*(const int32_t *)ctx, cx, cy, 0);
  size_t bit = (size_t)(gy - cy * 32) * 32u + (size_t)(gx - cx * 32);
  if (chunk && (chunk->bits[bit / 8u] & (1u << (bit % 8u)))) return 1;
  if (g_render.runtime && g_render.runtime->campaign &&
      cx >= INT32_MIN && cx <= INT32_MAX && cy >= INT32_MIN && cy <= INT32_MAX) {
    char key[64];
    int32_t word = 0;
    snprintf(key, sizeof key, "__rvn_fog_%d_%d_%d_%u", (int)*(const int32_t *)ctx,
             (int)cx, (int)cy, (unsigned)(gy - cy * 32));
    return rvn_script_vm_get_var(&g_render.runtime->campaign->vm, key, &word) &&
           ((uint32_t)word & (1u << (unsigned)(gx - cx * 32))) != 0;
  }
  return 0;
}

static inline const char *floor_surface_from_imagery(const char *s)
{
    const char *surface = "";
    if (ascii_contains(s, "carpet") || ascii_contains(s, "rug")) surface = "carpet";
    else if (ascii_contains(s, "wood") || ascii_contains(s, "plank") || ascii_contains(s, "bridge") || ascii_contains(s, "dock")) surface = "wood";
    else if (ascii_contains(s, "grass") || ascii_contains(s, "meadow") || ascii_contains(s, "turf")) surface = "grass";
    else if (ascii_contains(s, "dirt") || ascii_contains(s, "mud") || ascii_contains(s, "earth") || ascii_contains(s, "sand")) surface = "dirt";
    else if (ascii_contains(s, "stone") || ascii_contains(s, "cobble") || ascii_contains(s, "tile") || ascii_contains(s, "keep") || ascii_contains(s, "crypt") || ascii_contains(s, "dungeon") || ascii_contains(s, "cave") || ascii_contains(s, "rock")) surface = "stone";
    return surface;
}

static void check_floor_placement(uint32_t i, int32_t wx, int32_t wy,
                                  uint64_t *best, uint32_t *best_idx, const char **result)
{
  if (i >= g_render.placement_count) return;
  const struct rvn_sprite_placement *p = &g_render.placements[i];
  if (!(p->flags & RVN_SPRITE_FLAG_FLOOR) || !p->imagery) return;
  const uint64_t d = planar_distance_sq(wx, wy, p->x, p->y);
  if (d > *best || (d == *best && i >= *best_idx)) return;
  const char *surface = floor_surface_from_imagery(p->imagery);
  if (*surface) { *best = d; *best_idx = i; *result = surface; }
}

static const char *detect_floor_surface(int32_t wx, int32_t wy)
{
  const char *result = "";
  uint64_t best = 72u * 72u + 1u;
  uint32_t best_idx = 0;
  if (g_render.sector_cells && g_render.sector_cell_count > 0 && g_render.sector_items) {
    for (uint32_t c = 0; c < g_render.sector_cell_count; c++) {
      const struct sector_cell *cell = &g_render.sector_cells[c];
      if (wx < (int64_t)cell->min_x - 72 || wx > (int64_t)cell->max_x + 72 ||
          wy < (int64_t)cell->min_y - 72 || wy > (int64_t)cell->max_y + 72) continue;
      for (uint32_t j = 0; j < cell->count; j++)
        check_floor_placement(g_render.sector_items[cell->start + j], wx, wy, &best, &best_idx, &result);
    }
    if (g_render.have_spawn)
      check_floor_placement(g_render.spawn_placement_idx, wx, wy, &best, &best_idx, &result);
    for (uint32_t s = 1; s < g_render.coop_seat_count; s++)
      check_floor_placement(g_render.coop_placement_idx[s], wx, wy, &best, &best_idx, &result);
    for (uint32_t n = 1; n < g_render.combatant_count; n++)
      check_floor_placement(g_render.npcs[n - 1].placement_idx, wx, wy, &best, &best_idx, &result);
  } else {
    for (uint32_t i = 0; i < g_render.placement_count; i++)
      check_floor_placement(i, wx, wy, &best, &best_idx, &result);
  }
  return result;
}

struct ambient_sfx_source { int32_t x, y; uint64_t d2; };

static void check_ambient_sfx_placement(uint32_t i, int32_t wx, int32_t wy,
                                        struct ambient_sfx_source *fire, struct ambient_sfx_source *water)
{
  if (i >= g_render.placement_count) return;
  const struct rvn_sprite_placement *p = &g_render.placements[i];
  const char *s = p->imagery;
  if (!s) return;
  const uint64_t d = planar_distance_sq(wx, wy, p->x, p->y);
  if (d < fire->d2 && d <= 320u * 320u && (ascii_contains(s, "torch") || ascii_contains(s, "brazier") || ascii_contains(s, "fire")))
    *fire = (struct ambient_sfx_source){p->x, p->y, d};
  if (d < water->d2 && d <= 360u * 360u && (ascii_contains(s, "water") || ascii_contains(s, "waterfall")))
    *water = (struct ambient_sfx_source){p->x, p->y, d};
}

static void flush_runtime_settings(void)
{
  if (g_interactive_run && g_render.runtime && g_settings_path && *g_settings_path) {
    const struct rvn_screen_options *opts = &g_render.runtime->screen.opts;
    const struct rvn_screen_options *saved = &g_render.saved_opts;
    if (!g_render.settings_dirty &&
        !(g_render.saved_opts_valid &&
          (opts->master_vol != saved->master_vol ||
           opts->music_vol != saved->music_vol ||
           opts->gamma_x100 != saved->gamma_x100 ||
           opts->violence_level != saved->violence_level ||
           opts->show_fps != saved->show_fps ||
           opts->enhanced_gfx != saved->enhanced_gfx)))
      return;
    char value[16];
    const char *sections[] = {"audio", "audio", "video", "gameplay", "video", "video"};
    const char *keys[] = {"master_vol", "music_vol", "gamma", "violence", "show_fps", "enhanced"};
    unsigned vals[] = {opts->master_vol, opts->music_vol, opts->gamma_x100,
                       opts->violence_level, opts->show_fps, opts->enhanced_gfx};
    for (size_t i = 0; i < 6u; i++) {
      snprintf(value, sizeof value, "%u", vals[i]);
      (void)rvn_settings_set(&g_ini, sections[i], keys[i], value);
    }
    if (rvn_settings_save(g_settings_path, &g_ini) != 0) {
      rvn_log(RVN_LOG_WARN, "settings", "could not save %s", g_settings_path);
    } else {
      g_render.saved_opts = *opts;
      g_render.settings_dirty = 0u;
    }
  }
}

static void on_tick(uint64_t tick_index, void *ud)

{
  uint64_t *executed = ud;
  struct rvn_cmd cmd;
  struct rvn_world_view *view = &g_render.scene.world;
  struct rvn_nav_actor *nav = g_render.nav;
  struct rvn_nav_actor before = nav ? *nav : (struct rvn_nav_actor){0};
  struct rvn_combatant *player = g_render.combatants;
  uint64_t before_combat = rvn_combat_digest(g_render.combatants, g_render.combatant_count);
  int teleported = 0;
  int load_rc = 0;
  const uint32_t fog_campaign_gen_before_tick = g_render.fog_campaign_gen;
  static enum rvn_screen_id prev_menu_screen = RVN_SCREEN_COUNT;

  if (g_render.runtime) {
    struct rvn_app_runtime *rt = g_render.runtime;
    enum rvn_screen_id screen = rvn_screen_current(&rt->screen);
    if (rvn_hud_art_has_hud(rt->hud_art) &&
        (screen == RVN_SCREEN_INVENTORY || screen == RVN_SCREEN_SPELLS || screen == RVN_SCREEN_MAP)) {
      g_render.hud_tab = screen == RVN_SCREEN_INVENTORY ? 0u : screen == RVN_SCREEN_SPELLS ? 2u : 3u;
      rvn_screen_pop(&rt->screen);
      if (rvn_screen_current(&rt->screen) == RVN_SCREEN_PAUSE)
        rvn_screen_pop(&rt->screen);
      screen = rvn_screen_current(&rt->screen);
    }
    if (g_render.fog_campaign_gen != rt->campaign_gen) {
      g_render.fog_campaign_gen = rt->campaign_gen;
      restore_fog_from_vm(rt->campaign);
    }
    rvn_audio_device_lock(rt->audio_dev);
    rvn_audio_mixer_set_volumes(&rt->audio, rt->screen.opts.master_vol > 100u ? 100u : rt->screen.opts.master_vol,
                                rt->audio.sfx_vol, rt->screen.opts.music_vol > 100u ? 100u : rt->screen.opts.music_vol);
    rvn_audio_device_unlock(rt->audio_dev);
    if (prev_menu_screen == RVN_SCREEN_OPTIONS && screen != RVN_SCREEN_OPTIONS)
      g_render.settings_dirty = 1u;
    prev_menu_screen = screen;
  }
  flush_runtime_settings();
  if (g_render.have_spawn && nav) {
    int64_t cx = fog_floor_div(nav->walker.x, 64);
    int64_t cy = fog_floor_div(nav->walker.y, 64);
    for (int dy = -5; dy <= 5; dy++) for (int dx = -5; dx <= 5; dx++) {
      int64_t x = cx + dx, y = cy + dy;
      int64_t wx = x * 64 + 32;
      int64_t wy = y * 64 + 32;
      int64_t ax = wx - nav->walker.x, ay = wy - nav->walker.y;
      if (ax * ax + ay * ay <= 280 * 280) fog_mark_cell(nav->level, x, y);
    }
  }
  if (g_render.have_spawn && nav && g_render.runtime && !rvn_app_runtime_menu_blocks_gameplay(g_render.runtime)) {
    if (g_render.ambient_sfx_ticks) g_render.ambient_sfx_ticks--;
    if (!g_render.ambient_sfx_ticks) {
      struct ambient_sfx_source fire = {0, 0, UINT64_MAX}, water = {0, 0, UINT64_MAX};
      g_render.ambient_sfx_ticks = (uint16_t)(140u + rvn_rng_below(&g_render.combat_sfx_rng, 160u));
      if (g_render.sector_cells && g_render.sector_cell_count > 0 && g_render.sector_items) {
        const int32_t wx = nav->walker.x, wy = nav->walker.y;
        for (uint32_t c = 0; c < g_render.sector_cell_count; c++) {
          const struct sector_cell *cell = &g_render.sector_cells[c];
          if (wx < (int64_t)cell->min_x - 360 || wx > (int64_t)cell->max_x + 360 ||
              wy < (int64_t)cell->min_y - 360 || wy > (int64_t)cell->max_y + 360) continue;
          for (uint32_t j = 0; j < cell->count; j++)
            check_ambient_sfx_placement(g_render.sector_items[cell->start + j], wx, wy, &fire, &water);
        }
        if (g_render.have_spawn)
          check_ambient_sfx_placement(g_render.spawn_placement_idx, wx, wy, &fire, &water);
        for (uint32_t s = 1; s < g_render.coop_seat_count; s++)
          check_ambient_sfx_placement(g_render.coop_placement_idx[s], wx, wy, &fire, &water);
        for (uint32_t n = 1; n < g_render.combatant_count; n++)
          check_ambient_sfx_placement(g_render.npcs[n - 1].placement_idx, wx, wy, &fire, &water);
      } else {
        for (uint32_t i = 0; i < g_render.placement_count; i++)
          check_ambient_sfx_placement(i, nav->walker.x, nav->walker.y, &fire, &water);
      }
      const char *area = g_render.last_area_name;
      const char *sound = fire.d2 != UINT64_MAX ? (rvn_rng_below(&g_render.combat_sfx_rng, 2u) ? "torch" : "torchverb") :
          water.d2 != UINT64_MAX ? "waterfall" :
          (ascii_contains(area, "lava") || ascii_contains(area, "volcano") || ascii_contains(area, "inferno")) ? "firewind" :
          (ascii_contains(area, "cave") || ascii_contains(area, "dungeon") || ascii_contains(area, "crypt") || ascii_contains(area, "mine")) ? "cave" : "wind";
      if (fire.d2 != UINT64_MAX)
        play_sfx_at_world(sound, fire.x, fire.y, 420, 88);
      else if (water.d2 != UINT64_MAX)
        play_sfx_at_world(sound, water.x, water.y, 480, 88);
      else rvn_app_runtime_play_effect_wav(g_render.runtime, sound);
    }
  }

  *executed += 1;
  if (g_render.have_spawn && g_render.hero_is_actor3d[0] && g_render.runtime && g_render.runtime->campaign)
    sync_hero_gear_visuals();
  if (g_render.runtime && (rvn_app_runtime_menu_blocks_gameplay(g_render.runtime) || g_render.runtime->movie_active_intro))
    g_render.mouse_in_window = g_render.drag_pending = g_render.drag_active = 0u;
  /* L0-4: stamp this tick, then drain every seat's queue — the sim will
   * consume exactly this interface from its slice on. */
  rvn_input_begin_tick(tick_index);
  if (g_render.level_fade_ticks > 0u)
    g_render.level_fade_ticks--;
  if (g_render.world_active && g_render.have_spawn && g_render.combatant_count > 0 &&
      player && !rvn_app_runtime_menu_blocks_gameplay(g_render.runtime)) {
    if (player->hp <= 0 || player->state == RVN_COMBAT_DEAD) {
      if (g_render.death_delay_ticks < UINT16_MAX)
        g_render.death_delay_ticks++;
      if (g_render.death_delay_ticks >= 45u)
        g_render.death_overlay_active = 1u;
    } else {
      g_render.death_delay_ticks = 0u;
      g_render.death_overlay_active = 0u;
    }
  }
  if (rvn_app_runtime_menu_blocks_gameplay(g_render.runtime) || player_script_locked() ||
      g_render.death_overlay_active)

    g_render.attack_buf_ticks = g_render.cast_buf_ticks = 0u;
  if (g_render.death_overlay_active) {
    memset(g_render.pan_x, 0, sizeof g_render.pan_x);
    memset(g_render.pan_y, 0, sizeof g_render.pan_y);
    if (g_render.nav) rvn_nav_clear_goal(g_render.nav);
  }
  for (uint8_t seat = 0; seat < RVN_SEAT_MAX; seat++) {
    while (rvn_input_take(seat, &cmd)) {
      g_input.cmds++;
      rvn_log(RVN_LOG_TRACE, "input",
              "tick %" PRIu64 " seat %u: %s %s (edge %u, value %d)",
              cmd.tick, (unsigned)cmd.seat, rvn_action_name(cmd.action),
              rvn_action_is_menu(cmd.action) ? "menu" : "gameplay",
              (unsigned)cmd.edge, (int)cmd.value);
      if (g_render.death_overlay_active) {
        memset(g_render.pan_x, 0, sizeof g_render.pan_x);
        memset(g_render.pan_y, 0, sizeof g_render.pan_y);
        if (g_render.nav) rvn_nav_clear_goal(g_render.nav);
        continue;
      }
      if (g_render.runtime) {
        if (cmd.action == RVN_ACT_CAST && cmd.edge == RVN_EDGE_PRESS && cmd.seat == 0 &&
            g_render.have_spawn && g_render.combatant_count > 0 &&
            !player_script_locked() && !rvn_app_runtime_menu_blocks_gameplay(g_render.runtime) &&
            (player->state != RVN_COMBAT_IDLE || g_render.runtime->seat_spell_cooldown[0] > 0u)) {
          g_render.cast_buf_ticks = 6u;
          continue;
        }
        int handled = rvn_app_runtime_handle_cmd(
            g_render.runtime, &cmd, g_render.combatants, g_render.combatant_count,
            g_render.have_spawn ? nav : NULL, &g_render.combat_rng);
        if (g_render.runtime->screen.should_quit) {
          rvn_platform_request_quit();
          return;
        }
        if (rvn_app_runtime_menu_blocks_gameplay(g_render.runtime)) {
          g_render.pending_act_count = 0u;
          g_render.attack_buf_ticks = g_render.cast_buf_ticks = 0u;
          memset(g_render.pan_x, 0, sizeof g_render.pan_x);
          memset(g_render.pan_y, 0, sizeof g_render.pan_y);
          clear_mouse_steer();
          continue;
        }
        if (handled)
          continue;
      }
      if (!g_render.world_active)
        continue;
      switch (cmd.action) {
      case RVN_ACT_MOVE_X:
      case RVN_ACT_MOVE_Y:
        if (cmd.seat < RVN_SEAT_MAX) {
          int32_t *axis = cmd.action == RVN_ACT_MOVE_X ? g_render.pan_x : g_render.pan_y;
          int32_t value = cmd.value;
          if (cmd.edge == RVN_EDGE_RELEASE)
            value = 0;
          else if (cmd.edge == RVN_EDGE_PRESS)
            value *= RVN_NAV_AXIS_MAX;
          axis[cmd.seat] = value;
        }
        break;
      case RVN_ACT_ATTACK:
        if (cmd.edge != RVN_EDGE_PRESS || cmd.seat != 0)
          break;
        if (g_render.have_spawn && g_render.combatant_count > 0 && !player_script_locked()) {
          if (player->state == RVN_COMBAT_IDLE)
            try_trigger_player_attack(nav, player, 1u);
          else {
            g_render.attack_buf_ticks = 6u;
            g_render.attack_buf_button = 1u;
          }
        } else if (!g_render.have_spawn && view->zoom_shift > 0) {
          view->zoom_shift--;
        }
        break;
      case RVN_ACT_INTERACT: {
        if (g_render.combatant_count > 0 && player && (player->hp <= 0 || player->state == RVN_COMBAT_DEAD)) break;
        if (cmd.edge != RVN_EDGE_PRESS)
          break;
        if (!try_player_interact(nav, &teleported) && view->zoom_shift < 8)
          view->zoom_shift++;
        player = g_render.combatants;
        break;
      }
      default:
        break;
      }
    }
  }
  if (rvn_app_runtime_menu_blocks_gameplay(g_render.runtime)) {
    g_render.pending_act_count = 0u;
    if (g_render.combatants && g_render.combatant_count > 0) g_render.combatants[0].hold_block = 0u;
  }
  if (g_render.combatants && g_render.combatant_count > 0 &&
      (g_render.combatants[0].hp <= 0 || g_render.combatants[0].state == RVN_COMBAT_DEAD || g_render.death_overlay_active))
    g_render.combatants[0].hold_block = 0u;
  drain_pending_game_acts(tick_index, &teleported);
  player = g_render.combatants;
  nav = g_render.nav;
  if (player_script_locked() || rvn_app_runtime_menu_blocks_gameplay(g_render.runtime) ||
      g_render.death_overlay_active) {
    g_render.attack_buf_ticks = g_render.cast_buf_ticks = 0u;
  } else if (g_render.have_spawn && g_render.combatant_count > 0) {
    if (g_render.attack_buf_ticks > 0u) {
      if (player->state == RVN_COMBAT_IDLE) {
        g_render.attack_buf_ticks = 0u;
        try_trigger_player_attack(nav, player, g_render.attack_buf_button);
      } else {
        g_render.attack_buf_ticks--;
      }
    }
    if (g_render.cast_buf_ticks > 0u && g_render.runtime) {
      if (player->state == RVN_COMBAT_IDLE && g_render.runtime->seat_spell_cooldown[0] == 0u) {
        struct rvn_cmd cast_cmd = {
          .tick = tick_index, .seat = 0, .action = RVN_ACT_CAST, .edge = RVN_EDGE_PRESS
        };
        g_render.cast_buf_ticks = 0u;
        (void)rvn_app_runtime_handle_cmd(g_render.runtime, &cast_cmd, g_render.combatants,
                                         g_render.combatant_count, nav, &g_render.combat_rng);
      } else {
        g_render.cast_buf_ticks--;
      }
    }
  }
  if (g_render.runtime) {
    load_rc = rvn_app_runtime_process_save_op(
        g_render.runtime, g_render.world_mut, g_render.walkmap_mut,
        g_render.catalog, g_render.combatants, g_render.combatant_count,
        g_render.have_spawn ? nav : NULL);
    if (g_render.runtime->screen.should_quit) {
      rvn_platform_request_quit();
      return;
    }
    if (load_rc == 1) populate_world_loot_and_chests();
    if (g_render.fog_campaign_gen != g_render.runtime->campaign_gen || load_rc >= 1) {
      g_render.fog_campaign_gen = g_render.runtime->campaign_gen;
      restore_fog_from_vm(g_render.runtime->campaign);
    }
    if (load_rc == 2) {
      clear_arena_stash_runtime();
      rebuild_loaded_world_view();
      if (g_render.failed)
        return;
      rvn_app_runtime_apply_combat_roster(g_render.runtime, g_render.combatants,
                                         g_render.combatant_count);
      player = g_render.combatants;
    }
    if (fog_campaign_gen_before_tick != g_render.runtime->campaign_gen || load_rc >= 1) {
      load_arena_stash_from_vm(g_render.runtime->campaign);
      load_hud_orbs_from_vm(g_render.runtime->campaign);
    }
    if (load_rc >= 1) {
      if (g_render.runtime->campaign && g_render.combatants && g_render.combatant_count > 0) {
        struct rvn_campaign *camp = g_render.runtime->campaign;
        struct rvn_combatant *hero = &g_render.combatants[0];
        int32_t hp = hero->hp, mana = hero->mana, stamina = hero->stamina;
        int32_t max_hp = hero->max_hp, max_mana = hero->max_mana, max_stamina = hero->max_stamina;
        rvn_char_sheet_apply_to_combatant(&camp->sheet, &camp->prog_rules,
                                          &camp->combat_rules, hero);
        rvn_inv_sync_equipment(&camp->inv, &camp->items, hero);
        hero->hp = hp;
        hero->mana = mana;
        hero->stamina = stamina;
        if (max_hp > hero->max_hp) hero->max_hp = max_hp;
        if (max_mana > hero->max_mana) hero->max_mana = max_mana;
        if (max_stamina > hero->max_stamina) hero->max_stamina = max_stamina;
        if (hero->max_hp < hp) hero->max_hp = hp;
        if (hero->max_mana < mana) hero->max_mana = mana;
        if (hero->max_stamina < stamina) hero->max_stamina = stamina;
        sync_hero_gear_visuals();
      }
      g_render.pending_act_count = 0u;
      if (g_render.combatants && g_render.combatant_count > 0) g_render.combatants[0].hold_block = 0u;
      memset(g_render.blood_decals, 0, sizeof g_render.blood_decals);
      g_render.blood_decal_cursor = 0u;
      g_render.death_overlay_active = 0u;
      g_render.death_delay_ticks = 0u;
      g_render.death_focus = 0;
      g_render.death_respawn_valid = 0u;
      if (g_render.have_spawn && nav) {
        g_render.death_respawn_valid = 1u;
      }
      memset(g_render.arrows, 0, sizeof g_render.arrows);
      g_render.attack_buf_ticks = g_render.cast_buf_ticks = 0u;
      g_render.move_ramp = 0.0f;
      g_render.move_accum = 0.0f;
      g_render.cam_smooth_init = 0;
      memset(g_render.hero_move_hold, 0, sizeof g_render.hero_move_hold);
      memset(g_render.pan_x, 0, sizeof g_render.pan_x);
      memset(g_render.pan_y, 0, sizeof g_render.pan_y);
      memset(g_render.hero_yaw_init, 0, sizeof g_render.hero_yaw_init);
      clear_mouse_steer();
      teleported = 0;
      if (g_render.have_spawn) {
        int32_t ox = 0, oy = 0;
        camera_hud_offset(view->zoom_shift, &ox, &oy);
        view->cam_x = clamp_camera((int64_t)nav->walker.x + ox, INT32_MIN, INT32_MAX);
        view->cam_y = clamp_camera((int64_t)nav->walker.y + oy, INT32_MIN, INT32_MAX);
        view->cam_z = clamp_camera(nav->walker.z, INT32_MIN, INT32_MAX);
        sync_spawn_combatant(nav);
        if (g_render.runtime->coop_active)
          sync_coop_placements();
        refresh_spawn_marker();
        before = *nav;
      }
      if (g_render.combatant_count > 0 && g_render.combatants) {
        g_render.prev_player_hp = g_render.combatants[0].hp;
        g_render.prev_player_combat_state = (uint8_t)g_render.combatants[0].state;
        g_render.prev_player_dead = (uint8_t)(g_render.combatants[0].hp <= 0 ||
            g_render.combatants[0].state == RVN_COMBAT_DEAD);
        for (uint32_t i = 1; i < g_render.combatant_count && g_render.npcs; i++) {
          struct npc_render_slot *npc = &g_render.npcs[i - 1u];
          const struct rvn_combatant *enemy = &g_render.combatants[i];
          npc->prev_hp = enemy->hp;
          npc->prev_foley_hp = enemy->hp;
          npc->prev_combat_state = (uint8_t)enemy->state;
          npc->prev_hits_blocked = enemy->hits_blocked;
        }
      }
      before_combat = rvn_combat_digest(g_render.combatants, g_render.combatant_count);
    }
  }
  capture_interp_prev();
  if (rvn_app_runtime_menu_blocks_gameplay(g_render.runtime)) {
    g_render.attack_buf_ticks = g_render.cast_buf_ticks = 0u;
    clear_mouse_steer();
    goto tick_runtime;
  }
  int64_t total_x = 0, total_y = 0;
  for (uint8_t seat = 0; seat < RVN_SEAT_MAX; seat++) {
    if (rvn_input_seat_paused(seat) > 0) {
      g_render.pan_x[seat] = g_render.pan_y[seat] = 0;
      if (seat == 0)
        clear_mouse_steer();
    } else if (g_render.have_spawn) {
      total_x += g_render.pan_x[seat];
      total_y += g_render.pan_y[seat];
    } else {
      total_x += pan_step(g_render.pan_x[seat]);
      total_y += pan_step(g_render.pan_y[seat]);
    }
  }
  if (g_render.have_spawn) {
    if (g_render.runtime && !g_render.death_overlay_active && player &&
        player->hp > 0 && player->state != RVN_COMBAT_DEAD) {
      if (g_render.runtime->pending_player_summon[0]) {
        struct rvn_app_runtime *rt = g_render.runtime;
        int32_t mana_refund = rt->pending_special_mana_cost;
        rt->pending_special_mana_cost = 0;
        char sname[sizeof g_render.runtime->pending_player_summon];
        snprintf(sname, sizeof sname, "%s", g_render.runtime->pending_player_summon);
        g_render.runtime->pending_player_summon[0] = '\0';
        const int32_t sidx = has_dynamic_summon_slot() ? spawn_dynamic_summon(sname,
            clamp_camera((int64_t)nav->walker.x + 48, INT32_MIN, INT32_MAX),
            clamp_camera((int64_t)nav->walker.y + 48, INT32_MIN, INT32_MAX),
            nav->walker.z, 0, 0) : -1;
        player = g_render.combatants && g_render.combatant_count > 0 ?
            g_render.combatants : NULL;
        if (sidx > 0 && (uint32_t)sidx < g_render.combatant_count) {
          g_render.npcs[sidx - 1u].allied_to_player = 1u;
          hud_set_toast("Summoned ally");
        } else {
          if (player && g_render.combatant_count > 0)
            player->mana = clamp_camera((int64_t)player->mana + mana_refund, INT32_MIN, player->max_mana);
          rt->seat_spell_cooldown[0] = 0u;
          if (rt->campaign) rt->campaign->sheet.spell_cooldown = 0u;
          hud_set_toast("SUMMON FAILED");
        }
      }
      if (g_render.runtime->pending_player_teleport) {
        struct rvn_app_runtime *rt = g_render.runtime;
        int32_t mana_refund = rt->pending_special_mana_cost;
        rt->pending_special_mana_cost = 0;
        int moved = 0;
        const uint8_t tp = g_render.runtime->pending_player_teleport;
        g_render.runtime->pending_player_teleport = 0u;
        if (tp == 1 && g_render.walkmap) {
          int32_t dx, dy;
          const int32_t start_x = nav->walker.x, start_y = nav->walker.y;
          rvn_nav_facing_unit(nav->facing, &dx, &dy);
          const int32_t step = dx && dy ? 10 : 14;
          for (int i = 0; i < 10; i++) {
            const int32_t x = nav->walker.x, y = nav->walker.y;
            (void)rvn_walker_step(&nav->walker, g_render.walkmap, dx * step, dy * step);
            if (nav->walker.x == x && nav->walker.y == y) break;
          }
          if (nav->walker.x != start_x || nav->walker.y != start_y) {
            sync_spawn_combatant(nav);
            moved = teleported = 1;
            hud_set_toast("Teleported");
          }
        } else if (tp == 2) {
          int32_t rlvl, rx, ry, rz;
          const int32_t old_level = nav->level;
          const int32_t old_x = nav->walker.x, old_y = nav->walker.y, old_z = nav->walker.z;
          if (resolve_keep_respawn(&rlvl, &rx, &ry, &rz) &&
              (nav->level != rlvl ? switch_world_level(rlvl, rx, ry, rz) == 0 :
               spawn_nav(nav, g_render.walkmap, rlvl, rx, ry, rz) == RVN_WALK_OK) &&
              (nav->level != old_level || nav->walker.x != old_x ||
               nav->walker.y != old_y || nav->walker.z != old_z)) {
            player = g_render.combatants;
            sync_spawn_combatant(nav);
            moved = teleported = 1;
            memset(g_render.arrows, 0, sizeof g_render.arrows);
            hud_set_toast("Recalled to Ahkuilon Keep");
          }
        }
        if (!moved) {
          player = g_render.combatants;
          if (player && g_render.combatant_count > 0)
            player->mana = clamp_camera((int64_t)player->mana + mana_refund, INT32_MIN, player->max_mana);
          rt->seat_spell_cooldown[0] = 0u;
          if (rt->campaign) rt->campaign->sheet.spell_cooldown = 0u;
          hud_set_toast("TELEPORT FAILED");
        }
      }
    }
    script_live_tick();
    player = g_render.combatants;
    const int script_locked = player_script_locked();
    if (!g_render.hero_yaw_init[0] || teleported) {
      g_render.hero_target_yaw[0] = (float)(nav->facing & 7u) * 0.7853981633974483f;
      g_render.hero_yaw_init[0] = 1;
    }
    const uint32_t prev_p_hits =
        g_render.combatant_count > 0 ? player->hits_landed : 0u;
    const uint32_t prev_p_blk =
        g_render.combatant_count > 0 ? player->hits_blocked : 0u;
    int32_t move_x = clamp_camera(total_x, -RVN_NAV_AXIS_MAX, RVN_NAV_AXIS_MAX);
    int32_t move_y = clamp_camera(total_y, -RVN_NAV_AXIS_MAX, RVN_NAV_AXIS_MAX);
    const int paralyzed = player && player->paralyze_ticks > 0;
    if (paralyzed) {
      move_x = move_y = 0;
      clear_mouse_steer();
      rvn_nav_clear_goal(nav);
      nav->moving = 0u;
      g_render.move_accum = 0.0f;
    }
    if (script_locked || g_render.death_overlay_active) {
      g_render.attack_buf_ticks = g_render.cast_buf_ticks = 0u;
      move_x = 0;
      move_y = 0;
      clear_mouse_steer();
    }
    if (!script_locked && !g_render.death_overlay_active && g_render.mouse_steer_active && rvn_input_seat_paused(0) <= 0 && total_x == 0 && total_y == 0) {
      int32_t wx, wy;
      rvn_nav_clear_goal(nav);
      if (rvn_nav_screen_to_world(view, g_render.fb.w, g_render.fb.h,
          g_render.mouse_steer_x, g_render.mouse_steer_y, nav->walker.z, &wx, &wy) == 0) {
        const float svx = (float)((int64_t)wx - nav->walker.x);
        const float svy = (float)((int64_t)wy - nav->walker.y);
        const float ax = svx - svy, ay = -(svx + svy);
        const float len = hypotf(ax, ay);
        const float world_dist = hypotf(svx, svy);
        const float stop_dist = (float)RVN_NAV_DEFAULT_SPEED * 0.5f;
        if (len > 0.0f && world_dist > stop_dist) {
          const float mag = world_dist < (float)RVN_NAV_DEFAULT_SPEED
              ? (world_dist / (float)RVN_NAV_DEFAULT_SPEED) * (float)RVN_NAV_AXIS_MAX
              : (float)RVN_NAV_AXIS_MAX;
          move_x = (int32_t)(ax / len * mag);
          move_y = (int32_t)(ay / len * mag);
        }
      }
    }
    if (move_x || move_y)
      g_render.hero_target_yaw[0] = yaw_from_world_delta(
          (float)(move_x - move_y), (float)(-move_y - move_x));
    else if (nav->has_goal)
      g_render.hero_target_yaw[0] = yaw_from_world_delta(
          (float)((int64_t)nav->goal_x - nav->walker.x),
          (float)((int64_t)nav->goal_y - nav->walker.y));
    const int want_move = (move_x != 0 || move_y != 0) || nav->has_goal;
    const int can_move = (!paralyzed && !teleported && !g_render.death_overlay_active &&
        (g_render.combatant_count == 0 || rvn_combat_can_move(player))) &&
        want_move;
    if (can_move)
      g_render.move_ramp = fminf(1.0f,
          fmaxf(0.28f, g_render.move_ramp + 0.14f * g_render.tick_dt_frames));
    else
      g_render.move_ramp = fmaxf(0.0f,
          g_render.move_ramp - 0.22f * g_render.tick_dt_frames);
    float yaw_err = g_render.hero_target_yaw[0] - g_render.hero_slots[0].cur_yaw;
    const float pi = 3.14159265358979323846f;
    while (yaw_err > pi) yaw_err -= 2.0f * pi;
    while (yaw_err < -pi) yaw_err += 2.0f * pi;
    const float turn_align = g_render.hero_is_actor3d[0] ?
        (0.42f + 0.58f * fmaxf(0.0f, cosf(yaw_err))) : 1.0f;
    if (can_move) {
      /* Retail reference pace: 4.70 world units per 30 Hz frame. */
      const float mode_mul = g_render.player_move_mode == 2u ? 0.45f :
          (g_render.player_move_mode == 1u ? 0.65f : 1.0f);
      g_render.move_accum += 4.70f * mode_mul * g_render.tick_dt_frames *
          g_render.move_ramp * turn_align;
      int32_t step = (int32_t)floorf(g_render.move_accum);
      if (step < 0) step = 0;
      g_render.move_accum -= (float)step;
      g_render.hero_move_hold[0] = 4u;
      if (step > 0)
        rvn_nav_step(nav, g_render.walkmap, move_x, move_y, step);
    } else {
      g_render.move_accum = 0.0f;
      if (!paralyzed && !teleported && (g_render.combatant_count == 0 || rvn_combat_can_move(player))) {
        rvn_nav_step(nav, g_render.walkmap, 0, 0, 0);
        /* Zero speed is a nav no-op; clear the live animation explicitly. */
        nav->moving = 0u;
        nav->anim_tick = 0u;
      }
    }
    if (g_render.combatant_count > 0) {
      if (player->knockback_ticks > 0u && g_render.walkmap) {
        (void)rvn_walker_step(&nav->walker, g_render.walkmap,
                             player->knockback_dx, player->knockback_dy);
        if (--player->knockback_ticks == 0u)
          player->knockback_dx = player->knockback_dy = 0;
      }
      sync_spawn_combatant(nav);
      const struct rvn_char_catalog *chars = &g_render.char_catalog;
      size_t n = g_render.combatant_count;
      if (n > g_render.boss_masks_cap && n <= SIZE_MAX / 3u) {
        uint8_t *masks = realloc(g_render.boss_masks, 3u * n);
        if (masks) {
          g_render.boss_masks = masks;
          g_render.boss_masks_cap = g_render.combatant_count;
        }
      }
      if (n <= g_render.boss_masks_cap) {
        uint8_t *passive = g_render.boss_masks;
        uint8_t *deleted = passive + n;
        uint8_t *invis = deleted + n;
        memset(passive, 0, 3u * n);
        for (uint32_t i = 1; i < g_render.combatant_count; i++) {
          passive[i] = (uint8_t)(g_render.npcs[i - 1u].script_passive && !g_render.npcs[i - 1u].script_aggressive);
          deleted[i] = g_render.npcs[i - 1u].script_deleted;
          invis[i] = g_render.npcs[i - 1u].script_invisible;
        }
        rvn_boss_system_step(&g_render.boss_sys, g_render.combatants, g_render.combatant_count,
            passive, deleted, invis, &g_render.combat_rng);
        apply_boss_events();
      }
      struct rvn_campaign *camp = g_render.runtime && !g_render.runtime->coop_active &&
          !g_render.runtime->endless_ready ? g_render.runtime->campaign : NULL;
      for (uint32_t i = 1; i < g_render.combatant_count; i++) {
        struct rvn_combatant *enemy = &g_render.combatants[i];
        struct npc_render_slot *npc = &g_render.npcs[i - 1u];
        npc->moving = 0u;
        if (npc->magic_cooldown) --npc->magic_cooldown;
        if (npc->alert_ticks) --npc->alert_ticks;
        if (npc->retreat_ticks) --npc->retreat_ticks;
        if (npc->strafe_ticks) --npc->strafe_ticks;
        if (npc->repath_ticks) --npc->repath_ticks;
        if (npc->bow_wait_ticks) --npc->bow_wait_ticks;
        if (g_render.walkmap && enemy->knockback_ticks > 0u) {
          if (enemy->hp > 0 && !npc->script_deleted) {
            struct rvn_walker kw = {
              .x = enemy->x, .y = enemy->y, .z = enemy->z,
              .step_up = RVN_WALK_DEFAULT_STEP_UP, .step_down = RVN_WALK_DEFAULT_STEP_DOWN
            };
            (void)rvn_walker_step(&kw, g_render.walkmap, enemy->knockback_dx, enemy->knockback_dy);
            enemy->x = kw.x;
            enemy->y = kw.y;
            enemy->z = kw.z;
          }
          if (--enemy->knockback_ticks == 0u)
            enemy->knockback_dx = enemy->knockback_dy = 0;
        }
        npc->ai.x = enemy->x; npc->ai.y = enemy->y; npc->ai.z = enemy->z;
        npc->ai.hp = enemy->hp; npc->ai.max_hp = enemy->max_hp;
        npc->ai.facing = enemy->facing;
        const struct rvn_char_def *enemy_def =
            enemy->char_idx >= 0 && (uint32_t)enemy->char_idx < chars->char_count ?
            &chars->chars[enemy->char_idx] : NULL;
        if (enemy->hp < npc->prev_hp && enemy->hp > 0) {
          npc->alert_ticks = 180u;
          npc_alert_allies(i, enemy_def);
        }
        if (enemy->hp > 0 && enemy_def && !npc->retreat_ticks &&
            ((enemy_def->retreat_at_hp > 0 && enemy->hp <= enemy_def->retreat_at_hp &&
              enemy->hp < npc->prev_hp) ||
             (enemy_def->retreat_at_mana > 0 && enemy->mana <= enemy_def->retreat_at_mana)))
          npc->retreat_ticks = enemy_def->retreat_for_ticks > 0 ?
              (uint32_t)enemy_def->retreat_for_ticks : 120u;
        if (camp && player && enemy->hp <= 0 && npc->prev_hp > 0 &&
            !npc->script_deleted && !(enemy->boss_flags & RVN_CF_INVULNERABLE) &&
            !(npc->script_passive && !npc->script_aggressive)) {
          int32_t xp_gain = enemy->max_hp / 2;
          if (xp_gain < 25) xp_gain = 25;
          if ((enemy->boss_flags & RVN_CF_BOSS) && xp_gain < 250) xp_gain = 250;
          int leveled = rvn_char_sheet_add_xp(&camp->sheet, xp_gain);
          char msg[64];
          if (leveled > 0) {
            rvn_char_sheet_apply_to_combatant(&camp->sheet, &camp->prog_rules,
                                             &camp->combat_rules, player);
            rvn_app_runtime_play_effect_wav(g_render.runtime, "click1");
            snprintf(msg, sizeof msg, "Level %d! (+%d XP)", (int)camp->sheet.level, (int)xp_gain);
            hud_set_toast(msg);
          } else if (g_render.runtime->toast_ticks < 60u) {
            snprintf(msg, sizeof msg, "+%d XP", (int)xp_gain);
            hud_set_toast(msg);
          }
        }
        npc->prev_hp = enemy->hp;
        if (enemy->hp <= 0 || enemy->state == RVN_COMBAT_DEAD ||
            npc->script_deleted || enemy->state == RVN_COMBAT_IMPACT ||
            (enemy->boss_flags & RVN_CF_NOAI) || npc->script_ai_disabled ||
            npc->script_invisible || npc->script_walk_active) {
          if (npc->cast_pending)
            npc->script_anim_ticks = 0u;
          npc->cast_pending = 0u;
          npc->cast_ticks = 0u;
        }
        if (enemy->hp <= 0 || npc->script_deleted)
          continue;
        if (enemy->paralyze_ticks > 0) { npc->moving = 0u; continue; }
        struct rvn_app_runtime *rt = g_render.runtime;
        uint32_t seat_count = (rt && rt->coop_active && rt->cfg.coop_seats > 1) ? rt->cfg.coop_seats : 1u;
        if (seat_count > RVN_ENDLESS_MAX_SEATS) seat_count = RVN_ENDLESS_MAX_SEATS;
        if (npc->cast_pending) {
          struct rvn_combatant *cast_target = NULL;
          const struct rvn_walker *target_walker = NULL;
          const int32_t idx = npc->cast_target_idx;
          if (idx == 0) {
            cast_target = player;
            target_walker = &nav->walker;
          } else if (idx < -1) {
            const uint32_t seat = (uint32_t)(-(int64_t)idx - 1);
            if (rt && seat < seat_count && rt->coop.seats[seat].active && rt->coop.seats[seat].alive) {
              cast_target = &rt->coop_combatants[seat];
              target_walker = &rt->coop.seats[seat].nav.walker;
            }
          } else if (idx > 0 && (uint32_t)idx < g_render.combatant_count &&
                     npc_target_alive((uint32_t)idx)) {
            cast_target = &g_render.combatants[idx];
          }
          if (cast_target && (cast_target->hp <= 0 || cast_target->state == RVN_COMBAT_DEAD))
            cast_target = NULL;
          const int32_t x = target_walker ? target_walker->x : cast_target ? cast_target->x : 0;
          const int32_t y = target_walker ? target_walker->y : cast_target ? cast_target->y : 0;
          const int32_t z = target_walker ? target_walker->z : cast_target ? cast_target->z : 0;
          if (cast_target && (x != enemy->x || y != enemy->y))
            npc->target_yaw = yaw_from_world_delta((float)((int64_t)x - enemy->x),
                                                  (float)((int64_t)y - enemy->y));
          if (npc->cast_ticks > 0u && --npc->cast_ticks > 0u)
            continue;
          npc->cast_pending = 0u;
          char summon_name[48] = {0};
          const int is_sum = rvn_spell_is_summon_name(npc->cast_spell, summon_name, sizeof summon_name);
          if (rt && (is_sum ? npc_can_summon(i) :
                     cast_target && rvn_ai_has_walkmap_los(g_render.walkmap, enemy->x, enemy->y,
                         npc_eye_z(enemy->z), x, y, npc_eye_z(z)))) {
            const int32_t prev_mana = enemy->mana;
            const int crc = rvn_app_runtime_cast_npc_spell(rt, enemy,
                cast_target ? cast_target : player, npc->cast_spell, chars,
                &g_render.combat_rng, summon_name, sizeof summon_name);
            int32_t spawned_idx = -1;
            if (crc == 2) {
              const uint8_t summoner_allied = npc->allied_to_player;
              spawned_idx = spawn_dynamic_summon(summon_name,
                  clamp_camera((int64_t)enemy->x + 64, INT32_MIN, INT32_MAX),
                  enemy->y, enemy->z, 0, (int32_t)i);
              player = g_render.combatants && g_render.combatant_count > 0 ?
                  g_render.combatants : NULL;
              if (!player || !g_render.npcs || i >= g_render.combatant_count)
                continue;
              enemy = &g_render.combatants[i];
              npc = &g_render.npcs[i - 1u];
              if (spawned_idx > 0 && (uint32_t)spawned_idx < g_render.combatant_count)
                g_render.npcs[spawned_idx - 1u].allied_to_player = summoner_allied;
              if (spawned_idx < 0) enemy->mana = prev_mana;
            }
            if (crc == 1 || (crc == 2 && spawned_idx >= 0)) {
              npc->magic_cooldown = enemy_def && enemy_def->magic_freq_max > 0 ?
                  rvn_ai_retail_freq_ticks(enemy_def->magic_freq_min, enemy_def->magic_freq_max,
                                           30u, &g_render.combat_rng) : 60u;
              if (npc->magic_cooldown < 18u) npc->magic_cooldown = 18u;
            }
          }
          continue;
        }
        if (!npc->target_yaw_init) {
          npc->target_yaw = (float)(enemy->facing & 7u) * 0.7853981633974483f;
          npc->target_yaw_init = 1u;
        }
        if (npc->script_walk_active) {
          const int32_t tx = npc->script_walk_x, ty = npc->script_walk_y;
          if (npc->script_walk_timeout > 0u &&
              planar_distance_sq(enemy->x, enemy->y, tx, ty) > 16u * 16u) {
            const int64_t dx = (int64_t)tx - enemy->x;
            const int64_t dy = (int64_t)ty - enemy->y;
            npc->target_yaw = yaw_from_world_delta((float)dx, (float)dy);
            if (step_npc_toward(enemy, npc, tx, ty)) npc->moving = 1u;
          }
          if (npc->script_walk_timeout > 0u) --npc->script_walk_timeout;
          if (planar_distance_sq(enemy->x, enemy->y, tx, ty) <= 16u * 16u) {
            const int16_t ground = g_render.walkmap ?
                rvn_walkmap_sample(g_render.walkmap, tx, ty) : RVN_WALK_VOID;
            if (!g_render.walkmap || (ground != RVN_WALK_VOID && ground != RVN_WALK_BLOCKED)) {
              enemy->x = tx;
              enemy->y = ty;
              if (g_render.walkmap) enemy->z = ground;
            }
            npc->script_walk_active = 0u;
            npc->move_accum = 0.0f;
            npc->script_walk_blocking = 0u;
          } else if (npc->script_walk_timeout == 0u) {
            npc->script_walk_active = 0u;
            npc->move_accum = 0.0f;
            npc->script_walk_blocking = 0u;
            npc->moving = 0u;
          }
          continue;
        }
        if ((enemy->boss_flags & RVN_CF_NOAI) || npc->script_ai_disabled || npc->script_invisible)
          continue;
        if (npc->script_passive && !npc->script_aggressive) continue;
        const int32_t combat_enter = enemy_def && enemy_def->combat_range > 0 ? enemy_def->combat_range : 96;
        const int32_t combat_exit = enemy_def && enemy_def->combat_range_exit > 0 ? enemy_def->combat_range_exit : clamp_camera((int64_t)combat_enter + 64, INT32_MIN, INT32_MAX);
        const int32_t max_atk = enemy_def && enemy_def->max_attack_range > 0 ? enemy_def->max_attack_range : 64;
        uint64_t best_d2 = 0;
        int best_same_elev = 0;
        struct rvn_combatant *best_target = NULL;
        int32_t best_x = 0, best_y = 0, best_z = 0, best_idx = -1;
        int has_target = 0;
        if (npc->forced_target_idx >= 0) {
          const uint32_t idx = (uint32_t)npc->forced_target_idx;
          if (idx < g_render.combatant_count && idx != i && npc_target_alive(idx) &&
              (!npc->allied_to_player || (idx > 0 &&
               !g_render.npcs[idx - 1u].allied_to_player &&
               (!g_render.npcs[idx - 1u].script_passive || g_render.npcs[idx - 1u].script_aggressive))) &&
              !(idx == 0 && g_render.script_hero_invisible)) {
            best_target = &g_render.combatants[idx];
            best_x = best_target->x; best_y = best_target->y; best_z = best_target->z;
            best_d2 = planar_distance_sq(enemy->x, enemy->y, best_x, best_y);
            best_idx = (int32_t)idx; has_target = 1;
          } else if (idx >= g_render.combatant_count || idx == i || !npc_target_alive(idx))
            npc->forced_target_idx = -1;
        }
        const uint8_t face_256 = retail_face_from_yaw(npc->target_yaw);
        const struct rvn_char_def *player_def = (player && player->char_idx >= 0 && (uint32_t)player->char_idx < chars->char_count) ? &chars->chars[player->char_idx] : NULL;
        for (uint32_t s = 0; !has_target && s < seat_count + g_render.combatant_count - 1u; s++) {
          struct rvn_combatant *cand;
          int32_t cand_x, cand_y, cand_z, cand_idx;
          int cand_invis; uint8_t cand_moving;
          if (s < seat_count) {
            if (npc->allied_to_player) continue;
            cand = s ? &rt->coop_combatants[s] : player;
            if (s && (!rt->coop.seats[s].active || !rt->coop.seats[s].alive)) continue;
            if (cand->hp <= 0 || cand->state == RVN_COMBAT_DEAD ||
                (rt && rt->endless_ready && rt->cfg.endless_hardcore && rt->hero[s].hc_dead)) continue;
            cand_x = s ? rt->coop.seats[s].nav.walker.x : player->x;
            cand_y = s ? rt->coop.seats[s].nav.walker.y : player->y;
            cand_z = s ? rt->coop.seats[s].nav.walker.z : player->z;
            cand_idx = s ? -(int32_t)s - 1 : 0;
            cand_invis = s == 0 && g_render.script_hero_invisible;
            cand_moving = s ? rt->coop.seats[s].nav.moving : nav->moving;
          } else {
            const uint32_t j = s - seat_count + 1u;
            if (j == i || !npc_target_alive(j)) continue;
            if (npc->allied_to_player && (g_render.npcs[j - 1u].allied_to_player ||
                (g_render.npcs[j - 1u].script_passive && !g_render.npcs[j - 1u].script_aggressive))) continue;
            cand = &g_render.combatants[j]; cand_x = cand->x; cand_y = cand->y; cand_z = cand->z;
            cand_idx = (int32_t)j; cand_invis = g_render.npcs[j - 1u].script_invisible;
            cand_moving = g_render.npcs[j - 1u].moving;
          }
          if (cand_invis) continue;
          const int32_t ci = cand->char_idx >= 0 ? cand->char_idx : player->char_idx;
          const struct rvn_char_def *cand_def = ci >= 0 && (uint32_t)ci < chars->char_count ? &chars->chars[ci] : NULL;
          if (npc->allied_to_player) {
            if (!(cand_idx > 0 && !g_render.npcs[cand_idx - 1u].allied_to_player &&
                  (g_render.npcs[cand_idx - 1u].script_aggressive || (cand_def && player_def && rvn_char_is_hostile(cand_def, player_def, 0))))) continue;
          } else if (cand_idx > 0 && g_render.npcs[cand_idx - 1u].allied_to_player) {
            if (!(npc->script_aggressive || (enemy_def && player_def && rvn_char_is_hostile(enemy_def, player_def, 0)))) continue;
          } else if ((!enemy_def || !cand_def || !rvn_char_is_hostile(enemy_def, cand_def, 0)) &&
                     !(npc->script_aggressive && s == 0)) continue;
          if (llabs((int64_t)cand_z - enemy->z) > 160) continue;
          const uint64_t d2 = planar_distance_sq(cand_x, cand_y, enemy->x, enemy->y);
          const int invisible_player = cand && cand->is_player && cand->invis_ticks > 0;
          if (invisible_player && d2 > 48u * 48u) continue;
          const int can_see = invisible_player ? 1 : rvn_ai_retail_can_see(enemy_def, enemy->x, enemy->y, enemy->z, face_256,
              cand_x, cand_y, cand_z, npc_target_light_vis(cand_x, cand_y, cand_z), cand_invis, g_render.walkmap);
          const int can_hear = rvn_ai_retail_can_hear(enemy_def, enemy->x, enemy->y, enemy->z,
              cand_x, cand_y, cand_z, npc_target_noise(cand, cand_moving), cand_invis);
          if (npc->script_aggressive) {
            const int32_t range = enemy_def && enemy_def->sight_range > 320 ? enemy_def->sight_range : 320;
            if (!can_see && !can_hear && d2 > (uint64_t)range * (uint64_t)range) continue;
          } else if (npc->alert_ticks) {
            const int32_t range = enemy_def && enemy_def->sight_range > 0 ? enemy_def->sight_range : 320;
            if (!can_see && !can_hear && (d2 > (uint64_t)range * (uint64_t)range ||
                !rvn_ai_has_walkmap_los(g_render.walkmap, enemy->x, enemy->y, npc_eye_z(enemy->z),
                                        cand_x, cand_y, npc_eye_z(cand_z)))) continue;
          } else if (!can_see && !can_hear) continue;
          const int cand_same_elev = llabs((int64_t)cand_z - enemy->z) <= RVN_COMBAT_MAX_Z_REACH;
          if (!best_target || (cand_same_elev && !best_same_elev) ||
              (cand_same_elev == best_same_elev && d2 < best_d2)) {
            best_d2 = d2; best_same_elev = cand_same_elev;
            best_target = cand; best_x = cand_x; best_y = cand_y; best_z = cand_z; best_idx = cand_idx;
          }
        }
        has_target = best_target != NULL;
        npc->current_target_idx = best_idx;
        if (!has_target) {
          if (!npc->alert_ticks) npc->in_combat_stance = 0u;
          if (enemy->state == RVN_COMBAT_IDLE) {
            if (npc->alert_ticks && npc->has_last_seen)
              npc_approach(i, NULL, npc->last_seen_x, npc->last_seen_y);
            else if (enemy->boss_type == RVN_BOSS_NONE &&
                     planar_distance_sq(enemy->x, enemy->y, npc->home_x, npc->home_y) > 64u * 64u)
              npc_approach(i, NULL, npc->home_x, npc->home_y);
          }
          continue;
        }
        npc->last_seen_x = best_x; npc->last_seen_y = best_y; npc->has_last_seen = 1u;
        if (npc->retreat_ticks) {
          if (enemy->state == RVN_COMBAT_IDLE) {
            const int32_t x = clamp_camera((int64_t)enemy->x * 2 - best_x, INT32_MIN, INT32_MAX);
            const int32_t y = clamp_camera((int64_t)enemy->y * 2 - best_y, INT32_MIN, INT32_MAX);
            npc->target_yaw = yaw_from_world_delta((float)((int64_t)x - enemy->x), (float)((int64_t)y - enemy->y));
            if (step_npc_toward(enemy, npc, x, y)) npc->moving = 1u;
          }
          continue;
        }
        const double mdist_d = sqrt((double)best_d2);
        const int32_t mdist = mdist_d >= (double)INT32_MAX ? INT32_MAX : (int32_t)mdist_d;
        if (mdist <= combat_enter) npc->in_combat_stance = 1u;
        else if (mdist > combat_exit) npc->in_combat_stance = 0u;
        int32_t fx, fy;
        rvn_nav_facing_unit(enemy->facing, &fx, &fy);
        if (enemy->state == RVN_COMBAT_IDLE && best_target->state == RVN_COMBAT_WINDUP &&
            (int64_t)mdist <= (int64_t)max_atk + 32 &&
            (int64_t)fx * ((int64_t)best_x - enemy->x) + (int64_t)fy * ((int64_t)best_y - enemy->y) > 0 &&
            enemy_def && enemy_def->block_chance > 0 &&
            rvn_rng_below(&g_render.combat_rng, 100u) < (uint32_t)enemy_def->block_chance) {
          (void)rvn_combat_start_block(enemy, chars, &g_render.combat_rng);
          continue;
        }
        if (enemy->state == RVN_COMBAT_IDLE && !npc->magic_cooldown && enemy_def && rt) {
          const struct rvn_char_attack *matk = NULL;
          if (rvn_combat_select_magic_attack(enemy, chars, mdist,
              (enemy->boss_flags & RVN_CF_CASTING_PHASE) != 0u, &g_render.combat_rng, &matk) && matk) {
            char summon_name[48];
            const int is_sum = rvn_spell_is_summon_name(matk->spell_name, summon_name, sizeof summon_name);
            if (is_sum ? npc_can_summon(i) :
                rvn_ai_has_walkmap_los(g_render.walkmap, enemy->x, enemy->y,
                    npc_eye_z(enemy->z), best_x, best_y, npc_eye_z(best_z))) {
              npc->cast_pending = 1u;
              npc->cast_ticks = 10u;
              npc->cast_target_idx = best_idx;
              snprintf(npc->cast_spell, sizeof npc->cast_spell, "%.31s", matk->spell_name);
              snprintf(npc->script_anim, sizeof npc->script_anim, "%.31s", matk->anim_name);
              npc->script_anim_ticks = 30u;
              if (best_x != enemy->x || best_y != enemy->y)
                npc->target_yaw = yaw_from_world_delta((float)((int64_t)best_x - enemy->x),
                                                      (float)((int64_t)best_y - enemy->y));
              continue;
            }
          }
        }
        if (enemy->boss_flags & RVN_CF_CASTING_PHASE) continue;
        if (best_x != enemy->x || best_y != enemy->y)
          npc->target_yaw = yaw_from_world_delta((float)((int64_t)best_x - enemy->x), (float)((int64_t)best_y - enemy->y));
        if (enemy->state != RVN_COMBAT_IDLE && enemy->active_is_playanim && has_target && g_render.walkmap) {
          if (mdist_d > 0.0) {
            const double ux = ((double)best_x - enemy->x) / mdist_d;
            const double uy = ((double)best_y - enemy->y) / mdist_d;
            const char *anim = enemy->anim_state;
            double mx = 0.0, my = 0.0;
            if (ascii_contains(anim, "back")) {
              mx = -ux; my = -uy;
            } else if (ascii_contains(anim, "stepl") || ascii_contains(anim, "rollleft") ||
                       ascii_contains(anim, "leftwalk")) {
              mx = -uy; my = ux;
            } else if (ascii_contains(anim, "stepr") || ascii_contains(anim, "rollright")) {
              mx = uy; my = -ux;
            } else if (ascii_ieq(anim, "combatf")) {
              mx = ux; my = uy;
            }
            if (mx != 0.0 || my != 0.0) {
              const enum rvn_facing facing = rvn_nav_facing_from_delta(
                  clamp_camera((int64_t)best_x - enemy->x, INT32_MIN, INT32_MAX),
                  clamp_camera((int64_t)best_y - enemy->y, INT32_MIN, INT32_MAX));
              step_npc_toward(enemy, npc,
                  clamp_camera((int64_t)enemy->x + llround(mx * 24.0), INT32_MIN, INT32_MAX),
                  clamp_camera((int64_t)enemy->y + llround(my * 24.0), INT32_MIN, INT32_MAX));
              npc->moving = 0u;
              enemy->facing = facing;
            }
          }
          continue;
        }
        if (enemy->state != RVN_COMBAT_IDLE) continue;
        const int iced_attack_skip = enemy->iced_ticks > 0 && (tick_index & 1u) != 0u;
        if (enemy_def && (enemy_def->weapon_type == 6 || enemy_def->weapon_type == 7) &&
            !iced_attack_skip &&
            mdist >= 65 && mdist <= max_atk &&
            rvn_ai_has_walkmap_los(g_render.walkmap, enemy->x, enemy->y, npc_eye_z(enemy->z), best_x, best_y, npc_eye_z(best_z))) {
          if (npc->bow_wait_ticks)
            continue;
          if (npc_shoot(enemy, best_target, best_x, best_y, best_z)) {
            npc->bow_wait_ticks = enemy_def->bow_wait_ticks > 0 ? (uint32_t)enemy_def->bow_wait_ticks : 24u;
            continue;
          }
        }
        uint32_t *cooldown = &npc->cooldown;
        const int melee_los = rvn_ai_has_walkmap_los(g_render.walkmap, enemy->x, enemy->y, npc_eye_z(enemy->z), best_x, best_y, npc_eye_z(best_z));
        const int melee_z_ok = llabs((int64_t)best_z - enemy->z) <= RVN_COMBAT_MAX_Z_REACH;
        const int in_max_atk = best_d2 <= (uint64_t)max_atk * max_atk;
        int32_t reach_atk = max_atk;
        if (!in_max_atk && melee_los && melee_z_ok && !*cooldown &&
            enemy_def && combat_enter > reach_atk && mdist <= combat_enter &&
            npc_has_ranged_opener(chars, enemy_def, enemy, mdist))
          reach_atk = combat_enter;
        const int in_attack_range = in_max_atk ||
            (reach_atk > max_atk && rvn_rng_below(&g_render.combat_rng, 4u) == 0u);
        if (!melee_los || !melee_z_ok || !in_attack_range || (*cooldown && best_d2 > 76u * 76u)) {
          npc_approach(i, best_target, best_x, best_y);
          if (*cooldown) --*cooldown;
          continue;
        }
        enemy->facing = rvn_nav_facing_from_delta(clamp_camera((int64_t)best_x - enemy->x, INT32_MIN, INT32_MAX),
                                                   clamp_camera((int64_t)best_y - enemy->y, INT32_MIN, INT32_MAX));
        if (*cooldown) { --*cooldown; continue; }
        if (iced_attack_skip) continue;
        if (rvn_combat_start_attack_rng(enemy, chars, 0, mdist, &g_render.combat_rng) == 0)
          *cooldown = enemy_def && enemy_def->attack_freq_max > 0 ?
            rvn_ai_retail_freq_ticks(enemy_def->attack_freq_min, enemy_def->attack_freq_max, 30u, &g_render.combat_rng) : 15u;
      }
      for (uint32_t i = 1; i < g_render.combatant_count; i++) {
        struct npc_render_slot *npc = &g_render.npcs[i - 1u];
        struct rvn_combatant *enemy = &g_render.combatants[i];
        npc->deferred_knockback_ticks = g_render.walkmap ? defer_knockback(enemy) : 0u;
        if (!npc->moving && !(enemy->active_is_playanim && enemy->state == RVN_COMBAT_RECOVERY)) {
          npc->move_ramp = fmaxf(0.0f, npc->move_ramp - 0.25f * g_render.tick_dt_frames);
          npc->move_accum = 0.0f;
        }
      }
      const uint8_t player_push = g_render.walkmap ? defer_knockback(player) : 0u;
      rvn_app_runtime_step_combat(g_render.runtime, tick_index, g_render.combatants,
                                  g_render.combatant_count, &g_render.combat_rules,
                                  &g_render.char_catalog, &g_render.combat_rng);
      step_arrow_projectiles();
      if (player->hp <= 0 || player->state == RVN_COMBAT_DEAD) player->hold_block = 0u;
      if (player->state == RVN_COMBAT_WINDUP &&
          g_render.prev_player_combat_state != RVN_COMBAT_WINDUP)
        play_actor_combat_sfx("locke", 0, 0);
      if (!g_render.prev_player_dead && player->hp <= 0) {
        play_actor_combat_sfx("locke", 2, 1);
        g_render.prev_player_dead = 1u;
      } else if (player->hp < g_render.prev_player_hp) {
        play_actor_combat_sfx("locke", 1, (int64_t)g_render.prev_player_hp - player->hp >= 15);
      }
      if (player->hits_blocked > prev_p_blk) play_actor_combat_sfx("locke", 3, 0);
      g_render.prev_player_hp = player->hp;
      g_render.prev_player_combat_state = (uint8_t)player->state;
      if (player->hp > 0) g_render.prev_player_dead = 0u;
      for (uint32_t i = 1; i < g_render.combatant_count; i++) {
        struct npc_render_slot *npc = &g_render.npcs[i - 1u];
        struct rvn_combatant *enemy = &g_render.combatants[i];
        const char *actor_name = enemy->char_idx >= 0 &&
            (uint32_t)enemy->char_idx < g_render.char_catalog.char_count ?
            g_render.char_catalog.chars[enemy->char_idx].name : enemy->name;
        const int nearby = !npc->script_deleted && !npc->script_invisible &&
            planar_distance_sq(nav->walker.x, nav->walker.y, enemy->x, enemy->y) <= 480u * 480u;
        if (enemy->hp < npc->prev_foley_hp && (int64_t)npc->prev_foley_hp - enemy->hp >= 15)
          spawn_blood_decal(enemy->x, enemy->y, enemy->z, 0);
        if (npc->prev_foley_hp > 0 && enemy->hp <= 0)
          spawn_blood_decal(enemy->x, enemy->y, enemy->z, enemy->last_hit_fatal != 0u);
        if (nearby) {
          if (enemy->state == RVN_COMBAT_WINDUP && npc->prev_combat_state != RVN_COMBAT_WINDUP)
            play_actor_combat_sfx(actor_name, 0, 0);
          if (npc->prev_foley_hp > 0 && enemy->hp <= 0)
            play_actor_combat_sfx(actor_name, 2, 1);
          else if (enemy->hp < npc->prev_foley_hp)
            play_actor_combat_sfx(actor_name, 1, (int64_t)npc->prev_foley_hp - enemy->hp >= 15);
          if (enemy->hits_blocked > npc->prev_hits_blocked)
            play_actor_combat_sfx(actor_name, 3, 0);
          if (!npc->incidentals_off && npc->in_combat_stance && enemy->hp > 0) {
            if (npc->incidental_ticks > 0) --npc->incidental_ticks;
            else {
              play_actor_combat_sfx(actor_name, 4, 0);
              npc->incidental_ticks = (uint16_t)(180u + rvn_rng_below(&g_render.combat_sfx_rng, 241u));
            }
          }
        }
        if (npc->prev_foley_hp > 0 && enemy->hp <= 0 && !npc->script_passive &&
            !npc->script_deleted && g_render.runtime && g_render.runtime->campaign) {
          struct rvn_campaign *camp = g_render.runtime->campaign;
          uint32_t level = (uint32_t)(enemy->level > 0 ? enemy->level : 1);
          uint32_t gold = 5u + level * 10u + rvn_rng_below(&g_render.loot_rng, 16u);
          char label[48]; snprintf(label, sizeof label, "%u Gold", gold);
          int32_t drop_id = persist_dynamic_drop(camp, g_render.nav->level,
              enemy->x, enemy->y, enemy->z, 0u, 0u, gold);
          if (drop_id >= 0 && !spawn_ground_loot_id(enemy->x, enemy->y, enemy->z,
              0u, 0u, gold, -1, drop_id, label)) (void)clear_dynamic_drop(camp, drop_id);
          if (camp->items.count && (enemy->world_entity + level) % 2u == 0u) {
            const struct rvn_item_def *def = loot_item_at(&camp->items,
                ((size_t)enemy->world_entity * 5u) % camp->items.count);
            if (def) {
              int32_t dx = clamp_camera((int64_t)enemy->x + 12, INT32_MIN, INT32_MAX);
              int32_t dy = clamp_camera((int64_t)enemy->y + 8, INT32_MIN, INT32_MAX);
              drop_id = persist_dynamic_drop(camp, g_render.nav->level, dx, dy, enemy->z,
                                             def->type_id, 1u, 0u);
              if (drop_id >= 0 && !spawn_ground_loot_id(dx, dy, enemy->z, def->type_id,
                  1u, 0u, -1, drop_id, def->name)) (void)clear_dynamic_drop(camp, drop_id);
            }
          }
        }
        npc->prev_foley_hp = enemy->hp;
        npc->prev_combat_state = (uint8_t)enemy->state;
        npc->prev_hits_blocked = enemy->hits_blocked;
      }
      if (!player->knockback_ticks)
        player->knockback_ticks = player_push;
      for (uint32_t i = 1; i < g_render.combatant_count; i++)
        if (!g_render.combatants[i].knockback_ticks)
          g_render.combatants[i].knockback_ticks = g_render.npcs[i - 1u].deferred_knockback_ticks;
      if (g_render.runtime) {
        if (player->hits_landed > prev_p_hits)
          rvn_app_runtime_play_sfx(g_render.runtime, RVN_SFX_HIT);
        if (nav->moving && (nav->anim_tick % 10u) == 1u) {
          char step_name[32];
          const char *surf = detect_floor_surface(nav->walker.x, nav->walker.y);
          snprintf(step_name, sizeof step_name, "step%u%c%s", 1u + rvn_rng_below(&g_render.combat_sfx_rng, 2u), (g_render.footstep_side ^= 1u) ? 'l' : 'r', surf);
          rvn_app_runtime_play_effect_wav(g_render.runtime, step_name);
        }
      }
    }
    const struct rvn_combatant *turn_target = NULL;
    if (g_render.combatant_count > 0 &&
        (player->state == RVN_COMBAT_WINDUP || player->state == RVN_COMBAT_RECOVERY))
      turn_target = spawn_enemy(nav->target_entity,
          (uint64_t)RVN_NAV_DEFAULT_TARGET_DIST * RVN_NAV_DEFAULT_TARGET_DIST, NULL);
    if (turn_target && (turn_target->x != nav->walker.x || turn_target->y != nav->walker.y))
      g_render.hero_target_yaw[0] = yaw_from_world_delta(
          (float)((int64_t)turn_target->x - nav->walker.x),
          (float)((int64_t)turn_target->y - nav->walker.y));
    else if (nav->walker.x != before.walker.x || nav->walker.y != before.walker.y)
      g_render.hero_target_yaw[0] = yaw_from_world_delta(
          (float)((int64_t)nav->walker.x - before.walker.x),
          (float)((int64_t)nav->walker.y - before.walker.y));
    else if (move_x || move_y)
      g_render.hero_target_yaw[0] = yaw_from_world_delta(
          (float)(move_x - move_y), (float)(-move_y - move_x));
    const int hero_changed = teleported || before.walker.x != nav->walker.x ||
        before.walker.y != nav->walker.y || before.walker.z != nav->walker.z ||
        before.anim_tick != nav->anim_tick || before.moving != nav->moving ||
        before.facing != nav->facing ||
        rvn_combat_digest(g_render.combatants, g_render.combatant_count) != before_combat;
    if (!g_render.runtime || !g_render.runtime->coop_active) {
      int32_t ox = 0, oy = 0;
      camera_hud_offset(view->zoom_shift, &ox, &oy);
      const int32_t cam_base_x = g_render.script_cam_override ? g_render.script_cam_x : nav->walker.x;
      const int32_t cam_base_y = g_render.script_cam_override ? g_render.script_cam_y : nav->walker.y;
      const float tx = (float)((int64_t)cam_base_x + ox);
      const float ty = (float)((int64_t)cam_base_y + oy);
      const float tz = (float)nav->walker.z;
      if (teleported || !g_render.cam_smooth_init) {
        g_render.cam_prev_fx = g_render.cam_fx = tx;
        g_render.cam_prev_fy = g_render.cam_fy = ty;
        g_render.cam_prev_fz = g_render.cam_fz = tz;
        g_render.cam_smooth_init = 1u;
      } else {
        const float a_xy = 1.0f - powf(0.80f, g_render.tick_dt_frames);
        const float a_z = 1.0f - powf(0.88f, g_render.tick_dt_frames);
        g_render.cam_fx += (tx - g_render.cam_fx) * a_xy;
        g_render.cam_fy += (ty - g_render.cam_fy) * a_xy;
        g_render.cam_fz += (tz - g_render.cam_fz) * a_z;
      }
      const int32_t old_x = view->cam_x, old_y = view->cam_y, old_z = view->cam_z;
      view->cam_x = clamp_camera(llroundf(g_render.cam_fx), INT32_MIN, INT32_MAX);
      view->cam_y = clamp_camera(llroundf(g_render.cam_fy), INT32_MIN, INT32_MAX);
      view->cam_z = clamp_camera(llroundf(g_render.cam_fz), INT32_MIN, INT32_MAX);
      if (hero_changed || old_x != view->cam_x || old_y != view->cam_y || old_z != view->cam_z)
        refresh_spawn_marker();
    }
    if (nav->moving)
      g_render.hero_move_hold[0] = 4u;
    else if (g_render.hero_move_hold[0] > 0)
      g_render.hero_move_hold[0]--;
    if (g_render.actor3d) {
      g_render.paperdoll_spin_tick++;
      if (g_render.hero_is_actor3d[0]) {
        const char *st = hero_anim_state(
            g_render.combatant_count > 0 ? player : NULL,
            nav->moving || g_render.hero_move_hold[0] > 0, g_render.player_move_mode);
        if (g_render.script_hero_anim_ticks > 0u && g_render.script_hero_anim[0])
          st = g_render.script_hero_anim;
        const int walking = strcmp(st, "walk") == 0 || strcmp(st, "combat_walk") == 0 ||
            strcmp(st, "run") == 0 || strcmp(st, "combat_run") == 0 || strcmp(st, "sneak") == 0;
        float dt_frames = g_render.tick_dt_frames;
        if (strcmp(st, "resurrect") == 0) {
          dt_frames = 2.25f * g_render.tick_dt_frames;
        } else if (walking &&
                   (g_render.combatant_count == 0 || rvn_combat_can_move(player))) {
          dt_frames = (0.55f + 0.35f * g_render.move_ramp) * g_render.tick_dt_frames;
        }
        rvn_actor3d_slot_step_yaw(g_render.actor3d, &g_render.hero_slots[0],
            g_render.hero_bases[0], st, g_render.hero_target_yaw[0], dt_frames);
        g_render.hero_slots[0].hide_weapon = !(g_render.combatant_count > 0 &&
            (player->weapon_mask & RVN_WM_SWORD) != 0u);
      }
      for (uint32_t i = 1; i < g_render.combatant_count; i++) {
        struct npc_render_slot *npc = &g_render.npcs[i - 1];
        struct rvn_combatant *enemy = &g_render.combatants[i];
        if (!npc->is_actor3d) continue;
        if (npc->script_deleted || npc->script_invisible) continue;
        if (planar_distance_sq(nav->walker.x, nav->walker.y, enemy->x, enemy->y) > 960u * 960u)
          continue;
        const char *st = (enemy->hp <= 0 || enemy->state == RVN_COMBAT_DEAD) ? "dead" :
            (enemy->state != RVN_COMBAT_IDLE ?
                (enemy->anim_state[0] ? enemy->anim_state : "swing") :
                (npc->moving ? (npc->in_combat_stance ? "combat_walk" : "walk") :
                               (npc->in_combat_stance ? "combat" : "stand")));
        const int special_phase = (enemy->boss_flags & (RVN_CF_NOAI | RVN_CF_FLYING |
            RVN_CF_CASTING_PHASE | RVN_CF_INVULNERABLE)) != 0u;
        if (enemy->hp > 0 && enemy->state == RVN_COMBAT_IDLE && enemy->anim_state[0] &&
            (special_phase || (enemy->boss_type != 0u && !npc->moving)))
          st = enemy->anim_state;
        if ((enemy->hp <= 0 || enemy->state == RVN_COMBAT_DEAD) &&
            enemy->boss_type == RVN_BOSS_BAEZ && enemy->anim_state[0])
          st = enemy->anim_state;
        if (enemy->hp > 0 && enemy->state != RVN_COMBAT_DEAD && npc->script_anim_ticks > 0u) {
          npc->script_anim_ticks--;
          if (npc->script_anim[0])
            st = npc->script_anim;
        }
        rvn_actor3d_slot_step_yaw(g_render.actor3d, &npc->actor_slot,
            npc->imagery_base, st, npc->target_yaw, g_render.tick_dt_frames);
      }
    }
    if (g_render.runtime && g_render.catalog) {
      const struct rvn_catalog_area *area = rvn_catalog_find_area(
          g_render.catalog, nav->level, nav->walker.x, nav->walker.y);
      if (area)
        rvn_app_runtime_sync_area_music(g_render.runtime, area->name);
    }
  } else if (g_render.world_active && (total_x || total_y)) {
    const int64_t scale = (int64_t)1 << view->zoom_shift;
    const int64_t sx = total_x * scale;
    const int64_t sy = total_y * scale;
    view->cam_x = clamp_camera((int64_t)view->cam_x + sx - sy,
                               g_render.min_cam_x, g_render.max_cam_x);
    view->cam_y = clamp_camera((int64_t)view->cam_y - sy - sx,
                               g_render.min_cam_y, g_render.max_cam_y);
    view->cam_z = 0;
  }
tick_runtime:
  if (g_render.runtime) {
    int32_t coop_before[RVN_ENDLESS_MAX_SEATS][2] = {{0}};
    for (uint32_t s = 1; s < g_render.coop_seat_count; s++) {
      coop_before[s][0] = g_render.runtime->coop.seats[s].nav.walker.x;
      coop_before[s][1] = g_render.runtime->coop.seats[s].nav.walker.y;
    }
    uint64_t prev_camp_tp = (g_render.runtime && g_render.runtime->campaign) ?
        g_render.runtime->campaign->teleports : 0u;
    rvn_app_runtime_tick(g_render.runtime, tick_index, g_render.walkmap,
                         g_render.combatants, g_render.combatant_count,
                         &g_render.char_catalog, g_render.have_spawn ? nav : NULL,
                         &g_render.combat_rng);
    if (g_render.runtime && g_render.runtime->campaign && g_render.world_mut &&
        g_render.runtime->campaign->teleports != prev_camp_tp &&
        g_render.runtime->campaign->level_id != g_render.world_mut->level) {
      if (switch_world_level(g_render.runtime->campaign->level_id,
                             g_render.runtime->campaign->hero.x,
                             g_render.runtime->campaign->hero.y,
                             g_render.runtime->campaign->hero.z) != 0) {
        struct rvn_campaign *camp = g_render.runtime->campaign;
        size_t cube_idx = 0;
        camp->level_id = g_render.world_mut->level;
        if (nav) {
          camp->hero.x = nav->walker.x;
          camp->hero.y = nav->walker.y;
          camp->hero.z = nav->walker.z;
        }
        camp->active_cube_valid = rvn_script_bank_find_cube(
            &camp->scripts, NULL, camp->hero.x, camp->hero.y, camp->hero.z, 0, &cube_idx) != NULL;
        camp->active_cube_index = (uint32_t)cube_idx;
      }
      if (g_render.failed) return;
    }
    if (g_render.runtime->screen.should_quit) {
      rvn_platform_request_quit();
      return;
    }
    if (g_render.runtime->coop_active &&
        !rvn_app_runtime_menu_blocks_gameplay(g_render.runtime)) {
      if (g_render.start_with_sword) {
        for (uint32_t s = 1; s < g_render.coop_seat_count; s++) {
          struct rvn_combatant *ac = &g_render.runtime->coop_combatants[s];
          if ((ac->weapon_mask & RVN_WM_SWORD) == 0u) {
            ac->weapon_mask = RVN_WM_SWORD;
            ac->weapon_damage = 28;
          }
        }
      }
      sync_coop_camera();
      sync_coop_placements();
      refresh_spawn_marker();
      for (uint32_t s = 1; s < g_render.coop_seat_count; s++) {
        const struct rvn_coop_seat *cs = &g_render.runtime->coop.seats[s];
        if (cs->nav.moving)
          g_render.hero_move_hold[s] = 3u;
        else if (g_render.hero_move_hold[s] > 0)
          g_render.hero_move_hold[s]--;
        if (!g_render.hero_is_actor3d[s]) continue;
        const struct rvn_combatant *ac = &g_render.runtime->coop_combatants[s];
        if (!g_render.hero_yaw_init[s]) {
          g_render.hero_target_yaw[s] = (float)(cs->nav.facing & 7u) * 0.7853981633974483f;
          g_render.hero_yaw_init[s] = 1;
        }
        if (cs->nav.walker.x != coop_before[s][0] || cs->nav.walker.y != coop_before[s][1])
          g_render.hero_target_yaw[s] = yaw_from_world_delta(
              (float)((int64_t)cs->nav.walker.x - coop_before[s][0]),
              (float)((int64_t)cs->nav.walker.y - coop_before[s][1]));
        rvn_actor3d_slot_step_yaw(g_render.actor3d, &g_render.hero_slots[s],
            g_render.hero_bases[s],
            hero_anim_state(ac, cs->nav.moving || g_render.hero_move_hold[s] > 0, 0u),
            g_render.hero_target_yaw[s], g_render.tick_dt_frames);
        g_render.hero_slots[s].hide_weapon = (ac->weapon_mask & RVN_WM_SWORD) == 0u;
      }
    }
  }
  if (g_render.vfx &&
      (!g_render.runtime ||
       (!rvn_app_runtime_menu_blocks_gameplay(g_render.runtime) &&
        !g_render.runtime->movie_active_intro))) {
    if (g_render.runtime)
      rvn_app_runtime_sync_vfx(g_render.runtime, g_render.vfx,
                               g_render.combatants, g_render.combatant_count,
                               g_render.have_spawn ? nav : NULL);
    rvn_vfx_step(g_render.vfx, g_render.tick_dt_frames);
    if (g_render.runtime) {
      char sfx_name[64];
      while (rvn_vfx_pop_sfx(g_render.vfx, sfx_name, sizeof sfx_name))
        rvn_app_runtime_play_effect_wav(g_render.runtime, sfx_name);
    }
  }
  if (teleported || load_rc >= 1)
    snap_interp_state();
  if ((tick_index + 1) % 300 == 0)
    rvn_log(RVN_LOG_TRACE, "sim", "tick %" PRIu64, tick_index);
}

static int32_t touch_coord(double value)
{
  if (!(value > 0.0))
    return 0;
  if (value >= 32767.0)
    return 32767;
  return (int32_t)value;
}

static void hud_set_toast(const char *msg)
{
  if (!g_render.runtime) return;
  snprintf(g_render.runtime->toast, sizeof g_render.runtime->toast, "%s", msg);
  g_render.runtime->toast_ticks = 90u;
}

static void persist_hud_orbs_to_vm(struct rvn_campaign *camp)
{
  if (!camp) return;
  for (int i = 0; i < 4; i++) {
    char key[16];
    snprintf(key, sizeof key, "__rvn_orb_%d", i);
    (void)rvn_script_vm_set_var(&camp->vm, key, g_render.hud_orb_spell[i]);
  }
}

static void hud_seed_default_orbs(void);

static void load_hud_orbs_from_vm(struct rvn_campaign *camp)
{
  if (!camp) return;
  for (int i = 0; i < 4; i++) g_render.hud_orb_spell[i] = -1;
  int any_saved = 0;
  for (int i = 0; i < 4; i++) {
    char key[16];
    int32_t val;
    snprintf(key, sizeof key, "__rvn_orb_%d", i);
    if (rvn_script_vm_get_var(&camp->vm, key, &val) &&
        val >= -1 && (val < 0 || (uint32_t)val < camp->spells.variant_count)) {
      g_render.hud_orb_spell[i] = val;
      any_saved = 1;
    }
  }
  if (!any_saved) hud_seed_default_orbs();
}

static void hud_seed_default_orbs(void)
{
  if (!g_render.runtime || !g_render.runtime->campaign) return;
  struct rvn_campaign *camp = g_render.runtime->campaign;
  if (!camp->spells.variants) return;
  for (int i = 0; i < 4; i++)
    if (g_render.hud_orb_spell[i] >= (int32_t)camp->spells.variant_count)
      g_render.hud_orb_spell[i] = -1;
  for (int i = 0; i < 4; i++) if (g_render.hud_orb_spell[i] >= 0) return;
  static const char *const preferred[] = {"Fireball", "Icebolt", "Heal", "Lightning"};
  int count = 0;
  for (int p = 0; p < 4; p++) {
    for (uint32_t i = 0; i < camp->spells.variant_count; i++) {
      const struct rvn_spell_variant *v = &camp->spells.variants[i];
      if (ascii_ieq(v->name, preferred[p]) ||
          (v->spell_idx >= 0 && (uint32_t)v->spell_idx < camp->spells.spell_count &&
           ascii_ieq(camp->spells.spells[v->spell_idx].name, preferred[p]))) {
        g_render.hud_orb_spell[count++] = (int32_t)i;
        break;
      }
    }
  }
  for (uint32_t i = 0; i < camp->spells.variant_count && count < 4; i++) {
    int used = 0;
    for (int j = 0; j < count; j++) if (g_render.hud_orb_spell[j] == (int32_t)i) used = 1;
    if (!used) g_render.hud_orb_spell[count++] = (int32_t)i;
  }
}

static void clamp_hud_scrolls(const struct rvn_campaign *camp)
{
  size_t max_bag = (camp && camp->inv.bag_count > 6u) ? camp->inv.bag_count - 6u : 0u;
  if (g_render.hud_bag_scroll > max_bag) g_render.hud_bag_scroll = (uint32_t)max_bag;
  size_t max_sp = (camp && camp->spells.variant_count > 6u) ? camp->spells.variant_count - 6u : 0u;
  if (g_render.hud_spell_scroll > max_sp) g_render.hud_spell_scroll = (uint32_t)max_sp;
}

static const char hud_talisman_codes[] = "ABCDEFGHIJKL";

static size_t journal_milestones(const struct rvn_campaign *camp, const struct rvn_script_var **out)
{
  static const char *const words[] = {"sardok", "arena", "key", "spider", "jhaga", "baez", "yhagoro", "andria", "talisman", "quest", "gate"};
  size_t count = 0;
  for (size_t i = 0; i < camp->vm.var_count && count < 16u; i++) {
    const struct rvn_script_var *var = &camp->vm.vars[i];
    if (!var->value || strncmp(var->name, "__rvn_", 6) == 0) continue;
    for (size_t j = 0; j < sizeof words / sizeof words[0]; j++) {
      if (!ascii_contains(var->name, words[j])) continue;
      if (out) out[count] = var;
      ++count;
      break;
    }
  }
  return count;
}

static void hud_build_sidepane(struct rvn_hud_sidepane *sp, const char *area_name)
{
  static char journal[256];
  struct rvn_campaign *camp = g_render.runtime ? g_render.runtime->campaign : NULL;
  clamp_hud_scrolls(camp);
  memset(sp, 0, sizeof *sp);
  sp->imagery_vfs = g_render.imagery_vfs;
  sp->hover_x = g_render.mouse_in_window ? g_render.mouse_fb_x : -1;
  sp->hover_y = g_render.mouse_in_window ? g_render.mouse_fb_y : -1;
  sp->drag_active = g_render.drag_active;
  sp->drag_type_id = g_render.drag_type_id;
  sp->drag_label = g_render.drag_active ? g_render.drag_label : NULL;
  sp->equip_weapon_path = g_render.hero_slots[0].equip_weapon_path[0] ? g_render.hero_slots[0].equip_weapon_path : NULL;
  sp->has_armor_tint = g_render.hero_slots[0].has_armor_tint;
  sp->armor_tint_r = g_render.hero_slots[0].armor_tint_r;
  sp->armor_tint_g = g_render.hero_slots[0].armor_tint_g;
  sp->armor_tint_b = g_render.hero_slots[0].armor_tint_b;
  hud_seed_default_orbs();
  sp->active_tab = g_render.hud_tab; sp->stat_page = g_render.hud_stat_page;
  sp->selected_orb = g_render.hud_selected_orb; sp->bag_scroll = g_render.hud_bag_scroll;
  sp->spell_scroll = g_render.hud_spell_scroll; sp->scroll_idx = g_render.hud_scroll_idx;
  sp->talisman_len = g_render.hud_talisman_len;
  memcpy(sp->talisman_buf, g_render.hud_talisman_buf, sizeof sp->talisman_buf);
  for (int i = 0; i < 4; i++) {
    int32_t idx = g_render.hud_orb_spell[i];
    sp->orb_spell_idx[i] = idx;
    sp->orb_icon_idx[i] = idx >= 0 && camp && idx < (int32_t)camp->spells.variant_count ?
        camp->spells.variants[idx].spell_idx % 54 : -1;
  }
  sp->walkmap = g_render.walkmap; sp->catalog = g_render.catalog;
  if (g_render.nav) {
    sp->player_x = g_render.nav->walker.x; sp->player_y = g_render.nav->walker.y;
    sp->level_id = g_render.nav->level;
    g_render.hud_fog_level = sp->level_id;
    sp->map_zoom = g_render.hud_map_zoom; sp->map_fog_bits = NULL;
    sp->map_fog_explored = hud_fog_query; sp->map_fog_ctx = &g_render.hud_fog_level;
  }
  if (camp) {
    if (g_render.nav) camp->level_id = g_render.nav->level;
    for (size_t i = 0; i < camp->inv.bag_count; i++) {
      const struct rvn_item_def *def = rvn_item_catalog_find_type(&camp->items, camp->inv.bag[i].type_id);
      if (def && def->item_class == RVN_ITEM_TALISMAN && def->talisman_code > 0 && def->talisman_code <= UCHAR_MAX)
        for (size_t j = 0; j < sizeof hud_talisman_codes - 1u; j++)
          if (toupper((unsigned char)def->talisman_code) == hud_talisman_codes[j])
            sp->owned_runes_mask |= (uint16_t)(1u << j);
    }
    sp->inv = &camp->inv; sp->items = &camp->items; sp->sheet = &camp->sheet;
    sp->spells = &camp->spells; sp->level_id = camp->level_id;
    if (sp->talisman_len) {
      int32_t idx = rvn_spell_resolve_talismans(&camp->spells, sp->talisman_buf, camp->sheet.skills[2]);
      if (idx >= 0 && (uint32_t)idx < camp->spells.variant_count)
        snprintf(sp->resolved_spell_name, sizeof sp->resolved_spell_name, "%s", camp->spells.variants[idx].name);
    }
    const struct rvn_script_var *milestones[16];
    const size_t milestone_count = journal_milestones(camp, milestones);
    size_t scroll_count = 0;
    for (size_t i = 0; i < camp->inv.bag_count; i++) {
      const struct rvn_item_def *def = rvn_item_catalog_find_type(&camp->items, camp->inv.bag[i].type_id);
      if (def && def->item_class == RVN_ITEM_SCROLL) scroll_count++;
    }
    size_t total = 1u + milestone_count + scroll_count;
    if (g_render.hud_scroll_idx >= total) g_render.hud_scroll_idx = (uint32_t)(total - 1u);
    sp->scroll_idx = g_render.hud_scroll_idx;
    if (sp->scroll_idx == 0u) {
      sp->scroll_title = "Area & Quest Overview";
      snprintf(journal, sizeof journal, "%s - Level %d. Active milestones: %zu. Scrolls: %zu.", area_name && *area_name ? area_name : "Unknown area", (int)sp->level_id, milestone_count, scroll_count);
      sp->scroll_body = journal;
    } else if (sp->scroll_idx <= milestone_count) {
      const struct rvn_script_var *var = milestones[sp->scroll_idx - 1u];
      sp->scroll_title = var->name;
      snprintf(journal, sizeof journal, "Progress: %d", (int)var->value);
      sp->scroll_body = journal;
    }
    uint32_t scroll = (uint32_t)(1u + milestone_count);
    for (size_t i = 0; i < camp->inv.bag_count; i++) {
      const struct rvn_item_def *def = rvn_item_catalog_find_type(&camp->items, camp->inv.bag[i].type_id);
      if (def && def->item_class == RVN_ITEM_SCROLL && scroll++ == sp->scroll_idx) {
        sp->scroll_title = def->name;
        sp->scroll_body = rvn_campaign_dialog_text(camp, def->desc_id);
        if (!sp->scroll_body || !*sp->scroll_body)
          sp->scroll_body = "An inscribed scroll containing arcane notes.";
        break;
      }
    }
  }
  if (!sp->scroll_title) {
    sp->scroll_title = "Journal";
    snprintf(journal, sizeof journal, "%s - Level %d. %s", area_name && *area_name ? area_name : "Unknown area",
             (int)sp->level_id, g_render.script_speaker[0] ? g_render.script_speaker : "Explore and speak with nearby characters.");
    sp->scroll_body = journal;
  }
  if (g_render.combatants && g_render.npcs) for (uint32_t i = 1; i < g_render.combatant_count && sp->enemy_count < 32u; i++) {
    const struct rvn_combatant *enemy = &g_render.combatants[i];
    const struct npc_render_slot *npc = &g_render.npcs[i - 1u];
    if (enemy->hp <= 0 || enemy->state == RVN_COMBAT_DEAD || npc->script_deleted ||
        npc->script_invisible || (npc->script_passive && !npc->script_aggressive) ||
        planar_distance_sq(sp->player_x, sp->player_y, enemy->x, enemy->y) > 960u * 960u) continue;
    sp->enemy_x[sp->enemy_count] = enemy->x; sp->enemy_y[sp->enemy_count++] = enemy->y;
  }
}

static void hud_cast_spell(int32_t idx, uint64_t tick_index)
{
  if (idx < 0 || !g_render.runtime || !g_render.combatant_count || !g_render.nav || player_script_locked()) return;
  rvn_app_runtime_select_spell(g_render.runtime, (uint32_t)idx);
  if (g_render.combatants[0].state != RVN_COMBAT_IDLE || g_render.runtime->seat_spell_cooldown[0] > 0u)
    g_render.cast_buf_ticks = 6u;
  else {
    struct rvn_cmd cast = {.tick = tick_index, .seat = 0, .action = RVN_ACT_CAST, .edge = RVN_EDGE_PRESS};
    (void)rvn_app_runtime_handle_cmd(g_render.runtime, &cast, g_render.combatants,
        g_render.combatant_count, g_render.nav, &g_render.combat_rng);
  }
}

static int player_owns_talisman_runes(const struct rvn_inventory *inv,
                                      const struct rvn_item_catalog *cat,
                                      const char *code, char *missing_out)
{
  if (!code) return 1;
  for (const char *p = code; *p; p++) {
    const int ch = tolower((unsigned char)*p);
    uint32_t needed = 0, owned = 0;
    for (const char *q = code; q <= p; q++)
      if (tolower((unsigned char)*q) == ch) needed++;
    for (size_t i = 0; i < inv->bag_count; i++) {
      const struct rvn_item_def *def = rvn_item_catalog_find_type(cat, inv->bag[i].type_id);
      if (def && def->item_class == RVN_ITEM_TALISMAN && def->talisman_code >= 0 &&
          def->talisman_code <= UCHAR_MAX && tolower(def->talisman_code) == ch) {
        if (inv->bag[i].count >= needed - owned) { owned = needed; break; }
        owned += inv->bag[i].count;
      }
    }
    if (owned < needed) {
      if (missing_out) *missing_out = *p;
      return 0;
    }
  }
  return 1;
}

static int equip_hero_item(struct rvn_campaign *camp, const struct rvn_item_def *def)
{
  if (g_render.arena_weapons_stashed == 1u && arena_weapon(def)) {
    hud_set_toast("Weapons stashed for arena");
    return 0;
  }
  const struct rvn_class_rules *cls = rvn_prog_find_class(&camp->prog_rules, camp->sheet.class_name);
  if (rvn_inv_equip(&camp->inv, &camp->items, def->type_id, &camp->sheet, cls, &g_render.combatants[0]) != 0) {
    char msg[96];
    if (camp->sheet.stats[0] < def->min_strength || camp->sheet.stats[1] < def->min_constitution)
      snprintf(msg, sizeof msg, "Requires STR %d / CON %d", def->min_strength, def->min_constitution);
    else
      snprintf(msg, sizeof msg, "Cannot equip %.40s", def->name);
    hud_set_toast(msg);
    return 0;
  }
  sync_hero_gear_visuals();
  return 1;
}

static void drop_hero_item(struct rvn_campaign *camp, int32_t slot, uint32_t type)
{
  const struct rvn_nav_actor *nav = g_render.nav;
  const struct rvn_item_def *def = rvn_item_catalog_find_type(&camp->items, type);
  if (!nav || !def || !g_render.combatants || g_render.combatant_count == 0) return;
  struct rvn_combatant *player = &g_render.combatants[0];
  if (slot >= 0) {
    if (slot >= RVN_EQ_SLOTS || !camp->inv.equipped_valid[slot] ||
        camp->inv.equipped[slot].type_id != type ||
        camp->inv.equipped[slot].count == 0u) {
      hud_set_toast("Cannot drop item");
      return;
    }
  }
  const struct rvn_combatant prev_player = *player;
  const struct rvn_inventory prev_inv = camp->inv;
  const int32_t x = nav->walker.x, y = nav->walker.y, z = nav->walker.z;
  const int32_t drop_id = persist_dynamic_drop(camp, nav->level, x, y, z, type, 1u, 0u);
  if (drop_id < 0) {
    hud_set_toast("Cannot drop item");
    return;
  }
  int remove_ok;
  if (slot >= 0) {
    camp->inv.equipped[slot].count--;
    if (camp->inv.equipped[slot].count == 0u) {
      camp->inv.equipped_valid[slot] = false;
      camp->inv.equipped[slot] = (struct rvn_item_stack){0};
    }
    rvn_inv_sync_equipment(&camp->inv, &camp->items, player);
    remove_ok = 1;
  } else {
    remove_ok = (rvn_inv_remove(&camp->inv, type, 1u) == 0);
  }
  if (!remove_ok || !spawn_ground_loot_id(x, y, z, type, 1u, 0u, -1, drop_id, def->name)) {
    (void)clear_dynamic_drop(camp, drop_id);
    camp->inv = prev_inv;
    *player = prev_player;
    hud_set_toast("Cannot drop item");
    return;
  }
  if (slot >= 0) sync_hero_gear_visuals();
  rvn_app_runtime_play_effect_wav(g_render.runtime, "click1");
  char msg[96];
  snprintf(msg, sizeof msg, "Dropped %.60s", def->name);
  hud_set_toast(msg);
}

static void drain_pending_game_acts(uint64_t tick_index, int *teleported)
{
  struct pending_game_act acts[16];
  uint32_t count = g_render.pending_act_count;
  memcpy(acts, g_render.pending_acts, count * sizeof acts[0]);
  g_render.pending_act_count = 0u;
  for (uint32_t i = 0; i < count; i++) {
    const struct pending_game_act act = acts[i];
    if (act.kind == PACT_DEATH_ACTION) {
      if (g_render.death_overlay_active) death_perform_action(act.a);
      continue;
    }
    if (act.kind == PACT_BLOCK_RELEASE && g_render.combatants && g_render.combatant_count > 0) {
      g_render.combatants[0].hold_block = 0u;
      continue;
    }
    if (!g_render.world_active || !g_render.have_spawn || g_render.combatant_count == 0 ||
        g_render.combatants[0].hp <= 0 || g_render.combatants[0].state == RVN_COMBAT_DEAD ||
        rvn_app_runtime_menu_blocks_gameplay(g_render.runtime) || player_script_locked() ||
        g_render.death_overlay_active)
      continue;
    struct rvn_campaign *camp = g_render.runtime ? g_render.runtime->campaign : NULL;
    struct rvn_combatant *player = &g_render.combatants[0];
    switch (act.kind) {
    case PACT_ATTACK:
      if (player->state == RVN_COMBAT_IDLE) try_trigger_player_attack(g_render.nav, player, (uint8_t)act.a);
      else { g_render.attack_buf_ticks = 6u; g_render.attack_buf_button = (uint8_t)act.a; }
      break;
    case PACT_BLOCK: player->hold_block = 1u; (void)rvn_combat_start_block(player, &g_render.char_catalog, &g_render.combat_rng); break;
    case PACT_BLOCK_RELEASE: player->hold_block = 0u; break;
    case PACT_BOW: try_trigger_player_bow(g_render.nav, player); break;
    case PACT_CAST_SPELL: hud_cast_spell(act.a, tick_index); break;
    case PACT_INTERACT: (void)try_player_interact(g_render.nav, teleported); break;
    case PACT_LOOT_NEARBY: (void)try_loot_or_open_chest(0, 0, 0); break;
    case PACT_LOOT_AT: (void)try_loot_or_open_chest(act.a, act.b, 1); break;
    case PACT_BAG_DROP:
      if (camp) drop_hero_item(camp, act.a, act.u);
      clamp_hud_scrolls(camp);
      break;
    case PACT_BAG_EQUIP:
    case PACT_BAG_USE: {
      if (camp && player) {
        size_t bag_index;
        for (bag_index = 0; bag_index < camp->inv.bag_count; bag_index++)
          if (camp->inv.bag[bag_index].type_id == act.u && camp->inv.bag[bag_index].count > 0) break;
        if (bag_index == camp->inv.bag_count) break;
        uint32_t type = act.u;
        const struct rvn_item_def *def = rvn_item_catalog_find_type(&camp->items, type);
        if (!def || (act.kind == PACT_BAG_EQUIP && !item_fits_equip_slot(def, act.a))) break;
        char msg[96];
        if (def->item_class == RVN_ITEM_FOOD || def->item_class == RVN_ITEM_POTION) {
          if (rvn_inv_use_consumable(&camp->inv, &camp->items, type, &camp->sheet, player) == 0) {
            rvn_app_runtime_play_effect_wav(g_render.runtime, def->item_class == RVN_ITEM_FOOD ? "food" : "potion");
            snprintf(msg, sizeof msg, "Used %s", def->name); hud_set_toast(msg);
          }
        } else if (arena_weapon(def) || def->item_class == RVN_ITEM_ARMOR || def->item_class == RVN_ITEM_LIGHTSOURCE) {
          if (equip_hero_item(camp, def)) {
            rvn_app_runtime_play_effect_wav(g_render.runtime, "drawsword");
            snprintf(msg, sizeof msg, "Equipped %s", def->name); hud_set_toast(msg);
          }
        } else if (def->item_class == RVN_ITEM_KEY) {
          hud_set_toast("Key: use on matching lock");
        } else if (def->item_class == RVN_ITEM_TOOL) {
          hud_set_toast("Tool: use on locked chests");
        } else if (def->item_class == RVN_ITEM_INVCONTAINER) {
          snprintf(msg, sizeof msg, "%.40s: holds talismans", def->name);
          hud_set_toast(msg);
        } else if (def->item_class == RVN_ITEM_SCROLL) {
          uint32_t scroll = 0;
          for (size_t i = 0; i < bag_index; i++) {
            const struct rvn_item_def *d = rvn_item_catalog_find_type(&camp->items, camp->inv.bag[i].type_id);
            if (d && d->item_class == RVN_ITEM_SCROLL) scroll++;
          }
          const size_t milestone_count = journal_milestones(camp, NULL);
          g_render.hud_scroll_idx = 1u + (uint32_t)milestone_count + scroll;
          g_render.hud_tab = 4;
          rvn_app_runtime_play_effect_wav(g_render.runtime, "click1");
        } else if (def->item_class == RVN_ITEM_TALISMAN && def->talisman_code > 0 &&
                   def->talisman_code < 128 && g_render.hud_talisman_len < 7) {
          g_render.hud_talisman_buf[g_render.hud_talisman_len++] = (char)def->talisman_code;
          g_render.hud_talisman_buf[g_render.hud_talisman_len] = '\0'; g_render.hud_tab = 2;
        }
      }
      clamp_hud_scrolls(camp);
      break;
    }
    case PACT_UNEQUIP:
      if (camp && player && rvn_inv_unequip(&camp->inv, &camp->items, (uint8_t)act.a, player) == 0) {
        sync_hero_gear_visuals();
        rvn_app_runtime_play_effect_wav(g_render.runtime, "click1"); hud_set_toast("Unequipped");
      }
      clamp_hud_scrolls(camp);
      break;
    case PACT_TRAIN_STAT:
    case PACT_TRAIN_SKILL:
      if (camp && player && (act.kind == PACT_TRAIN_STAT ?
          rvn_char_sheet_spend_stat(&camp->sheet, act.a, 1) :
          rvn_char_sheet_spend_skill(&camp->sheet, act.a, 1)) == 0) {
        rvn_char_sheet_apply_to_combatant(&camp->sheet, &camp->prog_rules, &g_render.combat_rules, player);
        rvn_app_runtime_play_effect_wav(g_render.runtime, "click1");
        hud_set_toast(act.kind == PACT_TRAIN_STAT ? "Stat trained" : "Skill trained");
      }
      break;
    case PACT_TALISMAN_CAST:
      if (camp) {
        int32_t idx = rvn_spell_resolve_talismans(&camp->spells, act.text, camp->sheet.skills[2]);
        if (idx >= 0) {
          int bound = 0;
          for (int i = 0; i < 4; i++)
            if (g_render.hud_orb_spell[i] == idx) bound = 1;
          char missing = '\0';
          if (!bound && !player_owns_talisman_runes(&camp->inv, &camp->items, act.text, &missing)) {
            char msg[32];
            snprintf(msg, sizeof msg, "Missing talisman: %c", missing);
            hud_set_toast(msg);
            break;
          }
          g_render.hud_orb_spell[g_render.hud_selected_orb & 3u] = idx;
          persist_hud_orbs_to_vm(camp);
          hud_cast_spell(idx, tick_index);
          if (strcmp(g_render.hud_talisman_buf, act.text) == 0) {
            g_render.hud_talisman_len = 0; g_render.hud_talisman_buf[0] = '\0';
          }
        } else hud_set_toast("Unknown talisman combo");
      }
      break;
    default: break;
    }
  }
}

static void hud_handle_hit(const struct rvn_hud_hit *hit)
{
  struct rvn_campaign *camp = g_render.runtime->campaign;
  switch (hit->kind) {
  case RVN_HUD_HIT_MAP_ZOOM_IN:
    if (g_render.hud_map_zoom == 0u) g_render.hud_map_zoom = 1u;
    else if (g_render.hud_map_zoom == 2u) g_render.hud_map_zoom = 0u;
    break;
  case RVN_HUD_HIT_MAP_ZOOM_OUT:
    if (g_render.hud_map_zoom == 1u) g_render.hud_map_zoom = 0u;
    else if (g_render.hud_map_zoom == 0u) g_render.hud_map_zoom = 2u;
    break;
  case RVN_HUD_HIT_TAB:
    g_render.hud_tab = (uint8_t)(hit->index & 7);
    rvn_app_runtime_play_effect_wav(g_render.runtime, "click1"); break;
  case RVN_HUD_HIT_ORB:
    if (hit->index >= 0 && hit->index < 4) {
      g_render.hud_selected_orb = (uint8_t)hit->index;
      queue_game_act(PACT_CAST_SPELL, g_render.hud_orb_spell[hit->index], 0);
    }
    break;
  case RVN_HUD_HIT_BAG_PREV:
    if (g_render.hud_bag_scroll) g_render.hud_bag_scroll--;
    clamp_hud_scrolls(camp);
    break;
  case RVN_HUD_HIT_BAG_NEXT:
    if (camp && (uint64_t)g_render.hud_bag_scroll + 6u < camp->inv.bag_count) g_render.hud_bag_scroll++;
    clamp_hud_scrolls(camp);
    break;
  case RVN_HUD_HIT_BAG_ITEM:
    if (camp && hit->index >= 0 && (size_t)hit->index < camp->inv.bag_count)
      queue_bag_use(camp->inv.bag[hit->index].type_id);
    break;
  case RVN_HUD_HIT_EQUIP_SLOT:
    queue_game_act(PACT_UNEQUIP, hit->index, 0); break;
  case RVN_HUD_HIT_STAT_PAGE:
    g_render.hud_stat_page = (uint8_t)(hit->index & 1);
    rvn_app_runtime_play_effect_wav(g_render.runtime, "click1"); break;
  case RVN_HUD_HIT_STAT_TRAIN:
    queue_game_act(PACT_TRAIN_STAT, hit->index, 0); break;
  case RVN_HUD_HIT_SKILL_TRAIN:
    queue_game_act(PACT_TRAIN_SKILL, hit->index, 0); break;
  case RVN_HUD_HIT_SPELL_ROW:
    if (camp && hit->index >= 0 && (uint32_t)hit->index < camp->spells.variant_count) {
      g_render.hud_orb_spell[g_render.hud_selected_orb & 3u] = hit->index;
      persist_hud_orbs_to_vm(camp);
      queue_game_act(PACT_CAST_SPELL, hit->index, 0);
    }
    break;
  case RVN_HUD_HIT_SPELL_PREV:
    if (g_render.hud_spell_scroll >= 6u) g_render.hud_spell_scroll -= 6u;
    else g_render.hud_spell_scroll = 0u;
    clamp_hud_scrolls(camp);
    rvn_app_runtime_play_effect_wav(g_render.runtime, "click1"); break;
  case RVN_HUD_HIT_SPELL_NEXT:
    if (camp && (uint64_t)g_render.hud_spell_scroll + 6u < camp->spells.variant_count)
      g_render.hud_spell_scroll += 6u;
    clamp_hud_scrolls(camp);
    rvn_app_runtime_play_effect_wav(g_render.runtime, "click1"); break;
  case RVN_HUD_HIT_SPELL_BIND_ORB:
    if (camp && hit->index >= 0 && (uint32_t)hit->index < camp->spells.variant_count) {
      g_render.hud_orb_spell[hit->sub & 3] = hit->index;
      persist_hud_orbs_to_vm(camp);
      rvn_app_runtime_play_effect_wav(g_render.runtime, "click1"); hud_set_toast("Bound orb");
    }
    break;
  case RVN_HUD_HIT_TALISMAN_ADD:
    if (hit->index >= 0 && (size_t)hit->index < sizeof hud_talisman_codes - 1u &&
        g_render.hud_talisman_len < 7) {
      g_render.hud_talisman_buf[g_render.hud_talisman_len++] = hud_talisman_codes[hit->index];
      g_render.hud_talisman_buf[g_render.hud_talisman_len] = '\0';
      rvn_app_runtime_play_effect_wav(g_render.runtime, "click1");
    }
    break;
  case RVN_HUD_HIT_TALISMAN_CAST:
    if (g_render.pending_act_count < 16u) {
      struct pending_game_act *act = &g_render.pending_acts[g_render.pending_act_count++];
      *act = (struct pending_game_act){PACT_TALISMAN_CAST, 0, 0, 0u, {0}};
      snprintf(act->text, sizeof act->text, "%s", g_render.hud_talisman_buf);
    }
    break;
  case RVN_HUD_HIT_TALISMAN_CLEAR:
    g_render.hud_talisman_len = 0; g_render.hud_talisman_buf[0] = '\0';
    rvn_app_runtime_play_effect_wav(g_render.runtime, "click1"); break;
  case RVN_HUD_HIT_SCROLL_PREV:
    if (g_render.hud_scroll_idx) g_render.hud_scroll_idx--;
    break;
  case RVN_HUD_HIT_SCROLL_NEXT:
    if (g_render.hud_scroll_idx < UINT32_MAX) g_render.hud_scroll_idx++;
    break;
  default: break;
  }
}

static void on_event(const void *sdl_event, void *ud)
{
  const SDL_Event *event = sdl_event;
  int ui_pointer_active = g_render.runtime &&
      (rvn_app_runtime_menu_blocks_gameplay(g_render.runtime) ||
       g_render.runtime->movie_active_intro);
  const int ui_touch = ui_pointer_active && event &&
      (event->type == SDL_FINGERDOWN || event->type == SDL_FINGERUP);
  const int world_mouse = !ui_pointer_active && g_render.world_active &&
      g_render.have_spawn && g_render.nav && g_render.fb.w && g_render.fb.h && event &&
      ((event->type == SDL_MOUSEMOTION && event->motion.which != SDL_TOUCH_MOUSEID) ||
       ((event->type == SDL_MOUSEBUTTONDOWN || event->type == SDL_MOUSEBUTTONUP) &&
        event->button.which != SDL_TOUCH_MOUSEID &&
        (event->button.button == SDL_BUTTON_LEFT || event->button.button == SDL_BUTTON_RIGHT)));

  (void)ud;
  if (g_interactive_run && !ui_pointer_active && g_render.runtime && event &&
      event->type == SDL_KEYDOWN && !event->key.repeat &&
      (event->key.keysym.sym == SDLK_F9 || event->key.keysym.sym == SDLK_F10 ||
       event->key.keysym.sym == SDLK_F11)) {
    char msg[40];
    struct rvn_screen_options *opts = &g_render.runtime->screen.opts;
    if (event->key.keysym.sym == SDLK_F9) {
      opts->gamma_x100 = opts->gamma_x100 == 80u ? 100u : opts->gamma_x100 == 100u ? 120u : opts->gamma_x100 == 120u ? 140u : 80u;
      snprintf(msg, sizeof msg, "Gamma: %u%%", (unsigned)opts->gamma_x100);
    } else if (event->key.keysym.sym == SDLK_F10) {
      opts->violence_level = (uint8_t)((opts->violence_level + 1u) % 4u);
      snprintf(msg, sizeof msg, "Violence: %u", (unsigned)opts->violence_level);
    } else {
      opts->enhanced_gfx ^= 1u;
      snprintf(msg, sizeof msg, "%s", opts->enhanced_gfx ? "GFX: Enhanced" : "GFX: Classic");
    }
    g_render.settings_dirty = 1u;
    hud_set_toast(msg);
    return;
  }
  if (ui_pointer_active || (event && event->type == SDL_WINDOWEVENT &&
      (event->window.event == SDL_WINDOWEVENT_LEAVE || event->window.event == SDL_WINDOWEVENT_FOCUS_LOST))) {
    g_render.mouse_in_window = g_render.drag_pending = g_render.drag_active = 0u;
  }
  if (event && event->type == SDL_WINDOWEVENT && event->window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
    if (g_render.combatants && g_render.combatant_count > 0) g_render.combatants[0].hold_block = 0u;
    g_render.block_hold_sym = SDLK_UNKNOWN;
    for (uint32_t i = 0; i < g_render.pending_act_count; i++)
      if (g_render.pending_acts[i].kind == PACT_BLOCK) g_render.pending_acts[i].kind = PACT_NONE;
  }
  if (event && event->type == SDL_KEYUP &&
      ((g_render.block_hold_sym != SDLK_UNKNOWN && event->key.keysym.sym == g_render.block_hold_sym) ||
       (g_render.block_key != SDLK_UNKNOWN && event->key.keysym.sym == g_render.block_key))) {
    g_render.block_hold_sym = SDLK_UNKNOWN;
    if (g_render.world_active && g_render.have_spawn) {
      if (g_render.pending_act_count == 16u) g_render.pending_act_count--;
      queue_game_act(PACT_BLOCK_RELEASE, 0, 0);
      return;
    }
  }
  if (ui_pointer_active || (event &&
      ((event->type == SDL_MOUSEBUTTONUP && event->button.button == SDL_BUTTON_RIGHT &&
        event->button.which != SDL_TOUCH_MOUSEID) ||
       (event->type == SDL_WINDOWEVENT && event->window.event == SDL_WINDOWEVENT_FOCUS_LOST))))
    clear_mouse_steer();
  if (g_render.death_overlay_active && !ui_pointer_active && event) {
    if (event->type == SDL_FINGERDOWN || event->type == SDL_FINGERUP) {
      if (event->type == SDL_FINGERDOWN) {
        int win_w = 0, win_h = 0;
        SDL_GetWindowSize(rvn_platform_window(), &win_w, &win_h);
        if (win_w > 0 && win_h > 0 && g_render.fb.w && g_render.fb.h) {
          int w = win_w;
          int h = (int)((int64_t)win_w * g_render.fb.h / g_render.fb.w);
          if (h > win_h) {
            h = win_h;
            w = (int)((int64_t)win_h * g_render.fb.w / g_render.fb.h);
          }
          if (w > 0 && h > 0) {
            const float x = event->tfinger.x * win_w - (win_w - w) * 0.5f;
            const float y = event->tfinger.y * win_h - (win_h - h) * 0.5f;
            if (x >= 0.0f && x < w && y >= 0.0f && y < h) {
              const int32_t lx = (int32_t)(x * g_render.fb.w / w);
              const int32_t ly = (int32_t)(y * g_render.fb.h / h);
              const int32_t hit = rvn_hud_art_death_hit(g_render.fb.w, g_render.fb.h, lx, ly);
              if (hit >= 0) queue_game_act(PACT_DEATH_ACTION, hit, 0);
            }
          }
        }
      }
      return;
    }
    if (event->type == SDL_KEYDOWN) {
      if (!event->key.repeat) {
        const SDL_Keycode key = event->key.keysym.sym;
        if (key == SDLK_UP || key == SDLK_w)
          g_render.death_focus = (g_render.death_focus + 2) % 3;
        else if (key == SDLK_DOWN || key == SDLK_s)
          g_render.death_focus = (g_render.death_focus + 1) % 3;
        else if (key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE)
          queue_game_act(PACT_DEATH_ACTION, g_render.death_focus, 0);
        else if (key == SDLK_ESCAPE)
          queue_game_act(PACT_DEATH_ACTION, 0, 0);
      }
      return;
    }
    if (event->type == SDL_MOUSEMOTION || event->type == SDL_MOUSEBUTTONDOWN ||
        event->type == SDL_MOUSEBUTTONUP) {
      const int motion = event->type == SDL_MOUSEMOTION;
      if ((motion && event->motion.which != SDL_TOUCH_MOUSEID) ||
          (event->type == SDL_MOUSEBUTTONDOWN && event->button.which != SDL_TOUCH_MOUSEID &&
           event->button.button == SDL_BUTTON_LEFT)) {
        int win_w = 0, win_h = 0;
        SDL_GetWindowSize(rvn_platform_window(), &win_w, &win_h);
        if (win_w > 0 && win_h > 0 && g_render.fb.w && g_render.fb.h) {
          int w = win_w;
          int h = (int)((int64_t)win_w * g_render.fb.h / g_render.fb.w);
          if (h > win_h) {
            h = win_h;
            w = (int)((int64_t)win_h * g_render.fb.w / g_render.fb.h);
          }
          if (w > 0 && h > 0) {
            const int x = (motion ? event->motion.x : event->button.x) - (win_w - w) / 2;
            const int y = (motion ? event->motion.y : event->button.y) - (win_h - h) / 2;
            if (x >= 0 && x < w && y >= 0 && y < h) {
              const int32_t lx = clamp_camera((int64_t)x * g_render.fb.w / w, INT32_MIN, INT32_MAX);
              const int32_t ly = clamp_camera((int64_t)y * g_render.fb.h / h, INT32_MIN, INT32_MAX);
              const int32_t hit = rvn_hud_art_death_hit(g_render.fb.w, g_render.fb.h, lx, ly);
              if (hit >= 0) {
                if (motion) g_render.death_focus = hit;
                else queue_game_act(PACT_DEATH_ACTION, hit, 0);
              }
            }
          }
        }
      }
      return;
    }
  }
  if (event && script_live_on_event(event))

    return;
  if (!ui_pointer_active && g_render.runtime && event &&
      event->type == SDL_KEYDOWN && !event->key.repeat) {
    const SDL_Keycode sym = event->key.keysym.sym;
    if (g_render.world_active && g_render.have_spawn) {
      if (sym == SDLK_i) { g_render.hud_tab = 0; return; }
      if (sym == SDLK_p) { g_render.hud_tab = 1; return; }
      if (sym == SDLK_n) { g_render.hud_tab = 2; return; }
      if (sym == SDLK_m) { g_render.hud_tab = 3; return; }
      if (sym == SDLK_o) { g_render.hud_tab = 4; return; }
    }
    if (g_render.world_active && g_render.have_spawn && g_render.combatant_count > 0 &&
        g_render.nav && !player_script_locked()) {
      const uint16_t mod = event->key.keysym.mod;
      uint8_t button = 0u;
      if (sym == SDLK_t) { queue_game_act(PACT_INTERACT, 0, 0); return; }
      if (g_render.block_key != SDLK_UNKNOWN && sym == g_render.block_key) { g_render.block_hold_sym = sym; queue_game_act(PACT_BLOCK, 0, 0); return; }
      if (sym == SDLK_1 || sym == SDLK_j) button = 1u;
      else if (sym == SDLK_2 || sym == SDLK_k) button = 2u;
      else if (sym == SDLK_3 || sym == SDLK_l) button = 3u;
      else if (sym == SDLK_4 || sym == SDLK_u) button = 4u;
      else if ((mod & (KMOD_CTRL | KMOD_SHIFT)) != 0) {
        if (sym == SDLK_a) button = (mod & KMOD_CTRL) ? 1u : 4u;
        else if (sym == SDLK_s) button = 2u;
        else if (sym == SDLK_d) button = 3u;
      }
      if (button) { queue_game_act(PACT_ATTACK, button, 0); return; }
      if (sym == SDLK_g) { queue_game_act(PACT_LOOT_NEARBY, 0, 0); return; }
      if (sym == SDLK_v) { queue_game_act(PACT_BOW, 0, 0); return; }
      if (sym == SDLK_r) {
        g_render.player_move_mode = 0u;
        snprintf(g_render.runtime->toast, sizeof g_render.runtime->toast, "%s", "Move: Run");
        g_render.runtime->toast_ticks = 60u;
        return;
      }
      if (sym == SDLK_x) {
        static const char *const names[] = {"Move: Run", "Move: Walk", "Move: Sneak"};
        g_render.player_move_mode = (g_render.player_move_mode + 1u) % 3u;
        snprintf(g_render.runtime->toast, sizeof g_render.runtime->toast, "%s", names[g_render.player_move_mode]);
        g_render.runtime->toast_ticks = 60u;
        return;
      }
      if (sym >= SDLK_F1 && sym <= SDLK_F4) {
        g_render.hud_selected_orb = (uint8_t)(sym - SDLK_F1);
        int32_t spell = g_render.hud_orb_spell[g_render.hud_selected_orb];
        queue_game_act(PACT_CAST_SPELL, spell >= 0 ? spell : (int32_t)(sym - SDLK_F1), 0);
        return;
      }
    }
    if (sym == SDLK_LEFTBRACKET) {
      rvn_app_runtime_cycle_spell(g_render.runtime, -1);
      return;
    }
    if (sym == SDLK_RIGHTBRACKET) {
      rvn_app_runtime_cycle_spell(g_render.runtime, 1);
      return;
    }
    if (sym >= SDLK_5 && sym <= SDLK_9) {
      rvn_app_runtime_select_spell(g_render.runtime, (uint32_t)(sym - SDLK_1));
      return;
    }
  }
  if (ui_touch) {
    if (event->type == SDL_FINGERUP) {
      rvn_app_runtime_handle_pointer(g_render.runtime, 0, 0, RVN_DEV_TOUCH, 0);
      goto pointer_done;
    }
  } else {
    /* Movement clicks consume the default mouse attack/interact bindings. */
    if (!world_mouse)
      rvn_input_sdl_event(sdl_event);
    if (!world_mouse && (!ui_pointer_active || !event || event->type != SDL_MOUSEBUTTONDOWN ||
        event->button.button != SDL_BUTTON_LEFT || event->button.which == SDL_TOUCH_MOUSEID))
      return;
  }
  if (!g_render.fb.w || !g_render.fb.h)
    return;

  int win_w = 0, win_h = 0;
  SDL_GetWindowSize(rvn_platform_window(), &win_w, &win_h);
  if (win_w <= 0 || win_h <= 0) {
    if (ui_touch)
      rvn_app_runtime_handle_pointer(g_render.runtime,
          touch_coord((double)event->tfinger.x * 32768.0),
          touch_coord((double)event->tfinger.y * 32768.0), RVN_DEV_TOUCH, 1);
    goto pointer_done;
  }
  int w = win_w;
  int h = (int)((int64_t)win_w * g_render.fb.h / g_render.fb.w);
  if (h > win_h) {
    h = win_h;
    w = (int)((int64_t)win_h * g_render.fb.w / g_render.fb.h);
  }
  if (ui_touch) {
    const float fx = event->tfinger.x * (float)win_w - (float)(win_w - w) * 0.5f;
    const float fy = event->tfinger.y * (float)win_h - (float)(win_h - h) * 0.5f;
    if (fx >= 0.0f && fx < (float)w && fy >= 0.0f && fy < (float)h) {
      const int32_t tx = touch_coord((double)fx * 32768.0 / (double)w);
      const int32_t ty = touch_coord((double)fy * 32768.0 / (double)h);
      rvn_app_runtime_handle_pointer(g_render.runtime, tx, ty, RVN_DEV_TOUCH, 1);
    }
    goto pointer_done;
  }
  if (w <= 0 || h <= 0)
    return;
  const int x = (event->type == SDL_MOUSEMOTION ? event->motion.x : event->button.x) -
      (win_w - w) / 2;
  const int y = (event->type == SDL_MOUSEMOTION ? event->motion.y : event->button.y) -
      (win_h - h) / 2;
  if (world_mouse) {
    if (rvn_input_seat_paused(0) > 0) {
      clear_mouse_steer();
      return;
    }
    const int has_hud = g_render.runtime && rvn_hud_art_has_hud(g_render.runtime->hud_art);
    const int32_t lx = clamp_camera((int64_t)x * g_render.fb.w / w, INT32_MIN, INT32_MAX);
    const int32_t ly = clamp_camera((int64_t)y * g_render.fb.h / h, INT32_MIN, INT32_MAX);
    const int32_t max_x = has_hud ? (int32_t)((int64_t)g_render.fb.w * 452 / 640) : (int32_t)g_render.fb.w;
    const int32_t max_y = has_hud ? (int32_t)((int64_t)g_render.fb.h * 420 / 480) : (int32_t)g_render.fb.h;
    if (event->type == SDL_MOUSEMOTION) {
      g_render.mouse_fb_x = lx; g_render.mouse_fb_y = ly;
      g_render.mouse_in_window = x >= 0 && y >= 0 && x < w && y < h && lx >= 0 && ly >= 0 &&
          lx < (int32_t)g_render.fb.w && ly < (int32_t)g_render.fb.h;
      if (g_render.drag_pending && !g_render.drag_active &&
          planar_distance_sq(lx, ly, g_render.drag_start_x, g_render.drag_start_y) > 36u)
        g_render.drag_active = 1u;
    }
    if (event->type == SDL_MOUSEBUTTONUP && event->button.button == SDL_BUTTON_LEFT && g_render.drag_pending) {
      if (g_render.drag_active && lx >= 0 && ly >= 0 && lx < max_x && ly < max_y) {
        const int32_t slot = g_render.drag_from_equip ? g_render.drag_slot : -1;
        if (g_render.pending_act_count < 16u)
          g_render.pending_acts[g_render.pending_act_count++] =
              (struct pending_game_act){PACT_BAG_DROP, slot, 0, g_render.drag_type_id, {0}};
      } else if (g_render.drag_active) {
        const int64_t hx = (int64_t)lx * 640 / g_render.fb.w, hy = (int64_t)ly * 480 / g_render.fb.h;
        struct rvn_hud_sidepane sp;
        struct rvn_hud_hit hit;
        hud_build_sidepane(&sp, g_render.last_area_name);
        const int equip_hit = rvn_hud_art_hud_hit(g_render.fb.w, g_render.fb.h, &sp, lx, ly, &hit) &&
            hit.kind == RVN_HUD_HIT_EQUIP_SLOT;
        if (!g_render.drag_from_equip &&
            (equip_hit || (hx >= 480 && hx <= 610 && hy >= 40 && hy <= 270))) {
          struct rvn_campaign *camp = g_render.runtime ? g_render.runtime->campaign : NULL;
          const int32_t slot = equip_hit ? hit.index : -1;
          const struct rvn_item_def *def = camp ? rvn_item_catalog_find_type(&camp->items, g_render.drag_type_id) : NULL;
          if (item_fits_equip_slot(def, slot)) {
            if (g_render.pending_act_count < 16u)
              g_render.pending_acts[g_render.pending_act_count++] =
                  (struct pending_game_act){PACT_BAG_EQUIP, slot, 0, g_render.drag_type_id, {0}};
          } else hud_set_toast("Cannot equip item");
        }
        else if (g_render.drag_from_equip && hx >= 456 && hx <= 636 && hy >= 336 && hy <= 476)
          queue_game_act(PACT_UNEQUIP, g_render.drag_slot, 0);
      } else if (g_render.drag_from_equip) queue_game_act(PACT_UNEQUIP, g_render.drag_slot, 0);
      else queue_bag_use(g_render.drag_type_id);
      g_render.drag_pending = g_render.drag_active = 0u;
      return;
    }
    if (event->type == SDL_MOUSEMOTION && g_render.mouse_steer_active) {
      g_render.mouse_steer_x = clamp_camera(lx, 0, max_x - 1);
      g_render.mouse_steer_y = clamp_camera(ly, 0, max_y - 1);
      return;
    }
    if (event->type == SDL_MOUSEBUTTONDOWN && event->button.button == SDL_BUTTON_LEFT &&
        has_hud && x >= 0 && x < w && y >= 0 && y < h) {
      struct rvn_hud_sidepane sp;
      struct rvn_hud_hit hit;
      hud_build_sidepane(&sp, g_render.last_area_name);
      if (rvn_hud_art_hud_hit(g_render.fb.w, g_render.fb.h, &sp, lx, ly, &hit)) {
        struct rvn_campaign *camp = g_render.runtime->campaign;
        const struct rvn_item_stack *item = NULL;
        if (camp && hit.kind == RVN_HUD_HIT_BAG_ITEM && hit.index >= 0 && (size_t)hit.index < camp->inv.bag_count)
          item = &camp->inv.bag[hit.index];
        else if (camp && hit.kind == RVN_HUD_HIT_EQUIP_SLOT && hit.index >= 0 && hit.index < RVN_EQ_SLOTS &&
                 camp->inv.equipped_valid[hit.index] && camp->inv.equipped[hit.index].count)
          item = &camp->inv.equipped[hit.index];
        if (item) {
          const struct rvn_item_def *def = rvn_item_catalog_find_type(&camp->items, item->type_id);
          g_render.drag_pending = 1u; g_render.drag_active = 0u;
          g_render.drag_start_x = lx; g_render.drag_start_y = ly;
          g_render.drag_from_equip = hit.kind == RVN_HUD_HIT_EQUIP_SLOT;
          g_render.drag_slot = hit.index; g_render.drag_type_id = item->type_id;
          snprintf(g_render.drag_label, sizeof g_render.drag_label, "%s", def ? def->name : "");
          return;
        }
        hud_handle_hit(&hit);
        return;
      }
    }
    if (x < 0 || x >= w || y < 0 || y >= h || lx < 0 || ly < 0 ||
        lx >= max_x || ly >= max_y)
      return;
    if (event->type == SDL_MOUSEBUTTONDOWN && event->button.button == SDL_BUTTON_LEFT) {
      int32_t wx, wy;
      if (rvn_nav_screen_to_world(&g_render.scene.world, g_render.fb.w, g_render.fb.h,
          lx, ly, g_render.nav->walker.z, &wx, &wy) == 0) {
        if (!player_script_locked() && has_loot_or_chest_at(wx, wy)) {
          queue_game_act(PACT_LOOT_AT, wx, wy); return;
        }
        rvn_nav_plan_goal(g_render.nav, g_render.walkmap, wx, wy);
      }
    } else if (event->type == SDL_MOUSEBUTTONDOWN && event->button.button == SDL_BUTTON_RIGHT) {
      g_render.mouse_steer_active = 1;
      rvn_nav_clear_goal(g_render.nav);
    }
    if (g_render.mouse_steer_active) {
      g_render.mouse_steer_x = lx;
      g_render.mouse_steer_y = ly;
    }
    return;
  }
  if (x >= 0 && x < w && y >= 0 && y < h)
    rvn_app_runtime_handle_pointer(g_render.runtime, (int32_t)((int64_t)x * g_render.fb.w / w),
                                   (int32_t)((int64_t)y * g_render.fb.h / h), RVN_DEV_MOUSE, 1);
pointer_done:
  if (g_render.runtime && g_render.runtime->screen.should_quit)
    rvn_platform_request_quit();
}

static int same_vfs_path(const char *a, const char *b)
{
  for (;;) {
    unsigned char ac = (unsigned char)*a++;
    unsigned char bc = (unsigned char)*b++;
    if (ac == '\\')
      ac = '/';
    if (bc == '\\')
      bc = '/';
    if (ac >= 'A' && ac <= 'Z')
      ac += 'a' - 'A';
    if (bc >= 'A' && bc <= 'Z')
      bc += 'a' - 'A';
    if (ac != bc)
      return 0;
    if (ac == '\0')
      return 1;
  }
}

static void adopt_visible_done(struct rvn_sprite_cache *cache,
                               const struct rvn_vfs *vfs,
                               const struct rvn_world_view *view,
                               uint32_t vw, uint32_t vh,
                               const struct rvn_sprite_placement *items,
                               uint32_t item_count, uint32_t sprite_cap,
                               uint32_t *drawn_items,
                               struct prefetch_done *done,
                               uint32_t done_count, uint8_t *handled)
{
  for (uint32_t i = 0; i < done_count; i++)
    handled[i] = 0;

  struct rvn_sprite_cache_stats st;
  uint64_t cache_budget = 0;
  uint64_t evictions = 0;
  if (rvn_sprite_cache_stats(cache, &st) == 0) {
    cache_budget = st.budget_bytes;
    evictions = st.evictions;
  }

  uint32_t px_idx[RVN_PREFETCH_CAP];
  uint32_t px_count = 0;

  for (uint32_t i = 0; i < done_count; i++) {
    if (done[i].decoded.vfs == vfs &&
        done[i].decoded.vfs_mounts == vfs->mount_count &&
        done[i].decoded.err == RVN_SPRITE_OK &&
        done[i].decoded.sprite.rgba != NULL &&
        (uint64_t)done[i].decoded.sprite.w * done[i].decoded.sprite.h *
            (done[i].decoded.sprite.has_zbuf ? 6u : 4u) <= cache_budget)
      px_idx[px_count++] = i;
  }
  if (px_count == 0 || item_count == 0 || sprite_cap == 0 || !drawn_items)
    return;

  int32_t max_regx = INT32_MIN, max_regy = INT32_MIN;
  int64_t max_rx = INT64_MIN, max_by = INT64_MIN;
  for (uint32_t j = 0; j < px_count; j++) {
    const struct rvn_sprite *sp = &done[px_idx[j]].decoded.sprite;
    const int64_t rx = (int64_t)sp->w - sp->regx;
    const int64_t by = (int64_t)sp->h - sp->regy;
    if (sp->regx > max_regx)
      max_regx = sp->regx;
    if (sp->regy > max_regy)
      max_regy = sp->regy;
    if (rx > max_rx)
      max_rx = rx;
    if (by > max_by)
      max_by = by;
  }
  const int64_t pad = ((int64_t)2 << view->zoom_shift) - 2;
  const int64_t ew = (int64_t)max_regx + max_rx + pad;
  const int64_t eh = (int64_t)max_regy + max_by + pad;
  const uint32_t env_w =
      (ew > 0 && ew <= RVN_SCENE_MAX_SPRITE_DIM) ? (uint32_t)ew : RVN_SCENE_MAX_SPRITE_DIM;
  const int32_t env_regx =
      (ew > 0 && ew <= RVN_SCENE_MAX_SPRITE_DIM) ? max_regx : RVN_SPRITE_MAX_REG;
  const uint32_t env_h =
      (eh > 0 && eh <= RVN_SCENE_MAX_SPRITE_DIM) ? (uint32_t)eh : RVN_SCENE_MAX_SPRITE_DIM;
  const int32_t env_regy =
      (eh > 0 && eh <= RVN_SCENE_MAX_SPRITE_DIM) ? max_regy : RVN_SPRITE_MAX_REG;

  uint32_t unmatched = px_count;
  uint32_t drawn = 0;
  for (uint32_t i = 0; i < item_count && unmatched > 0 && drawn < sprite_cap; i++) {
    const struct rvn_sprite_placement *it = &items[i];
    if (!it->bound || !it->imagery || !*it->imagery)
      continue;
    struct rvn_sprite resident_sp;
    if (rvn_sprite_cache_peek(cache, vfs, it->imagery, &resident_sp)) {
      if (rvn_world_sprite_overlaps_view(view, vw, vh, it->x, it->y, it->z,
                                         resident_sp.w, resident_sp.h,
                                         resident_sp.regx, resident_sp.regy))
        drawn_items[drawn++] = i;
      continue;
    }
    if (!rvn_world_sprite_overlaps_view(view, vw, vh, it->x, it->y, it->z,
                                        env_w, env_h, env_regx, env_regy))
      continue;
    for (uint32_t j = 0; j < px_count; j++) {
      const uint32_t k = px_idx[j];
      if (handled[k])
        continue;
      const struct rvn_sprite *sp = &done[k].decoded.sprite;
      if (((done[k].bound && it->bound == done[k].bound) ||
           same_vfs_path(it->imagery, done[k].path)) &&
          rvn_world_sprite_overlaps_view(view, vw, vh, it->x, it->y, it->z,
                                         sp->w, sp->h, sp->regx, sp->regy)) {
        handled[k] = 1;
        unmatched--;
        /* rvn_sprite_cache_adopt() enforces prepare_frame() reservations so
         * unreserved decodes from earlier views cannot evict higher-priority
         * unpinned residents. Compact drawn_items whenever an adoption that
         * fits its reservation evicts an unpinned entry. */
        rvn_sprite_cache_adopt(cache, vfs, done[k].path, done[k].bound,
                               &done[k].decoded);
        if (rvn_sprite_cache_stats(cache, &st) == 0 && st.evictions != evictions) {
          evictions = st.evictions;
          uint32_t kept = 0;
          for (uint32_t m = 0; m < drawn; m++) {
            if (rvn_sprite_cache_peek(cache, vfs, items[drawn_items[m]].imagery, NULL))
              drawn_items[kept++] = drawn_items[m];
          }
          drawn = kept;
        }
        if (rvn_sprite_cache_peek(cache, vfs, done[k].path, NULL))
          drawn_items[drawn++] = i;
        break;
      }
    }
  }
}

static int path_in_loader_inflight(const struct sprite_loader *l, const char *path)
{
  return same_vfs_path(path, l->inflight_path[0]) ||
         same_vfs_path(path, l->inflight_path[1]);
}

static int path_in_loader_done(const struct sprite_loader *l, const char *path)
{
  for (uint32_t i = 0; i < l->done_count; i++)
    if (same_vfs_path(path, l->done[i].path))
      return 1;
  return 0;
}

static int path_in_loader_pending(const struct sprite_loader *l, const char *path)
{
  for (uint32_t i = 0; i < l->pending_count; i++)
    if (same_vfs_path(path, l->pending[i].path))
      return 1;
  return 0;
}

static const struct rvn_sprite_prefetch_req *find_req_for_path(
    const struct rvn_sprite_prefetch_req *reqs, uint32_t req_count, const char *path)
{
  for (uint32_t i = 0; i < req_count; i++)
    if (same_vfs_path(path, reqs[i].path))
      return &reqs[i];
  return NULL;
}

static size_t loader_stat_raw_bytes(const struct rvn_vfs *vfs, const char *path)
{
  char base_path[RVN_SPRITE_PATH_MAX];
  struct rvn_vfs_entry_info st;

  if (rvn_sprite_vfs_base_path(vfs, path, base_path) != 0 ||
      rvn_vfs_stat(vfs, base_path, &st) != RVN_VFS_OK)
    return RVN_CGSR_MAX_BYTES;
  if (st.size == 0)
    return 1u;
  return st.size <= RVN_CGSR_MAX_BYTES ? (size_t)st.size : RVN_CGSR_MAX_BYTES;
}

static size_t loader_job_peak_bytes(const struct prefetch_job *job)
{
  const size_t raw_cap = job->raw_bytes;
  const size_t px_need = job->want_pixels ? job->pixel_bytes : 0;
  /* Phase 1 (read_cgsr -> rvn_cgsr_parse): VFS buffer + c.raw + parser tables.
   * Phase 2 (decode_rgba_into): RGBA/Z output + c.raw + parser tables. */
  const size_t parse_peak = 2u * raw_cap + RVN_MAIN_CGSR_META_BYTES +
                            RVN_MAIN_CGSR_PARSE_SCRATCH_BYTES;
  const size_t decode_peak = px_need + raw_cap + RVN_MAIN_CGSR_META_BYTES;
  return parse_peak > decode_peak ? parse_peak : decode_peak;
}

static int sprite_loader_worker(void *ud)
{
  struct sprite_loader_arg *arg = ud;
  struct sprite_loader *l = arg->loader;
  const uint32_t wid = arg->id;

  for (;;) {
    struct rvn_sprite_decoded decoded;
    size_t need = 0;

    rvn_mutex_lock(l->mu);
    while (!l->stop) {
      if (l->pending_count > 0 && l->done_count < RVN_PREFETCH_CAP) {
        if (!l->pending[0].stat_done) {
          char stat_path[RVN_SPRITE_PATH_MAX];
          memcpy(stat_path, l->pending[0].path, sizeof stat_path);
          rvn_mutex_unlock(l->mu);
          const size_t raw_cap = loader_stat_raw_bytes(l->vfs, stat_path);
          rvn_mutex_lock(l->mu);
          if (l->stop)
            break;
          for (uint32_t i = 0; i < l->pending_count; i++) {
            if (!l->pending[i].stat_done && same_vfs_path(l->pending[i].path, stat_path)) {
              l->pending[i].raw_bytes = raw_cap;
              l->pending[i].stat_done = 1;
            }
          }
          rvn_cond_broadcast(l->cv);
          continue;
        }
        need = loader_job_peak_bytes(&l->pending[0]);
        const size_t live = loader_live_bytes(l);
        if (need <= l->staging_budget && live <= l->staging_budget &&
            need <= l->staging_budget - live)
          break;
      }
      rvn_cond_wait(l->cv, l->mu);
    }
    if (l->stop) {
      rvn_mutex_unlock(l->mu);
      return 0;
    }
    const struct prefetch_job job = l->pending[0];
    --l->pending_count;
    memmove(l->pending, l->pending + 1, l->pending_count * sizeof l->pending[0]);
    memcpy(l->inflight_path[wid], job.path, sizeof job.path);
    l->inflight_bytes += need;
    rvn_mutex_unlock(l->mu);

    rvn_sprite_decode_vfs(l->vfs, job.path,
                          job.want_pixels ? job.pixel_bytes : l->max_sprite_bytes,
                          job.want_pixels, &decoded);
    if (job.want_pixels && decoded.err == RVN_SPRITE_ERR_BUDGET &&
        job.pixel_bytes < l->max_sprite_bytes) {
      /* Re-probe bounds only if a newer mount grew the queued reservation. */
      rvn_sprite_decoded_free(&decoded);
      rvn_sprite_decode_vfs(l->vfs, job.path, l->max_sprite_bytes, 0, &decoded);
    }

    rvn_mutex_lock(l->mu);
    const size_t px_bytes = decoded.sprite.rgba ? decoded.bytes : 0;
    l->inflight_bytes -= need;
    l->inflight_path[wid][0] = '\0';
    const size_t live = loader_live_bytes(l);
    if (!l->stop && l->done_count < RVN_PREFETCH_CAP && live <= l->staging_budget &&
        px_bytes <= l->staging_budget - live) {
      struct prefetch_done *done = &l->done[l->done_count++];
      memcpy(done->path, job.path, sizeof done->path);
      done->bound = job.bound;
      done->decoded = decoded;
      done->lookahead = job.lookahead;
      l->done_bytes += px_bytes;
    } else {
      rvn_sprite_decoded_free(&decoded);
    }
    rvn_cond_broadcast(l->cv);
    rvn_mutex_unlock(l->mu);
  }
}

static void sprite_loader_stop(struct sprite_loader *l)
{
  if (l->mu) {
    rvn_mutex_lock(l->mu);
    l->stop = 1;
    rvn_cond_broadcast(l->cv);
    rvn_mutex_unlock(l->mu);
  }
  rvn_thread_join(l->threads[0]);
  rvn_thread_join(l->threads[1]);
  for (uint32_t i = 0; i < l->done_count; i++)
    rvn_sprite_decoded_free(&l->done[i].decoded);
  rvn_cond_destroy(l->cv);
  rvn_mutex_destroy(l->mu);
  memset(l, 0, sizeof *l);
}

static void free_entity_script_arrays(void)
{
  free(g_render.entity_placement_idx);
  free(g_render.placement_to_entity);
  free(g_render.placement_to_npc);
  free(g_render.entity_script_state);
  free(g_render.entity_loot_hidden);
  free(g_render.entity_script_locked);
  free(g_render.entity_orig_imagery);
  free(g_render.entity_orig_bound);
  g_render.entity_placement_idx = NULL;
  g_render.placement_to_entity = NULL;
  g_render.placement_to_npc = NULL;
  g_render.placement_to_entity_cap = 0;
  g_render.entity_script_state = NULL;
  g_render.entity_loot_hidden = NULL;
  g_render.entity_script_locked = NULL;
  g_render.entity_orig_imagery = NULL;
  g_render.entity_orig_bound = NULL;
  g_render.entity_state_count = 0;
  for (uint32_t i = 0; i < g_render.boss_sys.boss_count && i < RVN_BOSS_MAX_ACTIVE; i++) {
    const struct rvn_boss_state *b = &g_render.boss_sys.bosses[i];
    if (!b->active)
      continue;
    if (b->type == RVN_BOSS_BAEZ && b->finisher_phase == 2u && !b->wake_pending) {
      if (g_render.combatants && g_render.combatant_count > 0)
        g_render.combatants[0].boss_flags &= ~RVN_CF_INVULNERABLE;
      if (g_render.runtime && g_render.runtime->saved_roster &&
          g_render.runtime->saved_roster_count > 0)
        g_render.runtime->saved_roster[0].boss_flags &= ~RVN_CF_INVULNERABLE;
      g_render.script_hero_anim_ticks = 0;
      g_render.script_hero_anim[0] = '\0';
    } else if (b->type == RVN_BOSS_YHAGORO) {
      if (g_render.combatants && g_render.combatant_count > 0 &&
          g_render.combatants[0].boss_type == RVN_BOSS_NONE)
        g_render.combatants[0].boss_flags &= ~RVN_CF_BOSS;
      if (g_render.runtime && g_render.runtime->saved_roster &&
          g_render.runtime->saved_roster_count > 0 &&
          g_render.runtime->saved_roster[0].boss_type == RVN_BOSS_NONE)
        g_render.runtime->saved_roster[0].boss_flags &= ~RVN_CF_BOSS;
    }
  }
  memset(&g_render.boss_sys, 0, sizeof g_render.boss_sys);
}

static int persist_arena_stash_state(struct rvn_campaign *camp, uint8_t stashed_on,
                                     uint16_t saved_mask, int32_t saved_damage,
                                     const struct rvn_item_stack items[4],
                                     const uint8_t slots[4], uint8_t count)
{
  if (!camp)
    return -1;
  static const char *const keys[] = {
    "__rvn_ar_wm", "__rvn_ar_wd", "__rvn_ar_n",
    "__rvn_ar_s0", "__rvn_ar_t0", "__rvn_ar_c0",
    "__rvn_ar_s1", "__rvn_ar_t1", "__rvn_ar_c1",
    "__rvn_ar_s2", "__rvn_ar_t2", "__rvn_ar_c2",
    "__rvn_ar_s3", "__rvn_ar_t3", "__rvn_ar_c3",
    "__rvn_ar_on"
  };
  enum { key_count = sizeof keys / sizeof keys[0] };
  int32_t values[key_count] = {0};
  if (stashed_on) {
    values[0] = saved_mask;
    values[1] = saved_damage;
    values[2] = count;
    for (size_t k = 0; k < 4u && k < count; ++k) {
      values[3u + 3u * k] = slots[k];
      values[4u + 3u * k] = (int32_t)items[k].type_id;
      values[5u + 3u * k] = (int32_t)items[k].count;
    }
    values[key_count - 1] = (int32_t)stashed_on;
  }

  struct rvn_script_vm *vm = &camp->vm;
  const size_t prev_var_count = vm->var_count;
  int32_t prev_values[key_count];
  int existed[key_count];
  for (size_t k = 0; k < key_count; ++k)
    existed[k] = rvn_script_vm_get_var(vm, keys[k], &prev_values[k]);
  for (size_t k = 0; k < key_count; ++k) {
    if (rvn_script_vm_set_var(vm, keys[k], values[k]) == RVN_SCRIPT_OK)
      continue;
    /* The VM appends new keys and updates existing keys in place. */
    vm->var_count = prev_var_count;
    for (size_t j = 0; j < key_count; ++j)
      if (existed[j])
        (void)rvn_script_vm_set_var(vm, keys[j], prev_values[j]);
    return -1;
  }
  return 0;
}

static int persist_arena_stash_to_vm(struct rvn_campaign *camp)
{
  return persist_arena_stash_state(camp, g_render.arena_weapons_stashed, g_render.arena_saved_weapon_mask, g_render.arena_saved_weapon_damage, g_render.arena_stashed_items, g_render.arena_stashed_slots, g_render.arena_stashed_count);
}

static void clear_arena_stash_runtime(void)
{
  g_render.arena_weapons_stashed = 0u;
  g_render.arena_saved_weapon_mask = 0u;
  g_render.arena_saved_weapon_damage = 0;
  g_render.arena_stashed_count = 0u;
  memset(g_render.arena_stashed_items, 0, sizeof g_render.arena_stashed_items);
  memset(g_render.arena_stashed_slots, 0, sizeof g_render.arena_stashed_slots);
}

static void load_arena_stash_from_vm(struct rvn_campaign *camp)
{
  clear_arena_stash_runtime();
  int32_t active;
  if (!camp || !rvn_script_vm_get_var(&camp->vm, "__rvn_ar_on", &active) || active == 0)
    return;

  int32_t mask = 0, count = 0;
  (void)rvn_script_vm_get_var(&camp->vm, "__rvn_ar_wm", &mask);
  (void)rvn_script_vm_get_var(&camp->vm, "__rvn_ar_wd", &g_render.arena_saved_weapon_damage);
  (void)rvn_script_vm_get_var(&camp->vm, "__rvn_ar_n", &count);
  g_render.arena_saved_weapon_mask = (uint16_t)mask;
  count = clamp_camera(count, 0, (int32_t)sizeof g_render.arena_stashed_slots);
  for (unsigned k = 0; k < (unsigned)count; ++k) {
    int32_t slot, type_id, item_count;
    char key[RVN_SCRIPT_NAME_CAP];
    snprintf(key, sizeof key, "__rvn_ar_s%u", k);
    if (!rvn_script_vm_get_var(&camp->vm, key, &slot) || slot < 0 || slot >= RVN_EQ_SLOTS)
      continue;
    snprintf(key, sizeof key, "__rvn_ar_t%u", k);
    if (!rvn_script_vm_get_var(&camp->vm, key, &type_id))
      continue;
    snprintf(key, sizeof key, "__rvn_ar_c%u", k);
    if (!rvn_script_vm_get_var(&camp->vm, key, &item_count) || item_count <= 0)
      continue;
    const uint8_t out = g_render.arena_stashed_count++;
    g_render.arena_stashed_slots[out] = (uint8_t)slot;
    g_render.arena_stashed_items[out] = (struct rvn_item_stack){
      .type_id = (uint32_t)type_id, .count = (uint32_t)item_count
    };
  }
  g_render.arena_weapons_stashed = (active == 2) ? 2u : 1u;
  if (g_render.arena_weapons_stashed == 1u && g_render.combatants && g_render.combatant_count > 0) {
    g_render.combatants[0].weapon_mask = RVN_WM_HAND;
    g_render.combatants[0].weapon_damage = 12;
    sync_hero_gear_visuals();
  }
}

static void restore_arena_weapons(void)
{
  if (!g_render.arena_weapons_stashed)
    return;
  const int was_disarmed = (g_render.arena_weapons_stashed == 1u);
  struct rvn_campaign *camp = g_render.runtime ? g_render.runtime->campaign : NULL;
  if (!camp && g_render.arena_stashed_count)
    return;
  struct rvn_inventory next_inv;
  struct rvn_item_stack rem_items[4] = {0};
  uint8_t rem_slots[4] = {0};
  uint8_t rem_count = 0u;
  if (camp) {
    next_inv = camp->inv;
    for (size_t k = 0; k < g_render.arena_stashed_count; ++k) {
      const uint8_t slot = g_render.arena_stashed_slots[k];
      const struct rvn_item_stack item = g_render.arena_stashed_items[k];
      if (!next_inv.equipped_valid[slot]) {
        next_inv.equipped[slot] = item;
        next_inv.equipped_valid[slot] = true;
      } else if (rvn_inv_add(&next_inv, &camp->items, item.type_id, item.count) != 0) {
        rem_items[rem_count] = item;
        rem_slots[rem_count++] = slot;
      }
    }
  }
  const uint8_t next_on = rem_count ? 2u : 0u;
  if (camp) {
    if (persist_arena_stash_state(camp, next_on, g_render.arena_saved_weapon_mask,
                                  g_render.arena_saved_weapon_damage, rem_items,
                                  rem_slots, rem_count) != 0) {
      rvn_log(RVN_LOG_WARN, "arena", "could not persist arena stash during weapon restoration");
      return;
    }
    camp->inv = next_inv;
  }
  uint16_t restored_mask = g_render.arena_saved_weapon_mask;
  int32_t restored_damage = g_render.arena_saved_weapon_damage;
  if (g_render.combatants && g_render.combatant_count > 0) {
    struct rvn_combatant *hero = &g_render.combatants[0];
    if (was_disarmed && camp) {
      if (g_render.arena_stashed_count)
        hero->weapon_damage = script_clamp_i32((int64_t)restored_damage + camp->inv.applied_weapon_damage);
      rvn_inv_sync_equipment(&camp->inv, &camp->items, hero);
    } else if (camp) {
      rvn_inv_sync_equipment(&camp->inv, &camp->items, hero);
    }
    if (was_disarmed && g_render.arena_stashed_count && camp) {
      restored_mask = hero->weapon_mask;
      restored_damage = hero->weapon_damage;
    } else if (was_disarmed) {
      hero->weapon_mask |= restored_mask;
      if (hero->weapon_damage < restored_damage)
        hero->weapon_damage = restored_damage;
    }
  }
  if (was_disarmed && g_render.runtime && g_render.runtime->saved_roster &&
      g_render.runtime->saved_roster_count > 0) {
    g_render.runtime->saved_roster[0].weapon_mask |= restored_mask;
    if (g_render.runtime->saved_roster[0].weapon_damage < restored_damage)
      g_render.runtime->saved_roster[0].weapon_damage = restored_damage;
  }
  if (next_on) {
    g_render.arena_weapons_stashed = next_on;
    g_render.arena_stashed_count = rem_count;
    memcpy(g_render.arena_stashed_items, rem_items, sizeof rem_items);
    memcpy(g_render.arena_stashed_slots, rem_slots, sizeof rem_slots);
  } else {
    clear_arena_stash_runtime();
  }
  if (camp)
    sync_hero_gear_visuals();
  if (next_on) {
    hud_set_toast("Make room in your bag for stashed weapons");
    rvn_log(RVN_LOG_WARN, "arena", "%u stashed weapon stacks could not be restored",
            (unsigned)rem_count);
  }
}

static void free_spatial_grid(void)
{
  free(g_render.sector_cells);
  free(g_render.sector_items);
  free(g_render.placement_sector_pos);
  free(g_render.visible_indices);
  free(g_render.visible_placements);
  free(g_render.placement_sort_order);
  free(g_render.placement_sort_tmp);
  g_render.sector_cells = NULL;
  g_render.sector_items = NULL;
  g_render.placement_sector_pos = NULL;
  g_render.visible_indices = NULL;
  g_render.visible_placements = NULL;
  g_render.placement_sort_order = NULL;
  g_render.placement_sort_tmp = NULL;
  g_render.placement_sort_order_cap = g_render.placement_sort_tmp_cap = 0;
  g_render.sector_cell_count = 0;
  g_render.visible_count = 0;
}

static void release_imagery_state(void)
{
  g_render.mouse_in_window = g_render.drag_pending = g_render.drag_active = 0u;
  g_render.pending_act_count = 0u;
  free(g_render.ground_loot);
  g_render.ground_loot = NULL;
  g_render.ground_loot_count = g_render.ground_loot_cap = 0;
  free(g_render.chests);
  g_render.chests = NULL;
  g_render.chest_count = g_render.chest_cap = 0;
  g_render.hud_tab = g_render.hud_stat_page = g_render.hud_selected_orb = g_render.hud_talisman_len = 0;
  g_render.hud_bag_scroll = g_render.hud_spell_scroll = g_render.hud_scroll_idx = 0;
  memset(g_render.hud_talisman_buf, 0, sizeof g_render.hud_talisman_buf);
  memset(g_render.arrows, 0, sizeof g_render.arrows);
  memset(g_render.blood_decals, 0, sizeof g_render.blood_decals);
  g_render.blood_decal_cursor = 0u;
  g_render.attack_buf_button = 1u;
  g_render.death_overlay_active = g_render.death_respawn_valid = 0u;
  g_render.death_delay_ticks = 0u;
  g_render.death_focus = 0;
  g_render.prev_player_dead = 0u;
  g_render.prev_player_hp = 0;
  g_render.prev_player_combat_state = 0u;
  restore_arena_weapons();
  free_entity_script_arrays();
  g_render.break_table_bound = (struct rvn_sprite_bound){0};
  clear_mouse_steer();
  memset(g_render.hero_target_yaw, 0, sizeof g_render.hero_target_yaw);
  memset(g_render.hero_yaw_init, 0, sizeof g_render.hero_yaw_init);
  free(g_render.prefetch_placements);
  g_render.prefetch_placements = NULL;
  g_render.prefetch_count = 0;
  memset(g_render.hero_frames, 0, sizeof g_render.hero_frames);
  for (uint32_t s = 0; s < RVN_ENDLESS_MAX_SEATS; s++) {
    rvn_actor3d_slot_free(&g_render.hero_slots[s]);
    g_render.hero_is_actor3d[s] = 0;
  }
  rvn_actor3d_cache_destroy(g_render.actor3d);
  g_render.actor3d = NULL;
  rvn_vfx_destroy(g_render.vfx);
  g_render.vfx = NULL;
  free(g_render.vfx_flame_frames);
  g_render.vfx_flame_frames = NULL;
  free(g_render.frame_sprites);
  g_render.frame_sprites = NULL;
  free(g_render.frame_markers);
  g_render.frame_markers = NULL;
  free(g_render.adopt_drawn_items);
  g_render.adopt_drawn_items = NULL;
  free_spatial_grid();
  free(g_render.roof_entities);
  g_render.roof_entities = NULL;
  g_render.roof_entity_count = 0;
  free(g_render.placements);
  g_render.placements = NULL;
  g_render.placement_count = 0;
  g_render.coop_seat_count = 0;
  g_render.spawn_placement_idx = 0;
  g_render.spawn_bound = (struct rvn_sprite_bound){0};
  g_render.spawn_imagery_base[0] = '\0';
  g_render.spawn_combat_bound = (struct rvn_sprite_bound){0};
  g_render.spawn_combat_key[0] = '\0';
  g_render.elev_bound = (struct rvn_sprite_bound){0};
  free(g_render.elev_tint_rgba);
  g_render.elev_tint_rgba = NULL;
  g_render.elev_tint_w = 0;
  g_render.elev_tint_h = 0;
  g_render.script_doc_idx = -1;
  g_render.script_active_trig = 0;
  g_render.script_last_cube_valid = 0;
  g_render.script_last_activate_valid = 0u;
  g_render.script_last_activate_entity = -1;
  g_render.script_control_locked = 0;
  g_render.script_hero_invisible = 0;
  g_render.script_hero_walk = 0;
  g_render.script_walk_timeout = 0;
  g_render.script_hero_anim[0] = '\0';
  g_render.script_hero_anim_ticks = 0;
  g_render.script_cam_override = 0;
  g_render.script_ev_head = g_render.script_ev_tail = 0;
  g_render.script_say_ticks = 0;
  g_render.script_say_is_player = 0u;
  g_render.script_say_fade = 0u;
  g_render.script_say_blocking = 0u;
  if (g_render.runtime) rvn_app_runtime_stop_speech(g_render.runtime);
  g_render.script_speaker[0] = '\0';
  g_render.script_speaker_model[0] = '\0';
  g_render.script_say_text[0] = '\0';
  g_render.script_advance_req = 0;
  g_render.script_choose_req = 0;
  g_render.script_choice_focus = 0;
  memset(&g_render.shop, 0, sizeof g_render.shop);
  g_render.last_area_name[0] = '\0';
  g_render.prev_area_name[0] = '\0';
  for (uint32_t i = 1; i < g_render.combatant_count; i++) {
    struct npc_render_slot *npc = &g_render.npcs[i - 1];
    rvn_actor3d_slot_free(&npc->actor_slot);
    *npc = (struct npc_render_slot){.cooldown = npc->cooldown};
  }
  free(g_render.type_bounds);
  g_render.type_bounds = NULL;
  rvn_sprite_cache_destroy(g_render.sprite_cache);
  g_render.sprite_cache = NULL;
  if (g_render.imagery_vfs) {
    rvn_vfs_destroy(g_render.imagery_vfs);
    free(g_render.imagery_vfs);
    g_render.imagery_vfs = NULL;
  }
}

/* The 22 MiB cache and 42 MiB staging/decode split fits within the 64 MiB
 * ceiling while source VFS buffers, CGSR parser allocations, and queued RGBA/Z
 * pixels are live. Lower-priority residents are
 * evicted atomically in rvn_sprite_cache_adopt() only after a higher-priority
 * decode succeeds.
 */
static int sprite_loader_start(struct sprite_loader *l, const struct rvn_vfs *vfs,
                               size_t max_sprite_bytes, size_t staging_budget)
{
  l->vfs = vfs;
  l->max_sprite_bytes = max_sprite_bytes;
  l->staging_budget = staging_budget;
  l->mu = rvn_mutex_create();
  if (l->mu) {
    l->cv = rvn_cond_create();
    if (l->cv) {
      for (uint32_t i = 0; i < 2u; i++) {
        l->args[i] = (struct sprite_loader_arg){ l, i };
        l->threads[i] = rvn_thread_create(sprite_loader_worker, "rvn_sprite_io", &l->args[i]);
      }
    }
  }
  if (l->threads[0] || l->threads[1])
    return 0;
  sprite_loader_stop(l);
  return -1;
}

static int64_t floor_div_1024(int64_t v)
{
  return v / 1024 - (v % 1024 < 0);
}

static int64_t sector_floor_div_pow2(int64_t val, int shift)
{
  return shift == 0 ? val :
      (val < 0 ? -((-(val + 1)) / ((int64_t)1 << shift)) - 1 :
                 val / ((int64_t)1 << shift));
}

static int compare_placement_indices(const void *a, const void *b)
{
  const uint32_t lhs = *(const uint32_t *)a;
  const uint32_t rhs = *(const uint32_t *)b;
  return (lhs > rhs) - (lhs < rhs);
}

static void append_visible_actor(uint32_t idx, uint32_t static_count)
{
  if (idx >= g_render.placement_count || g_render.visible_count >= g_render.placement_count ||
      g_render.placement_sector_pos[idx] != UINT32_MAX)
    return;
  for (uint32_t i = static_count; i < g_render.visible_count; i++)
    if (g_render.visible_indices[i] == idx)
      return;
  g_render.visible_indices[g_render.visible_count++] = idx;
}

static void gather_visible_placements(const struct rvn_world_view *view)
{
  const int32_t shift = view->zoom_shift < 0 ? 0 :
      (view->zoom_shift > 8 ? 8 : view->zoom_shift);
  const int64_t half_w = (int64_t)(g_render.fb.w / 2u);
  const int64_t half_h = (int64_t)(g_render.fb.h / 2u);
  /* Project the cell's anchor bounds, including elevation, then apply
   * directional sprite padding at the current zoom. */
  uint32_t count = 0;
  for (uint32_t c = 0; c < g_render.sector_cell_count; c++) {
    const struct sector_cell *cell = &g_render.sector_cells[c];
    const int64_t dx0 = (int64_t)cell->min_x - view->cam_x;
    const int64_t dx1 = (int64_t)cell->max_x - view->cam_x;
    const int64_t dy0 = (int64_t)cell->min_y - view->cam_y;
    const int64_t dy1 = (int64_t)cell->max_y - view->cam_y;
    const int64_t sx_min = half_w + sector_floor_div_pow2(dx0 - dy1, shift);
    const int64_t sx_max = half_w + sector_floor_div_pow2(dx1 - dy0, shift);
    const int64_t sy_min = half_h + sector_floor_div_pow2(
        sector_floor_div_pow2(dx0 + dy0, 1) - ((int64_t)cell->max_z - view->cam_z), shift);
    const int64_t sy_max = half_h + sector_floor_div_pow2(
        sector_floor_div_pow2(dx1 + dy1, 1) - ((int64_t)cell->min_z - view->cam_z), shift);
    const int64_t pad_l = ((int64_t)cell->pad_l >> shift) + 2;
    const int64_t pad_r = ((int64_t)cell->pad_r >> shift) + 2;
    const int64_t pad_u = ((int64_t)cell->pad_u >> shift) + 2;
    const int64_t pad_d = ((int64_t)cell->pad_d >> shift) + 2;
    if (sx_max + pad_r <= 0 || sx_min - pad_l >= (int64_t)g_render.fb.w ||
        sy_max + pad_d <= 0 || sy_min - pad_u >= (int64_t)g_render.fb.h)
      continue;
    for (uint32_t i = 0; i < cell->count && count < g_render.placement_count; i++)
      g_render.visible_indices[count++] = g_render.sector_items[cell->start + i];
  }
  g_render.visible_count = count;
  if (g_render.have_spawn)
    append_visible_actor(g_render.spawn_placement_idx, count);
  for (uint32_t s = 1; s < g_render.coop_seat_count; s++)
    append_visible_actor(g_render.coop_placement_idx[s], count);
  for (uint32_t n = 1; n < g_render.combatant_count; n++)
    append_visible_actor(g_render.npcs[n - 1].placement_idx, count);

  qsort(g_render.visible_indices, g_render.visible_count,
        sizeof *g_render.visible_indices, compare_placement_indices);
  for (uint32_t i = 0; i < g_render.visible_count; i++)
    g_render.visible_placements[i] = g_render.placements[g_render.visible_indices[i]];
}

/* Reserve pending frames alongside visible residents; never render these
 * extra placements. Cache adoption remains subject to prepare_frame(). */
static void prepare_actor_prefetch(const struct rvn_sprite_placement *base, uint32_t base_count)
{
  g_render.prefetch_count = base_count;
  memcpy(g_render.prefetch_placements, base, base_count * sizeof *base);
  for (uint32_t i = 0; i < g_render.coop_seat_count +
                                    g_render.combatant_count; i++) {
    struct actor_frames *f;
    uint32_t idx;
    if (i < g_render.coop_seat_count) {
      f = &g_render.hero_frames[i];
      idx = i == 0 ? g_render.spawn_placement_idx : g_render.coop_placement_idx[i];
    } else {
      const uint32_t n = i - g_render.coop_seat_count;
      if (n == 0) continue;
      f = &g_render.npcs[n - 1].frames;
      idx = g_render.npcs[n - 1].placement_idx;
    }
    if (!f->pending_key[0] || idx >= g_render.placement_count) continue;
    struct rvn_sprite_placement *p =
        &g_render.prefetch_placements[g_render.prefetch_count++];
    *p = g_render.placements[idx];
    p->imagery = f->pending_key;
    p->bound = &f->pending_bound;
  }
}

static void validate_actor_done(struct prefetch_done *done, struct actor_frames *f)
{
  if ((done->bound == &f->last_good_bound &&
       !same_vfs_path(done->path, f->last_good_key)) ||
      (done->bound == &f->pending_bound &&
       !same_vfs_path(done->path, f->pending_key)))
    done->bound = NULL;
}

static void attach_ambient_lighting(struct rvn_world_view *view, int32_t level,
                                    const struct rvn_catalog_area *area)
{
  view->bg_effect_id = ((area && ascii_ieq(area->bg_effect, "labback")) ||
                         (level >= 51 && level <= 58)) ? 1u : 0u;
  const int outdoor = level == 0 || level == 5;
  view->gain_cap_x100 = 300u;
  view->diffuse_floor_pct = 24u;
  view->display_gamma_x100 = outdoor ? 112u : 138u;
  view->ambient_enable = 1;
  view->ambient_r = 48;
  view->ambient_g = 48;
  view->ambient_b = 62;
  if (outdoor) {
    if (area && area->amb_g > (int)area->amb_r + 12 &&
        area->amb_g > (int)area->amb_b + 12) {
      view->ambient_r = 40;
      view->ambient_g = 62;
      view->ambient_b = 26;
    } else {
      view->ambient_r = 50;
      view->ambient_g = 58;
      view->ambient_b = 66;
    }
  } else if (level == 2 || level == 3 || level == 6) {
    view->ambient_r = 48;
    view->ambient_g = 38;
    view->ambient_b = 102;
  } else if (area) {
    /* Convert the VM ambient level to linear RGB gain. */
    const float strength = fminf(220.0f, fmaxf(56.0f, 44.0f + (float)area->amb_light * 5.0f));
    view->ambient_r = (uint8_t)(strength * area->amb_r / 255.0f);
    view->ambient_g = (uint8_t)(strength * area->amb_g / 255.0f);
    view->ambient_b = (uint8_t)(strength * area->amb_b / 255.0f);
  } else if (level >= 51 && level <= 58) {
    view->ambient_r = 84;
    view->ambient_g = 18;
    view->ambient_b = 20;
  } else if (level >= 41 && level <= 49) {
    view->ambient_r = 72;
    view->ambient_g = 54;
    view->ambient_b = 168;
  } else if (level == 1) {
    view->ambient_r = 32;
    view->ambient_g = 32;
    view->ambient_b = 36;
  } else if (level == 36) {
    view->ambient_r = 24;
    view->ambient_g = 18;
    view->ambient_b = 46;
  } else if (level >= 30 && level <= 39) {
    view->ambient_r = 50;
    view->ambient_g = 50;
    view->ambient_b = 72;
  }
  /* Pre-gamma outdoor sunlight tuned for silver-ivory Town stones and crisp greens. */
  view->sun_enable = (uint8_t)outdoor;
  view->sun_gain_x100 = 138u;
  view->sun_r = 216;
  view->sun_g = 240;
  view->sun_b = 252;
  view->sun_dx = 0.50f;
  view->sun_dy = -0.25f;
  view->sun_dz = 0.8291562f;
}

static void attach_game_lighting(struct rvn_world_view *view)
{
  const int32_t level = g_render.have_spawn ? g_render.nav->level : g_render.world_mut->level;
  const struct rvn_catalog_area *area = g_render.catalog ?
      rvn_catalog_find_area(g_render.catalog, level, view->cam_x, view->cam_y) : NULL;
  attach_ambient_lighting(view, level, area);
  view->light_count = 0;
  view->lights = g_render.nearest_lights;

  const uint32_t limit = RVN_SCENE_MAX_WORLD_LIGHTS;
  uint64_t nearest_distances[RVN_SCENE_MAX_WORLD_LIGHTS];
  const uint8_t shift =
      (view->zoom_shift >= 0 && view->zoom_shift <= 8) ? (uint8_t)view->zoom_shift : 0u;
  const int64_t zoom_scale = (int64_t)1 << shift;
  /* Max isometric |dx| or |dy| from screen center is bounded by ((fb.w/2 + fb.h) * zoom_scale) + dz allowance. */
  const int64_t view_margin =
      (((int64_t)g_render.fb.w / 2 + (int64_t)g_render.fb.h) * zoom_scale) + 512;
  for (uint32_t i = 0; i < g_render.world_light_count; i++) {
    const struct rvn_world_light *light = &g_render.world_lights[i];
    const int64_t dx = (int64_t)light->x - view->cam_x;
    const int64_t dy = (int64_t)light->y - view->cam_y;
    const int64_t reach = (int64_t)light->radius + view_margin;
    if (dx > reach || dx < -reach || dy > reach || dy < -reach)
      continue;
    const uint64_t d2 = world_distance_sq(light->x, light->y, light->z,
                                         view->cam_x, view->cam_y, view->cam_z);
    uint32_t at = 0;
    while (at < view->light_count && nearest_distances[at] <= d2)
      at++;
    if (at >= limit)
      continue;
    if (view->light_count < limit)
      view->light_count++;
    for (uint32_t k = view->light_count - 1u; k > at; k--) {
      g_render.nearest_lights[k] = g_render.nearest_lights[k - 1u];
      nearest_distances[k] = nearest_distances[k - 1u];
    }
    g_render.nearest_lights[at] = *light;
    nearest_distances[at] = d2;
  }
  for (uint32_t i = 0; i < view->light_count; i++) {
    struct rvn_world_light *light = &g_render.nearest_lights[i];
    if (light->r >= 180 && light->b <= 90) {
      const float phase = (float)((g_render.scene.frame + i * 7u) % 120u) *
          0.1047197551f;
      const float intensity = (float)light->intensity * (1.0f + 0.06f * sinf(phase));
      light->intensity = (uint8_t)fminf(255.0f, fmaxf(1.0f, intensity));
    }
  }
}

static int32_t interp_i32(int32_t a, int32_t b, float alpha)
{
  if (alpha >= 1.0f || a == b)
    return b;
  return clamp_camera(llroundf((float)a + (float)((int64_t)b - a) * alpha),
                      INT32_MIN, INT32_MAX);
}

static void push_actor3d_slot(struct rvn_actor3d_slot *slot, const char *model_path,
                              int32_t x, int32_t y, int32_t z, uint8_t class_id,
                              int alive, float alpha, uint32_t *sprite_count)
{
  if (*sprite_count >= RVN_SCENE_MAX_WORLD_SPRITES)
    return;
  if (rvn_actor3d_slot_render_at(g_render.actor3d, slot, model_path,
                                x, y, z, class_id, 0u, alpha,
                                &g_render.frame_sprites[*sprite_count])) {
    (*sprite_count)++;
    if (alive && *sprite_count < RVN_SCENE_MAX_WORLD_SPRITES) {
      if (!g_render.runtime || g_render.runtime->screen.opts.enhanced_gfx != 0u)
        rvn_actor3d_slot_shadow_sprite(g_render.actor3d, slot, x, y, z,
                                      &g_render.frame_sprites[*sprite_count]);
      else
        rvn_actor3d_shadow_sprite(g_render.actor3d, x, y, z,
                                  &g_render.frame_sprites[*sprite_count]);
      (*sprite_count)++;
    }
  }
}

static void append_actor3d_and_vfx(struct rvn_world_view *view,
                                   float alpha, uint32_t *sprite_count)
{
  const struct rvn_nav_actor *nav = g_render.nav;
  if (g_render.runtime && g_render.runtime->screen.opts.violence_level > 0u) {
    ensure_blood_decal_sprites();
    for (size_t i = 0; i < 32u && *sprite_count < RVN_SCENE_MAX_WORLD_SPRITES; i++) {
      const struct blood_decal *d = &g_render.blood_decals[i];
      if (!d->active) continue;
      g_render.frame_sprites[(*sprite_count)++] = (struct rvn_world_sprite){
        .x = d->x, .y = d->y, .z = d->z,
        .w = d->fatal ? 30u : 16u, .h = d->fatal ? 16u : 10u,
        .regx = d->fatal ? 15 : 8, .regy = d->fatal ? 8 : 5,
        .rgba = d->fatal ? blood_fatal_rgba : blood_small_rgba,
        .tint_r = 255u, .tint_g = 255u, .tint_b = 255u,
        .flags = RVN_SPRITE_FLAG_FLOOR | RVN_SPRITE_FLAG_ALPHA
      };
    }
  }
  if (g_render.have_spawn && g_render.actor3d) {
    if (g_render.hero_is_actor3d[0] && !g_render.script_hero_invisible) {
      const int alive = g_render.combatant_count == 0 ||
          (g_render.combatants[0].hp > 0 &&
           g_render.combatants[0].state != RVN_COMBAT_DEAD);
      push_actor3d_slot(&g_render.hero_slots[0], g_render.hero_bases[0],
                        interp_i32(g_render.hero_prev_x[0], nav->walker.x, alpha),
                        interp_i32(g_render.hero_prev_y[0], nav->walker.y, alpha),
                        interp_i32(g_render.hero_prev_z[0], nav->walker.z, alpha),
                        0x0fu, alive, alpha, sprite_count);
    }
    if (g_render.runtime && g_render.runtime->coop_active) {
      for (uint32_t s = 1; s < g_render.coop_seat_count && s < RVN_ENDLESS_MAX_SEATS; s++) {
        if (!g_render.hero_is_actor3d[s])
          continue;
        const struct rvn_coop_seat *cs = &g_render.runtime->coop.seats[s];
        const struct rvn_combatant *ac = &g_render.runtime->coop_combatants[s];
        if (!cs->active)
          continue;
        const int alive = ac->hp > 0 && ac->state != RVN_COMBAT_DEAD && cs->alive;
        push_actor3d_slot(&g_render.hero_slots[s], g_render.hero_bases[s],
                          interp_i32(g_render.hero_prev_x[s], cs->nav.walker.x, alpha),
                          interp_i32(g_render.hero_prev_y[s], cs->nav.walker.y, alpha),
                          interp_i32(g_render.hero_prev_z[s], cs->nav.walker.z, alpha),
                          0x0fu, alive, alpha, sprite_count);
      }
    }
    for (uint32_t i = 1; i < g_render.combatant_count; i++) {
      struct npc_render_slot *npc = &g_render.npcs[i - 1];
      const struct rvn_combatant *enemy = &g_render.combatants[i];
      if (!npc->is_actor3d)
        continue;
      if (npc->script_deleted || npc->script_invisible)
        continue;
      int32_t x = enemy->x, y = enemy->y, z = enemy->z;
      if (npc->prev_pos_valid) {
        x = interp_i32(npc->prev_x, x, alpha);
        y = interp_i32(npc->prev_y, y, alpha);
        z = interp_i32(npc->prev_z, z, alpha);
      }
      if (planar_distance_sq(view->cam_x, view->cam_y, x, y) > 900u * 900u)
        continue;
      if (!rvn_world_sprite_overlaps_view(view, g_render.fb.w, g_render.fb.h,
                                          x, y, z,
                                          256u, 256u, 128, 192))
        continue;
      const int alive = enemy->hp > 0 && enemy->state != RVN_COMBAT_DEAD;
      push_actor3d_slot(&npc->actor_slot, npc->imagery_base,
                        x, y, z, alive ? 0x05u : 0x00u, alive, alpha, sprite_count);
    }
  }
  if (g_render.vfx) {
    rvn_vfx_emit_sprites(g_render.vfx, view, g_render.fb.w, g_render.fb.h,
                         g_render.frame_sprites, sprite_count, RVN_SCENE_MAX_WORLD_SPRITES,
                         g_render.nearest_lights, &view->light_count,
                         RVN_SCENE_MAX_WORLD_LIGHTS);
  }
  if (g_render.vfx_flame_frames) {
    for (uint32_t i = 0; i < g_render.flame_fx_count &&
         *sprite_count < RVN_SCENE_MAX_WORLD_SPRITES; i++) {
      const struct flame_fx *fx = &g_render.flame_fx[i];
      if (world_distance_sq(fx->x, fx->y, fx->z, view->cam_x, view->cam_y,
                             view->cam_z) > 900u * 900u ||
          !rvn_world_sprite_overlaps_view(view, g_render.fb.w, g_render.fb.h,
                                           fx->x, fx->y, fx->z, 22u, 36u, 11, 32))
        continue;
      const uint32_t frame = (g_render.scene.frame / 3u + fx->phase) & 7u;
      g_render.frame_sprites[(*sprite_count)++] = (struct rvn_world_sprite){
        .x = fx->x, .y = fx->y, .z = fx->z,
        .w = 22u, .h = 36u, .regx = 11, .regy = 32,
        .rgba = g_render.vfx_flame_frames[frame], .flags = RVN_SPRITE_FLAG_ADDITIVE
      };
    }
  }
}

/* Use the composer's floor-rounded isometric projection, including zoom and
 * camera Z. Coordinates stay wide for negative/offscreen world placements. */
static int64_t cutaway_zoom(int64_t n, int shift)
{
  const int64_t scale = INT64_C(1) << shift;
  return n / scale - (n % scale < 0);
}

static void cutaway_project(const struct rvn_world_view *view,
                            int32_t x, int32_t y, int32_t z,
                            int64_t *sx, int64_t *sy)
{
  const int64_t dx = (int64_t)x - view->cam_x;
  const int64_t dy = (int64_t)y - view->cam_y;
  *sx = g_render.fb.w / 2u + cutaway_zoom(dx - dy, view->zoom_shift);
  *sy = g_render.fb.h / 2u + cutaway_zoom(
      floor_div2(dx + dy) - ((int64_t)z - view->cam_z), view->zoom_shift);
}

static uint32_t cutaway_roofs(const struct rvn_world_view *view, uint32_t count)
{
  if (!g_render.have_spawn || !g_render.nav)
    return count;
  const struct rvn_walker *player = &g_render.nav->walker;
  int64_t player_sx, player_sy;
  cutaway_project(view, player->x, player->y, player->z, &player_sx, &player_sy);
  for (uint32_t r = 0; r < g_render.roof_entity_count; r++) {
    const uint32_t p = g_render.entity_placement_idx[g_render.roof_entities[r]];
    const struct rvn_sprite_placement *placement = &g_render.placements[p];
    const char *path = placement->imagery;
    if (!path || (int64_t)placement->z < (int64_t)player->z + 36 ||
        llabs((int64_t)placement->x - player->x) > 640 ||
        llabs((int64_t)placement->y - player->y) > 640)
      continue;
    struct rvn_sprite roof;
    if (!rvn_sprite_cache_peek(g_render.sprite_cache, g_render.imagery_vfs, path, &roof))
      continue;
    int64_t sx, sy;
    cutaway_project(view, placement->x, placement->y, placement->z, &sx, &sy);
    const int64_t x0 = sx - cutaway_zoom(roof.regx, view->zoom_shift);
    const int64_t y0 = sy - cutaway_zoom(roof.regy, view->zoom_shift);
    const int64_t x1 = x0 + ((roof.w - 1u) >> view->zoom_shift) + 1;
    const int64_t y1 = y0 + ((roof.h - 1u) >> view->zoom_shift) + 1;
    if (x0 > player_sx + 28 || x1 <= player_sx - 28 ||
        y0 > player_sy + 8 || y1 <= player_sy - 68)
      continue;
    /* Match the assembled placement before overlays or actor/VFX appends.
     * A shared image at another world location must remain visible. */
    uint32_t kept = 0;
    for (uint32_t i = 0; i < count; i++) {
      const struct rvn_world_sprite *sp = &g_render.frame_sprites[i];
      if (sp->x == placement->x && sp->y == placement->y &&
          sp->z == placement->z && sp->rgba == roof.rgba)
        continue;
      g_render.frame_sprites[kept++] = *sp;
    }
    count = kept;
  }
  return count;
}

static enum rvn_cursor_kind detect_hover_cursor(void)
{
  if (!g_render.mouse_in_window || !g_render.runtime ||
      rvn_app_runtime_menu_blocks_gameplay(g_render.runtime) || g_render.runtime->movie_active_intro ||
      !g_render.world_active || !g_render.have_spawn || !g_render.nav ||
      g_render.mouse_fb_x < 0 || g_render.mouse_fb_y < 0 ||
      (int64_t)g_render.mouse_fb_x * 640 >= (int64_t)g_render.fb.w * 452 ||
      (int64_t)g_render.mouse_fb_y * 480 >= (int64_t)g_render.fb.h * 420)
    return RVN_CURSOR_DEFAULT;
  int32_t wx, wy;
  if (rvn_nav_screen_to_world(&g_render.scene.world, g_render.fb.w, g_render.fb.h,
      g_render.mouse_fb_x, g_render.mouse_fb_y, g_render.nav->walker.z, &wx, &wy) != 0)
    return RVN_CURSOR_DEFAULT;
  int friendly = 0;
  if (g_render.combatants && g_render.npcs)
    for (uint32_t i = 1; i < g_render.combatant_count; i++) {
      const struct rvn_combatant *c = &g_render.combatants[i];
      const struct npc_render_slot *n = &g_render.npcs[i - 1u];
      if (c->hp <= 0 || c->state == RVN_COMBAT_DEAD || n->script_deleted || n->script_invisible ||
          planar_distance_sq(wx, wy, c->x, c->y) > 44u * 44u) continue;
      if (!n->script_passive || n->script_aggressive) return RVN_CURSOR_ATTACK;
      friendly = 1;
    }
  if (friendly) return RVN_CURSOR_TALK;
  for (size_t i = 0; i < g_render.ground_loot_count; i++) {
    const struct ground_loot_slot *s = &g_render.ground_loot[i];
    if (s->active && is_world_loot_entity_visible(s->world_entity) && planar_distance_sq(wx, wy, s->x, s->y) <= 48u * 48u)
      return RVN_CURSOR_LOOT;
  }
  for (size_t i = 0; i < g_render.chest_count; i++) {
    const struct world_chest_slot *c = &g_render.chests[i];
    if (c->active && !c->opened && is_world_loot_entity_visible(c->world_entity) && planar_distance_sq(wx, wy, c->x, c->y) <= 48u * 48u)
      return RVN_CURSOR_LOOT;
  }
  if (g_render.catalog && g_render.catalog->exits)
    for (uint32_t i = 0; i < g_render.catalog->exit_count; i++) {
      const struct rvn_catalog_exit *e = &g_render.catalog->exits[i];
      if (e->level == g_render.nav->level && planar_distance_sq(wx, wy, e->x, e->y) <= 56u * 56u)
        return RVN_CURSOR_DOOR;
    }
  return RVN_CURSOR_DEFAULT;
}

static void on_present_interp(uint64_t tick_index, float alpha, void *ud)
{
  struct rvn_world_view *view = &g_render.scene.world;
  static struct rvn_sprite_prefetch_req reqs[RVN_PREFETCH_CAP];
  static uint64_t fps_t0 = 0;
  static uint32_t fps_frames = 0, fps_value = 0;
  uint32_t req_count = 0;
  uint32_t lookahead_start = RVN_PREFETCH_CAP;
  int enqueue_prefetch = 0;

  (void)ud;
  if (!g_render.pres || g_render.failed)
    return;
  if (!isfinite(alpha) || !g_render.interp_snap_valid || g_render.headless)
    alpha = 1.0f;
  else
    alpha = fminf(1.0f, fmaxf(0.0f, alpha));
  const int32_t saved_cam_x = view->cam_x, saved_cam_y = view->cam_y, saved_cam_z = view->cam_z;
  if (g_render.world_active && g_render.have_spawn && g_render.cam_smooth_init && alpha < 1.0f) {
    view->cam_x = clamp_camera(llroundf(g_render.cam_prev_fx +
        (g_render.cam_fx - g_render.cam_prev_fx) * alpha), INT32_MIN, INT32_MAX);
    view->cam_y = clamp_camera(llroundf(g_render.cam_prev_fy +
        (g_render.cam_fy - g_render.cam_prev_fy) * alpha), INT32_MIN, INT32_MAX);
    view->cam_z = clamp_camera(llroundf(g_render.cam_prev_fz +
        (g_render.cam_fz - g_render.cam_prev_fz) * alpha), INT32_MIN, INT32_MAX);
  }
  g_render.scene.frame = (uint32_t)(tick_index & 0xffffffffu);
  const int gameplay_hud_ready =
      g_render.world_active && g_render.have_spawn && g_render.have_hud_font &&
      g_render.combatant_count > 0 &&
      (!g_render.runtime ||
       (rvn_screen_is_gameplay_ctx(&g_render.runtime->screen) &&
        !rvn_app_runtime_menu_blocks_gameplay(g_render.runtime) &&
        !g_render.runtime->movie_active_intro));
  const int draw_retail_hud =
      gameplay_hud_ready && g_render.runtime &&
      rvn_hud_art_has_hud(g_render.runtime->hud_art);
  const uint32_t marker_cap = (g_render.sprite_cache && g_render.have_spawn) ?
      0u : RVN_SCENE_MAX_WORLD_MARKERS;
  view->clip_x0 = view->clip_y0 = 0;
  view->clip_x1 = view->clip_y1 = 0;
  if (draw_retail_hud && g_render.fb.w == 640u && g_render.fb.h == 480u) {
    view->clip_x1 = 468;
    view->clip_y1 = 432;
  }
  if (g_render.world_active) {
    attach_game_lighting(view);
    const int enhanced = !g_render.runtime || g_render.runtime->screen.opts.enhanced_gfx != 0u;
    if (enhanced) {
      const char *area = g_render.last_area_name;
      view->rim_pct = 28u;
      view->ao_pct = 26u;
      view->bloom_pct = 32u;
      view->fog_enable = 1u;
      if (ascii_contains(area, "lava") || ascii_contains(area, "volcano") ||
          ascii_contains(area, "inferno")) {
        view->fog_r = 52u;
        view->fog_g = 22u;
        view->fog_b = 14u;
        view->fog_density = 38u;
      } else if (ascii_contains(area, "cave") || ascii_contains(area, "crypt") ||
                 ascii_contains(area, "dungeon") || ascii_contains(area, "mine") ||
                 ascii_contains(area, "sewer") || ascii_contains(area, "tomb")) {
        view->fog_r = 18u;
        view->fog_g = 22u;
        view->fog_b = 30u;
        view->fog_density = 34u;
      } else {
        view->fog_r = 20u;
        view->fog_g = 26u;
        view->fog_b = 36u;
        view->fog_density = 22u;
      }
    } else {
      view->rim_pct = 0u;
      view->ao_pct = 0u;
      view->bloom_pct = 0u;
      view->fog_enable = 0u;
      view->fog_density = 0u;
    }
    view->markers = g_render.base_markers;
    view->marker_count = g_render.base_marker_count;
    view->sprites = NULL;
    view->sprite_count = 0;
    if (g_render.sprite_cache && g_render.placement_count > 0) {
      uint32_t sprite_count = 0;
      uint32_t marker_count = 0;
      int assemble_rc = -1;
      const struct rvn_sprite_placement *base = g_render.placements;
      uint32_t base_count = g_render.placement_count;
      if (g_render.sector_cells && g_render.visible_placements && g_render.placement_sector_pos) {
        gather_visible_placements(view);
        base = g_render.visible_placements;
        base_count = g_render.visible_count;
      }

      if (g_render.headless) {
        assemble_rc = rvn_sprite_assemble_frame(
            g_render.sprite_cache, g_render.imagery_vfs, view,
            g_render.fb.w, g_render.fb.h, base, base_count,
            g_render.frame_sprites, RVN_SCENE_MAX_WORLD_SPRITES, &sprite_count,
            g_render.frame_markers, marker_cap, &marker_count);
        prepare_actor_prefetch(base, base_count);
        for (uint32_t i = base_count; i < g_render.prefetch_count && i - base_count < 4u; i++) {
          struct rvn_sprite sp;
          (void)rvn_sprite_cache_get(g_render.sprite_cache, g_render.imagery_vfs,
                                     g_render.prefetch_placements[i].imagery, &sp);
        }
      } else if (g_render.loader.threads[0] || g_render.loader.threads[1]) {
        struct sprite_loader *l = &g_render.loader;
        static struct prefetch_done local_done[RVN_PREFETCH_CAP];

        prepare_actor_prefetch(base, base_count);

        rvn_mutex_lock(l->mu);
        const uint32_t done_count = l->done_count;
        const size_t drained_bytes = l->done_bytes;
        memcpy(local_done, l->done, done_count * sizeof local_done[0]);
        l->done_count = 0;
        l->done_bytes = 0;
        l->adopting_bytes += drained_bytes;
        rvn_mutex_unlock(l->mu);
        for (uint32_t i = 0; i < done_count; i++) {
          for (uint32_t s = 0; s < g_render.coop_seat_count; s++)
            validate_actor_done(&local_done[i], &g_render.hero_frames[s]);
          for (uint32_t n = 1; n < g_render.combatant_count; n++)
            validate_actor_done(&local_done[i], &g_render.npcs[n - 1].frames);
          /* Slot keys may change while the worker is decoding. */
          for (uint32_t j = 0; local_done[i].bound && j < g_render.prefetch_count; j++) {
            const struct rvn_sprite_placement *p = &g_render.prefetch_placements[j];
            if (local_done[i].bound == p->bound &&
                (!p->imagery || !same_vfs_path(local_done[i].path, p->imagery))) {
              local_done[i].bound = NULL;
              break;
            }
          }
          if (local_done[i].bound == &g_render.spawn_combat_bound &&
              !same_vfs_path(local_done[i].path, g_render.spawn_combat_key))
            local_done[i].bound = NULL;
          for (uint32_t j = 1; j < g_render.combatant_count; j++) {
            const struct npc_render_slot *npc = &g_render.npcs[j - 1];
            if (local_done[i].bound == &npc->combat_bound) {
              if (!same_vfs_path(local_done[i].path, npc->combat_key))
                local_done[i].bound = NULL;
              break;
            }
          }
        }
        const int prepare_rc = rvn_sprite_cache_prepare_frame(
                g_render.sprite_cache, g_render.imagery_vfs, view,
                g_render.fb.w, g_render.fb.h, g_render.prefetch_placements, g_render.prefetch_count,
                RVN_SCENE_MAX_WORLD_SPRITES);
        if (prepare_rc == 0) {
          uint8_t done_handled[RVN_PREFETCH_CAP];
          adopt_visible_done(g_render.sprite_cache, g_render.imagery_vfs, view,
                             g_render.fb.w, g_render.fb.h, g_render.prefetch_placements,
                             g_render.prefetch_count, RVN_SCENE_MAX_WORLD_SPRITES,
                             g_render.adopt_drawn_items,
                             local_done, done_count, done_handled);
          for (uint32_t i = 0; i < done_count; i++) {
            if (done_handled[i])
              continue;
            /* Lookahead pixels can use spare capacity after visible adoptions. */
            if (!local_done[i].lookahead && local_done[i].decoded.err == RVN_SPRITE_OK &&
                local_done[i].decoded.sprite.rgba != NULL)
              rvn_sprite_decoded_free(&local_done[i].decoded);
            rvn_sprite_cache_adopt(g_render.sprite_cache, g_render.imagery_vfs,
                                   local_done[i].path, local_done[i].bound,
                                   &local_done[i].decoded);
          }
        } else {
          for (uint32_t i = 0; i < done_count; i++)
            rvn_sprite_decoded_free(&local_done[i].decoded);
        }
        rvn_mutex_lock(l->mu);
        l->adopting_bytes -= drained_bytes;
        if (done_count > 0 || drained_bytes > 0)
          rvn_cond_broadcast(l->cv);
        rvn_mutex_unlock(l->mu);
        if (prepare_rc == 0) {
          assemble_rc = rvn_sprite_assemble_resident(
              g_render.sprite_cache, g_render.imagery_vfs, view,
              g_render.fb.w, g_render.fb.h, base, base_count,
              g_render.frame_sprites, RVN_SCENE_MAX_WORLD_SPRITES, &sprite_count,
              g_render.frame_markers, marker_cap, &marker_count,
              reqs, RVN_PREFETCH_CAP / 2u, &req_count);
        }
        if (assemble_rc == 0)
          enqueue_prefetch = 1;
        /* Probe first, then request exactly the validated RGBA/Z size. */
        for (uint32_t i = base_count;
             assemble_rc == 0 && i < g_render.prefetch_count && req_count < RVN_PREFETCH_CAP;
             i++) {
          struct rvn_sprite_placement *p = &g_render.prefetch_placements[i];
          struct rvn_sprite_bound *b = p->bound;
          if (b->state == 2 || rvn_sprite_cache_peek(g_render.sprite_cache,
                  g_render.imagery_vfs, p->imagery, NULL) != 0 ||
              !rvn_world_sprite_overlaps_view(view, g_render.fb.w, g_render.fb.h,
                  p->x, p->y, p->z, b->state == 1 ? b->w : 256u,
                  b->state == 1 ? b->h : 256u,
                  b->state == 1 ? b->regx : 128, b->state == 1 ? b->regy : 128))
            continue;
          reqs[req_count++] = (struct rvn_sprite_prefetch_req){
            .path = p->imagery, .bound = b, .want_pixels = b->state == 1,
            .pixel_bytes = b->state == 1 ? (size_t)b->w * b->h *
                (b->has_zbuf ? 6u : 4u) : 0
          };
        }
        struct rvn_sprite_cache_stats cst;
        if (assemble_rc == 0 && req_count < RVN_PREFETCH_CAP &&
            rvn_sprite_cache_stats(g_render.sprite_cache, &cst) == 0 &&
            cst.used_bytes < (cst.budget_bytes * 85u) / 100u) {
          struct rvn_world_view look_view = *view;
          look_view.clip_x0 = look_view.clip_y0 = 0;
          look_view.clip_x1 = look_view.clip_y1 = 0;
          lookahead_start = req_count;
          for (uint32_t i = 0; i < base_count && req_count < RVN_PREFETCH_CAP; i++) {
            const struct rvn_sprite_placement *p = &base[i];
            struct rvn_sprite_bound *b = p->bound;
            const char *path = p->imagery;
            if (!b || b->state != 1 || !path || !*path ||
                !rvn_world_sprite_overlaps_view(&look_view,
                    g_render.fb.w + 320u, g_render.fb.h + 320u,
                    p->x, p->y, p->z, b->w, b->h, b->regx, b->regy) ||
                rvn_world_sprite_overlaps_view(view, g_render.fb.w, g_render.fb.h,
                    p->x, p->y, p->z, b->w, b->h, b->regx, b->regy) ||
                rvn_sprite_cache_peek(g_render.sprite_cache, g_render.imagery_vfs, path, NULL) ||
                find_req_for_path(reqs, req_count, path))
              continue;
            reqs[req_count++] = (struct rvn_sprite_prefetch_req){
              .path = path, .bound = b, .want_pixels = 1,
              .pixel_bytes = (size_t)b->w * b->h * (b->has_zbuf ? 6u : 4u)
            };
          }
        }
      }
      if (assemble_rc == 0) {
        sprite_count = cutaway_roofs(view, sprite_count);
        if (g_render.nav && g_render.nav->level == 2) {
          for (uint32_t si = 0; si < sprite_count; ++si) {
            struct rvn_world_sprite *s = &g_render.frame_sprites[si];
            if (s->w == 172u && s->h == 88u &&
                (s->flags & RVN_SPRITE_FLAG_FLOOR) && s->rgba) {
              const size_t n = (size_t)s->w * s->h;
              if (!g_render.elev_tint_rgba || g_render.elev_tint_w != s->w ||
                  g_render.elev_tint_h != s->h) {
                free(g_render.elev_tint_rgba);
                g_render.elev_tint_rgba = malloc(n * 4u);
                if (g_render.elev_tint_rgba) {
                  g_render.elev_tint_w = s->w;
                  g_render.elev_tint_h = s->h;
                  for (size_t pi = 0; pi < n; ++pi) {
                    const uint8_t *src = s->rgba + pi * 4u;
                    uint8_t *dst = g_render.elev_tint_rgba + pi * 4u;
                    dst[0] = (uint8_t)(((uint32_t)src[0] * 155u) / 255u);
                    dst[1] = (uint8_t)(((uint32_t)src[1] * 192u) / 255u);
                    dst[2] = src[2];
                    dst[3] = src[3];
                  }
                }
              }
              if (g_render.elev_tint_rgba)
                s->rgba = g_render.elev_tint_rgba;
            }
          }
        }
        append_actor3d_and_vfx(view, alpha, &sprite_count);
        if (g_render.runtime && sprite_count > 0)
          rvn_app_runtime_apply_overlays(g_render.runtime, g_render.frame_sprites, sprite_count,
                                         g_render.combatants, g_render.combatant_count);
        if ((marker_count == 0u ||
             rvn_world_view_prepare(NULL, NULL, g_render.frame_markers, marker_count) == 0) &&
            rvn_world_sprites_prepare(g_render.frame_sprites, sprite_count) == 0) {
          view->sprites = g_render.frame_sprites;
          view->sprite_count = sprite_count;
          view->markers = g_render.frame_markers;
          view->marker_count = marker_count;
        }
      }
    }
  }
  const uint32_t saved_sectors = view->sector_count;
  if (g_render.sprite_cache && g_render.have_spawn) {
    view->marker_count = 0;
    view->sector_count = 0;
  }
  const uint8_t fade_r = view->fade_r, fade_g = view->fade_g, fade_b = view->fade_b;
  const uint8_t fade_alpha = view->fade_alpha;
  if (g_render.level_fade_ticks > 0u) {
    const uint32_t t = g_render.level_fade_ticks > RVN_LEVEL_FADE_TICKS ?
        RVN_LEVEL_FADE_TICKS : g_render.level_fade_ticks;
    view->fade_r = view->fade_g = view->fade_b = 0;
    view->fade_alpha = (uint8_t)(((uint64_t)t * t * 255u) /
        ((uint64_t)RVN_LEVEL_FADE_TICKS * RVN_LEVEL_FADE_TICKS));
  }
  struct rvn_world_light frame_lights[RVN_SCENE_MAX_WORLD_LIGHTS];
  const struct rvn_world_light *saved_lights = view->lights;
  const uint32_t saved_light_count = view->light_count;
  if (g_render.world_active && g_render.have_spawn && g_render.nav &&
      g_render.combatants && g_render.combatant_count &&
      view->light_count < RVN_SCENE_MAX_WORLD_LIGHTS &&
      (!view->light_count || view->lights)) {
    const struct rvn_campaign *camp = g_render.runtime ? g_render.runtime->campaign : NULL;
    const struct rvn_item_def *source = NULL;
    if (camp) for (size_t i = 0; i < RVN_EQ_SLOTS; i++) {
      if (!camp->inv.equipped_valid[i]) continue;
      const struct rvn_item_def *def = rvn_item_catalog_find_type(&camp->items, camp->inv.equipped[i].type_id);
      if (def && def->item_class == RVN_ITEM_LIGHTSOURCE && def->lum > 0) { source = def; break; }
    }
    if (source || g_render.combatants[0].light_ticks > 0) {
      if (view->light_count) memcpy(frame_lights, view->lights, view->light_count * sizeof frame_lights[0]);
      struct rvn_world_light light = {
        .x = g_render.nav->walker.x, .y = g_render.nav->walker.y,
        .z = clamp_camera((int64_t)g_render.nav->walker.z + 52, INT32_MIN, INT32_MAX),
        .r = 220, .g = 235, .b = 255, .intensity = 210, .radius = 260
      };
      if (source) {
        if (source->color_r || source->color_g || source->color_b) {
          light.r = (uint8_t)clamp_camera(source->color_r, 0, 255);
          light.g = (uint8_t)clamp_camera(source->color_g, 0, 255);
          light.b = (uint8_t)clamp_camera(source->color_b, 0, 255);
        } else { light.r = 255; light.g = 196; light.b = 120; }
        light.intensity = (uint8_t)(200.0f * (1.0f + 0.06f * sinf((float)(tick_index % 120u) * 0.1047197551f)));
        const uint64_t radius = 180u + (uint64_t)(uint32_t)source->lum * 4u;
        light.radius = radius > UINT32_MAX ? UINT32_MAX : (uint32_t)radius;
      }
      frame_lights[view->light_count++] = light;
      view->lights = frame_lights;
    }
  }
  int use_gpu_world = 0;
  int compose_result;
  /* Full-screen artwork can assume an already composited backdrop. */
  if (!g_render.gpu_world_disabled && rvn_present_has_gpu_world(g_render.pres) &&
      !g_render.death_overlay_active &&
      (!g_render.runtime ||
       (!rvn_app_runtime_menu_blocks_gameplay(g_render.runtime) &&
        !g_render.runtime->movie_active_intro))) {
    if (!g_render.hud_fb.px || g_render.hud_fb.w != g_render.fb.w ||
        g_render.hud_fb.h != g_render.fb.h) {
      rvn_frame_free(&g_render.hud_fb);
      (void)rvn_frame_alloc(&g_render.hud_fb, g_render.fb.w, g_render.fb.h);
    }
    if (g_render.hud_fb.px) {
      const int grc = rvn_scene_compose_gbuf(&g_render.scene, &g_render.fb);
      if (grc == 1) {
        use_gpu_world = 1;
        compose_result = 0;
        memset(g_render.hud_fb.px, 0,
               (size_t)g_render.hud_fb.w * g_render.hud_fb.h * 4u);
      } else if (grc == 0) {
        compose_result = 0;
      } else {
        compose_result = -1;
      }
    } else {
      compose_result = rvn_scene_compose(&g_render.scene, &g_render.fb);
    }
  } else {
    compose_result = rvn_scene_compose(&g_render.scene, &g_render.fb);
  }
  struct rvn_frame *ui_fb = use_gpu_world ? &g_render.hud_fb : &g_render.fb;
  if (compose_result == 0 && view->clip_x1 > 0u && view->clip_y1 > 0u) {
    const uint32_t x1 = view->clip_x1 < ui_fb->w ? view->clip_x1 : ui_fb->w;
    const uint32_t y1 = view->clip_y1 < ui_fb->h ? view->clip_y1 : ui_fb->h;
    const uint8_t black[4] = {0, 0, 0, 255};
    for (uint32_t y = 0; y < y1; y++)
      for (uint32_t x = x1; x < ui_fb->w; x++)
        memcpy(ui_fb->px + ((size_t)y * ui_fb->w + x) * 4u,
               black, sizeof black);
    for (uint32_t y = y1; y < ui_fb->h; y++)
      for (uint32_t x = 0; x < ui_fb->w; x++)
        memcpy(ui_fb->px + ((size_t)y * ui_fb->w + x) * 4u,
               black, sizeof black);
  }
  if (compose_result == 0 && gameplay_hud_ready) {
    const struct rvn_nav_actor *nav = g_render.nav;
    const struct rvn_combatant *player = g_render.combatants;
    const struct rvn_combatant *target = spawn_enemy(
        nav->target_entity, (uint64_t)RVN_NAV_DEFAULT_TARGET_DIST * RVN_NAV_DEFAULT_TARGET_DIST,
        NULL);
    const char *target_model = NULL;
    if (target && target > g_render.combatants &&
        (size_t)(target - g_render.combatants) < g_render.combatant_count) {
      const struct npc_render_slot *tslot =
          &g_render.npcs[(size_t)(target - g_render.combatants) - 1u];
      if (tslot->is_actor3d && tslot->imagery_base[0])
        target_model = tslot->imagery_base;
    }
    struct rvn_app_runtime *rt = g_render.runtime;
    struct rvn_ui_hud_state hud = {
      .hp = player->hp, .max_hp = player->max_hp,
      .stamina = player->stamina, .max_stamina = player->max_stamina,
      .mana = player->mana, .max_mana = player->max_mana,
      .level = (rt && rvn_hud_art_has_hud(rt->hud_art))
          ? (rt->endless_ready ? (int32_t)rt->hero[0].level : 1)
          : nav->level,
      .x = nav->walker.x, .y = nav->walker.y, .z = nav->walker.z,
      .actor_name = player->name,
      .state_label = rvn_combat_state_name(player->state),
      .target_name = target ? target->name : NULL,
      .target_hp = target ? target->hp : 0,
      .target_max_hp = target ? target->max_hp : 0,
      .armed = (uint8_t)((player->weapon_mask & RVN_WM_SWORD) != 0u),
      .target_mana = target ? target->mana : 0,
      .target_max_mana = target ? target->max_mana : 0,
      .target_stamina = target ? target->stamina : 0,
      .target_max_stamina = target ? target->max_stamina : 0,
      .target_model_path = target_model
    };
    if (rt && rvn_hud_art_has_hud(rt->hud_art)) {
      const struct rvn_catalog_area *area = g_render.catalog ?
          rvn_catalog_find_area(g_render.catalog, nav->level, nav->walker.x, nav->walker.y) : NULL;
      const char *area_name = area && area->name[0] ? area->name : g_render.spawn_loc_name;
      if (area_name && *area_name && strcmp(area_name, g_render.last_area_name) != 0) {
        if (g_render.last_area_name[0])
          snprintf(g_render.prev_area_name, sizeof g_render.prev_area_name,
                   "%s", g_render.last_area_name);
        snprintf(g_render.last_area_name, sizeof g_render.last_area_name,
                 "%s", area_name);
      }
      hud.prev_area_name = g_render.prev_area_name[0] ? g_render.prev_area_name : NULL;
      char endless_buf[96];
      const char *endless_opt = NULL;
      if (rt->endless_ready) {
        static const char *const tiers[] = {"Normal", "Nightmare", "Hell"};
        const unsigned tr = rt->session.ascension_tier < 3u ? rt->session.ascension_tier : 0u;
        const char *sa = rvn_endless_surge_area_name(rt->session.surge_area_idx);
        snprintf(endless_buf, sizeof endless_buf, "%s %s +%d Lv  /p%u",
                 tiers[tr], sa ? sa : "Surge", (int)rt->session.surge_bonus_lvl,
                 (unsigned)rt->session.players_n);
        endless_opt = endless_buf;
      }
      struct rvn_hud_sidepane sp;
      hud_build_sidepane(&sp, area_name);
      hud.gold = rt->campaign ? rt->campaign->inv.gold : 0u;
      hud.sidepane = &sp;
      rvn_hud_art_draw_hud(rt->hud_art, ui_fb, &g_render.hud_font, &hud,
                           g_render.actor3d, area_name, NULL,
                           g_render.paperdoll_spin_tick,
                           rt->coop_active ? &rt->coop : NULL,
                           endless_opt,
                           rt->toast_ticks ? rt->toast : NULL);
    } else {
      rvn_ui_draw_hud(ui_fb, &g_render.hud_font, &hud);
    }
    draw_ground_loot_markers(ui_fb);
    if (rt)
      script_live_draw_overlay(rt, ui_fb);
  }
  if (compose_result == 0 && g_render.runtime && g_render.death_overlay_active &&
      !rvn_app_runtime_menu_blocks_gameplay(g_render.runtime))
    (void)rvn_hud_art_draw_death(g_render.runtime->hud_art, ui_fb,
                                 g_render.have_hud_font ? &g_render.hud_font : NULL,
                                 g_render.death_focus);
  if (compose_result == 0 && g_render.runtime)
    rvn_app_runtime_draw_ui(g_render.runtime, ui_fb,
                            g_render.have_hud_font ? &g_render.hud_font : NULL,
                            ui_fb->w, ui_fb->h);
  if (compose_result == 0 && g_render.runtime && g_render.runtime->screen.opts.show_fps &&
      g_render.have_hud_font && !g_render.headless) {
    const uint64_t now = SDL_GetPerformanceCounter();
    const uint64_t freq = SDL_GetPerformanceFrequency();
    fps_frames++;
    if (fps_t0 == 0u)
      fps_t0 = now;
    const uint64_t elapsed = now - fps_t0;
    if (freq != 0u && elapsed != 0u && elapsed >= freq / 2u) {
      const double rounded = (double)fps_frames * (double)freq / (double)elapsed + 0.5;
      fps_value = rounded >= 9999.0 ? 9999u : (uint32_t)rounded;
      fps_frames = 0;
      fps_t0 = now;
    }
    char fps_text[16];
    snprintf(fps_text, sizeof fps_text, "%u FPS", (unsigned)fps_value);
    rvn_ui_draw_rect(ui_fb, 6, 6, 70, 14, 12, 12, 12, 176);
    rvn_ui_draw_text(ui_fb, &g_render.hud_font, 10, 9, 240, 232, 196, fps_text);
  } else {
    fps_t0 = 0;
    fps_frames = 0;
    fps_value = 0;
  }
  if (compose_result == 0 && g_render.mouse_in_window && g_render.runtime)
    rvn_hud_art_draw_cursor(g_render.runtime->hud_art, ui_fb,
                            g_render.mouse_fb_x, g_render.mouse_fb_y, detect_hover_cursor());
  int present_ok = 0;
  if (compose_result == 0) {
    const uint8_t gamma_x100 = g_render.runtime ? g_render.runtime->screen.opts.gamma_x100 : 100u;
    const int enhanced_post = !g_render.runtime || g_render.runtime->screen.opts.enhanced_gfx != 0u;
    const int gles2 = rvn_present_backend(g_render.pres) == RVN_BACKEND_GLES2;
    if (gles2)
      rvn_present_set_postfx(g_render.pres, gamma_x100, enhanced_post ? 14u : 0u);
    if (use_gpu_world) {
      present_ok = (rvn_present_world_gpu(g_render.pres, &g_render.scene,
                                          &g_render.fb, &g_render.hud_fb) == 0);
      if (!present_ok) {
        g_render.gpu_world_disabled = 1;
        if (rvn_scene_compose(&g_render.scene, &g_render.fb) == 0) {
          /* Composite the already-rendered HUD over the CPU world frame. */
          if (g_render.hud_fb.px && g_render.hud_fb.w == g_render.fb.w &&
              g_render.hud_fb.h == g_render.fb.h) {
            const size_t n = (size_t)g_render.fb.w * g_render.fb.h;
            for (size_t i = 0; i < n; i++) {
              const uint8_t *s = g_render.hud_fb.px + i * 4u;
              const uint32_t a = s[3];
              if (!a) continue;
              uint8_t *d = g_render.fb.px + i * 4u;
              if (a == 255u) {
                d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255u;
              } else {
                const uint32_t inv = 255u - a;
                d[0] = (uint8_t)((d[0] * inv + s[0] * a + 127u) / 255u);
                d[1] = (uint8_t)((d[1] * inv + s[1] * a + 127u) / 255u);
                d[2] = (uint8_t)((d[2] * inv + s[2] * a + 127u) / 255u);
                d[3] = 255u;
              }
            }
          }
          if (!gles2 && gamma_x100 != 0u && gamma_x100 != 100u)
            rvn_frame_apply_gamma_lut(&g_render.fb, gamma_x100);
          present_ok = (rvn_present_frame(g_render.pres, &g_render.fb) == 0);
        }
      }
    } else {
      if (!gles2 && gamma_x100 != 0u && gamma_x100 != 100u)
        rvn_frame_apply_gamma_lut(&g_render.fb, gamma_x100);
      present_ok = (rvn_present_frame(g_render.pres, &g_render.fb) == 0);
    }
  }
  view->lights = saved_lights;
  view->light_count = saved_light_count;
  view->cam_x = saved_cam_x;
  view->cam_y = saved_cam_y;
  view->cam_z = saved_cam_z;
  view->fade_r = fade_r;
  view->fade_g = fade_g;
  view->fade_b = fade_b;
  view->fade_alpha = fade_alpha;
  view->sector_count = saved_sectors;
  if (present_ok) {
    g_render.frames_ok++;
    if (enqueue_prefetch) {
      struct sprite_loader *l = &g_render.loader;
      view->sprites = NULL;
      view->sprite_count = 0;

      rvn_mutex_lock(l->mu);
      uint32_t kept = 0;
      for (uint32_t i = 0; i < l->pending_count; i++) {
        struct prefetch_job *job = &l->pending[i];
        if (path_in_loader_inflight(l, job->path) ||
            path_in_loader_done(l, job->path))
          continue;
        const struct rvn_sprite_prefetch_req *req =
            find_req_for_path(reqs, req_count, job->path);
        if (!req || (req->want_pixels &&
                     (req->pixel_bytes == 0 || req->pixel_bytes > l->max_sprite_bytes)))
          continue;
        job->bound = req->bound;
        job->want_pixels = req->want_pixels;
        job->pixel_bytes = req->want_pixels ? req->pixel_bytes : 0;
        job->lookahead = req >= reqs + lookahead_start;
        l->pending[kept++] = *job;
      }
      l->pending_count = kept;
      for (uint32_t i = 0; i < req_count && l->pending_count < RVN_PREFETCH_CAP; i++) {
        const char *path = reqs[i].path;
        if (reqs[i].want_pixels &&
            (reqs[i].pixel_bytes == 0 || reqs[i].pixel_bytes > l->max_sprite_bytes))
          continue;
        if (!path || !*path || strlen(path) >= RVN_SPRITE_PATH_MAX ||
            path_in_loader_inflight(l, path) || path_in_loader_done(l, path) ||
            path_in_loader_pending(l, path))
          continue;
        struct prefetch_job *job = &l->pending[l->pending_count++];
        strcpy(job->path, path);
        job->bound = reqs[i].bound;
        job->want_pixels = reqs[i].want_pixels;
        job->pixel_bytes = reqs[i].want_pixels ? reqs[i].pixel_bytes : 0;
        job->raw_bytes = 0;
        job->stat_done = 0;
        job->lookahead = i >= lookahead_start;
      }
      if (l->pending_count > 0)
        rvn_cond_broadcast(l->cv);
      rvn_mutex_unlock(l->mu);
    }
    return;
  }
  /* Backend lost (e.g. SDL_UpdateTexture failure): disable presenting, flag
   * the run failed — never report success with frames silently dropped. */
  rvn_log(RVN_LOG_ERROR, "render",
          "present failed at tick %" PRIu64 " (%s backend) — presenting disabled",
          tick_index,
          rvn_backend_name(rvn_present_backend(g_render.pres)));
  g_render.failed = 1;
  rvn_present_shutdown(&g_render.pres);
  rvn_platform_request_quit();
}

static void on_present(uint64_t tick_index, void *ud)
{
  on_present_interp(tick_index, 1.0f, ud);
}

/* --- L0-5 determinism gate: --replay N (D-009/D-010) -----------------------
 * Same scripted inputs must yield an identical sim digest. The script is
 * itself drawn from a fixed-seed RNG, so every pass feeds a byte-identical
 * event stream through a FRESH input pipeline into a FRESH seeded sim; the
 * per-tick state digests fold into one trajectory digest. A third pass with
 * a different sim seed must diverge — the negative control proves the
 * digest actually folds the state it claims to (a digest that ignored its
 * inputs could trivially "match"). */
#define RVN_REPLAY_SEED UINT64_C(0x726576656e616e74) /* "revenant" */
#define RVN_REPLAY_SCRIPT_SEED UINT64_C(0x53637269707421) /* 'Script!' tag */

/* Minimal synthetic binding table: everything the script drives, nothing
 * default-dependent — kb attack, pad axes + button (button and axis code 0
 * coexist via the axis namespace split), mouse menu confirm. */
static void replay_binds(struct rvn_bind_table *t)
{
  static const struct rvn_bind b[] = {
    { RVN_DEV_KB, 21, RVN_ACT_ATTACK, 1000, 0, 0 },
    { RVN_DEV_PAD, 0, RVN_ACT_MOVE_X, 1000, 0, 1 },
    { RVN_DEV_PAD, 1, RVN_ACT_MOVE_Y, 1000, 0, 1 },
    { RVN_DEV_PAD, 0, RVN_ACT_INTERACT, 1000, 0, 0 },
    { RVN_DEV_MOUSE, 1, RVN_ACT_MENU_CONFIRM, 1000, 0, 0 },
  };

  memset(t, 0, sizeof *t);
  memcpy(t->b, b, sizeof b);
  t->n = (uint32_t)(sizeof b / sizeof b[0]);
}

/* One tick of scripted events: balanced kb attack edges, full-range pad
 * axis deflections, occasional pad interact / mouse confirm presses. All
 * values come from the script RNG — identical stream every pass. */
static void replay_feed(struct rvn_rng *scr, uint64_t tick, uint8_t *kb_held)
{
  struct rvn_in_event ev;

  memset(&ev, 0, sizeof ev);
  if (!*kb_held && rvn_rng_below(scr, 3) == 0) {
    ev.kind = RVN_DEV_KB;
    ev.id = 1;
    ev.code = 21;
    ev.value = 1;
    if (rvn_input_event(&ev) == 0)
      *kb_held = 1;
  } else if (*kb_held && rvn_rng_below(scr, 2) == 0) {
    ev.kind = RVN_DEV_KB;
    ev.id = 1;
    ev.code = 21;
    rvn_input_event(&ev); /* value 0 = release */
    *kb_held = 0;
  }
  memset(&ev, 0, sizeof ev);
  ev.kind = RVN_DEV_PAD;
  ev.id = 7;
  ev.flags = RVN_IEV_AXIS;
  if ((tick & 1) == 0) {
    ev.code = 0;
    ev.value = (int32_t)rvn_rng_below(scr, 65536) - 32768;
    rvn_input_event(&ev);
  }
  if (tick % 3 == 0) {
    ev.code = 1;
    ev.value = (int32_t)rvn_rng_below(scr, 65536) - 32768;
    rvn_input_event(&ev);
  }
  if (rvn_rng_below(scr, 5) == 0) {
    memset(&ev, 0, sizeof ev);
    ev.kind = rvn_rng_below(scr, 2) ? RVN_DEV_PAD : RVN_DEV_MOUSE;
    ev.id = ev.kind == RVN_DEV_PAD ? 7 : 2;
    ev.code = ev.kind == RVN_DEV_PAD ? 0 : 1;
    ev.value = 1;
    rvn_input_event(&ev); /* press */
    ev.value = 0;
    rvn_input_event(&ev); /* same-tick release: balanced edges */
  }
}

/* One full pass: fresh input pipeline + sim, scripted ticks, per-tick state
 * digests folded into *digest. 0 ok, -1 on a pipeline failure. */
static int replay_pass(uint64_t sim_seed, uint32_t ticks, uint64_t *digest)
{
  struct rvn_sim sim;
  struct rvn_rng script;
  struct rvn_hash hs;
  struct rvn_bind_table bt;
  struct rvn_cmd cmd;
  uint8_t kb_held = 0;
  int rc = -1;

  rvn_input_init(); /* fresh registry, defaults, context MENU */
  replay_binds(&bt);
  if (rvn_input_bindings_set(&bt) != 0)
    goto out;
  rvn_input_set_context(RVN_CTX_GAMEPLAY);
  /* Fixed devices: kb joins the reference seat 0, mouse joins seat 0, the
   * pad adopts the lowest free seat (1) — same seating every pass. */
  if (rvn_input_device_attach(1, RVN_DEV_KB) != 0 ||
      rvn_input_device_attach(2, RVN_DEV_MOUSE) != 0 ||
      rvn_input_device_attach(7, RVN_DEV_PAD) != 0)
    goto out;

  rvn_rng_seed(&script, RVN_REPLAY_SCRIPT_SEED);
  rvn_sim_init(&sim, sim_seed);
  rvn_hash_init(&hs);
  for (uint64_t t = 0; t < ticks; t++) {
    replay_feed(&script, t, &kb_held);
    rvn_input_begin_tick(t); /* restamps queued commands to tick t */
    for (uint8_t seat = 0; seat < RVN_SEAT_MAX; seat++) {
      while (rvn_input_take(seat, &cmd)) {
        if (rvn_sim_cmd(&sim, &cmd) != 0)
          goto out;
      }
    }
    rvn_sim_tick(&sim);
    rvn_hash_u64(&hs, rvn_sim_digest(&sim));
  }
  *digest = rvn_hash_digest(&hs);
  rc = 0;
out:
  rvn_input_shutdown();
  return rc;
}

static void free_spawn_combat(void)
{
  restore_arena_weapons();
  free_entity_script_arrays();
  free(g_render.boss_masks);
  g_render.boss_masks = NULL;
  g_render.boss_masks_cap = 0;
  if (g_render.npcs) {
    for (uint32_t i = 1; i < g_render.combatant_count; i++)
      rvn_actor3d_slot_free(&g_render.npcs[i - 1].actor_slot);
    free(g_render.npcs);
    g_render.npcs = NULL;
  }
  free(g_render.combatants);
  g_render.combatants = NULL;
  g_render.combatant_count = 0;
  g_render.combatant_cap = 0;
  g_render.base_combatant_count = 0;
  rvn_char_catalog_free(&g_render.char_catalog);
  if (g_render.have_hud_font) {
    rvn_ui_font_free(&g_render.hud_font);
    g_render.have_hud_font = 0;
  }
}

static int init_spawn_combat(const char *player_name)
{
  const struct rvn_vfs *vfs = g_render.imagery_vfs;
  const struct rvn_world *world = g_render.world_ptr;
  uint32_t npc_count = 0;

  free_spawn_combat();
  for (uint32_t i = 0; i < world->entity_count; i++) {
    const struct rvn_catalog_type *type =
        rvn_catalog_find_type(g_render.catalog, world->entities[i].type_id);
    if (type && ascii_ieq(type->class_name, "CHARACTER"))
      npc_count++;
  }
  g_render.combatant_cap = npc_count + 1u + RVN_MAX_DYNAMIC_SUMMONS;
  g_render.combatants = calloc(g_render.combatant_cap, sizeof *g_render.combatants);
  g_render.npcs = calloc(npc_count + RVN_MAX_DYNAMIC_SUMMONS, sizeof *g_render.npcs);
  if (!g_render.combatants || !g_render.npcs)
    return -1;

  rvn_combat_rules_defaults(&g_render.combat_rules);
  rvn_rng_seed(&g_render.combat_rng, RVN_REPLAY_SEED);
  rvn_ui_font_init(&g_render.hud_font);
  if (vfs) {
    struct rvn_ui_font_def font;
    uint32_t font_count;
    rvn_combat_rules_load_vfs(vfs, "rules.def", &g_render.combat_rules);
    rvn_char_catalog_load_vfs(vfs, "char.def", &g_render.char_catalog);
    if (rvn_ui_parse_font_def(vfs, "font.def", &font, 1, &font_count) == 0 &&
        font_count > 0)
      g_render.have_hud_font =
          rvn_ui_font_load_vfs(&g_render.hud_font, vfs, font.normal_dat) == 0;
    if (!g_render.have_hud_font)
      g_render.have_hud_font =
          rvn_ui_font_load_vfs(&g_render.hud_font, vfs, "sysfont.dat") == 0;
  }
  if (!g_render.have_hud_font)
    g_render.have_hud_font = rvn_ui_font_init_builtin(&g_render.hud_font) == 0;
  if (!g_render.have_hud_font)
    return -1;

  rvn_combatant_init(g_render.combatants, &g_render.combat_rules, &g_render.char_catalog,
                     player_name, 1, 1);
  /* Level-one retail Locke stats, scoped to the live application. */
  if (player_name && ascii_ieq(player_name, "Locke")) {
    g_render.combatants[0].max_hp = g_render.combatants[0].hp = 100;
    g_render.combatants[0].max_mana = g_render.combatants[0].mana = 105;
    g_render.combatants[0].max_stamina = g_render.combatants[0].stamina = 78;
  }
  if (g_render.start_with_sword) {
    g_render.combatants[0].weapon_mask = RVN_WM_SWORD;
    g_render.combatants[0].weapon_damage = 28;
  }
  sync_spawn_combatant(g_render.nav);
  uint32_t slot = 1;
  for (uint32_t i = 0; i < world->entity_count; i++) {
    const struct rvn_world_entity *ent = &world->entities[i];
    const struct rvn_catalog_type *type = rvn_catalog_find_type(g_render.catalog, ent->type_id);
    if (!type || !ascii_ieq(type->class_name, "CHARACTER"))
      continue;
    struct rvn_combatant *enemy = &g_render.combatants[slot++];
    rvn_combatant_init(enemy, &g_render.combat_rules, &g_render.char_catalog,
                       type->name, 1, 0);
    enemy->world_entity = i;
    enemy->x = ent->x;
    enemy->y = ent->y;
    enemy->z = ent->z;
  }
  g_render.combatant_count = npc_count + 1u;
  g_render.base_combatant_count = npc_count + 1u;
  for (uint32_t i = 0; i < npc_count; i++)
    g_render.npcs[i].summon_owner = -1;
  return 0;
}

struct sector_placement {
  int32_t sx, sy;
  uint32_t pidx;
};

static int compare_sector_coords(int32_t ax, int32_t ay, int32_t bx, int32_t by)
{
  if (ax != bx)
    return ax < bx ? -1 : 1;
  return (ay > by) - (ay < by);
}

static int compare_sector_placements(const void *a, const void *b)
{
  const struct sector_placement *lhs = a;
  const struct sector_placement *rhs = b;
  const int cmp = compare_sector_coords(lhs->sx, lhs->sy, rhs->sx, rhs->sy);
  return cmp != 0 ? cmp : compare_placement_indices(&lhs->pidx, &rhs->pidx);
}

static void build_spatial_grid(void)
{
  const size_t count = g_render.placement_count;
  if (count == 0)
    return;

  uint8_t *is_dyn = calloc(count, sizeof *is_dyn);
  struct sector_placement *entries = malloc(count * sizeof *entries);
  g_render.placement_sector_pos = malloc(count * sizeof *g_render.placement_sector_pos);
  g_render.visible_indices = malloc(count * sizeof *g_render.visible_indices);
  g_render.visible_placements = malloc(count * sizeof *g_render.visible_placements);
  if (!is_dyn || !entries || !g_render.placement_sector_pos ||
      !g_render.visible_indices || !g_render.visible_placements)
    goto fail;

  if (g_render.have_spawn && g_render.spawn_placement_idx < count)
    is_dyn[g_render.spawn_placement_idx] = 1u;
  for (uint32_t s = 1; s < g_render.coop_seat_count; s++) {
    const uint32_t idx = g_render.coop_placement_idx[s];
    if (idx < count)
      is_dyn[idx] = 1u;
  }
  for (uint32_t n = 1; n < g_render.combatant_count; n++) {
    const uint32_t idx = g_render.npcs[n - 1].placement_idx;
    if (idx < count)
      is_dyn[idx] = 1u;
  }

  uint32_t static_count = 0;
  for (uint32_t i = 0; i < count; i++) {
    g_render.placement_sector_pos[i] = UINT32_MAX;
    if (is_dyn[i])
      continue;
    /* Scripts can assign imagery to props that start hidden. */
    const struct rvn_sprite_placement *p = &g_render.placements[i];
    entries[static_count++] = (struct sector_placement){
      .sx = (int32_t)floor_div_1024(p->x), .sy = (int32_t)floor_div_1024(p->y), .pidx = i
    };
  }
  qsort(entries, static_count, sizeof *entries, compare_sector_placements);

  uint32_t cell_count = static_count != 0;
  for (uint32_t i = 1; i < static_count; i++)
    if (entries[i].sx != entries[i - 1].sx || entries[i].sy != entries[i - 1].sy)
      cell_count++;

  /* Keep the grid available for worlds containing only actors. */
  g_render.sector_cells = malloc((size_t)(cell_count ? cell_count : 1u) *
                                 sizeof *g_render.sector_cells);
  if (!g_render.sector_cells)
    goto fail;
  if (static_count > 0) {
    g_render.sector_items = malloc((size_t)static_count * sizeof *g_render.sector_items);
    if (!g_render.sector_items)
      goto fail;
  }
  struct sector_cell *cell = NULL;
  for (uint32_t i = 0; i < static_count; i++) {
    const struct sector_placement *entry = &entries[i];
    const struct rvn_sprite_placement *p = &g_render.placements[entry->pidx];
    if (!cell || entry->sx != cell->sx || entry->sy != cell->sy) {
      cell = &g_render.sector_cells[g_render.sector_cell_count++];
      *cell = (struct sector_cell){ .sx = entry->sx, .sy = entry->sy,
                                    .min_x = p->x, .max_x = p->x,
                                    .min_y = p->y, .max_y = p->y,
                                    .min_z = p->z, .max_z = p->z,
                                    .pad_l = 2, .pad_r = 2, .pad_u = 2, .pad_d = 2,
                                    .start = i };
    }
    if (p->x < cell->min_x) cell->min_x = p->x;
    if (p->x > cell->max_x) cell->max_x = p->x;
    if (p->y < cell->min_y) cell->min_y = p->y;
    if (p->y > cell->max_y) cell->max_y = p->y;
    if (p->z < cell->min_z) cell->min_z = p->z;
    if (p->z > cell->max_z) cell->max_z = p->z;
    expand_cell_pad_for_imagery(cell, p->imagery, p->bound);
    if (g_render.placement_to_entity && g_render.entity_orig_imagery && g_render.entity_orig_bound) {
      const int32_t widx = g_render.placement_to_entity[entry->pidx];
      if (widx >= 0 && (uint32_t)widx < g_render.entity_state_count &&
          g_render.entity_orig_imagery[widx] != p->imagery)
        expand_cell_pad_for_imagery(cell, g_render.entity_orig_imagery[widx],
                                    g_render.entity_orig_bound[widx]);
    }
    cell->count++;
    g_render.sector_items[i] = entry->pidx;
    g_render.placement_sector_pos[entry->pidx] = i;
  }

  free(entries);
  free(is_dyn);
  return;

fail:
  free(entries);
  free(is_dyn);
  free_spatial_grid();
}

static int is_chest_type(const struct rvn_catalog_type *t, const struct rvn_world_entity *ent)
{
  return ascii_ieq(t->class_name, "CONTAINER") || ascii_contains(t->name, "chest") ||
      ascii_contains(t->name, "coffer") || ascii_contains(ent->name, "chest") ||
      ascii_contains(t->name, "crate") || ascii_contains(t->name, "barrel");
}

static int collectible_type(const struct rvn_catalog_type *t)
{
  static const char *const classes[] = {"MONEY", "POTION", "FOOD", "KEY", "SCROLL", "TALISMAN", "WEAPON", "ARMOR", "RANGEDWEAPON", "AMMO", "LIGHTSOURCE", "TOOL", "INVCONTAINER"};
  for (size_t i = 0; i < sizeof classes / sizeof classes[0]; i++)
    if (ascii_ieq(t->class_name, classes[i])) return 1;
  return 0;
}

static int shares_key_word(const char *a, const char *b)
{
  while (*a) {
    while (*a && !isalnum((unsigned char)*a)) a++;
    const char *start = a;
    while (isalnum((unsigned char)*a)) a++;
    size_t n = (size_t)(a - start);
    if (n < 3u || n >= 64u) continue;
    char word[64]; memcpy(word, start, n); word[n] = '\0';
    if (!ascii_ieq(word, "key") && !ascii_ieq(word, "chest") &&
        !ascii_ieq(word, "the") && ascii_contains(b, word)) return 1;
  }
  return 0;
}

static void populate_world_loot_and_chests(void)
{
  g_render.ground_loot_count = 0;
  g_render.chest_count = 0;
  if (!g_render.have_spawn || !g_render.runtime || !g_render.runtime->campaign ||
      !g_render.world_ptr || !g_render.catalog) return;
  const struct rvn_world *world = g_render.world_ptr;
  int32_t level = g_render.nav ? g_render.nav->level : 0;
  {
    struct rvn_campaign *camp = g_render.runtime->campaign;
    for (uint32_t i = 0; i < world->entity_count; i++) {
      const struct rvn_world_entity *ent = &world->entities[i];
      const struct rvn_catalog_type *t = rvn_catalog_find_type(g_render.catalog, ent->type_id);
      if (!t || is_editor_helper_entity(t->class_name, t->imagery)) continue;
      uint32_t mask = get_world_loot_mask(camp, level, (int32_t)i);
      if (is_chest_type(t, ent)) {
        if (g_render.chest_count == g_render.chest_cap) {
          void *array = g_render.chests;
          if (!grow_loot_array(&array, &g_render.chest_cap, sizeof *g_render.chests)) continue;
          g_render.chests = array;
        }
        struct world_chest_slot *c = &g_render.chests[g_render.chest_count++];
        *c = (struct world_chest_slot){0};
        c->active = 1; c->world_entity = (int32_t)i;
        c->x = ent->x; c->y = ent->y; c->z = ent->z;
        snprintf(c->label, sizeof c->label, "%.47s", t->name[0] ? t->name : "Chest");
        c->box.gold = 10u + (i * 13u) % 51u;
        c->box.locked = ((ent->flags & 0x00000100u) != 0u);
        if (g_render.entity_script_locked && i < g_render.entity_state_count && g_render.entity_script_locked[i] == 0)
          c->box.locked = false;
        c->box.lock_difficulty = 5;
        if (mask & (1u << 30)) c->box.locked = false;
        if (mask & 1u) c->box.gold = 0;
        if (c->box.locked) for (size_t k = 0; k < camp->items.count; k++) {
          const struct rvn_item_def *key = &camp->items.items[k];
          if (key->item_class == RVN_ITEM_KEY && shares_key_word(key->name, ent->name)) {
            c->box.required_key_type = key->type_id; break;
          }
        }
      }
    }
    uint8_t *chest_embedded = g_render.chest_count ? calloc(g_render.chest_count, 1u) : NULL;
    if (g_render.chest_count > 0 && !chest_embedded) { g_render.chest_count = 0; return; }
    for (uint32_t i = 0; i < world->entity_count; i++) {
      const struct rvn_world_entity *ent = &world->entities[i];
      const struct rvn_catalog_type *t = rvn_catalog_find_type(g_render.catalog, ent->type_id);
      if (!t || is_editor_helper_entity(t->class_name, t->imagery) || is_chest_type(t, ent)) continue;
      uint32_t mask = get_world_loot_mask(camp, level, (int32_t)i);
      if (collectible_type(t)) {
        uint32_t pidx = placement_idx_for_entity((int32_t)i);
        if (mask != 0u) {
          if (pidx < g_render.placement_count) {
            g_render.placements[pidx].imagery = NULL;
            g_render.placements[pidx].bound = NULL;
            if (g_render.entity_loot_hidden && i < g_render.entity_state_count)
              g_render.entity_loot_hidden[i] |= 1u;
          }
          continue;
        }
        int represented = 0;
        for (size_t ci = 0; ci < g_render.chest_count; ci++) {
          struct world_chest_slot *c = &g_render.chests[ci];
          if (world_distance_sq(ent->x, ent->y, ent->z, c->x, c->y, c->z) > 12u * 12u) continue;
          const struct rvn_item_def *def = rvn_item_catalog_find_name(&camp->items, t->name);
          if (!def) def = rvn_item_catalog_find_type(&camp->items, ent->type_id);
          if (def && chest_embedded[ci] < 29u) {
            uint8_t slot = chest_embedded[ci];
            uint32_t cmask = get_world_loot_mask(camp, level, c->world_entity);
            if ((cmask & (1u << (1u + slot))) || c->box.count < RVN_INV_CAP) {
              chest_embedded[ci]++;
              if (!(cmask & (1u << (1u + slot)))) {
                c->item_orig_slot[c->box.count] = slot;
                c->box.items[c->box.count++] = (struct rvn_item_stack){def->type_id, 1u};
              }
              if (pidx < g_render.placement_count) {
                g_render.placements[pidx].imagery = NULL;
                g_render.placements[pidx].bound = NULL;
                if (g_render.entity_loot_hidden && i < g_render.entity_state_count) g_render.entity_loot_hidden[i] |= 1u;
              }
              represented = 1;
              break;
            }
          }
          break;
        }
        if (represented) continue;
        if (!(ent->flags & (0x00400000u | RVN_OF_INVISIBLE)) &&
            pidx < g_render.placement_count && g_render.entity_orig_imagery &&
            g_render.entity_orig_bound && g_render.entity_loot_hidden &&
            i < g_render.entity_state_count && (g_render.entity_loot_hidden[i] & 1u)) {
          g_render.placements[pidx].imagery = g_render.entity_orig_imagery[i];
          g_render.placements[pidx].bound = g_render.entity_orig_bound[i];
          g_render.entity_loot_hidden[i] &= (uint8_t)~1u;
        }
        const struct rvn_item_def *def = rvn_item_catalog_find_name(&camp->items, t->name);
        if (!def) def = rvn_item_catalog_find_type(&camp->items, ent->type_id);
        if (def) spawn_ground_loot(ent->x, ent->y, ent->z,
            def->item_class == RVN_ITEM_MONEY ? 0u : def->type_id,
            def->item_class == RVN_ITEM_MONEY ? 0u : 1u,
            def->item_class == RVN_ITEM_MONEY ? (uint32_t)(def->value > 0 ? def->value : 15) : 0u,
            (int32_t)i, def->name);
      }
    }
    for (size_t ci = 0; ci < g_render.chest_count; ci++) {
      struct world_chest_slot *c = &g_render.chests[ci];
      uint32_t i = (uint32_t)c->world_entity;
      const struct rvn_world_entity *ent = &world->entities[i];
      uint32_t mask = get_world_loot_mask(camp, level, c->world_entity);
      if (chest_embedded[ci] == 0u && camp->items.count) {
        size_t start = ((size_t)i * 7u) % camp->items.count;
        for (unsigned n = 0; n < 1u + i % 2u; n++) {
          const struct rvn_item_def *def = loot_item_at(&camp->items, (start + n) % camp->items.count);
          if (def && !(mask & (1u << (1u + n))) && c->box.count < RVN_INV_CAP) {
            c->item_orig_slot[c->box.count] = (uint8_t)n;
            c->box.items[c->box.count++] = (struct rvn_item_stack){def->type_id, 1u};
          }
        }
      }
      if (c->box.gold == 0 && c->box.count == 0) c->opened = 1;
      if (c->opened) {
        if (g_render.entity_script_state && i < g_render.entity_state_count &&
            (!g_render.entity_loot_hidden || !(g_render.entity_loot_hidden[i] & 2u)) &&
            g_render.entity_script_state[i] == ent->initial_state) {
          g_render.entity_script_state[i]++;
          if (g_render.entity_loot_hidden) g_render.entity_loot_hidden[i] |= 2u;
        }
      } else if (g_render.entity_loot_hidden && g_render.entity_script_state &&
                 i < g_render.entity_state_count && (g_render.entity_loot_hidden[i] & 2u)) {
        g_render.entity_script_state[i] = ent->initial_state;
        g_render.entity_loot_hidden[i] &= (uint8_t)~2u;
      }
    }
    free(chest_embedded);
    int32_t drop_n = 0;
    (void)rvn_script_vm_get_var(&camp->vm, "__rvn_drop_n", &drop_n);
    for (int32_t id = 0; id < drop_n; id++) {
      char key[64];
      int32_t values[7];
      const char *suffixes[] = {"l", "x", "y", "z", "t", "c", "g"};
      snprintf(key, sizeof key, "__rvn_d%d_l", id);
      if (!rvn_script_vm_get_var(&camp->vm, key, &values[0]) || values[0] != level) continue;
      size_t j;
      for (j = 1; j < 7; j++) {
        snprintf(key, sizeof key, "__rvn_d%d_%s", id, suffixes[j]);
        if (!rvn_script_vm_get_var(&camp->vm, key, &values[j])) break;
      }
      if (j != 7) continue;
      int32_t ic = values[5], ig = values[6];
      uint32_t type_id = (uint32_t)values[4];
      if (ic < 0 || ig < 0 || (type_id == 0u && ig == 0) || (type_id != 0u && ic == 0)) continue;
      uint32_t count = (uint32_t)ic, gold = (uint32_t)ig;
      char label[48];
      if (type_id) {
        const struct rvn_item_def *def = rvn_item_catalog_find_type(&camp->items, type_id);
        snprintf(label, sizeof label, "%.47s", def ? def->name : "Item");
      } else snprintf(label, sizeof label, "%u Gold", (unsigned)gold);
      spawn_ground_loot_id(values[1], values[2], values[3], type_id, count, gold,
                           -1, id, label);
    }
  }
}

static int prepare_world_placements(void)
{
  g_render.ambient_sfx_ticks = 90u;
  hud_seed_default_orbs();
  const struct rvn_world *world = g_render.world_mut;
  const struct rvn_nav_actor *nav = g_render.nav;

  if (g_render.have_spawn && nav &&
      (!g_render.has_keep_respawn || (nav->level == 2 && g_render.keep_respawn_level != 2))) {
    g_render.keep_respawn_level = nav->level;
    g_render.keep_respawn_x = nav->walker.x;
    g_render.keep_respawn_y = nav->walker.y;
    g_render.keep_respawn_z = nav->walker.z;
    g_render.has_keep_respawn = 1u;
    g_render.death_respawn_valid = 1u;
  }

  rvn_rng_seed(&g_render.combat_sfx_rng, 0x52564E53554E4431ull);
  rvn_rng_seed(&g_render.loot_rng, 0x52564E4C4F4F5431ull ^ (uint64_t)(g_render.nav ? g_render.nav->level : 0));
  if (g_render.combatant_count > 0) {
    g_render.prev_player_hp = g_render.combatants[0].hp;
    g_render.prev_player_combat_state = (uint8_t)g_render.combatants[0].state;
    g_render.prev_player_dead = 0u;
  }
  free_entity_script_arrays();
  if (world->entity_count > 0) {
    g_render.entity_placement_idx = malloc((size_t)world->entity_count * sizeof *g_render.entity_placement_idx);
    g_render.entity_script_state = calloc(world->entity_count, sizeof *g_render.entity_script_state);
    g_render.entity_loot_hidden = calloc(world->entity_count, sizeof *g_render.entity_loot_hidden);
    g_render.entity_script_locked = malloc((size_t)world->entity_count * sizeof *g_render.entity_script_locked);
    g_render.entity_orig_imagery = calloc(world->entity_count, sizeof *g_render.entity_orig_imagery);
    g_render.entity_orig_bound = calloc(world->entity_count, sizeof *g_render.entity_orig_bound);
    if (!g_render.entity_placement_idx || !g_render.entity_script_state || !g_render.entity_loot_hidden ||
        !g_render.entity_script_locked || !g_render.entity_orig_imagery || !g_render.entity_orig_bound) goto fail;
    g_render.entity_state_count = world->entity_count;
  }
  if (g_render.have_spawn)
    g_render.coop_seat_count = g_render.runtime ? g_render.runtime->cfg.coop_seats : 1u;
  g_render.placement_count = world->entity_count + g_render.coop_seat_count;
  if (g_render.placement_count > 0) {
    g_render.placements = calloc(g_render.placement_count, sizeof *g_render.placements);
    g_render.placement_to_entity = malloc(
        (size_t)g_render.placement_count * sizeof *g_render.placement_to_entity);
    g_render.placement_to_npc = malloc(
        (size_t)g_render.placement_count * sizeof *g_render.placement_to_npc);
    if (!g_render.placements || !g_render.placement_to_entity || !g_render.placement_to_npc)
      goto fail;
    g_render.placement_to_entity_cap = g_render.placement_count;
    for (uint32_t i = 0; i < g_render.placement_to_entity_cap; i++) {
      g_render.placement_to_entity[i] = -1;
      g_render.placement_to_npc[i] = -1;
    }
    free(g_render.prefetch_placements);
    g_render.prefetch_placements = calloc(
        (size_t)g_render.placement_count + g_render.combatant_cap + RVN_ENDLESS_MAX_SEATS,
        sizeof *g_render.prefetch_placements);
    if (!g_render.prefetch_placements) goto fail;
  }
  for (uint32_t i = 0; i < world->entity_count; i++) {
    const struct rvn_world_entity *ent = &world->entities[i];
    const struct rvn_catalog_type *t = rvn_catalog_find_type(g_render.catalog, ent->type_id);
    struct rvn_sprite_bound *b = t ? &g_render.type_bounds[t - g_render.catalog->types] : NULL;

    g_render.placements[i] = (struct rvn_sprite_placement){
      .x = ent->x, .y = ent->y, .z = ent->z, .class_id = ent->class_id,
      .flags = t && t->is_floor_tile ? RVN_SPRITE_FLAG_FLOOR : 0u,
      .imagery = t && !is_editor_helper_entity(t->class_name, t->imagery) ?
          t->imagery : NULL, .bound = b
    };
    if (g_render.placements[i].imagery &&
        ascii_contains(g_render.placements[i].imagery, "kinelevator.i2d")) {
      /* Retail Keep HellMouth renders state 2 (the glowing blue-violet swirl disc). */
      g_render.placements[i].imagery = "Imagery/KeepInt/KinElevator.I2D#2:0";
      g_render.placements[i].bound = &g_render.elev_bound;
      g_render.placements[i].flags |= RVN_SPRITE_FLAG_FLOOR;
      g_render.placements[i].z = ent->z - 6;
    }
    g_render.entity_placement_idx[i] = i;
    g_render.placement_to_entity[i] = (int32_t)i;
    g_render.entity_script_locked[i] = -1;
    g_render.entity_script_state[i] = ent->initial_state;
    g_render.entity_orig_imagery[i] = g_render.placements[i].imagery;
    g_render.entity_orig_bound[i] = g_render.placements[i].bound;
    if ((ent->flags & 0x00400000u) != 0u) {
      g_render.placements[i].imagery = NULL;
      g_render.placements[i].bound = NULL;
    }
  }
  populate_world_loot_and_chests();
  if (g_render.have_spawn) {
    if (!g_render.actor3d)
      g_render.actor3d = rvn_actor3d_cache_create(g_render.imagery_vfs);
    else
      rvn_actor3d_cache_set_vfs(g_render.actor3d, g_render.imagery_vfs);
    if (!g_render.vfx) {
      g_render.vfx = rvn_vfx_create(g_render.imagery_vfs);
    } else {
      rvn_vfx_set_vfs(g_render.vfx, g_render.imagery_vfs);
      rvn_vfx_clear(g_render.vfx);
    }
    if (g_render.vfx) {
      (void)rvn_vfx_prewarm(g_render.vfx, "Imagery/Magic/fireball.I3D");
      (void)rvn_vfx_prewarm(g_render.vfx, "Imagery/Magic/icebolt.I3D");
      (void)rvn_vfx_prewarm(g_render.vfx, "Imagery/Magic/heal.I3D");
      (void)rvn_vfx_prewarm(g_render.vfx, "Imagery/Magic/teleportation.I3D");
      (void)rvn_vfx_prewarm(g_render.vfx, "Imagery/Magic/impact.I3D");
      (void)rvn_vfx_prewarm(g_render.vfx, "Imagery/Misc/arrow.I3D");
    }
    g_render.script_doc_idx = -1;
    g_render.script_last_cube_valid = 0;
    for (uint32_t i = 1; i < g_render.combatant_count; i++) {
      struct npc_render_slot *npc = &g_render.npcs[i - 1];
      struct rvn_combatant *enemy = &g_render.combatants[i];
      const uint32_t idx = enemy->world_entity;
      const struct rvn_world_entity *ent = &g_render.world_ptr->entities[idx];
      const struct rvn_char_def *ndef =
          enemy->char_idx >= 0 && (uint32_t)enemy->char_idx < g_render.char_catalog.char_count
              ? &g_render.char_catalog.chars[enemy->char_idx] : NULL;
      struct rvn_ai_profile aprof;
      if (ndef) rvn_ai_profile_from_char_def(ndef, &aprof);
      else rvn_ai_profile_defaults(&aprof);
      rvn_ai_agent_init(&npc->ai, &aprof, enemy->x, enemy->y, enemy->z, enemy->hp);
      npc->home_x = enemy->x;
      npc->home_y = enemy->y;
      npc->home_z = enemy->z;
      npc->prev_hp = enemy->hp;
      npc->prev_foley_hp = enemy->hp;
      npc->prev_combat_state = (uint8_t)enemy->state;
      npc->prev_hits_blocked = enemy->hits_blocked;
      npc->incidental_ticks = (uint16_t)(90u + (i * 37u) % 240u);
      npc->forced_target_idx = -1;
      npc->current_target_idx = -1;
      npc->script_ai_disabled = (ent->flags & RVN_OF_AI) == 0u;
      npc->in_combat_stance = 0u;
      npc->incidentals_off = 0u;
      npc->strafe_ticks = 0u;
      npc->retreat_ticks = 0u;
      npc->alert_ticks = 0u;
      npc->bow_wait_ticks = 0u;
      npc->repath_ticks = 0u;
      npc->cast_pending = 0u;
      npc->cast_ticks = 0u;
      npc->cast_target_idx = 0;
      memset(npc->cast_spell, 0, sizeof npc->cast_spell);
      npc->has_last_seen = 0u;
      memset(&npc->ai_nav, 0, sizeof npc->ai_nav);
      if (ent->has_face_state) {
        npc->target_yaw = yaw_from_retail_face(ent->face);
        npc->target_yaw_init = 1u;
        enemy->facing = (enum rvn_facing)((((((unsigned)ent->face + 32u) & 255u) + 16u) / 32u) & 7u);
      }
      npc->placement_idx = idx;
      g_render.placement_to_npc[idx] = (int32_t)i;
      npc->script_fade_alpha = 255u;
      npc->script_passive = 0u;
      npc->script_aggressive = 0u;
      npc->script_deleted = 0u;
      if ((ent->flags & RVN_OF_INVISIBLE) != 0u) {
        npc->script_invisible = 1u;
      } else {
        npc->script_invisible = 0u;
      }
      npc->script_walk_active = 0u;
      npc->script_walk_blocking = 0u;
      npc->script_walk_timeout = 0u;
      npc->script_anim_ticks = 0u;
      const char *ename = ent->name;
      const struct rvn_catalog_type *etype =
          rvn_catalog_find_type(g_render.catalog, ent->type_id);
      const char *tname = etype ? etype->name : "";
      if (ascii_contains(ename, "boss1dummy") || ascii_contains(ename, "soldummy") ||
          ascii_contains(ename, "jhagadummy") || ascii_contains(ename, "yourmoms") ||
          ascii_contains(ename, "mudokon") || ascii_contains(ename, "gusdummy") ||
          ascii_contains(ename, "nakra") ||
          (ascii_ieq(tname, "Mudukon") && (ent->flags & 0x04000000u)) ||
          ascii_contains(ename, "rahul") || ascii_contains(tname, "rahul") ||
          ascii_contains(ename, "sardok4") || ascii_contains(tname, "sardok4") ||
          ascii_contains(ename, "andria4") || ascii_contains(tname, "andria4")) {
        npc->script_passive = 1u;
        npc->script_invisible = 1u;
      } else if (ascii_contains(ename, "solifuge") || ascii_contains(tname, "solifuge") ||
                 ascii_contains(ename, "jhaga1") || ascii_contains(ename, "jhaga2") || ascii_ieq(tname, "jhaga") ||
                 ascii_contains(tname, "jhaga1") || ascii_contains(tname, "jhaga2") ||
                 ascii_contains(ename, "yhagoro") || ascii_contains(tname, "yhagoro") ||
                 ascii_ieq(ename, "mort") || ascii_ieq(tname, "mort") ||
                 ascii_contains(ename, "urgg") || ascii_contains(tname, "urgg") ||
                 ascii_contains(ename, "slagg") || ascii_contains(tname, "slagg") ||
                 ascii_contains(ename, "sabu") || ascii_contains(tname, "sabu") ||
                 ascii_contains(ename, "lv46kan") || ascii_contains(tname, "lv46kan") ||
                 ascii_contains(ename, "spiritguardian") || ascii_contains(tname, "spiritguardian") ||
                 ascii_contains(ename, "andria") || ascii_contains(tname, "andria") ||
                 ascii_contains(ename, "baez") || ascii_contains(tname, "baez") ||
                 ascii_contains(ename, "sardok") || ascii_contains(tname, "sardok") ||
                 ascii_contains(ename, "tendrick") || ascii_contains(tname, "tendrick") ||
                 ascii_contains(ename, "chief") || ascii_contains(tname, "chief") ||
                 ascii_contains(ename, "austin") || ascii_contains(tname, "austin") ||
                 ascii_contains(ename, "chick") || ascii_contains(tname, "chick") ||
                 ascii_contains(ename, "mark") || ascii_contains(tname, "mark") ||
                 ascii_contains(ename, "carl") || ascii_contains(tname, "carl") ||
                 ascii_contains(ename, "jong") || ascii_contains(tname, "jong") ||
                 ascii_contains(ename, "gus") || ascii_contains(tname, "gus") ||
                 ascii_contains(ename, "harowen") || ascii_contains(tname, "harowen") ||
                 ascii_contains(ename, "morganna") || ascii_contains(tname, "morganna") ||
                 ascii_contains(ename, "elara") || ascii_contains(tname, "elara") ||
                 ascii_contains(ename, "hroth") || ascii_contains(tname, "hroth") ||
                 ascii_contains(ename, "gina") || ascii_contains(tname, "gina") ||
                 ascii_contains(ename, "cronus") || ascii_contains(tname, "cronus") ||
                 ascii_contains(ename, "rubold") || ascii_contains(tname, "rubold") ||
                 ascii_contains(ename, "heather") || ascii_contains(tname, "heather") ||
                 ascii_contains(ename, "howard") || ascii_contains(tname, "howard") ||
                 ascii_contains(ename, "kylie") || ascii_contains(tname, "kylie") ||
                 ascii_contains(ename, "keelan") || ascii_contains(tname, "keelan") ||
                 ascii_contains(ename, "kantha") || ascii_contains(tname, "kantha") ||
                 ascii_contains(ename, "vince") || ascii_contains(tname, "vince") ||
                 ascii_contains(ename, "matt") || ascii_contains(tname, "matt") ||
                 ascii_contains(ename, "redo") || ascii_contains(tname, "redo") ||
                 ascii_contains(ename, "riz") || ascii_contains(tname, "riz") ||
                 ascii_contains(ename, "jason") || ascii_contains(tname, "jason") ||
                 ascii_contains(ename, "hersh") || ascii_contains(tname, "hersh") ||
                 ascii_contains(ename, "rex") || ascii_contains(tname, "rex") ||
                 ascii_contains(ename, "paul") || ascii_contains(tname, "paul") ||
                 ascii_contains(ename, "dalye") || ascii_contains(tname, "dalye")) {
        npc->script_passive = 1u;
      }
      if (g_render.placements[idx].imagery)
        memcpy(npc->imagery_base, g_render.placements[idx].imagery,
               sizeof npc->imagery_base);
      npc->is_actor3d = (g_render.actor3d &&
          rvn_actor3d_has_model(g_render.actor3d, npc->imagery_base)) ? 1u : 0u;
      if (npc->is_actor3d) {
        g_render.placements[idx].imagery = NULL;
        g_render.placements[idx].bound = NULL;
        rvn_actor3d_slot_step(g_render.actor3d, &npc->actor_slot, npc->imagery_base,
                              "stand", g_render.combatants[i].facing, 0.0f);
      }
    }
    if (g_render.player_type)
      memcpy(g_render.spawn_imagery_base, g_render.player_type->imagery,
             sizeof g_render.spawn_imagery_base);
    memset(g_render.hero_frames, 0, sizeof g_render.hero_frames);
    for (uint32_t s = 0; s < g_render.coop_seat_count; s++) {
      if (!g_render.hero_bases[s][0])
        snprintf(g_render.hero_bases[s], sizeof g_render.hero_bases[s], "%s",
                 g_render.spawn_imagery_base);
      g_render.hero_is_actor3d[s] = (g_render.actor3d &&
          rvn_actor3d_has_model(g_render.actor3d, g_render.hero_bases[s])) ? 1u : 0u;
      if (g_render.hero_is_actor3d[s])
        rvn_actor3d_slot_step(g_render.actor3d, &g_render.hero_slots[s],
                              g_render.hero_bases[s],
                              g_render.start_with_sword ? "combat_stand" : "stand",
                              nav->facing, 0.0f);
      g_render.hero_slots[s].hide_weapon = !g_render.start_with_sword;
    }
    snprintf(g_render.spawn_combat_key, sizeof g_render.spawn_combat_key,
             "%s", g_render.hero_bases[0]);
    g_render.spawn_combat_bound = (struct rvn_sprite_bound){0};
    g_render.spawn_placement_idx = world->entity_count;
    g_render.placements[world->entity_count] = (struct rvn_sprite_placement){
      .x = nav->walker.x, .y = nav->walker.y, .z = nav->walker.z, .class_id = 0x0f,
      .imagery = g_render.hero_is_actor3d[0] ? NULL : g_render.spawn_combat_key,
      .bound = g_render.hero_is_actor3d[0] ? NULL : &g_render.spawn_combat_bound
    };
    for (uint32_t s = 1; s < g_render.coop_seat_count; s++) {
      const uint32_t idx = world->entity_count + s;
      g_render.coop_placement_idx[s] = idx;
      g_render.placements[idx] = (struct rvn_sprite_placement){
        .x = nav->walker.x, .y = nav->walker.y, .z = nav->walker.z, .class_id = 0x0f,
        .imagery = g_render.hero_is_actor3d[s] ? NULL : g_render.hero_bases[s],
        .bound = g_render.hero_is_actor3d[s] ? NULL : &g_render.coop_bounds[s]
      };
    }
  }

  uint32_t kept = 0;
  for (uint32_t i = 0; i < g_render.placement_count; i++) {
    const struct rvn_catalog_type *t = i < world->entity_count ?
        rvn_catalog_find_type(g_render.catalog, world->entities[i].type_id) : NULL;
    static const char *const retained[] = {"ForBreakTable", "ringwall", "soldoor",
      "ForStyxxTomb", "PedOne", "PedTwo", "PedThree", "PedFour", "PedFive", "PedSix"};
    int is_helper = t && is_editor_helper_entity(t->class_name, t->imagery);
    int keep = i < world->entity_count && !is_helper && world->entities[i].name[0] != '\0';
    for (size_t j = 0; t && j < sizeof retained / sizeof retained[0]; j++)
      if (!is_helper && ascii_ieq(t->name, retained[j])) keep = 1;
    if (is_helper || (!keep && i < world->entity_count &&
        (world->entities[i].flags & 0x00400000u) != 0u)) {
      remap_placement_index(i, UINT32_MAX);
      continue;
    }
    g_render.placements[kept] = g_render.placements[i];
    if (kept != i) remap_placement_index(i, kept);
    kept++;
  }
  g_render.placement_count = kept;
  if (sort_placements_by_depth(g_render.placements, g_render.placement_count,
                               g_render.have_spawn ? &g_render.spawn_placement_idx : NULL) != 0)
    goto fail;
  for (uint32_t i = 0; i < g_render.placement_count; i++) {
    g_render.placement_to_entity[i] = -1;
    g_render.placement_to_npc[i] = -1;
  }
  for (uint32_t i = 0; i < g_render.entity_state_count; i++) {
    const uint32_t idx = g_render.entity_placement_idx[i];
    if (idx < g_render.placement_count)
      g_render.placement_to_entity[idx] = (int32_t)i;
  }
  for (uint32_t i = 1; i < g_render.combatant_count; i++) {
    const uint32_t idx = g_render.npcs[i - 1].placement_idx;
    if (idx < g_render.placement_count)
      g_render.placement_to_npc[idx] = (int32_t)i;
  }
  build_spatial_grid();
  /* Entity indices stay valid when hero sprites move through the placements. */
  free(g_render.roof_entities);
  g_render.roof_entities = NULL;
  g_render.roof_entity_count = 0;
  if (g_render.entity_state_count > 0) {
    g_render.roof_entities = malloc((size_t)g_render.entity_state_count *
                                    sizeof *g_render.roof_entities);
    if (!g_render.roof_entities)
      goto fail;
  }
  for (uint32_t i = 0; i < g_render.placement_count; i++) {
    const char *path = g_render.placements[i].imagery;
    const int32_t entity = g_render.placement_to_entity[i];
    if (entity >= 0 && path &&
        (ascii_contains(path, "Roof") || ascii_contains(path, "Cutaway") ||
         (ascii_contains(path, "ForOR") && !ascii_contains(path, "Steps"))))
      g_render.roof_entities[g_render.roof_entity_count++] = (uint32_t)entity;
  }
  if (g_render.have_spawn)
    rvn_boss_system_init_world(&g_render.boss_sys, g_render.combatants,
                               g_render.combatant_count, g_render.world_ptr, g_render.catalog);
  return 0;

fail:
  free_entity_script_arrays();
  free_spatial_grid();
  rvn_log(RVN_LOG_WARN, "render", "sprite placement preparation failed, using markers");
  free(g_render.roof_entities);
  g_render.roof_entities = NULL;
  g_render.roof_entity_count = 0;
  free(g_render.placements);
  g_render.placements = NULL;
  g_render.placement_count = 0;
  g_render.coop_seat_count = 0;
  return -1;
}

static int prepare_world_markers(void)
{
  struct torch_ref { int32_t x, y, z; uint32_t entity_idx; uint8_t tall; };
  const struct rvn_world *world = g_render.world_mut;
  const uint32_t count = world->entity_count + (uint32_t)g_render.have_spawn;
  uint32_t marker_count = 0;
  uint32_t torch_count = 0;
  struct torch_ref *torch_refs = NULL;

  free(g_render.world_lights);
  g_render.world_lights = NULL;
  g_render.world_light_count = 0;
  free(g_render.flame_fx);
  g_render.flame_fx = NULL;
  g_render.flame_fx_count = 0;
  if (world->entity_count) {
    g_render.world_lights = calloc(world->entity_count, sizeof *g_render.world_lights);
    g_render.flame_fx = calloc(world->entity_count, sizeof *g_render.flame_fx);
    if (!g_render.world_lights || !g_render.flame_fx) goto fail;
  }

  if (world->sector_count > RVN_SCENE_MAX_WORLD_SECTORS ||
      world->entity_count > RVN_SCENE_MAX_WORLD_MARKERS ||
      count > RVN_SCENE_MAX_WORLD_MARKERS)
    goto fail;
  g_render.sector_box_count = world->sector_count;
  if (world->sector_count > 0) {
    g_render.sector_boxes = calloc(world->sector_count, sizeof *g_render.sector_boxes);
    if (!g_render.sector_boxes)
      goto fail;
  }
  for (uint32_t i = 0; i < world->sector_count; i++) {
    g_render.sector_boxes[i] = (struct rvn_world_sector_box){
      .sx = world->sectors[i].sx, .sy = world->sectors[i].sy,
      .is_opaque = world->sectors[i].is_opaque
    };
  }
  if (world->entity_count > 0) {
    g_render.markers = calloc(world->entity_count, sizeof *g_render.markers);
    if (!g_render.markers)
      goto fail;
    torch_refs = malloc((size_t)world->entity_count * sizeof *torch_refs);
    if (!torch_refs)
      goto fail;
    for (uint32_t i = 0; i < world->entity_count; i++) {
      const struct rvn_world_entity *e = &world->entities[i];
      const struct rvn_catalog_type *t = g_render.catalog ?
          rvn_catalog_find_type(g_render.catalog, e->type_id) : NULL;
      if (!t || !(ascii_contains(t->name, "torch") || ascii_contains(t->imagery, "torch")))
        continue;
      torch_refs[torch_count++] = (struct torch_ref){
        e->x, e->y, e->z, i,
        (uint8_t)(ascii_contains(t->name, "kintorch") || ascii_contains(t->imagery, "kintorch") ||
                  ascii_contains(t->name, "forotorch") || ascii_contains(t->imagery, "forotorch"))
      };
    }
  }
  for (uint32_t i = 0; i < world->entity_count; i++) {
    const struct rvn_world_entity *entity = &world->entities[i];
    if ((entity->flags & 0x00400000u) != 0u)
      continue;
    const struct rvn_catalog_type *t = g_render.catalog ?
        rvn_catalog_find_type(g_render.catalog, entity->type_id) : NULL;
    struct rvn_world_light light = {
      .x = entity->x, .y = entity->y, .z = entity->z, .mult = 10, .flags = 0
    };
    if (entity->has_light) {
      light.r = entity->light_r;
      light.g = entity->light_g;
      light.b = entity->light_b;
      light.intensity = entity->light_intensity;
      light.mult = entity->light_mult;
      light.flags = entity->light_flags;
      const uint32_t radius = 112u + (uint32_t)light.mult * 15u;
      light.radius = radius < 155u ? 155u : radius > 600u ? 600u : radius;
      if (light.r == 255 && light.g == 100 && light.b == 0) {
        light.g = 112;
        light.b = 24;
      }
      if (world->level == 2 && light.r == 255 && light.g == 112 && light.b == 24) {
        const uint32_t ti = (uint32_t)light.intensity + 35u;
        light.intensity = (uint8_t)(ti > 255u ? 255u : ti);
      }
      if (world->level == 2 && light.b >= 180u && light.r <= 120u) {
        const uint32_t intensity = (uint32_t)light.intensity + 55u;
        light.intensity = (uint8_t)(intensity > 245u ? 245u : intensity);
        light.radius = light.radius + 48u > 560u ? 560u : light.radius + 48u;
      }
      g_render.world_lights[g_render.world_light_count++] = light;
    }
    if (ascii_contains(entity->name, "flame") ||
        (t && (ascii_contains(t->imagery, "flame") || ascii_contains(t->name, "flame") ||
               (ascii_ieq(t->class_name, "EFFECT") &&
                (ascii_contains(entity->name, "torch") || ascii_contains(t->name, "torch") ||
                 ascii_contains(t->imagery, "torch")))))) {
      struct flame_fx fx = {
        .x = entity->x, .y = entity->y,
        .z = entity->z > 70 ? entity->z - 62 : entity->z,
        .phase = (i * UINT32_C(2654435761)) >> 29
      };
      uint64_t nearest = UINT64_MAX;
      for (uint32_t j = 0; j < torch_count; j++) {
        const struct torch_ref *torch = &torch_refs[j];
        if (torch->entity_idx == i) continue;
        const int64_t dx = (int64_t)torch->x - entity->x;
        const int64_t dy = (int64_t)torch->y - entity->y;
        if (dx < -40 || dx > 40 || dy < -40 || dy > 40)
          continue;
        const uint64_t distance = (uint64_t)(dx * dx + dy * dy);
        if (distance >= nearest)
          continue;
        nearest = distance;
        fx.x = torch->x + 5;
        fx.y = torch->y + 5;
        fx.z = torch->z + (torch->tall ? 104 : 98);
      }
      g_render.flame_fx[g_render.flame_fx_count++] = fx;
    }
    if (t && is_editor_helper_entity(t->class_name, t->imagery)) continue;
    g_render.markers[marker_count++] = (struct rvn_world_marker){
      .x = entity->x, .y = entity->y, .z = entity->z, .class_id = entity->class_id
    };
  }
  const uint32_t real_light_count = g_render.world_light_count;
  for (uint32_t i = 0; i < world->entity_count; i++) {
    const struct rvn_world_entity *entity = &world->entities[i];
    if ((entity->flags & 0x00400000u) != 0u || entity->has_light)
      continue;
    const struct rvn_catalog_type *t = g_render.catalog ?
        rvn_catalog_find_type(g_render.catalog, entity->type_id) : NULL;
    struct rvn_world_light light = {
      .x = entity->x, .y = entity->y, .z = entity->z, .mult = 10, .flags = 0
    };
    if (!t || !is_world_light_entity(t->class_name, t->imagery, &light.r, &light.g,
                                      &light.b, &light.intensity, &light.radius))
      continue;
    int nearby = 0;
    for (uint32_t j = 0; j < real_light_count; j++) {
      const struct rvn_world_light *real = &g_render.world_lights[j];
      const int64_t dx = (int64_t)real->x - light.x;
      const int64_t dy = (int64_t)real->y - light.y;
      const int64_t dz = (int64_t)real->z - light.z;
      if (dx >= -96 && dx <= 96 && dy >= -96 && dy <= 96 &&
          dz >= -140 && dz <= 140) {
        nearby = 1;
        break;
      }
    }
    if (!nearby && g_render.world_light_count < world->entity_count) {
      light.z = light.z > INT32_MAX - 64 ? INT32_MAX : light.z + 64;
      light.radius = light.radius < 150u ? 150u : light.radius > 640u ? 640u : light.radius;
      g_render.world_lights[g_render.world_light_count++] = light;
    }
  }
  if (prepare_flame_frames() != 0)
    goto fail;
  if (rvn_world_view_prepare(g_render.sector_boxes, &g_render.sector_box_count,
                             g_render.markers, marker_count) != 0)
    goto fail;
  g_render.static_markers = g_render.markers;
  if (g_render.have_spawn) {
    g_render.spawn_markers = calloc(count, sizeof *g_render.spawn_markers);
    if (!g_render.spawn_markers)
      goto fail;
  }
  g_render.base_markers = g_render.have_spawn ? g_render.spawn_markers : g_render.markers;
  g_render.base_marker_count = marker_count + (uint32_t)g_render.have_spawn;
  free(torch_refs);
  return 0;

fail:
  free(torch_refs);
  rvn_log(RVN_LOG_ERROR, "world", "world view preparation failed");
  return -1;
}

static void attach_world_view(void)
{
  struct rvn_world_view *view = &g_render.scene.world;

  g_render.move_ramp = 0.0f;
  g_render.move_accum = 0.0f;
  g_render.cam_smooth_init = 0;
  memset(g_render.hero_move_hold, 0, sizeof g_render.hero_move_hold);
  view->sector_count = g_render.sector_box_count;
  view->sectors = g_render.sector_boxes;
  view->markers = g_render.base_markers;
  view->marker_count = g_render.base_marker_count;
  if (g_render.runtime && g_render.runtime->coop_active) {
    sync_coop_camera();
    return;
  }
  if (g_render.have_spawn) {
    int32_t ox = 0, oy = 0;
    camera_hud_offset(0, &ox, &oy);
    view->cam_x = clamp_camera((int64_t)g_render.nav->walker.x + ox, INT32_MIN, INT32_MAX);
    view->cam_y = clamp_camera((int64_t)g_render.nav->walker.y + oy, INT32_MIN, INT32_MAX);
    view->cam_z = clamp_camera(g_render.nav->walker.z, INT32_MIN, INT32_MAX);
    view->zoom_shift = 0;
  } else {
    fit_world_camera(g_render.world_mut, g_render.scene.width, g_render.scene.height, view);
  }
}

static void start_world_sprite_loader(void)
{
  if (!g_render.headless && g_render.sprite_cache &&
      sprite_loader_start(&g_render.loader, g_render.imagery_vfs,
                          RVN_MAIN_SPRITE_CACHE_BYTES, RVN_MAIN_SPRITE_STAGING_BYTES) != 0) {
    rvn_log(RVN_LOG_WARN, "render", "sprite loader startup failed, using markers");
    release_imagery_state();
  }
}

static int switch_world_level(int32_t next_lvl, int32_t x, int32_t y, int32_t z)
{
  g_render.attack_buf_ticks = g_render.cast_buf_ticks = 0u;
  restore_arena_weapons();
  if (g_render.arena_weapons_stashed)
    return -1;
  if (!g_render.data_dir || !g_render.world_mut || !g_render.walkmap_mut ||
      !g_render.catalog || !g_render.nav)
    return -1;
  if (next_lvl != g_render.world_mut->level) {
    struct rvn_world next_w;
    struct rvn_walkmap next_wm;
    rvn_world_init(&next_w);
    rvn_walkmap_init(&next_wm);
    if (rvn_world_load_dir(g_render.data_dir, next_lvl, &next_w) != RVN_WORLD_OK) {
      rvn_world_free(&next_w);
      return -1;
    }
    if ((!g_render.imagery_vfs ||
         rvn_walkmap_build_vfs(&next_w, g_render.catalog, g_render.imagery_vfs, &next_wm) != RVN_WALK_OK) &&
        rvn_walkmap_build_dir(g_render.data_dir, &next_w, g_render.catalog, &next_wm) != RVN_WALK_OK) {
      rvn_walkmap_free(&next_wm);
      rvn_world_free(&next_w);
      return -1;
    }
    rvn_world_free(g_render.world_mut);
    *g_render.world_mut = next_w;
    rvn_walkmap_free(g_render.walkmap_mut);
    *g_render.walkmap_mut = next_wm;
    rvn_nav_clear_goal(g_render.nav);
    g_render.nav->level = next_lvl;
    if (spawn_nav(g_render.nav, g_render.walkmap, next_lvl, x, y, z) != RVN_WALK_OK) {
      g_render.nav->walker.x = x;
      g_render.nav->walker.y = y;
      g_render.nav->walker.z = z;
    }
    if (g_render.runtime && g_render.runtime->campaign) {
      g_render.runtime->campaign->level_id = next_lvl;
      g_render.runtime->campaign->always_doc_index = -1;
    }
    g_render.script_doc_idx = -1;
    g_render.script_last_cube_valid = 0;
    rebuild_loaded_world_view();
    if (g_render.failed)
      return -1;
    g_render.level_fade_ticks = RVN_LEVEL_FADE_TICKS;
    snap_interp_state();
    return 0;
  }
  if (spawn_nav(g_render.nav, g_render.walkmap, next_lvl, x, y, z) != RVN_WALK_OK) {
    g_render.nav->walker.x = x;
    g_render.nav->walker.y = y;
    g_render.nav->walker.z = z;
  }
  snap_interp_state();
  return 0;
}

static void rebuild_loaded_world_view(void)
{
  g_render.attack_buf_ticks = g_render.cast_buf_ticks = 0u;
  g_render.move_ramp = 0.0f;
  g_render.move_accum = 0.0f;
  g_render.cam_smooth_init = 0;
  memset(g_render.hero_move_hold, 0, sizeof g_render.hero_move_hold);
  if (!g_render.headless)
    sprite_loader_stop(&g_render.loader);

  free(g_render.sector_boxes);
  g_render.sector_boxes = NULL;
  g_render.sector_box_count = 0;
  free(g_render.markers);
  g_render.markers = NULL;
  g_render.static_markers = NULL;
  free(g_render.spawn_markers);
  g_render.spawn_markers = NULL;
  g_render.base_markers = NULL;
  g_render.base_marker_count = 0;
  free_entity_script_arrays();
  free_spatial_grid();
  free(g_render.roof_entities);
  g_render.roof_entities = NULL;
  g_render.roof_entity_count = 0;
  free(g_render.placements);
  g_render.placements = NULL;
  g_render.placement_count = 0;
  g_render.spawn_placement_idx = 0;
  g_render.coop_seat_count = 0;

  if (g_render.have_spawn &&
      init_spawn_combat(g_render.player_type ? g_render.player_type->name :
                                             g_render.spawn_loc_name) != 0) {
    rvn_log(RVN_LOG_ERROR, "world", "loaded combat roster or HUD font initialization failed");
    goto fail;
  }
  if (prepare_world_markers() != 0)
    goto fail;
  if (g_render.sprite_cache)
    (void)prepare_world_placements();

  attach_world_view();
  snap_interp_state();
  start_world_sprite_loader();
  return;

fail:
  g_render.failed = 1;
  rvn_platform_request_quit();
}

static int parse_live_screen(const char *name, enum rvn_screen_id *screen)
{
  static const struct {
    const char *name;
    enum rvn_screen_id screen;
  } screens[] = {
    {"main", RVN_SCREEN_MAIN_MENU},
    {"endless", RVN_SCREEN_ENDLESS_SETUP},
    {"altar", RVN_SCREEN_ENDLESS_ALTAR},
    {"stash", RVN_SCREEN_ENDLESS_STASH},
    {"mastery", RVN_SCREEN_ENDLESS_MASTERY},
    {"challenge", RVN_SCREEN_ENDLESS_CHALLENGE},
    {"fallen", RVN_SCREEN_ENDLESS_FALLEN},
    {"mp", RVN_SCREEN_MP_LOBBY},
    {"pause", RVN_SCREEN_PAUSE}
  };
  for (size_t i = 0; i < sizeof screens / sizeof screens[0]; i++) {
    if (strcmp(name, screens[i].name) == 0) {
      *screen = screens[i].screen;
      return 0;
    }
  }
  return -1;
}

static int key_bound_in_table(const struct rvn_bind_table *t, SDL_Keycode sym)
{
  for (uint32_t i = 0; i < t->n; i++)
    if (t->b[i].kind == RVN_DEV_KB && t->b[i].code == (int32_t)sym)
      return 1;
  return 0;
}

static int paths_alias(const char *a, const char *b)
{
  struct stat sa, sb, da, db;
  if (strcmp(a, b) == 0)
    return 1;
  if (stat(a, &sa) == 0 && stat(b, &sb) == 0 &&
      sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino)
    return 1;

  char path_a[strlen(a) + 1], path_b[strlen(b) + 1];
  strcpy(path_a, a);
  strcpy(path_b, b);
  char *paths[] = {path_a, path_b};
  char *dirs[2], *bases[2];
  for (int i = 0; i < 2; i++) {
    size_t len = strlen(paths[i]);
    while (len > 1 && paths[i][len - 1] == '/')
      paths[i][--len] = '\0';
    char *slash = strrchr(paths[i], '/');
    if (!slash) {
      dirs[i] = ".";
      bases[i] = paths[i];
    } else if (slash == paths[i]) {
      dirs[i] = "/";
      bases[i] = slash + 1;
    } else {
      *slash = '\0';
      dirs[i] = paths[i];
      bases[i] = slash + 1;
    }
  }
  return stat(dirs[0], &da) == 0 && stat(dirs[1], &db) == 0 &&
      da.st_dev == db.st_dev && da.st_ino == db.st_ino &&
      strcmp(bases[0], bases[1]) == 0;
}

int main(int argc, char **argv)
{
  struct rvn_app_settings app;
  struct rvn_app_live_cfg live_cfg = {.coop_seats = 1};
  struct rvn_loop_cfg cfg = {0};
  char err[160];
  const char *settings_path = "revenant.ini";
  const char *data_dir = NULL;
  const char *spawn_loc = NULL;
  const char *import_sav_path = NULL, *export_sav_path = NULL;
  const char *import_chr_path = NULL, *export_chr_path = NULL;
  int32_t spawn_pos[3] = {0};
  int spawn_pos_given = 0;
  int level = 0;
  int level_explicit = 0;
  struct rvn_catalog catalog;
  int have_catalog = 0;
  const struct rvn_catalog_location *loc = NULL;
  struct rvn_walkmap walkmap;
  struct rvn_nav_actor nav = {0};
  struct rvn_world world;
  long ticks = 0; /* 0 => windowed run until quit */
  long replay = 0; /* >0: determinism gate instead of a normal run */
  enum rvn_log_level cli_lvl = RVN_LOG_INFO;
  int cli_lvl_given = 0;
  int live_requested = 0;
  int coop_given = 0;
  uint64_t executed = 0;
  enum rvn_backend backend = RVN_BACKEND_AUTO;
  int i;
  int rc;

  g_render.block_key = SDLK_b;
  g_render.block_hold_sym = SDLK_UNKNOWN;
  rvn_log_init(RVN_LOG_INFO, NULL);

  for (i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (strcmp(a, "--help") == 0) {
      usage(stdout);
      return 0;
    }
    if (strcmp(a, "--version") == 0) {
      printf("revenantport %s\n", RVN_VERSION_STR);
      return 0;
    }
    if (strcmp(a, "--ticks") == 0 && i + 1 < argc) {
      char *end;
      ticks = strtol(argv[++i], &end, 10);
      if (end == argv[i] || *end != 0 || ticks < 1 || ticks > 100000000L) {
        fprintf(stderr, "revenantport: --ticks needs an integer 1..100000000\n");
        return 2;
      }
      continue;
    }
    if (strcmp(a, "--replay") == 0 && i + 1 < argc) {
      char *end;
      replay = strtol(argv[++i], &end, 10);
      if (end == argv[i] || *end != 0 || replay < 1 || replay > 100000000L) {
        fprintf(stderr, "revenantport: --replay needs an integer 1..100000000\n");
        return 2;
      }
      continue;
    }
    if (strcmp(a, "--settings") == 0 && i + 1 < argc) {
      settings_path = argv[++i];
      continue;
    }
    if (strcmp(a, "--data") == 0) {
      if (i + 1 == argc || !argv[i + 1][0]) {
        fprintf(stderr, "revenantport: --data needs a directory\n");
        return 2;
      }
      data_dir = argv[++i];
      continue;
    }
    if (strcmp(a, "--spawn-pos") == 0) {
      if (i + 1 == argc || parse_spawn_pos(argv[++i], spawn_pos) != 0) {
        fprintf(stderr, "revenantport: --spawn-pos needs X,Y,Z (three signed 32-bit integers)\n");
        return 2;
      }
      spawn_pos_given = 1;
      continue;
    }
    if (strcmp(a, "--spawn") == 0) {
      if (spawn_loc) {
        fprintf(stderr, "revenantport: --spawn may only be supplied once\n");
        return 2;
      }
      if (i + 1 == argc || !argv[i + 1][0] ||
          strncmp(argv[i + 1], "--", 2) == 0) {
        fprintf(stderr, "revenantport: --spawn needs a location name\n");
        return 2;
      }
      spawn_loc = argv[++i];
      continue;
    }
    if (strcmp(a, "--level") == 0) {
      const char *digit = i + 1 < argc ? argv[++i] : "";

      level = 0;
      level_explicit = 1;
      if (*digit != '\0') {
        for (; *digit >= '0' && *digit <= '9' && level <= 999; digit++)
          level = level * 10 + (*digit - '0');
        if (*digit == '\0')
          continue;
      }
      fprintf(stderr, "revenantport: --level needs a decimal integer 0..9999\n");
      return 2;
    }
    if (strcmp(a, "--log-level") == 0 && i + 1 < argc) {
      if (rvn_log_level_parse(argv[++i], &cli_lvl) != 0) {
        fprintf(stderr, "revenantport: unknown --log-level '%s'\n", argv[i]);
        return 2;
      }
      cli_lvl_given = 1;
      continue;
    }
    if (strcmp(a, "--menu") == 0) {
      live_cfg.enable_menu = 1;
      live_cfg.initial_screen = RVN_SCREEN_MAIN_MENU;
    } else if (strcmp(a, "--versus") == 0) {
      live_cfg.versus_on = 1;
      if (!coop_given && live_cfg.coop_seats < 2) live_cfg.coop_seats = 2;
    } else if (strcmp(a, "--endless") == 0) {
      live_cfg.endless_on = 1;
    } else if (strcmp(a, "--sword") == 0) {
      g_render.start_with_sword = 1;
    } else if (strcmp(a, "--hardcore") == 0) {
      live_cfg.endless_hardcore = 1;
    } else if (strcmp(a, "--screen") == 0) {
      if (i + 1 == argc || parse_live_screen(argv[++i], &live_cfg.initial_screen) != 0) {
        fprintf(stderr, "revenantport: --screen needs main|endless|altar|stash|mastery|challenge|fallen|mp|pause\n");
        return 2;
      }
      live_cfg.enable_menu = 1;
    } else if (strcmp(a, "--endless-tier") == 0) {
      const char *tier = i + 1 < argc ? argv[++i] : "";
      if (strcmp(tier, "normal") == 0)
        live_cfg.endless_tier = RVN_ENDLESS_TIER_NORMAL;
      else if (strcmp(tier, "nightmare") == 0)
        live_cfg.endless_tier = RVN_ENDLESS_TIER_NIGHTMARE;
      else if (strcmp(tier, "hell") == 0)
        live_cfg.endless_tier = RVN_ENDLESS_TIER_HELL;
      else {
        fprintf(stderr, "revenantport: --endless-tier needs normal|nightmare|hell\n");
        return 2;
      }
    } else if (strcmp(a, "--coop") == 0 || strcmp(a, "--players") == 0 ||
               strcmp(a, "--abyssal-depth") == 0) {
      uint32_t *field = &live_cfg.abyssal_depth;
      long max = 1000000L;
      if (strcmp(a, "--coop") == 0) {
        field = &live_cfg.coop_seats;
        max = 4;
        coop_given = 1;
      } else if (strcmp(a, "--players") == 0) {
        field = &live_cfg.endless_players_n;
        max = 8;
      }
      const char *value = i + 1 < argc ? argv[++i] : "";
      char *end;
      long n = strtol(value, &end, 10);
      if (end == value || *end != '\0' || n < 1 || n > max) {
        fprintf(stderr, "revenantport: %s needs an integer 1..%ld\n", a, max);
        return 2;
      }
      *field = (uint32_t)n;
    } else if (strcmp(a, "--mp-module") == 0 || strcmp(a, "--import-sav") == 0 ||
               strcmp(a, "--export-sav") == 0 || strcmp(a, "--import-chr") == 0 ||
               strcmp(a, "--export-chr") == 0) {
      if (i + 1 == argc || !argv[i + 1][0] || strncmp(argv[i + 1], "--", 2) == 0) {
        fprintf(stderr, "revenantport: %s needs a path\n", a);
        return 2;
      }
      const char *path = argv[++i];
      if (strcmp(a, "--mp-module") == 0) {
        live_cfg.mp_module_path = path;
        if (!live_cfg.versus_on) live_cfg.versus_on = 1;
        if (!coop_given && live_cfg.coop_seats < 2) live_cfg.coop_seats = 2;
      } else if (strcmp(a, "--import-sav") == 0) import_sav_path = path;
      else if (strcmp(a, "--export-sav") == 0) export_sav_path = path;
      else if (strcmp(a, "--import-chr") == 0) import_chr_path = path;
      else export_chr_path = path;
    } else if (strcmp(a, "--endless-module") == 0 || strcmp(a, "--save-dir") == 0 ||
               strcmp(a, "--movie") == 0) {
      if (i + 1 == argc || !argv[i + 1][0] || strncmp(argv[i + 1], "--", 2) == 0) {
        fprintf(stderr, "revenantport: %s needs a path\n", a);
        return 2;
      }
      const char *path = argv[++i];
      if (strcmp(a, "--endless-module") == 0)
        live_cfg.endless_module_path = path;
      else if (strcmp(a, "--save-dir") == 0)
        live_cfg.save_dir = path;
      else
        live_cfg.movie_path = path;
    } else {
      usage(stderr);
      return 2;
    }
    live_requested = 1;
  }

  if (export_sav_path && export_chr_path && paths_alias(export_sav_path, export_chr_path)) {
    fprintf(stderr, "revenantport: --export-sav and --export-chr must use distinct paths\n");
    return 2;
  }
  if (spawn_pos_given && (!data_dir || (!spawn_loc && !level_explicit))) {
    fprintf(stderr, "revenantport: --spawn-pos requires --data and --level or --spawn\n");
    return 2;
  }
  if (spawn_loc && !data_dir) {
    fprintf(stderr, "revenantport: --spawn requires --data\n");
    return 2;
  }
  if (spawn_loc && replay > 0) {
    fprintf(stderr, "revenantport: --spawn and --replay are exclusive\n");
    return 2;
  }
  if (level_explicit && !data_dir) {
    fprintf(stderr, "revenantport: --level requires --data\n");
    return 2;
  }
  if (data_dir && replay > 0) {
    fprintf(stderr, "revenantport: --data and --replay are exclusive\n");
    return 2;
  }
  if (coop_given && (!data_dir || (!spawn_loc && !spawn_pos_given &&
                                 (!live_cfg.mp_module_path || !*live_cfg.mp_module_path)))) {
    fprintf(stderr, "revenantport: --coop requires --data and --spawn, --spawn-pos or --mp-module\n");
    return 2;
  }
  if (live_cfg.versus_on && (!data_dir || (!spawn_loc && !spawn_pos_given && !live_cfg.mp_module_path))) {
    fprintf(stderr, "revenantport: --versus requires --data and --spawn, --spawn-pos, or --mp-module\n");
    return 2;
  }
  if (live_cfg.mp_module_path && *live_cfg.mp_module_path && !data_dir) {
    fprintf(stderr, "revenantport: --mp-module requires --data\n");
    return 2;
  }
  if (live_cfg.endless_on && !data_dir) {
    fprintf(stderr, "revenantport: --endless requires --data\n");
    return 2;
  }
  if (live_cfg.endless_hardcore && (!live_cfg.save_dir || !*live_cfg.save_dir)) {
    fprintf(stderr, "revenantport: --hardcore requires --save-dir\n");
    return 2;
  }

  rvn_app_settings_defaults(&app);
  /* L0-5 determinism gate: pure input+sim path — no window, no present and
   * deliberately no settings INI, so the digest depends on nothing but the
   * seed and the scripted input stream (D-010). */
  if (replay > 0) {
    uint64_t a, b, ctrl;
    int match;

    if (ticks > 0) {
      fprintf(stderr, "revenantport: --replay and --ticks are exclusive\n");
      return 2;
    }
    if (cli_lvl_given)
      rvn_log_set_level(cli_lvl);
    if (replay_pass(RVN_REPLAY_SEED, (uint32_t)replay, &a) != 0 ||
        replay_pass(RVN_REPLAY_SEED, (uint32_t)replay, &b) != 0 ||
        replay_pass(RVN_REPLAY_SEED + 1, (uint32_t)replay, &ctrl) != 0) {
      fprintf(stderr, "revenantport: replay pass failed\n");
      rvn_log_close();
      return 1;
    }
    match = a == b && a != ctrl;
    printf("REPLAY ticks=%ld seed=%016" PRIx64 " digest=%016" PRIx64
           " ctrl=%016" PRIx64 " %s\n",
           replay, RVN_REPLAY_SEED, a, ctrl, match ? "MATCH" : "MISMATCH");
    rvn_log(RVN_LOG_INFO, "sim",
            "replay gate: %s (same-seed passes %s, control seed %s)",
            match ? "MATCH" : "MISMATCH", a == b ? "equal" : "DIVERGED",
            a != ctrl ? "differs" : "IDENTICAL");
    rvn_log_close();
    return match ? 0 : 1;
  }
  /* The CLI level takes effect immediately so 'off'/'error' also silences
   * the settings/INI diagnostics below; the INI may only shape the level
   * when no CLI override was given. */
  if (cli_lvl_given)
    rvn_log_set_level(cli_lvl);
  g_settings_path = settings_path;
  g_interactive_run = ticks == 0 && replay == 0;
  if (rvn_settings_load(settings_path, &g_ini, err, sizeof err) == 0)
    rvn_log(RVN_LOG_INFO, "settings", "loaded %s (%u entries)", settings_path,
            g_ini.count);
  else
    rvn_log(RVN_LOG_INFO, "settings", "%s — defaults in effect", err);
  rvn_app_settings_apply_ini(&app, &g_ini);
  g_render.tick_dt_frames = app.tick_rate > 0 ? 30.0f / (float)app.tick_rate : 1.0f;
  {
    const char *rs = rvn_settings_get(&g_ini, "video", "renderer", NULL);
    if (rs && *rs) {
      if (parse_backend(rs, &backend) == 0)
        rvn_log(RVN_LOG_INFO, "settings", "video renderer: %s",
                rvn_backend_name(backend));
      else
        rvn_log(RVN_LOG_WARN, "settings",
                "video renderer '%s' unknown — using auto", rs);
    }
  }
  if (!cli_lvl_given)
    rvn_log_set_level(app.log_level);

  rc = 1;
  if (live_requested || data_dir != NULL) {
    live_cfg.data_dir = data_dir;
    live_cfg.tick_rate_hz = (uint32_t)app.tick_rate;
    g_render.runtime = rvn_app_runtime_create(&live_cfg, 640, 480);
    if (!g_render.runtime) {
      fprintf(stderr, "revenantport: app runtime allocation failed\n");
      rvn_log_close();
      return 1;
    }
  }
  rvn_world_init(&world);
  rvn_catalog_init(&catalog);
  rvn_walkmap_init(&walkmap);
  if (spawn_loc || spawn_pos_given) {
    const enum rvn_catalog_err result = rvn_catalog_load_dir(data_dir, &catalog);
    if (result != RVN_CATALOG_OK) {
      fprintf(stderr, "revenantport: catalog load failed: %s\n",
              rvn_catalog_strerror(result));
      goto cleanup_world;
    }
    have_catalog = 1;
    loc = spawn_loc ? rvn_catalog_find_location(&catalog, spawn_loc) : NULL;
    if (spawn_loc && !loc) {
      fprintf(stderr, "revenantport: unknown spawn location '%s'\n", spawn_loc);
      rc = 2;
      goto cleanup_world;
    }
    if (loc && level_explicit && level != loc->level) {
      fprintf(stderr, "revenantport: --level %d conflicts with spawn location '%s' on level %d\n",
              level, loc->name, loc->level);
      rc = 2;
      goto cleanup_world;
    }
    if (loc) level = loc->level;
  }
  if (data_dir) {
    const struct rvn_catalog_type *player_t = NULL;
    g_render.data_dir = data_dir;
    g_render.world_mut = &world;
    g_render.walkmap_mut = &walkmap;
    g_render.spawn_loc_name = spawn_loc;
    const enum rvn_world_err result =
        rvn_world_load_dir(data_dir, (int32_t)level, &world);
    if (result != RVN_WORLD_OK) {
      const char *reason = rvn_world_strerror(result);
      rvn_log(RVN_LOG_ERROR, "world", "load failed: %s", reason);
      fprintf(stderr, "revenantport: world load failed: %s\n", reason);
      goto cleanup_world;
    }
    printf("WORLD level=%d sectors=%u entities=%u hash=%016" PRIx64 "\n",
           world.level, world.sector_count, world.entity_count,
           rvn_world_hash(&world));
    if (loc || spawn_pos_given) {
      enum rvn_walk_err walk_result =
          rvn_walkmap_build_dir(data_dir, &world, &catalog, &walkmap);
      if (walk_result != RVN_WALK_OK) {
        fprintf(stderr, "revenantport: walkmap build failed: %s\n",
                rvn_walk_strerror(walk_result));
        goto cleanup_world;
      }
      walk_result = spawn_nav(&nav, &walkmap, level,
          spawn_pos_given ? spawn_pos[0] : loc->x,
          spawn_pos_given ? spawn_pos[1] : loc->y,
          spawn_pos_given ? spawn_pos[2] : loc->z);
      if (walk_result != RVN_WALK_OK) {
        fprintf(stderr, "revenantport: spawn at '%s' failed: %s\n",
                loc ? loc->name : "--spawn-pos", rvn_walk_strerror(walk_result));
        goto cleanup_world;
      }
      printf("SPAWN location=%s level=%d pos=%d,%d,%d walk_sectors=%u walk_hash=%016" PRIx64 "\n",
             loc ? loc->name : "--spawn-pos", level, nav.walker.x, nav.walker.y, nav.walker.z,
             walkmap.sector_count, rvn_walkmap_hash(&walkmap));
      g_render.have_spawn = 1;
      g_render.nav = &nav;
      g_render.walkmap = &walkmap;
      g_render.world_ptr = &world;
      player_t = select_heroes(&catalog);
    }
    if (!g_render.have_spawn) {
      if (rvn_catalog_load_dir(data_dir, &catalog) == RVN_CATALOG_OK)
        have_catalog = 1;
      else {
        rvn_catalog_free(&catalog);
        have_catalog = 0;
      }
    }
    if (live_cfg.mp_module_path && *live_cfg.mp_module_path) {
      struct rvn_vfs mp_vfs;
      struct rvn_mp_module *mp_mod = calloc(1, sizeof *mp_mod);
      struct rvn_world mp_world;
      struct rvn_walkmap mp_walkmap;
      int spawned = 0;
      int32_t mp_level = 0;
      rvn_vfs_init(&mp_vfs);
      rvn_world_init(&mp_world);
      rvn_walkmap_init(&mp_walkmap);
      if (mp_mod) rvn_mp_module_init(mp_mod);
      if (!mp_mod || !have_catalog ||
          (rvn_vfs_mount_zip(&mp_vfs, live_cfg.mp_module_path) != RVN_VFS_OK &&
           rvn_vfs_mount_dir(&mp_vfs, live_cfg.mp_module_path) != RVN_VFS_OK) ||
          rvn_mp_module_load_vfs(&mp_vfs, "module.def", mp_mod) != 0 ||
          mp_mod->startpos_count == 0)
        goto mp_arena_done;
      mp_level = mp_mod->startpos[0].level;
      if (rvn_world_load_vfs(&mp_vfs, mp_level, &mp_world) != RVN_WORLD_OK ||
          rvn_walkmap_build_dir(data_dir, &mp_world, &catalog, &mp_walkmap) != RVN_WALK_OK)
        goto mp_arena_done;
      for (size_t i = 0; i < mp_mod->startpos[0].point_count; ++i) {
        struct rvn_mp_point pt = mp_mod->startpos[0].points[i];
        if (spawn_nav(&nav, &mp_walkmap, mp_level, pt.x, pt.y, pt.z) == RVN_WALK_OK) {
          spawned = 1;
          break;
        }
      }
mp_arena_done:
      rvn_vfs_destroy(&mp_vfs);
      free(mp_mod);
      if (!spawned) {
        rvn_world_free(&mp_world);
        rvn_walkmap_free(&mp_walkmap);
        fprintf(stderr, "revenantport: multiplayer arena load or spawn failed\n");
        goto cleanup_world;
      }
      rvn_world_free(&world);
      world = mp_world;
      rvn_walkmap_free(&walkmap);
      walkmap = mp_walkmap;
      level = mp_level;
      g_render.have_spawn = 1;
      g_render.nav = &nav;
      g_render.walkmap = &walkmap;
      g_render.world_ptr = &world;
      if (have_catalog && !player_t) player_t = select_heroes(&catalog);
      printf("MP_ARENA module=%s level=%d sectors=%u entities=%u spawn=%d,%d,%d\n",
             live_cfg.mp_module_path, level, world.sector_count, world.entity_count,
             nav.walker.x, nav.walker.y, nav.walker.z);
    }
    if (g_render.runtime && live_cfg.endless_on && live_cfg.abyssal_depth > 0) {
      if (rvn_app_runtime_prepare_abyssal_floor(g_render.runtime, &world, &walkmap,
                                              have_catalog ? &catalog : NULL, &nav,
                                              err, sizeof err) < 0) {
        rvn_log(RVN_LOG_ERROR, "world", "Abyssal floor init failed: %s", err);
        fprintf(stderr, "revenantport: Abyssal floor init failed: %s\n", err);
        goto cleanup_world;
      }
      g_render.have_spawn = 1;
      g_render.nav = &nav;
      g_render.walkmap = &walkmap;
      g_render.world_ptr = &world;
      if (have_catalog && !player_t) {
        player_t = select_heroes(&catalog);
      }
      printf("ABYSSAL_FLOOR depth=%u level=%d entities=%u spawn=%d,%d floor_hash=%016" PRIx64 "\n",
             live_cfg.abyssal_depth, world.level, world.entity_count, nav.walker.x,
             nav.walker.y, rvn_endless_floor_digest(&g_render.runtime->floor));
    }
    g_render.player_type = player_t;
    if (g_render.have_spawn && world.entity_count >= RVN_SCENE_MAX_WORLD_MARKERS) {
      rvn_log(RVN_LOG_ERROR, "world",
              "world exceeds marker capacity for player spawn marker");
      fprintf(stderr, "revenantport: world exceeds marker capacity for player spawn marker\n");
      goto cleanup_world;
    }
    if (have_catalog) {
      g_render.catalog = &catalog;
      g_render.imagery_vfs = malloc(sizeof *g_render.imagery_vfs);
      if (!g_render.imagery_vfs) {
        rvn_log(RVN_LOG_WARN, "render", "imagery VFS allocation failed, using markers");
      }
      if (g_render.imagery_vfs) {
        rvn_vfs_init(g_render.imagery_vfs);
        enum rvn_vfs_err mount_result = rvn_vfs_mount_dir(g_render.imagery_vfs, data_dir);
        if (mount_result == RVN_VFS_OK) {
          enum rvn_vfs_err rvi_result =
              rvn_vfs_mount_zip_under(g_render.imagery_vfs, data_dir, "imagery.rvi");
          if (rvi_result == RVN_VFS_ERR_OOM) {
            rvn_log(RVN_LOG_WARN, "render", "imagery.rvi allocation failed, using markers");
            release_imagery_state();
          } else if (rvi_result != RVN_VFS_OK && rvi_result != RVN_VFS_ERR_NOT_FOUND) {
            rvn_log(RVN_LOG_WARN, "render",
                    "imagery.rvi mount failed (%s), using loose imagery files",
                    rvn_vfs_strerror(rvi_result));
          }
          if (g_render.have_spawn && g_render.imagery_vfs) {
            enum rvn_vfs_err rvr_result =
                rvn_vfs_mount_zip_under(g_render.imagery_vfs, data_dir, "resources.rvr");
            if (rvr_result != RVN_VFS_OK && rvr_result != RVN_VFS_ERR_NOT_FOUND)
              rvn_log(RVN_LOG_WARN, "render", "resources.rvr mount failed (%s)",
                      rvn_vfs_strerror(rvr_result));
          }
        } else {
          rvn_log(RVN_LOG_WARN, "render", "imagery mount failed (%s), using markers",
                  rvn_vfs_strerror(mount_result));
          release_imagery_state();
        }
      }
    }
    if (g_render.have_spawn &&
        init_spawn_combat(player_t ? player_t->name : spawn_loc) != 0) {
      rvn_log(RVN_LOG_ERROR, "world", "combat roster or HUD font initialization failed");
      goto cleanup_world;
    }
    if (g_render.imagery_vfs) {
      g_render.sprite_cache = rvn_sprite_cache_create(RVN_MAIN_SPRITE_CACHE_BYTES);
      g_render.frame_sprites =
          malloc(RVN_SCENE_MAX_WORLD_SPRITES * sizeof *g_render.frame_sprites);
      g_render.frame_markers =
          malloc(RVN_SCENE_MAX_WORLD_MARKERS * sizeof *g_render.frame_markers);
      g_render.adopt_drawn_items =
          malloc(RVN_SCENE_MAX_WORLD_SPRITES * sizeof *g_render.adopt_drawn_items);
      g_render.type_bounds =
          catalog.type_count > 0 ? calloc(catalog.type_count, sizeof *g_render.type_bounds) : NULL;
      if (!g_render.sprite_cache || !g_render.frame_sprites || !g_render.frame_markers ||
          !g_render.adopt_drawn_items ||
          (catalog.type_count > 0 && !g_render.type_bounds)) {
        rvn_log(RVN_LOG_WARN, "render",
                "sprite cache or frame buffer allocation failed, using markers");
        release_imagery_state();
      } else if (prepare_world_placements() != 0) {
        release_imagery_state();
      }
    }
    if (prepare_world_markers() != 0)
      goto cleanup_world;
  }

  /* L0-4: input registry with default bindings; the loaded INI overlays
   * data-driven binding overrides on top ([input] bind.<kind>.<code>). */
  rvn_input_init();
  {
    struct rvn_bind_table bt;
    uint32_t applied = 0, skipped = 0;

    rvn_input_bindings_load_ini(&g_ini, &bt, &applied, &skipped);
    {
      const char *name = rvn_settings_get(&g_ini, "input", "block", NULL);
      if (name && *name) {
        SDL_Keycode key = SDL_GetKeyFromName(name);
        if (key != SDLK_UNKNOWN) {
          if ((key >= SDLK_1 && key <= SDLK_4) || (key >= SDLK_F1 && key <= SDLK_F11) ||
              key == SDLK_j || key == SDLK_k || key == SDLK_l || key == SDLK_u ||
              key == SDLK_g || key == SDLK_t || key == SDLK_v || key == SDLK_x || key == SDLK_i ||
              key == SDLK_p || key == SDLK_n || key == SDLK_m || key == SDLK_o ||
              key == SDLK_LEFTBRACKET || key == SDLK_RIGHTBRACKET || key == SDLK_ESCAPE ||
              key == SDLK_RETURN || key == SDLK_SPACE || key == SDLK_w || key == SDLK_a ||
              key == SDLK_s || key == SDLK_d || key == SDLK_UP || key == SDLK_DOWN ||
              key == SDLK_LEFT || key == SDLK_RIGHT || key_bound_in_table(&bt, key))
            rvn_log(RVN_LOG_WARN, "settings", "input block key '%s' conflicts with a hotkey or binding; using B", name);
          else g_render.block_key = key;
        }
      }
      if (g_render.block_key == SDLK_b && key_bound_in_table(&bt, SDLK_b)) {
        rvn_log(RVN_LOG_WARN, "settings", "input block fallback B is bound; block key disabled");
        g_render.block_key = SDLK_UNKNOWN;
      }
    }
    if (rvn_input_bindings_set(&bt) != 0)
      rvn_log(RVN_LOG_WARN, "input",
              "binding overlay rejected — defaults in effect");
    else if (applied || skipped)
      rvn_log(RVN_LOG_INFO, "settings",
              "input bindings: %u overrides applied, %u skipped", applied,
              skipped);
  }

  rvn_log(RVN_LOG_INFO, "core",
          "revenantport %s starting (tick rate %ld Hz, provisional per D-010/OPEN-016)",
          RVN_VERSION_STR, app.tick_rate);

  if (rvn_platform_boot(&app, ticks > 0, err, sizeof err) != 0) {
    rvn_log(RVN_LOG_ERROR, "platform", "boot failed: %s", err);
    goto cleanup_platform;
  }

  /* 640x480 logical scene (deterministic compose) presented
   * through the selected backend — AUTO resolves to gles2/sw/null. */
  if (rvn_scene_init(&g_render.scene, 640, 480,
                     data_dir ? RVN_SCENE_PATTERN_WORLD :
                                RVN_SCENE_PATTERN_TEST) != 0 ||
      rvn_frame_alloc(&g_render.fb, g_render.scene.width,
                      g_render.scene.height) != 0) {
    rvn_log(RVN_LOG_ERROR, "render", "scene/frame allocation failed");
    goto cleanup_platform;
  }
  g_render.world_active = data_dir != NULL;

  if (g_render.runtime) {
    if (rvn_app_runtime_init_world(g_render.runtime, data_dir ? &world : NULL,
                                   g_render.have_spawn ? &walkmap : NULL,
                                   have_catalog ? &catalog : NULL,
                                   g_render.have_spawn ? &g_render.char_catalog : NULL,
                                   g_render.have_spawn ? &nav : NULL,
                                   ticks == 0, err, sizeof err) < 0) {
      fprintf(stderr, "revenantport: app runtime world init failed: %s\n", err);
      goto cleanup_platform;
    }
    if (import_sav_path) {
      int32_t old_level = g_render.world_mut ? g_render.world_mut->level : 0;
      int sav_rc = rvn_app_runtime_import_retail_sav_live(g_render.runtime, g_render.world_mut,
          g_render.walkmap_mut, g_render.catalog, g_render.combatants,
          g_render.combatant_count, g_render.have_spawn ? &nav : NULL, import_sav_path);
      if (sav_rc < 0) {
        fprintf(stderr, "revenantport: failed to import SAV '%s'\n", import_sav_path);
        goto cleanup_platform;
      }
      if (sav_rc == 1 || (g_render.world_mut && g_render.world_mut->level != old_level)) {
        rebuild_loaded_world_view();
        if (g_render.failed) goto cleanup_platform;
        rvn_app_runtime_apply_combat_roster(g_render.runtime, g_render.combatants,
                                            g_render.combatant_count);
        if (g_render.combatants && g_render.combatant_count &&
            g_render.runtime->saved_roster && g_render.runtime->saved_roster_count &&
            g_render.runtime->saved_roster[0].char_idx >= 0)
          g_render.combatants[0].char_idx = g_render.runtime->saved_roster[0].char_idx;
      }
      sync_hero_gear_visuals();
    }
    if (import_chr_path) {
      if (rvn_app_runtime_import_retail_chr_live(g_render.runtime, g_render.combatants,
          g_render.combatant_count, g_render.have_spawn ? &nav : NULL, import_chr_path) != 0) {
        fprintf(stderr, "revenantport: failed to import CHR '%s'\n", import_chr_path);
        goto cleanup_platform;
      }
      sync_hero_gear_visuals();
    }
    {
      struct rvn_screen_options *opts = &g_render.runtime->screen.opts;
      const char *sections[] = {"audio", "audio", "video", "gameplay", "video", "video"};
      const char *keys[] = {"master_vol", "music_vol", "gamma", "violence", "show_fps", "enhanced"};
      uint8_t *values[] = {&opts->master_vol, &opts->music_vol, &opts->gamma_x100,
                           &opts->violence_level, &opts->show_fps, &opts->enhanced_gfx};
      const long mins[] = {0, 0, 50, 0, 0, 0};
      const long maxs[] = {100, 100, 200, 3, 1, 1};
      for (size_t n = 0; n < sizeof keys / sizeof keys[0]; n++) {
        if (rvn_settings_get(&g_ini, sections[n], keys[n], NULL)) {
          long value = rvn_settings_geti(&g_ini, sections[n], keys[n], *values[n]);
          if (value < mins[n]) value = mins[n];
          if (value > maxs[n]) value = maxs[n];
          *values[n] = (uint8_t)value;
        }
      }
      g_render.saved_opts = g_render.runtime->screen.opts;
      g_render.saved_opts_valid = 1u;
    }
    if (live_cfg.coop_seats > 1 && !g_render.runtime->coop_active) {
      fprintf(stderr, "revenantport: local co-op initialization failed\n");
      goto cleanup_platform;
    }
    if (!g_render.have_hud_font) {
      if (rvn_ui_font_init_builtin(&g_render.hud_font) != 0) {
        fprintf(stderr, "revenantport: built-in UI font initialization failed\n");
        goto cleanup_platform;
      }
      g_render.have_hud_font = 1;
    }
    rvn_screen_sync_input_ctx(&g_render.runtime->screen);
  }

  cfg.tick_rate = (uint32_t)app.tick_rate;
  cfg.max_ticks = ticks > 0 ? (uint32_t)ticks : 0;
  cfg.on_tick = on_tick;
  cfg.on_present = NULL;
  cfg.on_event = on_event; /* headless never polls, so --ticks stays pure */
  cfg.ud = &executed;

  if (data_dir) {
    attach_world_view();
    if (g_render.have_spawn) {
      if (g_render.runtime && g_render.runtime->coop_active)
        sync_coop_placements();
      refresh_spawn_marker();
    }
    g_render.headless = ticks > 0;
    if (!g_render.runtime)
      rvn_input_set_context(RVN_CTX_GAMEPLAY);
  }
  snap_interp_state();
  if (rvn_present_init(&g_render.pres, rvn_platform_window(), backend,
                       (int)app.vsync, err, sizeof err) != 0) {
    if (backend != RVN_BACKEND_AUTO || data_dir != NULL) {
      rvn_log(RVN_LOG_ERROR, "render", "%s present failed: %s",
              backend == RVN_BACKEND_AUTO ? "--data" : rvn_backend_name(backend),
              err);
      goto cleanup_platform;
    }
    rvn_log(RVN_LOG_WARN, "render",
            "present init failed (%s) — running without present", err);
    rvn_frame_free(&g_render.fb);
    rvn_frame_free(&g_render.hud_fb);
  } else {
    cfg.on_present = on_present;
    cfg.on_present_interp = on_present_interp;
    cfg.present_rate = 0u;
  }

  start_world_sprite_loader();
  rc = rvn_platform_run_loop(&cfg) != 0;

  {
    const uint64_t frames = g_render.frames_ok;
    const char *pbe =
        g_render.pres && !g_render.failed
            ? rvn_backend_name(rvn_present_backend(g_render.pres)) : "none";

    if (g_render.failed || (data_dir && ticks > 0 && frames == 0))
      rc = 1;
    rvn_log(RVN_LOG_INFO, "input",
            "run complete: %" PRIu64 " commands, %u devices, %u dropped",
            g_input.cmds, rvn_input_device_count(), rvn_input_dropped());
    rvn_log(RVN_LOG_INFO, "platform",
            "run complete: %" PRIu64 " ticks executed, %" PRIu64
            " frames presented (%s)",
            executed, frames, pbe);
    if (ticks > 0)
      printf("RESULT ticks=%" PRIu64 " rate=%ld present=%s frames=%" PRIu64
             " cmds=%" PRIu64 "\n",
             executed, app.tick_rate, pbe, frames, g_input.cmds);
  }
  if (!rc && g_render.runtime) {
    int export_paths_alias = export_sav_path && export_chr_path &&
        paths_alias(export_sav_path, export_chr_path);
    if (export_paths_alias) {
      fprintf(stderr, "revenantport: --export-sav and --export-chr refer to the same file\n");
      rc = 1;
    }
    if (export_sav_path && !export_paths_alias &&
        rvn_app_runtime_export_retail_sav_live(g_render.runtime, g_render.combatants,
            g_render.combatant_count, g_render.have_spawn ? &nav : NULL, export_sav_path) != 0) {
      fprintf(stderr, "revenantport: failed to export SAV '%s'\n", export_sav_path);
      rc = 1;
    }
    if (export_chr_path && !export_paths_alias &&
        rvn_app_runtime_export_retail_chr_live(g_render.runtime, g_render.combatants,
            g_render.combatant_count, g_render.have_spawn ? &nav : NULL, export_chr_path) != 0) {
      fprintf(stderr, "revenantport: failed to export CHR '%s'\n", export_chr_path);
      rc = 1;
    }
  }
  flush_runtime_settings();
cleanup_platform:
  memset(g_render.fog_chunks, 0, sizeof g_render.fog_chunks);
  g_render.fog_touch_seq = 0u;
  g_render.fog_campaign_gen = 0u;
  g_render.fog_vm_rows = 0u;
  g_render.fog_persist_warned = 0u;
  sprite_loader_stop(&g_render.loader);
  rvn_present_shutdown(&g_render.pres);
  rvn_frame_free(&g_render.fb);
  rvn_frame_free(&g_render.hud_fb);
  g_render.gpu_world_disabled = 0;
  if (g_render.runtime && rvn_app_runtime_flush_pending_deaths(g_render.runtime) != 0) {
    fprintf(stderr, "revenantport: failed to persist pending hardcore deaths\n");
    rc = 1;
  }
  restore_arena_weapons();
  rvn_app_runtime_destroy(g_render.runtime);
  g_render.runtime = NULL;
  rvn_platform_shutdown();
  rvn_input_shutdown();
cleanup_world:
  if (g_render.runtime)
    rvn_app_runtime_destroy(g_render.runtime);
  free(g_render.sector_boxes);
  free(g_render.spawn_markers);
  free(g_render.markers);
  free(g_render.world_lights);
  free(g_render.flame_fx);
  rvn_walkmap_free(&walkmap);
  release_imagery_state();
  free_spawn_combat();
  rvn_catalog_free(&catalog);
  rvn_world_free(&world);
  rvn_log_close();
  return rc;
}
