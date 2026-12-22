/* SPDX-License-Identifier: GPL-3.0-or-later */
/* coop: shared-screen couch-coop session layer (D-003d, MASTER-PLAN §5).
 * Camera-owner policy, screen-space leash sweep against the eroded view and
 * world collision, door semantics and the fixed per-player HUD reservation.
 * All arithmetic runs on int64 copies of the int32 positions and narrows
 * back through saturating conversion — defined everywhere, identical on
 * x86_64 and the VIM1S ARM64 board (no wrap UB, no impl-defined casts). */
#include <string.h>

#include "sim/catalog.h"
#include "sim/coop.h"
#include "sim/world.h"

/* Bit-exact u32<->i32 reinterpretation (no implementation-defined casts). */
int32_t rvn_coop_pos_from_u32(uint32_t v)
{
  int32_t out;

  memcpy(&out, &v, sizeof out);
  return out;
}

uint32_t rvn_coop_pos_to_u32(int32_t v)
{
  uint32_t out;

  memcpy(&out, &v, sizeof out);
  return out;
}

/* Defined int64 addition: saturate instead of overflowing (public API takes
 * arbitrary int64 displacements — pre-commit gate finding). */
static int64_t sat_add(int64_t a, int64_t b)
{
  if (b > 0 && a > INT64_MAX - b)
    return INT64_MAX;
  if (b < 0 && a < INT64_MIN - b)
    return INT64_MIN;
  return a + b;
}

/* Defined int64 -> int32 narrowing: saturate at the int32 range. */
static int32_t narrow_sat(int64_t v)
{
  if (v > (int64_t)INT32_MAX)
    return INT32_MAX;
  if (v < (int64_t)INT32_MIN)
    return INT32_MIN;
  return (int32_t)v;
}

/* --- Fixed safe rectangle R (§5.2) -------------------------------------------
 * Inclusive logical-pixel play rectangle: the screen eroded by the maximum
 * per-player HUD reservation. There is deliberately no API that shrinks R. */
static void view_rect(const struct rvn_coop *c, int64_t *left, int64_t *top,
                      int64_t *right, int64_t *bottom)
{
  *left = RVN_COOP_HUD_MARGIN;
  *top = RVN_COOP_HUD_MARGIN;
  *right = (int64_t)c->view.w - 1 - RVN_COOP_HUD_MARGIN;
  *bottom = (int64_t)c->view.h - 1 - RVN_COOP_HUD_MARGIN;
}

/* Feasible world interval of player `pl` under the current camera (V_i). */
static void feasible_x(const struct rvn_coop *c, int64_t *lo, int64_t *hi)
{
  int64_t left, top, right, bottom;

  view_rect(c, &left, &top, &right, &bottom);
  *lo = (int64_t)c->view.cam_x + left + c->actor.bx;
  *hi = (int64_t)c->view.cam_x + right - c->actor.bx;
}

static void feasible_y(const struct rvn_coop *c, int64_t *lo, int64_t *hi)
{
  int64_t left, top, right, bottom;

  view_rect(c, &left, &top, &right, &bottom);
  *lo = (int64_t)c->view.cam_y + top + c->actor.by;
  *hi = (int64_t)c->view.cam_y + bottom - c->actor.by;
}

static int rect_overlap(const struct rvn_coop_rect *a, const struct rvn_coop_rect *b)
{
  return a->x0 <= b->x1 && b->x0 <= a->x1 && a->y0 <= b->y1 && b->y0 <= a->y1;
}

/* Solid geometry — walls always, doors only while closed (§5.4). */
static int blocked(const struct rvn_coop *c, uint32_t i)
{
  if (i < c->walls)
    return 1;
  return !c->door[i - c->walls].open;
}

static int eligible(const struct rvn_coop *c, uint8_t seat)
{
  return c->p[seat].active && c->p[seat].alive && c->p[seat].connected;
}

/* True when the player envelope at (x, y) overlaps any solid geometry —
 * walls or closed doors. Spawning inside geometry is refused outright:
 * the sweep's collision conditions only guard approaches from outside, so
 * an embedded spawn could walk out through a face (gate finding). */
static int inside_solid(const struct rvn_coop *c, int32_t x, int32_t y)
{
  struct rvn_coop_rect env;

  env.x0 = narrow_sat((int64_t)x - c->actor.bx);
  env.x1 = narrow_sat((int64_t)x + c->actor.bx);
  env.y0 = narrow_sat((int64_t)y - c->actor.by);
  env.y1 = narrow_sat((int64_t)y + c->actor.by);
  for (uint32_t i = 0; i < c->walls + c->doors; i++) {
    if (!blocked(c, i))
      continue;
    if (i < c->walls) {
      if (rect_overlap(&env, &c->wall[i]))
        return 1;
    } else if (rect_overlap(&env, &c->door[i - c->walls].r)) {
      return 1;
    }
  }
  return 0;
}

/* --- Lifecycle --------------------------------------------------------------- */

/* Pull one player into the feasible view from the last valid position by
 * the ordinary sweep (walls may refuse — surfaces as split, never a
 * teleport through geometry). One leash-alter log entry if anything moved. */
static void pull_into_view(struct rvn_coop *c, uint8_t seat)
{
  int64_t lo, hi;
  const int32_t px = c->p[seat].x, py = c->p[seat].y;

  feasible_x(c, &lo, &hi);
  if ((int64_t)px < lo)
    rvn_coop_sweep(c, seat, lo - px, 0);
  else if ((int64_t)px > hi)
    rvn_coop_sweep(c, seat, hi - px, 0);
  feasible_y(c, &lo, &hi);
  if ((int64_t)py < lo)
    rvn_coop_sweep(c, seat, 0, lo - py);
  else if ((int64_t)py > hi)
    rvn_coop_sweep(c, seat, 0, hi - py);
  if (c->p[seat].x != px || c->p[seat].y != py)
    c->p[seat].alters++;
}

int rvn_coop_begin(struct rvn_coop *c, const struct rvn_coop *cfg)
{
  struct rvn_coop fresh;
  uint8_t owner = RVN_SEAT_NONE;

  if (!c || !cfg)
    return -1;
  /* Config validation: fixed tables and a view that can actually hold the
   * eroded feasible rectangle — oversized counts would read out of bounds
   * in every sweep/hash/door path (pre-commit gate finding). */
  if (cfg->walls > RVN_COOP_WALLS_MAX || cfg->doors > RVN_COOP_DOORS_MAX)
    return -1;
  if (cfg->actor.bx < 0 || cfg->actor.by < 0)
    return -1; /* a negative envelope would invert the feasible interval */
  if (cfg->view.w < 2 * RVN_COOP_HUD_MARGIN + 2 * (int64_t)cfg->actor.bx + 1 ||
      cfg->view.h < 2 * RVN_COOP_HUD_MARGIN + 2 * (int64_t)cfg->actor.by + 1)
    return -1; /* int64 math: extreme envelopes must not overflow (gate) */
  fresh = *cfg;
  /* Active players must spawn collision-free (gate finding: embedded
   * spawns could exit through a wall face — the sweep only guards
   * approaches from outside). */
  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++)
    if (fresh.p[seat].active && inside_solid(&fresh, fresh.p[seat].x,
                                             fresh.p[seat].y))
      return -1;
  fresh.on = 1;
  fresh.host = 0; /* L0: seat 0 is the reference/host seat (§5.1) */
  fresh.paused = 0;
  fresh.split = 0;
  fresh.cam_frozen = 0;
  fresh.pend_from = RVN_SEAT_NONE;
  fresh.pend_to = RVN_SEAT_NONE;
  fresh.pend_accept = 0;
  fresh.owner_transition = 0;
  fresh.tick = 0;
  fresh.split_tick = 0;
  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++)
    if (eligible(&fresh, seat)) {
      owner = seat;
      break;
    }
  if (owner == RVN_SEAT_NONE)
    return -1; /* nothing to share — the caller owns admission order */
  fresh.owner = owner;
  /* First-spawn invariant (§5.3): camera anchored exactly on the owner.
   * An owner spawn whose centered camera is not representable in the int32
   * world (positions at the wrap edges) cannot establish the invariant —
   * reject instead of saturating the camera outside the safe rectangle. */
  {
    const int64_t wx = (int64_t)fresh.p[owner].x - fresh.view.w / 2;
    const int64_t wy = (int64_t)fresh.p[owner].y - fresh.view.h / 2;

    if (wx < INT32_MIN || wx > INT32_MAX || wy < INT32_MIN || wy > INT32_MAX)
      return -1;
    fresh.view.cam_x = (int32_t)wx;
    fresh.view.cam_y = (int32_t)wy;
  }
  /* Every other active player is pulled into V by the ordinary sweep —
   * walls may refuse the pull, which surfaces as split at the first tick,
   * never as a teleport through geometry. */
  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++)
    if (seat != owner && fresh.p[seat].active)
      pull_into_view(&fresh, seat);
  *c = fresh;
  return 0;
}

/* Late admission (gate finding: seats activated after begin moved without
 * the leash): a seat joining on its first command enters the shared view
 * from its current position — pulled in like a spawn. The caller syncs the
 * coop position from the mover first. Full lobby admission flows arrive
 * with the L2 lobby slice; ineligible seats stay on the legacy path. */
int rvn_coop_join(struct rvn_coop *c, uint8_t seat)
{
  if (!c || !c->on || seat >= RVN_COOP_PLAYERS || c->p[seat].active)
    return -1;
  if (!c->p[seat].alive || !c->p[seat].connected)
    return -1;
  if (inside_solid(c, c->p[seat].x, c->p[seat].y))
    return -1; /* joining from inside geometry is refused, not embedded */
  c->p[seat].active = 1;
  pull_into_view(c, seat);
  return 0;
}

int rvn_coop_set_alive(struct rvn_coop *c, uint8_t seat, uint8_t alive)
{
  if (!c || !c->on || seat >= RVN_COOP_PLAYERS)
    return -1;
  c->p[seat].alive = alive ? 1 : 0;
  return 0;
}

int rvn_coop_set_connected(struct rvn_coop *c, uint8_t seat, uint8_t connected)
{
  if (!c || !c->on || seat >= RVN_COOP_PLAYERS)
    return -1;
  c->p[seat].connected = connected ? 1 : 0;
  return 0;
}

/* --- Camera transfer (§5.2) --------------------------------------------------
 * Only the current owner may request; the sim layer maps the commanding
 * seat and refuses non-owner requests before calling. */
int rvn_coop_transfer_request(struct rvn_coop *c, uint8_t to)
{
  if (!c || !c->on || to >= RVN_COOP_PLAYERS || to == c->owner ||
      !eligible(c, to))
    return -1;
  c->pend_from = c->owner;
  c->pend_to = to;
  c->pend_accept = 0;
  return 0;
}

int rvn_coop_transfer_accept(struct rvn_coop *c, uint8_t seat)
{
  if (!c || !c->on || c->pend_to == RVN_SEAT_NONE || seat != c->pend_to)
    return -1;
  c->pend_accept = 1;
  return 0;
}

/* --- Leash sweep (§5.3) ------------------------------------------------------ */

/* Clip one axis: the target is first clamped into the feasible-view
 * interval, then against every solid rect overlapping the player's
 * OTHER-axis extent. Component order X-then-Y is the documented L0 rule;
 * the most restrictive bound wins, so rect order cannot matter. */
static int64_t clip_axis(const struct rvn_coop *c, int64_t pos,
                         int64_t other, int64_t d, int64_t lo, int64_t hi,
                         int64_t half, int axis_x)
{
  int64_t target;

  if (d == 0)
    return pos; /* zero request never moves — clamping a stationary axis
                 * could drag a player through a wall (gate finding) */
  target = sat_add(pos, d);
  /* The view clips only EXCESS motion in the direction of d — it never
   * pulls a player who is already outside back through geometry: someone
   * beyond the edge may walk toward the view but not one pixel further
   * out (gate finding: direction-reversing clamp crossed a wall). */
  if (d > 0) {
    const int64_t lim = pos > hi ? pos : hi;

    if (target > lim)
      target = lim;
  } else {
    const int64_t lim = pos < lo ? pos : lo;

    if (target < lim)
      target = lim;
  }
  for (uint32_t i = 0; i < c->walls + c->doors; i++) {
    const struct rvn_coop_rect *r;
    int64_t o0, o1, f0, f1;

    if (!blocked(c, i))
      continue;
    r = i < c->walls ? &c->wall[i] : &c->door[i - c->walls].r;
    if (axis_x) {
      o0 = (int64_t)r->y0 - c->actor.by;
      o1 = (int64_t)r->y1 + c->actor.by;
      f0 = r->x0;
      f1 = r->x1;
    } else {
      o0 = (int64_t)r->x0 - c->actor.bx;
      o1 = (int64_t)r->x1 + c->actor.bx;
      f0 = r->y0;
      f1 = r->y1;
    }
    if (other < o0 || other > o1)
      continue; /* passes beside this rect — tangential motion retained */
    if (d > 0 && pos + half <= f0 - 1) {
      if (target > f0 - 1 - half)
        target = f0 - 1 - half;
    } else if (d < 0 && pos - half >= f1 + 1) {
      if (target < f1 + 1 + half)
        target = f1 + 1 + half;
    }
  }
  return target;
}

int rvn_coop_sweep(struct rvn_coop *c, uint8_t seat, int64_t dx, int64_t dy)
{
  struct rvn_coop_player *pl;
  int64_t lo, hi, x, y, nx, ny;

  if (!c || !c->on || seat >= RVN_COOP_PLAYERS || !c->p[seat].active)
    return -1;
  pl = &c->p[seat];
  x = pl->x;
  y = pl->y;
  feasible_x(c, &lo, &hi);
  nx = clip_axis(c, x, y, dx, lo, hi, c->actor.bx, 1);
  feasible_y(c, &lo, &hi);
  ny = clip_axis(c, y, nx, dy, lo, hi, c->actor.by, 0);
  pl->x = narrow_sat(nx);
  pl->y = narrow_sat(ny);
  /* Leash log (§5.3): record VIEW clips only — wall contacts are ordinary
   * collision. A component is view-clipped when motion in the requested
   * direction was reduced and the result sits on the interval edge. */
  {
    int altered = 0;
    int64_t l, h, rx = sat_add(x, dx), ry = sat_add(y, dy);

    feasible_x(c, &l, &h);
    if ((dx > 0 && nx < rx && nx == h) || (dx < 0 && nx > rx && nx == l))
      altered = 1;
    feasible_y(c, &l, &h);
    if ((dy > 0 && ny < ry && ny == h) || (dy < 0 && ny > ry && ny == l))
      altered = 1;
    if (altered)
      pl->alters++;
  }
  return 0;
}

int rvn_coop_displace(struct rvn_coop *c, uint8_t seat, int64_t dx, int64_t dy)
{
  return rvn_coop_sweep(c, seat, dx, dy);
}

/* --- Doors (§5.4) ------------------------------------------------------------ */

int rvn_coop_door_set(struct rvn_coop *c, uint32_t door, uint8_t open)
{
  if (!c || !c->on || door >= c->doors)
    return -1;
  if (!open) {
    for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++) {
      struct rvn_coop_rect env;

      if (!c->p[seat].active)
        continue;
      env.x0 = narrow_sat((int64_t)c->p[seat].x - c->actor.bx);
      env.x1 = narrow_sat((int64_t)c->p[seat].x + c->actor.bx);
      env.y0 = narrow_sat((int64_t)c->p[seat].y - c->actor.by);
      env.y1 = narrow_sat((int64_t)c->p[seat].y + c->actor.by);
      if (rect_overlap(&env, &c->door[door].r))
        return -1; /* a door never closes onto a body */
    }
  }
  c->door[door].open = open ? 1 : 0;
  return 0;
}

/* --- Tick boundary (§5.2/§5.3/§5.4) ----------------------------------------- */

/* Policy half — resolves BEFORE the sim's world update so a session that
 * just lost its last eligible owner never integrates one more tick (gate
 * finding: delayed pause). */
void rvn_coop_policy(struct rvn_coop *c)
{
  if (!c || !c->on)
    return;
  c->tick++;
  /* (1) owner eligibility: freeze first, then lowest-ID successor; pause
   *     the session while no seat is eligible (§5.2). */
  if (!eligible(c, c->owner)) {
    c->cam_frozen = 1;
    c->owner_transition = 1;
    for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++)
      if (eligible(c, seat)) {
        c->owner = seat;
        c->paused = 0;
        break;
      }
    if (!eligible(c, c->owner))
      c->paused = 1;
  } else if (c->paused) {
    /* recovery: a revived/reconnected seat un-pauses at the boundary */
    for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++)
      if (eligible(c, seat)) {
        c->owner = seat;
        c->paused = 0;
        c->owner_transition = 1;
        c->cam_frozen = 1;
        break;
      }
  }
  /* (2) apply an accepted transfer at the boundary. A pending request
   * SURVIVES boundaries until accepted (request and accept may land in
   * different ticks — gate finding) and is only dropped when it goes stale:
   * the requester lost ownership or the target became ineligible. */
  if (c->pend_to != RVN_SEAT_NONE) {
    if (c->pend_accept && eligible(c, c->pend_to) && c->pend_from == c->owner) {
      c->owner = c->pend_to;
      c->owner_transition = 1; /* new owner follows from the next tick */
      c->pend_from = RVN_SEAT_NONE;
      c->pend_to = RVN_SEAT_NONE;
      c->pend_accept = 0;
    } else if (c->pend_from != c->owner || !eligible(c, c->pend_to)) {
      c->pend_from = RVN_SEAT_NONE;
      c->pend_to = RVN_SEAT_NONE;
      c->pend_accept = 0;
    }
  }
}

/* Camera half — runs AFTER the sim's world update folded the new positions
 * into the feasibility set. */
void rvn_coop_camera(struct rvn_coop *c)
{
  int64_t left, top, right, bottom;
  int64_t xlo = INT64_MIN, xhi = INT64_MAX;
  int64_t ylo = INT64_MIN, yhi = INT64_MAX;
  int any = 0;

  if (!c || !c->on)
    return;
  view_rect(c, &left, &top, &right, &bottom);
  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++) {
    int64_t tlo, thi;

    if (!c->p[seat].active)
      continue;
    any = 1;
    tlo = (int64_t)c->p[seat].x - right + c->actor.bx;
    thi = (int64_t)c->p[seat].x - left - c->actor.bx;
    if (tlo > xlo)
      xlo = tlo;
    if (thi < xhi)
      xhi = thi;
    tlo = (int64_t)c->p[seat].y - bottom + c->actor.by;
    thi = (int64_t)c->p[seat].y - top - c->actor.by;
    if (tlo > ylo)
      ylo = tlo;
    if (thi < yhi)
      yhi = thi;
  }
  if (!any)
    return;
  if (xlo > xhi || ylo > yhi) {
    /* (4) infeasible view: freeze + OPEN-019 flag, never a regroup
     *     teleport (§5.4). */
    c->split = 1;
    c->split_tick = c->tick;
    c->cam_frozen = 1;
    return;
  }
  c->split = 0;
  /* (3) follow runs unless this tick transitioned ownership or the session
   *     is paused — cam_frozen is a pure output state (a stale entering
   *     flag must not lag the follow by an extra tick). */
  if (!c->owner_transition && !c->paused) {
    int64_t want_x = (int64_t)c->p[c->owner].x - c->view.w / 2;
    int64_t want_y = (int64_t)c->p[c->owner].y - c->view.h / 2;

    c->view.cam_x = narrow_sat(want_x < xlo ? xlo : (want_x > xhi ? xhi : want_x));
    c->view.cam_y = narrow_sat(want_y < ylo ? ylo : (want_y > yhi ? yhi : want_y));
  }
  c->cam_frozen = (c->owner_transition || c->paused) ? 1 : 0;
  c->owner_transition = 0;
}

void rvn_coop_tick(struct rvn_coop *c)
{
  rvn_coop_policy(c);
  rvn_coop_camera(c);
}

/* --- Per-player HUD slots (F-042) ------------------------------------------- */

int rvn_coop_hud_slot(const struct rvn_coop *c, uint8_t seat,
                      struct rvn_coop_rect *out)
{
  if (!c || seat >= RVN_COOP_PLAYERS || !out)
    return -1;
  /* Fixed four-slot layout in the reserved bottom band (four-seat baseline,
   * F-033): equal C-truncation subdivisions, seat order, stable for the
   * whole session — a menu opening overlays it without shrinking R. */
  out->x0 = narrow_sat(((int64_t)c->view.w * seat) / RVN_COOP_PLAYERS);
  out->x1 = narrow_sat(((int64_t)c->view.w * (seat + 1)) / RVN_COOP_PLAYERS - 1);
  out->y0 = c->view.h - RVN_COOP_HUD_MARGIN;
  out->y1 = c->view.h - 1;
  return 0;
}

/* --- Deterministic serialization -------------------------------------------- */

void rvn_coop_hash(const struct rvn_coop *c, struct rvn_hash *hs)
{
  if (!c || !hs)
    return;
  rvn_hash_u64(hs, c->tick);
  rvn_hash_u64(hs, c->split_tick);
  {
    const uint32_t flags = (uint32_t)c->on | (uint32_t)c->owner << 8 |
                           (uint32_t)c->host << 16 |
                           (uint32_t)c->cam_frozen << 24 |
                           (uint32_t)c->paused << 25 |
                           (uint32_t)c->split << 26 |
                           (uint32_t)c->pend_accept << 27 |
                           (uint32_t)c->owner_transition << 28;
    const uint32_t pend = (uint32_t)c->pend_from | (uint32_t)c->pend_to << 8;

    rvn_hash_u32(hs, flags);
    rvn_hash_u32(hs, pend);
  }
  rvn_hash_u32(hs, (uint32_t)c->view.w);
  rvn_hash_u32(hs, (uint32_t)c->view.h);
  rvn_hash_u32(hs, rvn_coop_pos_to_u32(c->view.cam_x));
  rvn_hash_u32(hs, rvn_coop_pos_to_u32(c->view.cam_y));
  rvn_hash_u32(hs, (uint32_t)c->actor.bx);
  rvn_hash_u32(hs, (uint32_t)c->actor.by);
  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++) {
    const struct rvn_coop_player *pl = &c->p[seat];
    const uint32_t st = (uint32_t)pl->active | (uint32_t)pl->connected << 8 |
                        (uint32_t)pl->alive << 16;

    rvn_hash_u32(hs, st);
    rvn_hash_u32(hs, rvn_coop_pos_to_u32(pl->x));
    rvn_hash_u32(hs, rvn_coop_pos_to_u32(pl->y));
    rvn_hash_u32(hs, pl->alters);
  }
  rvn_hash_u32(hs, c->walls);
  for (uint32_t i = 0; i < c->walls; i++) {
    rvn_hash_u32(hs, rvn_coop_pos_to_u32(c->wall[i].x0));
    rvn_hash_u32(hs, rvn_coop_pos_to_u32(c->wall[i].y0));
    rvn_hash_u32(hs, rvn_coop_pos_to_u32(c->wall[i].x1));
    rvn_hash_u32(hs, rvn_coop_pos_to_u32(c->wall[i].y1));
  }
  rvn_hash_u32(hs, c->doors);
  for (uint32_t i = 0; i < c->doors; i++) {
    rvn_hash_u32(hs, rvn_coop_pos_to_u32(c->door[i].r.x0));
    rvn_hash_u32(hs, rvn_coop_pos_to_u32(c->door[i].r.y0));
    rvn_hash_u32(hs, rvn_coop_pos_to_u32(c->door[i].r.x1));
    rvn_hash_u32(hs, rvn_coop_pos_to_u32(c->door[i].r.y1));
    rvn_hash_u32(hs, (uint32_t)c->door[i].open);
  }
}

static int64_t floor_div2(int64_t n)
{
  return n / 2 - (n % 2 < 0);
}

static int64_t floor_shr(int64_t n, int sh)
{
  const int64_t scale = INT64_C(1) << sh;
  return n / scale - (n % scale < 0);
}

int rvn_coop_world_project(const struct rvn_coop_world *cw, int32_t cam_x,
                           int32_t cam_y, int32_t x, int32_t y, int32_t z,
                           int32_t *out_sx, int32_t *out_sy)
{
  if (!cw || !out_sx || !out_sy || cw->vw <= 0 || cw->vh <= 0 ||
      cw->zoom_shift < 0 || cw->zoom_shift > 8)
    return -1;

  const int64_t du = ((int64_t)x - y) - ((int64_t)cam_x - cam_y);
  const int64_t dv = floor_div2((int64_t)x + y) - z -
                     floor_div2((int64_t)cam_x + cam_y);
  const int64_t sx = cw->vw / 2 + floor_shr(du, cw->zoom_shift);
  const int64_t sy = cw->vh / 2 + floor_shr(dv, cw->zoom_shift);
  if (sx < INT32_MIN || sx > INT32_MAX || sy < INT32_MIN || sy > INT32_MAX)
    return -1;

  *out_sx = (int32_t)sx;
  *out_sy = (int32_t)sy;
  return 0;
}

/* Inclusive bounds for the projected center of an actor. */
static int world_view_bounds(const struct rvn_coop_world *cw,
                             int64_t *left, int64_t *top,
                             int64_t *right, int64_t *bottom)
{
  if (cw->actor_bx < 0 || cw->actor_by < 0)
    return 0;

  *left = (int64_t)RVN_COOP_HUD_MARGIN + cw->actor_bx;
  *top = (int64_t)RVN_COOP_HUD_MARGIN + cw->actor_by;
  *right = (int64_t)cw->vw - 1 - *left;
  *bottom = (int64_t)cw->vh - 1 - *top;
  return *left <= *right && *top <= *bottom;
}

int rvn_coop_world_in_view(const struct rvn_coop_world *cw, int32_t cam_x,
                           int32_t cam_y, int32_t x, int32_t y, int32_t z)
{
  int64_t left, top, right, bottom;
  int32_t sx, sy;

  return cw && world_view_bounds(cw, &left, &top, &right, &bottom) &&
         rvn_coop_world_project(cw, cam_x, cam_y, x, y, z, &sx, &sy) == 0 &&
         sx >= left && sx <= right && sy >= top && sy <= bottom;
}

static int64_t clamp_camera_axis(int64_t value, int64_t lo, int64_t hi)
{
  if (value < lo)
    return lo;
  if (value > hi)
    return hi;
  return value;
}

static int solve_camera_for(const struct rvn_coop_world *cw,
                            uint8_t override_seat, int32_t ox, int32_t oy,
                            int32_t oz, int32_t *out_cx, int32_t *out_cy)
{
  int64_t left, top, right, bottom;
  int64_t lo_u = INT64_MIN, hi_u = INT64_MAX;
  int64_t lo_v = INT64_MIN, hi_v = INT64_MAX;
  int64_t cam_u = (int64_t)cw->cam_x - cw->cam_y;
  int64_t cam_v = floor_div2((int64_t)cw->cam_x + cw->cam_y);

  if (cw->zoom_shift < 0 || cw->zoom_shift > 8 ||
      !world_view_bounds(cw, &left, &top, &right, &bottom))
    return -1;

  const int64_t scale = INT64_C(1) << cw->zoom_shift;
  const int64_t min_du = (left - cw->vw / 2) * scale;
  const int64_t max_du = (right - cw->vw / 2 + 1) * scale - 1;
  const int64_t min_dv = (top - cw->vh / 2) * scale;
  const int64_t max_dv = (bottom - cw->vh / 2 + 1) * scale - 1;

  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++) {
    if (!cw->seats[seat].active)
      continue;

    const struct rvn_walker *walker = &cw->seats[seat].nav.walker;
    const int32_t x = seat == override_seat ? ox : walker->x;
    const int32_t y = seat == override_seat ? oy : walker->y;
    const int32_t z = seat == override_seat ? oz : walker->z;
    const int64_t u = (int64_t)x - y;
    const int64_t v = floor_div2((int64_t)x + y) - z;

    if (u - max_du > lo_u)
      lo_u = u - max_du;
    if (u - min_du < hi_u)
      hi_u = u - min_du;
    if (v - max_dv > lo_v)
      lo_v = v - max_dv;
    if (v - min_dv < hi_v)
      hi_v = v - min_dv;

    if (!cw->cam_frozen && seat == cw->owner) {
      cam_u = u;
      cam_v = v;
    }
  }

  if (lo_u > hi_u || lo_v > hi_v)
    return -1;

  cam_u = clamp_camera_axis(cam_u, lo_u, hi_u);
  cam_v = clamp_camera_axis(cam_v, lo_v, hi_v);
  const int64_t parity = cam_u % 2 != 0;
  const int64_t sum = 2 * cam_v + parity;
  const int32_t cam_x = narrow_sat((sum + cam_u) / 2);
  const int32_t cam_y = narrow_sat((sum - cam_u) / 2);

  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++) {
    if (!cw->seats[seat].active)
      continue;

    const struct rvn_walker *walker = &cw->seats[seat].nav.walker;
    const int32_t x = seat == override_seat ? ox : walker->x;
    const int32_t y = seat == override_seat ? oy : walker->y;
    const int32_t z = seat == override_seat ? oz : walker->z;
    if (!rvn_coop_world_in_view(cw, cam_x, cam_y, x, y, z))
      return -1;
  }

  *out_cx = cam_x;
  *out_cy = cam_y;
  return 0;
}

int rvn_coop_world_solve_camera(struct rvn_coop_world *cw)
{
  if (!cw)
    return -1;

  if (solve_camera_for(cw, RVN_SEAT_NONE, 0, 0, 0, &cw->cam_x, &cw->cam_y)) {
    cw->cam_frozen = 1;
    cw->split = 1;
    cw->split_tick = cw->tick;
    return -1;
  }

  cw->split = 0;
  return 0;
}

static int spawn_world_seat(struct rvn_coop_world *cw,
                            const struct rvn_walkmap *wm, uint8_t seat,
                            int32_t level, int32_t spawn_x, int32_t spawn_y,
                            int32_t spawn_z)
{
  static const int32_t offsets[][2] = {
    {0, 0}, {-16, 0}, {16, 0}, {0, 16}, {0, -16},
    {-16, 16}, {16, -16}, {16, 16}
  };
  struct rvn_coop_seat *player = &cw->seats[seat];
  for (size_t i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
    const int64_t x = (int64_t)spawn_x + offsets[i][0];
    const int64_t y = (int64_t)spawn_y + offsets[i][1];
    if (x < INT32_MIN || x > INT32_MAX || y < INT32_MIN || y > INT32_MAX)
      continue;

    if (rvn_nav_spawn(&player->nav, wm, level, (int32_t)x, (int32_t)y,
                      spawn_z, 1) != RVN_WALK_OK &&
        rvn_nav_spawn(&player->nav, wm, level, (int32_t)x, (int32_t)y,
                      spawn_z, 0) != RVN_WALK_OK)
      continue;

    uint8_t other;
    for (other = 0; other < seat; other++) {
      const struct rvn_coop_seat *prev = &cw->seats[other];
      if (prev->active && prev->nav.walker.x == player->nav.walker.x &&
          prev->nav.walker.y == player->nav.walker.y)
        break;
    }
    if (other != seat)
      continue;
    return 0;
  }
  return -1;
}

int rvn_coop_world_begin(struct rvn_coop_world *cw, const struct rvn_walkmap *wm,
                         int32_t level, int32_t spawn_x, int32_t spawn_y,
                         int32_t spawn_z, uint8_t seat_mask, int32_t vw,
                         int32_t vh, int32_t actor_bx, int32_t actor_by)
{
  struct rvn_coop_world fresh = {
    .owner = RVN_SEAT_NONE, .pend_from = RVN_SEAT_NONE, .pend_to = RVN_SEAT_NONE,
    .vw = vw, .vh = vh, .actor_bx = actor_bx, .actor_by = actor_by
  };
  int64_t left, top, right, bottom;

  seat_mask &= 0x0Fu;
  if (!cw || !wm || !seat_mask ||
      !world_view_bounds(&fresh, &left, &top, &right, &bottom))
    return -1;

  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++) {
    if (!(seat_mask & (1u << seat)))
      continue;

    struct rvn_coop_seat *player = &fresh.seats[seat];
    if (spawn_world_seat(&fresh, wm, seat, level, spawn_x, spawn_y, spawn_z))
      return -1;

    player->active = player->connected = player->alive = 1;
    player->hp = player->max_hp = 25;
    player->stamina = player->max_stamina = 75;
    player->mana = player->max_mana = 25;
    if (fresh.owner == RVN_SEAT_NONE)
      fresh.owner = fresh.host = seat;
  }

  fresh.on = 1;
  *cw = fresh;
  return rvn_coop_world_solve_camera(cw);
}

static int world_seat_eligible(const struct rvn_coop_world *cw, uint8_t seat)
{
  return seat < RVN_COOP_PLAYERS && cw->seats[seat].active &&
         cw->seats[seat].connected && cw->seats[seat].alive;
}

void rvn_coop_world_policy(struct rvn_coop_world *cw)
{
  if (!cw || !cw->on)
    return;

  cw->tick++;
  cw->owner_transition = 0;
  if (cw->paused || !world_seat_eligible(cw, cw->owner)) {
    cw->paused = 1;
    for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++) {
      if (world_seat_eligible(cw, seat)) {
        cw->owner = seat;
        cw->paused = 0;
        cw->owner_transition = 1;
        break;
      }
    }
  }

  if (cw->pend_to != RVN_SEAT_NONE) {
    const int valid = !cw->paused && cw->pend_from == cw->owner &&
                      cw->pend_to != cw->owner &&
                      world_seat_eligible(cw, cw->pend_to);
    if (valid && cw->pend_accept) {
      cw->owner = cw->pend_to;
      cw->owner_transition = 1;
    }
    if (!valid || cw->pend_accept) {
      cw->pend_from = RVN_SEAT_NONE;
      cw->pend_to = RVN_SEAT_NONE;
      cw->pend_accept = 0;
    }
  }
  cw->cam_frozen = cw->paused || cw->owner_transition;
}

void rvn_coop_world_hash(const struct rvn_coop_world *cw, struct rvn_hash *hs)
{
  if (!cw || !hs)
    return;

  const uint8_t flags[] = {
    cw->on, cw->owner, cw->host, cw->cam_frozen, cw->paused, cw->split,
    cw->pend_from, cw->pend_to, cw->pend_accept, cw->owner_transition
  };
  rvn_hash_bytes(hs, flags, sizeof flags);
  rvn_hash_u32(hs, (uint32_t)cw->vw);
  rvn_hash_u32(hs, (uint32_t)cw->vh);
  rvn_hash_u32(hs, (uint32_t)cw->zoom_shift);
  rvn_hash_u32(hs, (uint32_t)cw->cam_x);
  rvn_hash_u32(hs, (uint32_t)cw->cam_y);
  rvn_hash_u32(hs, (uint32_t)cw->actor_bx);
  rvn_hash_u32(hs, (uint32_t)cw->actor_by);
  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++) {
    const struct rvn_coop_seat *player = &cw->seats[seat];
    const uint8_t status[] = {player->active, player->connected, player->alive};

    rvn_hash_bytes(hs, status, sizeof status);
    rvn_nav_hash(&player->nav, hs);
    rvn_hash_u32(hs, (uint32_t)player->hp);
    rvn_hash_u32(hs, (uint32_t)player->max_hp);
    rvn_hash_u32(hs, (uint32_t)player->stamina);
    rvn_hash_u32(hs, (uint32_t)player->max_stamina);
    rvn_hash_u32(hs, (uint32_t)player->mana);
    rvn_hash_u32(hs, (uint32_t)player->max_mana);
    rvn_hash_u32(hs, player->leash_alters);
  }
  rvn_hash_u64(hs, cw->tick);
  rvn_hash_u64(hs, cw->split_tick);
}

uint64_t rvn_coop_world_digest(const struct rvn_coop_world *cw)
{
  if (!cw)
    return 0;

  struct rvn_hash hs;
  rvn_hash_init(&hs);
  rvn_coop_world_hash(cw, &hs);
  return rvn_hash_digest(&hs);
}

static int seat_feasible(const struct rvn_coop_world *cw, uint8_t seat,
                         int32_t x, int32_t y, int32_t z)
{
  if (!cw->cam_frozen && seat == cw->owner) {
    int32_t cx, cy;
    return solve_camera_for(cw, seat, x, y, z, &cx, &cy) == 0;
  }
  return rvn_coop_world_in_view(cw, cw->cam_x, cw->cam_y, x, y, z);
}

static uint64_t abs_diff(int32_t a, int32_t b)
{
  const int64_t d = (int64_t)a - b;
  return d < 0 ? (uint64_t)(-d) : (uint64_t)d;
}

static uint64_t distance2(int32_t ax, int32_t ay, int32_t bx, int32_t by)
{
  const uint64_t dx = abs_diff(ax, bx);
  const uint64_t dy = abs_diff(ay, by);
  const uint64_t x2 = dx * dx, y2 = dy * dy;
  return x2 > UINT64_MAX - y2 ? UINT64_MAX : x2 + y2;
}

static uint64_t planar_distance2(const struct rvn_walker *a,
                                 const struct rvn_walker *b)
{
  return distance2(a->x, a->y, b->x, b->y);
}

/* Index zero is the requested vector, followed by its four projections. */
static void leash_directions(int32_t x, int32_t y, int32_t dirs[5][2])
{
  const int32_t u = (int32_t)(((int64_t)x - y) / 2);
  const int32_t v = (int32_t)(((int64_t)x + y) / 2);
  const int32_t projected[5][2] = {{x, y}, {u, -u}, {v, v}, {x, 0}, {0, y}};
  memcpy(dirs, projected, sizeof projected);
}

int rvn_coop_world_step_seat(struct rvn_coop_world *cw,
                             const struct rvn_walkmap *wm, uint8_t seat,
                             int32_t move_x, int32_t move_y, int32_t speed)
{
  if (!cw || !cw->on || !wm || !world_seat_eligible(cw, seat))
    return -1;
  if (speed <= 0)
    return speed < 0 ? -1 : 0;
  if (cw->paused)
    return 0;

  struct rvn_coop_seat *s = &cw->seats[seat];
  const struct rvn_nav_actor old = s->nav;
  struct rvn_nav_actor full = old;
  rvn_nav_step(&full, wm, move_x, move_y, speed);
  if (!planar_distance2(&full.walker, &old.walker) ||
      seat_feasible(cw, seat, full.walker.x, full.walker.y, full.walker.z)) {
    s->nav = full;
    return 0;
  }

  struct rvn_nav_actor best = old;
  best.facing = full.facing;
  best.moving = 0;
  best.anim_tick = 0;
  uint64_t best_dist = 0;
  int32_t dirs[5][2];
  const int32_t x = (int32_t)clamp_camera_axis(move_x, -RVN_NAV_AXIS_MAX,
                                               RVN_NAV_AXIS_MAX);
  const int32_t y = (int32_t)clamp_camera_axis(move_y, -RVN_NAV_AXIS_MAX,
                                               RVN_NAV_AXIS_MAX);
  /* Nav axes are screen axes, so the single-axis inputs give world x == -y
   * and x == y. The diagonal inputs give single-axis world movement. */
  leash_directions(x, y, dirs);
  for (size_t i = 0; i < 5; i++) {
    if (i && !dirs[i][0] && !dirs[i][1])
      continue;
    int32_t lo = 1, hi = speed - (i == 0);
    while (lo <= hi) {
      const int32_t mid = lo + (hi - lo) / 2;
      struct rvn_nav_actor candidate = old;
      rvn_nav_step(&candidate, wm, dirs[i][0], dirs[i][1], mid);
      const struct rvn_walker *w = &candidate.walker;
      const uint64_t dist = planar_distance2(w, &old.walker);
      if (dist && !seat_feasible(cw, seat, w->x, w->y, w->z)) {
        hi = mid - 1;
      } else {
        if (dist > best_dist) {
          best = candidate;
          best_dist = dist;
        }
        if (mid == hi)
          break;
        lo = mid + 1;
      }
    }
  }
  s->nav = best;
  s->leash_alters++;
  return 0;
}

int rvn_coop_world_displace(struct rvn_coop_world *cw,
                            const struct rvn_walkmap *wm, uint8_t seat,
                            int32_t dx, int32_t dy)
{
  if (!cw || !cw->on || !wm || seat >= RVN_COOP_PLAYERS || !cw->seats[seat].active)
    return -1;
  if (!dx && !dy)
    return 0;

  struct rvn_coop_seat *s = &cw->seats[seat];
  const struct rvn_walker old = s->nav.walker;
  struct rvn_walker w = old;
  rvn_walker_step(&w, wm, dx, dy);
  if (!planar_distance2(&w, &old))
    return 0;
  if (seat_feasible(cw, seat, w.x, w.y, w.z)) {
    s->nav.walker = w;
    return 0;
  }

  uint64_t best_dist = 0;
  int32_t dirs[5][2];
  leash_directions(dx, dy, dirs);
  for (size_t i = 0; i < 5; i++) {
    if (!dirs[i][0] && !dirs[i][1])
      continue;
    int32_t lo = 1, hi = 16 - (i == 0);
    while (lo <= hi) {
      const int32_t k = lo + (hi - lo) / 2;
      w = old;
      rvn_walker_step(&w, wm, (int32_t)((int64_t)dirs[i][0] * k / 16),
                      (int32_t)((int64_t)dirs[i][1] * k / 16));
      const uint64_t dist = planar_distance2(&w, &old);
      if (dist && !seat_feasible(cw, seat, w.x, w.y, w.z)) {
        hi = k - 1;
      } else {
        lo = k + 1;
        if (dist > best_dist) {
          s->nav.walker = w;
          best_dist = dist;
        }
      }
    }
  }
  s->leash_alters++;
  return 0;
}

int rvn_coop_world_try_exit(struct rvn_coop_world *cw,
                            const struct rvn_world *world,
                            const struct rvn_catalog *catalog,
                            const struct rvn_walkmap *dest_wm, int32_t max_dist,
                            const struct rvn_catalog_exit **out_exit)
{
  if (!cw || !cw->on || cw->paused || !world || !catalog || !dest_wm ||
      max_dist <= 0 || cw->owner >= RVN_COOP_PLAYERS)
    return 0;

  struct rvn_nav_actor probe = cw->seats[cw->owner].nav;
  const struct rvn_catalog_exit *exit_def;
  if (!rvn_nav_try_exit(&probe, world, catalog, max_dist, &exit_def))
    return 0;

  const struct rvn_world_entity *ent = &world->entities[probe.target_entity];
  const uint64_t radius = (uint64_t)(2LL * max_dist);
  const uint64_t limit = radius * radius;
  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++) {
    if (!world_seat_eligible(cw, seat))
      continue;

    const struct rvn_nav_actor *nav = &cw->seats[seat].nav;
    if (nav->level != probe.level ||
        distance2(nav->walker.x, nav->walker.y, ent->x, ent->y) > limit)
      return 0;
  }

  struct rvn_coop_world staged = *cw;
  uint8_t active_mask = 0;
  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++) {
    if (staged.seats[seat].active)
      active_mask |= (uint8_t)(1u << seat);
    staged.seats[seat].active = 0;
  }
  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++) {
    if (!(active_mask & (1u << seat)))
      continue;
    if (spawn_world_seat(&staged, dest_wm, seat, exit_def->level,
                         exit_def->x, exit_def->y, exit_def->z))
      return 0;
    staged.seats[seat].active = 1;
  }
  staged.seats[cw->owner].nav.target_entity = RVN_NAV_TARGET_NONE;
  if (rvn_coop_world_solve_camera(&staged) || staged.split)
    return 0;

  *cw = staged;
  if (out_exit)
    *out_exit = exit_def;
  return 1;
}
