/* SPDX-License-Identifier: GPL-3.0-or-later */
/* coop: Shared-screen couch-coop session layer — camera-owner policy, the
 * invisible screen-boundary guard (leash) and the fixed per-player HUD
 * reservation (D-003d, MASTER-PLAN §5, F-042). Pure sim state: no assets, no
 * SDL, no RNG — the policy is fully deterministic and folds into the sim
 * digest so replays cover it (§5.3 "serialized for deterministic replay"). */
#ifndef RVN_COOP_H
#define RVN_COOP_H

#include <stdint.h>

#include "input/input.h"
#include "sim/nav.h"

/* --- View: fixed safe rectangle and per-player HUD slots (§5.2) -------------
 * The logical screen is eroded by the MAXIMUM per-player HUD reservation so
 * opening menus or dialogs can never shrink the leash: R is derived once
 * from (w, h, RVN_COOP_HUD_MARGIN) and there is no API that shrinks it —
 * temporary dialogs overlay R without changing the clipping rectangle. */
#define RVN_COOP_HUD_MARGIN 48   /* max per-player HUD band, logical px */
#define RVN_COOP_WALLS_MAX 16u
#define RVN_COOP_DOORS_MAX 8u
#define RVN_COOP_PLAYERS RVN_SEAT_MAX

/* Actor envelope B_i (§5.3): conservative half-extents of the projected
 * actor including allowed animation extent. Synthetic L0 placeholder — the
 * measured envelopes arrive with the asset slices. */
struct rvn_coop_actor {
  int32_t bx, by; /* half-extents, logical px */
};

struct rvn_coop_view {
  int32_t w, h;    /* logical screen size */
  int32_t cam_x, cam_y; /* top-left of the view in world space */
};

/* Axis-aligned world geometry. Walls are always solid; doors obey their
 * collision semantics: a door never closes onto a body (§5.4). */
struct rvn_coop_rect {
  int32_t x0, y0, x1, y1; /* inclusive world-pixel bounds */
};

struct rvn_coop_door {
  struct rvn_coop_rect r;
  uint8_t open;
};

struct rvn_coop_player {
  uint8_t active;    /* participating in the shared view */
  uint8_t connected; /* device present (device loss => false) */
  uint8_t alive;
  int32_t x, y;      /* last valid position (bit-cast of sim u32) */
  uint32_t alters;   /* ticks whose trajectory the leash changed (§5.3 log) */
};

struct rvn_coop {
  uint8_t on;         /* session begun (begin() ran, invariant established) */
  uint8_t owner;      /* camera-owning seat (§5.2 — distinct from host) */
  uint8_t host;       /* host seat; host rights never transfer with camera */
  uint8_t cam_frozen; /* camera holds position (owner loss / infeasible view) */
  uint8_t paused;     /* no eligible owner — session paused (§5.2) */
  uint8_t split;      /* shared view infeasible (OPEN-019 probe failure) */
  uint8_t pend_from;  /* pending camera-transfer request (owner seat) */
  uint8_t pend_to;    /* requested recipient seat */
  uint8_t pend_accept;/* recipient accepted — applies at next tick boundary */
  uint8_t owner_transition; /* tick-local: ownership changed at this boundary */
  struct rvn_coop_view view;
  struct rvn_coop_actor actor;
  struct rvn_coop_player p[RVN_COOP_PLAYERS];
  uint32_t walls;
  struct rvn_coop_rect wall[RVN_COOP_WALLS_MAX];
  uint32_t doors;
  struct rvn_coop_door door[RVN_COOP_DOORS_MAX];
  uint64_t tick;      /* coop tick boundary count */
  uint64_t split_tick;/* last tick the view turned infeasible (diagnosis) */
};

/* --- Lifecycle ---------------------------------------------------------------
 * cfg carries view size, actor envelope, walls and doors; seats eligible at
 * begin are those already active+alive+connected. Establishes the §5.2/§5.3
 * invariant before anything renders: the host's first active living seat
 * (lowest eligible seat in L0's one-character-per-seat model) owns the
 * camera, the camera is placed on the owner and every active player is
 * validated against the feasible view (a spawn outside V is clipped and
 * counted as a leash alter — no teleport-free exceptions). 0 ok, -1 NULL. */
int rvn_coop_begin(struct rvn_coop *c, const struct rvn_coop *cfg);

/* Session events (driven by the world/input layers later; L0 tests drive
 * them directly). Marks never move positions; policy resolves at the next
 * rvn_coop_tick boundary. Bad seat => -1. */
int rvn_coop_set_alive(struct rvn_coop *c, uint8_t seat, uint8_t alive);
int rvn_coop_set_connected(struct rvn_coop *c, uint8_t seat, uint8_t connected);
/* Late admission: a seat activated after begin joins the shared view from
 * its current position (caller syncs coop x/y from the mover first) —
 * pulled in like a spawn, leashed from its first tick. -1 if not eligible
 * (not alive/connected) or already active; such seats stay legacy movers
 * until the lobby admission slice. */
int rvn_coop_join(struct rvn_coop *c, uint8_t seat);

/* Camera transfer (§5.2): the OWNER requests (the sim layer maps the
 * commanding seat and refuses non-owner requests), the RECIPIENT accepts;
 * both through local actions. Request: 0 only if `to` is an active living
 * connected seat other than the owner — a new request replaces a pending
 * one. Accept: 0 only if seat == pend_to; the transfer applies at the next
 * tick boundary. The applied transfer never moves the camera instantly: the
 * new owner's follow resumes from the next tick. -1 on refusal (no change). */
int rvn_coop_transfer_request(struct rvn_coop *c, uint8_t to);
int rvn_coop_transfer_accept(struct rvn_coop *c, uint8_t seat);

/* --- Leash sweep (§5.3) -------------------------------------------------------
 * Sweeps one player's requested displacement from the last valid position
 * and clips it at the earliest world collision or feasible-view boundary,
 * axis-separated X-then-Y (documented L0 order): the blocked component
 * stops at the boundary, the tangential component is retained. Never
 * clamps projected X/Y independently across geometry and never teleports.
 * The same entry point governs walking, knockback and any displacement.
 * Updates the player position and bumps `alters` when the leash (not a
 * wall) changed the trajectory. 0 ok, -1 bad/inactive seat (no change). */
int rvn_coop_sweep(struct rvn_coop *c, uint8_t seat, int64_t dx, int64_t dy);

/* Explicit knockback/displacement entry (parity: same invariant, §5.3). */
int rvn_coop_displace(struct rvn_coop *c, uint8_t seat, int64_t dx, int64_t dy);

/* Door collision semantics (§5.4): closing is refused while any active
 * player envelope overlaps the door rectangle. 0 ok, -1 refused/bad index. */
int rvn_coop_door_set(struct rvn_coop *c, uint32_t door, uint8_t open);

/* --- Tick boundary -----------------------------------------------------------
 * The boundary runs in two halves so the sim can order it around its world
 * update: rvn_coop_policy resolves ownership FIRST — (1) an ineligible
 * owner freezes the camera, then the lowest-ID eligible living connected
 * seat takes over, pausing the session if none exists; (2) an accepted
 * transfer applies — and rvn_coop_camera runs AFTER movement: (3) follow
 * the owner (owner-anchored, defined truncation rounding) clamped to the
 * set of camera positions keeping EVERY active player inside the eroded
 * view — camera movement never drags players; (4) an empty set freezes and
 * raises the split flag for OPEN-019 — never a regroup teleport (§5.4).
 * rvn_coop_tick is both halves back to back for standalone use. */
void rvn_coop_policy(struct rvn_coop *c);
void rvn_coop_camera(struct rvn_coop *c);
void rvn_coop_tick(struct rvn_coop *c);

/* --- Per-player HUD slots (F-042) --------------------------------------------
 * Deterministic layout inside the reserved HUD band: equal-width slots in
 * seat order along the bottom band of the logical screen. Pure geometry —
 * the ui layer owns what is drawn there. 0 ok, -1 bad seat. */
int rvn_coop_hud_slot(const struct rvn_coop *c, uint8_t seat,
                      struct rvn_coop_rect *out);

/* --- Deterministic serialization -------------------------------------------- */
void rvn_coop_hash(const struct rvn_coop *c, struct rvn_hash *hs);

/* u32 sim positions <-> int32 coop coordinates: bit-exact reinterpretation
 * (memcpy — no implementation-defined conversion), wrap-around preserved. */
int32_t rvn_coop_pos_from_u32(uint32_t v);
uint32_t rvn_coop_pos_to_u32(int32_t v);

struct rvn_coop_seat {
  uint8_t active, connected, alive;
  struct rvn_nav_actor nav;
  int32_t hp, max_hp, stamina, max_stamina, mana, max_mana;
  uint32_t leash_alters;
};

struct rvn_coop_world {
  uint8_t on, owner, host, cam_frozen, paused, split;
  uint8_t pend_from, pend_to, pend_accept, owner_transition;
  int32_t vw, vh, zoom_shift, cam_x, cam_y, actor_bx, actor_by;
  struct rvn_coop_seat seats[RVN_COOP_PLAYERS];
  uint64_t tick, split_tick;
};

int rvn_coop_world_project(const struct rvn_coop_world *cw, int32_t cam_x,
                           int32_t cam_y, int32_t x, int32_t y, int32_t z,
                           int32_t *out_sx, int32_t *out_sy);
int rvn_coop_world_in_view(const struct rvn_coop_world *cw, int32_t cam_x,
                           int32_t cam_y, int32_t x, int32_t y, int32_t z);
int rvn_coop_world_begin(struct rvn_coop_world *cw, const struct rvn_walkmap *wm,
                         int32_t level, int32_t spawn_x, int32_t spawn_y,
                         int32_t spawn_z, uint8_t seat_mask, int32_t vw,
                         int32_t vh, int32_t actor_bx, int32_t actor_by);
void rvn_coop_world_policy(struct rvn_coop_world *cw);
int rvn_coop_world_solve_camera(struct rvn_coop_world *cw);
int rvn_coop_world_step_seat(struct rvn_coop_world *cw,
                             const struct rvn_walkmap *wm, uint8_t seat,
                             int32_t move_x, int32_t move_y, int32_t speed);
int rvn_coop_world_displace(struct rvn_coop_world *cw,
                            const struct rvn_walkmap *wm, uint8_t seat,
                            int32_t dx, int32_t dy);
int rvn_coop_world_try_exit(struct rvn_coop_world *cw,
                            const struct rvn_world *world,
                            const struct rvn_catalog *catalog,
                            const struct rvn_walkmap *dest_wm, int32_t max_dist,
                            const struct rvn_catalog_exit **out_exit);
void rvn_coop_world_hash(const struct rvn_coop_world *cw, struct rvn_hash *hs);
uint64_t rvn_coop_world_digest(const struct rvn_coop_world *cw);

#endif /* RVN_COOP_H */
