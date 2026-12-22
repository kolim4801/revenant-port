/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sim: Authoritative world, combat, items, progression, quests, script scheduler and local-session state (MASTER-PLAN §6). */
#ifndef RVN_SIM_H
#define RVN_SIM_H

#include <stdint.h>

#include "core/core.h"
#include "input/input.h"
#include "sim/coop.h"

/* Component identity — one per src/ module (family convention swat3-port L0-1). */
const char *rvn_sim_component(void);

/* --- Deterministic sim core (L0-5, D-010) ----------------------------------
 * Synthetic L0 world: the real world, combat and progression systems arrive
 * with the game-data slices — what this slice freezes is the determinism
 * CONTRACT everything later builds on: the only randomness is the seeded
 * rvn_rng (no wall clock, no unseeded rand(), AGENTS.md rule 6), commands
 * enter strictly as tick-stamped rvn_cmd in arrival order, updates run in a
 * fixed order (seats ascending, one RNG draw per active seat per tick — the
 * draw schedule itself is replay parity), and rvn_sim_hash folds the whole
 * visible state so identical inputs provably yield an identical digest. */

#define RVN_SIM_SEED_DEFAULT UINT64_C(0x7265763a73656564) /* "rev:seed" */
#define RVN_SIM_ATTACK_CD 8u   /* ticks between landed attacks (provisional) */

struct rvn_sim_mover {
  /* Positions are unsigned wrap-around world coordinates: the tick update
   * integrates in modulo-2^32 (fully defined, no signed-overflow UB) so a
   * multi-hour run with a deflection held is exactly as deterministic as
   * the first tick (pre-commit gate finding, L0-5). */
  uint32_t x, y;
  int32_t vx, vy;       /* last shaped axis deflection (int16 cmd range) */
  uint16_t attack_cd;   /* ticks until the next attack may land */
  uint8_t held_attack;  /* attack button currently down */
  uint8_t attacks;      /* attacks landed (wraps; folded into the digest) */
};

struct rvn_sim {
  uint64_t tick;       /* executed fixed ticks since init */
  uint64_t cmd_count;  /* commands consumed since init */
  uint32_t mover_mask; /* bit per seat: active from its first command on */
  struct rvn_rng rng;  /* the ONLY randomness source (D-010) */
  struct rvn_sim_mover m[RVN_SEAT_MAX];
  struct rvn_coop coop; /* L0-6 shared-screen session layer (off until start) */
};

void rvn_sim_init(struct rvn_sim *s, uint64_t seed);
/* One consumed command (arrival order — feed exactly what rvn_input_take
 * drained for this tick). MOVE axes set the deflection, ATTACK edges press/
 * land/release, every other action still counts: the full input stream is
 * part of the trajectory. A seat becomes active with its first command.
 * 0 ok, -1 on NULL or a seat >= RVN_SEAT_MAX. */
int rvn_sim_cmd(struct rvn_sim *s, const struct rvn_cmd *c);
/* One fixed update: movement of every active seat plus one seeded jitter
 * draw per active seat (unconditionally — the draw schedule is parity),
 * attack cooldowns and auto-repeat while the button is held. */
void rvn_sim_tick(struct rvn_sim *s);
/* Folds the complete visible state (tick, RNG position, command count,
 * mask, every mover — active or not) into hs, canonical core hashing. */
void rvn_sim_hash(const struct rvn_sim *s, struct rvn_hash *hs);
/* Convenience: digest of a fresh hash over the state (per-tick snapshots). */
uint64_t rvn_sim_digest(const struct rvn_sim *s);

/* --- Shared-screen coop session (L0-6, D-003d, MASTER-PLAN §5) ---------------
 * rvn_sim_coop_start begins the local couch session from cfg (view, actor
 * envelope, walls, doors; seats eligible = active in the sim AND alive AND
 * connected in cfg). While the session runs, seat movement in rvn_sim_tick
 * routes through the leash sweep (same collision + view clipping for walk
 * and displacement), the camera policy resolves at every tick boundary and
 * rvn_sim_hash folds the whole coop state — replays cover the guard. The
 * RNG draw schedule is unchanged: coop adds no randomness (D-010). */
int rvn_sim_coop_start(struct rvn_sim *s, const struct rvn_coop *cfg);
/* World/input events for the owner policy (death, device loss, revive). */
int rvn_sim_coop_alive(struct rvn_sim *s, uint8_t seat, uint8_t alive);
int rvn_sim_coop_connected(struct rvn_sim *s, uint8_t seat, uint8_t connected);
/* Camera hand-off through the command stream: RVN_ACT_CAM_TRANSFER PRESS
 * from the owner with value = target seat issues the request (other seats
 * are refused, no state change); PRESS from the target seat accepts. The
 * transfer applies at the next tick boundary (§5.2). */
int rvn_sim_coop_transfer(struct rvn_sim *s, uint8_t seat, uint8_t to);

#endif /* RVN_SIM_H */
