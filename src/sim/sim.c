/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sim: Authoritative world, combat, items, progression, quests, script
 * scheduler and local-session state. L0-5: the deterministic sim core —
 * seeded RNG only, tick-stamped commands, fixed update order and a complete
 * state digest (D-010). The real world systems arrive with the game-data
 * slices on top of this contract. */
#include <stddef.h>
#include <string.h>

#include "sim/sim.h"

const char *rvn_sim_component(void)
{
  return "sim";
}

void rvn_sim_init(struct rvn_sim *s, uint64_t seed)
{
  if (!s)
    return;
  memset(s, 0, sizeof *s);
  rvn_rng_seed(&s->rng, seed);
}

int rvn_sim_cmd(struct rvn_sim *s, const struct rvn_cmd *c)
{
  struct rvn_sim_mover *m;

  if (!s || !c || c->seat >= RVN_SEAT_MAX)
    return -1;
  s->cmd_count++;
  s->mover_mask |= UINT32_C(1) << c->seat;
  m = &s->m[c->seat];
  /* Late admission (gate finding): a seat whose commands arrive after the
   * coop session began joins the shared view as soon as it is eligible —
   * retried on every command (idempotent), because eligibility (alive,
   * connected) can change at any tick. Never-leashed legacy movement for
   * would-be participants is a screen-guard violation. */
  if (s->coop.on && !s->coop.p[c->seat].active) {
    s->coop.p[c->seat].x = rvn_coop_pos_from_u32(m->x);
    s->coop.p[c->seat].y = rvn_coop_pos_from_u32(m->y);
    rvn_coop_join(&s->coop, c->seat);
  }
  switch ((enum rvn_action)c->action) {
  case RVN_ACT_MOVE_X:
    m->vx = c->edge == RVN_EDGE_RELEASE ? 0 : c->value;
    break;
  case RVN_ACT_MOVE_Y:
    m->vy = c->edge == RVN_EDGE_RELEASE ? 0 : c->value;
    break;
  case RVN_ACT_ATTACK:
    if (c->edge == RVN_EDGE_PRESS) {
      m->held_attack = 1;
      if (m->attack_cd == 0) {
        m->attacks++;
        m->attack_cd = RVN_SIM_ATTACK_CD;
      }
    } else if (c->edge == RVN_EDGE_RELEASE) {
      m->held_attack = 0;
    }
    break;
  case RVN_ACT_CAM_TRANSFER:
    /* Owner presses with value = target to request; the target presses to
     * accept. The target is validated in the FULL value range first — a
     * raw (uint8_t) cast would turn 256 into seat 0 (gate finding). */
    if (c->edge == RVN_EDGE_PRESS && s->coop.on) {
      if (c->seat == s->coop.owner) {
        if (c->value >= 0 && c->value < (int16_t)RVN_SEAT_MAX)
          rvn_coop_transfer_request(&s->coop, (uint8_t)c->value);
      } else {
        rvn_coop_transfer_accept(&s->coop, c->seat);
      }
    }
    break;
  default:
    break; /* menu/pause/interact: counted, no L0 world effect yet */
  }
  return 0;
}

void rvn_sim_tick(struct rvn_sim *s)
{
  if (!s)
    return;
  s->tick++;
  /* Coop policy resolves BEFORE the world update (gate finding: delayed
   * pause) — a session that just lost its last eligible owner must not
   * integrate one more tick. Paused sessions freeze the whole world update
   * (no movement, no RNG draws, no cooldowns); the policy keeps running
   * each tick so a revived/reconnected seat un-pauses at the boundary. */
  if (s->coop.on) {
    rvn_coop_policy(&s->coop);
    if (s->coop.paused)
      return;
  }
  for (uint8_t seat = 0; seat < RVN_SEAT_MAX; seat++) {
    struct rvn_sim_mover *m = &s->m[seat];
    uint32_t jitter;

    if (!(s->mover_mask & (UINT32_C(1) << seat)))
      continue; /* draw schedule: active seats only (D-010 parity) */
    jitter = rvn_rng_below(&s->rng, 3);
    /* Fixed update order (seats ascending) with a fixed draw schedule: one
     * jitter draw per active seat per tick whether it moves or not — the
     * number of RNG calls is part of replay parity (D-010). Position
     * integration runs in modulo-2^32 unsigned arithmetic: defined
     * wrap-around instead of signed-overflow UB, identical on every
     * architecture, so long held deflections stay replay-exact.
     *
     * L0-6 coop path: a seat active in the shared-screen session integrates
     * through the leash sweep instead — same requested delta (deflection +
     * x-jitter), clipped at the earliest wall or feasible-view boundary,
     * tangential motion retained (§5.3). The draw schedule is identical:
     * coop adds no randomness. */
    if (s->coop.on) {
      /* While a shared-screen session runs there is NO unguarded movement
       * path (gate finding): participants sweep through the leash, and a
       * mover not yet admitted (join refused: dead/disconnected) holds its
       * position — its deflection keeps counting, the jitter draw keeps
       * the schedule, movement resumes through the leash on admission. */
      if (s->coop.p[seat].active) {
        rvn_coop_sweep(&s->coop, seat,
                       (int64_t)(int32_t)m->vx + (int64_t)jitter - 1,
                       (int64_t)(int32_t)m->vy);
        m->x = rvn_coop_pos_to_u32(s->coop.p[seat].x);
        m->y = rvn_coop_pos_to_u32(s->coop.p[seat].y);
      }
    } else {
      m->x += (uint32_t)m->vx + jitter - 1u;
      m->y += (uint32_t)m->vy;
    }
    if (m->attack_cd > 0)
      m->attack_cd--;
    if (m->held_attack && m->attack_cd == 0) {
      m->attacks++; /* auto-repeat while the button stays held */
      m->attack_cd = RVN_SIM_ATTACK_CD;
    }
  }
  if (s->coop.on)
    rvn_coop_camera(&s->coop); /* feasibility + follow AFTER movement */
}

void rvn_sim_hash(const struct rvn_sim *s, struct rvn_hash *hs)
{
  if (!s || !hs)
    return;
  rvn_hash_u64(hs, s->tick);
  rvn_hash_u64(hs, s->cmd_count);
  rvn_hash_u32(hs, s->mover_mask);
  rvn_hash_u64(hs, s->rng.state); /* stream position — snapshot exact */
  rvn_coop_hash(&s->coop, hs);    /* shared-screen guard state (L0-6) */
  for (uint8_t seat = 0; seat < RVN_SEAT_MAX; seat++) {
    const struct rvn_sim_mover *m = &s->m[seat];
    const uint16_t cd = m->attack_cd;
    const uint16_t flags =
        (uint16_t)((uint16_t)m->held_attack | (uint16_t)(m->attacks << 8));

    /* Positions fold as raw u32 wrap-around values — layout-independent. */
    rvn_hash_u32(hs, m->x);
    rvn_hash_u32(hs, m->y);
    rvn_hash_u32(hs, (uint32_t)m->vx);
    rvn_hash_u32(hs, (uint32_t)m->vy);
    rvn_hash_u16(hs, cd);
    rvn_hash_u16(hs, flags);
  }
}

uint64_t rvn_sim_digest(const struct rvn_sim *s)
{
  struct rvn_hash hs;

  rvn_hash_init(&hs);
  rvn_sim_hash(s, &hs);
  return rvn_hash_digest(&hs);
}

/* --- Shared-screen coop session (L0-6) -------------------------------------- */

int rvn_sim_coop_start(struct rvn_sim *s, const struct rvn_coop *cfg)
{
  struct rvn_coop c;

  if (!s || !cfg)
    return -1;
  c = *cfg;
  /* Eligible seats at begin: already active in the sim AND marked alive and
   * connected in cfg (later admission joins arrive with the lobby slice). */
  for (uint8_t seat = 0; seat < RVN_SEAT_MAX; seat++)
    c.p[seat].active = (s->mover_mask & (UINT32_C(1) << seat)) ? 1 : 0;
  if (rvn_coop_begin(&s->coop, &c) != 0)
    return -1;
  /* The coop positions become the movers' authoritative positions. */
  for (uint8_t seat = 0; seat < RVN_SEAT_MAX; seat++)
    if (s->coop.p[seat].active) {
      s->m[seat].x = rvn_coop_pos_to_u32(s->coop.p[seat].x);
      s->m[seat].y = rvn_coop_pos_to_u32(s->coop.p[seat].y);
    }
  return 0;
}

int rvn_sim_coop_alive(struct rvn_sim *s, uint8_t seat, uint8_t alive)
{
  return s ? rvn_coop_set_alive(&s->coop, seat, alive) : -1;
}

int rvn_sim_coop_connected(struct rvn_sim *s, uint8_t seat, uint8_t connected)
{
  return s ? rvn_coop_set_connected(&s->coop, seat, connected) : -1;
}

int rvn_sim_coop_transfer(struct rvn_sim *s, uint8_t seat, uint8_t to)
{
  if (!s || !s->coop.on || seat >= RVN_SEAT_MAX)
    return -1;
  if (seat == s->coop.owner)
    return rvn_coop_transfer_request(&s->coop, to);
  return rvn_coop_transfer_accept(&s->coop, seat);
}
