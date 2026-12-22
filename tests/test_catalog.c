#define _XOPEN_SOURCE 700
/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/catalog.h"
#include "sim/world.h"
#include "vfs/vfs.h"

#include <errno.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef RVN_TEST_TMP_DIR
#define RVN_TEST_TMP_DIR "/var/tmp/rvn_tmp_catalog"
#endif

#define CHECK(cond) do { \
  if (!(cond)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(EXIT_FAILURE); \
  } \
} while (0)

#define CLASS_BEGIN "CLASS Tile\nBEGIN\nTYPES\nBEGIN\n"
#define CLASS_END "END\nEND\n"
#define TILE_ROW "Tile \"Tile\\For\\tile.i2d\" 0x00100002\n"
#define TORCH_ROW "Torch \"Imagery/Misc/torch.i2d\" 0x00090001\n"

static const char class_def[] =
    CLASS_BEGIN TILE_ROW TORCH_ROW "Marker \"Tile\\marker.i2d\" 0099\n" CLASS_END;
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

static void write_file(const char *relative, const char *contents)
{
  char path[4096];
  make_path(path, sizeof path, relative);
  FILE *file = fopen(path, "wb");
  CHECK(file != NULL);
  CHECK(fputs(contents, file) >= 0);
  CHECK(fclose(file) == 0);
}

static void write_empty_zip(const char *relative)
{
  static const unsigned char empty_zip[22] = {'P', 'K', 0x05, 0x06};
  char path[4096];
  make_path(path, sizeof path, relative);
  FILE *zip = fopen(path, "wb");
  CHECK(zip != NULL);
  CHECK(fwrite(empty_zip, 1, sizeof empty_zip, zip) == sizeof empty_zip);
  CHECK(fclose(zip) == 0);
}

static void check_location(const struct rvn_catalog *cat, const char *name,
                           int32_t x, int32_t y, int32_t z, int32_t level)
{
  const struct rvn_catalog_location *loc = rvn_catalog_find_location(cat, name);
  CHECK(loc != NULL);
  CHECK(loc->x == x && loc->y == y && loc->z == z && loc->level == level);
}

static void check_preserved(const struct rvn_catalog *cat,
                            const struct rvn_catalog *before, uint64_t hash)
{
  CHECK(cat->types == before->types && cat->type_count == before->type_count);
  CHECK(cat->locations == before->locations &&
        cat->location_count == before->location_count);
  CHECK(cat->areas == before->areas && cat->area_count == before->area_count);
  CHECK(cat->exits == before->exits && cat->exit_count == before->exit_count);
  CHECK(rvn_catalog_hash(cat) == hash);
}

static void test_errors(const char *flat, struct rvn_catalog *cat)
{
  struct rvn_catalog before = *cat;
  uint64_t hash = rvn_catalog_hash(cat);
  const char *invalid_classes[] = {
    "",
    "CLASS Tile\nBEGIN\nEND\n",
    CLASS_BEGIN TILE_ROW CLASS_END "cLaSs Bare\n",
    CLASS_BEGIN TILE_ROW "END\ntYpEs\nEND\n",
    CLASS_BEGIN TILE_ROW "Other \"other.i2d\" 0x00100002\n" CLASS_END,
    CLASS_BEGIN "Tile \"tile.i2d\" invalid\n" CLASS_END,
    CLASS_BEGIN "Tile \"tile.i2d\" 0xGG\n" CLASS_END,
    CLASS_BEGIN "Tile \"../evil.i2d\" 0x00100002\n" CLASS_END,
    CLASS_BEGIN "Tile \".\" 0x00100002\n" CLASS_END,
    CLASS_BEGIN "Tile \"Imagery/.\" 0x00100002\n" CLASS_END,
    CLASS_BEGIN "Tile \"Tile/a.i2d/\" 0x00100002\n" CLASS_END,
    CLASS_BEGIN "Tile \"Tile//a.i2d\" 0x00100002\n" CLASS_END,
    "CLASS\nBEGIN\nTYPES\nBEGIN\n" TILE_ROW CLASS_END,
    "\"CLASS\" Tile\nBEGIN\nTYPES\nBEGIN\n" TILE_ROW CLASS_END,
    CLASS_BEGIN TILE_ROW CLASS_END
      "\"CLASS\" Extra\nBEGIN\nTYPES\nBEGIN\n\"Other\" \"Tile\\b.i2d\" 0x00100003\nEND\nEND\n",
    CLASS_BEGIN TILE_ROW
      "END\n\"TYPES\"\nBEGIN\n\"Other\" \"Tile\\b.i2d\" 0x00100003\nEND\nEND\n",
    CLASS_BEGIN TILE_ROW "\"Trunc\" \"Tile\\a.i2d\"\n" CLASS_END,
    "CLASS Tile extra\nBEGIN\nTYPES\nBEGIN\n" TILE_ROW CLASS_END,
    "CLASS Tile\nBEGIN\nTYPES extra\nBEGIN\n" TILE_ROW CLASS_END
  };
  for (size_t i = 0; i < sizeof invalid_classes / sizeof invalid_classes[0]; ++i) {
    write_file("flat/class.def", invalid_classes[i]);
    CHECK(rvn_catalog_load_dir(flat, cat) == RVN_CATALOG_ERR_FORMAT);
    check_preserved(cat, &before, hash);
  }

  write_file("flat/class.def", class_def);
  const char *invalid_areas[] = {
    "AREA \"Bare\"\n",
    "AREA\nBEGIN\nLEVEL 0\nEND\n",
    "\"AREA\" \"Quoted\"\nBEGIN\nLEVEL 0\nEND\n",
    "AREA \"BadProp\"\nBEGIN\n\"RECT\" 1, 2, 3, 4\nEND\n",
    "AREA \"Bad\"\nBEGIN\nRECT\nBEGIN\n100\nEND\nEND\n",
    "AREA \"QuotedBlock\"\nBEGIN\n\"RECT\"\nBEGIN\n100\nEND\nEND\n",
    "AREA \"Bad\"\nBEGIN\nRECT , 1, 2, 3, 4\nEND\n",
    "AREA \"Bad\"\nBEGIN\nRECT 1 2, 3, 4\nEND\n",
    "AREA \"Bad\"\nBEGIN\nRECT 1, , 2, 3, 4\nEND\n",
    "AREA \"Bad\"\nBEGIN\nRECT 1, 2, 3, 4,\nEND\n",
    "AREA \"Bad\"\nBEGIN\nAMBCOLOR 10, , 20, 30\nEND\n",
    "AREA \"Bad\"\nBEGIN\nAMBCOLOR 10 20, 30\nEND\n",
    "AREA \"Bad\"\nBEGIN\nAMBCOLOR 10, 20, 30,\nEND\n",
    "AREA \"Bad\"\nBEGIN\nBGEFFECT\nEND\n",
    "AREA \"Bad\"\nBEGIN\nBGEFFECT labback extra\nEND\n",
    "AREA \"Bad\"\nBEGIN\nBGEFFECT \"01234567890123456789012345678901\"\nEND\n",
    "AREA \"Main Level\" extra\nBEGIN\nLEVEL 0\nEND\n"
  };
  for (size_t i = 0; i < sizeof invalid_areas / sizeof invalid_areas[0]; ++i) {
    write_file("flat/area.def", invalid_areas[i]);
    CHECK(rvn_catalog_load_dir(flat, cat) == RVN_CATALOG_ERR_FORMAT);
    check_preserved(cat, &before, hash);
  }

  char path[4096];
  make_path(path, sizeof path, "flat/area.def");
  CHECK(unlink(path) == 0);

  const char *invalid_exits[] = {
    "Gate\nBEGIN\nEND\n",
    "Gate (1, 2, 3) LEVEL 0 MAPINDEX 0 AMBIENT 1 (2, 3, 4) extra\n",
    "Gate (1, 2, 3) \"LEVEL\" 0 MAPINDEX 0 AMBIENT 1 (2, 3, 4)\n",
    "Gate (1, 2, 3) LEVEL -1 MAPINDEX 0 AMBIENT 1 (2, 3, 4)\n",
    "Gate (1, 2, 3) LEVEL 0 MAPINDEX 4294967296 AMBIENT 1 (2, 3, 4)\n",
    "Gate (1, 2, 3) LEVEL 0 MAPINDEX -1 AMBIENT 1 (2, 3, 4)\n",
    "Gate (1, 2, 3) LEVEL 0 MAPINDEX 0 AMBIENT -1 (2, 3, 4)\n",
    "Gate (1, 2, 3) LEVEL 0 MAPINDEX 0 AMBIENT 1 (2, 256, 4)\n",
    "Gate (1, 2, 3) LEVEL 0 MAPINDEX 0 AMBIENT 1 (2, 3, blue)\n",
    "Gate (1, 2, 3) LEVEL 0 MAPINDEX 0 AMBIENT 1 (2, 3, 4,\n"
  };
  for (size_t i = 0; i < sizeof invalid_exits / sizeof invalid_exits[0]; ++i) {
    write_file("flat/exit.def", invalid_exits[i]);
    CHECK(rvn_catalog_load_dir(flat, cat) == RVN_CATALOG_ERR_FORMAT);
    check_preserved(cat, &before, hash);
  }
  make_path(path, sizeof path, "flat/exit.def");
  FILE *exits = fopen(path, "wb");
  CHECK(exits != NULL);
  for (uint32_t i = 0; i <= RVN_CATALOG_MAX_EXITS; ++i)
    CHECK(fputs("Gate (1, 2, 3) LEVEL 0 MAPINDEX 0 AMBIENT 1 (2, 3, 4)\n", exits) >= 0);
  CHECK(fclose(exits) == 0);
  CHECK(rvn_catalog_load_dir(flat, cat) == RVN_CATALOG_ERR_LIMIT);
  check_preserved(cat, &before, hash);
  CHECK(unlink(path) == 0);

  write_file("flat/location.def", "Town (6300, 21500, 96) \"level\" 0\n");
  CHECK(rvn_catalog_load_dir(flat, cat) == RVN_CATALOG_ERR_FORMAT);
  check_preserved(cat, &before, hash);
  write_file("flat/location.def", "Town (6300, bad, 96) level 0\n");
  CHECK(rvn_catalog_load_dir(flat, cat) == RVN_CATALOG_ERR_FORMAT);
  check_preserved(cat, &before, hash);
  write_file("flat/location.def", "Town\nBEGIN\n(6300, 21500, 96)\nEND\n");
  CHECK(rvn_catalog_load_dir(flat, cat) == RVN_CATALOG_ERR_FORMAT);
  check_preserved(cat, &before, hash);

  make_path(path, sizeof path, "flat/class.def");
  CHECK(unlink(path) == 0);
  CHECK(rvn_catalog_load_dir(flat, cat) == RVN_CATALOG_ERR_NOT_FOUND);
  check_preserved(cat, &before, hash);

  char sym[4096];
  make_path(sym, sizeof sym, "sym");
  CHECK(mkdir(sym, 0700) == 0);
  write_file("sym/class.def", class_def);
  write_file("outside.rvi", "outside archive");
  make_path(path, sizeof path, "sym/imagery.rvi");
  CHECK(symlink("../outside.rvi", path) == 0);
  CHECK(rvn_catalog_load_dir(sym, cat) == RVN_CATALOG_ERR_IO);
  check_preserved(cat, &before, hash);

  CHECK(unlink(path) == 0);
  write_file("sym/location.def", "Town (6300, 21500, 96)\n");
  write_file("sym/area.def", "AREA \"Loose\"\nBEGIN\nLEVEL 0\nEND\n");
  make_path(path, sizeof path, "outside");
  CHECK(mkdir(path, 0700) == 0);
  make_path(path, sizeof path, "sym/Modules");
  CHECK(symlink("../outside", path) == 0);
  CHECK(rvn_catalog_load_dir(sym, cat) != RVN_CATALOG_OK);
  check_preserved(cat, &before, hash);

  CHECK(rvn_catalog_load_dir(NULL, cat) == RVN_CATALOG_ERR_ARG);
  check_preserved(cat, &before, hash);
  CHECK(rvn_catalog_load_dir("", cat) == RVN_CATALOG_ERR_ARG);
  check_preserved(cat, &before, hash);
  CHECK(rvn_catalog_load_dir(flat, NULL) == RVN_CATALOG_ERR_ARG);
  CHECK(rvn_catalog_load_vfs(NULL, NULL, cat) == RVN_CATALOG_ERR_ARG);
  check_preserved(cat, &before, hash);

  char zip_fallback[4096];
  make_path(zip_fallback, sizeof zip_fallback, "zip_fallback");
  CHECK(mkdir(zip_fallback, 0700) == 0);
  write_empty_zip("zip_fallback/imagery.rvi");

  struct rvn_catalog fallback;
  rvn_catalog_init(&fallback);
  write_file("zip_fallback/class.def", class_def);
  CHECK(rvn_catalog_load_dir(zip_fallback, &fallback) == RVN_CATALOG_OK);
  CHECK(fallback.type_count == 3);
  make_path(path, sizeof path, "zip_fallback/class.def");
  CHECK(unlink(path) == 0);
  CHECK(rvn_catalog_load_dir(zip_fallback, cat) == RVN_CATALOG_ERR_NOT_FOUND);
  check_preserved(cat, &before, hash);
  rvn_catalog_free(&fallback);
}

static void test_synthetic(void)
{
  char flat[4096];
  make_path(flat, sizeof flat, "flat");
  CHECK(mkdir(flat, 0700) == 0);
  write_file("flat/class.def", class_def);
  write_file("flat/location.def",
             "Town (6300, 21500, 96) level 0\n"
             "Crypt (-10, 20, -5)\n"
             "Keep (100, 200, 300) level 2\n");
  write_file("flat/area.def",
             "AREA \"Main Level\"\nBEGIN\n"
             "LEVEL 0\nAMBLIGHT 30\nAMBCOLOR 10, 20, 30\nEND\n"
             "Area \"Square\"\nBEGIN\n"
             "RECT 100, 200, 300, 400\nLEVEL 0\n"
             "NIGHTAMBLIGHT 12\nNIGHTAMBCOLOR 1, 2, 3\n"
             "SCRIPT \"square.s\"\nbGeFfEcT \"labback\"\nCDPLAYLIST TRACKS 1 2\nEND\n");
  write_file("flat/exit.def",
             "Gate (-10, 20, -5) lEvEl 2 mApInDeX 0x89abcdef aMbIeNt 255 (0, 20, 30)\n"
             "\"Side Door\" (1, 2, 3) LEVEL 0 MAPINDEX 4294967295 AMBIENT 0 (10, 20, 255)\n"
             "GATE (0, 0, 0) LEVEL 0 MAPINDEX 0 AMBIENT 0 (0, 0, 0)\n");

  struct rvn_catalog cat, cat2;
  rvn_catalog_init(&cat);
  rvn_catalog_init(&cat2);
  CHECK(rvn_catalog_load_dir(flat, &cat) == RVN_CATALOG_OK);
  CHECK(cat.type_count == 3 && cat.location_count == 3 && cat.area_count == 2);
  CHECK(cat.types[0].type_id == 99u);
  CHECK(cat.types[1].type_id == 0x00090001u);
  CHECK(cat.types[2].type_id == 0x00100002u);
  CHECK(rvn_catalog_find_type(&cat, 99u) == &cat.types[0]);
  CHECK(rvn_catalog_find_type(&cat, 0x00090001u) == &cat.types[1]);
  CHECK(rvn_catalog_find_type(&cat, 0x00100002u) == &cat.types[2]);
  CHECK(rvn_catalog_find_type(&cat, 0) == NULL);
  CHECK(strcmp(cat.types[1].imagery, "Imagery/Misc/torch.i2d") == 0);
  CHECK(strcmp(cat.types[2].imagery, "Imagery/Tile/For/tile.i2d") == 0);
  check_location(&cat, "town", 6300, 21500, 96, 0);
  check_location(&cat, "Crypt", -10, 20, -5, 0);
  check_location(&cat, "Keep", 100, 200, 300, 2);

  CHECK(cat.exit_count == 3);
  const struct rvn_catalog_exit *portal = rvn_catalog_find_exit(&cat, "gAtE");
  CHECK(portal && portal == &cat.exits[0] && strcmp(portal->name, "Gate") == 0);
  CHECK(portal->x == -10 && portal->y == 20 && portal->z == -5 && portal->level == 2);
  CHECK(portal->map_index == 0x89abcdefu && portal->ambient == 255);
  CHECK(portal->amb_r == 0 && portal->amb_g == 20 && portal->amb_b == 30);
  portal = rvn_catalog_find_exit(&cat, "side door");
  CHECK(portal && portal->map_index == UINT32_MAX && portal->amb_b == 255);
  CHECK(rvn_catalog_find_exit(&cat, "Missing") == NULL);
  CHECK(rvn_catalog_find_exit(&cat, NULL) == NULL);
  CHECK(rvn_catalog_find_exit(NULL, "Gate") == NULL);
  CHECK(rvn_catalog_hash(NULL) == 0);

  const struct rvn_catalog_area *area = rvn_catalog_find_area(&cat, 0, 250, 250);
  CHECK(area && strcmp(area->name, "Square") == 0 && area->has_rect == 1);
  CHECK(area->rect_x1 == 100 && area->rect_y1 == 200 &&
        area->rect_x2 == 300 && area->rect_y2 == 400);
  CHECK(area->night_amb_light == 12 && area->night_amb_r == 1 &&
        area->night_amb_g == 2 && area->night_amb_b == 3);
  CHECK(strcmp(area->script, "square.s") == 0);
  CHECK(strcmp(area->bg_effect, "labback") == 0);
  area = rvn_catalog_find_area(&cat, 0, 50, 50);
  CHECK(area && strcmp(area->name, "Main Level") == 0 && area->has_rect == 0);
  CHECK(area->bg_effect[0] == '\0');
  CHECK(area->amb_light == 30 && area->amb_r == 10 &&
        area->amb_g == 20 && area->amb_b == 30);

  uint64_t hash = rvn_catalog_hash(&cat);
  CHECK(hash != 0 && rvn_catalog_hash(&cat) == hash);
  CHECK(rvn_catalog_hash(&(struct rvn_catalog){0}) == UINT64_C(0x5467b0da1d106495));
  CHECK(rvn_catalog_hash(&(struct rvn_catalog){ .exit_count = 1, .exits = cat.exits }) != UINT64_C(0x5467b0da1d106495));
  CHECK(rvn_catalog_load_dir(flat, &cat2) == RVN_CATALOG_OK);
  CHECK(rvn_catalog_hash(&cat2) == hash);
  char *effect = cat2.areas[1].bg_effect;
  effect[0] = 'L';
  CHECK(rvn_catalog_hash(&cat2) != hash);
  memset(effect, 'x', sizeof cat2.areas[1].bg_effect);
  CHECK(rvn_catalog_hash(&cat2) == 0);
  memset(effect, 0, sizeof cat2.areas[1].bg_effect);
  strcpy(effect, "labback");
  CHECK(rvn_catalog_hash(&cat2) == hash);
  cat2.exits[0].map_index ^= 1u;
  CHECK(rvn_catalog_hash(&cat2) != hash);
  cat2.exits[0].map_index ^= 1u;
  cat2.exits[0].amb_b ^= 1u;
  CHECK(rvn_catalog_hash(&cat2) != hash);
  cat2.exits[0].amb_b ^= 1u;
  CHECK(rvn_catalog_hash(&cat2) == hash);

  struct rvn_catalog bad_exit = { .exit_count = 1 };
  CHECK(rvn_catalog_find_exit(&bad_exit, "Gate") == NULL);
  CHECK(rvn_catalog_hash(&bad_exit) == 0);
  bad_exit.exits = cat.exits;
  bad_exit.exit_count = RVN_CATALOG_MAX_EXITS + 1u;
  CHECK(rvn_catalog_find_exit(&bad_exit, "Gate") == NULL);
  CHECK(rvn_catalog_hash(&bad_exit) == 0);
  struct rvn_catalog_exit unterminated = {0};
  memset(unterminated.name, 'T', sizeof unterminated.name);
  bad_exit = (struct rvn_catalog){ .exits = &unterminated, .exit_count = 1 };
  char exit_name[sizeof unterminated.name + 1];
  memcpy(exit_name, unterminated.name, sizeof unterminated.name);
  exit_name[sizeof unterminated.name] = '\0';
  CHECK(rvn_catalog_find_exit(&bad_exit, exit_name) == NULL);
  CHECK(rvn_catalog_hash(&bad_exit) == 0);

  struct rvn_catalog bad = cat;
  bad.type_count = RVN_CATALOG_MAX_TYPES + 1;
  CHECK(rvn_catalog_find_type(&bad, 99u) == NULL);
  CHECK(rvn_catalog_hash(&bad) == 0);

  bad = cat;
  bad.location_count = RVN_CATALOG_MAX_LOCATIONS + 1;
  CHECK(rvn_catalog_find_location(&bad, "Missing") == NULL);
  CHECK(rvn_catalog_hash(&bad) == 0);

  bad = cat;
  bad.area_count = RVN_CATALOG_MAX_AREAS + 1;
  CHECK(rvn_catalog_find_area(&bad, 1, 250, 250) == NULL);
  CHECK(rvn_catalog_hash(&bad) == 0);

  struct rvn_catalog_location bad_location = {0};
  memset(bad_location.name, 'T', sizeof bad_location.name);
  char lookup_name[sizeof bad_location.name + 1];
  memcpy(lookup_name, bad_location.name, sizeof bad_location.name);
  lookup_name[sizeof bad_location.name] = '\0';
  struct rvn_catalog bad_cat = { .locations = &bad_location, .location_count = 1 };
  CHECK(rvn_catalog_find_location(&bad_cat, lookup_name) == NULL);
  CHECK(rvn_catalog_hash(&bad_cat) == 0);

  struct rvn_catalog_type bad_type = {0};
  bad_cat = (struct rvn_catalog){ .types = &bad_type, .type_count = 1 };
  memset(bad_type.class_name, 'T', sizeof bad_type.class_name);
  CHECK(rvn_catalog_hash(&bad_cat) == 0);
  bad_type.class_name[0] = '\0';
  memset(bad_type.name, 'T', sizeof bad_type.name);
  CHECK(rvn_catalog_hash(&bad_cat) == 0);
  bad_type.name[0] = '\0';
  memset(bad_type.imagery, 'T', sizeof bad_type.imagery);
  CHECK(rvn_catalog_hash(&bad_cat) == 0);

  struct rvn_catalog_area bad_area = {0};
  bad_cat = (struct rvn_catalog){ .areas = &bad_area, .area_count = 1 };
  memset(bad_area.name, 'T', sizeof bad_area.name);
  CHECK(rvn_catalog_hash(&bad_cat) == 0);
  bad_area.name[0] = '\0';
  memset(bad_area.script, 'T', sizeof bad_area.script);
  CHECK(rvn_catalog_hash(&bad_cat) == 0);

  bad.type_count = RVN_CATALOG_MAX_TYPES + 1;
  bad.location_count = RVN_CATALOG_MAX_LOCATIONS + 1;
  CHECK(rvn_catalog_find_type(&bad, 99u) == NULL);
  CHECK(rvn_catalog_find_location(&bad, "Missing") == NULL);
  CHECK(rvn_catalog_find_area(&bad, 1, 250, 250) == NULL);
  CHECK(rvn_catalog_hash(&bad) == 0);

  struct rvn_vfs ivfs;
  rvn_vfs_init(&ivfs);
  CHECK(rvn_vfs_mount_dir(&ivfs, flat) == RVN_VFS_OK);
  CHECK(rvn_catalog_load_vfs(&ivfs, NULL, &cat2) == RVN_CATALOG_OK);
  CHECK(cat2.type_count == 3 && cat2.location_count == 0 && cat2.area_count == 0);
  CHECK(cat2.exit_count == 0 && cat2.exits == NULL);
  CHECK(rvn_catalog_load_vfs(&ivfs, NULL, NULL) == RVN_CATALOG_ERR_ARG);
  rvn_vfs_destroy(&ivfs);

  char mod_fallback[4096], path[4096];
  make_path(mod_fallback, sizeof mod_fallback, "mod_fallback");
  CHECK(mkdir(mod_fallback, 0700) == 0);
  write_file("mod_fallback/class.def", class_def);
  write_file("mod_fallback/location.def", "Town (6300, 21500, 96)\n");
  write_file("mod_fallback/area.def", "AREA \"Loose\"\nBEGIN\nLEVEL 0\nEND\n");
  make_path(path, sizeof path, "mod_fallback/Modules");
  CHECK(mkdir(path, 0700) == 0);
  write_empty_zip("mod_fallback/Modules/Ahkuilon.rvm");
  make_path(path, sizeof path, "mod_fallback/Modules/Demo");
  CHECK(mkdir(path, 0700) == 0);
  write_empty_zip("mod_fallback/imagery.rvi");
  CHECK(rvn_catalog_load_dir(mod_fallback, &cat2) == RVN_CATALOG_OK);
  CHECK(cat2.location_count == 0 && cat2.area_count == 0);
  CHECK(cat2.type_count == 3);

  make_path(path, sizeof path, "mod_fallback/Modules/Ahkuilon.rvm");
  CHECK(unlink(path) == 0);
  write_file("mod_fallback/Modules/Demo/area.def",
             "AREA \"DemoArea\"\nBEGIN\nLEVEL 0\nEND\n");
  CHECK(rvn_catalog_load_dir(mod_fallback, &cat2) == RVN_CATALOG_OK);
  CHECK(cat2.location_count == 0 && cat2.area_count == 1);
  CHECK(strcmp(cat2.areas[0].name, "DemoArea") == 0);

  make_path(path, sizeof path, "mod_fallback/Modules/Demo/area.def");
  CHECK(unlink(path) == 0);
  make_path(path, sizeof path, "mod_fallback/Modules/Demo/Map");
  CHECK(mkdir(path, 0700) == 0);
  write_file("mod_fallback/Modules/Demo/Map/0_0_0.DAT", "x");
  CHECK(rvn_catalog_load_dir(mod_fallback, &cat2) == RVN_CATALOG_OK);
  CHECK(cat2.location_count == 0 && cat2.area_count == 0);

  make_path(path, sizeof path, "mod_fallback/Modules/Demo/Map/0_0_0.DAT");
  CHECK(unlink(path) == 0);
  make_path(path, sizeof path, "mod_fallback/Modules/Demo/Map");
  CHECK(rmdir(path) == 0);
  make_path(path, sizeof path, "mod_fallback/Modules/Demo");
  CHECK(rmdir(path) == 0);
  CHECK(rvn_catalog_load_dir(mod_fallback, &cat2) == RVN_CATALOG_OK);
  CHECK(cat2.location_count == 1 && cat2.area_count == 1);
  check_location(&cat2, "Town", 6300, 21500, 96, 0);
  CHECK(strcmp(cat2.areas[0].name, "Loose") == 0);
  rvn_catalog_free(&cat2);

  test_errors(flat, &cat);
  rvn_catalog_free(&cat);
}

static void test_owner(const char *owner)
{
  struct rvn_catalog cat;
  struct rvn_world world;
  rvn_catalog_init(&cat);
  rvn_world_init(&world);
  CHECK(rvn_catalog_load_dir(owner, &cat) == RVN_CATALOG_OK);
  CHECK(rvn_world_load_dir(owner, 0, &world) == RVN_WORLD_OK);
  CHECK(cat.type_count == 2968 && cat.location_count == 8 && cat.area_count == 37);
  check_location(&cat, "Town", 6300, 21500, 96, 0);

  const struct rvn_catalog_location *loc = rvn_catalog_find_location(&cat, "ThiefTower");
  CHECK(loc && loc->level == 5);
  loc = rvn_catalog_find_location(&cat, "Labyrinth");
  CHECK(loc && loc->level == 51);
  loc = rvn_catalog_find_location(&cat, "Misthaven");
  CHECK(loc && loc->level == 121);

  const struct rvn_catalog_area *area = rvn_catalog_find_area(&cat, 0, 2000, 26000);
  CHECK(area && strcmp(area->name, "Misthaven") == 0 && area->has_rect == 1);
  area = rvn_catalog_find_area(&cat, 0, 6300, 21500);
  CHECK(area && strcmp(area->name, "The Forest") == 0 && area->has_rect == 0);

  CHECK(world.entity_count == 20546);
  CHECK(cat.exit_count == 155);
  const struct rvn_catalog_exit *portal = rvn_catalog_find_exit(&cat, "pauin");
  CHECK(portal && portal->x == 9765 && portal->y == 8953 && portal->z == 193 &&
        portal->level == 1);
  portal = rvn_catalog_find_exit(&cat, "ARMORDR");
  CHECK(portal && portal->x == 11363 && portal->y == 8635 && portal->z == 144 &&
        portal->level == 12 && portal->map_index == 0x036a03f6u);
  portal = rvn_catalog_find_exit(&cat, "BARDR");
  CHECK(portal && portal->x == 4120 && portal->y == 20371 && portal->z == 32 &&
        portal->level == 12 && portal->map_index == 1774186502u);

  uint32_t resolved_exits = 0;
  for (uint32_t i = 0; i < world.entity_count; ++i) {
    const struct rvn_world_entity *ent = &world.entities[i];
    const struct rvn_catalog_type *type = rvn_catalog_find_type(&cat, ent->type_id);
    CHECK(type != NULL);
    if (strcasecmp(type->class_name, "EXIT") == 0 && rvn_catalog_find_exit(&cat, ent->name))
      ++resolved_exits;
  }
  CHECK(resolved_exits >= 10);

  rvn_world_free(&world);
  rvn_catalog_free(&cat);
}

int main(int argc, char **argv)
{
  CHECK(mkdir(RVN_TEST_TMP_DIR, 0700) == 0 || errno == EEXIST);
  CHECK(mkdtemp(tmp_root) != NULL);
  CHECK(atexit(cleanup) == 0);
  test_synthetic();

  const char *owner = argc > 1 && argv[1][0] ? argv[1] : getenv("RVN_OWNER_DIR");
  if (owner && *owner)
    test_owner(owner);
  return EXIT_SUCCESS;
}
