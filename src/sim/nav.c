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
  actor->path_count = 0u;
  actor->path_idx = 0u;
  actor->path_replanned = 0u;
  actor->path_partial = 0u;
  actor->path_replans = 0u;
  return 0;
}

void rvn_nav_clear_goal(struct rvn_nav_actor *actor)
{
  if (!actor)
    return;
  actor->has_goal = 0;
  actor->path_count = 0u;
  actor->path_idx = 0u;
  actor->path_replanned = 0u;
  actor->path_partial = 0u;
  actor->path_replans = 0u;
}

enum {
  NAV_RADIUS = 24,
  NAV_WIDTH = 2 * NAV_RADIUS + 1,
  NAV_NODES = NAV_WIDTH * NAV_WIDTH,
  NAV_START = NAV_RADIUS * NAV_WIDTH + NAV_RADIUS,
  NAV_MAX_EXPANSIONS = 512
};

struct nav_node {
  uint16_t g, h;
  int16_t parent;
  int16_t heap_pos; /* Zero for unseen nodes, negative for closed nodes. */
};

struct nav_search {
  struct nav_node nodes[NAV_NODES];
  int16_t heap[NAV_NODES + 1];
  int heap_count;
};

struct nav_point {
  int32_t x, y;
};

static int32_t nav_cell(int32_t world)
{
  return world / RVN_WALK_CELL_SIZE - (world % RVN_WALK_CELL_SIZE < 0);
}

static int64_t nav_cell_center(int32_t cell)
{
  return (int64_t)cell * RVN_WALK_CELL_SIZE + RVN_WALK_CELL_SIZE / 2;
}

static int nav_sample_z(const struct rvn_walkmap *wm, int32_t x, int32_t y,
                        int32_t *out_z)
{
  const int16_t z = rvn_walkmap_sample(wm, x, y);
  if (z == RVN_WALK_VOID || z == RVN_WALK_BLOCKED)
    return 0;
  *out_z = z;
  return 1;
}

static int nav_cell_z(const struct rvn_walkmap *wm, int32_t cell_x,
                      int32_t cell_y, int32_t *out_z)
{
  const int64_t x = nav_cell_center(cell_x), y = nav_cell_center(cell_y);
  if (x < INT32_MIN || x > INT32_MAX || y < INT32_MIN || y > INT32_MAX)
    return 0;
  return nav_sample_z(wm, (int32_t)x, (int32_t)y, out_z);
}

static int nav_step_ok(int32_t z_from, int32_t z_to, int32_t step_up,
                       int32_t step_down)
{
  return z_to <= (int64_t)z_from + step_up &&
         z_to >= (int64_t)z_from - step_down;
}

static int nav_los_ok(const struct rvn_walkmap *wm, int32_t x0, int32_t y0,
                      int32_t z0, int32_t x1, int32_t y1, int32_t step_up,
                      int32_t step_down)
{
  const int64_t dx = (int64_t)x1 - x0, dy = (int64_t)y1 - y0;
  const int64_t ax = abs64(dx), ay = abs64(dy);
  const int64_t steps = ((ax > ay ? ax : ay) + 7) / 8;
  int32_t prev_x = x0, prev_y = y0, prev_z = z0;
  for (int64_t i = 1; i <= steps; ++i) {
    const int32_t x = (int32_t)(x0 + dx * i / steps);
    const int32_t y = (int32_t)(y0 + dy * i / steps);
    int32_t z;
    if (!nav_sample_z(wm, x, y, &z) || !nav_step_ok(prev_z, z, step_up, step_down))
      return 0;
    if (nav_cell(prev_x) != nav_cell(x) && nav_cell(prev_y) != nav_cell(y)) {
      /* Check intervening cells with the same corner rules as movement. */
      struct rvn_walker probe = {prev_x, prev_y, prev_z, step_up, step_down};
      if (rvn_walker_step(&probe, wm, x - prev_x, y - prev_y) != RVN_WALK_OK ||
          probe.x != x || probe.y != y)
        return 0;
    }
    prev_x = x;
    prev_y = y;
    prev_z = z;
  }
  return 1;
}

static int nav_heuristic(int x, int y, int tx, int ty)
{
  const int dx = (int)abs64(x - tx), dy = (int)abs64(y - ty);
  return 10 * (dx + dy) - 6 * (dx < dy ? dx : dy);
}

static int nav_heap_less(const struct nav_search *search, int a, int b)
{
  const struct nav_node *na = &search->nodes[a], *nb = &search->nodes[b];
  const int fa = na->g + na->h, fb = nb->g + nb->h;
  if (fa != fb)
    return fa < fb;
  return na->h != nb->h ? na->h < nb->h : a < b;
}

static void nav_heap_place(struct nav_search *search, int pos, int node)
{
  search->heap[pos] = (int16_t)node;
  search->nodes[node].heap_pos = (int16_t)pos;
}

static void nav_heap_raise(struct nav_search *search, int node)
{
  int pos = search->nodes[node].heap_pos;
  if (!pos)
    pos = ++search->heap_count;
  while (pos > 1 && nav_heap_less(search, node, search->heap[pos / 2])) {
    nav_heap_place(search, pos, search->heap[pos / 2]);
    pos /= 2;
  }
  nav_heap_place(search, pos, node);
}

static int nav_heap_pop(struct nav_search *search)
{
  const int result = search->heap[1];
  const int last = search->heap[search->heap_count--];
  int pos = 1;
  while (2 * pos <= search->heap_count) {
    int child = 2 * pos;
    if (child < search->heap_count &&
        nav_heap_less(search, search->heap[child + 1], search->heap[child]))
      ++child;
    if (!nav_heap_less(search, search->heap[child], last))
      break;
    nav_heap_place(search, pos, search->heap[child]);
    pos = child;
  }
  if (search->heap_count)
    nav_heap_place(search, pos, last);
  search->nodes[result].heap_pos = -1;
  return result;
}

static int nav_in_window(int x, int y)
{
  return x >= 0 && x < NAV_WIDTH && y >= 0 && y < NAV_WIDTH;
}

static int nav_nearby_target(const struct rvn_walkmap *wm, int32_t left,
                             int32_t top, int tx, int ty)
{
  int best = -1, best_dist2 = 19;
  /* Scan the three-cell neighborhood in row-major order for ties. */
  for (int dy = -3; dy <= 3; ++dy) {
    for (int dx = -3; dx <= 3; ++dx) {
      const int x = tx + dx, y = ty + dy, dist2 = dx * dx + dy * dy;
      int32_t z;
      if (dist2 && dist2 < best_dist2 && nav_in_window(x, y) &&
          nav_cell_z(wm, left + x, top + y, &z)) {
        best = y * NAV_WIDTH + x;
        best_dist2 = dist2;
      }
    }
  }
  return best;
}

static int nav_cell_step(const struct rvn_walkmap *wm, const struct rvn_walker *w,
                         int32_t cx, int32_t cy, int32_t from_z)
{
  int32_t z;
  return nav_cell_z(wm, cx, cy, &z) &&
         nav_step_ok(from_z, z, w->step_up, w->step_down);
}

static int nav_search_path(struct nav_search *search, const struct rvn_walkmap *wm,
                            const struct rvn_walker *w, int32_t left, int32_t top,
                            int target, int *reached)
{
  const int tx = target % NAV_WIDTH, ty = target / NAV_WIDTH;
  int best = NAV_START;
  search->nodes[NAV_START].h = (uint16_t)nav_heuristic(NAV_RADIUS, NAV_RADIUS, tx, ty);
  nav_heap_raise(search, NAV_START);

  for (int expanded = 0; expanded < NAV_MAX_EXPANSIONS && search->heap_count; ++expanded) {
    const int cur = nav_heap_pop(search);
    if (cur == target) {
      *reached = 1;
      return cur;
    }
    const int x = cur % NAV_WIDTH, y = cur / NAV_WIDTH;
    int32_t cur_z = w->z;
    if (cur != NAV_START && !nav_cell_z(wm, left + x, top + y, &cur_z))
      continue;

    for (int dy = -1; dy <= 1; ++dy) {
      for (int dx = -1; dx <= 1; ++dx) {
        const int nx = x + dx, ny = y + dy;
        if ((!dx && !dy) || !nav_in_window(nx, ny))
          continue;
        const int next = ny * NAV_WIDTH + nx;
        struct nav_node *node = &search->nodes[next];
        const int g = search->nodes[cur].g + (dx && dy ? 14 : 10);
        if (node->heap_pos < 0 || (node->heap_pos && g >= node->g) ||
            !nav_cell_step(wm, w, left + nx, top + ny, cur_z))
          continue;
        if (dx && dy &&
            (!nav_cell_step(wm, w, left + nx, top + y, cur_z) ||
             !nav_cell_step(wm, w, left + x, top + ny, cur_z)))
          continue;

        node->parent = (int16_t)cur;
        node->g = (uint16_t)g;
        node->h = (uint16_t)nav_heuristic(nx, ny, tx, ty);
        nav_heap_raise(search, next);
        if (node->h < search->nodes[best].h ||
            (node->h == search->nodes[best].h && next < best))
          best = next;
      }
    }
  }
  return best;
}

static struct nav_point nav_node_point(int node, int32_t left, int32_t top)
{
  return (struct nav_point){
    (int32_t)nav_cell_center(left + node % NAV_WIDTH),
    (int32_t)nav_cell_center(top + node / NAV_WIDTH)
  };
}

static void nav_store_path(struct rvn_nav_actor *actor, const struct rvn_walkmap *wm,
                            const struct nav_search *search, int end,
                            int32_t left, int32_t top, int exact_goal,
                            int *out_truncated)
{
  if (out_truncated)
    *out_truncated = 0;

  int16_t chain[NAV_NODES];
  int count = 0;
  for (int node = end; node != NAV_START; node = search->nodes[node].parent)
    chain[count++] = (int16_t)node;
  chain[count++] = NAV_START;

  const struct rvn_walker *w = &actor->walker;
  struct nav_point points[NAV_NODES];
  points[0] = (struct nav_point){w->x, w->y};
  int point_count = 1;
  for (int i = count - 2; i > 0; --i) {
    const int prev = chain[i + 1], cur = chain[i], next = chain[i - 1];
    if (cur % NAV_WIDTH - prev % NAV_WIDTH != next % NAV_WIDTH - cur % NAV_WIDTH ||
        cur / NAV_WIDTH - prev / NAV_WIDTH != next / NAV_WIDTH - cur / NAV_WIDTH)
      points[point_count++] = nav_node_point(cur, left, top);
  }
  const struct nav_point final = exact_goal
      ? (struct nav_point){actor->goal_x, actor->goal_y}
      : nav_node_point(end, left, top);
  points[point_count++] = final;

  int32_t z = w->z;
  int anchor = 0;
  while (anchor + 1 < point_count && actor->path_count < RVN_NAV_MAX_WAYPOINTS) {
    int next = point_count - 1;
    while (next > anchor &&
           !nav_los_ok(wm, points[anchor].x, points[anchor].y, z,
                       points[next].x, points[next].y, w->step_up, w->step_down))
      --next;
    if (next == anchor)
      break;
    actor->path_x[actor->path_count] = points[next].x;
    actor->path_y[actor->path_count++] = points[next].y;
    anchor = next;
    z = rvn_walkmap_sample(wm, points[anchor].x, points[anchor].y);
  }
  if (out_truncated && anchor + 1 < point_count)
    *out_truncated = 1;
}

int rvn_nav_plan_goal(struct rvn_nav_actor *actor, const struct rvn_walkmap *wm,
                      int32_t gx, int32_t gy)
{
  if (!actor)
    return -1;
  rvn_nav_set_goal(actor, gx, gy);
  if (!wm)
    return 0;

  const int32_t left = nav_cell(actor->walker.x) - NAV_RADIUS;
  const int32_t top = nav_cell(actor->walker.y) - NAV_RADIUS;
  const int32_t raw_x = nav_cell(gx) - left, raw_y = nav_cell(gy) - top;
  const int goal_in_window = (raw_x >= 0 && raw_x < NAV_WIDTH && raw_y >= 0 && raw_y < NAV_WIDTH);
  const int tx = raw_x < 0 ? 0 : raw_x >= NAV_WIDTH ? NAV_WIDTH - 1 : (int)raw_x;
  const int ty = raw_y < 0 ? 0 : raw_y >= NAV_WIDTH ? NAV_WIDTH - 1 : (int)raw_y;
  int target = ty * NAV_WIDTH + tx;
  int exact_goal = 0;
  int32_t z;
  if (nav_cell_z(wm, left + tx, top + ty, &z)) {
    exact_goal = goal_in_window;
  } else {
    target = nav_nearby_target(wm, left, top, tx, ty);
    if (target < 0)
      return 0;
  }

  if (target == NAV_START) {
    const struct nav_point point = exact_goal ? (struct nav_point){gx, gy}
                                             : nav_node_point(target, left, top);
    actor->path_x[0] = point.x;
    actor->path_y[0] = point.y;
    actor->path_count = 1u;
    actor->path_partial = (uint8_t)!goal_in_window;
    return 1;
  }

  struct nav_search search = {0};
  int reached = 0;
  int truncated = 0;
  const int end = nav_search_path(&search, wm, &actor->walker, left, top, target, &reached);
  if (end != NAV_START)
    nav_store_path(actor, wm, &search, end, left, top, exact_goal && reached, &truncated);
  actor->path_partial = (uint8_t)(!goal_in_window || !reached || truncated);
  return actor->path_count > 0u ? 1 : 0;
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

static void nav_steer_target(const struct rvn_nav_actor *actor, int32_t tx,
                             int32_t ty, int32_t speed, int32_t *out_dx,
                             int32_t *out_dy, enum rvn_facing *out_facing)
{
  const int64_t gdx = (int64_t)tx - actor->walker.x;
  const int64_t gdy = (int64_t)ty - actor->walker.y;
  const int64_t dist = goal_distance(gdx, gdy, 1);
  const int32_t dx = (int32_t)(dist <= speed ? gdx : gdx * speed / dist);
  const int32_t dy = (int32_t)(dist <= speed ? gdy : gdy * speed / dist);
  *out_dx = dx;
  *out_dy = dy;
  if (!*out_dx && !*out_dy && (gdx || gdy)) {
    if (abs64(gdx) >= abs64(gdy))
      *out_dx = gdx > 0 ? 1 : -1;
    else
      *out_dy = gdy > 0 ? 1 : -1;
  }
  *out_facing = rvn_nav_facing_from_delta(*out_dx, *out_dy);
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
  } else if (actor->has_goal && actor->path_count > 0u) {
    while (actor->path_idx + 1u < actor->path_count) {
      const int32_t wx = actor->path_x[actor->path_idx];
      const int32_t wy = actor->path_y[actor->path_idx];
      if (goal_distance((int64_t)wx - actor->walker.x,
                        (int64_t)wy - actor->walker.y, 1) <= 12 &&
          nav_los_ok(wm, actor->walker.x, actor->walker.y, actor->walker.z,
                     actor->path_x[actor->path_idx + 1u],
                     actor->path_y[actor->path_idx + 1u],
                     actor->walker.step_up, actor->walker.step_down))
        ++actor->path_idx;
      else
        break;
    }
    if (actor->path_idx < actor->path_count) {
      const int32_t wx = actor->path_x[actor->path_idx];
      const int32_t wy = actor->path_y[actor->path_idx];
      if ((actor->walker.x == wx && actor->walker.y == wy) ||
          (actor->path_idx + 1u == actor->path_count && actor->path_partial &&
           goal_distance((int64_t)wx - actor->walker.x,
                         (int64_t)wy - actor->walker.y, 1) <= 12))
        ++actor->path_idx;
    }
    if (actor->path_idx >= actor->path_count) {
      if (actor->path_partial && actor->path_replans < 16u) {
        const uint8_t next_replans = (uint8_t)(actor->path_replans + 1u);
        rvn_nav_plan_goal(actor, wm, actor->goal_x, actor->goal_y);
        actor->path_replans = next_replans;
      }
      if (actor->path_idx >= actor->path_count ||
          (actor->path_count == 1u && actor->path_x[0] == actor->walker.x &&
           actor->path_y[0] == actor->walker.y)) {
        rvn_nav_clear_goal(actor);
        actor->moving = 0;
        actor->anim_tick = 0;
        return RVN_WALK_OK;
      }
    }
    nav_steer_target(actor, actor->path_x[actor->path_idx],
                     actor->path_y[actor->path_idx], speed, &dx, &dy, &facing);
  } else if (actor->has_goal) {
    nav_steer_target(actor, actor->goal_x, actor->goal_y, speed, &dx, &dy, &facing);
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
  enum rvn_walk_err final_err = err;
  int final_moved = moved;
  if (actor->has_goal && !final_moved && !actor->path_replanned &&
      actor->path_replans < 16u) {
    const uint8_t next_replans = (uint8_t)(actor->path_replans < 255u ? actor->path_replans + 1u : 255u);
    rvn_nav_plan_goal(actor, wm, actor->goal_x, actor->goal_y);
    actor->path_replans = next_replans;
    actor->path_replanned = 1u;
    if (actor->path_count > 0u) {
      nav_steer_target(actor, actor->path_x[actor->path_idx],
                       actor->path_y[actor->path_idx], speed, &dx, &dy, &facing);
      if (dx || dy) {
        actor->facing = facing;
        final_err = rvn_walker_step(&actor->walker, wm, dx, dy);
        final_moved = actor->walker.x != before.x || actor->walker.y != before.y ||
                      actor->walker.z != before.z;
      }
    }
  }
  if (actor->has_goal &&
      (!final_moved || (actor->walker.x == actor->goal_x && actor->walker.y == actor->goal_y)))
    rvn_nav_clear_goal(actor);
  actor->moving = (uint8_t)final_moved;
  actor->anim_tick = final_moved ? actor->anim_tick + 1u : 0u;
  return final_err;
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
