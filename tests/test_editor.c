#define _XOPEN_SOURCE 700
/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "editor/editor.h"
#include "sim/catalog.h"
#include "sim/mp.h"
#include "sim/script.h"
#include "sim/sim.h"
#include "sim/world.h"
#include "vfs/vfs.h"

#include <errno.h>
#include <ftw.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef RVN_TEST_TMP_DIR
#define RVN_TEST_TMP_DIR "/var/tmp/rvn_tmp_editor"
#endif

#define CHECK(cond) do { \
  if (!(cond)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); exit(EXIT_FAILURE); } \
} while (0)

static char tmp_root[] = RVN_TEST_TMP_DIR "/ed-XXXXXX";
static const int32_t moved_x = 2100, moved_y = 3200, moved_z = 7;
static const uint32_t moved_flags = 0x04000100u;

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *info)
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

static void write_file(const char *path, const void *bytes, size_t len)
{
  FILE *file = fopen(path, "wb");
  CHECK(file);
  CHECK(fwrite(bytes, 1, len, file) == len);
  CHECK(fclose(file) == 0);
}

static void test_synthetic_authoring(struct rvn_editor_doc *doc, uint64_t *edited_hash)
{
  uint32_t sec_idx, a, b;
  CHECK(rvn_editor_doc_new_sector(doc, 0, 2, 3, 15, &sec_idx) == RVN_EDITOR_OK);
  const uint64_t base_hash = rvn_editor_doc_hash(doc);
  CHECK(rvn_editor_undo(doc) == RVN_EDITOR_ERR_EMPTY_STACK);
  CHECK(rvn_editor_redo(doc) == RVN_EDITOR_ERR_EMPTY_STACK);
  CHECK(rvn_editor_place_entity(doc, sec_idx, 1, 1, "MarkerA", 0, 0, 3100, 0, NULL) == RVN_EDITOR_ERR_ARG);
  CHECK(rvn_editor_place_entity(doc, sec_idx, 1, 1, "", 0, 2050, 3100, 0, NULL) == RVN_EDITOR_ERR_ARG);
  CHECK(rvn_editor_place_entity(doc, sec_idx, 1, 1, "MarkerA", 0, 2050, 3100, 0, &a) == RVN_EDITOR_OK);
  CHECK(rvn_editor_select(doc, sec_idx, a) == RVN_EDITOR_OK);
  CHECK(rvn_editor_place_entity(doc, sec_idx, 1, 2, "CrateB", 0, 2060, 3110, 0, &b) == RVN_EDITOR_OK);
  CHECK(rvn_editor_move_entity(doc, sec_idx, a, moved_x, moved_y, moved_z) == RVN_EDITOR_OK);
  CHECK(rvn_editor_set_flags(doc, sec_idx, a, moved_flags) == RVN_EDITOR_OK);
  CHECK(rvn_editor_delete_entity(doc, sec_idx, b) == RVN_EDITOR_OK);
  *edited_hash = rvn_editor_doc_hash(doc);
  for (int i = 0; i < 5; ++i)
    CHECK(rvn_editor_undo(doc) == RVN_EDITOR_OK);
  CHECK(doc->sectors[sec_idx].map.record_count == 0);
  CHECK(doc->undo_count == 0 && doc->redo_count == 5 && rvn_editor_doc_hash(doc) == base_hash);
  for (int i = 0; i < 5; ++i)
    CHECK(rvn_editor_redo(doc) == RVN_EDITOR_OK);
  CHECK(doc->undo_count == 5 && doc->redo_count == 0 && rvn_editor_doc_hash(doc) == *edited_hash);
  struct rvn_editor_entity entity;
  CHECK(rvn_editor_get_entity(doc, sec_idx, a, &entity) == RVN_EDITOR_OK);
  CHECK(entity.x == moved_x && entity.y == moved_y && entity.z == moved_z && entity.flags == moved_flags);
  struct rvn_catalog_type type = {.type_id = 1};
  const struct rvn_catalog good_cat = {.type_count = 1, .types = &type};
  const struct rvn_catalog empty_cat = {0};
  CHECK(rvn_editor_validate(doc, &good_cat) == RVN_EDITOR_OK);
  CHECK(rvn_editor_validate(doc, &empty_cat) == RVN_EDITOR_ERR_NOT_FOUND);
}

static int test_readonly_guards(void)
{
  const uint8_t opaque[] = {'M', 'A', 'P', ' ', 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0};
  uint8_t bodies[36] = {1, 'A' ^ 0x80, [18] = 1, 'B' ^ 0x80};
  struct rvn_map_record records[] = {
    {.raw_a = 19, .raw_b = 1, .trailer = 1, .body_len = 18, .has_trailer = 1},
    {.raw_a = 18, .body_off = 18, .body_len = 18}
  };
  const struct rvn_map_sector trailed = {
    .version = 15, .header_size = 16, .header_count = 1, .record_count = 2,
    .records = records, .blob = bodies, .blob_len = sizeof bodies
  };
  char path[sizeof tmp_root + sizeof "/Map/0_0_1.dat"];
  snprintf(path, sizeof path, "%s/Map", tmp_root);
  CHECK(mkdir(path, 0700) == 0);
  snprintf(path, sizeof path, "%s/Map/0_0_0.dat", tmp_root);
  write_file(path, opaque, sizeof opaque);
  uint8_t *bytes;
  size_t len;
  CHECK(rvn_map_write(&trailed, &bytes, &len) == RVN_MAP_OK);
  snprintf(path, sizeof path, "%s/Map/0_0_1.dat", tmp_root);
  write_file(path, bytes, len);
  free(bytes);

  struct rvn_editor_doc doc;
  struct rvn_vfs vfs;
  uint32_t sec_idx;
  rvn_editor_doc_init(&doc);
  rvn_vfs_init(&vfs);
  CHECK(rvn_vfs_mount_dir(&vfs, tmp_root) == RVN_VFS_OK);
  CHECK(rvn_editor_doc_load_sector_vfs(&doc, &vfs, "Map/0_0_0.dat", &sec_idx) == RVN_EDITOR_OK);
  CHECK(doc.sectors[sec_idx].read_only == 1);
  CHECK(rvn_editor_place_entity(&doc, sec_idx, 1, 1, "A", 0, 0, 0, 0, NULL) == RVN_EDITOR_ERR_READONLY);
  const enum rvn_editor_err move = rvn_editor_move_entity(&doc, sec_idx, 0, 1, 2, 3);
  const enum rvn_editor_err flags = rvn_editor_set_flags(&doc, sec_idx, 0, 1);
  const enum rvn_editor_err del = rvn_editor_delete_entity(&doc, sec_idx, 0);
  CHECK(rvn_editor_doc_load_sector_vfs(&doc, &vfs, "Map/0_0_1.dat", &sec_idx) == RVN_EDITOR_OK);
  CHECK(rvn_editor_move_entity(&doc, sec_idx, 0, 1, 1024, 3) == RVN_EDITOR_OK);
  CHECK(rvn_editor_delete_entity(&doc, sec_idx, 0) == RVN_EDITOR_ERR_READONLY);
  CHECK(rvn_editor_delete_entity(&doc, sec_idx, 1) == RVN_EDITOR_ERR_READONLY);
  CHECK(doc.sectors[sec_idx].map.header_count == 1);
  CHECK(rvn_editor_duplicate_entity(&doc, sec_idx, 0, 16, 16, 0, NULL) == RVN_EDITOR_ERR_READONLY);
  CHECK(rvn_editor_duplicate_entity(&doc, sec_idx, 1, 16, 16, 0, NULL) == RVN_EDITOR_ERR_READONLY);
  {
    uint8_t body[58] = {1, 'C' ^ 0x80};
    body[11] = 8;
    memset(body + 18, 0xa5, 40);
    struct rvn_map_record recs[] = {
      {.raw_a = 58, .body_len = 58}, {.raw_a = 4, .body_off = 58, .body_len = 4}
    };
    uint8_t blob[62];
    memcpy(blob, body, sizeof body);
    memset(blob + sizeof body, 0x55, 4);
    const struct rvn_map_sector sector = {.version = 15, .header_size = 16,
      .header_count = 2, .record_count = 2, .records = recs, .blob = blob, .blob_len = sizeof blob};
    CHECK(rvn_map_write(&sector, &bytes, &len) == RVN_MAP_OK);
    snprintf(path, sizeof path, "%s/Map/0_0_2.dat", tmp_root);
    write_file(path, bytes, len);
    free(bytes);
    struct rvn_vfs vfs2;
    rvn_vfs_init(&vfs2);
    CHECK(rvn_vfs_mount_dir(&vfs2, tmp_root) == RVN_VFS_OK);
    CHECK(rvn_editor_doc_load_sector_vfs(&doc, &vfs2, "Map/0_0_2.dat", &sec_idx) == RVN_EDITOR_OK);
    rvn_vfs_destroy(&vfs2);
    CHECK(rvn_editor_delete_entity(&doc, sec_idx, 1) == RVN_EDITOR_ERR_READONLY);
    uint64_t hash = rvn_editor_doc_hash(&doc);
    uint32_t duplicate;
    CHECK(rvn_editor_duplicate_entity(&doc, sec_idx, 0, 16, 16, 0, &duplicate) == RVN_EDITOR_OK);
    const struct rvn_map_sector *map = &doc.sectors[sec_idx].map;
    const struct rvn_map_record *dup = &map->records[duplicate];
    CHECK(dup->body_len == sizeof body && memcmp(map->blob + dup->body_off + 18, body + 18, 40) == 0);
    struct rvn_editor_entity ent;
    CHECK(rvn_editor_get_entity(&doc, sec_idx, duplicate, &ent) == RVN_EDITOR_OK &&
          ent.x == 16 && ent.y == 2064 && ent.z == 0);
    CHECK(memcmp(map->blob + dup->body_off, body, 6) == 0);
    CHECK(rvn_editor_undo(&doc) == RVN_EDITOR_OK && rvn_editor_doc_hash(&doc) == hash);
  }
  rvn_vfs_destroy(&vfs);
  rvn_editor_doc_free(&doc);
  if (move == RVN_EDITOR_ERR_READONLY && flags == RVN_EDITOR_ERR_READONLY && del == RVN_EDITOR_ERR_READONLY)
    return 1;
  fprintf(stderr, "v1 move, set_flags, delete expected READONLY, got %s, %s, %s\n",
          rvn_editor_strerror(move), rvn_editor_strerror(flags), rvn_editor_strerror(del));
  return 0;
}

static void test_save_backup_and_playtest(const struct rvn_editor_doc *doc, uint64_t edited_hash)
{
  CHECK(rvn_editor_validate(doc, NULL) == RVN_EDITOR_OK);
  CHECK(rvn_editor_save_dir(doc, tmp_root) == RVN_EDITOR_OK);
  CHECK(rvn_editor_save_dir(doc, tmp_root) == RVN_EDITOR_OK);
  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
  CHECK(rvn_vfs_mount_dir(&vfs, tmp_root) == RVN_VFS_OK);
  const char *paths[] = {"Map/0_2_3.dat", "Map/0_2_3.dat.bak"};
  struct rvn_map_sector reopened;
  rvn_map_init(&reopened);
  for (size_t i = 0; i < sizeof paths / sizeof paths[0]; ++i) {
    uint8_t *bytes;
    size_t len;
    CHECK(rvn_vfs_read(&vfs, paths[i], RVN_MAP_MAX_BYTES, &bytes, &len) == RVN_VFS_OK);
    CHECK(rvn_map_parse(bytes, len, &reopened) == RVN_MAP_OK);
    CHECK(rvn_map_hash(&reopened) == rvn_map_hash(&doc->sectors[0].map));
    free(bytes);
  }
  rvn_map_free(&reopened);
  rvn_vfs_destroy(&vfs);

  char play_dir[sizeof tmp_root + sizeof "/play"];
  snprintf(play_dir, sizeof play_dir, "%s/play", tmp_root);
  struct rvn_world world;
  struct rvn_sim sim;
  rvn_world_init(&world);
  CHECK(rvn_editor_playtest_snapshot(doc, play_dir, 0, UINT64_C(0x1234), &world, &sim) == RVN_EDITOR_OK);
  CHECK(world.entity_count == 1);
  const struct rvn_world_entity *entity = &world.entities[0];
  CHECK(entity->x == moved_x && entity->y == moved_y && entity->z == moved_z);
  CHECK(strcmp(entity->name, "MarkerA") == 0 && entity->flags == moved_flags);
  for (int i = 0; i < 10; ++i)
    rvn_sim_tick(&sim);
  CHECK(rvn_editor_doc_hash(doc) == edited_hash);
  rvn_world_free(&world);
}

static uint8_t *read_package(const char *path, size_t *len)
{
  FILE *file = fopen(path, "rb");
  CHECK(file);
  CHECK(fseek(file, 0, SEEK_END) == 0);
  const long end = ftell(file);
  CHECK(end > 0 && (uintmax_t)end <= SIZE_MAX);
  *len = (size_t)end;
  uint8_t *bytes = malloc(*len);
  CHECK(bytes);
  CHECK(fseek(file, 0, SEEK_SET) == 0);
  CHECK(fread(bytes, 1, *len, file) == *len);
  CHECK(fclose(file) == 0);
  return bytes;
}

static void test_module_authoring_and_packaging(void)
{
  struct rvn_editor_doc doc, reopened;
  rvn_editor_doc_init(&doc);
  rvn_editor_doc_init(&reopened);
  uint32_t sec_idx, beacon, duplicate;
  CHECK(rvn_editor_doc_new_sector(&doc, 0, 2, 3, 15, &sec_idx) == RVN_EDITOR_OK);
  CHECK(rvn_editor_place_entity(&doc, sec_idx, 1, 1, "Beacon", 0,
                                2050, 3100, 0, &beacon) == RVN_EDITOR_OK);
  const uint64_t original_hash = rvn_editor_doc_hash(&doc);
  CHECK(rvn_editor_duplicate_entity(&doc, sec_idx, beacon, 24, 32, 4,
                                    &duplicate) == RVN_EDITOR_OK);
  const uint64_t duplicate_hash = rvn_editor_doc_hash(&doc);
  CHECK(duplicate_hash != original_hash);
  CHECK(rvn_editor_undo(&doc) == RVN_EDITOR_OK);
  CHECK(rvn_editor_doc_hash(&doc) == original_hash);
  CHECK(rvn_editor_redo(&doc) == RVN_EDITOR_OK);
  CHECK(rvn_editor_doc_hash(&doc) == duplicate_hash);
  struct rvn_editor_entity entity;
  CHECK(rvn_editor_get_entity(&doc, sec_idx, duplicate, &entity) == RVN_EDITOR_OK);
  CHECK(entity.x == 2074 && entity.y == 3132 && entity.z == 4);

  struct rvn_mp_module module;
  rvn_mp_module_init(&module);
  strcpy(module.dir_name, "TestMod");
  strcpy(module.display_name, "Test Mod");
  strcpy(module.desc, "Line1\nLine2");
  module.flags = RVN_MP_MOD_SINGLEPLAYER | RVN_MP_MOD_MULTIPLAYER;
  module.defaults.session_flags = RVN_MP_SESOPT_EDITSTATS;
  module.defaults.viewing = RVN_MP_VIEW_ALL;
  module.defaults.pking = RVN_MP_PK_SELECTABLE;
  module.defaults.access = RVN_MP_ACCESS_OPEN;
  module.defaults.res_penalty = RVN_MP_RES_ATPARTY;
  module.defaults.exp_penalty_pct = 25;
  module.defaults.admit_new = 0;
  module.startpos_count = 1;
  module.startpos[0] = (struct rvn_mp_startpos){
    .name = "S0", .level = 0, .point_count = 1, .points = {{2050, 3100, 0}}
  };
  CHECK(rvn_editor_set_module(&doc, &module) == RVN_EDITOR_OK);
  const struct rvn_catalog_area area = {
    .name = "Arena", .level = 0, .has_rect = 1, .script = "arena.s",
    .rect_x1 = 2000, .rect_y1 = 3000, .rect_x2 = 2300, .rect_y2 = 3300,
    .amb_light = 160, .amb_r = 220, .amb_g = 210, .amb_b = 190,
    .night_amb_light = 64, .night_amb_r = 60, .night_amb_g = 70, .night_amb_b = 110
  };
  CHECK(rvn_editor_set_area(&doc, &area) == RVN_EDITOR_OK);
  const struct rvn_catalog_exit gate = {
    .name = "Gate", .x = 2150, .y = 3150, .z = 0, .level = 0, .map_index = 1,
    .ambient = 140, .amb_r = 100, .amb_g = 180, .amb_b = 255
  };
  CHECK(rvn_editor_set_exit(&doc, &gate) == RVN_EDITOR_OK);
  const struct rvn_catalog_location spawn = {
    .name = "SpawnA", .x = 2050, .y = 3100, .z = 0, .level = 0
  };
  CHECK(rvn_editor_set_location(&doc, &spawn) == RVN_EDITOR_OK);
  const char script[] = "OBJECT \"Arena\" BEGIN\n"
                        "  CUBE \"Hero\" 2000, 3000, -32, 2200, 3300, 32 BEGIN\n"
                        "    Say \"TriggerOk\"\n"
                        "  END\n"
                        "END\n";
  CHECK(rvn_editor_set_script(&doc, "arena.s", script, sizeof script - 1) == RVN_EDITOR_OK);

  const char bad_script[] = "OBJECT \"Bad\" BEGIN\n";
  CHECK(rvn_editor_set_script(&doc, "bad.s", bad_script, sizeof bad_script - 1) ==
        RVN_EDITOR_ERR_FORMAT);
  const char *const unsafe_names[] = {"../evil.s", "sub/a.s", "bad.txt", ".dot.s"};
  for (size_t i = 0; i < sizeof unsafe_names / sizeof unsafe_names[0]; ++i)
    CHECK(rvn_editor_set_script(&doc, unsafe_names[i], script, sizeof script - 1) ==
          RVN_EDITOR_ERR_ARG);
  struct rvn_catalog_area invalid_area = area;
  invalid_area.rect_x1 = 2400;
  CHECK(rvn_editor_set_area(&doc, &invalid_area) == RVN_EDITOR_ERR_ARG);
  strcpy(module.display_name, "bad\"quote");
  CHECK(rvn_editor_set_module(&doc, &module) == RVN_EDITOR_ERR_ARG);

  char guard_base[sizeof tmp_root + sizeof "/guard_base"];
  char imagery[sizeof guard_base + sizeof "/imagery.rvi"];
  snprintf(guard_base, sizeof guard_base, "%s/guard_base", tmp_root);
  CHECK(mkdir(guard_base, 0700) == 0);
  snprintf(imagery, sizeof imagery, "%s/imagery.rvi", guard_base);
  write_file(imagery, "guard", sizeof "guard" - 1);
  CHECK(rvn_editor_save_dir(&doc, guard_base) == RVN_EDITOR_ERR_READONLY);

  char mod_dir[sizeof tmp_root + sizeof "/mod"];
  snprintf(mod_dir, sizeof mod_dir, "%s/mod", tmp_root);
  CHECK(rvn_editor_save_dir(&doc, mod_dir) == RVN_EDITOR_OK);
  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
  CHECK(rvn_vfs_mount_dir(&vfs, mod_dir) == RVN_VFS_OK);
  CHECK(rvn_editor_doc_load_vfs(&reopened, &vfs) == RVN_EDITOR_OK);
  const uint64_t content_hash = rvn_editor_doc_content_hash(&doc);
  CHECK(rvn_editor_doc_content_hash(&reopened) == content_hash);
  rvn_vfs_destroy(&vfs);

  char pkg1[sizeof tmp_root + sizeof "/pkg1.rvm"];
  char pkg2[sizeof tmp_root + sizeof "/pkg2.rvm"];
  snprintf(pkg1, sizeof pkg1, "%s/pkg1.rvm", tmp_root);
  snprintf(pkg2, sizeof pkg2, "%s/pkg2.rvm", tmp_root);
  CHECK(rvn_editor_package_rvm(&doc, pkg1) == RVN_EDITOR_OK);
  CHECK(rvn_editor_package_rvm(&doc, pkg2) == RVN_EDITOR_OK);
  size_t len1, len2;
  uint8_t *b1 = read_package(pkg1, &len1);
  uint8_t *b2 = read_package(pkg2, &len2);
  CHECK(len1 == len2 && memcmp(b1, b2, len1) == 0);
  free(b2);
  free(b1);

  struct rvn_vfs zvfs;
  struct rvn_mp_module mp_mod;
  struct rvn_catalog mcat;
  struct rvn_world world;
  struct rvn_script_bank sbank;
  rvn_vfs_init(&zvfs);
  rvn_catalog_init(&mcat);
  rvn_world_init(&world);
  rvn_script_bank_init(&sbank);
  CHECK(rvn_vfs_mount_zip(&zvfs, pkg1) == RVN_VFS_OK);
  CHECK(rvn_editor_doc_load_vfs(&reopened, &zvfs) == RVN_EDITOR_OK);
  CHECK(rvn_editor_doc_content_hash(&reopened) == content_hash);
  CHECK(rvn_mp_module_load_vfs(&zvfs, "module.def", &mp_mod) == 0 &&
        mp_mod.defaults.admit_new == 0);
  CHECK(rvn_catalog_load_module_vfs(&zvfs, &mcat) == RVN_CATALOG_OK);
  CHECK(mcat.area_count == 1 && mcat.exit_count == 1 && mcat.location_count == 1);
  CHECK(rvn_world_load_vfs(&zvfs, 0, &world) == RVN_WORLD_OK && world.entity_count == 2);
  CHECK(rvn_script_bank_load_vfs_prefix(&sbank, &zvfs, "") == RVN_SCRIPT_OK);
  rvn_script_bank_free(&sbank);
  rvn_world_free(&world);
  rvn_catalog_free(&mcat);
  rvn_editor_doc_free(&reopened);
  rvn_vfs_destroy(&zvfs);

  char play2_dir[sizeof tmp_root + sizeof "/play2"];
  snprintf(play2_dir, sizeof play2_dir, "%s/play2", tmp_root);
  struct rvn_sim sim;
  const uint64_t before_playtest = rvn_editor_doc_hash(&doc);
  CHECK(rvn_editor_playtest_full(&doc, play2_dir, 0, UINT64_C(0x5678),
                                 &world, &mcat, &sbank, &sim) == RVN_EDITOR_OK);
  CHECK(world.entity_count == 2);
  const struct rvn_catalog_area *loaded_area = rvn_catalog_find_area(&mcat, 0, 2100, 3150);
  CHECK(loaded_area && strcmp(loaded_area->name, area.name) == 0);
  CHECK(loaded_area->has_rect == area.has_rect &&
        loaded_area->rect_x1 == area.rect_x1 && loaded_area->rect_y1 == area.rect_y1 &&
        loaded_area->rect_x2 == area.rect_x2 && loaded_area->rect_y2 == area.rect_y2);
  CHECK(loaded_area->amb_light == area.amb_light && loaded_area->amb_r == area.amb_r &&
        loaded_area->amb_g == area.amb_g && loaded_area->amb_b == area.amb_b);
  CHECK(loaded_area->night_amb_light == area.night_amb_light &&
        loaded_area->night_amb_r == area.night_amb_r &&
        loaded_area->night_amb_g == area.night_amb_g &&
        loaded_area->night_amb_b == area.night_amb_b);
  const struct rvn_catalog_exit *loaded_gate = rvn_catalog_find_exit(&mcat, gate.name);
  CHECK(loaded_gate && loaded_gate->x == gate.x && loaded_gate->y == gate.y &&
        loaded_gate->z == gate.z && loaded_gate->level == gate.level &&
        loaded_gate->map_index == gate.map_index);

  const struct rvn_script_trigger *trigger =
      rvn_script_bank_find_cube(&sbank, "Hero", 2100, 3150, 0, 0, NULL);
  CHECK(trigger);
  struct rvn_script_vm vm;
  rvn_script_vm_init(&vm, &sbank);
  CHECK(rvn_script_vm_start(&vm, trigger) == RVN_SCRIPT_OK);
  CHECK(rvn_script_vm_step(&vm, NULL) == RVN_SCRIPT_OK);
  int said_trigger_ok = 0;
  for (uint32_t i = 0; i < vm.event_count; ++i) {
    if (vm.events[i].kind == RVN_SCRIPT_EV_SAY && strcmp(vm.events[i].text, "TriggerOk") == 0)
      said_trigger_ok = 1;
  }
  CHECK(said_trigger_ok);
  CHECK(rvn_editor_doc_hash(&doc) == before_playtest);
  rvn_script_vm_free(&vm);
  rvn_script_bank_free(&sbank);
  rvn_catalog_free(&mcat);
  rvn_world_free(&world);
  rvn_editor_doc_free(&doc);
}

static void test_owner(const char *owner)
{
  char archive[PATH_MAX];
  int n = snprintf(archive, sizeof archive, "%s/Modules/Ahkuilon.rvm", owner);
  CHECK(n >= 0 && (size_t)n < sizeof archive);
  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
  CHECK(rvn_vfs_mount_zip(&vfs, archive) == RVN_VFS_OK);
  struct rvn_catalog cat;
  rvn_catalog_init(&cat);
  CHECK(rvn_catalog_load_dir(owner, &cat) == RVN_CATALOG_OK);
  CHECK(cat.type_count > 0);

  struct rvn_vfs_entry_info *entries;
  size_t cnt;
  CHECK(rvn_vfs_list(&vfs, "Map", &entries, &cnt) == RVN_VFS_OK);
  struct rvn_editor_doc doc;
  rvn_editor_doc_init(&doc);
  uint32_t sec_idx;
  char path[RVN_VFS_MAX_PATH + 1];
  int have_path = 0;
  for (size_t i = 0; i < cnt && !have_path; ++i) {
    const char *candidate = entries[i].path;
    const char *slash = strchr(candidate, '/');
    int32_t lv, sx, sy;
    if (!slash || strchr(slash + 1, '/') ||
        rvn_map_parse_coord(candidate, &lv, &sx, &sy) != RVN_MAP_OK || lv != 0)
      continue;
    if (rvn_editor_doc_load_sector_vfs(&doc, &vfs, candidate, &sec_idx) != RVN_EDITOR_OK)
      continue;
    const struct rvn_editor_sector *sec = &doc.sectors[sec_idx];
    for (uint32_t r = 0; !sec->read_only && r < sec->map.record_count; ++r) {
      struct rvn_editor_entity ent;
      CHECK(rvn_editor_get_entity(&doc, sec_idx, r, &ent) == RVN_EDITOR_OK);
      if (ent.editable == 1) {
        snprintf(path, sizeof path, "%s", candidate);
        have_path = 1;
        break;
      }
    }
    if (!have_path)
      rvn_editor_doc_free(&doc);
  }
  free(entries);
  CHECK(have_path);
  const struct rvn_editor_sector *sec = &doc.sectors[sec_idx];

  uint8_t *orig_bytes, *written;
  size_t orig_len, written_len;
  CHECK(rvn_vfs_read(&vfs, path, RVN_MAP_MAX_BYTES, &orig_bytes, &orig_len) == RVN_VFS_OK);
  CHECK(rvn_map_write(&sec->map, &written, &written_len) == RVN_MAP_OK);
  CHECK(written_len == orig_len && memcmp(written, orig_bytes, orig_len) == 0);
  free(written);
  free(orig_bytes);
  rvn_vfs_destroy(&vfs);

  const uint64_t orig_map_hash = rvn_map_hash(&sec->map);
  const int32_t size = RVN_WORLD_SECTOR_SIZE;
  CHECK(sec->sx <= (INT32_MAX - size / 2 - 8) / size &&
        sec->sy <= (INT32_MAX - size / 2 - 8) / size);
  const int32_t x = sec->sx * size + size / 2;
  const int32_t y = sec->sy * size + size / 2;
  uint32_t record_idx;
  CHECK(rvn_editor_place_entity(&doc, sec_idx, 1, cat.types[0].type_id,
                                "EdTestObj", 0, x, y, 0, &record_idx) == RVN_EDITOR_OK);
  CHECK(rvn_editor_move_entity(&doc, sec_idx, record_idx, x + 8, y + 8, 4) == RVN_EDITOR_OK);
  CHECK(rvn_editor_validate(&doc, NULL) == RVN_EDITOR_OK);

  char owner_dir[sizeof tmp_root + sizeof "/owner"];
  snprintf(owner_dir, sizeof owner_dir, "%s/owner", tmp_root);
  CHECK(rvn_editor_save_dir(&doc, owner_dir) == RVN_EDITOR_OK);
  rvn_vfs_init(&vfs);
  CHECK(rvn_vfs_mount_dir(&vfs, owner_dir) == RVN_VFS_OK);
  char saved_path[RVN_VFS_MAX_PATH + 1];
  n = snprintf(saved_path, sizeof saved_path, "Map/%ld_%ld_%ld.dat",
               (long)sec->level, (long)sec->sx, (long)sec->sy);
  CHECK(n >= 0 && (size_t)n < sizeof saved_path);
  uint8_t *saved_bytes;
  size_t saved_len;
  CHECK(rvn_vfs_read(&vfs, saved_path, RVN_MAP_MAX_BYTES, &saved_bytes, &saved_len) == RVN_VFS_OK);
  struct rvn_map_sector reopened;
  rvn_map_init(&reopened);
  CHECK(rvn_map_parse(saved_bytes, saved_len, &reopened) == RVN_MAP_OK);
  CHECK(rvn_map_hash(&reopened) == rvn_map_hash(&sec->map));
  free(saved_bytes);
  rvn_map_free(&reopened);
  rvn_vfs_destroy(&vfs);

  struct rvn_mp_module module;
  rvn_mp_module_init(&module);
  strcpy(module.dir_name, "OwnerTestMod");
  strcpy(module.display_name, "OwnerTestMod");
  module.flags = RVN_MP_MOD_SINGLEPLAYER;
  module.startpos_count = 1;
  module.startpos[0] = (struct rvn_mp_startpos){
    .name = "S0", .level = sec->level, .point_count = 1, .points = {{x, y, 0}}
  };
  CHECK(rvn_editor_set_module(&doc, &module) == RVN_EDITOR_OK);
  const struct rvn_catalog_area area = {
    .name = "OwnerArea", .script = "owner.s", .level = sec->level, .amb_light = 128
  };
  CHECK(rvn_editor_set_area(&doc, &area) == RVN_EDITOR_OK);
  const struct rvn_catalog_exit gate = {
    .name = "OwnerGate", .x = x + 8, .y = y + 8, .z = 4, .level = sec->level,
    .map_index = 1, .ambient = 128
  };
  CHECK(rvn_editor_set_exit(&doc, &gate) == RVN_EDITOR_OK);
  const struct rvn_catalog_location spawn = {
    .name = "OwnerSpawn", .x = x, .y = y, .level = sec->level
  };
  CHECK(rvn_editor_set_location(&doc, &spawn) == RVN_EDITOR_OK);
  const char script[] = "OBJECT \"OwnerArea\" BEGIN\n"
                        "  DIALOG \"OwnerGate\" BEGIN\n"
                        "    Say \"OwnerTest\"\n"
                        "  END\n"
                        "END\n";
  CHECK(rvn_editor_set_script(&doc, "owner.s", script, sizeof script - 1) == RVN_EDITOR_OK);
  char package[sizeof tmp_root + sizeof "/owner_mod.rvm"];
  snprintf(package, sizeof package, "%s/owner_mod.rvm", tmp_root);
  CHECK(rvn_editor_package_rvm(&doc, package) == RVN_EDITOR_OK);
  struct rvn_vfs zvfs;
  struct rvn_editor_doc reopened_doc;
  rvn_vfs_init(&zvfs);
  rvn_editor_doc_init(&reopened_doc);
  CHECK(rvn_vfs_mount_zip(&zvfs, package) == RVN_VFS_OK);
  CHECK(rvn_editor_doc_load_vfs(&reopened_doc, &zvfs) == RVN_EDITOR_OK);
  CHECK(rvn_editor_doc_content_hash(&reopened_doc) == rvn_editor_doc_content_hash(&doc));
  rvn_editor_doc_free(&reopened_doc);
  rvn_vfs_destroy(&zvfs);

  CHECK(rvn_editor_undo(&doc) == RVN_EDITOR_OK);
  CHECK(rvn_editor_undo(&doc) == RVN_EDITOR_OK);
  CHECK(rvn_map_hash(&sec->map) == orig_map_hash && sec->dirty == 0);
  rvn_editor_doc_free(&doc);
  rvn_catalog_free(&cat);
}

int main(int argc, char **argv)
{
  CHECK(mkdir(RVN_TEST_TMP_DIR, 0700) == 0 || errno == EEXIST);
  CHECK(mkdtemp(tmp_root));
  CHECK(atexit(cleanup) == 0);
  struct rvn_editor_doc doc;
  rvn_editor_doc_init(&doc);
  uint64_t edited_hash;
  test_synthetic_authoring(&doc, &edited_hash);
  const int readonly_ok = test_readonly_guards();
  test_save_backup_and_playtest(&doc, edited_hash);
  test_module_authoring_and_packaging();
  rvn_editor_doc_free(&doc);
  const char *owner = argc > 1 && argv[1][0] ? argv[1] : getenv("RVN_OWNER_DIR");
  if (owner && *owner)
    test_owner(owner);
  return readonly_ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
