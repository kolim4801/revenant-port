/* SPDX-License-Identifier: GPL-3.0-or-later */
/* revenantport entry point (L0-2..L0-5): CLI, settings INI, logging, SDL2
 * window, fixed-tick run loop, the render present path, the input pipeline
 * (multi-seat registry, bindings, menus-only touch) and the determinism
 * gate (--replay: same scripted inputs => identical sim digest, D-009/D-010).
 * Game code and data arrive with later slices; the L0-1 component banner
 * lives on in tests/test_components.c. */
#include <inttypes.h>
#include <limits.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL.h>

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

enum { RVN_PREFETCH_CAP = 32 };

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
};

struct prefetch_done {
  char path[RVN_SPRITE_PATH_MAX];
  struct rvn_sprite_bound *bound;
  struct rvn_sprite_decoded decoded;
};

struct sprite_loader {
  struct rvn_mutex *mu;
  struct rvn_cond *cv;
  struct rvn_thread *thread;
  const struct rvn_vfs *vfs;
  size_t max_sprite_bytes;
  size_t staging_budget;
  int stop;
  char inflight_path[RVN_SPRITE_PATH_MAX];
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
  uint32_t cooldown, placement_idx;
  char imagery_base[128], combat_key[RVN_SPRITE_PATH_MAX];
  struct rvn_sprite_bound combat_bound;
  struct actor_frames frames;
  struct rvn_actor3d_slot actor_slot;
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

/* L0-3 present path state: 640x480 logical presentation (ARCHITECTURE.md),
 * composed deterministically and pushed through the active backend. */
static struct render_ctx {
  struct rvn_app_runtime *runtime;
  struct rvn_present *pres;
  struct rvn_frame fb;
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
  uint32_t combatant_count;
  struct rvn_rng combat_rng;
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
  uint32_t *roof_placements;
  uint32_t roof_placement_count;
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
  float move_ramp, move_accum;
  float cam_fx, cam_fy, cam_fz;
  uint8_t cam_smooth_init;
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
  int32_t script_choice_focus;
  uint8_t script_advance_req;
  uint8_t script_choose_req;
  int32_t script_choose_idx;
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
  uint64_t frames_ok; /* frames successfully presented (survives teardown) */
} g_render;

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

  struct placement_order *order = malloc(count * sizeof *order);
  struct rvn_sprite_placement *sorted = malloc(count * sizeof *sorted);

  if (!order || !sorted) {
    free(order);
    free(sorted);
    return -1;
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
  memcpy(placements, sorted, count * sizeof *sorted);
  free(order);
  free(sorted);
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

static int step_npc_toward(struct rvn_combatant *enemy, int32_t tx, int32_t ty)
{
  if (!g_render.walkmap || g_render.headless)
    return 0;
  const int64_t dx = (int64_t)tx - enemy->x;
  const int64_t dy = (int64_t)ty - enemy->y;
  const double d = sqrt((double)dx * (double)dx + (double)dy * (double)dy);
  if (d < 1.0)
    return 0;
  int32_t sx = (int32_t)((double)dx * 3.0 / d + (dx >= 0 ? 0.5 : -0.5));
  int32_t sy = (int32_t)((double)dy * 3.0 / d + (dy >= 0 ? 0.5 : -0.5));
  if (!sx && !sy) {
    if (llabs(dx) >= llabs(dy)) sx = dx > 0 ? 1 : -1;
    else sy = dy > 0 ? 1 : -1;
  }
  const int16_t ground = rvn_walkmap_sample(g_render.walkmap, enemy->x, enemy->y);
  if (ground == RVN_WALK_VOID || ground == RVN_WALK_BLOCKED)
    return 0;
  const int32_t start_z =
      llabs((int64_t)ground - enemy->z) <= RVN_WALK_DEFAULT_STEP_DOWN ? ground : enemy->z;
  struct rvn_walker w = {
    .x = enemy->x, .y = enemy->y, .z = start_z,
    .step_up = RVN_WALK_DEFAULT_STEP_UP, .step_down = RVN_WALK_DEFAULT_STEP_DOWN
  };
  if (rvn_walker_step(&w, g_render.walkmap, sx, sy) != RVN_WALK_OK)
    return 0;
  if (w.x == enemy->x && w.y == enemy->y && w.z == enemy->z)
    return 0;
  enemy->x = w.x;
  enemy->y = w.y;
  enemy->z = w.z;
  enemy->facing = rvn_nav_facing_from_delta(
      clamp_camera(dx, INT32_MIN, INT32_MAX),
      clamp_camera(dy, INT32_MIN, INT32_MAX));
  return 1;
}

static const char *hero_anim_state(const struct rvn_combatant *c, uint8_t moving)
{
  if (c && (c->hp <= 0 || c->state == RVN_COMBAT_DEAD))
    return "dead";
  if (c && c->state != RVN_COMBAT_IDLE)
    return c->anim_state[0] ? c->anim_state : "swing";
  const int armed = c && (c->weapon_mask & RVN_WM_SWORD) != 0u;
  if (moving)
    return armed ? "combat_walk" : "walk";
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

static void remap_placement_index(uint32_t from, uint32_t to)
{
  if (g_render.spawn_placement_idx == from)
    g_render.spawn_placement_idx = to;
  for (uint32_t i = 1; i < g_render.combatant_count; i++) {
    if (g_render.npcs[i - 1].placement_idx == from)
      g_render.npcs[i - 1].placement_idx = to;
  }
  for (uint32_t s = 1; s < g_render.coop_seat_count; s++) {
    if (g_render.coop_placement_idx[s] == from)
      g_render.coop_placement_idx[s] = to;
  }
}

static void move_placement(uint32_t *index, struct rvn_sprite_placement p)
{
  struct rvn_sprite_placement *placements = g_render.placements;
  const int64_t depth = (int64_t)p.x + p.y;
  uint32_t idx = *index;

  while (idx > 0 && (int64_t)placements[idx - 1].x + placements[idx - 1].y > depth) {
    placements[idx] = placements[idx - 1];
    remap_placement_index(idx - 1, idx);
    idx--;
  }
  while (idx + 1 < g_render.placement_count &&
         (int64_t)placements[idx + 1].x + placements[idx + 1].y < depth) {
    placements[idx] = placements[idx + 1];
    remap_placement_index(idx + 1, idx);
    idx++;
  }
  placements[idx] = p;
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
    move_placement(&g_render.spawn_placement_idx, p);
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
    g_render.scene.world.cam_x = clamp_camera((int64_t)g_render.runtime->coop.cam_x + ox, INT32_MIN, INT32_MAX);
    g_render.scene.world.cam_y = clamp_camera((int64_t)g_render.runtime->coop.cam_y + oy, INT32_MIN, INT32_MAX);
    g_render.scene.world.cam_z = clamp_camera(leader->nav.walker.z, INT32_MIN, INT32_MAX);
    g_render.scene.world.zoom_shift = g_render.runtime->coop.zoom_shift;
  }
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
    } else if (base[0] && (nav->moving || nav->facing != RVN_FACE_S)) {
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

static float yaw_from_world_delta(float dx, float dy)
{
  const float tau = 6.28318530717958647692f;
  float yaw = atan2f(dx - dy, -(dx + dy));
  if (yaw < 0) yaw += tau;
  return yaw < tau ? yaw : 0;
}

static void clear_mouse_steer(void)
{
  g_render.mouse_steer_active = 0;
  g_render.mouse_steer_x = g_render.mouse_steer_y = 0;
}

static int switch_world_level(int32_t next_lvl, int32_t x, int32_t y, int32_t z);

#include "script_live.inc.h"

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

  *executed += 1;
  /* L0-4: stamp this tick, then drain every seat's queue — the sim will
   * consume exactly this interface from its slice on. */
  rvn_input_begin_tick(tick_index);
  for (uint8_t seat = 0; seat < RVN_SEAT_MAX; seat++) {
    while (rvn_input_take(seat, &cmd)) {
      g_input.cmds++;
      rvn_log(RVN_LOG_TRACE, "input",
              "tick %" PRIu64 " seat %u: %s %s (edge %u, value %d)",
              cmd.tick, (unsigned)cmd.seat, rvn_action_name(cmd.action),
              rvn_action_is_menu(cmd.action) ? "menu" : "gameplay",
              (unsigned)cmd.edge, (int)cmd.value);
      if (g_render.runtime) {
        int handled = rvn_app_runtime_handle_cmd(
            g_render.runtime, &cmd, g_render.combatants, g_render.combatant_count,
            g_render.have_spawn ? nav : NULL, &g_render.combat_rng);
        if (g_render.runtime->screen.should_quit) {
          rvn_platform_request_quit();
          return;
        }
        if (rvn_app_runtime_menu_blocks_gameplay(g_render.runtime)) {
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
        if (g_render.have_spawn && g_render.combatant_count > 0 &&
            !g_render.script_control_locked &&
            !(g_render.runtime && g_render.runtime->campaign &&
              g_render.runtime->campaign->vm.state == RVN_SCRIPT_VM_WAIT_RESPONSE)) {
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
          rvn_combat_start_attack(player, &g_render.char_catalog, 1, dist);
        } else if (!g_render.have_spawn && view->zoom_shift > 0) {
          view->zoom_shift--;
        }
        break;
      case RVN_ACT_INTERACT: {
        if (cmd.edge != RVN_EDGE_PRESS)
          break;
        const struct rvn_catalog_exit *exit_def = NULL;
        if (g_render.have_spawn &&
            rvn_nav_try_exit(nav, g_render.world_ptr, g_render.catalog,
                             RVN_NAV_DEFAULT_INTERACT_DIST, &exit_def)) {
          if (exit_def->level == nav->level) {
            if (spawn_nav(nav, g_render.walkmap, nav->level,
                          exit_def->x, exit_def->y, exit_def->z) == RVN_WALK_OK)
              teleported = 1;
          } else if (switch_world_level(exit_def->level, exit_def->x,
                                        exit_def->y, exit_def->z) == 0) {
            teleported = 1;
            player = g_render.combatants;
          }
        } else if (g_render.have_spawn && script_live_try_interact()) {
          /* Started DIALOG/USE/ACTIVATE script trigger. */
        } else if (view->zoom_shift < 8) {
          view->zoom_shift++;
        }
        break;
      }
      default:
        break;
      }
    }
  }
  if (g_render.runtime) {
    const int load_rc = rvn_app_runtime_process_save_op(
        g_render.runtime, g_render.world_mut, g_render.walkmap_mut,
        g_render.catalog, g_render.combatants, g_render.combatant_count,
        g_render.have_spawn ? nav : NULL);
    if (g_render.runtime->screen.should_quit) {
      rvn_platform_request_quit();
      return;
    }
    if (load_rc == 2) {
      rebuild_loaded_world_view();
      if (g_render.failed)
        return;
      rvn_app_runtime_apply_combat_roster(g_render.runtime, g_render.combatants,
                                         g_render.combatant_count);
      player = g_render.combatants;
    }
    if (load_rc >= 1) {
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
      before_combat = rvn_combat_digest(g_render.combatants, g_render.combatant_count);
    }
  }
  if (rvn_app_runtime_menu_blocks_gameplay(g_render.runtime)) {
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
    script_live_tick();
    player = g_render.combatants;
    const int script_locked = g_render.script_control_locked ||
        (g_render.runtime && g_render.runtime->campaign &&
         g_render.runtime->campaign->vm.state == RVN_SCRIPT_VM_WAIT_RESPONSE);
    if (!g_render.hero_yaw_init[0] || teleported) {
      g_render.hero_target_yaw[0] = (float)(nav->facing & 7u) * 0.7853981633974483f;
      g_render.hero_yaw_init[0] = 1;
    }
    const enum rvn_combat_state prev_p_state =
        g_render.combatant_count > 0 ? player->state : RVN_COMBAT_IDLE;
    const uint32_t prev_p_hits =
        g_render.combatant_count > 0 ? player->hits_landed : 0u;
    const uint32_t prev_p_blk =
        g_render.combatant_count > 0 ? player->hits_blocked : 0u;
    int32_t move_x = clamp_camera(total_x, -RVN_NAV_AXIS_MAX, RVN_NAV_AXIS_MAX);
    int32_t move_y = clamp_camera(total_y, -RVN_NAV_AXIS_MAX, RVN_NAV_AXIS_MAX);
    if (script_locked) {
      move_x = 0;
      move_y = 0;
      clear_mouse_steer();
    }
    if (!script_locked && g_render.mouse_steer_active && rvn_input_seat_paused(0) <= 0 && total_x == 0 && total_y == 0) {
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
    const int can_move = (!teleported &&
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
      g_render.move_accum += 4.70f * g_render.tick_dt_frames *
          g_render.move_ramp * turn_align;
      int32_t step = (int32_t)floorf(g_render.move_accum);
      if (step < 0) step = 0;
      g_render.move_accum -= (float)step;
      g_render.hero_move_hold[0] = 4u;
      if (step > 0)
        rvn_nav_step(nav, g_render.walkmap, move_x, move_y, step);
    } else {
      g_render.move_accum = 0.0f;
      if (!teleported && (g_render.combatant_count == 0 || rvn_combat_can_move(player))) {
        rvn_nav_step(nav, g_render.walkmap, 0, 0, 0);
        /* Zero speed is a nav no-op; clear the live animation explicitly. */
        nav->moving = 0u;
        nav->anim_tick = 0u;
      }
    }
    if (g_render.combatant_count > 0) {
      sync_spawn_combatant(nav);
      const struct rvn_char_catalog *chars = &g_render.char_catalog;
      for (uint32_t i = 1; i < g_render.combatant_count; i++) {
        struct rvn_combatant *enemy = &g_render.combatants[i];
        struct npc_render_slot *npc = &g_render.npcs[i - 1];
        npc->moving = 0u;
        if (!npc->target_yaw_init) {
          npc->target_yaw = (float)(enemy->facing & 7u) * 0.7853981633974483f;
          npc->target_yaw_init = 1;
        }
        if (enemy->hp <= 0)
          continue;
        if (npc->script_deleted || npc->script_invisible)
          continue;
        if (npc->script_walk_active) {
          const int64_t dx = (int64_t)npc->script_walk_x - enemy->x;
          const int64_t dy = (int64_t)npc->script_walk_y - enemy->y;
          if (dx * dx + dy * dy <= 16 * 16) {
            npc->script_walk_active = 0u;
            npc->script_walk_blocking = 0u;
          } else {
            npc->target_yaw = yaw_from_world_delta((float)dx, (float)dy);
            if (step_npc_toward(enemy, npc->script_walk_x, npc->script_walk_y))
              npc->moving = 1u;
          }
          continue;
        }
        if (npc->script_passive && !npc->script_aggressive)
          continue;
        const struct rvn_char_def *enemy_def =
            enemy->char_idx >= 0 && (uint32_t)enemy->char_idx < chars->char_count
                ? &chars->chars[enemy->char_idx] : NULL;
        const int32_t engage = enemy_def && enemy_def->combat_range > 0 ?
            enemy_def->combat_range : 96;
        struct rvn_app_runtime *rt = g_render.runtime;
        uint32_t seat_count = (rt && rt->coop_active && rt->cfg.coop_seats > 1) ?
            rt->cfg.coop_seats : 1u;
        if (seat_count > RVN_ENDLESS_MAX_SEATS)
          seat_count = RVN_ENDLESS_MAX_SEATS;
        const uint64_t max_sense_d2 = 360u * 360u;
        uint64_t best_d2 = 0;
        int32_t best_x = 0, best_y = 0;
        int has_target = 0;
        for (uint32_t s = 0; s < seat_count; s++) {
          const struct rvn_combatant *cand = player;
          int32_t cand_x = player->x, cand_y = player->y, cand_z = player->z;
          if (s > 0) {
            if (!rt->coop.seats[s].active || !rt->coop.seats[s].alive)
              continue;
            cand = &rt->coop_combatants[s];
            cand_x = rt->coop.seats[s].nav.walker.x;
            cand_y = rt->coop.seats[s].nav.walker.y;
            cand_z = rt->coop.seats[s].nav.walker.z;
          }
          if (cand->hp <= 0 || cand->state == RVN_COMBAT_DEAD ||
              (rt && rt->endless_ready && rt->cfg.endless_hardcore && rt->hero[s].hc_dead))
            continue;
          const int32_t cand_char_idx = cand->char_idx >= 0 ? cand->char_idx : player->char_idx;
          const struct rvn_char_def *cand_def =
              cand_char_idx >= 0 && (uint32_t)cand_char_idx < chars->char_count
                  ? &chars->chars[cand_char_idx] : NULL;
          if (!enemy_def || !cand_def || (!(npc->script_aggressive && s == 0) && !rvn_char_is_hostile(enemy_def, cand_def, 0)) ||
              llabs((int64_t)cand_z - enemy->z) > RVN_COMBAT_MAX_Z_REACH)
            continue;
          const uint64_t d2 = planar_distance_sq(cand_x, cand_y, enemy->x, enemy->y);
          if (d2 <= max_sense_d2 && (!has_target || d2 < best_d2)) {
            best_d2 = d2;
            best_x = cand_x;
            best_y = cand_y;
            has_target = 1;
          }
        }
        if (!has_target)
          continue;
        if (best_x != enemy->x || best_y != enemy->y)
          npc->target_yaw = yaw_from_world_delta(
              (float)((int64_t)best_x - enemy->x), (float)((int64_t)best_y - enemy->y));
        if (enemy->state != RVN_COMBAT_IDLE)
          continue;
        uint32_t *cooldown = &npc->cooldown;
        if (best_d2 > (uint64_t)engage * engage || (*cooldown > 0u && best_d2 > 76u * 76u)) {
          if (step_npc_toward(enemy, best_x, best_y)) {
            npc->moving = 1u;
            if (*cooldown > 0u)
              (*cooldown)--;
            continue;
          }
        }
        if (best_d2 > (uint64_t)engage * engage)
          continue;
        enemy->facing = rvn_nav_facing_from_delta(
            clamp_camera((int64_t)best_x - enemy->x, INT32_MIN, INT32_MAX),
            clamp_camera((int64_t)best_y - enemy->y, INT32_MIN, INT32_MAX));
        if (*cooldown > 0) {
          (*cooldown)--;
          continue;
        }
        int32_t dist = (int32_t)sqrt((double)best_d2);
        if ((uint64_t)dist * dist > best_d2)
          dist--;
        rvn_combat_start_attack(enemy, chars, 0, dist);
        *cooldown = 15u;
        if (enemy_def->attack_freq_min >= 0 &&
            enemy_def->attack_freq_max > 0 &&
            enemy_def->attack_freq_max >= enemy_def->attack_freq_min) {
          const uint32_t min = (uint32_t)enemy_def->attack_freq_min;
          const uint32_t max = (uint32_t)enemy_def->attack_freq_max;
          *cooldown = min + rvn_rng_below(&g_render.combat_rng, max - min + 1u);
        }
      }
      rvn_app_runtime_step_combat(g_render.runtime, tick_index, g_render.combatants,
                                  g_render.combatant_count, &g_render.combat_rules,
                                  &g_render.char_catalog, &g_render.combat_rng);
      if (g_render.runtime) {
        if (player->state == RVN_COMBAT_WINDUP && prev_p_state == RVN_COMBAT_IDLE)
          rvn_app_runtime_play_sfx(g_render.runtime, RVN_SFX_SWING);
        if (player->hits_landed > prev_p_hits)
          rvn_app_runtime_play_sfx(g_render.runtime, RVN_SFX_HIT);
        if (player->hits_blocked > prev_p_blk)
          rvn_app_runtime_play_sfx(g_render.runtime, RVN_SFX_BLOCK);
        if (nav->moving && (nav->anim_tick % 10u) == 1u)
          rvn_app_runtime_play_sfx(g_render.runtime, RVN_SFX_STEP);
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
        g_render.cam_fx = tx;
        g_render.cam_fy = ty;
        g_render.cam_fz = tz;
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
            nav->moving || g_render.hero_move_hold[0] > 0);
        if (g_render.script_hero_anim_ticks > 0u && g_render.script_hero_anim[0])
          st = g_render.script_hero_anim;
        const int walking = strcmp(st, "walk") == 0 || strcmp(st, "combat_walk") == 0 ||
            strcmp(st, "run") == 0 || strcmp(st, "combat_run") == 0;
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
                (npc->moving ? "combat_walk" : "stand"));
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
    rvn_app_runtime_tick(g_render.runtime, tick_index, g_render.walkmap,
                         g_render.combatants, g_render.combatant_count,
                         &g_render.char_catalog, g_render.have_spawn ? nav : NULL,
                         &g_render.combat_rng);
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
            hero_anim_state(ac, cs->nav.moving || g_render.hero_move_hold[s] > 0),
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
  if (ui_pointer_active || (event &&
      ((event->type == SDL_MOUSEBUTTONUP && event->button.button == SDL_BUTTON_RIGHT &&
        event->button.which != SDL_TOUCH_MOUSEID) ||
       (event->type == SDL_WINDOWEVENT && event->window.event == SDL_WINDOWEVENT_FOCUS_LOST))))
    clear_mouse_steer();
  if (event && script_live_on_event(event))
    return;
  if (!ui_pointer_active && g_render.runtime && event &&
      event->type == SDL_KEYDOWN && !event->key.repeat) {
    const SDL_Keycode sym = event->key.keysym.sym;
    if (sym == SDLK_LEFTBRACKET) {
      rvn_app_runtime_cycle_spell(g_render.runtime, -1);
      return;
    }
    if (sym == SDLK_RIGHTBRACKET) {
      rvn_app_runtime_cycle_spell(g_render.runtime, 1);
      return;
    }
    if (sym >= SDLK_1 && sym <= SDLK_9) {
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
    if (x < 0 || x >= w || y < 0 || y >= h || lx < 0 || ly < 0 ||
        lx >= (has_hud ? (int64_t)g_render.fb.w * 452 / 640 : (int32_t)g_render.fb.w) ||
        ly >= (has_hud ? (int64_t)g_render.fb.h * 420 / 480 : (int32_t)g_render.fb.h)) {
      if (event->type == SDL_MOUSEMOTION)
        clear_mouse_steer();
      return;
    }
    if (event->type == SDL_MOUSEBUTTONDOWN && event->button.button == SDL_BUTTON_LEFT) {
      int32_t wx, wy;
      if (rvn_nav_screen_to_world(&g_render.scene.world, g_render.fb.w, g_render.fb.h,
          lx, ly, g_render.nav->walker.z, &wx, &wy) == 0)
        rvn_nav_set_goal(g_render.nav, wx, wy);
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
  struct sprite_loader *l = ud;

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
    memcpy(l->inflight_path, job.path, sizeof job.path);
    l->inflight_bytes = need;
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
    l->inflight_bytes = 0;
    l->inflight_path[0] = '\0';
    const size_t live = loader_live_bytes(l);
    if (!l->stop && l->done_count < RVN_PREFETCH_CAP && live <= l->staging_budget &&
        px_bytes <= l->staging_budget - live) {
      struct prefetch_done *done = &l->done[l->done_count++];
      memcpy(done->path, job.path, sizeof done->path);
      done->bound = job.bound;
      done->decoded = decoded;
      l->done_bytes += px_bytes;
    } else {
      rvn_sprite_decoded_free(&decoded);
    }
    rvn_mutex_unlock(l->mu);
  }
}

static void sprite_loader_stop(struct sprite_loader *l)
{
  if (l->mu) {
    rvn_mutex_lock(l->mu);
    l->stop = 1;
    rvn_cond_signal(l->cv);
    rvn_mutex_unlock(l->mu);
  }
  rvn_thread_join(l->thread);
  for (uint32_t i = 0; i < l->done_count; i++)
    rvn_sprite_decoded_free(&l->done[i].decoded);
  rvn_cond_destroy(l->cv);
  rvn_mutex_destroy(l->mu);
  memset(l, 0, sizeof *l);
}

static void release_imagery_state(void)
{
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
  free(g_render.roof_placements);
  g_render.roof_placements = NULL;
  g_render.roof_placement_count = 0;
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
  g_render.script_control_locked = 0;
  g_render.script_hero_invisible = 0;
  g_render.script_hero_walk = 0;
  g_render.script_walk_timeout = 0;
  g_render.script_hero_anim[0] = '\0';
  g_render.script_hero_anim_ticks = 0;
  g_render.script_cam_override = 0;
  g_render.script_ev_head = g_render.script_ev_tail = 0;
  g_render.script_say_ticks = 0;
  g_render.script_speaker[0] = '\0';
  g_render.script_speaker_model[0] = '\0';
  g_render.script_say_text[0] = '\0';
  g_render.script_advance_req = 0;
  g_render.script_choose_req = 0;
  g_render.script_choice_focus = 0;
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
    if (l->cv)
      l->thread = rvn_thread_create(sprite_loader_worker, "rvn_sprite_io", l);
  }
  if (l->thread)
    return 0;
  sprite_loader_stop(l);
  return -1;
}

/* Reserve pending frames alongside visible residents; never render these
 * extra placements. Cache adoption remains subject to prepare_frame(). */
static void prepare_actor_prefetch(void)
{
  g_render.prefetch_count = g_render.placement_count;
  memcpy(g_render.prefetch_placements, g_render.placements,
         g_render.placement_count * sizeof *g_render.placements);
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

static void attach_game_lighting(struct rvn_world_view *view)
{
  const int32_t level = g_render.have_spawn ? g_render.nav->level : g_render.world_mut->level;
  const struct rvn_catalog_area *area = g_render.catalog ?
      rvn_catalog_find_area(g_render.catalog, level, view->cam_x, view->cam_y) : NULL;
  view->bg_effect_id = ((area && ascii_ieq(area->bg_effect, "labback")) ||
                         (level >= 51 && level <= 58)) ? 1u : 0u;
  const int outdoor = level == 0 || level == 5;
  view->gain_cap_x100 = 300u;
  view->diffuse_floor_pct = 48u;
  view->sun_gain_x100 = 152u;
  view->display_gamma_x100 = 118u;
  view->ambient_enable = 1;
  view->ambient_r = 48;
  view->ambient_g = 48;
  view->ambient_b = 62;
  if (area) {
    /* Convert the VM ambient level to linear RGB gain. */
    const float strength = fminf(220.0f, fmaxf(56.0f, 44.0f + (float)area->amb_light * 5.0f));
    view->ambient_r = (uint8_t)(strength * area->amb_r / 255.0f);
    view->ambient_g = (uint8_t)(strength * area->amb_g / 255.0f);
    view->ambient_b = (uint8_t)(strength * area->amb_b / 255.0f);
  } else if (outdoor) {
    view->ambient_r = 52;
    view->ambient_g = 62;
    view->ambient_b = 68;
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
  } else if (level == 2 || level == 3 || level == 6) {
    view->ambient_r = 34;
    view->ambient_g = 28;
    view->ambient_b = 92;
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
  view->sun_gain_x100 = 162u;
  view->sun_r = 212;
  view->sun_g = 244;
  view->sun_b = 255;
  view->sun_dx = 0.50f;
  view->sun_dy = -0.25f;
  view->sun_dz = 0.8291562f;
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

static void push_actor3d_slot(struct rvn_actor3d_slot *slot, const char *model_path,
                              int32_t x, int32_t y, int32_t z, uint8_t class_id,
                              int alive, uint32_t *sprite_count)
{
  if (*sprite_count >= RVN_SCENE_MAX_WORLD_SPRITES)
    return;
  if (rvn_actor3d_slot_render(g_render.actor3d, slot, model_path,
                              x, y, z, class_id, 0u,
                              &g_render.frame_sprites[*sprite_count])) {
    (*sprite_count)++;
    if (alive && *sprite_count < RVN_SCENE_MAX_WORLD_SPRITES) {
      rvn_actor3d_shadow_sprite(g_render.actor3d, x, y, z,
                                &g_render.frame_sprites[*sprite_count]);
      (*sprite_count)++;
    }
  }
}

static void append_actor3d_and_vfx(struct rvn_world_view *view,
                                   uint32_t *sprite_count)
{
  const struct rvn_nav_actor *nav = g_render.nav;
  if (g_render.have_spawn && g_render.actor3d) {
    if (g_render.hero_is_actor3d[0] && !g_render.script_hero_invisible) {
      const int alive = g_render.combatant_count == 0 ||
          (g_render.combatants[0].hp > 0 &&
           g_render.combatants[0].state != RVN_COMBAT_DEAD);
      push_actor3d_slot(&g_render.hero_slots[0], g_render.hero_bases[0],
                        nav->walker.x, nav->walker.y, nav->walker.z,
                        0x0fu, alive, sprite_count);
    }
    if (g_render.runtime && g_render.runtime->coop_active) {
      for (uint32_t s = 1; s < g_render.coop_seat_count; s++) {
        if (!g_render.hero_is_actor3d[s])
          continue;
        const struct rvn_coop_seat *cs = &g_render.runtime->coop.seats[s];
        const struct rvn_combatant *ac = &g_render.runtime->coop_combatants[s];
        if (!cs->active)
          continue;
        const int alive = ac->hp > 0 && ac->state != RVN_COMBAT_DEAD && cs->alive;
        push_actor3d_slot(&g_render.hero_slots[s], g_render.hero_bases[s],
                          cs->nav.walker.x, cs->nav.walker.y, cs->nav.walker.z,
                          0x0fu, alive, sprite_count);
      }
    }
    for (uint32_t i = 1; i < g_render.combatant_count; i++) {
      struct npc_render_slot *npc = &g_render.npcs[i - 1];
      const struct rvn_combatant *enemy = &g_render.combatants[i];
      if (!npc->is_actor3d)
        continue;
      if (npc->script_deleted || npc->script_invisible)
        continue;
      if (planar_distance_sq(view->cam_x, view->cam_y, enemy->x, enemy->y) > 900u * 900u)
        continue;
      if (!rvn_world_sprite_overlaps_view(view, g_render.fb.w, g_render.fb.h,
                                          enemy->x, enemy->y, enemy->z,
                                          256u, 256u, 128, 192))
        continue;
      const int alive = enemy->hp > 0 && enemy->state != RVN_COMBAT_DEAD;
      push_actor3d_slot(&npc->actor_slot, npc->imagery_base,
                        enemy->x, enemy->y, enemy->z,
                        alive ? 0x05u : 0x00u, alive, sprite_count);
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
  for (uint32_t r = 0; r < g_render.roof_placement_count; r++) {
    const uint32_t p = g_render.roof_placements[r];
    const struct rvn_sprite_placement *placement = &g_render.placements[p];
    const char *path = placement->imagery;
    if ((int64_t)placement->z < (int64_t)player->z + 36)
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

static void on_present(uint64_t tick_index, void *ud)
{
  struct rvn_world_view *view = &g_render.scene.world;
  static struct rvn_sprite_prefetch_req reqs[RVN_PREFETCH_CAP];
  uint32_t req_count = 0;
  int enqueue_prefetch = 0;

  (void)ud;
  if (!g_render.pres || g_render.failed)
    return;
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
  view->clip_x0 = view->clip_y0 = 0;
  view->clip_x1 = view->clip_y1 = 0;
  if (draw_retail_hud && g_render.fb.w == 640u && g_render.fb.h == 480u) {
    view->clip_x1 = 468;
    view->clip_y1 = 432;
  }
  if (g_render.world_active) {
    attach_game_lighting(view);
    view->markers = g_render.base_markers;
    view->marker_count = g_render.base_marker_count;
    view->sprites = NULL;
    view->sprite_count = 0;
    if (g_render.sprite_cache && g_render.placement_count > 0) {
      uint32_t sprite_count = 0;
      uint32_t marker_count = 0;
      int assemble_rc = -1;

      if (g_render.headless) {
        assemble_rc = rvn_sprite_assemble_frame(
            g_render.sprite_cache, g_render.imagery_vfs, view,
            g_render.fb.w, g_render.fb.h, g_render.placements, g_render.placement_count,
            g_render.frame_sprites, RVN_SCENE_MAX_WORLD_SPRITES, &sprite_count,
            g_render.frame_markers, RVN_SCENE_MAX_WORLD_MARKERS, &marker_count);
        prepare_actor_prefetch();
        for (uint32_t i = g_render.placement_count;
             i < g_render.prefetch_count && i < g_render.placement_count + 4u; i++) {
          struct rvn_sprite sp;
          (void)rvn_sprite_cache_get(g_render.sprite_cache, g_render.imagery_vfs,
                                     g_render.prefetch_placements[i].imagery, &sp);
        }
      } else if (g_render.loader.thread) {
        struct sprite_loader *l = &g_render.loader;
        static struct prefetch_done local_done[RVN_PREFETCH_CAP];

        prepare_actor_prefetch();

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
          for (uint32_t j = 0; j < g_render.prefetch_count; j++) {
            const struct rvn_sprite_placement *p = &g_render.prefetch_placements[j];
            if (local_done[i].bound == p->bound &&
                !same_vfs_path(local_done[i].path, p->imagery)) {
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
            if (local_done[i].decoded.err == RVN_SPRITE_OK &&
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
          rvn_cond_signal(l->cv);
        rvn_mutex_unlock(l->mu);
        if (prepare_rc == 0) {
          assemble_rc = rvn_sprite_assemble_resident(
              g_render.sprite_cache, g_render.imagery_vfs, view,
              g_render.fb.w, g_render.fb.h, g_render.placements, g_render.placement_count,
              g_render.frame_sprites, RVN_SCENE_MAX_WORLD_SPRITES, &sprite_count,
              g_render.frame_markers, RVN_SCENE_MAX_WORLD_MARKERS, &marker_count,
              reqs, RVN_PREFETCH_CAP / 2u, &req_count);
        }
        if (assemble_rc == 0)
          enqueue_prefetch = 1;
        /* Probe first, then request exactly the validated RGBA/Z size. */
        for (uint32_t i = g_render.placement_count;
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
        append_actor3d_and_vfx(view, &sprite_count);
        if (g_render.runtime && sprite_count > 0)
          rvn_app_runtime_apply_overlays(g_render.runtime, g_render.frame_sprites, sprite_count,
                                         g_render.combatants, g_render.combatant_count);
        if (rvn_world_view_prepare(NULL, NULL, g_render.frame_markers, marker_count) == 0 &&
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
  /* Defer the live display transfer until the gameplay HUD is composed. */
  const uint8_t display_gamma = view->display_gamma_x100;
  view->display_gamma_x100 = 0;
  const int compose_result = rvn_scene_compose(&g_render.scene, &g_render.fb);
  view->display_gamma_x100 = display_gamma;
  view->sector_count = saved_sectors;
  if (compose_result == 0 && view->clip_x1 > 0u && view->clip_y1 > 0u) {
    const uint32_t x1 = view->clip_x1 < g_render.fb.w ? view->clip_x1 : g_render.fb.w;
    const uint32_t y1 = view->clip_y1 < g_render.fb.h ? view->clip_y1 : g_render.fb.h;
    const uint8_t black[4] = {0, 0, 0, 255};
    for (uint32_t y = 0; y < y1; y++)
      for (uint32_t x = x1; x < g_render.fb.w; x++)
        memcpy(g_render.fb.px + ((size_t)y * g_render.fb.w + x) * 4u,
               black, sizeof black);
    for (uint32_t y = y1; y < g_render.fb.h; y++)
      for (uint32_t x = 0; x < g_render.fb.w; x++)
        memcpy(g_render.fb.px + ((size_t)y * g_render.fb.w + x) * 4u,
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
      rvn_hud_art_draw_hud(rt->hud_art, &g_render.fb, &g_render.hud_font, &hud,
                           g_render.actor3d, area_name, NULL,
                           g_render.paperdoll_spin_tick,
                           rt->coop_active ? &rt->coop : NULL,
                           endless_opt,
                           rt->toast_ticks ? rt->toast : NULL);
    } else {
      rvn_ui_draw_hud(&g_render.fb, &g_render.hud_font, &hud);
    }
    if (rt)
      script_live_draw_overlay(rt, &g_render.fb);
  }
  if (compose_result == 0 && g_render.runtime)
    rvn_app_runtime_draw_ui(g_render.runtime, &g_render.fb,
                            g_render.have_hud_font ? &g_render.hud_font : NULL,
                            g_render.fb.w, g_render.fb.h);
  if (compose_result == 0 && g_render.world_active &&
      display_gamma > 0u && display_gamma != 100u &&
      (!g_render.runtime ||
       (rvn_screen_is_gameplay_ctx(&g_render.runtime->screen) &&
        !rvn_app_runtime_menu_blocks_gameplay(g_render.runtime) &&
        !g_render.runtime->movie_active_intro)))
    rvn_frame_apply_gamma_lut(&g_render.fb, display_gamma);
  if (compose_result == 0 && rvn_present_frame(g_render.pres, &g_render.fb) == 0) {
    g_render.frames_ok++;
    if (enqueue_prefetch) {
      struct sprite_loader *l = &g_render.loader;
      view->sprites = NULL;
      view->sprite_count = 0;

      rvn_mutex_lock(l->mu);
      uint32_t kept = 0;
      for (uint32_t i = 0; i < l->pending_count; i++) {
        struct prefetch_job *job = &l->pending[i];
        if (same_vfs_path(job->path, l->inflight_path) ||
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
        l->pending[kept++] = *job;
      }
      l->pending_count = kept;
      for (uint32_t i = 0; i < req_count && l->pending_count < RVN_PREFETCH_CAP; i++) {
        const char *path = reqs[i].path;
        if (reqs[i].want_pixels &&
            (reqs[i].pixel_bytes == 0 || reqs[i].pixel_bytes > l->max_sprite_bytes))
          continue;
        if (!path || !*path || strlen(path) >= RVN_SPRITE_PATH_MAX ||
            same_vfs_path(path, l->inflight_path) || path_in_loader_done(l, path) ||
            path_in_loader_pending(l, path))
          continue;
        struct prefetch_job *job = &l->pending[l->pending_count++];
        strcpy(job->path, path);
        job->bound = reqs[i].bound;
        job->want_pixels = reqs[i].want_pixels;
        job->pixel_bytes = reqs[i].want_pixels ? reqs[i].pixel_bytes : 0;
        job->raw_bytes = 0;
        job->stat_done = 0;
      }
      if (l->pending_count > 0)
        rvn_cond_signal(l->cv);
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
  if (g_render.npcs) {
    for (uint32_t i = 1; i < g_render.combatant_count; i++)
      rvn_actor3d_slot_free(&g_render.npcs[i - 1].actor_slot);
    free(g_render.npcs);
    g_render.npcs = NULL;
  }
  free(g_render.combatants);
  g_render.combatants = NULL;
  g_render.combatant_count = 0;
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
  g_render.combatants = calloc(npc_count + 1u, sizeof *g_render.combatants);
  if (npc_count > 0)
    g_render.npcs = calloc(npc_count, sizeof *g_render.npcs);
  if (!g_render.combatants || (npc_count > 0 && !g_render.npcs))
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
  return 0;
}

static int prepare_world_placements(void)
{
  const struct rvn_world *world = g_render.world_mut;
  const struct rvn_nav_actor *nav = g_render.nav;

  if (g_render.have_spawn)
    g_render.coop_seat_count = g_render.runtime ? g_render.runtime->cfg.coop_seats : 1u;
  g_render.placement_count = world->entity_count + g_render.coop_seat_count;
  if (g_render.placement_count > 0) {
    g_render.placements = calloc(g_render.placement_count, sizeof *g_render.placements);
    if (!g_render.placements)
      goto fail;
    free(g_render.prefetch_placements);
    g_render.prefetch_placements = calloc(
        (size_t)g_render.placement_count + g_render.combatant_count + RVN_ENDLESS_MAX_SEATS,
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
    if ((ent->flags & 0x00400000u) != 0u) {
      g_render.placements[i].imagery = NULL;
      g_render.placements[i].bound = NULL;
    }
  }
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
    g_render.script_doc_idx = -1;
    g_render.script_last_cube_valid = 0;
    for (uint32_t i = 1; i < g_render.combatant_count; i++) {
      struct npc_render_slot *npc = &g_render.npcs[i - 1];
      const uint32_t idx = g_render.combatants[i].world_entity;
      npc->placement_idx = idx;
      npc->script_fade_alpha = 255u;
      npc->script_passive = 0u;
      npc->script_aggressive = 0u;
      npc->script_deleted = 0u;
      npc->script_invisible = 0u;
      npc->script_walk_active = 0u;
      npc->script_walk_blocking = 0u;
      npc->script_walk_timeout = 0u;
      npc->script_anim_ticks = 0u;
      const char *ename = g_render.world_ptr->entities[idx].name;
      const struct rvn_catalog_type *etype =
          rvn_catalog_find_type(g_render.catalog, g_render.world_ptr->entities[idx].type_id);
      const char *tname = etype ? etype->name : "";
      if (ascii_contains(ename, "rahul") || ascii_contains(tname, "rahul") ||
          ascii_contains(ename, "sardok4") || ascii_contains(tname, "sardok4") ||
          ascii_contains(ename, "andria4") || ascii_contains(tname, "andria4")) {
        npc->script_passive = 1u;
        npc->script_invisible = 1u;
      } else if (ascii_contains(ename, "baez") || ascii_contains(tname, "baez") ||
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
    if ((i < world->entity_count &&
         (world->entities[i].flags & 0x00400000u) != 0u) ||
        (t && is_editor_helper_entity(t->class_name, t->imagery))) {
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
  /* Cache indices only after compaction and depth sorting have finished. */
  free(g_render.roof_placements);
  g_render.roof_placements = NULL;
  g_render.roof_placement_count = 0;
  if (g_render.placement_count > 0) {
    g_render.roof_placements = malloc((size_t)g_render.placement_count *
                                      sizeof *g_render.roof_placements);
    if (!g_render.roof_placements)
      goto fail;
  }
  for (uint32_t i = 0; i < g_render.placement_count; i++) {
    const char *path = g_render.placements[i].imagery;
    if (path && (ascii_contains(path, "Roof") || ascii_contains(path, "Cutaway") ||
                 (ascii_contains(path, "ForOR") && !ascii_contains(path, "Steps"))))
      g_render.roof_placements[g_render.roof_placement_count++] = i;
  }
  return 0;

fail:
  rvn_log(RVN_LOG_WARN, "render", "sprite placement preparation failed, using markers");
  free(g_render.roof_placements);
  g_render.roof_placements = NULL;
  g_render.roof_placement_count = 0;
  free(g_render.placements);
  g_render.placements = NULL;
  g_render.placement_count = 0;
  g_render.coop_seat_count = 0;
  return -1;
}

static int prepare_world_markers(void)
{
  const struct rvn_world *world = g_render.world_mut;
  const uint32_t count = world->entity_count + (uint32_t)g_render.have_spawn;
  uint32_t marker_count = 0;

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
      const uint32_t radius = 110u + (uint32_t)light.mult * 16u;
      light.radius = radius < 150u ? 150u : radius > 640u ? 640u : radius;
      if (light.r == 255 && light.g == 100 && light.b == 0) {
        light.g = 114;
        light.b = 20;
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
      for (uint32_t j = 0; j < world->entity_count; j++) {
        if (j == i) continue;
        const struct rvn_world_entity *torch = &world->entities[j];
        const int64_t dx = (int64_t)torch->x - entity->x;
        const int64_t dy = (int64_t)torch->y - entity->y;
        if (dx < -40 || dx > 40 || dy < -40 || dy > 40)
          continue;
        const struct rvn_catalog_type *torch_type = g_render.catalog ?
            rvn_catalog_find_type(g_render.catalog, torch->type_id) : NULL;
        if (!torch_type || !(ascii_contains(torch_type->name, "torch") ||
                            ascii_contains(torch_type->imagery, "torch")))
          continue;
        const uint64_t distance = (uint64_t)(dx * dx + dy * dy);
        if (distance >= nearest)
          continue;
        nearest = distance;
        fx.x = torch->x;
        fx.y = torch->y;
        fx.z = torch->z + ((ascii_contains(torch_type->name, "kintorch") ||
                           ascii_contains(torch_type->imagery, "kintorch") ||
                           ascii_contains(torch_type->name, "forotorch") ||
                           ascii_contains(torch_type->imagery, "forotorch")) ? 90 : 86);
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
  return 0;

fail:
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
  if (g_render.runtime && g_render.runtime->coop_active)
    return;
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
    if (rvn_walkmap_build_dir(g_render.data_dir, &next_w, g_render.catalog, &next_wm) != RVN_WALK_OK) {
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
    return g_render.failed ? -1 : 0;
  }
  if (spawn_nav(g_render.nav, g_render.walkmap, next_lvl, x, y, z) != RVN_WALK_OK) {
    g_render.nav->walker.x = x;
    g_render.nav->walker.y = y;
    g_render.nav->walker.z = z;
  }
  return 0;
}

static void rebuild_loaded_world_view(void)
{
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
  free(g_render.roof_placements);
  g_render.roof_placements = NULL;
  g_render.roof_placement_count = 0;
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

  sync_coop_camera();
  attach_world_view();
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

int main(int argc, char **argv)
{
  static struct rvn_settings ini;
  struct rvn_app_settings app;
  struct rvn_app_live_cfg live_cfg = {.coop_seats = 1};
  struct rvn_loop_cfg cfg;
  char err[160];
  const char *settings_path = "revenant.ini";
  const char *data_dir = NULL;
  const char *spawn_loc = NULL;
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
  if (coop_given && (!data_dir || (!spawn_loc && !spawn_pos_given))) {
    fprintf(stderr, "revenantport: --coop requires --data and --spawn or --spawn-pos\n");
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
  if (rvn_settings_load(settings_path, &ini, err, sizeof err) == 0)
    rvn_log(RVN_LOG_INFO, "settings", "loaded %s (%u entries)", settings_path,
            ini.count);
  else
    rvn_log(RVN_LOG_INFO, "settings", "%s — defaults in effect", err);
  rvn_app_settings_apply_ini(&app, &ini);
  g_render.tick_dt_frames = app.tick_rate > 0 ? 30.0f / (float)app.tick_rate : 1.0f;
  {
    const char *rs = rvn_settings_get(&ini, "video", "renderer", NULL);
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

    rvn_input_bindings_load_ini(&ini, &bt, &applied, &skipped);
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
    sync_coop_camera();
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
  } else {
    cfg.on_present = on_present;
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
cleanup_platform:
  sprite_loader_stop(&g_render.loader);
  rvn_present_shutdown(&g_render.pres);
  rvn_frame_free(&g_render.fb);
  if (g_render.runtime && rvn_app_runtime_flush_pending_deaths(g_render.runtime) != 0) {
    fprintf(stderr, "revenantport: failed to persist pending hardcore deaths\n");
    rc = 1;
  }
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
