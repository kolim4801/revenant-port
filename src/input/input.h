/* SPDX-License-Identifier: GPL-3.0-or-later */
/* input: Device-to-seat ownership, action mapping, menu focus and tick-stamped
 * commands (MASTER-PLAN §6). L0-4: multi-seat device registry (couch-coop
 * groundwork, D-003d), data-driven bindings, controller hotplug/adoption,
 * menus-only touch policy (D-003a) and tick-stamped commands as replay input
 * (D-010). The public API is SDL-free — the SDL2 adapter is rvn_input_sdl_event
 * at the bottom; platform.c forwards raw events through it via main. */
#ifndef RVN_INPUT_H
#define RVN_INPUT_H

#include <stdint.h>

#include "core/core.h"

/* Component identity — one per src/ module (family convention swat3-port L0-1). */
const char *rvn_input_component(void);

/* --- Seats and devices (couch-coop groundwork, MASTER-PLAN §5) -----------
 * Seat 0 is the reference seat: mouse+keyboard (and the menus-only touch
 * pointer) always join seat 0 (D-003c reference input) — a controller that
 * had adopted the still-empty seat 0 yields to the next free seat when they
 * arrive. Controllers adopt the lowest seat that holds no connected device —
 * new devices never steal an assigned seat (MASTER-PLAN §4). A seat whose
 * last device disconnected is paused (input dropped, no stuck held state)
 * until another device adopts it. Device IDs are runtime identities only and
 * are never persisted as gameplay identity (§5). */
#define RVN_SEAT_MAX 4u
#define RVN_SEAT_NONE 0xffu
#define RVN_DEVICE_MAX 8u

enum rvn_dev_kind {
  RVN_DEV_KB = 0,
  RVN_DEV_MOUSE,
  RVN_DEV_PAD,
  RVN_DEV_TOUCH,
};

struct rvn_device {
  uint32_t id;           /* SDL instance id (pad/mouse) or synthetic (kb/touch) */
  uint8_t kind;          /* enum rvn_dev_kind */
  uint8_t seat;          /* owning seat or RVN_SEAT_NONE (pending admission) */
  uint8_t connected;
};

/* Explicit registry control (tests, SDL hotplug adapter). Attach runs the
 * adoption rule; detach purges the device's queued commands (they must not
 * reach the sim once the seat pauses or is re-adopted), pauses a seat left
 * empty and re-runs adoption for pending pads in registration order.
 * Returns 0 on success, -1 on a full table or duplicate (kind,id). */
int rvn_input_device_attach(uint32_t id, enum rvn_dev_kind kind);
int rvn_input_device_detach(uint32_t id, enum rvn_dev_kind kind);
/* Snapshot accessors: rvn_input_device returns NULL for an empty slot.
 * rvn_input_device_seat resolves by (kind,id) to RVN_SEAT_NONE when absent. */
const struct rvn_device *rvn_input_device(uint32_t slot);
uint32_t rvn_input_device_count(void);
uint8_t rvn_input_device_seat(uint32_t id, enum rvn_dev_kind kind);
int rvn_input_seat_paused(uint8_t seat); /* 1 paused, 0 not/-1 bad seat */

/* --- Actions and bindings (data-driven, MASTER-PLAN §4) ------------------
 * Bindings are action-based, never code-path-specific. The L0 action set is
 * a synthetic placeholder inventory; the real enumeration of every original
 * action arrives with OWN-2 and may only grow/replace names, never silently
 * renumber consumed IDs. Menu-class actions work in every context; gameplay-
 * class actions are refused for touch bindings outright (D-003a guard). */
enum rvn_action {
  RVN_ACT_NONE = 0,
  RVN_ACT_MENU_CONFIRM = 1,
  RVN_ACT_MENU_BACK = 2,
  RVN_ACT_PAUSE = 3,
  RVN_ACT_MOVE_X = 4,
  RVN_ACT_MOVE_Y = 5,
  RVN_ACT_ATTACK = 6,
  RVN_ACT_INTERACT = 7,
  RVN_ACT_CAM_TRANSFER = 8, /* L0-6 coop: camera hand-off request/accept */
  RVN_ACT_CAST = 9, /* L3 spell casting */
};

/* "menu_confirm"|"menu_back"|... (case-insensitive); 0 on match. */
int rvn_action_parse(const char *name, enum rvn_action *out);
const char *rvn_action_name(enum rvn_action a);
int rvn_action_is_menu(enum rvn_action a); /* menu-class (menus, pause) */

#define RVN_BIND_MAX 64u

struct rvn_bind {
  enum rvn_dev_kind kind;
  int32_t code;        /* SDL key sym / mouse button / pad button-or-axis */
  enum rvn_action action;
  int16_t scale;       /* axis permille, 1000 = unchanged */
  uint16_t deadzone;   /* axis deadzone in raw units, applied before scale */
  uint8_t axis;        /* pad only: 1 = code is an SDL_GameControllerAxis —
                        * SDL button and axis enums are separate spaces that
                        * both start at 0, so (kind, code) alone is ambiguous */
};

struct rvn_bind_table {
  uint32_t n;
  struct rvn_bind b[RVN_BIND_MAX];
};

/* Synthetic default table (codes are SDL constants; provisional per §4). */
void rvn_input_bindings_default(struct rvn_bind_table *t);
/* Validates and installs a table (rejects overflow, NONE actions and
 * gameplay-class actions bound to touch — D-003a). 0 ok, -1 rejected. */
int rvn_input_bindings_set(const struct rvn_bind_table *t);
/* Data-driven overlay on top of the defaults: [input] keys
 *   bind.<kind>.<code> = <action>  (kind: kb|mouse|pad|axis|touch; "axis"
 *   addresses pad axes — buttons and axes are separate SDL enums both
 *   starting at 0, so they need distinct tokens)
 * applied (and *skipped entries counted*) into out, which is first reset to
 * the defaults. Unknown kinds/actions and oversized tables are skipped,
 * never fatal. Returns 0/-1 on NULL arguments only. */
int rvn_input_bindings_load_ini(const struct rvn_settings *ini,
                                struct rvn_bind_table *out, uint32_t *applied,
                                uint32_t *skipped);

/* --- Contexts and the menus-only touch policy (D-003a) --------------------
 * SDL synthesizes mouse events from touch (SDL_TOUCH_MOUSEID); those and all
 * finger events are menu-context input only. In RVN_CTX_GAMEPLAY they are
 * suppressed and counted as dropped; real mouse input is unaffected.
 * Switching to GAMEPLAY clears held button/finger state and purges queued
 * touch commands, so closing a menu with a finger down can never issue
 * movement or an attack (MASTER-PLAN §4 touch rules). */
enum rvn_in_ctx {
  RVN_CTX_MENU = 0,
  RVN_CTX_GAMEPLAY, /* editor world viewports count as gameplay (§4) */
};

void rvn_input_set_context(enum rvn_in_ctx ctx);
enum rvn_in_ctx rvn_input_context(void);

/* --- SDL-free event ingestion ---------------------------------------------
 * One abstract input event; tests drive the whole pipeline through this, the
 * SDL2 adapter below fills the same struct. x/y carry pointer coordinates
 * (mouse: window pixels; touch: normalized 0..32767) and update the menu
 * pointer regardless of bindings — except touch-synthesized mouse events,
 * whose window pixels never overwrite the touch pointer: the finger event
 * of the same touch is authoritative. */
#define RVN_IEV_TOUCHMOUSE 1u /* synthesized from touch (SDL_TOUCH_MOUSEID) */
#define RVN_IEV_MOTION 2u     /* pointer-only update, no command */
#define RVN_IEV_AXIS 4u       /* code is a pad axis, not a button */

struct rvn_in_event {
  enum rvn_dev_kind kind;
  uint32_t id;
  int32_t code;
  int32_t value;  /* button 1/0; axis -32768..32767 */
  int32_t x, y;
  uint32_t flags; /* RVN_IEV_* */
};

int rvn_input_event(const struct rvn_in_event *ev); /* 0 ok, -1 on NULL */

/* Last pointer position seen from any non-suppressed source. Returns 1 with
 * *kind set (enum rvn_dev_kind) when a pointer was recorded, else 0. */
int rvn_input_pointer(int32_t *x, int32_t *y, uint8_t *kind);

/* --- Tick-stamped commands (D-010 replay input) ----------------------------
 * Commands queue per seat in arrival order (deterministic for identical
 * event sequences) and carry the tick they are *consumed* in: a command
 * still queued when rvn_input_begin_tick starts tick N is restamped to N, so
 * events gathered between ticks never leak a stale stamp. Buttons emit
 * PRESS/RELEASE edges; axes emit only on shaped-value change. Presses are
 * best-effort — held/axis state advances only once the command is actually
 * queued, so a press refused by a full ring retries with the next event —
 * while closure edges (releases, axis zeroes, rebind/migration
 * neutralizations) force-deliver by dropping the OLDEST queued command: SDL
 * never re-fires a button-up, so a lost release would leave an input active
 * forever. An axis update rejected or evicted by a full ring is OWED and
 * retried by rvn_input_begin_tick — a resting stick never re-sends it (an
 * evicted value is only owed while no newer command of its axis is
 * queued, so a later zero can never be resurrected).
 * forever. Input from devices without a
 * rvn_input_dropped instead of queueing. */
enum rvn_cmd_edge {
  RVN_EDGE_HOLD = 0, /* axis update / repeated state */
  RVN_EDGE_PRESS = 1,
  RVN_EDGE_RELEASE = 2,
};

#define RVN_CMD_RING 96u /* per seat; overflow drops newest and counts */
#define RVN_HELD_MAX 24u /* per device: tracked held buttons; one more press
                          * is refused (dropped) rather than losing its
                          * release edge */

struct rvn_cmd {
  uint64_t tick;
  int16_t value;     /* button 0/1, axis -32767..32767 after deadzone/scale */
  uint32_t pseq;      /* press generation: rollback only untracks the exact
                      * press generation an evicted PRESS belongs to (a later
                      * press of the same code keeps its tracking) */
  int32_t code;      /* originating button/axis code — lets the queue layer
                      * roll back exactly this command's device tracking if
                      * overload eviction drops it before delivery */
  uint8_t seat;
  uint8_t slot;      /* registry slot of the originating device */
  uint8_t kind;      /* enum rvn_dev_kind of the originating device */
  uint8_t action;    /* enum rvn_action */
  uint8_t edge;      /* enum rvn_cmd_edge */
};

void rvn_input_begin_tick(uint64_t tick_index);
/* Drains one queued command for the seat (arrival order); 1 taken, 0 empty. */
int rvn_input_take(uint8_t seat, struct rvn_cmd *out);
uint32_t rvn_input_dropped(void);

/* --- Lifecycle -------------------------------------------------------------- */
/* Resets registry, defaults the bindings, context MENU, pointer invalid. */
void rvn_input_init(void);
void rvn_input_shutdown(void); /* logs nothing; safe when not init'ed */

/* SDL2 adapter (implementation detail lives in input.c, SDL linked PRIVATE):
 * casts sdl_event to SDL_Event and routes key/mouse/controller/touch events,
 * controller hotplug (open/close included) and touch-synthesized mouse events
 * into the pipeline above. Returns 0 ok, -1 on NULL. */
int rvn_input_sdl_event(const void *sdl_event);

#endif /* RVN_INPUT_H */
