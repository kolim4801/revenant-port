/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_NAV_H
#define RVN_SIM_NAV_H

#include "sim/walkmap.h"

#define RVN_NAV_AXIS_MAX 32767
#define RVN_NAV_DEFAULT_SPEED 8
#define RVN_NAV_DEFAULT_INTERACT_DIST 128
#define RVN_NAV_DEFAULT_TARGET_DIST 256
#define RVN_NAV_TARGET_NONE UINT32_MAX
#define RVN_NAV_MAX_WAYPOINTS 32u

struct rvn_hash;
struct rvn_world_view;

enum rvn_facing {
  RVN_FACE_N = 0, RVN_FACE_NE = 1, RVN_FACE_E = 2, RVN_FACE_SE = 3,
  RVN_FACE_S = 4, RVN_FACE_SW = 5, RVN_FACE_W = 6, RVN_FACE_NW = 7
};

struct rvn_nav_actor {
  struct rvn_walker walker;
  int32_t level;
  enum rvn_facing facing;
  uint32_t anim_tick;
  uint32_t target_entity; /* index into world->entities, or RVN_NAV_TARGET_NONE */
  int32_t goal_x, goal_y;
  uint8_t has_goal;
  uint8_t moving;
  int32_t path_x[RVN_NAV_MAX_WAYPOINTS], path_y[RVN_NAV_MAX_WAYPOINTS];
  uint8_t path_count, path_idx, path_replanned;
  uint8_t path_partial, path_replans;
};

const char *rvn_facing_name(enum rvn_facing f);
enum rvn_facing rvn_nav_facing_from_delta(int32_t dx, int32_t dy);
void rvn_nav_facing_unit(enum rvn_facing f, int32_t *out_dx, int32_t *out_dy);

enum rvn_walk_err rvn_nav_spawn(struct rvn_nav_actor *actor,
                              const struct rvn_walkmap *wm, int32_t level,
                              int32_t x, int32_t y, int32_t z, int use_z);
int rvn_nav_screen_to_world(const struct rvn_world_view *view, uint32_t vw,
                            uint32_t vh, int32_t sx, int32_t sy, int32_t plane_z,
                            int32_t *out_wx, int32_t *out_wy);
int rvn_nav_set_goal(struct rvn_nav_actor *actor, int32_t gx, int32_t gy);
int rvn_nav_plan_goal(struct rvn_nav_actor *actor, const struct rvn_walkmap *wm,
                      int32_t gx, int32_t gy);
void rvn_nav_clear_goal(struct rvn_nav_actor *actor);
/* Movement axes use full deflection +/-RVN_NAV_AXIS_MAX. */
enum rvn_walk_err rvn_nav_step(struct rvn_nav_actor *actor,
                             const struct rvn_walkmap *wm, int32_t move_x,
                             int32_t move_y, int32_t speed);

uint32_t rvn_nav_find_target(const struct rvn_nav_actor *actor,
                             const struct rvn_world *world,
                             const struct rvn_catalog *catalog,
                             const char *class_name, int32_t max_dist);
int rvn_nav_try_exit(struct rvn_nav_actor *actor, const struct rvn_world *world,
                     const struct rvn_catalog *catalog, int32_t max_dist,
                     const struct rvn_catalog_exit **out_exit);

void rvn_nav_hash(const struct rvn_nav_actor *actor, struct rvn_hash *hs);
uint64_t rvn_nav_digest(const struct rvn_nav_actor *actor);

#endif
