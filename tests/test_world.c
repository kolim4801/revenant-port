#define _XOPEN_SOURCE 700
/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "fmt/map.h"
#include "render/render.h"
#include "sim/world.h"

#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef RVN_TEST_TMP_DIR
#define RVN_TEST_TMP_DIR "/var/tmp/rvn_tmp_world"
#endif

#define CHECK(cond) do { \
  if (!(cond)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(EXIT_FAILURE); \
  } \
} while (0)

static char tmp_root[] = RVN_TEST_TMP_DIR ".XXXXXX";
static const uint32_t tile_flags = 0x04000100u;
static const uint32_t trig_flags = 0x28000001u;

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

static void put_u32(uint8_t *dest, uint32_t value)
{
  for (unsigned i = 0; i < 4; ++i)
    dest[i] = (uint8_t)(value >> (8u * i));
}

static void add_entity(struct rvn_map_sector *map, uint32_t tag,
                       const char *name, uint8_t name_len, uint32_t flags,
                       int32_t x, int32_t y, int32_t z)
{
  struct rvn_map_record *record = &map->records[map->record_count++];
  uint8_t *body = map->blob + map->blob_len;
  size_t prefix = (tag & 0xffffu) == 4u ? 2u : 0u;
  size_t len = prefix + 1u + name_len + 16u;

  *record = (struct rvn_map_record){
    .tag = tag, .raw_a = (uint16_t)len,
    .body_off = (uint32_t)map->blob_len, .body_len = (uint32_t)len
  };
  memset(body, 0, prefix);
  body[prefix] = name_len;
  for (size_t i = 0; i < name_len; ++i)
    body[prefix + 1u + i] = (uint8_t)name[i] ^ 0x80u;

  uint8_t *fields = body + prefix + 1u + name_len;
  put_u32(fields, flags);
  put_u32(fields + 4, (uint32_t)x);
  put_u32(fields + 8, (uint32_t)y);
  put_u32(fields + 12, (uint32_t)z);
  map->blob_len += len;
}

static void write_sector(const char *relative, int script_sector)
{
  struct rvn_map_record records[3];
  uint8_t blob[64];
  struct rvn_map_sector map;
  rvn_map_init(&map);
  map.version = 15;
  map.header_size = 16;
  map.records = records;
  map.blob = blob;

  if (script_sector) {
    add_entity(&map, 0x000c0004u, "trig", 4, trig_flags, 1500, 2500, 33);
    map.records[map.record_count - 1].aux = 0x1234u;
    map.records[map.record_count - 1].seq = 0x5678u;
    add_entity(&map, 0x00190000u, "chest", 5, 0, 0, 0, 0);
  } else {
    add_entity(&map, 0x00090000u, "tile", 4, tile_flags, 100, 200, -12);
    records[map.record_count++] = (struct rvn_map_record){
      .tag = UINT32_MAX, .body_off = (uint32_t)map.blob_len, .is_tombstone = 1
    };
    add_entity(&map, 0x00090000u, "bad\0name", 8, 0, 50, 50, 0);
  }
  map.header_count = map.record_count;
  uint8_t *bytes = NULL;
  size_t size = 0;
  CHECK(rvn_map_write(&map, &bytes, &size) == RVN_MAP_OK);
  write_file(relative, bytes, size);
  free(bytes);
}

static void check_load_error(const char *dir, int32_t level,
                             struct rvn_world *w, enum rvn_world_err expected)
{
  const struct rvn_world before = *w;
  const uint64_t hash = rvn_world_hash(w);
  CHECK(rvn_world_load_dir(dir, level, w) == expected);
  CHECK(w->sectors == before.sectors && w->entities == before.entities);
  CHECK(w->level == before.level && w->sector_count == before.sector_count &&
        w->entity_count == before.entity_count);
  CHECK(w->min_sx == before.min_sx && w->max_sx == before.max_sx &&
        w->min_sy == before.min_sy && w->max_sy == before.max_sy);
  CHECK(w->min_x == before.min_x && w->max_x == before.max_x &&
        w->min_y == before.min_y && w->max_y == before.max_y &&
        w->min_z == before.min_z && w->max_z == before.max_z);
  CHECK(rvn_world_hash(w) == hash);
}

static void check_repeat_load(const char *dir, struct rvn_world *w)
{
  const uint64_t hash = rvn_world_hash(w);
  const uint64_t full_hash = rvn_world_full_hash(w);
  CHECK(hash != 0);
  CHECK(full_hash != 0);
  CHECK(rvn_world_load_dir(dir, w->level, w) == RVN_WORLD_OK);
  CHECK(rvn_world_hash(w) == hash);
  CHECK(rvn_world_full_hash(w) == full_hash);
}

static void test_light_defs(void)
{
  struct rvn_map_record records[4];
  uint8_t blob[320];
  struct rvn_map_sector map;
  rvn_map_init(&map);
  map.version = 15;
  map.header_size = 16;
  map.records = records;
  map.blob = blob;

  for (unsigned i = 0; i < 4; ++i) {
    add_entity(&map, i == 3 ? 0x000f0000u : 0x00090000u,
               "lamp", 4, i == 1 ? 0u : 0x100u,
               100, 200, 0);
    const uint32_t tail_len = i == 2 ? 41u : 42u;
    uint8_t *tail = blob + map.blob_len;
    memset(tail, 0, tail_len);
    tail[19] = 0xa5u;
    tail[36] = 231u;
    tail[37] = 117u;
    tail[38] = 43u;
    tail[39] = 189u;
    tail[40] = 0x34u;
    if (tail_len == 42u)
      tail[41] = 0x12u;
    records[i].body_len += tail_len;
    records[i].raw_a = (uint16_t)records[i].body_len;
    map.blob_len += tail_len;
  }
  map.header_count = map.record_count;
  uint8_t *bytes = NULL;
  size_t size = 0;
  CHECK(rvn_map_write(&map, &bytes, &size) == RVN_MAP_OK);
  make_dir("lights");
  make_dir("lights/Map");
  write_file("lights/Map/0_0_0.DAT", bytes, size);
  free(bytes);

  char dir[4096];
  make_path(dir, sizeof dir, "lights");
  struct rvn_world w;
  rvn_world_init(&w);
  CHECK(rvn_world_load_dir(dir, 0, &w) == RVN_WORLD_OK);
  CHECK(w.entity_count == 4);
  const struct rvn_world_entity *ent = &w.entities[0];
  CHECK(ent->has_light == 1);
  CHECK(ent->light_flags == 0xa5u);
  CHECK(ent->light_r == 231u && ent->light_g == 117u && ent->light_b == 43u);
  CHECK(ent->light_intensity == 189u && ent->light_mult == 0x1234u);
  CHECK(w.entities[1].has_light == 0); /* Full tail, no light flag. */
  CHECK(w.entities[2].has_light == 0); /* Light flag, truncated tail. */
  CHECK(w.entities[3].has_light == 0); /* Monster generator, not a light. */
  check_repeat_load(dir, &w);
  rvn_world_free(&w);
}

static void test_world_load(void)
{
  char flat[4096], path[4096], link_path[4096];
  make_dir("flat");
  make_dir("flat/Map");
  write_sector("flat/Map/0_1_2.DAT", 1);
  write_sector("flat/Map/0_0_0.DAT", 0);
  make_path(flat, sizeof flat, "flat");

  struct rvn_world w;
  rvn_world_init(&w);
  CHECK(rvn_world_load_dir(flat, 0, &w) == RVN_WORLD_OK);
  CHECK(w.level == 0 && w.sector_count == 2 && w.entity_count == 2);
  CHECK(w.sectors[0].sx == 0 && w.sectors[0].sy == 0);
  CHECK(w.sectors[1].sx == 1 && w.sectors[1].sy == 2);
  CHECK(w.min_sx == 0 && w.max_sx == 1 && w.min_sy == 0 && w.max_sy == 2);
  CHECK(w.min_x == 100 && w.max_x == 1500 && w.min_y == 200 && w.max_y == 2500 &&
        w.min_z == -12 && w.max_z == 33);

  const struct rvn_world_entity *tile = &w.entities[0];
  CHECK(tile->tag == 0x00090000u && tile->class_id == 0x09 && tile->sector_index == 0);
  CHECK(tile->type_id == 0u);
  CHECK(tile->x == 100 && tile->y == 200 && tile->z == -12 && tile->flags == tile_flags);
  CHECK(tile->name_len == 4 && memcmp(tile->name, "tile", sizeof "tile") == 0);

  const struct rvn_world_entity *trig = &w.entities[1];
  CHECK(trig->tag == 0x000c0004u && trig->class_id == 0x0c && trig->sector_index == 1);
  CHECK(trig->type_id == 0x12345678u);
  CHECK(trig->x == 1500 && trig->y == 2500 && trig->z == 33 && trig->flags == trig_flags);
  CHECK(trig->name_len == 4 && memcmp(trig->name, "trig", sizeof "trig") == 0);

  const uint64_t hash = rvn_world_hash(&w);
  const uint64_t full_hash = rvn_world_full_hash(&w);
  w.entities[0].type_id = 1u;
  CHECK(rvn_world_full_hash(&w) != full_hash);
  CHECK(rvn_world_hash(&w) == hash);
  w.entities[0].type_id = 0u;

  w.entities[1].type_id ^= 1u;
  CHECK(rvn_world_full_hash(&w) != full_hash);
  CHECK(rvn_world_hash(&w) == hash);
  w.entities[1].type_id ^= 1u;
  check_repeat_load(flat, &w);

  CHECK(rvn_world_load_dir(flat, 0, NULL) == RVN_WORLD_ERR_ARG);
  check_load_error(NULL, 0, &w, RVN_WORLD_ERR_ARG);
  check_load_error("", 0, &w, RVN_WORLD_ERR_ARG);
  check_load_error(flat, -1, &w, RVN_WORLD_ERR_ARG);
  check_load_error(flat, 9, &w, RVN_WORLD_ERR_NOT_FOUND);
  make_path(path, sizeof path, "missing");
  check_load_error(path, 0, &w, RVN_WORLD_ERR_IO);

  make_dir("sym");
  make_dir("sym/Map");
  write_sector("sym/Map/0_0_0.DAT", 0);
  make_dir("real_modules");
  make_path(link_path, sizeof link_path, "sym/Modules");
  CHECK(symlink("../real_modules", link_path) == 0);
  make_path(path, sizeof path, "sym");
  check_load_error(path, 0, &w, RVN_WORLD_ERR_IO);

  make_dir("corrupt");
  make_dir("corrupt/Map");
  write_sector("corrupt/Map/0_0_0.DAT", 0);
  write_file("corrupt/Map/0_1_2.DAT", "MAP ", 4);
  make_path(path, sizeof path, "corrupt");
  check_load_error(path, 0, &w, RVN_WORLD_ERR_FORMAT);

  make_dir("dup");
  make_dir("dup/Map");
  write_sector("dup/Map/0_0_0.DAT", 0);
  write_sector("dup/Map/0_00_0.DAT", 0);
  make_path(path, sizeof path, "dup");
  check_load_error(path, 0, &w, RVN_WORLD_ERR_FORMAT);
  rvn_world_free(&w);
}

static uint64_t compose_hash(const struct rvn_scene *scene, struct rvn_frame *fb)
{
  CHECK(rvn_scene_compose(scene, fb) == 0);
  return rvn_frame_hash(fb);
}

static void test_scene(void)
{
  const struct rvn_world_marker markers[] = {
    { .x = 100, .y = 200, .z = -12, .class_id = 0x09 },
    { .x = 1500, .y = 2500, .z = 33, .class_id = 0x0c }
  };
  struct rvn_scene scene;
  struct rvn_frame fb;
  CHECK(rvn_scene_init(&scene, 160, 120, RVN_SCENE_PATTERN_WORLD) == 0);
  CHECK(rvn_frame_alloc(&fb, scene.width, scene.height) == 0);
  scene.world = (struct rvn_world_view){
    .cam_x = 100, .cam_y = 200, .zoom_shift = 4,
    .marker_count = 2, .markers = markers
  };
  const uint64_t hash = compose_hash(&scene, &fb);
  CHECK(compose_hash(&scene, &fb) == hash);
  scene.frame = 1;
  CHECK(compose_hash(&scene, &fb) != hash);
  scene.frame = 0;
  scene.world.cam_x += 48;
  CHECK(compose_hash(&scene, &fb) != hash);
  scene.world.cam_x = 100;
  scene.world.marker_count = 0;
  scene.world.markers = NULL;
  CHECK(compose_hash(&scene, &fb) != hash);

  scene.world.zoom_shift = -1;
  CHECK(rvn_scene_compose(&scene, &fb) == -1);
  scene.world.zoom_shift = 9;
  CHECK(rvn_scene_compose(&scene, &fb) == -1);
  scene.world.zoom_shift = 4;
  scene.world.marker_count = 1;
  CHECK(rvn_scene_compose(&scene, &fb) == -1);
  scene.world.markers = markers;
  scene.world.marker_count = RVN_SCENE_MAX_WORLD_MARKERS + 1u;
  CHECK(rvn_scene_compose(&scene, &fb) == -1);

  const struct rvn_world_sector_box sec0 = { .sx = 0, .sy = 0, .is_opaque = 0 };
  const struct rvn_world_sector_box sec1 = { .sx = 0, .sy = 0, .is_opaque = 1 };
  scene.world.marker_count = 0;
  scene.world.markers = NULL;
  const uint64_t empty_hash = compose_hash(&scene, &fb);
  scene.world.sector_count = 1;
  scene.world.sectors = &sec0;
  const uint64_t sector_hash = compose_hash(&scene, &fb);
  CHECK(sector_hash != empty_hash);
  scene.world.sectors = &sec1;
  const uint64_t opaque_hash = compose_hash(&scene, &fb);
  CHECK(opaque_hash != sector_hash);
  const struct rvn_world_sector_box duplicates[16] = {
    [15] = { .sx = 0, .sy = 0, .is_opaque = 1 }
  };
  scene.world.sector_count = 16;
  scene.world.sectors = duplicates;
  CHECK(compose_hash(&scene, &fb) == opaque_hash);
  scene.world.sector_count = 1;
  scene.world.sectors = NULL;
  CHECK(rvn_scene_compose(&scene, &fb) == -1);
  scene.world.sectors = &sec0;
  scene.world.sector_count = RVN_SCENE_MAX_WORLD_SECTORS + 1u;
  CHECK(rvn_scene_compose(&scene, &fb) == -1);

  const struct rvn_world_marker far = { .x = 100, .y = 100, .z = 0, .class_id = 0x0f };
  const struct rvn_world_marker near = { .x = 104, .y = 104, .z = 4, .class_id = 0x0c };
  const struct rvn_world_marker far_first[] = { far, near };
  const struct rvn_world_marker near_first[] = { near, far };
  scene.world = (struct rvn_world_view){
    .cam_x = 100, .cam_y = 100, .zoom_shift = 0,
    .marker_count = 2, .markers = far_first
  };
  const uint64_t overlap_hash = compose_hash(&scene, &fb);
  scene.world.markers = near_first;
  CHECK(compose_hash(&scene, &fb) == overlap_hash);
  const uint8_t *center = fb.px + ((size_t)(fb.h / 2) * fb.w + fb.w / 2) * 4;
  CHECK(center[0] == 0 && center[1] == 255 && center[2] == 255 && center[3] == 255);

  struct rvn_world_sector_box prep_secs[16];
  struct rvn_world_marker prep_marks[2];
  memcpy(prep_secs, duplicates, sizeof prep_secs);
  memcpy(prep_marks, near_first, sizeof prep_marks);
  uint32_t zero = 0;
  uint32_t over_max = RVN_SCENE_MAX_WORLD_SECTORS + 1u;

  CHECK(rvn_world_view_prepare(NULL, NULL, prep_marks, 1) == 0);
  CHECK(memcmp(prep_marks, near_first, sizeof prep_marks) == 0);
  CHECK(rvn_world_view_prepare(prep_secs, &zero, NULL, 1) == -1);
  CHECK(zero == 0 && memcmp(prep_secs, duplicates, sizeof prep_secs) == 0);
  CHECK(rvn_world_view_prepare(prep_secs, &over_max, NULL, 0) == -1);
  CHECK(over_max == RVN_SCENE_MAX_WORLD_SECTORS + 1u);
  CHECK(memcmp(prep_secs, duplicates, sizeof prep_secs) == 0);
  CHECK(rvn_world_view_prepare(prep_secs, NULL, NULL, 0) == -1);
  CHECK(memcmp(prep_secs, duplicates, sizeof prep_secs) == 0);
  CHECK(rvn_world_view_prepare(NULL, NULL, prep_marks,
                               RVN_SCENE_MAX_WORLD_MARKERS + 1u) == -1);
  CHECK(memcmp(prep_marks, near_first, sizeof prep_marks) == 0);

  scene.world.sectors = duplicates;
  scene.world.sector_count = 16;
  const uint64_t unprepared_hash = compose_hash(&scene, &fb);
  uint32_t prep_sec_cnt = 16;
  CHECK(rvn_world_view_prepare(prep_secs, &prep_sec_cnt, prep_marks, 2) == 0);
  CHECK(prep_sec_cnt == 1 && prep_secs[0].is_opaque == 1);
  CHECK(prep_marks[0].x + prep_marks[0].y == 200);
  CHECK(prep_marks[1].x + prep_marks[1].y == 208);
  scene.world.sectors = prep_secs;
  scene.world.sector_count = prep_sec_cnt;
  scene.world.markers = prep_marks;
  CHECK(compose_hash(&scene, &fb) == unprepared_hash);

  CHECK(rvn_scene_init(&scene, fb.w, fb.h, RVN_SCENE_PATTERN_TEST) == 0);
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  rvn_frame_free(&fb);
}

static void test_owner(const char *owner)
{
  struct rvn_world w;
  rvn_world_init(&w);
  CHECK(rvn_world_load_dir(owner, 0, &w) == RVN_WORLD_OK);
  CHECK(w.level == 0 && w.sector_count == 366 && w.entity_count == 20546);
  CHECK(w.min_x == 0 && w.max_x == 17407 && w.min_y == 14384 && w.max_y == 30759 &&
        w.min_z == -99 && w.max_z == 824);
  check_repeat_load(owner, &w);

  struct rvn_world_marker *markers = malloc(w.entity_count * sizeof *markers);
  struct rvn_world_sector_box *sectors = calloc(w.sector_count, sizeof *sectors);
  CHECK(markers != NULL && sectors != NULL);
  for (uint32_t i = 0; i < w.sector_count; ++i) {
    sectors[i] = (struct rvn_world_sector_box){
      .sx = w.sectors[i].sx, .sy = w.sectors[i].sy,
      .is_opaque = w.sectors[i].is_opaque
    };
  }
  for (uint32_t i = 0; i < w.entity_count; ++i) {
    const struct rvn_world_entity *entity = &w.entities[i];
    markers[i] = (struct rvn_world_marker){
      .x = entity->x, .y = entity->y, .z = entity->z, .class_id = entity->class_id
    };
  }
  uint32_t sector_count = w.sector_count;
  CHECK(rvn_world_view_prepare(sectors, &sector_count, markers, w.entity_count) == 0);
  CHECK(sector_count == 366);

  struct rvn_scene scene;
  struct rvn_frame fb;
  CHECK(rvn_scene_init(&scene, 640, 480, RVN_SCENE_PATTERN_WORLD) == 0);
  CHECK(rvn_frame_alloc(&fb, scene.width, scene.height) == 0);
  scene.world = (struct rvn_world_view){
    .cam_x = 8703, .cam_y = 22571, .zoom_shift = 6,
    .sector_count = sector_count, .sectors = sectors,
    .marker_count = w.entity_count, .markers = markers
  };
  const uint64_t hash = compose_hash(&scene, &fb);
  CHECK(compose_hash(&scene, &fb) == hash);
  scene.world.sector_count = 0;
  scene.world.sectors = NULL;
  scene.world.marker_count = 0;
  scene.world.markers = NULL;
  CHECK(compose_hash(&scene, &fb) != hash);

  rvn_frame_free(&fb);
  free(sectors);
  free(markers);

  CHECK(rvn_world_load_dir(owner, 2, &w) == RVN_WORLD_OK);
  CHECK(w.level == 2);
  uint32_t light_count = 0, warm_count = 0, blue_count = 0;
  for (uint32_t i = 0; i < w.entity_count; ++i) {
    const struct rvn_world_entity *ent = &w.entities[i];
    if (!ent->has_light)
      continue;
    ++light_count;
    if (ent->light_r >= 200 && ent->light_g >= 80 && ent->light_b == 0)
      ++warm_count;
    if (ent->light_b >= 200)
      ++blue_count;
  }
  CHECK(light_count >= 5);
  CHECK(warm_count > 0 && blue_count > 0);
  check_repeat_load(owner, &w);
  rvn_world_free(&w);
}

int main(int argc, char **argv)
{
  CHECK(rvn_world_hash(NULL) == 0);
  CHECK(rvn_world_full_hash(NULL) == 0);
  CHECK(mkdtemp(tmp_root) != NULL);
  if (atexit(cleanup) != 0) {
    cleanup();
    CHECK(0);
  }
  test_world_load();
  test_light_defs();
  test_scene();

  const char *owner = argc > 1 && argv[1][0] ? argv[1] : getenv("RVN_OWNER_DIR");
  if (owner && owner[0])
    test_owner(owner);
  return EXIT_SUCCESS;
}
