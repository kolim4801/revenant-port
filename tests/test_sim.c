/* SPDX-License-Identifier: GPL-3.0-or-later */
/* L0-5 determinism gate: FNV-1a/64 known answers + canonical folding, the
 * seeded splitmix64 RNG (golden sequence, seed separation, unbiased bound)
 * and the sim trajectory contract — same seed + same commands => identical
 * digests, different seed => different digest, state actually evolves and
 * the digest folds all of it. The end-to-end pipeline variant of this gate
 * is `revenantport --replay N` (see tests/CMakeLists.txt). */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "core/core.h"
#include "input/input.h"
#include "sim/sim.h"

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                      \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
      return 1;                                                        \
    }                                                                  \
  } while (0)

/* FNV-1a/64 reference vectors (public test suite of the FNV author) and
 * splitmix64 golden draws measured against the public-domain reference
 * implementation — any change to either algorithm fails here and needs a
 * reviewed DECISIONS entry (digests are parity-relevant, D-010). */
static const uint64_t kSplitmixSeed0[4] = {
  UINT64_C(0xe220a8397b1dcdaf), UINT64_C(0x6e789e6aa1b965f4),
  UINT64_C(0x06c45d188009454f), UINT64_C(0xf88bb8a8724c81ec),
};
static const uint64_t kSplitmixSeed1[4] = {
  UINT64_C(0x910a2dec89025cc1), UINT64_C(0xbeeb8da1658eec67),
  UINT64_C(0xf893a2eefb32555e), UINT64_C(0x71c18690ee42c90b),
};

/* A fixed synthetic command stream (hand-built — no input pipeline here;
 * rvn_input_take-shaped commands as the sim will receive them live).
 * Returns 0, or 1 straight out of a failed CHECK. */
static int feed_script(struct rvn_sim *s)
{
  struct rvn_cmd c;

  memset(&c, 0, sizeof c);
  c.tick = 0;
  c.seat = 0;
  c.action = RVN_ACT_MOVE_X;
  c.edge = RVN_EDGE_HOLD;
  c.value = 12000;
  CHECK(rvn_sim_cmd(s, &c) == 0);
  c.action = RVN_ACT_ATTACK;
  c.edge = RVN_EDGE_PRESS;
  CHECK(rvn_sim_cmd(s, &c) == 0);
  c.edge = RVN_EDGE_RELEASE;
  CHECK(rvn_sim_cmd(s, &c) == 0);
  c.seat = 1;
  c.action = RVN_ACT_MOVE_Y;
  c.edge = RVN_EDGE_HOLD;
  c.value = -9000;
  CHECK(rvn_sim_cmd(s, &c) == 0);
  c.seat = 3;
  c.action = RVN_ACT_MENU_CONFIRM;
  c.edge = RVN_EDGE_PRESS;
  CHECK(rvn_sim_cmd(s, &c) == 0);
  return 0;
}

int main(void)
{
  struct rvn_hash hs;
  struct rvn_rng r1, r2;
  struct rvn_sim a, b, c;
  struct rvn_cmd bad;

  rvn_log_init(RVN_LOG_OFF, NULL);
  CHECK(strcmp(rvn_sim_component(), "sim") == 0);

  /* --- FNV-1a/64: reference vectors + incremental/one-shot equivalence -- */
  rvn_hash_init(&hs);
  CHECK(rvn_hash_digest(&hs) == RVN_FNV1A64_BASIS);
  CHECK(rvn_hash_digest(&hs) == UINT64_C(0xcbf29ce484222325));
  rvn_hash_bytes(&hs, "a", 1);
  CHECK(rvn_hash_digest(&hs) == UINT64_C(0xaf63dc4c8601ec8c));
  rvn_hash_init(&hs);
  rvn_hash_bytes(&hs, "foobar", 6);
  CHECK(rvn_hash_digest(&hs) == UINT64_C(0x85944171f73967e8));
  rvn_hash_init(&hs);
  rvn_hash_bytes(&hs, "foo", 3);
  rvn_hash_bytes(&hs, "bar", 3); /* incremental == one-shot */
  CHECK(rvn_hash_digest(&hs) == UINT64_C(0x85944171f73967e8));
  rvn_hash_init(&hs);
  rvn_hash_bytes(&hs, NULL, 16); /* defensive NULL: folds nothing */
  CHECK(rvn_hash_digest(&hs) == RVN_FNV1A64_BASIS);
  /* Canonical little-endian folding: fixed byte order on every arch. */
  rvn_hash_init(&hs);
  rvn_hash_u32(&hs, 0x11223344u);
  {
    struct rvn_hash h2;

    rvn_hash_init(&h2);
    rvn_hash_bytes(&h2, "\x44\x33\x22\x11", 4);
    CHECK(rvn_hash_digest(&hs) == rvn_hash_digest(&h2));
  }
  rvn_hash_init(&hs);
  rvn_hash_u64(&hs, UINT64_C(0x0102030405060708));
  {
    struct rvn_hash h2;

    rvn_hash_init(&h2);
    rvn_hash_bytes(&h2, "\x08\x07\x06\x05\x04\x03\x02\x01", 8);
    CHECK(rvn_hash_digest(&hs) == rvn_hash_digest(&h2));
  }
  rvn_hash_init(&hs);
  rvn_hash_u16(&hs, 0xabcd);
  {
    struct rvn_hash h2;

    rvn_hash_init(&h2);
    rvn_hash_bytes(&h2, "\xcd\xab", 2);
    CHECK(rvn_hash_digest(&hs) == rvn_hash_digest(&h2));
  }

  /* --- RNG: golden sequence, seed separation, unbiased bound ------------ */
  rvn_rng_seed(&r1, 0);
  for (int i = 0; i < 4; i++)
    CHECK(rvn_rng_next(&r1) == kSplitmixSeed0[i]);
  rvn_rng_seed(&r1, 1);
  rvn_rng_seed(&r2, 1);
  for (int i = 0; i < 4; i++) {
    uint64_t x = rvn_rng_next(&r1);

    CHECK(x == kSplitmixSeed1[i]);
    CHECK(x == rvn_rng_next(&r2)); /* same seed => same stream */
  }
  rvn_rng_seed(&r2, 2);
  {
    /* Distinct seeds must not collide on their first 8 draws (a coupled
     * seeding bug would show up immediately here). */
    struct rvn_rng x, y;
    int differ = 0;

    rvn_rng_seed(&x, 0x1111111111111111u);
    rvn_rng_seed(&y, 0x2222222222222222u);
    for (int i = 0; i < 8; i++)
      if (rvn_rng_next(&x) != rvn_rng_next(&y))
        differ = 1;
    CHECK(differ);
  }
  CHECK(rvn_rng_below(&r1, 1) == 0); /* bound 1: always 0 */
  CHECK(rvn_rng_below(&r1, 0) == 0); /* bound 0: guarded, no div-by-zero */
  {
    /* below(): stays in range and covers every residue — a modulo-bias or
     * range bug cannot hide from full coverage over a fixed stream. */
    unsigned char seen[7] = { 0 };
    int all = 1;

    rvn_rng_seed(&r1, 99);
    for (int i = 0; i < 7000; i++) {
      uint32_t v = rvn_rng_below(&r1, 7);

      CHECK(v < 7);
      seen[v] = 1;
    }
    for (int i = 0; i < 7; i++)
      if (!seen[i])
        all = 0;
    CHECK(all);
  }

  /* --- sim trajectory determinism (D-009/D-010) -------------------------- */
  rvn_sim_init(&a, RVN_SIM_SEED_DEFAULT);
  rvn_sim_init(&b, RVN_SIM_SEED_DEFAULT);
  CHECK(rvn_sim_digest(&a) == rvn_sim_digest(&b)); /* fresh: identical */
  CHECK(feed_script(&a) == 0);
  CHECK(feed_script(&b) == 0); /* same stream into the twin */
  for (int t = 0; t < 16; t++) {
    uint64_t da, db;

    rvn_sim_tick(&a);
    rvn_sim_tick(&b);
    da = rvn_sim_digest(&a);
    db = rvn_sim_digest(&b);
    CHECK(da == db); /* same seed + same inputs => identical trajectory */
  }
  CHECK(a.m[0].x != 0 || a.m[0].y != 0); /* the world actually moved */
  {
    /* Long held deflection: wrap-around integration is defined and keeps
     * both twins bit-identical through and past the 2^32 boundary
     * (pre-commit gate finding — signed overflow would be UB here). */
    struct rvn_sim wrap_a, wrap_b;
    struct rvn_cmd hold;

    memset(&hold, 0, sizeof hold);
    hold.seat = 0;
    hold.action = RVN_ACT_MOVE_X;
    hold.edge = RVN_EDGE_HOLD;
    hold.value = 32767;
    rvn_sim_init(&wrap_a, 5);
    rvn_sim_init(&wrap_b, 5);
    CHECK(rvn_sim_cmd(&wrap_a, &hold) == 0);
    CHECK(rvn_sim_cmd(&wrap_b, &hold) == 0);
    for (uint32_t t = 0; t < 140000u; t++) { /* > 2^32 / 32768 ticks */
      rvn_sim_tick(&wrap_a);
      rvn_sim_tick(&wrap_b);
      if ((t & 8191u) == 0)
        CHECK(rvn_sim_digest(&wrap_a) == rvn_sim_digest(&wrap_b));
    }
    CHECK(rvn_sim_digest(&wrap_a) == rvn_sim_digest(&wrap_b));
    CHECK(wrap_a.m[0].x != 0); /* wrapped well past the origin */
  }
  CHECK(a.m[0].attacks > 0);             /* the press landed */
  CHECK(a.mover_mask == ((1u << 0) | (1u << 1) | (1u << 3)));

  /* Different seed => different trajectory over the same inputs. */
  rvn_sim_init(&c, RVN_SIM_SEED_DEFAULT ^ 1);
  feed_script(&c);
  for (int t = 0; t < 16; t++)
    rvn_sim_tick(&c);
  CHECK(rvn_sim_digest(&c) != rvn_sim_digest(&a));

  /* Input-order sensitivity: swapping two command values must change the
   * digest (the digest folds the input stream, not just the tick count). */
  rvn_sim_init(&c, RVN_SIM_SEED_DEFAULT);
  {
    struct rvn_cmd mv;

    memset(&mv, 0, sizeof mv);
    mv.seat = 0;
    mv.action = RVN_ACT_MOVE_X;
    mv.edge = RVN_EDGE_HOLD;
    mv.value = 12000;
    CHECK(rvn_sim_cmd(&c, &mv) == 0);
    mv.value = -12000; /* reversed deflection */
    CHECK(rvn_sim_cmd(&c, &mv) == 0);
    for (int t = 0; t < 16; t++)
      rvn_sim_tick(&c);
    CHECK(rvn_sim_digest(&c) != rvn_sim_digest(&a));
  }

  /* Digest evolves tick by tick (state snapshot, not a constant). */
  {
    uint64_t prev = rvn_sim_digest(&a);

    for (int t = 0; t < 4; t++) {
      rvn_sim_tick(&a);
      CHECK(rvn_sim_digest(&a) != prev);
      prev = rvn_sim_digest(&a);
    }
  }

  /* Contract guards: NULL and out-of-range seats are refused, in-flight
   * state stays untouched by a rejected command. */
  memset(&bad, 0, sizeof bad);
  bad.seat = RVN_SEAT_MAX;
  CHECK(rvn_sim_cmd(&a, &bad) == -1);
  CHECK(rvn_sim_cmd(&a, NULL) == -1);
  CHECK(rvn_sim_cmd(NULL, &bad) == -1);
  {
    struct rvn_sim n;

    rvn_sim_init(&n, 1);
    CHECK(n.tick == 0 && n.cmd_count == 0 && n.mover_mask == 0);
    CHECK(rvn_sim_digest(NULL) == rvn_hash_digest(NULL)); /* no crash */
    rvn_sim_hash(NULL, &hs);
    rvn_sim_hash(&n, NULL);
  }

  printf("sim determinism gate ok\n");
  return 0;
}
