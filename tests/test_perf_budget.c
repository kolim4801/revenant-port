/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include "core/core.h"
#include "render/render.h"
#include "render/sprite.h"
#include "sim/catalog.h"
#include "sim/combat.h"
#include "sim/coop.h"
#include "sim/endless.h"
#include "sim/nav.h"
#include "sim/walkmap.h"
#include "sim/world.h"
#include "ui/ui.h"
#include "vfs/vfs.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define CHECK(expr) do { \
  if (!(expr)) { \
    fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
    exit(EXIT_FAILURE); \
  } \
} while (0)

#if defined(__SANITIZE_ADDRESS__)
#define RVN_UNDER_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define RVN_UNDER_ASAN 1
#endif
#endif
#ifndef RVN_UNDER_ASAN
#define RVN_UNDER_ASAN 0
#endif

enum {
  RVN_BUDGET_STEADY_RSS_KIB = 192u * 1024u,
  RVN_BUDGET_PEAK_RSS_KIB = 384u * 1024u,
  RVN_BUDGET_CACHE_BYTES = 64u * 1024u * 1024u,
  RVN_BUDGET_BIN_BYTES = 12u * 1024u * 1024u,
  RVN_BUDGET_EDITOR_BIN_BYTES = 16u * 1024u * 1024u
};

static void read_proc_rss_kib(uint64_t *rss_kib, uint64_t *hwm_kib)
{
  FILE *status = fopen("/proc/self/status", "r");
  CHECK(status);
  char line[256];
  int got_rss = 0, got_hwm = 0;
  while ((!got_rss || !got_hwm) && fgets(line, sizeof line, status)) {
    if (sscanf(line, "VmRSS: %" SCNu64, rss_kib) == 1)
      got_rss = 1;
    else if (sscanf(line, "VmHWM: %" SCNu64, hwm_kib) == 1)
      got_hwm = 1;
  }
  CHECK(fclose(status) == 0);
  CHECK(got_rss && got_hwm);
}

static uint64_t monotonic_ns(void)
{
  struct timespec ts;
  CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
  return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static int u64_cmp(const void *a, const void *b)
{
  const uint64_t lhs = *(const uint64_t *)a, rhs = *(const uint64_t *)b;
  return (lhs > rhs) - (lhs < rhs);
}

static uint64_t percentile_us(const uint64_t *samples, size_t n, size_t pct)
{
  CHECK(n > 0 && n <= SIZE_MAX / sizeof *samples && pct > 0 && pct <= 100);
  uint64_t *copy = malloc(n * sizeof *copy);
  CHECK(copy);
  memcpy(copy, samples, n * sizeof *copy);
  qsort(copy, n, sizeof *copy, u64_cmp);
  const size_t idx = (n / 100) * pct + ((n % 100) * pct + 99) / 100 - 1;
  const uint64_t result = copy[idx] / 1000u;
  free(copy);
  return result;
}

static void check_native_timings(uint64_t sim_p95_us, uint64_t sim_p99_us,
                                 uint64_t frame_p95_us, uint64_t frame_p99_us)
{
  const char *timing = getenv("RVN_ENFORCE_NATIVE_TIMING");
  if (timing && strcmp(timing, "1") == 0)
    CHECK(sim_p95_us <= 8000 && sim_p99_us <= 12000 &&
          frame_p95_us <= 40000 && frame_p99_us <= 66700);
}

static void check_bin_budget(const char *env_var, uint64_t limit, const char *tag)
{
  const char *path = getenv(env_var);
  if (!path)
    return;
  struct stat st;
  CHECK(stat(path, &st) == 0);
  CHECK(S_ISREG(st.st_mode) && st.st_size > 0 && (uint64_t)st.st_size <= limit);
  printf("%s path=%s bytes=%" PRIu64 " limit=%" PRIu64 "\n",
         tag, path, (uint64_t)st.st_size, limit);
}

static void check_stripped_binary(void)
{
  check_bin_budget("RVN_STRIPPED_BIN", RVN_BUDGET_BIN_BYTES, "PERF_BIN");
  check_bin_budget("RVN_STRIPPED_EDITOR_BIN", RVN_BUDGET_EDITOR_BIN_BYTES,
                   "PERF_EDITOR_BIN");
}

static void bench_synthetic(int enforce_rss)
{
  enum { TICKS = 120 };
  uint8_t grid[64 * 64];
  struct rvn_walkmap wm;
  struct rvn_coop_world cw;
  struct rvn_combat_rules rules;
  struct rvn_combatant actors[2];
  struct rvn_rng rng;
  struct rvn_ui_font font = {0};
  struct rvn_scene scene;
  struct rvn_frame fb = {0};
  uint64_t sim_ns[TICKS], frame_ns[TICKS], rss_kib, hwm_kib;

  memset(grid, 1, sizeof grid);
  rvn_walkmap_init(&wm);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 0, -1, 0, 0, 0, grid, 64, 64) == RVN_WALK_OK);
  CHECK(rvn_coop_world_begin(&cw, &wm, 0, 512, 512, 0, 0x0fu, 640, 480, 16, 24) == 0);
  rvn_combat_rules_defaults(&rules);
  rvn_rng_seed(&rng, 1);
  rvn_combatant_init(&actors[0], &rules, NULL, "Hero", 1, 1);
  rvn_combatant_init(&actors[1], &rules, NULL, "Target", 1, 0);
  CHECK(rvn_ui_font_init_builtin(&font) == 0);
  CHECK(rvn_scene_init(&scene, 640, 480, RVN_SCENE_PATTERN_WORLD) == 0);
  CHECK(rvn_frame_alloc(&fb, 640, 480) == 0);

  for (size_t t = 0; t < TICKS; ++t) {
    const int32_t axis = (t / 30) % 2 ? -RVN_NAV_AXIS_MAX : RVN_NAV_AXIS_MAX;
    uint64_t start = monotonic_ns();
    rvn_coop_world_policy(&cw);
    for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; ++seat)
      CHECK(rvn_coop_world_step_seat(&cw, &wm, seat, axis, 0, 2) == 0);
    CHECK(rvn_coop_world_solve_camera(&cw) == 0);
    if (t % 16 == 0)
      CHECK(rvn_combat_start_attack(&actors[0], NULL, 1, 16) == 0);
    rvn_combat_step(actors, 2, &rules, NULL, &rng, 0);
    sim_ns[t] = monotonic_ns() - start;

    start = monotonic_ns();
    CHECK(rvn_scene_compose(&scene, &fb) == 0);
    CHECK(rvn_ui_draw_coop_hud(&fb, &font, &cw) == 0);
    frame_ns[t] = monotonic_ns() - start;
  }

  read_proc_rss_kib(&rss_kib, &hwm_kib);
  const uint64_t sim_p95_us = percentile_us(sim_ns, TICKS, 95);
  const uint64_t sim_p99_us = percentile_us(sim_ns, TICKS, 99);
  const uint64_t frame_p95_us = percentile_us(frame_ns, TICKS, 95);
  const uint64_t frame_p99_us = percentile_us(frame_ns, TICKS, 99);
  printf("PERF_REPORT area=synthetic sim_p95_us=%" PRIu64 " frame_p95_us=%" PRIu64
         " rss_kib=%" PRIu64 " hwm_kib=%" PRIu64 "\n",
         sim_p95_us, frame_p95_us, rss_kib, hwm_kib);
  fflush(stdout);
  if (enforce_rss)
    CHECK(rss_kib <= RVN_BUDGET_STEADY_RSS_KIB && hwm_kib <= RVN_BUDGET_PEAK_RSS_KIB);
  check_native_timings(sim_p95_us, sim_p99_us, frame_p95_us, frame_p99_us);

  rvn_frame_free(&fb);
  rvn_ui_font_free(&font);
  rvn_walkmap_free(&wm);
}

static int placement_cmp(const void *lhs, const void *rhs)
{
  const struct rvn_sprite_placement *a = lhs, *b = rhs;
  const int64_t da = (int64_t)a->x + a->y, db = (int64_t)b->x + b->y;
  if (da != db)
    return (da > db) - (da < db);
  return (a->z > b->z) - (a->z < b->z);
}

static int spawn_owner_nav(struct rvn_nav_actor *nav, const struct rvn_walkmap *wm,
                           int32_t level, int32_t x, int32_t y, int32_t z)
{
  if (rvn_nav_spawn(nav, wm, level, x, y, z, 1) == RVN_WALK_OK ||
      rvn_nav_spawn(nav, wm, level, x, y, z, 0) == RVN_WALK_OK)
    return 1;
  for (int dy = -32; dy <= 32; dy += 16) {
    for (int dx = -32; dx <= 32; dx += 16) {
      const int64_t px = (int64_t)x + dx, py = (int64_t)y + dy;
      if ((dx || dy) && px >= INT32_MIN && px <= INT32_MAX &&
          py >= INT32_MIN && py <= INT32_MAX &&
          (rvn_nav_spawn(nav, wm, level, (int32_t)px, (int32_t)py, z, 1) == RVN_WALK_OK ||
           rvn_nav_spawn(nav, wm, level, (int32_t)px, (int32_t)py, z, 0) == RVN_WALK_OK))
        return 1;
    }
  }
  return 0;
}

static void bench_owner_area(const char *owner, const char *label, int32_t level,
                             int32_t x, int32_t y, int32_t z,
                             const struct rvn_catalog *cat, int enforce_rss)
{
  enum { W = 640, H = 480, TICKS = 60 };
  struct rvn_world world;
  struct rvn_walkmap wm;
  struct rvn_nav_actor nav;
  rvn_world_init(&world);
  rvn_walkmap_init(&wm);
  CHECK(rvn_world_load_dir(owner, level, &world) == RVN_WORLD_OK);
  CHECK(rvn_walkmap_build_dir(owner, &world, cat, &wm) == RVN_WALK_OK);
  CHECK(spawn_owner_nav(&nav, &wm, level, x, y, z));

  struct rvn_vfs *vfs = malloc(sizeof *vfs);
  CHECK(vfs);
  rvn_vfs_init(vfs);
  CHECK(rvn_vfs_mount_dir(vfs, owner) == RVN_VFS_OK);
  CHECK(rvn_vfs_mount_zip_under(vfs, owner, "imagery.rvi") == RVN_VFS_OK);
  CHECK(rvn_vfs_mount_zip_under(vfs, owner, "resources.rvr") == RVN_VFS_OK);
  struct rvn_sprite_cache *cache = rvn_sprite_cache_create(20u * 1024u * 1024u);
  CHECK(cache);

  struct rvn_combat_rules rules;
  struct rvn_char_catalog chars = {0};
  struct rvn_ui_font font = {0};
  struct rvn_combatant player;
  struct rvn_rng rng;
  CHECK(rvn_combat_rules_load_vfs(vfs, "rules.def", &rules) == 0);
  CHECK(rvn_char_catalog_load_vfs(vfs, "char.def", &chars) == 0);
  if (rvn_ui_font_load_vfs(&font, vfs, "sysfont.dat") != 0)
    CHECK(rvn_ui_font_init_builtin(&font) == 0);
  rvn_combatant_init(&player, &rules, &chars, "Locke", 1, 1);
  rvn_rng_seed(&rng, 1);

  struct rvn_world_sector_box *sector_boxes = calloc(world.sector_count, sizeof *sector_boxes);
  struct rvn_sprite_placement *placements = calloc(world.entity_count, sizeof *placements);
  struct rvn_sprite_bound *type_bounds = calloc(cat->type_count, sizeof *type_bounds);
  struct rvn_world_sprite *frame_sprites = calloc(RVN_SCENE_MAX_WORLD_SPRITES, sizeof *frame_sprites);
  struct rvn_world_marker *frame_markers = calloc(RVN_SCENE_MAX_WORLD_MARKERS, sizeof *frame_markers);
  CHECK((sector_boxes || !world.sector_count) && (placements || !world.entity_count) &&
        (type_bounds || !cat->type_count) && frame_sprites && frame_markers);
  for (uint32_t i = 0; i < world.sector_count; ++i) {
    sector_boxes[i] = (struct rvn_world_sector_box){
      .sx = world.sectors[i].sx, .sy = world.sectors[i].sy,
      .is_opaque = world.sectors[i].is_opaque
    };
  }
  for (uint32_t i = 0; i < world.entity_count; ++i) {
    const struct rvn_world_entity *ent = &world.entities[i];
    const struct rvn_catalog_type *type = rvn_catalog_find_type(cat, ent->type_id);
    placements[i] = (struct rvn_sprite_placement){
      .x = ent->x, .y = ent->y, .z = ent->z, .class_id = ent->class_id,
      .imagery = type ? type->imagery : NULL,
      .bound = type ? &type_bounds[type - cat->types] : NULL
    };
  }
  if (world.entity_count > 1)
    qsort(placements, world.entity_count, sizeof *placements, placement_cmp);

  struct rvn_scene scene;
  struct rvn_frame fb = {0};
  CHECK(rvn_scene_init(&scene, W, H, RVN_SCENE_PATTERN_WORLD) == 0);
  CHECK(rvn_frame_alloc(&fb, W, H) == 0);
  struct rvn_world_view *view = &scene.world;
  uint32_t sector_cnt = world.sector_count;
  CHECK(rvn_world_view_prepare(sector_boxes, &sector_cnt, NULL, 0) == 0);
  view->sectors = sector_boxes;
  view->sector_count = sector_cnt;
  view->sprites = frame_sprites;
  view->markers = frame_markers;

  /* Screen-space input pairs for north, south, east and west. */
  static const int32_t axes[4][2] = {{0, 1}, {0, -1}, {1, 0}, {-1, 0}};
  uint64_t sim_ns[TICKS], frame_ns[TICKS];
  for (size_t t = 0; t < TICKS; ++t) {
    uint64_t start = monotonic_ns();
    CHECK(rvn_nav_step(&nav, &wm, axes[t % 4][0] * RVN_NAV_AXIS_MAX,
                      axes[t % 4][1] * RVN_NAV_AXIS_MAX, 4) == RVN_WALK_OK);
    rvn_combat_step(&player, 1, &rules, &chars, &rng, 0);
    view->cam_x = nav.walker.x;
    view->cam_y = nav.walker.y;
    sim_ns[t] = monotonic_ns() - start;

    start = monotonic_ns();
    CHECK(rvn_sprite_assemble_frame(cache, vfs, view, W, H, placements, world.entity_count,
                                   frame_sprites, RVN_SCENE_MAX_WORLD_SPRITES, &view->sprite_count,
                                   frame_markers, RVN_SCENE_MAX_WORLD_MARKERS, &view->marker_count) == 0);
    CHECK(rvn_world_view_prepare(NULL, NULL, frame_markers, view->marker_count) == 0);
    CHECK(rvn_world_sprites_prepare(frame_sprites, view->sprite_count) == 0);
    CHECK(rvn_scene_compose(&scene, &fb) == 0);
    const struct rvn_ui_hud_state hud = {
      .hp = player.hp, .max_hp = player.max_hp,
      .stamina = player.stamina, .max_stamina = player.max_stamina,
      .mana = player.mana, .max_mana = player.max_mana,
      .level = level, .x = nav.walker.x, .y = nav.walker.y, .z = nav.walker.z,
      .actor_name = player.name, .state_label = rvn_combat_state_name(player.state)
    };
    CHECK(rvn_ui_draw_hud(&fb, &font, &hud) == 0);
    frame_ns[t] = monotonic_ns() - start;
  }

  struct rvn_sprite_cache_stats stats;
  uint64_t rss_kib, hwm_kib;
  CHECK(rvn_sprite_cache_stats(cache, &stats) == 0);
  read_proc_rss_kib(&rss_kib, &hwm_kib);
  const uint64_t sim_p95_us = percentile_us(sim_ns, TICKS, 95);
  const uint64_t sim_p99_us = percentile_us(sim_ns, TICKS, 99);
  const uint64_t frame_p95_us = percentile_us(frame_ns, TICKS, 95);
  const uint64_t frame_p99_us = percentile_us(frame_ns, TICKS, 99);
  printf("PERF_REPORT area=%s level=%d sectors=%u entities=%u cache_bytes=%zu rss_kib=%" PRIu64
         " hwm_kib=%" PRIu64 " sim_p95_us=%" PRIu64 " sim_p99_us=%" PRIu64
         " frame_p95_us=%" PRIu64 " frame_p99_us=%" PRIu64 "\n",
         label, (int)level, (unsigned)world.sector_count, (unsigned)world.entity_count,
         stats.used_bytes, rss_kib, hwm_kib, sim_p95_us, sim_p99_us,
         frame_p95_us, frame_p99_us);
  fflush(stdout);
  CHECK(stats.used_bytes <= RVN_BUDGET_CACHE_BYTES);
  if (enforce_rss)
    CHECK(rss_kib <= RVN_BUDGET_STEADY_RSS_KIB && hwm_kib <= RVN_BUDGET_PEAK_RSS_KIB);
  check_native_timings(sim_p95_us, sim_p99_us, frame_p95_us, frame_p99_us);

  rvn_frame_free(&fb);
  free(frame_markers);
  free(frame_sprites);
  free(type_bounds);
  free(placements);
  free(sector_boxes);
  rvn_ui_font_free(&font);
  rvn_char_catalog_free(&chars);
  rvn_sprite_cache_destroy(cache);
  rvn_vfs_destroy(vfs);
  free(vfs);
  rvn_walkmap_free(&wm);
  rvn_world_free(&world);
}

static void bench_endless(int enforce_rss)
{
  enum { SEATS = 4, ELITES = 8, TICKS = 120 };
  const uint64_t seed = UINT64_C(0x123456789abcdef0);
  const uint32_t waystones = RVN_WAYSTONE_HASTE | RVN_WAYSTONE_EXTRA_ELITES |
                             RVN_WAYSTONE_FORTIFIED;
  struct rvn_endless_template_pool *pool = malloc(sizeof *pool);
  struct rvn_endless_floor *floor = malloc(sizeof *floor);
  struct rvn_endless_loot_db *db = malloc(sizeof *db);
  struct rvn_endless_char *chars = malloc(SEATS * sizeof *chars);
  struct rvn_endless_session *session = malloc(sizeof *session);
  struct rvn_walkmap *wm = malloc(sizeof *wm);
  struct rvn_coop_world *cw = malloc(sizeof *cw);
  struct rvn_combatant *actors = malloc((SEATS + ELITES) * sizeof *actors);
  CHECK(pool && floor && db && chars && session && wm && cw && actors);
  rvn_endless_pool_init(pool);
  rvn_endless_loot_db_init(db);
  CHECK(rvn_endless_pool_load_default(pool) == RVN_ENDLESS_OK);
  const char *loot_def = rvn_endless_default_loot_def();
  CHECK(rvn_endless_loot_db_load_buf(db, (const uint8_t *)loot_def,
                                    strlen(loot_def)) == RVN_ENDLESS_OK);

  char diag[256];
  uint64_t start = monotonic_ns();
  const enum rvn_endless_err stitch_err =
      rvn_endless_stitch_floor(pool, RVN_ETILE_CAVE, RVN_ENDLESS_TIER_HELL,
                              seed, 10, waystones, 0, floor, diag, sizeof diag);
  const uint64_t floor_gen_us = (monotonic_ns() - start) / 1000u;
  CHECK(stitch_err == RVN_ENDLESS_OK);
  CHECK(floor_gen_us < 5000000u);
  const char *timing = getenv("RVN_ENFORCE_NATIVE_TIMING");
  if (timing && strcmp(timing, "1") == 0)
    CHECK(floor_gen_us < 500000u);

  rvn_walkmap_init(wm);
  CHECK(rvn_walkmap_stamp_grid(wm, 0, 0, 0, 0, 0, 0, (const uint8_t *)&floor->cells,
                               RVN_EFLOOR_W, RVN_EFLOOR_H) == RVN_WALK_OK);
  const int32_t entrance_x = floor->entrance.gx * RVN_WALK_CELL_SIZE + RVN_WALK_CELL_SIZE / 2;
  const int32_t entrance_y = floor->entrance.gy * RVN_WALK_CELL_SIZE + RVN_WALK_CELL_SIZE / 2;
  CHECK(rvn_coop_world_begin(cw, wm, 0, entrance_x, entrance_y, 1, 0x0fu,
                             640, 480, 16, 24) == 0);

  struct rvn_combat_rules rules;
  struct rvn_rng rng;
  struct rvn_endless_combat_mods gear[SEATS];
  struct rvn_endless_players_scaling scaling;
  rvn_combat_rules_defaults(&rules);
  rvn_rng_seed(&rng, seed);
  rvn_endless_session_init(session, 1, seed, RVN_ENDLESS_TIER_HELL, 0, 0);
  session->active_seat_mask = 0x0fu;
  session->players_n = SEATS;
  for (size_t seat = 0; seat < SEATS; ++seat) {
    struct rvn_endless_char *ch = &chars[seat];
    rvn_endless_char_create(ch, seat + 1, "Hero", (enum rvn_endless_archetype)seat, 0);
    ch->level = 40;
    ch->mastery_ranks[0] = 3;
    ch->mastery_ranks[1] = 2;
    ch->eq_valid[0] = 1;
    ch->eq[0] = (struct rvn_endless_item){
      .base_type_id = 1, .base_class = RVN_EBASE_WEAPON,
      .rarity = RVN_RARITY_RARE, .ilvl = 40, .affix_count = 6,
      .affixes = {
        {.kind = RVN_AFFIX_COMBO3_SPELL_PROC, .value = 20},
        {.kind = RVN_AFFIX_FINISHER_AOE_PCT, .value = 25},
        {.kind = RVN_AFFIX_PERFECT_BLOCK_COUNTER, .value = 8},
        {.kind = RVN_AFFIX_PERFECT_BLOCK_MANA, .value = 4},
        {.kind = RVN_AFFIX_SPELL_WEAVE_RECOVERY, .value = 2},
        {.kind = RVN_AFFIX_TALISMAN_MASTERY, .value = 2}
      }
    };
    rvn_endless_gear_summary(ch->eq, ch->eq_valid, RVN_ENDLESS_CHAR_EQ_SLOTS, db, &gear[seat]);
    session->seat_char_ids[seat] = ch->char_id;
    rvn_combatant_init(&actors[seat], &rules, NULL, ch->name, (int32_t)ch->level, 1);
    const struct rvn_walker *walker = &cw->seats[seat].nav.walker;
    actors[seat].x = walker->x;
    actors[seat].y = walker->y;
    actors[seat].z = walker->z;
  }
  CHECK(rvn_endless_compute_surge(session, TICKS, chars, SEATS, NULL) == RVN_ENDLESS_OK);
  CHECK(rvn_endless_players_scaling(SEATS, &scaling) == RVN_ENDLESS_OK);

  uint32_t elite_mods[ELITES];
  uint32_t all_elite_mods = 0;
  for (size_t i = 0; i < ELITES; ++i) {
    elite_mods[i] = rvn_endless_roll_elite_pack(seed, i + 1, 1);
    all_elite_mods |= elite_mods[i];
    struct rvn_combatant *elite = &actors[SEATS + i];
    rvn_combatant_init(elite, &rules, NULL, "Elite", session->surge_bonus_lvl, 0);
    elite->max_hp = elite->max_hp * scaling.monster_hp_pct / 100;
    elite->hp = elite->max_hp;
    elite->x = actors[i % SEATS].x;
    elite->y = actors[i % SEATS].y;
    elite->z = actors[i % SEATS].z;
  }
  /* Keep the teleport path covered even if the first eight rolls omit it. */
  for (uint64_t id = ELITES + 1; !(all_elite_mods & RVN_ENDLESS_ELITE_TELEPORTING); ++id) {
    CHECK(id <= 256);
    elite_mods[0] = rvn_endless_roll_elite_pack(seed, id, 1);
    all_elite_mods |= elite_mods[0];
  }

  uint64_t sim_ns[TICKS];
  for (size_t t = 0; t < TICKS; ++t) {
    start = monotonic_ns();
    for (size_t i = 0; i < ELITES; ++i) {
      struct rvn_combatant *elite = &actors[SEATS + i];
      const struct rvn_combatant *target = &actors[(t + i) % SEATS];
      /* Refresh targets so every sample has the same number of live elites. */
      elite->hp = elite->max_hp;
      if (elite_mods[i] & RVN_ENDLESS_ELITE_TELEPORTING)
        rvn_endless_resolve_teleport(wm, cw, elite->z, target->x, target->y,
                                    &elite->x, &elite->y);
      CHECK(rvn_coop_world_in_view(cw, cw->cam_x, cw->cam_y, elite->x, elite->y, elite->z));
    }
    for (size_t seat = 0; seat < SEATS; ++seat) {
      struct rvn_combatant *hero = &actors[seat];
      struct rvn_endless_mastery_bonus mastery;
      rvn_endless_mastery_bonuses(&chars[seat], &mastery);
      CHECK(rvn_coop_world_in_view(cw, cw->cam_x, cw->cam_y, hero->x, hero->y, hero->z));
      const int32_t melee_dmg = 20 + 20 * mastery.melee_finisher_pct / 100;
      const int32_t spell_dmg = 20 + 20 * mastery.spell_chain_pct / 100;
      for (size_t i = 0; i < ELITES; ++i) {
        struct rvn_combatant *elite = &actors[SEATS + i];
        struct rvn_combatant pair[2] = {*hero, *elite};
        struct rvn_char_sheet sheet = {.spell_cooldown = 8};
        struct rvn_endless_proc_event proc;
        int32_t scaled_dmg;
        rvn_combat_start_attack(&pair[0], NULL, 1, 16);
        rvn_combat_start_attack(&pair[1], NULL, 1, 16);
        rvn_combat_step(pair, 2, &rules, NULL, &rng, 0);
        rvn_endless_combat_on_hit(1, &gear[seat], &pair[0], &pair[1],
                                  3, 1, melee_dmg, &rng, &proc);
        rvn_endless_combat_on_block(1, &gear[seat], &pair[0], &pair[1], 1, &rng, &proc);
        rvn_endless_combat_on_spell(1, &gear[seat], &pair[0], &sheet,
                                    spell_dmg, &rng, &scaled_dmg, &proc);
        *hero = pair[0];
        *elite = pair[1];
      }
    }
    sim_ns[t] = monotonic_ns() - start;
  }

  const uint64_t sim_p95_us = percentile_us(sim_ns, TICKS, 95);
  const uint64_t sim_p99_us = percentile_us(sim_ns, TICKS, 99);
  uint64_t rss_kib, hwm_kib;
  read_proc_rss_kib(&rss_kib, &hwm_kib);
  printf("PERF_REPORT area=endless floor_gen_us=%" PRIu64 " rss_kib=%" PRIu64
         " hwm_kib=%" PRIu64 " sim_p95_us=%" PRIu64 " sim_p99_us=%" PRIu64 "\n",
         floor_gen_us, rss_kib, hwm_kib, sim_p95_us, sim_p99_us);
  fflush(stdout);
  if (enforce_rss)
    CHECK(rss_kib <= RVN_BUDGET_STEADY_RSS_KIB && hwm_kib <= RVN_BUDGET_PEAK_RSS_KIB);
  check_native_timings(sim_p95_us, sim_p99_us, 0, 0);

  rvn_walkmap_free(wm);
  rvn_endless_loot_db_free(db);
  rvn_endless_pool_free(pool);
  free(actors);
  free(cw);
  free(wm);
  free(session);
  free(chars);
  free(db);
  free(floor);
  free(pool);
}

int main(int argc, char **argv)
{
  check_stripped_binary();
  bench_synthetic(!RVN_UNDER_ASAN);
  bench_endless(!RVN_UNDER_ASAN);

  const char *owner = getenv("RVN_OWNER_DIR");
  if ((!owner || !*owner) && argc > 1)
    owner = argv[1];
  if (!owner || !*owner)
    return EXIT_SUCCESS;

  struct rvn_catalog cat;
  rvn_catalog_init(&cat);
  CHECK(rvn_catalog_load_dir(owner, &cat) == RVN_CATALOG_OK);
  const struct rvn_catalog_location *area0 = NULL, *area1 = NULL;
  for (uint32_t i = 0; i < cat.location_count && (!area0 || !area1); ++i) {
    if (!area0 && cat.locations[i].level == 0)
      area0 = &cat.locations[i];
    if (!area1 && cat.locations[i].level == 1)
      area1 = &cat.locations[i];
  }
  CHECK(area0);
  bench_owner_area(owner, "area0", 0, area0->x, area0->y, area0->z, &cat, !RVN_UNDER_ASAN);
  if (area1) {
    bench_owner_area(owner, "area1", 1, area1->x, area1->y, area1->z, &cat, !RVN_UNDER_ASAN);
  } else {
    const struct rvn_catalog_exit *exit1 = NULL;
    for (uint32_t i = 0; i < cat.exit_count && !exit1; ++i) {
      if (cat.exits[i].level == 1)
        exit1 = &cat.exits[i];
    }
    CHECK(exit1);
    bench_owner_area(owner, "area1", 1, exit1->x, exit1->y, exit1->z, &cat, !RVN_UNDER_ASAN);
  }
  rvn_catalog_free(&cat);
  return EXIT_SUCCESS;
}
