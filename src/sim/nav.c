/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/nav.h"

#include "core/core.h"
#include "render/render.h"

#include <string.h>

static int64_t abs64(int64_t n)
{
  return n < 0 ? -n : n;
}

const char *rvn_facing_name(enum rvn_facing f)
{
  static const char *const names[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
  return (unsigned)f <= RVN_FACE_NW ? names[f] : "?";
}

enum rvn_facing rvn_nav_facing_from_delta(int32_t dx, int32_t dy)
{
  const int64_t su = (int64_t)dx - dy;
  const int64_t sv = (int64_t)dx + dy;
  const int64_t au = abs64(su), av = abs64(sv);
  if (au * 256 <= av * 106)
    return sv < 0 ? RVN_FACE_N : RVN_FACE_S;
  if (av * 256 <= au * 106)
    return su > 0 ? RVN_FACE_E : RVN_FACE_W;
  if (sv < 0)
    return su > 0 ? RVN_FACE_NE : RVN_FACE_NW;
  return su > 0 ? RVN_FACE_SE : RVN_FACE_SW;
}

void rvn_nav_facing_unit(enum rvn_facing f, int32_t *out_dx, int32_t *out_dy)
{
  static const int8_t units[][2] = {
    {-1, -1}, {0, -1}, {1, -1}, {1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}
  };
  if ((unsigned)f > RVN_FACE_NW)
    f = RVN_FACE_S;
  if (out_dx)
    *out_dx = units[f][0];
  if (out_dy)
    *out_dy = units[f][1];
}

enum rvn_walk_err rvn_nav_spawn(struct rvn_nav_actor *actor,
                              const struct rvn_walkmap *wm, int32_t level,
                              int32_t x, int32_t y, int32_t z, int use_z)
{
  if (!actor || !wm || level < 0)
    return RVN_WALK_ERR_ARG;

  struct rvn_nav_actor next = {
    .level = level, .facing = RVN_FACE_S, .target_entity = RVN_NAV_TARGET_NONE
  };
  enum rvn_walk_err err = use_z
      ? rvn_walker_spawn_z(&next.walker, wm, x, y, z, RVN_WALK_DEFAULT_STEP_UP,
                           RVN_WALK_DEFAULT_STEP_DOWN)
      : rvn_walker_spawn(&next.walker, wm, x, y, RVN_WALK_DEFAULT_STEP_UP,
                         RVN_WALK_DEFAULT_STEP_DOWN);
  if (err == RVN_WALK_OK)
    *actor = next;
  return err;
}

static int64_t floor_div2(int64_t n)
{
  return n / 2 - (n % 2 < 0);
}

int rvn_nav_screen_to_world(const struct rvn_world_view *view, uint32_t vw,
                            uint32_t vh, int32_t sx, int32_t sy, int32_t plane_z,
                            int32_t *out_wx, int32_t *out_wy)
{
  if (!view || !vw || !vh || view->zoom_shift < 0 || view->zoom_shift > 8 ||
      !out_wx || !out_wy)
    return -1;

  const int64_t scale = INT64_C(1) << view->zoom_shift;
  const int64_t cam_u = (int64_t)view->cam_x - view->cam_y;
  const int64_t cam_v = floor_div2((int64_t)view->cam_x + view->cam_y);
  const int64_t u = cam_u + ((int64_t)sx - vw / 2u) * scale;
  const int64_t v = cam_v + ((int64_t)sy - vh / 2u) * scale;
  const int64_t sum_xy = 2 * (v + ((int64_t)plane_z - view->cam_z)) + (u & 1);
  const int64_t wx = floor_div2(sum_xy + u);
  const int64_t wy = sum_xy - wx;
  if (wx < INT32_MIN || wx > INT32_MAX || wy < INT32_MIN || wy > INT32_MAX)
    return -1;

  *out_wx = (int32_t)wx;
  *out_wy = (int32_t)wy;
  return 0;
}

int rvn_nav_set_goal(struct rvn_nav_actor *actor, int32_t gx, int32_t gy)
{
  if (!actor)
    return -1;
  actor->goal_x = gx;
  actor->goal_y = gy;
  actor->has_goal = 1;
  return 0;
}

void rvn_nav_clear_goal(struct rvn_nav_actor *actor)
{
  if (actor)
    actor->has_goal = 0;
}

static int32_t clamp_axis(int32_t axis)
{
  if (axis < -RVN_NAV_AXIS_MAX)
    return -RVN_NAV_AXIS_MAX;
  return axis > RVN_NAV_AXIS_MAX ? RVN_NAV_AXIS_MAX : axis;
}

static uint64_t isqrt64(uint64_t n)
{
  uint64_t root = 0;
  for (uint64_t bit = UINT64_C(1) << 62; bit; bit >>= 2) {
    if (n >= root + bit) {
      n -= root + bit;
      root = (root >> 1) + bit;
    } else {
      root >>= 1;
    }
  }
  return root;
}

static int64_t goal_distance(int64_t dx, int64_t dy, int round_up)
{
  const uint64_t ax = (uint64_t)abs64(dx), ay = (uint64_t)abs64(dy);
  const uint64_t x2 = ax * ax, y2 = ay * ay;
  const uint64_t sum = x2 + y2;
  uint64_t root;
  if (sum >= x2) {
    root = isqrt64(sum);
  } else {
    /* The sum has one carry bit. Divide by four to recover all but the low
     * root bit, then compare the odd candidate's square with the wrapped sum.
     * Both squares under comparison have the same carry bit. */
    const uint64_t quarter = (UINT64_C(1) << 62) + (sum >> 2);
    const uint64_t odd = 2 * isqrt64(quarter) + 1;
    root = odd * odd <= sum ? odd : odd - 1;
  }
  return (int64_t)(root + (round_up && root * root != sum));
}

enum rvn_walk_err rvn_nav_step(struct rvn_nav_actor *actor,
                             const struct rvn_walkmap *wm, int32_t move_x,
                             int32_t move_y, int32_t speed)
{
  if (!actor || !wm || speed <= 0 || speed > 1024)
    return RVN_WALK_ERR_ARG;

  int32_t dx = 0, dy = 0;
  enum rvn_facing facing = actor->facing;
  if (move_x || move_y) {
    rvn_nav_clear_goal(actor);
    move_x = clamp_axis(move_x);
    move_y = clamp_axis(move_y);
    int64_t defl = goal_distance(move_x, move_y, 0);
    if (defl > RVN_NAV_AXIS_MAX)
      defl = RVN_NAV_AXIS_MAX;
    int32_t step_len = (int32_t)(defl * speed / RVN_NAV_AXIS_MAX);
    if (!step_len && defl >= 4096)
      step_len = 1;

    if (step_len > 0) {
      const int64_t raw_dx = (int64_t)move_x - move_y;
      const int64_t raw_dy = -(int64_t)move_y - move_x;
      /* Round the divisor up to keep the Euclidean step within step_len. */
      const int64_t raw_len = goal_distance(raw_dx, raw_dy, 1);
      dx = (int32_t)(raw_dx * step_len / raw_len);
      dy = (int32_t)(raw_dy * step_len / raw_len);
      if (!dx && !dy) {
        if (abs64(raw_dx) >= abs64(raw_dy))
          dx = raw_dx > 0 ? 1 : -1;
        else
          dy = raw_dy > 0 ? 1 : -1;
      }
      facing = rvn_nav_facing_from_delta((int32_t)raw_dx, (int32_t)raw_dy);
    }
  } else if (actor->has_goal) {
    const int64_t gdx = (int64_t)actor->goal_x - actor->walker.x;
    const int64_t gdy = (int64_t)actor->goal_y - actor->walker.y;
    const int64_t dist = goal_distance(gdx, gdy, 1);
    dx = (int32_t)(dist <= speed ? gdx : gdx * speed / dist);
    dy = (int32_t)(dist <= speed ? gdy : gdy * speed / dist);
    if (!dx && !dy && (gdx || gdy)) {
      if (abs64(gdx) >= abs64(gdy))
        dx = gdx > 0 ? 1 : -1;
      else
        dy = gdy > 0 ? 1 : -1;
    }
    facing = rvn_nav_facing_from_delta(dx, dy);
  }

  if (!dx && !dy) {
    rvn_nav_clear_goal(actor);
    actor->moving = 0;
    actor->anim_tick = 0;
    return RVN_WALK_OK;
  }

  actor->facing = facing;
  const struct rvn_walker before = actor->walker;
  const enum rvn_walk_err err = rvn_walker_step(&actor->walker, wm, dx, dy);
  const int moved = actor->walker.x != before.x || actor->walker.y != before.y ||
                    actor->walker.z != before.z;
  if (actor->has_goal &&
      (!moved || (actor->walker.x == actor->goal_x && actor->walker.y == actor->goal_y)))
    rvn_nav_clear_goal(actor);
  actor->moving = (uint8_t)moved;
  actor->anim_tick = moved ? actor->anim_tick + 1u : 0u;
  return err;
}

static unsigned char ascii_upper(unsigned char c)
{
  return c >= 'a' && c <= 'z' ? (unsigned char)(c - 'a' + 'A') : c;
}

static int class_matches(const struct rvn_catalog_type *type, const char *name)
{
  for (size_t i = 0; i < sizeof type->class_name; ++i) {
    if (ascii_upper((unsigned char)type->class_name[i]) !=
        ascii_upper((unsigned char)name[i]))
      return 0;
    if (!name[i])
      return 1;
  }
  return 0;
}

static int target_class_matches(const struct rvn_catalog_type *type, const char *name)
{
  static const char *const defaults[] = {
    "CHARACTER", "EXIT", "CONTAINER", "WEAPON", "ARMOR", "OBJECT"
  };
  if (!type)
    return 0;
  if (name && *name)
    return class_matches(type, name);
  for (size_t i = 0; i < sizeof defaults / sizeof defaults[0]; ++i) {
    if (class_matches(type, defaults[i]))
      return 1;
  }
  return 0;
}

static uint32_t find_target(const struct rvn_nav_actor *actor,
                            const struct rvn_world *world,
                            const struct rvn_catalog *catalog,
                            const char *class_name, int32_t max_dist,
                            const struct rvn_catalog_exit **resolved_exit)
{
  if (!actor || !world || (world->entity_count && !world->entities) ||
      !catalog || max_dist < 0)
    return RVN_NAV_TARGET_NONE;

  int32_t fx, fy;
  rvn_nav_facing_unit(actor->facing, &fx, &fy);
  const int64_t limit2 = (int64_t)max_dist * max_dist;
  uint32_t best = RVN_NAV_TARGET_NONE;
  int64_t best_d2 = limit2;
  int best_forward = 0;

  for (uint32_t i = 0; i < world->entity_count; ++i) {
    const struct rvn_world_entity *ent = &world->entities[i];
    const int64_t dx = (int64_t)ent->x - actor->walker.x;
    const int64_t dy = (int64_t)ent->y - actor->walker.y;
    const int64_t dz = (int64_t)ent->z - actor->walker.z;
    if (abs64(dx) > max_dist || abs64(dy) > max_dist || abs64(dz) > 96)
      continue;

    const int64_t d2 = dx * dx + dy * dy;
    const int forward = dx * fx + dy * fy >= 0;
    if (d2 > limit2 || (best != RVN_NAV_TARGET_NONE &&
        (forward < best_forward || (forward == best_forward && d2 >= best_d2))))
      continue;

    if (!target_class_matches(rvn_catalog_find_type(catalog, ent->type_id), class_name))
      continue;

    if (resolved_exit) {
      if (!ent->name[0] || memchr(ent->name, '\0', sizeof ent->name) == NULL)
        continue;
      const struct rvn_catalog_exit *exit = rvn_catalog_find_exit(catalog, ent->name);
      if (!exit)
        continue;
      *resolved_exit = exit;
    }
    best = i;
    best_d2 = d2;
    best_forward = forward;
  }
  return best;
}

uint32_t rvn_nav_find_target(const struct rvn_nav_actor *actor,
                             const struct rvn_world *world,
                             const struct rvn_catalog *catalog,
                             const char *class_name, int32_t max_dist)
{
  return find_target(actor, world, catalog, class_name, max_dist, NULL);
}

int rvn_nav_try_exit(struct rvn_nav_actor *actor, const struct rvn_world *world,
                     const struct rvn_catalog *catalog, int32_t max_dist,
                     const struct rvn_catalog_exit **out_exit)
{
  const struct rvn_catalog_exit *exit = NULL;
  const uint32_t best = find_target(actor, world, catalog, "EXIT", max_dist, &exit);
  if (best == RVN_NAV_TARGET_NONE)
    return 0;

  actor->target_entity = best;
  if (out_exit)
    *out_exit = exit;
  return 1;
}

void rvn_nav_hash(const struct rvn_nav_actor *actor, struct rvn_hash *hs)
{
  if (!actor || !hs)
    return;

  rvn_hash_u32(hs, (uint32_t)actor->walker.x);
  rvn_hash_u32(hs, (uint32_t)actor->walker.y);
  rvn_hash_u32(hs, (uint32_t)actor->walker.z);
  rvn_hash_u32(hs, (uint32_t)actor->walker.step_up);
  rvn_hash_u32(hs, (uint32_t)actor->walker.step_down);
  rvn_hash_u32(hs, (uint32_t)actor->level);
  rvn_hash_u32(hs, (uint32_t)actor->facing);
  rvn_hash_u32(hs, actor->anim_tick);
  rvn_hash_u32(hs, actor->target_entity);
  rvn_hash_u32(hs, (uint32_t)actor->goal_x);
  rvn_hash_u32(hs, (uint32_t)actor->goal_y);
  rvn_hash_bytes(hs, &actor->has_goal, 1);
  rvn_hash_bytes(hs, &actor->moving, 1);
}

uint64_t rvn_nav_digest(const struct rvn_nav_actor *actor)
{
  if (!actor)
    return 0;

  struct rvn_hash hs;
  rvn_hash_init(&hs);
  rvn_nav_hash(actor, &hs);
  return rvn_hash_digest(&hs);
}
