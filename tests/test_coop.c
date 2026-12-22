/* SPDX-License-Identifier: GPL-3.0-or-later */
/* L0-6 coop gate: shared-screen camera-owner policy, screen-boundary guard
 * (leash math, wall/door clipping, leader-waits), per-player HUD slots and
 * the deterministic folding of the whole session state into the sim digest
 * (D-003d, MASTER-PLAN §5, F-042). Pure coop-math tests use the coop API
 * directly (no jitter); pipeline tests go through rvn_sim. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "core/core.h"
#include "input/input.h"
#include "sim/catalog.h"
#include "sim/coop.h"
#include "sim/sim.h"
#include "sim/walkmap.h"
#include "sim/world.h"

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                      \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
      return 1;                                                        \
    }                                                                  \
  } while (0)

#define VIEW_W 640
#define VIEW_H 480

/* Base config: two eligible seats near the middle of an open L0 world,
 * actor envelope 8x12, no geometry. Owner-anchored camera lands centered. */
static struct rvn_coop mk_cfg(void)
{
  struct rvn_coop c;

  memset(&c, 0, sizeof c);
  c.view.w = VIEW_W;
  c.view.h = VIEW_H;
  c.actor.bx = 8;
  c.actor.by = 12;
  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++) {
    c.p[seat].active = seat < 2;
    c.p[seat].alive = 1;
    c.p[seat].connected = 1;
    c.p[seat].x = 1000;
    c.p[seat].y = 1000;
  }
  return c;
}

static struct rvn_cmd cmd(uint8_t seat, uint8_t action, uint8_t edge, int16_t v);

static int test_view_and_hud(void)
{
  struct rvn_coop c = mk_cfg();

  {
    struct rvn_coop base = mk_cfg();

    CHECK(rvn_coop_begin(&c, &base) == 0);
  }
  /* Fixed safe rectangle: screen eroded by the max HUD reservation, both
   * axes — the leash can never reach under a HUD panel or dialog. */
  for (uint8_t seat = 0; seat < RVN_COOP_PLAYERS; seat++) {
    struct rvn_coop_rect r;

    CHECK(rvn_coop_hud_slot(&c, seat, &r) == 0);
    CHECK(r.y0 == VIEW_H - RVN_COOP_HUD_MARGIN && r.y1 == VIEW_H - 1);
    if (seat > 0) {
      struct rvn_coop_rect prev;

      rvn_coop_hud_slot(&c, seat - 1, &prev);
      CHECK(prev.x1 + 1 == r.x0); /* ordered, disjoint, gapless */
    }
  }
  {
    struct rvn_coop_rect r0, r3;

    rvn_coop_hud_slot(&c, 0, &r0);
    rvn_coop_hud_slot(&c, 3, &r3);
    CHECK(r0.x0 == 0 && r3.x1 == VIEW_W - 1);
    CHECK(rvn_coop_hud_slot(&c, RVN_COOP_PLAYERS, &r0) == -1);
  }
  /* Bit-exact u32<->i32 round trip, wrap-around included. */
  CHECK(rvn_coop_pos_from_u32(0xFFFFFFFFu) == -1);
  CHECK(rvn_coop_pos_to_u32(-1) == 0xFFFFFFFFu);
  CHECK(rvn_coop_pos_to_u32(rvn_coop_pos_from_u32(0x80000000u)) == 0x80000000u);
  return 0;
}

static int test_begin_owner_and_pull_in(void)
{
  struct rvn_coop cfg = mk_cfg();
  struct rvn_coop c;

  cfg.p[1].x = 1000 + VIEW_W; /* far outside the owner-anchored view */
  CHECK(rvn_coop_begin(&c, &cfg) == 0);
  CHECK(c.on && c.owner == 0 && c.host == 0); /* host's first living seat */
  CHECK(c.view.cam_x == 1000 - VIEW_W / 2);
  CHECK(c.view.cam_y == 1000 - VIEW_H / 2);
  /* First-spawn invariant: the far player is pulled to the view edge by the
   * ordinary sweep and the pull is logged as a leash alter (§5.3). */
  CHECK(c.p[1].x == c.view.cam_x + (VIEW_W - 1 - RVN_COOP_HUD_MARGIN) - 8);
  CHECK(c.p[1].y == 1000);
  CHECK(c.p[1].alters == 1);
  CHECK(c.p[0].alters == 0);
  /* Nobody eligible => begin refuses: the caller owns admission order. */
  {
    struct rvn_coop dead = mk_cfg();

    dead.p[0].alive = dead.p[1].alive = 0;
    CHECK(rvn_coop_begin(&c, &dead) == -1);
  }
  return 0;
}

static int test_leash_math(void)
{
  struct rvn_coop c;
  uint32_t alters0;

  {
    struct rvn_coop base = mk_cfg();

    CHECK(rvn_coop_begin(&c, &base) == 0);
  }
  /* Non-owner walks hard right: the outward X component dies at the eroded
   * view edge, the tangential Y component is fully retained (§5.3). */
  CHECK(rvn_coop_sweep(&c, 1, 5000, 37) == 0);
  CHECK(c.p[1].x == c.view.cam_x + (VIEW_W - 1 - RVN_COOP_HUD_MARGIN) - 8);
  CHECK(c.p[1].y == 1037);
  CHECK(c.p[1].alters == 1);
  alters0 = c.p[0].alters;
  /* Pressing further outward while already AT the edge: the requested
   * trajectory is altered again (motion reduced to zero) — one log entry
   * per altered tick, and the player is never stuck when tangential input
   * returns. */
  CHECK(rvn_coop_sweep(&c, 1, 100, 0) == 0);
  CHECK(c.p[1].x == c.view.cam_x + (VIEW_W - 1 - RVN_COOP_HUD_MARGIN) - 8);
  CHECK(c.p[1].alters == 2);
  /* Wall contact is ordinary collision, NOT a leash alter (§5.3 log). */
  c.wall[0].x0 = 1100;
  c.wall[0].y0 = 950;
  c.wall[0].x1 = 1120;
  c.wall[0].y1 = 1050;
  c.walls = 1;
  CHECK(rvn_coop_sweep(&c, 0, 200, 0) == 0);
  CHECK(c.p[0].x == 1100 - 1 - 8); /* stopped 1px before the face */
  CHECK(c.p[0].alters == alters0);
  /* Diagonal into the face: blocked component stops, tangential survives
   * and never teleports through the geometry. */
  CHECK(rvn_coop_sweep(&c, 0, 200, 60) == 0);
  CHECK(c.p[0].x == 1091);
  CHECK(c.p[0].y == 1060);
  CHECK(rvn_coop_sweep(&c, 0, 0, 60) == 0); /* beside the wall: free again */
  CHECK(c.p[0].y == 1120);
  CHECK(c.p[0].alters == alters0);
  /* Displacement (knockback) obeys the same invariant: hurled down the view
   * clear of the wall, clipped at the bottom edge and counted — identical
   * entry point (§5.3). (Leftward knock would correctly stop at the wall's
   * right face — collision, not leash.) */
  CHECK(rvn_coop_displace(&c, 1, 0, 9000) == 0);
  CHECK(c.p[1].y == c.view.cam_y + (VIEW_H - 1 - RVN_COOP_HUD_MARGIN) - 12);
  CHECK(c.p[1].x == 1263);
  CHECK(c.p[1].alters == 3);
  /* Inactive seat: refused, no state change. */
  CHECK(rvn_coop_sweep(&c, 2, 10, 10) == -1);
  return 0;
}

static int test_owner_waits(void)
{
  struct rvn_coop c;

  /* Owner strides right while seat 1 stands still: the camera clamps to the
   * feasible set (keeping BOTH visible), and the OWNER is then constrained
   * by the shared view too — the leading player waits (§5.3/§5.4). */
  {
    struct rvn_coop base = mk_cfg();

    CHECK(rvn_coop_begin(&c, &base) == 0);
  }
  c.p[1].x = 700;
  rvn_coop_tick(&c);
  {
    const int64_t hi = (int64_t)c.view.cam_x + (VIEW_W - 1 - RVN_COOP_HUD_MARGIN) - 8;

    CHECK(!c.cam_frozen && !c.split);
    CHECK(c.view.cam_x == 700 - RVN_COOP_HUD_MARGIN - 8 + 0); /* clamped: p1 at the left feasibility edge */
    CHECK(rvn_coop_sweep(&c, 0, 4000, 0) == 0);
    CHECK(c.p[0].x == hi); /* owner stopped at the right view edge */
    CHECK(c.p[0].alters == 1);
  }
  return 0;
}

static int test_transfer_policy(void)
{
  struct rvn_coop cfg = mk_cfg();
  struct rvn_coop c;

  cfg.p[2].active = 1;
  CHECK(rvn_coop_begin(&c, &cfg) == 0);
  CHECK(c.owner == 0 && c.host == 0);
  /* Only the owner requests; ineligible targets are refused. */
  CHECK(rvn_coop_transfer_request(&c, 3) == -1); /* inactive seat */
  c.p[2].alive = 0;
  CHECK(rvn_coop_transfer_request(&c, 2) == -1); /* dead seat */
  CHECK(c.pend_to == RVN_SEAT_NONE);
  c.p[2].alive = 1;
  CHECK(rvn_coop_transfer_request(&c, 2) == 0);
  CHECK(c.pend_from == 0 && c.pend_to == 2 && !c.pend_accept);
  /* Accept from anyone but the recipient is refused. */
  CHECK(rvn_coop_transfer_accept(&c, 1) == -1);
  CHECK(rvn_coop_transfer_accept(&c, 2) == 0);
  /* Applied strictly at the tick boundary — not before. */
  CHECK(c.owner == 0);
  rvn_coop_tick(&c);
  CHECK(c.owner == 2 && c.host == 0); /* host rights never move (§5.2) */
  CHECK(c.pend_to == RVN_SEAT_NONE);
  /* A pending request SURVIVES boundaries until accepted (gate finding:
   * request and accept may land in different ticks). */
  CHECK(rvn_coop_transfer_request(&c, 0) == 0);
  rvn_coop_tick(&c);
  CHECK(c.owner == 2 && c.pend_to == 0); /* still pending after a boundary */
  CHECK(rvn_coop_transfer_accept(&c, 0) == 0);
  rvn_coop_tick(&c);
  CHECK(c.owner == 0 && c.pend_to == RVN_SEAT_NONE);
  /* Transition tick freezes the camera; the new owner's follow starts on
   * the NEXT tick (gate finding: same-tick follow). */
  CHECK(c.cam_frozen);
  CHECK(c.view.cam_x == 1000 - VIEW_W / 2);
  CHECK(rvn_coop_sweep(&c, 0, 300, 0) == 0);
  rvn_coop_tick(&c);
  CHECK(c.view.cam_x != 1000 - VIEW_W / 2); /* follow resumed */
  /* Stale requests are dropped once the requester loses ownership. */
  CHECK(rvn_coop_transfer_request(&c, 1) == 0);
  CHECK(rvn_coop_set_alive(&c, 0, 0) == 0);
  rvn_coop_tick(&c);
  CHECK(c.pend_to == RVN_SEAT_NONE && c.owner == 1);
  return 0;
}

/* Regression coverage for the pre-commit gate findings (gpt-6.1-sol). */
static int test_gate_hardening(void)
{
  struct rvn_coop c;
  struct rvn_coop bad;

  /* Unvalidated table sizes are rejected at begin — no out-of-bounds reads
   * in sweep/hash/door paths later. */
  bad = mk_cfg();
  bad.walls = RVN_COOP_WALLS_MAX + 1;
  CHECK(rvn_coop_begin(&c, &bad) == -1);
  bad = mk_cfg();
  bad.doors = RVN_COOP_DOORS_MAX + 1;
  CHECK(rvn_coop_begin(&c, &bad) == -1);
  /* A view too small for the eroded feasible rectangle is rejected. */
  bad = mk_cfg();
  bad.view.w = 2 * RVN_COOP_HUD_MARGIN;
  CHECK(rvn_coop_begin(&c, &bad) == -1);
  /* Extreme envelopes overflow no arithmetic while being rejected. */
  bad = mk_cfg();
  bad.actor.bx = INT32_MAX;
  CHECK(rvn_coop_begin(&c, &bad) == -1);
  /* Spawning inside solid geometry is rejected — an embedded player could
   * exit through a wall face (gate finding). */
  bad = mk_cfg();
  bad.wall[0].x0 = 990;
  bad.wall[0].y0 = 900;
  bad.wall[0].x1 = 1100;
  bad.wall[0].y1 = 1100;
  bad.walls = 1; /* seat 1 spawns inside this wall */
  CHECK(rvn_coop_begin(&c, &bad) == -1);
  /* An owner spawn whose centered camera is not representable (wrap-edge
   * positions) is rejected — no saturated camera outside the safe rect. */
  bad = mk_cfg();
  bad.p[0].x = INT32_MIN;
  CHECK(rvn_coop_begin(&c, &bad) == -1);
  bad = mk_cfg();
  bad.p[0].y = INT32_MIN; /* only the lower wrap edge can underflow the
                           * centered camera — upper spawns stay inside */
  CHECK(rvn_coop_begin(&c, &bad) == -1);
  /* Zero displacement on an axis NEVER moves it: a stationary player left
   * of the view with a wall between cannot be clamped through the wall by
   * a sweep on the other axis. */
  {
    struct rvn_coop cfg = mk_cfg();

    cfg.wall[0].x0 = 1300;
    cfg.wall[0].y0 = 900;
    cfg.wall[0].x1 = 1330;
    cfg.wall[0].y1 = 1100;
    cfg.walls = 1;
    CHECK(rvn_coop_begin(&c, &cfg) == 0);
    c.p[1].x = 1400; /* script-set: outside V, wall in between */
    CHECK(rvn_coop_sweep(&c, 1, 0, 50) == 0);
    CHECK(c.p[1].x == 1400 && c.p[1].y == 1050);
    /* Pressing further OUT (dx=+1) must hold position — a direction-
     * reversing view clamp would jump the player to the far edge straight
     * through the closed wall (gate finding). */
    CHECK(rvn_coop_sweep(&c, 1, 1, 0) == 0);
    CHECK(c.p[1].x == 1400);
    /* Pulling left: the wall refuses the leash pull — contact, no alter,
     * still outside the view but never inside the geometry. */
    CHECK(rvn_coop_sweep(&c, 1, -1000, 0) == 0);
    CHECK(c.p[1].x == 1330 + 1 + 8);
    CHECK(c.p[1].alters == 0);
  }
  /* Extreme int64 displacements saturate instead of overflowing (UBSan
   * gate would trap on the old pos + d). */
  {
    struct rvn_coop base = mk_cfg();

    CHECK(rvn_coop_begin(&c, &base) == 0);
  }
  CHECK(rvn_coop_displace(&c, 0, INT64_MAX, 0) == 0);
  CHECK(c.p[0].x == c.view.cam_x + (VIEW_W - 1 - RVN_COOP_HUD_MARGIN) - 8);
  CHECK(rvn_coop_displace(&c, 0, INT64_MIN, 0) == 0);
  CHECK(c.p[0].x == c.view.cam_x + RVN_COOP_HUD_MARGIN + 8);
  return 0;
}

/* Session pause at pipeline level: the world update freezes while no seat
 * is eligible to own the camera and resumes at the recovery boundary. */
static int test_sim_pause_freeze(void)
{
  struct rvn_sim s;
  struct rvn_coop cfg = mk_cfg();
  struct rvn_cmd c0, c1;
  uint32_t x0;
  uint64_t rng0;

  rvn_sim_init(&s, RVN_SIM_SEED_DEFAULT);
  c0 = cmd(0, RVN_ACT_MOVE_X, RVN_EDGE_HOLD, 0);
  c1 = cmd(1, RVN_ACT_MOVE_Y, RVN_EDGE_HOLD, 0);
  CHECK(rvn_sim_cmd(&s, &c0) == 0);
  CHECK(rvn_sim_cmd(&s, &c1) == 0);
  CHECK(rvn_sim_coop_start(&s, &cfg) == 0);
  CHECK(rvn_sim_coop_alive(&s, 0, 0) == 0);
  rvn_sim_tick(&s);
  CHECK(s.coop.owner == 1 && !s.coop.paused); /* successor took over */
  CHECK(rvn_sim_coop_alive(&s, 1, 0) == 0);
  rvn_sim_tick(&s);
  CHECK(s.coop.paused);
  c0 = cmd(0, RVN_ACT_MOVE_X, RVN_EDGE_HOLD, 40);
  CHECK(rvn_sim_cmd(&s, &c0) == 0);
  rvn_sim_tick(&s);
  x0 = s.m[0].x;
  rng0 = s.rng.state;
  rvn_sim_tick(&s);
  /* Frozen world: no movement, no RNG draws, no cooldown burn (gate
   * finding: paused sessions kept integrating). */
  CHECK(s.m[0].x == x0 && s.rng.state == rng0);
  CHECK(s.m[0].attack_cd == 0 && s.m[0].attacks == 0);
  CHECK(rvn_sim_coop_alive(&s, 1, 1) == 0);
  rvn_sim_tick(&s); /* recovery boundary */
  CHECK(!s.coop.paused && s.coop.owner == 1);
  rvn_sim_tick(&s);
  CHECK(s.m[0].x != x0); /* movement resumed under the leash */
  return 0;
}

static int test_death_pause_and_recovery(void)
{
  struct rvn_coop c;

  {
    struct rvn_coop base = mk_cfg();

    CHECK(rvn_coop_begin(&c, &base) == 0);
  }
  /* Owner death: camera freezes for the resolution tick, then the lowest-ID
   * eligible seat owns it (§5.2). */
  CHECK(rvn_coop_set_alive(&c, 0, 0) == 0);
  rvn_coop_tick(&c);
  CHECK(c.owner == 1 && !c.paused);
  /* Last eligible seat gone: the session pauses, camera stays frozen. */
  CHECK(rvn_coop_set_alive(&c, 1, 0) == 0);
  rvn_coop_tick(&c);
  CHECK(c.paused && c.cam_frozen);
  /* The guard never switches off while paused: sweeps still clip. */
  CHECK(rvn_coop_sweep(&c, 0, 4000, 0) == 0);
  CHECK(c.p[0].x == c.view.cam_x + (VIEW_W - 1 - RVN_COOP_HUD_MARGIN) - 8);
  /* Revive: un-pauses at the tick boundary with the reviver owning. */
  CHECK(rvn_coop_set_alive(&c, 0, 1) == 0);
  rvn_coop_tick(&c);
  CHECK(!c.paused && c.owner == 0);
  CHECK(rvn_coop_set_alive(&c, RVN_COOP_PLAYERS, 1) == -1);
  return 0;
}

static int test_doors_and_split(void)
{
  struct rvn_coop cfg = mk_cfg();
  struct rvn_coop c;
  int32_t before0, before1;

  cfg.p[1].x = 1000; /* both together at the door line */
  cfg.door[0].r.x0 = 1100;
  cfg.door[0].r.y0 = 900;
  cfg.door[0].r.x1 = 1110;
  cfg.door[0].r.y1 = 1100;
  cfg.door[0].open = 1;
  cfg.doors = 1;
  CHECK(rvn_coop_begin(&c, &cfg) == 0);
  /* Open door: passable — collision only applies while closed. */
  CHECK(rvn_coop_sweep(&c, 0, 108, 0) == 0);
  CHECK(c.p[0].x == 1108); /* standing in the door frame */
  /* A door never closes onto a body (§5.4). */
  CHECK(rvn_coop_door_set(&c, 0, 0) == -1);
  CHECK(c.door[0].open);
  CHECK(rvn_coop_sweep(&c, 0, -100, 0) == 0); /* step back out of the frame */
  CHECK(rvn_coop_door_set(&c, 0, 0) == 0);
  /* Closed door blocks with ordinary collision semantics. */
  CHECK(rvn_coop_sweep(&c, 0, 260, 0) == 0);
  CHECK(c.p[0].x == 1100 - 1 - 8);
  CHECK(rvn_coop_door_set(&c, 1, 1) == -1); /* bad index */
  CHECK(rvn_coop_door_set(&c, 0, 1) == 0);
  CHECK(rvn_coop_sweep(&c, 0, 60, 0) == 0); /* cross beyond the frame */
  CHECK(c.p[0].x == 1151);
  CHECK(rvn_coop_door_set(&c, 0, 0) == 0); /* close behind, nobody inside */
  /* Scripted separation (§5.4): walking apart cannot break the shared view
   * — the leash caps the span — so infeasibility arises from SCRIPTED
   * displacement. The world layer (here: the test, standing in for the
   * script scheduler) teleports the leader far away; the coop layer must
   * detect the split, never regroup by teleport or dragging. */
  c.p[0].x += 2000;
  before0 = c.p[0].x;
  before1 = c.p[1].x;
  rvn_coop_tick(&c);
  CHECK(c.split && c.split_tick == c.tick && c.cam_frozen);
  CHECK(c.p[0].x == before0 && c.p[1].x == before1); /* no regroup teleport */
  /* The script returns the leader (original-valid destination) and reopens:
   * the shared view recovers at the next boundary. */
  c.p[0].x = 1060;
  CHECK(rvn_coop_door_set(&c, 0, 1) == 0);
  CHECK(rvn_coop_sweep(&c, 1, 10, 0) == 0);
  rvn_coop_tick(&c);
  CHECK(!c.split);
  return 0;
}

/* --- Pipeline level: the guard inside the deterministic sim ---------------- */

static struct rvn_cmd cmd(uint8_t seat, uint8_t action, uint8_t edge, int16_t v)
{
  struct rvn_cmd c;

  memset(&c, 0, sizeof c);
  c.seat = seat;
  c.action = action;
  c.edge = edge;
  c.value = v;
  return c;
}

static int sim_coop_run(struct rvn_sim *s, uint64_t seed, int walls,
                        int transfer)
{
  struct rvn_coop cfg = mk_cfg();

  rvn_sim_init(s, seed);
  {
    struct rvn_cmd c0 = cmd(0, RVN_ACT_MOVE_X, RVN_EDGE_HOLD, 0);
    struct rvn_cmd c1 = cmd(1, RVN_ACT_MOVE_Y, RVN_EDGE_HOLD, 0);

    CHECK(rvn_sim_cmd(s, &c0) == 0);
    CHECK(rvn_sim_cmd(s, &c1) == 0);
  }
  cfg.p[1].x = 760; /* inside the shared view, left of the owner */
  if (walls) {
    cfg.wall[0].x0 = 1400;
    cfg.wall[0].y0 = 800;
    cfg.wall[0].x1 = 1420;
    cfg.wall[0].y1 = 1200;
    cfg.walls = 1;
  }
  CHECK(rvn_sim_coop_start(s, &cfg) == 0);
  CHECK(s->coop.on && s->coop.owner == 0);
  if (transfer) {
    CHECK(rvn_sim_coop_transfer(s, 1, 2) == -1); /* non-owner refused */
    CHECK(rvn_sim_coop_transfer(s, 0, 1) == 0);
    CHECK(rvn_sim_coop_transfer(s, 1, 1) == 0); /* recipient accepts */
  }
  {
    struct rvn_cmd mx = cmd(0, RVN_ACT_MOVE_X, RVN_EDGE_HOLD, 40);
    struct rvn_cmd my = cmd(1, RVN_ACT_MOVE_Y, RVN_EDGE_HOLD, 25);

    CHECK(rvn_sim_cmd(s, &mx) == 0);
    CHECK(rvn_sim_cmd(s, &my) == 0);
    for (int i = 0; i < 32; i++)
      rvn_sim_tick(s);
  }
  return 0;
}

static int test_sim_pipeline(void)
{
  struct rvn_sim a, b, c, d;
  uint64_t da;

  CHECK(sim_coop_run(&a, RVN_SIM_SEED_DEFAULT, 0, 0) == 0);
  CHECK(sim_coop_run(&b, RVN_SIM_SEED_DEFAULT, 0, 0) == 0);
  CHECK(sim_coop_run(&c, 0x1234, 0, 0) == 0);
  CHECK(sim_coop_run(&d, RVN_SIM_SEED_DEFAULT, 1, 0) == 0);
  /* Same seed + commands + coop config => identical trajectory digest. */
  CHECK(rvn_sim_digest(&a) == rvn_sim_digest(&b));
  /* Different seed (jitter stream) or world config => divergence, proving
   * the coop state is folded into the digest. */
  CHECK(rvn_sim_digest(&a) != rvn_sim_digest(&c));
  CHECK(rvn_sim_digest(&a) != rvn_sim_digest(&d));
  da = rvn_sim_digest(&a);
  /* Living invariant at pipeline level: both players stay inside the
   * eroded view of the final camera, whatever the jitter did. */
  {
    const int64_t lo_x = (int64_t)a.coop.view.cam_x + RVN_COOP_HUD_MARGIN + 8;
    const int64_t hi_x = (int64_t)a.coop.view.cam_x + (VIEW_W - 1 - RVN_COOP_HUD_MARGIN) - 8;
    const int64_t lo_y = (int64_t)a.coop.view.cam_y + RVN_COOP_HUD_MARGIN + 12;
    const int64_t hi_y = (int64_t)a.coop.view.cam_y + (VIEW_H - 1 - RVN_COOP_HUD_MARGIN) - 12;

    for (uint8_t seat = 0; seat < 2; seat++) {
      CHECK(a.coop.p[seat].x >= lo_x && a.coop.p[seat].x <= hi_x);
      CHECK(a.coop.p[seat].y >= lo_y && a.coop.p[seat].y <= hi_y);
      CHECK((uint32_t)a.m[seat].x == rvn_coop_pos_to_u32(a.coop.p[seat].x));
    }
    CHECK(!a.coop.split);
  }
  /* Owner-led movement actually moved right under the leash; the guard
   * engaged at least once on the trailing seat or the owner. */
  CHECK(a.m[0].x > 1000u);
  CHECK(a.coop.p[0].alters + a.coop.p[1].alters >= 1);
  /* Determinism after the snapshot: more identical ticks stay identical. */
  for (int i = 0; i < 8; i++) {
    rvn_sim_tick(&a);
    rvn_sim_tick(&b);
  }
  CHECK(rvn_sim_digest(&a) == rvn_sim_digest(&b));
  CHECK(da != 0);
  /* Camera hand-off through the command stream, end to end. */
  CHECK(sim_coop_run(&c, RVN_SIM_SEED_DEFAULT, 0, 1) == 0);
  CHECK(c.coop.owner == 1);
  CHECK(c.coop.host == 0);
  CHECK(rvn_sim_digest(&c) != rvn_sim_digest(&a));
  return 0;
}

/* Late admission (gate finding: post-begin seats moved without a leash):
 * a seat whose first command arrives after the session began joins the
 * shared view on that command, pulled in like a spawn and fully leashed
 * from its first tick. */
static int test_late_join_leashed(void)
{
  struct rvn_sim s;
  struct rvn_coop cfg = mk_cfg();
  struct rvn_cmd c0, c1;

  rvn_sim_init(&s, RVN_SIM_SEED_DEFAULT);
  c0 = cmd(0, RVN_ACT_MOVE_X, RVN_EDGE_HOLD, 0);
  CHECK(rvn_sim_cmd(&s, &c0) == 0);
  CHECK(rvn_sim_coop_start(&s, &cfg) == 0);
  CHECK(!s.coop.p[1].active); /* not a participant yet */
  c1 = cmd(1, RVN_ACT_MOVE_Y, RVN_EDGE_HOLD, 30);
  CHECK(rvn_sim_cmd(&s, &c1) == 0);
  CHECK(s.coop.p[1].active); /* joined on its first command */
  /* Joined from the mover position (0,0): pulled into the view, logged. */
  CHECK(s.coop.p[1].x == s.coop.view.cam_x + RVN_COOP_HUD_MARGIN + 8);
  CHECK(s.coop.p[1].y == s.coop.view.cam_y + RVN_COOP_HUD_MARGIN + 12);
  CHECK(s.coop.p[1].alters == 1);
  for (int i = 0; i < 16; i++)
    rvn_sim_tick(&s);
  /* Fully leashed: the late joiner stays inside the moving view and folds
   * into camera feasibility (no split). */
  CHECK(!s.coop.split);
  CHECK(s.coop.p[1].x >= (int64_t)s.coop.view.cam_x + RVN_COOP_HUD_MARGIN + 8);
  CHECK(s.coop.p[1].x <= (int64_t)s.coop.view.cam_x + (VIEW_W - 1 - RVN_COOP_HUD_MARGIN) - 8);
  CHECK(s.coop.p[1].y >= (int64_t)s.coop.view.cam_y + RVN_COOP_HUD_MARGIN + 12);
  CHECK(s.coop.p[1].y <= (int64_t)s.coop.view.cam_y + (VIEW_H - 1 - RVN_COOP_HUD_MARGIN) - 12);
  return 0;
}

/* Gate finding: a refused join must not open an unguarded legacy movement
 * path — the seat holds position until admission, then moves leashed. */
static int test_refused_join_holds(void)
{
  struct rvn_sim s;
  struct rvn_coop cfg = mk_cfg();
  struct rvn_cmd c0, c2;
  uint32_t held;

  rvn_sim_init(&s, RVN_SIM_SEED_DEFAULT);
  c0 = cmd(0, RVN_ACT_MOVE_X, RVN_EDGE_HOLD, 0);
  CHECK(rvn_sim_cmd(&s, &c0) == 0);
  CHECK(rvn_sim_coop_start(&s, &cfg) == 0);
  CHECK(rvn_sim_coop_alive(&s, 2, 0) == 0); /* ineligible before joining */
  c2 = cmd(2, RVN_ACT_MOVE_X, RVN_EDGE_HOLD, 77);
  CHECK(rvn_sim_cmd(&s, &c2) == 0);
  CHECK(!s.coop.p[2].active); /* join refused: dead seat */
  rvn_sim_tick(&s);
  held = s.m[2].x;
  CHECK(held == 0u); /* no legacy movement while unadmitted */
  rvn_sim_tick(&s);
  CHECK(s.m[2].x == held);
  /* Revive + any command admits the seat; movement resumes leashed. */
  CHECK(rvn_sim_coop_alive(&s, 2, 1) == 0);
  c2 = cmd(2, RVN_ACT_MOVE_Y, RVN_EDGE_HOLD, 0);
  CHECK(rvn_sim_cmd(&s, &c2) == 0);
  CHECK(s.coop.p[2].active);
  CHECK(s.coop.p[2].alters >= 1); /* spawn pull logged */
  rvn_sim_tick(&s);
  {
    const int64_t lo_x = (int64_t)s.coop.view.cam_x + RVN_COOP_HUD_MARGIN + 8;

    CHECK(s.coop.p[2].x >= lo_x); /* pulled inside, then leashed */
  }
  /* Negative envelopes are rejected at begin (inverted interval). */
  {
    struct rvn_coop bad = mk_cfg();
    struct rvn_coop c;

    bad.actor.by = -1;
    CHECK(rvn_coop_begin(&c, &bad) == -1);
  }
  /* Transfer target 256 must not truncate into seat 0 (gate finding). */
  {
    struct rvn_cmd tr = cmd(0, RVN_ACT_CAM_TRANSFER, RVN_EDGE_PRESS, 256);

    CHECK(rvn_sim_cmd(&s, &tr) == 0);
    CHECK(s.coop.pend_to == RVN_SEAT_NONE);
    CHECK(s.coop.owner == 0);
  }
  /* Joining from inside solid geometry is refused (gate finding). */
  {
    struct rvn_sim t;
    struct rvn_coop cfg2 = mk_cfg();
    struct rvn_cmd a;

    cfg2.wall[0].x0 = -20;
    cfg2.wall[0].y0 = -20;
    cfg2.wall[0].x1 = 20;
    cfg2.wall[0].y1 = 20;
    cfg2.walls = 1; /* the mover origin (0,0) is inside this wall */
    rvn_sim_init(&t, RVN_SIM_SEED_DEFAULT);
    a = cmd(0, RVN_ACT_MOVE_X, RVN_EDGE_HOLD, 0);
    CHECK(rvn_sim_cmd(&t, &a) == 0);
    CHECK(rvn_sim_coop_start(&t, &cfg2) == 0);
    a = cmd(2, RVN_ACT_MOVE_X, RVN_EDGE_HOLD, 10);
    CHECK(rvn_sim_cmd(&t, &a) == 0);
    CHECK(!t.coop.p[2].active); /* refused: would spawn embedded */
    rvn_sim_tick(&t);
    CHECK(t.m[2].x == 0u); /* held, never integrated, never embedded */
  }
  /* The pause resolves BEFORE the world update: killing the last eligible
   * owner pre-tick freezes that same tick (gate finding: delayed pause). */
  {
    struct rvn_sim t;
    struct rvn_coop cfg2 = mk_cfg();
    struct rvn_cmd a, b;

    rvn_sim_init(&t, RVN_SIM_SEED_DEFAULT);
    a = cmd(0, RVN_ACT_MOVE_X, RVN_EDGE_HOLD, 0);
    b = cmd(1, RVN_ACT_MOVE_Y, RVN_EDGE_HOLD, 0);
    CHECK(rvn_sim_cmd(&t, &a) == 0);
    CHECK(rvn_sim_cmd(&t, &b) == 0);
    CHECK(rvn_sim_coop_start(&t, &cfg2) == 0);
    CHECK(rvn_sim_coop_alive(&t, 0, 0) == 0);
    CHECK(rvn_sim_coop_alive(&t, 1, 0) == 0);
    a = cmd(0, RVN_ACT_MOVE_X, RVN_EDGE_HOLD, 40);
    CHECK(rvn_sim_cmd(&t, &a) == 0);
    {
      const uint32_t fx = t.m[0].x, fy = t.m[0].y;

      rvn_sim_tick(&t);
      CHECK(t.coop.paused);
      CHECK(t.m[0].x == fx && t.m[0].y == fy); /* no integration this tick */
    }
  }
  return 0;
}

static int world_party_visible(const struct rvn_coop_world *cw)
{
  CHECK(!cw->split);
  for (uint8_t s = 0; s < RVN_COOP_PLAYERS; ++s) {
    const struct rvn_walker *w = &cw->seats[s].nav.walker;
    CHECK(cw->seats[s].active);
    CHECK(rvn_coop_world_in_view(cw, cw->cam_x, cw->cam_y, w->x, w->y, w->z));
  }
  return 0;
}

static int world_party_placed(const struct rvn_coop_world *cw,
                              const struct rvn_walkmap *wm, int32_t level)
{
  CHECK(world_party_visible(cw) == 0);
  for (uint8_t s = 0; s < RVN_COOP_PLAYERS; ++s) {
    const struct rvn_nav_actor *nav = &cw->seats[s].nav;
    const struct rvn_walker *w = &nav->walker;
    const int16_t z = rvn_walkmap_sample(wm, w->x, w->y);
    CHECK(nav->level == level);
    CHECK(z != RVN_WALK_BLOCKED && z != RVN_WALK_VOID && w->z == z);
    for (uint8_t t = 0; t < s; ++t) {
      const struct rvn_walker *prev = &cw->seats[t].nav.walker;
      CHECK(w->x != prev->x || w->y != prev->y);
    }
  }
  return 0;
}

static int run_coop_world_isometric(const struct rvn_walkmap *wm,
                                    uint64_t digests[2])
{
  struct rvn_coop_world cw;
  const int32_t axis = RVN_NAV_AXIS_MAX;
  CHECK(rvn_coop_world_begin(&cw, wm, 0, 512, 512, 0, 0x0Fu,
                             VIEW_W, VIEW_H, 16, 24) == 0);
  CHECK(cw.owner == 0 && world_party_placed(&cw, wm, 0) == 0);
  struct rvn_coop_world leader = cw;
  int32_t sx, sy, high_sx, high_sy;
  const int32_t top = RVN_COOP_HUD_MARGIN + cw.actor_by;
  const int32_t edge_y = cw.cam_y + top - VIEW_H / 2;
  const int32_t edge_x = cw.cam_x + top - VIEW_H / 2;
  CHECK(rvn_coop_world_project(&cw, cw.cam_x, cw.cam_y, edge_x, edge_y, 0,
                               &sx, &sy) == 0);
  CHECK(rvn_coop_world_project(&cw, cw.cam_x, cw.cam_y, edge_x, edge_y, 80,
                               &high_sx, &high_sy) == 0);
  CHECK(sy == top && high_sx == sx && high_sy == sy - 80);
  CHECK(rvn_coop_world_in_view(&cw, cw.cam_x, cw.cam_y, edge_x, edge_y, 0));
  CHECK(!rvn_coop_world_in_view(&cw, cw.cam_x, cw.cam_y, edge_x, edge_y, 80));

  /* Seat 2 starts 16 pixels right of center. Walk to the right edge, then NE. */
  const int32_t right = VIEW_W - 1 - RVN_COOP_HUD_MARGIN - cw.actor_bx;
  struct rvn_coop_seat *seat = &cw.seats[2];
  const struct rvn_walker *w = &seat->nav.walker;
  CHECK(rvn_coop_world_step_seat(&cw, wm, 2, axis, axis,
                                 right - VIEW_W / 2 - 16) == 0);
  CHECK(rvn_coop_world_project(&cw, cw.cam_x, cw.cam_y, w->x, w->y, w->z,
                               &sx, &sy) == 0);
  CHECK(sx == right && seat->leash_alters == 0);
  const int32_t before_sy = sy;
  CHECK(rvn_coop_world_step_seat(&cw, wm, 2, axis, axis / 2, 32) == 0);
  CHECK(rvn_coop_world_project(&cw, cw.cam_x, cw.cam_y, w->x, w->y, w->z,
                               &sx, &sy) == 0);
  CHECK(sx == right && sy < before_sy && seat->leash_alters == 1);

  /* Seat 1 faces an impassable column with open ground on the far side. */
  seat = &cw.seats[1];
  const struct rvn_walker pinned = seat->nav.walker;
  CHECK(rvn_walkmap_sample(wm, pinned.x - 1, pinned.y) == RVN_WALK_BLOCKED);
  CHECK(rvn_walkmap_sample(wm, pinned.x - 64, pinned.y) == pinned.z);
  CHECK(rvn_coop_world_step_seat(&cw, wm, 1, -axis, axis, 32) == 0);
  CHECK(rvn_coop_world_displace(&cw, wm, 1, -64, 0) == 0);
  CHECK(seat->nav.walker.x == pinned.x && seat->nav.walker.y == pinned.y &&
        seat->leash_alters == 0);

  seat = &cw.seats[3];
  const int32_t before_x = seat->nav.walker.x;
  CHECK(rvn_coop_world_displace(&cw, wm, 3, 512, 0) == 0);
  CHECK(seat->nav.walker.x > before_x && seat->nav.walker.x < before_x + 512);
  CHECK(seat->leash_alters == 1 && world_party_placed(&cw, wm, 0) == 0);
  digests[0] = rvn_coop_world_digest(&cw);

  /* The owner can walk east on open ground, but the pinned seat cannot follow. */
  for (unsigned tick = 0; tick < 40; ++tick) {
    CHECK(rvn_coop_world_step_seat(&leader, wm, 1, -axis, axis, 32) == 0);
    CHECK(rvn_coop_world_step_seat(&leader, wm, 0, axis, -axis, 32) == 0);
    CHECK(rvn_coop_world_solve_camera(&leader) == 0);
    CHECK(world_party_visible(&leader) == 0);
  }
  CHECK(leader.seats[1].nav.walker.x == pinned.x &&
        leader.seats[1].nav.walker.y == pinned.y && leader.seats[1].leash_alters == 0);
  const struct rvn_nav_actor *owner = &leader.seats[0].nav;
  CHECK(owner->walker.x > 512 && leader.seats[0].leash_alters > 0);
  struct rvn_coop_world unconstrained = leader;
  CHECK(rvn_nav_step(&unconstrained.seats[0].nav, wm, axis, -axis, 32) == RVN_WALK_OK);
  CHECK(unconstrained.seats[0].nav.walker.x > owner->walker.x);
  CHECK(rvn_coop_world_solve_camera(&unconstrained) != 0 && unconstrained.split);
  digests[1] = rvn_coop_world_digest(&leader);
  return 0;
}

static int test_coop_world_policy(const struct rvn_walkmap *wm)
{
  struct rvn_coop_world cw;
  CHECK(rvn_coop_world_begin(&cw, wm, 0, 512, 512, 0, 0x0Fu,
                             VIEW_W, VIEW_H, 16, 24) == 0);
  CHECK(cw.owner == 0 && world_party_placed(&cw, wm, 0) == 0);
  const int32_t cam_x = cw.cam_x, cam_y = cw.cam_y;

  cw.seats[0].alive = 0;
  rvn_coop_world_policy(&cw);
  CHECK(cw.cam_frozen == 1 && cw.owner_transition == 1 && cw.owner == 1);
  CHECK(rvn_coop_world_solve_camera(&cw) == 0);
  CHECK(cw.cam_x == cam_x && cw.cam_y == cam_y);
  rvn_coop_world_policy(&cw);
  CHECK(cw.cam_frozen == 0 && cw.owner_transition == 0 && cw.owner == 1);
  CHECK(rvn_coop_world_solve_camera(&cw) == 0);
  CHECK(cw.cam_x != cam_x || cw.cam_y != cam_y);

  cw.seats[1].alive = 0;
  cw.seats[2].connected = cw.seats[3].connected = 0;
  rvn_coop_world_policy(&cw);
  CHECK(cw.paused == 1 && cw.cam_frozen == 1);
  uint64_t before = rvn_coop_world_digest(&cw);
  for (uint8_t s = 0; s < RVN_COOP_PLAYERS; ++s)
    CHECK(rvn_coop_world_step_seat(&cw, wm, s, RVN_NAV_AXIS_MAX, 0, 16) != 0);
  CHECK(rvn_coop_world_digest(&cw) == before);

  /* The reconnected seat is eligible, but policy has yet to clear pause. */
  cw.seats[2].connected = 1;
  before = rvn_coop_world_digest(&cw);
  CHECK(rvn_coop_world_step_seat(&cw, wm, 2, RVN_NAV_AXIS_MAX, 0, 16) == 0);
  CHECK(rvn_coop_world_digest(&cw) == before);
  rvn_coop_world_policy(&cw);
  CHECK(cw.owner == 2 && cw.paused == 0);
  return 0;
}

static int test_coop_world_isometric(void)
{
  enum { MAP_W = 128, MAP_H = 64 };
  uint8_t cells[MAP_H][MAP_W];
  memset(cells, 1, sizeof cells);
  for (size_t y = 0; y < MAP_H; ++y)
    cells[y][30] = UINT8_MAX; /* x = 480 through 495 */

  struct rvn_walkmap wm;
  rvn_walkmap_init(&wm);
  uint64_t first[2], second[2];
  const int ok = rvn_walkmap_stamp_grid(&wm, 0, 0, -1, 0, 0, 0,
                                       &cells[0][0], MAP_W, MAP_H) == RVN_WALK_OK &&
                 run_coop_world_isometric(&wm, first) == 0 &&
                 run_coop_world_isometric(&wm, second) == 0 &&
                 test_coop_world_policy(&wm) == 0;
  rvn_walkmap_free(&wm);
  CHECK(ok && first[0] == second[0] && first[1] == second[1]);
  return 0;
}

static int64_t portal_distance_squared(const struct rvn_walker *walker,
                                       const struct rvn_world_entity *ent)
{
  const int64_t dx = (int64_t)walker->x - ent->x;
  const int64_t dy = (int64_t)walker->y - ent->y;
  return dx * dx + dy * dy;
}

static int check_owner_chokepoint(const struct rvn_catalog *cat,
                                 const struct rvn_world *world0,
                                 const struct rvn_walkmap *wm0,
                                 const struct rvn_walkmap *wm1)
{
  const struct rvn_catalog_location *town = rvn_catalog_find_location(cat, "Town");
  CHECK(town && town->level == 0);
  struct rvn_coop_world cw;
  uint64_t digests[2][20];
  for (unsigned run = 0; run < 2; ++run) {
    uint8_t moved = 0;
    CHECK(rvn_coop_world_begin(&cw, wm0, town->level, town->x, town->y, town->z,
                               0x0Fu, VIEW_W, VIEW_H, 16, 24) == 0);
    CHECK(world_party_placed(&cw, wm0, 0) == 0);
    for (unsigned tick = 0; tick < 20; ++tick) {
      for (uint8_t s = 0; s < RVN_COOP_PLAYERS; ++s) {
        CHECK(rvn_coop_world_step_seat(&cw, wm0, s, RVN_NAV_AXIS_MAX,
                                       -RVN_NAV_AXIS_MAX, 4) == 0);
        if (cw.seats[s].nav.moving)
          moved |= (uint8_t)(1u << s);
      }
      CHECK(rvn_coop_world_solve_camera(&cw) == 0);
      CHECK(cw.split == 0 && world_party_placed(&cw, wm0, 0) == 0);
      digests[run][tick] = rvn_coop_world_digest(&cw);
    }
    CHECK(moved == 0x0Fu);
  }
  CHECK(memcmp(digests[0], digests[1], sizeof digests[0]) == 0);

  const struct rvn_catalog_exit *dest_exit = rvn_catalog_find_exit(cat, "pauin");
  CHECK(dest_exit && dest_exit->level == 1);
  const struct rvn_world_entity *ent = NULL;
  for (uint32_t i = 0; i < world0->entity_count; ++i) {
    const struct rvn_world_entity *candidate = &world0->entities[i];
    if (abs(candidate->x - 940) > 32 || abs(candidate->y - 25402) > 32)
      continue;
    const struct rvn_catalog_type *type = rvn_catalog_find_type(cat, candidate->type_id);
    if (type && strcasecmp(type->class_name, "EXIT") == 0 &&
        rvn_catalog_find_exit(cat, candidate->name) == dest_exit) {
      ent = candidate;
      break;
    }
  }
  CHECK(ent);

  int found = 0;
  int32_t anchor_x = 0, anchor_y = 0;
  for (int32_t dy = -32; dy <= 32 && !found; dy += 16) {
    for (int32_t dx = -32; dx <= 32 && !found; dx += 16) {
      anchor_x = ent->x + dx;
      anchor_y = ent->y + dy;
      if (rvn_coop_world_begin(&cw, wm0, 0, anchor_x, anchor_y, ent->z,
                               0x0Fu, VIEW_W, VIEW_H, 16, 24) != 0)
        continue;
      uint8_t s = 0;
      while (s < RVN_COOP_PLAYERS &&
             portal_distance_squared(&cw.seats[s].nav.walker, ent) <= 48 * 48)
        ++s;
      if (s != RVN_COOP_PLAYERS)
        continue;

      struct rvn_nav_actor *leader = &cw.seats[cw.owner].nav;
      leader->facing = rvn_nav_facing_from_delta(ent->x - leader->walker.x,
                                                ent->y - leader->walker.y);
      struct rvn_nav_actor probe = *leader;
      const struct rvn_catalog_exit *target = NULL;
      found = rvn_nav_try_exit(&probe, world0, cat, 64, &target) == 1 &&
              target == dest_exit && &world0->entities[probe.target_entity] == ent;
    }
  }
  CHECK(found && world_party_placed(&cw, wm0, 0) == 0);

  /* Inject a distant seat to exercise the portal's gather check. */
  cw.seats[3].nav.walker.x = ent->x + 176;
  CHECK(portal_distance_squared(&cw.seats[3].nav.walker, ent) > 160 * 160);
  const uint64_t before = rvn_coop_world_digest(&cw);
  const struct rvn_catalog_exit *dest = NULL;
  CHECK(rvn_coop_world_try_exit(&cw, world0, cat, wm1, 64, &dest) == 0);
  CHECK(dest == NULL && rvn_coop_world_digest(&cw) == before);
  for (uint8_t s = 0; s < RVN_COOP_PLAYERS; ++s)
    CHECK(cw.seats[s].nav.level == 0);

  CHECK(rvn_coop_world_begin(&cw, wm0, 0, anchor_x, anchor_y, ent->z,
                             0x0Fu, VIEW_W, VIEW_H, 16, 24) == 0);
  struct rvn_nav_actor *leader = &cw.seats[cw.owner].nav;
  leader->facing = rvn_nav_facing_from_delta(ent->x - leader->walker.x,
                                            ent->y - leader->walker.y);
  CHECK(rvn_coop_world_try_exit(&cw, world0, cat, wm1, 64, &dest) == 1);
  CHECK(dest == dest_exit && cw.split == 0);
  CHECK(world_party_placed(&cw, wm1, dest->level) == 0);
  return 0;
}

static int test_coop_owner_chokepoint(const char *owner)
{
  struct rvn_catalog cat;
  struct rvn_world world0, world1;
  struct rvn_walkmap wm0, wm1;
  rvn_catalog_init(&cat);
  rvn_world_init(&world0);
  rvn_world_init(&world1);
  rvn_walkmap_init(&wm0);
  rvn_walkmap_init(&wm1);
  const int ok = rvn_catalog_load_dir(owner, &cat) == RVN_CATALOG_OK &&
                 rvn_world_load_dir(owner, 0, &world0) == RVN_WORLD_OK &&
                 rvn_walkmap_build_dir(owner, &world0, &cat, &wm0) == RVN_WALK_OK &&
                 rvn_world_load_dir(owner, 1, &world1) == RVN_WORLD_OK &&
                 rvn_walkmap_build_dir(owner, &world1, &cat, &wm1) == RVN_WALK_OK &&
                 check_owner_chokepoint(&cat, &world0, &wm0, &wm1) == 0;
  rvn_walkmap_free(&wm1);
  rvn_walkmap_free(&wm0);
  rvn_world_free(&world1);
  rvn_world_free(&world0);
  rvn_catalog_free(&cat);
  CHECK(ok);
  return 0;
}

int main(void)
{
  CHECK(test_view_and_hud() == 0);
  CHECK(test_begin_owner_and_pull_in() == 0);
  CHECK(test_leash_math() == 0);
  CHECK(test_owner_waits() == 0);
  CHECK(test_transfer_policy() == 0);
  CHECK(test_death_pause_and_recovery() == 0);
  CHECK(test_doors_and_split() == 0);
  CHECK(test_gate_hardening() == 0);
  CHECK(test_sim_pause_freeze() == 0);
  CHECK(test_late_join_leashed() == 0);
  CHECK(test_refused_join_holds() == 0);
  CHECK(test_sim_pipeline() == 0);
  CHECK(test_coop_world_isometric() == 0);
  const char *owner = getenv("RVN_OWNER_DIR");
  if (owner && *owner)
    CHECK(test_coop_owner_chokepoint(owner) == 0);
  puts("coop_gate ok");
  return 0;
}
