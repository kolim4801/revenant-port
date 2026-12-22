/* SPDX-License-Identifier: GPL-3.0-or-later */
/* input: multi-seat device registry, data-driven bindings, menus-only touch
 * policy (D-003a) and tick-stamped commands (L0-4). Pure core plus a thin
 * SDL2 adapter; the SDL link stays PRIVATE per the §6 dependency wiring. */
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include <SDL.h>

#include "input/input.h"

#define KB_ID 1u    /* SDL2 has no keyboard instance ids — one synthetic kb */
#define TOUCH_ID 1u /* menus-only touch pointer, one synthetic device */

/* Per-device transient state, cleared on detach and on MENU->GAMEPLAY
 * switches for touch devices: held buttons (edge detection) and the last
 * shaped axis value per axis (change-only emission). */
#define RVN_AXIS_MAX 12u

struct rvn_idev {
  struct rvn_device pub;
  uint32_t seq; /* attach order — pending re-adoption follows this, not slot */
  uint8_t held_n;
  int32_t held[RVN_HELD_MAX];
  uint32_t held_gen[RVN_HELD_MAX]; /* press generation of each entry */
  uint8_t axis_n;
  struct {
    int32_t code;
    int32_t val;
    int32_t owed; /* when val is the stale sentinel: the evicted, undelivered value */
  } axis[RVN_AXIS_MAX];
  uint8_t warn_pending; /* pending-admission warning issued once */
  SDL_GameController *gc; /* open handle (adapter-owned; closed on remove/shutdown) */
};

struct rvn_cmdq {
  uint32_t head, tail; /* head = next free, tail = oldest queued */
  struct rvn_cmd q[RVN_CMD_RING];
};

static struct {
  int init;
  enum rvn_in_ctx ctx;
  struct rvn_idev dev[RVN_DEVICE_MAX];
  uint8_t seat_paused[RVN_SEAT_MAX];
  struct rvn_bind_table binds;
  uint64_t tick;
  uint32_t attach_seq;   /* monotonic registration counter */
  uint32_t press_seq;    /* monotonic press generation (exact rollback) */
  uint8_t neutralizing;   /* inside closure pushes: debts suppressed for... */
  int32_t neutralize_code; /* ...only this axis code (INT32_MIN = none) */
  uint32_t touch_fingers; /* SDL adapter: down-finger count (edges follow
                           * count transition, not individual finger ids) */
  struct rvn_cmdq q[RVN_SEAT_MAX];
  uint32_t dropped; /* policy drops, pending-seat input, ring overflow */
  struct {
    uint8_t valid;
    uint8_t kind;
    int32_t x, y;
  } ptr;
} g_in;

const char *rvn_input_component(void)
{
  return "input";
}

/* --- actions --------------------------------------------------------------- */

int rvn_action_parse(const char *name, enum rvn_action *out)
{
  static const struct {
    const char *name;
    enum rvn_action action;
  } tab[] = {
    { "menu_confirm", RVN_ACT_MENU_CONFIRM },
    { "menu_back", RVN_ACT_MENU_BACK },
    { "pause", RVN_ACT_PAUSE },
    { "move_x", RVN_ACT_MOVE_X },
    { "move_y", RVN_ACT_MOVE_Y },
    { "attack", RVN_ACT_ATTACK },
    { "interact", RVN_ACT_INTERACT },
    { "cam_transfer", RVN_ACT_CAM_TRANSFER },
    { "cast", RVN_ACT_CAST },
  };

  if (!name || !out)
    return -1;
  for (size_t i = 0; i < sizeof tab / sizeof tab[0]; i++) {
    const char *a = name, *b = tab[i].name;
    while (*a && *b && (*a | 32) == (*b | 32)) {
      a++;
      b++;
    }
    if (*a == 0 && *b == 0) {
      *out = tab[i].action;
      return 0;
    }
  }
  return -1;
}

const char *rvn_action_name(enum rvn_action a)
{
  switch (a) {
  case RVN_ACT_MENU_CONFIRM:
    return "menu_confirm";
  case RVN_ACT_MENU_BACK:
    return "menu_back";
  case RVN_ACT_PAUSE:
    return "pause";
  case RVN_ACT_MOVE_X:
    return "move_x";
  case RVN_ACT_MOVE_Y:
    return "move_y";
  case RVN_ACT_ATTACK:
    return "attack";
  case RVN_ACT_INTERACT:
    return "interact";
  case RVN_ACT_CAM_TRANSFER:
    return "cam_transfer";
  case RVN_ACT_CAST:
    return "cast";
  default:
    return "none";
  }
}

int rvn_action_is_menu(enum rvn_action a)
{
  return a == RVN_ACT_MENU_CONFIRM || a == RVN_ACT_MENU_BACK ||
         a == RVN_ACT_PAUSE;
}

/* --- bindings ---------------------------------------------------------------- */

void rvn_input_bindings_default(struct rvn_bind_table *t)
{
  static const struct rvn_bind d[] = {
    /* Keyboard — codes are SDL key syms (provisional synthetic layout). */
    { RVN_DEV_KB, SDLK_RETURN, RVN_ACT_MENU_CONFIRM, 1000, 0, 0 },
    { RVN_DEV_KB, SDLK_ESCAPE, RVN_ACT_MENU_BACK, 1000, 0, 0 },
    { RVN_DEV_KB, SDLK_p, RVN_ACT_PAUSE, 1000, 0, 0 },
    { RVN_DEV_KB, SDLK_w, RVN_ACT_MOVE_Y, 1000, 0, 0 },
    { RVN_DEV_KB, SDLK_s, RVN_ACT_MOVE_Y, -1000, 0, 0 },
    { RVN_DEV_KB, SDLK_a, RVN_ACT_MOVE_X, -1000, 0, 0 },
    { RVN_DEV_KB, SDLK_d, RVN_ACT_MOVE_X, 1000, 0, 0 },
    { RVN_DEV_KB, SDLK_SPACE, RVN_ACT_ATTACK, 1000, 0, 0 },
    { RVN_DEV_KB, SDLK_e, RVN_ACT_INTERACT, 1000, 0, 0 },
    { RVN_DEV_KB, SDLK_c, RVN_ACT_CAST, 1000, 0, 0 },
    /* Mouse — codes are SDL button numbers. */
    { RVN_DEV_MOUSE, SDL_BUTTON_LEFT, RVN_ACT_ATTACK, 1000, 0, 0 },
    { RVN_DEV_MOUSE, SDL_BUTTON_RIGHT, RVN_ACT_INTERACT, 1000, 0, 0 },
    /* Controller — codes are SDL controller buttons (axis 0) and axes
     * (axis 1): the enum spaces are disjoint-but-colliding, both start at 0. */
    { RVN_DEV_PAD, SDL_CONTROLLER_BUTTON_A, RVN_ACT_MENU_CONFIRM, 1000, 0, 0 },
    { RVN_DEV_PAD, SDL_CONTROLLER_BUTTON_B, RVN_ACT_MENU_BACK, 1000, 0, 0 },
    { RVN_DEV_PAD, SDL_CONTROLLER_BUTTON_START, RVN_ACT_PAUSE, 1000, 0, 0 },
    { RVN_DEV_PAD, SDL_CONTROLLER_AXIS_LEFTX, RVN_ACT_MOVE_X, 1000, 8000, 1 },
    { RVN_DEV_PAD, SDL_CONTROLLER_AXIS_LEFTY, RVN_ACT_MOVE_Y, 1000, 8000, 1 },
    { RVN_DEV_PAD, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, RVN_ACT_ATTACK, 1000,
      8000, 1 },
    { RVN_DEV_PAD, SDL_CONTROLLER_BUTTON_X, RVN_ACT_CAST, 1000, 0, 0 },
    /* Touch — menus only (D-003a); code 1 is a single-finger tap. */
    { RVN_DEV_TOUCH, 1, RVN_ACT_MENU_CONFIRM, 1000, 0, 0 },
  };

  if (!t)
    return;
  t->n = (uint32_t)(sizeof d / sizeof d[0]);
  memcpy(t->b, d, sizeof d);
}

/* Neutralization during a rebind needs the queue/state helpers (below). */
static int push(uint8_t seat, uint8_t slot, uint8_t kind, enum rvn_action a,
                uint8_t edge, int16_t value, int32_t code, uint32_t pseq,
                int force);
static void held_del(struct rvn_idev *d, int32_t code);
static void axis_mark_stale(struct rvn_idev *d, int32_t code, int32_t owed);
static void axis_del(struct rvn_idev *d, int32_t code);

static const struct rvn_bind *table_find(const struct rvn_bind_table *t,
                                         enum rvn_dev_kind kind, int32_t code,
                                         uint8_t axis)
{
  for (uint32_t i = 0; i < t->n; i++) {
    if (t->b[i].kind == kind && t->b[i].code == code && t->b[i].axis == axis)
      return &t->b[i];
  }
  return NULL;
}

int rvn_input_bindings_set(const struct rvn_bind_table *t)
{
  if (!t || t->n > RVN_BIND_MAX)
    return -1;
  for (uint32_t i = 0; i < t->n; i++) {
    if (t->b[i].action == RVN_ACT_NONE || t->b[i].kind > RVN_DEV_TOUCH)
      return -1;
    if (t->b[i].axis && t->b[i].kind != RVN_DEV_PAD)
      return -1; /* only pads have axes */
    /* D-003a: touch can never carry a gameplay-class action. */
    if (t->b[i].kind == RVN_DEV_TOUCH && !rvn_action_is_menu(t->b[i].action))
      return -1;
  }
  /* A rebind must not orphan in-flight state: a held button whose action
   * changes releases under the OLD action, a shaped axis returns to zero
   * under the old action — otherwise the already-delivered press or
   * deflection never neutralizes. Unchanged mappings keep their state so a
   * normal release still lands on the same action. */
  g_in.neutralizing = 1; /* closing edges supersede what they evict */
  for (uint32_t i = 0; i < RVN_DEVICE_MAX; i++) {
    struct rvn_idev *d = &g_in.dev[i];

    if (!d->pub.connected || d->pub.seat == RVN_SEAT_NONE)
      continue;
    for (uint8_t h = 0; h < d->held_n;) {
      int32_t code = d->held[h];
      const struct rvn_bind *o = table_find(&g_in.binds, d->pub.kind, code, 0);
      const struct rvn_bind *n = table_find(t, d->pub.kind, code, 0);

      if (o && (!n || n->action != o->action)) {
        if (!(d->pub.kind == RVN_DEV_TOUCH && g_in.ctx == RVN_CTX_GAMEPLAY))
        g_in.neutralize_code = INT32_MIN;
          push(d->pub.seat, (uint8_t)i, d->pub.kind, o->action,
               RVN_EDGE_RELEASE, 0, code, 0, 1);
        held_del(d, code);
      } else {
        h++;
      }
    }
    for (uint8_t a = 0; a < d->axis_n;) {
      int32_t code = d->axis[a].code;
      const struct rvn_bind *o = table_find(&g_in.binds, d->pub.kind, code, 1);
      const struct rvn_bind *n = table_find(t, d->pub.kind, code, 1);
      if (o && d->axis[a].val != 0 &&
          (!n || n->action != o->action || n->scale != o->scale ||
           n->deadzone != o->deadzone)) {
        g_in.neutralize_code = code; /* its own evicted value needs no debt */
        push(d->pub.seat, (uint8_t)i, d->pub.kind, o->action, RVN_EDGE_HOLD,
             0, code, 0, 1);
        axis_del(d, code);
      } else {
        a++;
      }
    }
  }
  g_in.neutralizing = 0;
  g_in.binds.n = t->n;
  memcpy(g_in.binds.b, t->b, t->n * sizeof t->b[0]);
  return 0;
}

static int parse_bind_key(const char *key, enum rvn_dev_kind *kind,
                          uint8_t *axis, int32_t *code)
{
  static const struct {
    const char *name;
    enum rvn_dev_kind kind;
    uint8_t axis;
  } kinds[] = {
    { "kb", RVN_DEV_KB, 0 },     { "mouse", RVN_DEV_MOUSE, 0 },
    { "pad", RVN_DEV_PAD, 0 },   { "axis", RVN_DEV_PAD, 1 },
    { "touch", RVN_DEV_TOUCH, 0 },
  };
  const char *dot;
  long c;
  char *end;

  /* key layout: "bind.<kind>.<code>" — parse without libc strtol on the
   * prefix; the numeric tail uses strtol on a bounded copy. */
  if (strncmp(key, "bind.", 5) != 0)
    return -1;
  key += 5;
  dot = strchr(key, '.');
  if (!dot || dot == key || dot[1] == 0)
    return -1;
  for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
    const char *a = key, *b = kinds[i].name;
    while (a < dot && *b && (*a | 32) == (*b | 32)) {
      a++;
      b++;
    }
    if (a == dot && *b == 0) {
      char buf[12];
      size_t len = strlen(dot + 1);
      if (len == 0 || len >= sizeof buf)
        return -1;
      memcpy(buf, dot + 1, len + 1);
      c = strtol(buf, &end, 10);
      if (end == buf || *end != 0 || c < -0x7fffffff || c > 0x7fffffff)
        return -1;
      *kind = kinds[i].kind;
      *axis = kinds[i].axis;
      *code = (int32_t)c;
      return 0;
    }
  }
  return -1;
}

int rvn_input_bindings_load_ini(const struct rvn_settings *ini,
                                struct rvn_bind_table *out, uint32_t *applied,
                                uint32_t *skipped)
{
  uint32_t app = 0, skip = 0;

  if (!ini || !out)
    return -1;
  rvn_input_bindings_default(out);
  for (uint32_t i = 0; i < ini->count; i++) {
    const struct rvn_settings_entry *e = &ini->e[i];
    enum rvn_dev_kind kind;
    enum rvn_action action;
    uint8_t axis;
    int32_t code;
    uint32_t slot;

    if (strcmp(e->section, "input") != 0)
      continue;
    if (parse_bind_key(e->key, &kind, &axis, &code) != 0 ||
        rvn_action_parse(e->value, &action) != 0 || action == RVN_ACT_NONE) {
      skip++;
      continue;
    }
    /* D-003a enforced at load time: a gameplay-class touch override would
     * make the whole table fail rvn_input_bindings_set and discard every
     * valid override with it — skip just the offending entry. */
    if (kind == RVN_DEV_TOUCH && !rvn_action_is_menu(action)) {
      skip++;
      continue;
    }
    /* Same (kind,code,axis) replaces (last wins, stable order); else append. */
    for (slot = 0; slot < out->n; slot++) {
      if (out->b[slot].kind == kind && out->b[slot].code == code &&
          out->b[slot].axis == axis)
        break;
    }
    if (slot == out->n) {
      if (out->n >= RVN_BIND_MAX) {
        skip++;
        continue;
      }
      out->n++;
      out->b[slot].kind = kind;
      out->b[slot].code = code;
      out->b[slot].scale = 1000;
      out->b[slot].deadzone = 0;
      out->b[slot].axis = axis;
    }
    out->b[slot].action = action;
    app++;
  }
  if (applied)
    *applied = app;
  if (skipped)
    *skipped = skip;
  return 0;
}

/* --- registry ----------------------------------------------------------------- */

/* Queue compaction: removes queued commands for which keep() returns 0,
 * preserving arrival order. */
static int keep_not_touch(const struct rvn_cmd *c, void *ud)
{
  (void)ud;
  return c->kind != RVN_DEV_TOUCH;
}

/* A closure edge returns an action to neutral (button release, axis zero). */
static int cmd_is_closure(const struct rvn_cmd *c)
{
  return c->edge == RVN_EDGE_RELEASE ||
         (c->edge == RVN_EDGE_HOLD && c->value == 0);
}

/* Detach purge: another device's commands always stay; the detaching
 * device's DATA commands go (undelivered presses/deflections would misroute
 * to whoever adopts the seat), but its queued CLOSURES must survive — the
 * consumer may already have drained the press they close, and the device's
 * cleared held/axis state cannot regenerate them. */
static int keep_detach_purge(const struct rvn_cmd *c, void *ud)
{
  return c->slot != *(const uint8_t *)ud || cmd_is_closure(c);
}

static void cmdq_filter(struct rvn_cmdq *q,
                        int (*keep)(const struct rvn_cmd *, void *), void *ud)
{
  struct rvn_cmd kept[RVN_CMD_RING];
  uint32_t n = 0;

  for (uint32_t i = q->tail; i != q->head; i = (i + 1) % RVN_CMD_RING) {
    if (keep(&q->q[i], ud))
      kept[n++] = q->q[i];
    else
      g_in.dropped++;
  }
  memcpy(q->q, kept, n * sizeof kept[0]);
  q->tail = 0;
  q->head = n;
}

static struct rvn_idev *dev_find(uint32_t id, enum rvn_dev_kind kind)
{
  for (uint32_t i = 0; i < RVN_DEVICE_MAX; i++) {
    if (g_in.dev[i].pub.connected && g_in.dev[i].pub.kind == (uint8_t)kind &&
        g_in.dev[i].pub.id == id)
      return &g_in.dev[i];
  }
  return NULL;
}

static uint8_t seat_device_count(uint8_t seat)
{
  uint8_t n = 0;
  for (uint32_t i = 0; i < RVN_DEVICE_MAX; i++) {
    if (g_in.dev[i].pub.connected && g_in.dev[i].pub.seat == seat)
      n++;
  }
  return n;
}

/* MASTER-PLAN §4: kb/mouse/touch join the reference seat 0 (never displacing
 * anyone); pads adopt the lowest seat without a connected device, else they
 * stay pending (RVN_SEAT_NONE) — a new device never steals an assigned seat. */
static void dev_adopt(struct rvn_idev *d)
{
  uint8_t seat = RVN_SEAT_NONE;

  if (d->pub.kind == RVN_DEV_PAD) {
    for (uint8_t s = 0; s < RVN_SEAT_MAX; s++) {
      if (seat_device_count(s) == 0) {
        seat = s;
        break;
      }
    }
  } else {
    seat = 0;
  }
  d->pub.seat = seat;
  if (seat != RVN_SEAT_NONE) {
    g_in.seat_paused[seat] = 0;
    rvn_log(RVN_LOG_INFO, "input",
            "device kind=%u id=%" PRIu32 " adopted seat %u",
            (unsigned)d->pub.kind, d->pub.id, (unsigned)seat);
  } else if (!d->warn_pending) {
    d->warn_pending = 1;
    rvn_log(RVN_LOG_WARN, "input",
            "device kind=%u id=%" PRIu32 " pending — no free seat",
            (unsigned)d->pub.kind, d->pub.id);
  }
}

/* After a detach, pending pads re-adopt in registration (attach) order —
 * slot numbers recycle independently of registration and must not reorder
 * admission. */
static void readopt_pending(void)
{
  for (;;) {
    struct rvn_idev *best = NULL;

    for (uint32_t i = 0; i < RVN_DEVICE_MAX; i++) {
      const struct rvn_idev *c = &g_in.dev[i];

      if (c->pub.connected && c->pub.seat == RVN_SEAT_NONE &&
          c->pub.kind == RVN_DEV_PAD && (!best || c->seq < best->seq))
        best = &g_in.dev[i];
    }
    if (!best)
      return;
    dev_adopt(best);
    if (best->pub.seat == RVN_SEAT_NONE)
      return; /* still no free seat — later registrations cannot fare better */
  }
}

/* Seat migration handoff: everything the device still holds is neutralized
 * into its OLD seat's queue (appended after commands already queued there,
 * so the consumer keeps press/release pairing), then the transient state
 * resets — the device starts clean wherever it lands next. */
static void dev_neutralize(struct rvn_idev *d)
{
  /* Snapshot first, clear state before pushing: forced closures may evict
   * queued data, and the eviction rollback must never corrupt the very
   * iteration it runs under. */
  int32_t held[RVN_HELD_MAX]; /* snapshot copy in dev_neutralize */
  uint32_t held_gen[RVN_HELD_MAX]; /* press generation of each entry */
  struct {
    int32_t code;
    int32_t val;
    int32_t owed;
  } axis[RVN_AXIS_MAX];
  uint8_t axis_n = d->axis_n;
  uint8_t held_n = d->held_n;

  memcpy(held, d->held, held_n * sizeof held[0]);
  memcpy(held_gen, d->held_gen, held_n * sizeof held_gen[0]);
  memcpy(axis, d->axis, axis_n * sizeof axis[0]);
  d->held_n = 0;
  d->axis_n = 0;
  if (d->pub.seat < RVN_SEAT_MAX) {
    uint8_t seat = d->pub.seat;
    uint8_t slot = (uint8_t)(d - g_in.dev);

    /* While the closing edges queue, an evicted older value must not become
     * an owed debt — the tick retry would resurrect what this very
     * neutralization just closed. */
    g_in.neutralizing = 1;
    for (uint8_t h = 0; h < held_n; h++) {
      const struct rvn_bind *b =
          table_find(&g_in.binds, d->pub.kind, held[h], 0);
      g_in.neutralize_code = INT32_MIN;
      if (b && !(d->pub.kind == RVN_DEV_TOUCH && g_in.ctx == RVN_CTX_GAMEPLAY))
        push(seat, slot, d->pub.kind, b->action, RVN_EDGE_RELEASE, 0, held[h], 0, 1);
    }
    for (uint8_t a = 0; a < axis_n; a++) {
      const struct rvn_bind *b =
          table_find(&g_in.binds, d->pub.kind, axis[a].code, 1);
      g_in.neutralize_code = axis[a].code; /* its own evicted value needs no debt */
      if (b && axis[a].val != 0)
        push(seat, slot, d->pub.kind, b->action, RVN_EDGE_HOLD, 0, axis[a].code, 0, 1);
    }
    g_in.neutralizing = 0;
    d->axis_n = 0; /* rollback-created debts die with the neutralization */
  }
}

/* D-003c reference priority: when kb/mouse/touch claim seat 0, a pad that
 * had adopted the still-empty seat 0 yields — it hands off cleanly and
 * re-adopts the lowest seat without a device (pending if none), so one
 * physical player never ends up driven by two seats' worth of devices
 * through attach timing. */
static void reference_seat_claim(void)
{
  for (uint32_t i = 0; i < RVN_DEVICE_MAX; i++) {
    struct rvn_idev *d = &g_in.dev[i];

    if (d->pub.connected && d->pub.kind == RVN_DEV_PAD && d->pub.seat == 0) {
      /* Migration = detach semantics for the OLD seat: purge the pad's
       * queued data there (a queued press would still trigger the menu
       * action after the pad left), keep closures, then neutralize held
       * state into the old seat before re-adopting. */
      uint8_t s = (uint8_t)i;

      cmdq_filter(&g_in.q[0], keep_detach_purge, &s);
      dev_neutralize(d);
      d->pub.seat = RVN_SEAT_NONE;
      dev_adopt(d); /* seat 0 holds the reference device now */
    }
  }
}

int rvn_input_device_attach(uint32_t id, enum rvn_dev_kind kind)
{
  struct rvn_idev *d;

  if (kind > RVN_DEV_TOUCH || dev_find(id, kind))
    return -1;
  for (uint32_t i = 0; i < RVN_DEVICE_MAX; i++) {
    if (!g_in.dev[i].pub.connected) {
      d = &g_in.dev[i];
      memset(d, 0, sizeof *d);
      d->pub.id = id;
      d->pub.kind = (uint8_t)kind;
      d->pub.connected = 1;
      d->pub.seat = RVN_SEAT_NONE;
      d->seq = g_in.attach_seq++;
      dev_adopt(d);
      if (kind != RVN_DEV_PAD)
        reference_seat_claim();
      return 0;
    }
  }
  return -1;
}

int rvn_input_device_detach(uint32_t id, enum rvn_dev_kind kind)
{
  struct rvn_idev *d = dev_find(id, kind);
  uint8_t seat;
  uint32_t slot;

  if (!d)
    return -1;
  seat = d->pub.seat;
  slot = (uint32_t)(d - g_in.dev);
  /* The detached device's queued commands must not reach the sim once its
   * seat pauses or is re-adopted — purge them (slots recycle, so filtering
   * by slot is only valid before the slot is freed). Then close everything
   * the consumer may already have drained: held buttons release and
   * deflected axes zero out (forced), so unplug can never leave an input
   * active — the neutralizers append after the purge, so they survive. */
  if (seat < RVN_SEAT_MAX) {
    uint8_t s = (uint8_t)slot;

    cmdq_filter(&g_in.q[seat], keep_detach_purge, &s);
    dev_neutralize(d);
  }
  /* Close an adapter-opened controller handle before the slot resets —
   * otherwise the SDL resource leaks unrecoverably (shutdown can no longer
   * see it). The SDL REMOVED path already closed and NULLed it. */
  if (d->gc)
    SDL_GameControllerClose(d->gc);
  /* Losing a device clears its transient state — a detached pad must not
   * keep issuing held commands into the seat (unplug pauses safely, §4). */
  memset(d, 0, sizeof *d);
  if (seat < RVN_SEAT_MAX && seat_device_count(seat) == 0) {
    g_in.seat_paused[seat] = 1;
    rvn_log(RVN_LOG_INFO, "input", "seat %u paused — no device", (unsigned)seat);
  }
  readopt_pending();
  return 0;
}

const struct rvn_device *rvn_input_device(uint32_t slot)
{
  if (slot >= RVN_DEVICE_MAX || !g_in.dev[slot].pub.connected)
    return NULL;
  return &g_in.dev[slot].pub;
}

uint32_t rvn_input_device_count(void)
{
  uint32_t n = 0;
  for (uint32_t i = 0; i < RVN_DEVICE_MAX; i++) {
    if (g_in.dev[i].pub.connected)
      n++;
  }
  return n;
}

uint8_t rvn_input_device_seat(uint32_t id, enum rvn_dev_kind kind)
{
  const struct rvn_idev *d = dev_find(id, kind);
  return d ? d->pub.seat : RVN_SEAT_NONE;
}

int rvn_input_seat_paused(uint8_t seat)
{
  if (seat >= RVN_SEAT_MAX)
    return -1;
  return g_in.seat_paused[seat];
}

/* --- pipeline ------------------------------------------------------------------ */

static const struct rvn_bind *bind_lookup(enum rvn_dev_kind kind, int32_t code,
                                           uint8_t axis)
{
  return table_find(&g_in.binds, kind, code, axis);
}

/* Per-axis deadzone then permille scale, integer-only (D-010 determinism).
 * The scale acts on the magnitude only — the shaped sign always follows the
 * raw sign, and the result is clamped to ±32767 before the int16_t cast
 * (a negative scale of a full-deflection axis must not wrap around). */
static int32_t axis_shape(int32_t v, uint16_t dz, int16_t scale)
{
  int64_t a = v < 0 ? -(int64_t)v : (int64_t)v;
  int64_t den = 32767 - (int64_t)dz;
  int64_t r;

  if (a <= dz || den <= 0)
    return 0;
  r = (a - dz) * 32767 / den;
  if (scale != 1000)
    r = r * scale / 1000;
  if (r > 32767)
    r = 32767;
  else if (r < -32767)
    r = -32767;
  return (int32_t)(v < 0 ? -r : r);
}

static int held_has(const struct rvn_idev *d, int32_t code)
{
  for (uint8_t i = 0; i < d->held_n; i++) {
    if (d->held[i] == code)
      return 1;
  }
  return 0;
}

static void held_add(struct rvn_idev *d, int32_t code, uint32_t gen)
{
  if (d->held_n < RVN_HELD_MAX) {
    d->held[d->held_n] = code;
    d->held_gen[d->held_n++] = gen;
  } else {
    g_in.dropped++;
  }
}

static void held_del(struct rvn_idev *d, int32_t code)
{
  for (uint8_t i = 0; i < d->held_n; i++) {
    if (d->held[i] == code) {
      d->held[i] = d->held[--d->held_n];
      d->held_gen[i] = d->held_gen[d->held_n];
      return;
    }
  }
}

/* Rollback-safe delete: only the entry created by THIS press generation
 * goes — a later press of the same code keeps its tracking, so its release
 * still delivers. */
static void held_del_gen(struct rvn_idev *d, int32_t code, uint32_t gen)
{
  for (uint8_t i = 0; i < d->held_n; i++) {
    if (d->held[i] == code && d->held_gen[i] == gen) {
      d->held[i] = d->held[--d->held_n];
      d->held_gen[i] = d->held_gen[d->held_n];
      return;
    }
  }
}
static const int32_t *axis_last(const struct rvn_idev *d, int32_t code)
{
  for (uint8_t i = 0; i < d->axis_n; i++) {
    if (d->axis[i].code == code)
      return &d->axis[i].val;
  }
  return NULL;
}

static void axis_store(struct rvn_idev *d, int32_t code, int32_t val)
{
  for (uint8_t i = 0; i < d->axis_n; i++) {
    if (d->axis[i].code == code) {
      d->axis[i].val = val;
      return;
    }
  }
  if (d->axis_n < RVN_AXIS_MAX)
    d->axis[d->axis_n].code = code, d->axis[d->axis_n].val = val, d->axis_n++;
}

/* Marks the axis tracking stale with an owed value. Creates the entry when
 * absent — the first value of a previously untracked axis can be rejected
 * by a full ring and still needs its debt recorded for the tick retry. */
static void axis_mark_stale(struct rvn_idev *d, int32_t code, int32_t owed)
{
  for (uint8_t i = 0; i < d->axis_n; i++) {
    if (d->axis[i].code == code) {
      d->axis[i].val = INT32_MIN;
      d->axis[i].owed = owed;
      return;
    }
  }
  if (d->axis_n < RVN_AXIS_MAX) {
    d->axis[d->axis_n].code = code;
    d->axis[d->axis_n].val = INT32_MIN;
    d->axis[d->axis_n].owed = owed;
    d->axis_n++;
  }
}

/* 1 when the axis entry exists and currently carries an owed (stale) value. */
static int axis_is_stale(const struct rvn_idev *d, int32_t code)
{
  for (uint8_t i = 0; i < d->axis_n; i++) {
    if (d->axis[i].code == code)
      return d->axis[i].val == INT32_MIN;
  }
  return 0;
}

static void axis_del(struct rvn_idev *d, int32_t code)
{
  for (uint8_t i = 0; i < d->axis_n; i++) {
    if (d->axis[i].code == code) {
      d->axis[i] = d->axis[--d->axis_n];
      return;
    }
  }
}

/* Queues one command; 0 on success, -1 counted as dropped (bad seat or a
 * full ring — the newest is dropped, queued edges are kept). force (closure
 * edges: rebind/migration neutralization) instead drops the OLDEST queued
 * command on a full ring: a state-closing edge must never be lost, or an
 * already-drained press stays active forever. */
static int push(uint8_t seat, uint8_t slot, uint8_t kind, enum rvn_action a,
                uint8_t edge, int16_t value, int32_t code, uint32_t pseq,
                int force)
{
  struct rvn_cmdq *q;
  struct rvn_cmd *c;
  uint32_t next;

  if (seat >= RVN_SEAT_MAX) {
    g_in.dropped++;
    return -1;
  }
  q = &g_in.q[seat];
  next = (q->head + 1) % RVN_CMD_RING;
  if (next == q->tail) {
    if (!force) {
      g_in.dropped++; /* flood: drop the newest, keep queued edges */
      return -1;
    }
    /* A closure edge wins over the oldest *data* command — but never over
     * another closure (evicting a queued release would stick that input
     * active forever). Only a ring of closures alone sacrifices its own
     * oldest, FIFO. */
    {
      uint32_t v = q->tail;
      while (v != q->head && cmd_is_closure(&q->q[v]))
        v = (v + 1) % RVN_CMD_RING;
      if (v == q->head) {
        /* The ring holds closures exclusively. Closures are idempotent per
         * action: another closure for an action that already has one
         * queued is redundant and skipped. Only distinct actions beyond
         * capacity lose information there — the documented deterministic
         * choice is FIFO, the oldest gives way. */
        for (uint32_t i = q->tail; i != q->head; i = (i + 1) % RVN_CMD_RING) {
          if (q->q[i].action == (uint8_t)a)
            return 0; /* already neutralized by a queued closure */
        }
        v = q->tail;
      }
      /* The evicted data command never reaches the consumer: roll back
       * exactly ITS OWN tracking via the carried code — other held
       * buttons of the same action keep their pairing. An evicted axis
       * value is only owed when NO newer command of the same axis is
       * still queued behind it: the consumer receives that newer value,
       * and resurrecting the stale one after a later zero would
       * reactivate a released axis; an eviction also never overwrites an
       * already-owed newer correction with the older evicted value). */
      if (!cmd_is_closure(&q->q[v])) {
        struct rvn_idev *vd = &g_in.dev[q->q[v].slot];
        const struct rvn_cmd *vc = &q->q[v];

        if (vc->edge == RVN_EDGE_PRESS) {
          held_del_gen(vd, vc->code, vc->pseq);
        } else if (vc->edge == RVN_EDGE_HOLD) {
          uint32_t nn = (v + 1) % RVN_CMD_RING;
          for (; nn != q->head; nn = (nn + 1) % RVN_CMD_RING) {
            if (q->q[nn].edge == RVN_EDGE_HOLD && q->q[nn].slot == vc->slot &&
                q->q[nn].code == vc->code)
              break; /* a newer HOLD of the same axis is queued */
          }
          if (nn == q->head &&
              !(g_in.neutralizing && vc->code == g_in.neutralize_code) &&
              !axis_is_stale(vd, vc->code))
            axis_mark_stale(vd, vc->code, vc->value);
        }
      }
      for (uint32_t i = v; i != q->head;) {
        uint32_t nx = (i + 1) % RVN_CMD_RING;

        q->q[i] = q->q[nx];
        i = nx;
      }
      q->head = (q->head + RVN_CMD_RING - 1) % RVN_CMD_RING;
      g_in.dropped++;
      next = (q->head + 1) % RVN_CMD_RING;
    }
  }
  c = &q->q[q->head];
  memset(c, 0, sizeof *c);
  c->tick = g_in.tick;
  c->value = value;
  c->code = code;
  c->pseq = pseq;
  c->seat = seat;
  c->slot = (uint8_t)slot;
  c->kind = kind;
  c->action = (uint8_t)a;
  c->edge = edge;
  q->head = next;
  return 0;
}

void rvn_input_set_context(enum rvn_in_ctx ctx)
{
  if (ctx == g_in.ctx)
    return;
  g_in.ctx = ctx;
  if (ctx != RVN_CTX_GAMEPLAY)
    return;
  /* D-003a: a finger held while the menu closes must never leak into
   * gameplay — clear touch held/axis state and purge queued touch commands
   * (arrival order of survivors preserved). */
  for (uint32_t i = 0; i < RVN_DEVICE_MAX; i++) {
    if (g_in.dev[i].pub.connected && g_in.dev[i].pub.kind == RVN_DEV_TOUCH) {
      g_in.dev[i].held_n = 0;
      g_in.dev[i].axis_n = 0;
    }
  }
  for (uint8_t s = 0; s < RVN_SEAT_MAX; s++)
    cmdq_filter(&g_in.q[s], keep_not_touch, NULL);
}

enum rvn_in_ctx rvn_input_context(void)
{
  return g_in.ctx;
}

int rvn_input_event(const struct rvn_in_event *ev)
{
  struct rvn_idev *d;
  const struct rvn_bind *bd;
  uint32_t slot;
  int from_touch;
  uint8_t axis;

  if (!ev || ev->kind > RVN_DEV_TOUCH)
    return -1;

  from_touch = ev->kind == RVN_DEV_TOUCH || (ev->flags & RVN_IEV_TOUCHMOUSE);

  /* D-003a menus-only touch: finger and touch-synthesized mouse input is
   * menu-context input; gameplay drops it (counted, real mouse unaffected)
   * BEFORE any state exists to mutate — not even the registry: a gameplay
   * finger tap must not materialize the touch device, claim the reference
   * seat and thereby displace a seated controller. */
  if (from_touch && g_in.ctx == RVN_CTX_GAMEPLAY) {
    g_in.dropped++;
    return 0;
  }

  /* Pointer bookkeeping: a real mouse writes window pixels, a finger event
   * writes normalized 0..32767 — the pointer kind tells the consumer which
   * (header contract). Touch-synthesized mouse events never write the
   * pointer: their window pixels would mix coordinate systems for the same
   * touch whose finger event is already authoritative. */
  if ((ev->kind == RVN_DEV_MOUSE && !from_touch) ||
      (ev->kind == RVN_DEV_TOUCH && !(ev->flags & RVN_IEV_TOUCHMOUSE) &&
       g_in.ctx == RVN_CTX_MENU)) {
    g_in.ptr.valid = 1;
    g_in.ptr.kind = (uint8_t)ev->kind;
    g_in.ptr.x = ev->x;
    g_in.ptr.y = ev->y;
  }

  if (ev->flags & RVN_IEV_MOTION)
    return 0; /* pointer-only update */

  /* Materialize kb/mouse/touch lazily (SDL has no add-events for them);
   * unknown pads attach too, so input can never race its hotplug event. */
  d = dev_find(ev->id, ev->kind);
  if (!d) {
    if (rvn_input_device_attach(ev->id, ev->kind) != 0)
      return 0; /* table full — nothing to route through */
    d = dev_find(ev->id, ev->kind);
    if (!d)
      return 0;
  }
  slot = (uint32_t)(d - g_in.dev);

  axis = (ev->flags & RVN_IEV_AXIS) != 0;
  bd = bind_lookup(ev->kind, ev->code, axis);
  if (!bd)
    return 0; /* unmapped input is ignored silently */

  /* Pending admission (no seat): input pauses safely instead of routing
   * (MASTER-PLAN §4 unplug/admission rules — never steal, never block). */
  if (d->pub.seat == RVN_SEAT_NONE) {
    g_in.dropped++;
    if (!d->warn_pending) {
      d->warn_pending = 1;
      rvn_log(RVN_LOG_WARN, "input",
              "input from pending device kind=%u id=%" PRIu32 " dropped",
              (unsigned)ev->kind, ev->id);
    }
    return 0;
  }

  if (axis) {
    /* Axis (RVN_IEV_AXIS): deadzone/scale shaping, emit only when the shaped
     * value changes (bounded queue load, deterministic output for identical
     * event sequences). A deadzone of 0 still shapes passthrough. State
     * (including its capacity) advances only with delivery — a full ring
     * retries later, so a zero return can never be swallowed by overflow. */
    int32_t shaped = axis_shape(ev->value, bd->deadzone, bd->scale);
    const int32_t *last = axis_last(d, ev->code);

    if (last && *last == shaped)
      return 0;
    if (!last && d->axis_n >= RVN_AXIS_MAX) {
      g_in.dropped++; /* no tracking slot: refuse rather than duplicate */
      return 0;
    }
    if (push(d->pub.seat, (uint8_t)slot, d->pub.kind, bd->action,
             RVN_EDGE_HOLD, (int16_t)shaped, ev->code, 0, shaped == 0) != 0) {
      /* Rejected by a full ring: owe the newest value so the tick retry
       * flushes it — a resting stick would never re-send it (closures
       * force-deliver and never land here). */
      axis_mark_stale(d, ev->code, shaped);
      return 0;
    }
    axis_store(d, ev->code, shaped);
    return 0;
  }

  /* Buttons (kb/mouse/pad/touch): PRESS/RELEASE edges via the held set; the
   * permille scale carries only the sign here, so inverted bindings (kb 's'
   * = move_y -1000) press with -1. Held state (including its capacity)
   * advances only with delivery — a full ring retries later, and a press we
   * cannot track is refused outright so its release can never go missing. */
  if (ev->value) {
    if (held_has(d, ev->code))
      return 0; /* auto-repeat or a stuck source — no synthetic edges */
    if (d->held_n >= RVN_HELD_MAX) {
      g_in.dropped++; /* untrackable press would lose its release */
      return 0;
    }
    {
      uint32_t gen = ++g_in.press_seq;

      if (push(d->pub.seat, (uint8_t)slot, d->pub.kind, bd->action,
               RVN_EDGE_PRESS, bd->scale < 0 ? -1 : 1, ev->code, gen,
               0) != 0)
        return 0;
      held_add(d, ev->code, gen);
    }
  } else {
    if (!held_has(d, ev->code))
      return 0; /* release without press (e.g. across a context switch) */
    if (push(d->pub.seat, (uint8_t)slot, d->pub.kind, bd->action,
             RVN_EDGE_RELEASE, 0, ev->code, 0, 1) != 0)
      return 0;
    held_del(d, ev->code);
  }
  return 0;
}

int rvn_input_pointer(int32_t *x, int32_t *y, uint8_t *kind)
{
  if (!g_in.ptr.valid)
    return 0;
  if (x)
    *x = g_in.ptr.x;
  if (y)
    *y = g_in.ptr.y;
  if (kind)
    *kind = g_in.ptr.kind;
  return 1;
}

void rvn_input_begin_tick(uint64_t tick_index)
{
  g_in.tick = tick_index;
  /* Commands still queued when a tick begins were gathered for this tick —
   * restamp them so a drained command always carries its consumption tick
   * (events polled between ticks would otherwise keep a stale stamp). */
  for (uint8_t s = 0; s < RVN_SEAT_MAX; s++) {
    struct rvn_cmdq *q = &g_in.q[s];

    for (uint32_t i = q->tail; i != q->head; i = (i + 1) % RVN_CMD_RING)
      q->q[i].tick = tick_index;
  }
  /* Retry axis corrections an overload eviction swallowed: a resting stick
   * sends no further events, so the owed value must flush here — the
   * consumer would otherwise keep a stale deflection forever. Best effort:
   * a still-full ring retries on the next tick. */
  for (uint32_t i = 0; i < RVN_DEVICE_MAX; i++) {
    struct rvn_idev *d = &g_in.dev[i];

    if (!d->pub.connected || d->pub.seat == RVN_SEAT_NONE)
      continue;
    for (uint8_t a = 0; a < d->axis_n; a++) {
      const struct rvn_bind *b;

      if (d->axis[a].val != INT32_MIN)
        continue;
      b = table_find(&g_in.binds, d->pub.kind, d->axis[a].code, 1);
      if (!b) {
        axis_del(d, d->axis[a].code); /* unbound meanwhile: drop the debt */
        a--; /* swap-delete moved a new entry into place */
        continue;
      }
      if (push(d->pub.seat, (uint8_t)i, d->pub.kind, b->action,
               RVN_EDGE_HOLD, (int16_t)d->axis[a].owed, d->axis[a].code, 0,
               0) == 0)
        d->axis[a].val = d->axis[a].owed; /* tracking re-synced */
    }
  }
}

int rvn_input_take(uint8_t seat, struct rvn_cmd *out)
{
  struct rvn_cmdq *q;

  if (seat >= RVN_SEAT_MAX || !out)
    return 0;
  q = &g_in.q[seat];
  if (q->tail == q->head)
    return 0;
  *out = q->q[q->tail];
  q->tail = (q->tail + 1) % RVN_CMD_RING;
  return 1;
}

uint32_t rvn_input_dropped(void)
{
  return g_in.dropped;
}

/* --- lifecycle ------------------------------------------------------------------ */

/* Closes every open SDL controller handle (shutdown and defensive init). */
static void close_controllers(void)
{
  for (uint32_t i = 0; i < RVN_DEVICE_MAX; i++) {
    if (g_in.dev[i].gc) {
      SDL_GameControllerClose(g_in.dev[i].gc);
      g_in.dev[i].gc = NULL;
    }
  }
}

void rvn_input_init(void)
{
  close_controllers();
  memset(&g_in, 0, sizeof g_in);
  g_in.init = 1;
  g_in.ctx = RVN_CTX_MENU;
  rvn_input_bindings_default(&g_in.binds);
}

void rvn_input_shutdown(void)
{
  close_controllers();
  memset(&g_in, 0, sizeof g_in);
}

/* --- SDL2 adapter ------------------------------------------------------------------ */

int rvn_input_sdl_event(const void *sdl_event)
{
  const SDL_Event *e = sdl_event;
  struct rvn_in_event iev;

  if (!e)
    return -1;
  memset(&iev, 0, sizeof iev);
  switch (e->type) {
  case SDL_KEYDOWN:
  case SDL_KEYUP:
    if (e->type == SDL_KEYDOWN && e->key.repeat)
      return 0; /* auto-repeat must not synthesize edges */
    iev.kind = RVN_DEV_KB;
    iev.id = KB_ID;
    iev.code = (int32_t)e->key.keysym.sym;
    iev.value = e->type == SDL_KEYDOWN;
    break;
  case SDL_MOUSEBUTTONDOWN:
  case SDL_MOUSEBUTTONUP:
    if (e->button.which == SDL_TOUCH_MOUSEID) {
      /* Touch-synthesized mouse press: routes as touch (D-003a filter).
       * The synthesis is a duplicate of a finger event and obeys the same
       * count discipline: while any finger still rests, the synth copy
       * carries no button edge (MOTION), or lifting the mouse-leading
       * finger of two would release the tap the other finger holds. */
      iev.kind = RVN_DEV_TOUCH;
      iev.id = TOUCH_ID;
      iev.code = e->button.button;
      iev.value = e->type == SDL_MOUSEBUTTONDOWN;
      iev.x = e->button.x;
      iev.y = e->button.y;
      iev.flags = RVN_IEV_TOUCHMOUSE;
      if (g_in.touch_fingers != 0)
        iev.flags |= RVN_IEV_MOTION;
    } else {
      iev.kind = RVN_DEV_MOUSE;
      iev.id = e->button.which;
      iev.code = e->button.button;
      iev.value = e->type == SDL_MOUSEBUTTONDOWN;
      iev.x = e->button.x;
      iev.y = e->button.y;
    }
    break;
  case SDL_MOUSEMOTION:
    if (e->motion.which == SDL_TOUCH_MOUSEID) {
      iev.kind = RVN_DEV_TOUCH;
      iev.id = TOUCH_ID;
      iev.flags = RVN_IEV_TOUCHMOUSE | RVN_IEV_MOTION;
      iev.x = e->motion.x;
      iev.y = e->motion.y;
    } else {
      iev.kind = RVN_DEV_MOUSE;
      iev.id = e->motion.which;
      iev.flags = RVN_IEV_MOTION;
      iev.x = e->motion.x;
      iev.y = e->motion.y;
    }
    break;
  case SDL_CONTROLLERDEVICEADDED: {
    /* which is the device index here; events flow only while open. A pad
     * that fails to open is never registered — no events could arrive for
     * it and the handle is dropped again immediately. */
    SDL_JoystickID jid = SDL_JoystickGetDeviceInstanceID(e->cdevice.which);
    SDL_GameController *gc = SDL_GameControllerOpen(e->cdevice.which);

    if (gc && jid >= 0 &&
        rvn_input_device_attach((uint32_t)jid, RVN_DEV_PAD) == 0) {
      struct rvn_idev *d = dev_find((uint32_t)jid, RVN_DEV_PAD);

      if (d)
        d->gc = gc; /* closed on REMOVED or input shutdown */
    } else if (gc) {
      SDL_GameControllerClose(gc);
    }
    return 0;
  }
  case SDL_CONTROLLERDEVICEREMOVED: {
    struct rvn_idev *d = dev_find((uint32_t)e->cdevice.which, RVN_DEV_PAD);

    if (d && d->gc) {
      SDL_GameControllerClose(d->gc);
      d->gc = NULL;
    } else {
      SDL_GameController *gc =
          SDL_GameControllerFromInstanceID(e->cdevice.which);

      if (gc)
        SDL_GameControllerClose(gc);
    }
    rvn_input_device_detach((uint32_t)e->cdevice.which, RVN_DEV_PAD);
    return 0;
  }
  case SDL_CONTROLLERBUTTONDOWN:
  case SDL_CONTROLLERBUTTONUP:
    iev.kind = RVN_DEV_PAD;
    iev.id = (uint32_t)e->cbutton.which;
    iev.code = e->cbutton.button;
    iev.value = e->type == SDL_CONTROLLERBUTTONDOWN;
    break;
  case SDL_CONTROLLERAXISMOTION:
    iev.kind = RVN_DEV_PAD;
    iev.id = (uint32_t)e->caxis.which;
    iev.code = e->caxis.axis;
    iev.value = e->caxis.value;
    iev.flags = RVN_IEV_AXIS;
    break;
  case SDL_FINGERDOWN:
  case SDL_FINGERUP:
  case SDL_FINGERMOTION: {
    /* Touch coordinates are normalized 0..1 — store as 0..32767. All touch
     * sources funnel into the single synthetic touch device: a raw touchId
     * (or a touchId != TOUCH_ID) must not create a second device, or the
     * SDL_TOUCH_MOUSEID synthesis of the same tap would duplicate commands
     * (D-003a menus-only policy works on one menu pointer). Button edges
     * follow the down-finger COUNT, not individual finger ids (ids may
     * collide arbitrarily): lifting one of two resting fingers must not
     * release while the other still taps — intermediate fingers update the
     * pointer only (MOTION flag). */
    int down = e->type == SDL_FINGERDOWN;
    int was_any = g_in.touch_fingers != 0;

    if (e->type != SDL_FINGERMOTION) {
      if (down)
        g_in.touch_fingers++;
      else if (g_in.touch_fingers > 0)
        g_in.touch_fingers--; /* clamp: a desynced up cannot underflow */
    }
    iev.kind = RVN_DEV_TOUCH;
    iev.id = TOUCH_ID;
    iev.code = 1;
    iev.value = down;
    iev.x = (int32_t)(e->tfinger.x * 32767.0f);
    iev.y = (int32_t)(e->tfinger.y * 32767.0f);
    if (e->type == SDL_FINGERMOTION ||
        !((down && !was_any) || (!down && was_any && g_in.touch_fingers == 0)))
      iev.flags = RVN_IEV_MOTION; /* pointer-only: no count transition */
    break;
  }
  case SDL_WINDOWEVENT:
    if (e->window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
      /* Key and button releases that happen outside the window never
       * arrive: neutralize every non-touch device's held state (forced
       * closure). Fingers always report FINGERUP, and touch is menu-only
       * (D-003a), so touch devices keep their state. */
      for (uint32_t i = 0; i < RVN_DEVICE_MAX; i++) {
        struct rvn_idev *d = &g_in.dev[i];

        if (d->pub.connected && d->pub.kind != RVN_DEV_TOUCH)
          dev_neutralize(d);
      }
    }
    return 0;
  default:
    return 0; /* window/focus/etc. events are not input */
  }
  return rvn_input_event(&iev);
}
