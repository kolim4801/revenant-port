#define _XOPEN_SOURCE 700
/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "fmt/map.h"
#include "sim/walkmap.h"

#include <errno.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef RVN_TEST_TMP_DIR
#define RVN_TEST_TMP_DIR "/var/tmp/rvn_tmp_walkmap"
#endif

#define CHECK(cond) do { \
  if (!(cond)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(EXIT_FAILURE); \
  } \
} while (0)

static char tmp_root[] = RVN_TEST_TMP_DIR "/run.XXXXXX";

static int remove_entry(const char *path, const struct stat *st, int type,
                        struct FTW *info)
{
  (void)st;
  (void)type;
  (void)info;
  return remove(path);
}

static void cleanup(void)
{
  if (nftw(tmp_root, remove_entry, 16, FTW_DEPTH | FTW_PHYS) != 0) {
    perror(tmp_root);
    _Exit(EXIT_FAILURE);
  }
}

static void make_path(char *path, size_t size, const char *relative)
{
  int n = snprintf(path, size, "%s/%s", tmp_root, relative);
  CHECK(n >= 0 && (size_t)n < size);
}

static void make_dir(const char *relative)
{
  char path[4096];
  make_path(path, sizeof path, relative);
  CHECK(mkdir(path, 0700) == 0);
}

static void write_file(const char *relative, const void *bytes, size_t size)
{
  char path[4096];
  make_path(path, sizeof path, relative);
  FILE *file = fopen(path, "wb");
  CHECK(file != NULL);
  CHECK(fwrite(bytes, 1, size, file) == size);
  CHECK(fclose(file) == 0);
}

static void test_errors(void)
{
  for (int i = RVN_WALK_OK; i <= RVN_WALK_ERR_BLOCKED + 1; ++i) {
    const char *message = rvn_walk_strerror((enum rvn_walk_err)i);
    CHECK(message && *message);
    for (int j = RVN_WALK_OK; j < i; ++j)
      CHECK(strcmp(message, rvn_walk_strerror((enum rvn_walk_err)j)) != 0);
  }
}

static void check_void_and_invalid_hash(const struct rvn_walkmap *wm)
{
  CHECK(rvn_walkmap_sample(wm, -1, -1) == RVN_WALK_VOID);
  CHECK(rvn_walkmap_hash(wm) == 0);
}

static void test_stamp(void)
{
  const uint8_t grid[] = {16, 32, 41, 152};
  const uint8_t floor = 16, blocker = 255;
  struct rvn_walkmap wm;
  rvn_walkmap_init(&wm);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 0, 100, 1, 1, -20, grid, 2, 2) ==
        RVN_WALK_OK);
  CHECK(wm.sector_count == 4);
  CHECK(wm.sectors[0].sx == -1 && wm.sectors[0].sy == -1);
  CHECK(wm.sectors[1].sx == -1 && wm.sectors[1].sy == 0);
  CHECK(wm.sectors[2].sx == 0 && wm.sectors[2].sy == -1);
  CHECK(wm.sectors[3].sx == 0 && wm.sectors[3].sy == 0);
  CHECK(rvn_walkmap_sample(&wm, -16, -16) == 100 - 20 + 16);
  CHECK(rvn_walkmap_sample(&wm, -1, -1) == 96);
  CHECK(rvn_walkmap_sample(&wm, 0, -1) == 96 + 16);
  CHECK(rvn_walkmap_sample(&wm, -1, 0) == 96 + 25);
  CHECK(rvn_walkmap_sample(&wm, 0, 0) == 96 + 136);
  CHECK(rvn_walkmap_sample(&wm, -17, -1) == RVN_WALK_VOID);

  uint64_t hash = rvn_walkmap_hash(&wm);
  CHECK(hash != 0);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 0, 0, 0, 0, 0, &floor, 0, 1) == RVN_WALK_OK);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 0, 0, 0, 0, 0, &floor, 1, 0) == RVN_WALK_OK);
  CHECK(rvn_walkmap_hash(&wm) == hash);

  CHECK(rvn_walkmap_stamp_grid(NULL, 0, 0, 0, 0, 0, 0, &floor, 1, 1) ==
        RVN_WALK_ERR_ARG);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 0, 0, 0, 0, 0, NULL, 1, 1) ==
        RVN_WALK_ERR_ARG);
  check_void_and_invalid_hash(NULL);

  struct rvn_walkmap bad = wm;
  bad.sector_count = RVN_WALK_MAX_SECTORS + 1;
  CHECK(rvn_walkmap_stamp_grid(&bad, 0, 0, 0, 0, 0, 0, &floor, 1, 1) ==
        RVN_WALK_ERR_LIMIT);
  check_void_and_invalid_hash(&bad);
  bad = wm;
  bad.sectors = NULL;
  CHECK(rvn_walkmap_stamp_grid(&bad, 0, 0, 0, 0, 0, 0, &floor, 1, 1) ==
        RVN_WALK_ERR_ARG);
  check_void_and_invalid_hash(&bad);

  struct rvn_walk_sector sectors[] = {wm.sectors[3], wm.sectors[0]};
  bad = (struct rvn_walkmap){.sectors = sectors, .sector_count = 2, .sector_cap = 2};
  check_void_and_invalid_hash(&bad);
  /* Binary search hits the first duplicate, whose queried cell is void. */
  sectors[0].sx = sectors[1].sx;
  sectors[0].sy = sectors[1].sy;
  check_void_and_invalid_hash(&bad);
  sectors[0] = wm.sectors[0];
  sectors[0].cells = NULL;
  bad.sector_count = 1;
  check_void_and_invalid_hash(&bad);

  CHECK(rvn_walkmap_stamp_grid(&wm, -1, -1, 0, 0, 0, 0, &blocker, 1, 1) ==
        RVN_WALK_OK);
  CHECK(rvn_walkmap_sample(&wm, -1, -1) == RVN_WALK_BLOCKED);
  CHECK(rvn_walkmap_stamp_grid(&wm, -1, -1, 100, 0, 0, 0, &floor, 1, 1) ==
        RVN_WALK_OK);
  CHECK(rvn_walkmap_sample(&wm, -1, -1) == RVN_WALK_BLOCKED);
  rvn_walkmap_free(&wm);
}

static void check_position(const struct rvn_walker *w, int32_t x, int32_t y, int32_t z)
{
  CHECK(w->x == x && w->y == y && w->z == z);
}

static void test_corner_pinch(void)
{
  const uint8_t grid[] = {16, 255, 255, 16};
  struct rvn_walkmap wm;
  struct rvn_walker w;
  rvn_walkmap_init(&wm);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 0, 0, 0, 0, 0, grid, 2, 2) == RVN_WALK_OK);
  CHECK(rvn_walker_spawn(&w, &wm, 8, 8, 24, 64) == RVN_WALK_OK);
  CHECK(rvn_walker_step(&w, &wm, 16, 16) == RVN_WALK_OK);
  check_position(&w, 8, 8, 16);
  rvn_walkmap_free(&wm);
}

static void test_diagonal_crossing_order(void)
{
  const uint8_t x_first[] = {1, 1, 255, 1};
  const uint8_t y_first[] = {1, 255, 1, 1};
  struct rvn_walkmap wm;
  struct rvn_walker w;
  rvn_walkmap_init(&wm);
  /* A raw cell value of 0 is void, so stamp height 1 at base Z -1. */
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 0, -1, 0, 0, 0, x_first, 2, 2) == RVN_WALK_OK);
  CHECK(rvn_walker_spawn(&w, &wm, 14, 12, 24, 64) == RVN_WALK_OK);
  CHECK(rvn_walker_step(&w, &wm, 4, 5) == RVN_WALK_OK);
  check_position(&w, 18, 17, 0);
  rvn_walkmap_free(&wm);

  rvn_walkmap_init(&wm);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 0, -1, 0, 0, 0, y_first, 2, 2) == RVN_WALK_OK);
  CHECK(rvn_walker_spawn(&w, &wm, 12, 14, 24, 64) == RVN_WALK_OK);
  CHECK(rvn_walker_step(&w, &wm, 5, 4) == RVN_WALK_OK);
  check_position(&w, 17, 18, 0);
  rvn_walkmap_free(&wm);
}

static void test_diagonal_heights(void)
{
  const uint8_t grid[] = {41, 1, 41, 51};
  const uint8_t passable[] = {41, 1, 41, 21};
  struct rvn_walkmap wm;
  struct rvn_walker w;
  rvn_walkmap_init(&wm);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 0, -41, 0, 0, 0, grid, 2, 2) == RVN_WALK_OK);
  CHECK(rvn_walkmap_stamp_grid(&wm, 32, 0, -41, 0, 0, 0, passable, 2, 2) == RVN_WALK_OK);

  CHECK(rvn_walker_spawn(&w, &wm, 0, 0, 24, 64) == RVN_WALK_OK);
  CHECK(rvn_walker_step(&w, &wm, 16, 16) == RVN_WALK_OK);
  check_position(&w, 16, 8, -40);

  CHECK(rvn_walker_spawn(&w, &wm, 32, 0, 24, 64) == RVN_WALK_OK);
  CHECK(rvn_walker_step(&w, &wm, 16, 16) == RVN_WALK_OK);
  check_position(&w, 48, 16, -20);
  rvn_walkmap_free(&wm);
}

static void test_spawn_z(void)
{
  const uint8_t grid[] = {81, 15, 255};
  struct rvn_walkmap wm;
  struct rvn_walker w;
  rvn_walkmap_init(&wm);
  struct rvn_walkmap invalid = {.sector_count = 1};
  CHECK(rvn_walker_spawn_z(&w, &invalid, 0, 0, 0, 24, 64) == RVN_WALK_ERR_ARG);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 0, -48, 0, 0, 0, grid, 3, 1) == RVN_WALK_OK);
  CHECK(rvn_walker_spawn_z(&w, &wm, 0, 0, 9, 24, 64) == RVN_WALK_OK);
  check_position(&w, 0, 0, 33);
  CHECK(w.step_up == 24 && w.step_down == 64);
  CHECK(rvn_walker_spawn_z(&w, &wm, 0, 0, 97, 24, 64) == RVN_WALK_OK);
  check_position(&w, 0, 0, 33);

  const struct {
    int32_t x, z, step_up, step_down;
  } blocked[] = {
    {1, 8, 24, 64}, {1, 98, 24, 64},
    {1, INT32_MIN, INT32_MAX, 64}, {16, INT32_MAX, 24, INT32_MAX},
    {32, 33, 24, 64}, {48, 33, 24, 64}
  };
  for (size_t i = 0; i < sizeof blocked / sizeof blocked[0]; ++i) {
    CHECK(rvn_walker_spawn_z(&w, &wm, blocked[i].x, 0, blocked[i].z,
                             blocked[i].step_up, blocked[i].step_down) == RVN_WALK_ERR_BLOCKED);
    check_position(&w, 0, 0, 33);
    CHECK(w.step_up == 24 && w.step_down == 64);
  }
  rvn_walkmap_free(&wm);
}

static void test_walker(void)
{
  const uint8_t heights[][2] = {
    {80, 96}, {80, 105}, {80, 216}, {80, 16}, {80, 15}
  };
  const uint8_t wall[] = {16, 16, 255, 16, 16};
  struct rvn_walkmap wm;
  rvn_walkmap_init(&wm);
  for (size_t i = 0; i < sizeof heights / sizeof heights[0]; ++i)
    CHECK(rvn_walkmap_stamp_grid(&wm, 0, (int32_t)i * 16, 0, 0, 0, 0,
                                 heights[i], 2, 1) == RVN_WALK_OK);
  CHECK(rvn_walkmap_sample(&wm, 16, 48) == 80 - 64);
  CHECK(rvn_walkmap_sample(&wm, 16, 64) == 80 - 65);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 96, 0, 0, 0, 0, wall, 5, 1) == RVN_WALK_OK);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 112, 0, 0, 0, 0, wall, 5, 1) == RVN_WALK_OK);

  struct rvn_walker w = {7, 9, 11, 13, 15};
  CHECK(rvn_walker_spawn(&w, &wm, 0, -16, 24, 64) == RVN_WALK_ERR_BLOCKED);
  check_position(&w, 7, 9, 11);
  CHECK(w.step_up == 13 && w.step_down == 15);
  CHECK(rvn_walker_spawn(&w, &wm, 32, 96, 24, 64) == RVN_WALK_ERR_BLOCKED);
  check_position(&w, 7, 9, 11);
  CHECK(w.step_up == 13 && w.step_down == 15);
  CHECK(rvn_walker_spawn(&w, &wm, 0, 0, -1, 64) == RVN_WALK_ERR_ARG);
  CHECK(rvn_walker_spawn(&w, &wm, 0, 0, 24, -1) == RVN_WALK_ERR_ARG);

  const int32_t end_x[] = {16, 8, 8, 16, 8};
  const int32_t end_z[] = {96, 80, 80, 16, 80};
  for (size_t i = 0; i < sizeof end_x / sizeof end_x[0]; ++i) {
    int32_t y = (int32_t)i * 16;
    CHECK(rvn_walker_spawn(&w, &wm, 0, y, 24, 64) == RVN_WALK_OK);
    CHECK(rvn_walker_step(&w, &wm, 16, 0) == RVN_WALK_OK);
    check_position(&w, end_x[i], y, end_z[i]);
  }

  CHECK(rvn_walker_spawn(&w, &wm, 24, 96, 24, 64) == RVN_WALK_OK);
  CHECK(rvn_walker_step(&w, &wm, 16, 16) == RVN_WALK_OK);
  check_position(&w, 24, 112, 16);
  CHECK(rvn_walker_spawn(&w, &wm, 0, 96, 24, 64) == RVN_WALK_OK);
  CHECK(rvn_walkmap_sample(&wm, 64, 96) == 16);
  CHECK(rvn_walker_step(&w, &wm, 64, 0) == RVN_WALK_OK);
  CHECK(w.x > 0 && w.x < 32 && w.y == 96 && w.z == 16);
  int32_t before = w.x;
  CHECK(rvn_walker_step(&w, &wm, INT32_MAX, 0) == RVN_WALK_ERR_LIMIT);
  check_position(&w, before, 96, 16);
  w.step_up = -1;
  CHECK(rvn_walker_step(&w, &wm, 1, 0) == RVN_WALK_ERR_ARG);
  w.step_up = 24;
  w.step_down = -1;
  CHECK(rvn_walker_step(&w, &wm, 1, 0) == RVN_WALK_ERR_ARG);
  rvn_walkmap_free(&wm);
}

static void write_sector(void)
{
  /* An unnamed tile at (0, 0, 100), with zero flags. */
  uint8_t body[17] = {[13] = 100};
  struct rvn_map_record record = {
    .tag = 0x00090000u, .aux = 0x0009u, .raw_a = sizeof body, .body_len = sizeof body
  };
  struct rvn_map_sector map;
  rvn_map_init(&map);
  map.version = 15;
  map.header_size = 16;
  map.header_count = 1;
  map.record_count = 1;
  map.records = &record;
  map.blob = body;
  map.blob_len = sizeof body;
  uint8_t *bytes = NULL;
  size_t size = 0;
  CHECK(rvn_map_write(&map, &bytes, &size) == RVN_MAP_OK);
  write_file("data/Map/0_0_0.DAT", bytes, size);
  free(bytes);
}

static void write_imagery(const char *path, uint8_t ramp, uint8_t width)
{
  enum { HEADER = 20, TABLE = 8 + 76, STATE = HEADER + 8, WALK = HEADER + TABLE };
  const uint8_t bytes[WALK + 8] = {
    [0] = 'C', 'G', 'S', 'R', [16] = TABLE + 8,
    [HEADER + 4] = 1, [STATE + 0x42] = width, [STATE + 0x44] = 2,
    [WALK] = 16, ramp, 255, 16,
             16, 32, 255, 16
  };
  write_file(path, bytes, sizeof bytes);
}

static void check_preserved(const struct rvn_walkmap *wm,
                            const struct rvn_walkmap *before, uint64_t hash)
{
  CHECK(wm->sectors == before->sectors && wm->sector_cap == before->sector_cap);
  CHECK(wm->sector_count == before->sector_count);
  CHECK(wm->stamped_entities == before->stamped_entities);
  CHECK(wm->stamped_cells == before->stamped_cells);
  CHECK(rvn_walkmap_hash(wm) == hash);
}

static void test_stamp_elevation_limits(void)
{
  const uint8_t floor = 1;
  const uint8_t high[] = {1, 100};
  const uint8_t low[] = {4, 1};
  const uint8_t blocker = UINT8_MAX;
  struct rvn_walkmap wm;
  rvn_walkmap_init(&wm);

  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 0, 32765, 0, 0, 0, &floor, 1, 1) ==
        RVN_WALK_OK);
  CHECK(rvn_walkmap_stamp_grid(&wm, 16, 0, -32768, 0, 0, 0, &floor, 1, 1) ==
        RVN_WALK_OK);
  CHECK(rvn_walkmap_stamp_grid(&wm, 32, 0, 32700, 0, 0, 0, &blocker, 1, 1) ==
        RVN_WALK_OK);
  CHECK(rvn_walkmap_sample(&wm, 0, 0) == 32766);
  CHECK(rvn_walkmap_sample(&wm, 16, 0) == -32767);
  CHECK(rvn_walkmap_sample(&wm, 32, 0) == RVN_WALK_BLOCKED);

  struct rvn_walkmap before = wm;
  uint64_t hash = rvn_walkmap_hash(&wm);
  CHECK(rvn_walkmap_stamp_grid(&wm, 48, 0, 32700, 0, 0, 0, high, 2, 1) ==
        RVN_WALK_ERR_LIMIT);
  check_preserved(&wm, &before, hash);
  CHECK(rvn_walkmap_stamp_grid(&wm, -32, 0, -32770, 0, 0, 0, low, 2, 1) ==
        RVN_WALK_ERR_LIMIT);
  check_preserved(&wm, &before, hash);
  rvn_walkmap_free(&wm);
}

static void test_build_stamp_limit(const char *root, const char *tile_path,
                                   const struct rvn_catalog *cat,
                                   struct rvn_walkmap *wm)
{
  enum { HEADER = 20, TABLE = 8 + 76, STATE = HEADER + 8, WALK = HEADER + TABLE,
         WIDTH = 128, HEIGHT = 64, HEADER_SIZE = TABLE + WIDTH * HEIGHT,
         ENTITY_COUNT = 8193 };
  static const uint8_t tile[WALK + WIDTH * HEIGHT] = {
    [0] = 'C', 'G', 'S', 'R', [16] = HEADER_SIZE & 0xff, [17] = HEADER_SIZE >> 8,
    [HEADER + 4] = 1, [STATE + 0x42] = WIDTH, [STATE + 0x44] = HEIGHT,
    [WALK] = 1
  };
  write_file(tile_path, tile, sizeof tile);

  struct rvn_world_entity *entities = calloc(ENTITY_COUNT, sizeof *entities);
  CHECK(entities != NULL);
  for (size_t i = 0; i < ENTITY_COUNT; ++i)
    entities[i].type_id = 0x00090000u;
  struct rvn_world world = {.entity_count = ENTITY_COUNT, .entities = entities};
  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
  CHECK(rvn_vfs_mount_dir(&vfs, root) == RVN_VFS_OK);

  struct rvn_walkmap before = *wm;
  uint64_t hash = rvn_walkmap_hash(wm);
  CHECK(rvn_walkmap_build_vfs(&world, cat, &vfs, wm) == RVN_WALK_ERR_LIMIT);
  check_preserved(wm, &before, hash);
  rvn_vfs_destroy(&vfs);
  free(entities);
}

static void test_build_asset_miss_limit(const char *root,
                                        const struct rvn_catalog *cat,
                                        struct rvn_walkmap *wm)
{
  enum { TYPE_COUNT = 4097, ENTITY_COUNT = 8193 };
  const struct rvn_catalog_type *tile = rvn_catalog_find_type(cat, 0x00090000u);
  CHECK(tile != NULL);
  struct rvn_catalog budget_cat = {.type_count = TYPE_COUNT};
  budget_cat.types = malloc(TYPE_COUNT * sizeof *budget_cat.types);
  CHECK(budget_cat.types != NULL);
  for (uint32_t i = 0; i < TYPE_COUNT; ++i) {
    budget_cat.types[i] = *tile;
    budget_cat.types[i].type_id = i + 1000u;
  }

  struct rvn_world_entity *entities = calloc(ENTITY_COUNT, sizeof *entities);
  CHECK(entities != NULL);
  for (uint32_t i = 0; i < ENTITY_COUNT; ++i)
    entities[i].type_id = (i % TYPE_COUNT) + 1000u;
  struct rvn_world world = {.entity_count = ENTITY_COUNT, .entities = entities};
  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
  CHECK(rvn_vfs_mount_dir(&vfs, root) == RVN_VFS_OK);

  struct rvn_walkmap before = *wm;
  uint64_t hash = rvn_walkmap_hash(wm);
  CHECK(rvn_walkmap_build_vfs(&world, &budget_cat, &vfs, wm) == RVN_WALK_ERR_LIMIT);
  check_preserved(wm, &before, hash);
  rvn_vfs_destroy(&vfs);
  free(entities);
  rvn_catalog_free(&budget_cat);
}

static void test_build(void)
{
  static const char class_def[] =
    "CLASS Tile\nBEGIN\nTYPES\nBEGIN\n"
    "Tile \"Tile\\tile.i2d\" 0x00090000\n"
    "Ramp \"Tile\\ramp.i2d\" 0x00090001\nEND\nEND\n";
  static const char tile_path[] = "data/Imagery/Tile/tile.i2d";
  make_dir("data");
  make_dir("data/Map");
  make_dir("data/Imagery");
  make_dir("data/Imagery/Tile");
  write_file("data/class.def", class_def, sizeof class_def - 1);
  write_sector();
  write_imagery(tile_path, 32, 4);
  write_imagery("data/Imagery/Tile/ramp.i2d", 48, 4);

  char root[4096];
  make_path(root, sizeof root, "data");
  struct rvn_catalog cat;
  struct rvn_world world;
  struct rvn_walkmap wm;
  struct rvn_vfs vfs;
  rvn_catalog_init(&cat);
  rvn_world_init(&world);
  rvn_walkmap_init(&wm);
  rvn_vfs_init(&vfs);

  CHECK(rvn_catalog_load_dir(root, &cat) == RVN_CATALOG_OK);
  CHECK(rvn_world_load_dir(root, 0, &world) == RVN_WORLD_OK);
  CHECK(world.entity_count == 1);
  struct rvn_world_entity entities[] = {
    world.entities[0], world.entities[0], world.entities[0], world.entities[0]
  };
  entities[0].x = 192;
  entities[0].z = (int32_t)0xaaaaaaaau;
  entities[2].type_id = 0x00090001u;
  entities[2].x = 64;
  entities[3].x = 128;
  struct rvn_world mixed = {.entity_count = 4, .entities = entities};
  CHECK(rvn_vfs_mount_dir(&vfs, root) == RVN_VFS_OK);
  CHECK(rvn_walkmap_build_vfs(&mixed, &cat, &vfs, &wm) == RVN_WALK_OK);
  rvn_vfs_destroy(&vfs);
  CHECK(wm.sector_count == 1 && wm.stamped_entities == 3 && wm.stamped_cells == 24);
  CHECK(rvn_walkmap_sample(&wm, 0, 0) == 116);
  CHECK(rvn_walkmap_sample(&wm, 16, 0) == 132);
  CHECK(rvn_walkmap_sample(&wm, 32, 0) == RVN_WALK_BLOCKED);
  CHECK(rvn_walkmap_sample(&wm, 32, 16) == RVN_WALK_BLOCKED);
  CHECK(rvn_walkmap_sample(&wm, 80, 0) == 148);
  CHECK(rvn_walkmap_sample(&wm, 144, 0) == 132);
  CHECK(rvn_walkmap_sample(&wm, 192, 0) == RVN_WALK_VOID);
  CHECK(rvn_walkmap_sample(&wm, 224, 0) == RVN_WALK_VOID);
  uint64_t hash = rvn_walkmap_hash(&wm);
  CHECK(hash != 0);
  CHECK(rvn_walkmap_build_dir(root, &mixed, &cat, &wm) == RVN_WALK_OK);
  CHECK(rvn_walkmap_hash(&wm) == hash);

  const int32_t sector_edge = RVN_WALK_SECTOR_CELLS * RVN_WALK_CELL_SIZE;
  struct rvn_world_entity edge_entity = entities[0];
  edge_entity.x = sector_edge - 32;
  struct rvn_world edge_world = {.entity_count = 1, .entities = &edge_entity};
  struct rvn_walkmap edge_map;
  rvn_walkmap_init(&edge_map);
  CHECK(rvn_walkmap_build_dir(root, &edge_world, &cat, &edge_map) == RVN_WALK_OK);
  CHECK(edge_map.sector_count == 0 && edge_map.stamped_entities == 0 &&
        edge_map.stamped_cells == 0);
  CHECK(rvn_walkmap_sample(&edge_map, sector_edge - 32, 0) == RVN_WALK_VOID);
  CHECK(rvn_walkmap_sample(&edge_map, sector_edge, 0) == RVN_WALK_VOID);

  edge_entity.z = INT16_MAX - 32;
  CHECK(rvn_walkmap_build_dir(root, &edge_world, &cat, &edge_map) == RVN_WALK_ERR_LIMIT);
  rvn_walkmap_free(&edge_map);

  write_imagery(tile_path, 33, 4);
  CHECK(rvn_walkmap_build_dir(root, &mixed, &cat, &wm) == RVN_WALK_OK);
  CHECK(rvn_walkmap_sample(&wm, 16, 0) == 133);
  uint64_t changed = rvn_walkmap_hash(&wm);
  CHECK(changed != 0 && changed != hash);
  struct rvn_walkmap before = wm;
  write_imagery(tile_path, 33, 8);
  CHECK(rvn_walkmap_build_dir(root, &mixed, &cat, &wm) == RVN_WALK_ERR_FORMAT);
  check_preserved(&wm, &before, changed);

  test_build_stamp_limit(root, tile_path, &cat, &wm);
  write_imagery(tile_path, 33, 4);
  test_build_asset_miss_limit(root, &cat, &wm);
  static const uint8_t empty_zip[22] = {'P', 'K', 0x05, 0x06};
  write_file("outside.rvi", empty_zip, sizeof empty_zip);
  char link[4096];
  make_path(link, sizeof link, "data/imagery.rvi");
  CHECK(symlink("../outside.rvi", link) == 0);
  CHECK(rvn_walkmap_build_dir(root, &mixed, &cat, &wm) != RVN_WALK_OK);
  check_preserved(&wm, &before, changed);

  rvn_walkmap_free(&wm);
  rvn_world_free(&world);
  rvn_catalog_free(&cat);
}

static const int32_t directions[][2] = {{16, 0}, {-16, 0}, {0, 16}, {0, -16}};

static int check_town_boundary(const struct rvn_walkmap *wm, const struct rvn_walker *town)
{
  /* Inspect cardinal cell boundaries within 32 cells of Town. */
  for (int32_t y = town->y - 512; y <= town->y + 512; y += RVN_WALK_CELL_SIZE) {
    for (int32_t x = town->x - 512; x <= town->x + 512; x += RVN_WALK_CELL_SIZE) {
      struct rvn_walker w;
      if (rvn_walker_spawn(&w, wm, x, y, town->step_up, town->step_down) != RVN_WALK_OK)
        continue;
      for (size_t i = 0; i < sizeof directions / sizeof directions[0]; ++i) {
        int32_t dx = directions[i][0], dy = directions[i][1];
        int16_t z = rvn_walkmap_sample(wm, x + dx, y + dy);
        if (z == RVN_WALK_VOID)
          continue;
        if (z == RVN_WALK_BLOCKED) {
          CHECK(rvn_walker_spawn(&w, wm, x + dx, y + dy, town->step_up, town->step_down) ==
                RVN_WALK_ERR_BLOCKED);
          return 1;
        }
        if (z - w.z > w.step_up || w.z - z > w.step_down) {
          CHECK(rvn_walker_step(&w, wm, dx, dy) == RVN_WALK_OK);
          CHECK(rvn_walkmap_sample(wm, w.x, w.y) != z);
          CHECK(w.x != x + dx || w.y != y + dy);
          return 1;
        }
      }
    }
  }
  return 0;
}

static void test_owner(const char *owner)
{
  struct rvn_catalog cat;
  struct rvn_world world;
  struct rvn_walkmap wm;
  rvn_catalog_init(&cat);
  rvn_world_init(&world);
  rvn_walkmap_init(&wm);
  CHECK(rvn_catalog_load_dir(owner, &cat) == RVN_CATALOG_OK);
  const struct rvn_catalog_location *loc = rvn_catalog_find_location(&cat, "Town");
  CHECK(loc && loc->x == 6300 && loc->y == 21500 && loc->z == 96 && loc->level == 0);
  CHECK(rvn_world_load_dir(owner, 0, &world) == RVN_WORLD_OK);
  CHECK(rvn_walkmap_build_dir(owner, &world, &cat, &wm) == RVN_WALK_OK);
  CHECK(wm.sector_count > 0 && wm.stamped_entities > 0 && wm.stamped_cells > 0);
  uint64_t hash = rvn_walkmap_hash(&wm);
  CHECK(hash != 0);

  struct rvn_walker w;
  CHECK(rvn_walker_spawn_z(&w, &wm, loc->x, loc->y, loc->z, RVN_WALK_DEFAULT_STEP_UP,
                           RVN_WALK_DEFAULT_STEP_DOWN) == RVN_WALK_OK);
  fprintf(stderr, "owner walkmap: sectors=%u entities=%u cells=%u z=%d hash=%016llx\n",
          wm.sector_count, wm.stamped_entities, wm.stamped_cells, w.z,
          (unsigned long long)hash);
  CHECK(w.x == loc->x && w.y == loc->y && w.z == 33);
  int moved = 0;
  for (size_t i = 0; i < sizeof directions / sizeof directions[0]; ++i) {
    struct rvn_walker probe = w;
    int32_t dx = directions[i][0], dy = directions[i][1];
    CHECK(rvn_walker_step(&probe, &wm, dx, dy) == RVN_WALK_OK);
    if (probe.x != w.x || probe.y != w.y)
      moved = 1;
  }
  CHECK(moved);
  CHECK(check_town_boundary(&wm, &w));

  rvn_walkmap_free(&wm);
  rvn_world_free(&world);
  rvn_catalog_free(&cat);
}

int main(void)
{
  CHECK(mkdir(RVN_TEST_TMP_DIR, 0700) == 0 || errno == EEXIST);
  CHECK(mkdtemp(tmp_root) != NULL);
  CHECK(atexit(cleanup) == 0);
  test_errors();
  test_stamp();
  test_stamp_elevation_limits();
  test_walker();
  test_corner_pinch();
  test_diagonal_crossing_order();
  test_diagonal_heights();
  test_spawn_z();
  test_build();

  const char *owner = getenv("RVN_OWNER_DIR");
  if (owner && *owner)
    test_owner(owner);
  return EXIT_SUCCESS;
}
