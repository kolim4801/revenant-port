/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/nav.h"

#include "render/render.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
  if (!(cond)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(EXIT_FAILURE); \
  } \
} while (0)

static void test_facings(void)
{
  static const struct {
    enum rvn_facing facing;
    const char *name;
    int32_t dx, dy;
  } cases[] = {
    {RVN_FACE_N, "N", -1, -1}, {RVN_FACE_NE, "NE", 0, -1},
    {RVN_FACE_E, "E", 1, -1}, {RVN_FACE_SE, "SE", 1, 0},
    {RVN_FACE_S, "S", 1, 1}, {RVN_FACE_SW, "SW", 0, 1},
    {RVN_FACE_W, "W", -1, 1}, {RVN_FACE_NW, "NW", -1, 0}
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
    int32_t dx, dy;
    CHECK(rvn_nav_facing_from_delta(17 * cases[i].dx, 17 * cases[i].dy) ==
          cases[i].facing);
    rvn_nav_facing_unit(cases[i].facing, &dx, &dy);
    CHECK(dx == cases[i].dx && dy == cases[i].dy);
    CHECK(strcmp(rvn_facing_name(cases[i].facing), cases[i].name) == 0);
  }
}

static void test_projection(void)
{
  struct rvn_world_marker marker = {.x = 116, .y = 208, .z = 16, .class_id = 0x0f};
  const uint8_t crimson[] = {220, 20, 60, 255};
  struct rvn_scene scene;
  struct rvn_frame frame;
  CHECK(rvn_scene_init(&scene, 64, 48, RVN_SCENE_PATTERN_WORLD) == 0);
  CHECK(rvn_frame_alloc(&frame, scene.width, scene.height) == 0);
  scene.world = (struct rvn_world_view){
    .cam_x = 100, .cam_y = 200, .markers = &marker, .marker_count = 1
  };

  /* This point lands exactly on a pixel at both zooms. */
  for (int zoom = 0; zoom <= 2; zoom += 2) {
    scene.world.zoom_shift = zoom;
    CHECK(rvn_scene_compose(&scene, &frame) == 0);
    const int32_t sx = 32 + 8 / (1 << zoom);
    const int32_t sy = 24 - 4 / (1 << zoom);
    CHECK(memcmp(frame.px + ((size_t)sy * frame.w + sx) * 4,
                 crimson, sizeof crimson) == 0);
    int32_t x, y;
    CHECK(rvn_nav_screen_to_world(&scene.world, frame.w, frame.h,
                                  sx, sy, marker.z, &x, &y) == 0);
    CHECK(x == marker.x && y == marker.y);
  }

  scene.world.zoom_shift = 0;
  ++marker.x;
  const int32_t sx = 41, sy = 20;
  CHECK(rvn_scene_compose(&scene, &frame) == 0);
  CHECK(memcmp(frame.px + ((size_t)sy * frame.w + sx) * 4,
               crimson, sizeof crimson) == 0);
  int32_t x, y;
  CHECK(rvn_nav_screen_to_world(&scene.world, frame.w, frame.h,
                                sx, sy, marker.z, &x, &y) == 0);
  CHECK(x == marker.x && y == marker.y);

  /* Camera plane and elevated canopy both remain visible at this zoom. */
  scene.world.cam_z = 48;
  scene.world.zoom_shift = 2;
  marker.x = 116;
  static const struct {
    int32_t z, sx, sy;
  } raised_camera[] = {
    {48, 34, 27},
    {112, 34, 11}
  };
  for (size_t i = 0; i < sizeof raised_camera / sizeof raised_camera[0]; ++i) {
    marker.z = raised_camera[i].z;
    CHECK(rvn_scene_compose(&scene, &frame) == 0);
    CHECK(memcmp(frame.px + ((size_t)raised_camera[i].sy * frame.w +
                            raised_camera[i].sx) * 4,
                 crimson, sizeof crimson) == 0);
    CHECK(rvn_nav_screen_to_world(&scene.world, frame.w, frame.h,
                                  raised_camera[i].sx, raised_camera[i].sy,
                                  marker.z, &x, &y) == 0);
    CHECK(x == marker.x && y == marker.y);
  }
  rvn_frame_free(&frame);
}

static void test_replay(const struct rvn_walkmap *wm, struct rvn_nav_actor start)
{
  static const int32_t moves[][2] = {
    {RVN_NAV_AXIS_MAX, -RVN_NAV_AXIS_MAX},
    {-RVN_NAV_AXIS_MAX, -RVN_NAV_AXIS_MAX},
    {-RVN_NAV_AXIS_MAX, RVN_NAV_AXIS_MAX},
    {RVN_NAV_AXIS_MAX, RVN_NAV_AXIS_MAX},
    {0, 0},
    {RVN_NAV_AXIS_MAX, -RVN_NAV_AXIS_MAX}
  };
  struct rvn_nav_actor a = start, b = start, altered = start;
  int moved = 0;
  for (size_t i = 0; i < sizeof moves / sizeof moves[0]; ++i) {
    CHECK(rvn_nav_step(&a, wm, moves[i][0], moves[i][1], 12) == RVN_WALK_OK);
    CHECK(rvn_nav_step(&b, wm, moves[i][0], moves[i][1], 12) == RVN_WALK_OK);
    CHECK(rvn_nav_step(&altered, wm, 0, 0, 12) == RVN_WALK_OK);
    CHECK(rvn_nav_digest(&a) == rvn_nav_digest(&b));
    moved |= a.moving;
  }
  CHECK(moved);
  CHECK(rvn_nav_digest(&a) != rvn_nav_digest(&altered));
  CHECK(rvn_nav_digest(NULL) == 0);
}

static void test_movement(void)
{
  uint8_t grid[8][8];
  for (size_t y = 0; y < 8; ++y) {
    for (size_t x = 0; x < 8; ++x)
      grid[y][x] = x == 7 ? 255 : x < 4 ? 1 : (uint8_t)(1 + 16 * (x - 3));
  }

  struct rvn_walkmap wm;
  rvn_walkmap_init(&wm);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 0, 0, 0, 0, 0, &grid[0][0], 8, 8) ==
        RVN_WALK_OK);
  struct rvn_nav_actor start;
  CHECK(rvn_nav_spawn(&start, &wm, 0, 32, 56, 1, 1) == RVN_WALK_OK);
  const int32_t speeds[] = {1, 8};
  for (size_t i = 0; i < sizeof speeds / sizeof speeds[0]; ++i) {
    const int32_t speed = speeds[i];
    struct rvn_nav_actor cardinal = start, diagonal = start;
    CHECK(rvn_nav_step(&cardinal, &wm, RVN_NAV_AXIS_MAX, -RVN_NAV_AXIS_MAX,
                       speed) == RVN_WALK_OK);
    CHECK(rvn_nav_step(&diagonal, &wm, RVN_NAV_AXIS_MAX, 0, speed) == RVN_WALK_OK);
    CHECK(cardinal.walker.x == start.walker.x + speed && cardinal.walker.y == start.walker.y);
    CHECK(hypot(cardinal.walker.x - start.walker.x,
                cardinal.walker.y - start.walker.y) <= speed);
    CHECK(hypot(diagonal.walker.x - start.walker.x,
                diagonal.walker.y - start.walker.y) <= speed);
    CHECK(diagonal.moving && diagonal.facing == RVN_FACE_E);
    if (speed == 1)
      CHECK(diagonal.walker.x == start.walker.x + 1 && diagonal.walker.y == start.walker.y);
  }

  struct rvn_nav_actor actor = start;
  CHECK(rvn_nav_step(&actor, &wm, 1, 0, 8) == RVN_WALK_OK);
  CHECK(!actor.moving && actor.walker.x == start.walker.x && actor.walker.y == start.walker.y);

  CHECK(rvn_nav_spawn(&actor, &wm, 0, 56, 56, 1, 1) == RVN_WALK_OK);
  for (int i = 1; i <= 3; ++i) {
    CHECK(rvn_nav_step(&actor, &wm, RVN_NAV_AXIS_MAX, -RVN_NAV_AXIS_MAX, 16) == RVN_WALK_OK);
    CHECK(actor.walker.x == 56 + 16 * i && actor.walker.y == 56);
    CHECK(actor.walker.z == 1 + 16 * i);
  }

  CHECK(rvn_nav_spawn(&actor, &wm, 0, 111, 59, 49, 1) == RVN_WALK_OK);
  CHECK(rvn_nav_step(&actor, &wm, 0, -RVN_NAV_AXIS_MAX, 8) == RVN_WALK_OK);
  CHECK(actor.walker.x == 111 && actor.walker.y == 64 && actor.walker.z == 49);
  CHECK(actor.moving && actor.facing == RVN_FACE_S && actor.anim_tick == 1);
  CHECK(rvn_nav_step(&actor, &wm, RVN_NAV_AXIS_MAX, -RVN_NAV_AXIS_MAX, 8) == RVN_WALK_OK);
  CHECK(actor.walker.x == 111 && actor.walker.y == 64);
  CHECK(!actor.moving && actor.facing == RVN_FACE_SE && actor.anim_tick == 0);

  actor = start;
  CHECK(rvn_nav_set_goal(&actor, 53, 65) == 0);
  for (int i = 0; i < 8 && actor.has_goal; ++i)
    CHECK(rvn_nav_step(&actor, &wm, 0, 0, 8) == RVN_WALK_OK);
  CHECK(!actor.has_goal && actor.walker.x == 53 && actor.walker.y == 65);

  actor = start;
  CHECK(rvn_nav_set_goal(&actor, 35, 60) == 0);
  CHECK(rvn_nav_step(&actor, &wm, 0, 0, 1) == RVN_WALK_OK);
  CHECK(actor.has_goal && actor.walker.x == 32 && actor.walker.y == 57);
  for (int i = 0; i < 6 && actor.has_goal; ++i)
    CHECK(rvn_nav_step(&actor, &wm, 0, 0, 1) == RVN_WALK_OK);
  CHECK(!actor.has_goal && actor.walker.x == 35 && actor.walker.y == 60);

  actor = start;
  CHECK(rvn_nav_set_goal(&actor, start.walker.x + 1, start.walker.y + 1) == 0);
  CHECK(rvn_nav_step(&actor, &wm, 0, 0, 1) == RVN_WALK_OK);
  CHECK(actor.has_goal && actor.walker.x == start.walker.x + 1 &&
        actor.walker.y == start.walker.y);

  test_replay(&wm, start);
  rvn_walkmap_free(&wm);
}

static void test_targeting(void)
{
  struct rvn_catalog_type types[] = {
    {.type_id = 1, .class_name = "CHARACTER"}, {.type_id = 2, .class_name = "EXIT"},
    {.type_id = 3, .class_name = "TILE"}, {.type_id = 4, .class_name = "HELPER"}
  };
  struct rvn_catalog_exit portal = {.name = "Gate", .level = 1, .x = 100};
  const struct rvn_catalog cat = {
    .types = types, .type_count = 4, .exits = &portal, .exit_count = 1
  };
  struct rvn_world_entity entities[] = {
    {.x = -2, .type_id = 1}, {.x = 12, .type_id = 1},
    {.x = 1, .type_id = 3}, {.x = 2, .type_id = 4},
    {.x = 20, .type_id = 2, .name = "gate"},
    {.x = 3, .type_id = 2}, {.x = 4, .type_id = 2}
  };
  const struct rvn_world world = {.entities = entities, .entity_count = 7};
  const struct rvn_world empty = {0}, missing = {.entity_count = 1};
  struct rvn_nav_actor actor = {.facing = RVN_FACE_SE, .target_entity = RVN_NAV_TARGET_NONE};
  CHECK(rvn_nav_find_target(&actor, &empty, &cat, NULL, 32) == RVN_NAV_TARGET_NONE);
  CHECK(rvn_nav_find_target(&actor, &missing, &cat, NULL, 32) == RVN_NAV_TARGET_NONE);
  CHECK(rvn_nav_find_target(&actor, &world, &cat, NULL, 32) == 5);
  /* Default targeting also accepts exits. Move them out of range for this check. */
  CHECK(rvn_nav_find_target(&actor, &world, &cat, NULL, 2) == 0);
  CHECK(rvn_nav_find_target(&actor, &world, &cat, "character", 32) == 1);

  memset(entities[6].name, 'X', sizeof entities[6].name);
  const struct rvn_catalog_exit *destination = NULL;
  CHECK(rvn_nav_try_exit(&actor, &world, &cat, 8, &destination) == 0);
  CHECK(actor.target_entity == RVN_NAV_TARGET_NONE && destination == NULL);
  CHECK(rvn_nav_try_exit(&actor, &world, &cat, 32, &destination) == 1);
  CHECK(actor.target_entity == 4 && destination == &portal);
}

static int spawn_near(struct rvn_nav_actor *actor, const struct rvn_walkmap *wm,
                      int32_t level, int32_t x, int32_t y, int32_t z)
{
  if (rvn_nav_spawn(actor, wm, level, x, y, z, 1) == RVN_WALK_OK)
    return 1;
  for (int dy = -2; dy <= 2; ++dy) {
    for (int dx = -2; dx <= 2; ++dx) {
      if ((dx || dy) &&
          rvn_nav_spawn(actor, wm, level, x + dx * RVN_WALK_CELL_SIZE,
                        y + dy * RVN_WALK_CELL_SIZE, z, 1) == RVN_WALK_OK)
        return 1;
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
  const struct rvn_catalog_location *town = rvn_catalog_find_location(&cat, "Town");
  CHECK(town && town->level == 0);
  CHECK(rvn_world_load_dir(owner, 0, &world) == RVN_WORLD_OK);
  CHECK(rvn_walkmap_build_dir(owner, &world, &cat, &wm) == RVN_WALK_OK);

  struct rvn_nav_actor actor;
  CHECK(rvn_nav_spawn(&actor, &wm, town->level, town->x, town->y, town->z, 1) ==
        RVN_WALK_OK);
  test_replay(&wm, actor);

  const struct rvn_catalog_exit *destination = NULL;
  CHECK(spawn_near(&actor, &wm, 0, 940, 25402, 311));
  actor.facing = rvn_nav_facing_from_delta(940 - actor.walker.x, 25402 - actor.walker.y);
  CHECK(rvn_nav_try_exit(&actor, &world, &cat, 48, &destination) == 1);
  const struct rvn_world_entity *source = &world.entities[actor.target_entity];
  CHECK(source->x == 940 && source->y == 25402 && source->z == 311);
  CHECK(destination && destination == rvn_catalog_find_exit(&cat, "pauin"));
  CHECK(destination->level == 1 && destination->x == 9765 && destination->y == 8953 && destination->z == 193);

  rvn_walkmap_free(&wm);
  CHECK(rvn_world_load_dir(owner, destination->level, &world) == RVN_WORLD_OK);
  CHECK(rvn_walkmap_build_dir(owner, &world, &cat, &wm) == RVN_WALK_OK);
  CHECK(spawn_near(&actor, &wm, destination->level, destination->x, destination->y, destination->z));
  CHECK(actor.level == destination->level);
  CHECK(actor.walker.z == rvn_walkmap_sample(&wm, actor.walker.x, actor.walker.y));

  rvn_walkmap_free(&wm);
  rvn_world_free(&world);
  rvn_catalog_free(&cat);
}

int main(void)
{
  test_facings();
  test_projection();
  test_movement();
  test_targeting();
  const char *owner = getenv("RVN_OWNER_DIR");
  if (owner && *owner)
    test_owner(owner);
  return EXIT_SUCCESS;
}
