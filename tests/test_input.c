/* SPDX-License-Identifier: GPL-3.0-or-later */
/* L0-4 input gate: multi-seat registry adoption/hotplug (no seat stealing,
 * pause + re-adoption), data-driven bindings with INI overlay and the D-003a
 * touch guard, menus-only touch policy incl. SDL_TOUCH_MOUSEID filtering and
 * held-state clearing across context switches, tick-stamped command edges and
 * full-pipeline determinism (identical event sequence => identical commands).
 * The SDL adapter is exercised with crafted SDL_Event structs (no SDL init
 * needed — hotplug open/close paths stay with real SDL runs). Plain C11, no
 * framework: CHECK returns nonzero on first failure (NDEBUG-safe). */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include <SDL.h>

#include "core/core.h"
#include "input/input.h"

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
      return 1;                                                        \
    }                                                                  \
  } while (0)

/* Drain every seat into out (arrival order per seat), return the count. */
static uint32_t drain(struct rvn_cmd *out, uint32_t cap)
{
  uint32_t n = 0;

  for (uint8_t s = 0; s < RVN_SEAT_MAX; s++) {
    while (n < cap && rvn_input_take(s, &out[n]))
      n++;
  }
  return n;
}

/* Fills *e and returns it so call sites can pass the result as a pointer. */
static struct rvn_in_event *mk_ev(struct rvn_in_event *e, uint8_t kind,
                                  uint32_t id, int32_t code, int32_t value)
{
  memset(e, 0, sizeof *e);
  e->kind = kind;
  e->id = id;
  e->code = code;
  e->value = value;
  return e;
}

int main(void)
{
  struct rvn_bind_table bt;
  struct rvn_cmd cmds[32];
  struct rvn_in_event ev;
  struct rvn_settings ini;
  int32_t px, py;
  uint8_t pk;
  uint32_t applied, skipped, n;
  char err[128];

  rvn_log_init(RVN_LOG_OFF, NULL);
  CHECK(strcmp(rvn_input_component(), "input") == 0);

  /* --- bindings: defaults, D-003a guard, INI overlay ------------------- */
  rvn_input_init();
  CHECK(rvn_input_context() == RVN_CTX_MENU);
  rvn_input_bindings_default(&bt);
  CHECK(bt.n > 0 && bt.n <= RVN_BIND_MAX);
  CHECK(strcmp(rvn_action_name(RVN_ACT_ATTACK), "attack") == 0);
  CHECK(rvn_action_is_menu(RVN_ACT_PAUSE) && !rvn_action_is_menu(RVN_ACT_ATTACK));

  /* touch may never carry a gameplay-class action (D-003a) */
  rvn_input_bindings_default(&bt);
  bt.b[0].kind = RVN_DEV_TOUCH;
  bt.b[0].action = RVN_ACT_ATTACK;
  CHECK(rvn_input_bindings_set(&bt) == -1);
  /* rejected set keeps the installed defaults intact */
  rvn_input_begin_tick(1);
  CHECK(rvn_input_event(
            &(struct rvn_in_event){ RVN_DEV_KB, 1, SDLK_RETURN, 1, 0, 0, 0 }) ==
        0);
  CHECK(rvn_input_take(0, &cmds[0]) == 1 && cmds[0].action == RVN_ACT_MENU_CONFIRM);
  CHECK(rvn_input_take(0, &cmds[0]) == 0);

  CHECK(rvn_input_bindings_load_ini(NULL, &bt, &applied, &skipped) == -1);
  CHECK(rvn_settings_load(RVN_FIXTURE_DIR "/bindings.ini", &ini, err,
                          sizeof err) == 0);
  CHECK(rvn_input_bindings_load_ini(&ini, &bt, &applied, &skipped) == 0);
  CHECK(applied == 5);
  CHECK(skipped == 4);
  CHECK(rvn_input_bindings_set(&bt) == 0);
  rvn_input_begin_tick(2);
  CHECK(rvn_input_event(&(struct rvn_in_event){ RVN_DEV_KB, 1, SDLK_SPACE, 1, 0,
                                                0, 0 }) == 0);
  CHECK(rvn_input_take(0, &cmds[0]) == 1 && cmds[0].action == RVN_ACT_ATTACK);
  CHECK(rvn_input_event(&(struct rvn_in_event){ RVN_DEV_TOUCH, 1, 1, 1, 0, 0,
                                                0 }) == 0);
  CHECK(rvn_input_take(0, &cmds[0]) == 1 && cmds[0].action == RVN_ACT_MENU_BACK);
  /* axis overlay entry routes as a shaped axis HOLD; pad button code 3 is
   * unmapped, proving axis and button namespaces stay separate */
  CHECK(rvn_input_event(&(struct rvn_in_event){ RVN_DEV_PAD, 31, 3, 20000, 0,
                                                0, RVN_IEV_AXIS }) == 0);
  CHECK(rvn_input_take(1, &cmds[0]) == 1 && cmds[0].action == RVN_ACT_ATTACK &&
        cmds[0].edge == RVN_EDGE_HOLD && cmds[0].value > 0);
  /* the same pad code 3 without the axis flag is an unmapped *button* */
  CHECK(rvn_input_event(&(struct rvn_in_event){ RVN_DEV_PAD, 31, 3, 1, 0, 0,
                                                0 }) == 0);
  CHECK(rvn_input_take(1, &cmds[0]) == 0);

  /* --- registry: reference seat pinning, pad adoption, no stealing ------ */
  rvn_input_init(); /* restores defaults */
  CHECK(rvn_input_device_attach(1, RVN_DEV_KB) == 0);
  CHECK(rvn_input_device_seat(1, RVN_DEV_KB) == 0);
  CHECK(rvn_input_device_attach(0, RVN_DEV_MOUSE) == 0);
  CHECK(rvn_input_device_seat(0, RVN_DEV_MOUSE) == 0); /* joins seat 0 */
  CHECK(rvn_input_device_attach(1, RVN_DEV_TOUCH) == 0);
  CHECK(rvn_input_device_seat(1, RVN_DEV_TOUCH) == 0);
  CHECK(rvn_input_device_attach(1, RVN_DEV_KB) == -1); /* duplicate */
  for (uint32_t id = 11; id <= 13; id++) {
    CHECK(rvn_input_device_attach(id, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_seat(id, RVN_DEV_PAD) == (uint8_t)(id - 10));
  }
  CHECK(rvn_input_device_attach(14, RVN_DEV_PAD) == 0); /* no seat free */
  CHECK(rvn_input_device_seat(14, RVN_DEV_PAD) == RVN_SEAT_NONE);
  CHECK(rvn_input_device_attach(15, RVN_DEV_PAD) == 0);
  CHECK(rvn_input_device_seat(15, RVN_DEV_PAD) == RVN_SEAT_NONE);
  CHECK(rvn_input_device_count() == 8);
  CHECK(rvn_input_device_attach(16, RVN_DEV_PAD) == -1); /* table full */

  /* unplug pauses the vacated seat, then pending pads re-adopt in order —
   * the pause window is observable only while no pad is pending (below) */
  CHECK(rvn_input_device_detach(13, RVN_DEV_PAD) == 0);
  CHECK(rvn_input_device_seat(14, RVN_DEV_PAD) == 3); /* oldest pending */
  CHECK(rvn_input_seat_paused(3) == 0); /* re-adoption clears the pause */
  CHECK(rvn_input_device_seat(15, RVN_DEV_PAD) == RVN_SEAT_NONE);
  CHECK(rvn_input_device_detach(12, RVN_DEV_PAD) == 0);
  CHECK(rvn_input_device_seat(15, RVN_DEV_PAD) == 2);
  CHECK(rvn_input_device_detach(14, RVN_DEV_PAD) == 0);
  CHECK(rvn_input_seat_paused(3) == 1); /* no pending pad left */
  CHECK(rvn_input_device_attach(13, RVN_DEV_PAD) == 0); /* reconnect */
  CHECK(rvn_input_device_seat(13, RVN_DEV_PAD) == 3);
  CHECK(rvn_input_seat_paused(3) == 0);
  CHECK(rvn_input_device_detach(99, RVN_DEV_PAD) == -1);
  CHECK(rvn_input_seat_paused(0) == 0 && rvn_input_seat_paused(1) == 0);

  /* --- hotplug held-state safety + pending admission -------------------- */
  rvn_input_init();
  CHECK(rvn_input_device_attach(21, RVN_DEV_PAD) == 0);
  CHECK(rvn_input_device_seat(21, RVN_DEV_PAD) == 0); /* empty seat 0 */
  rvn_input_begin_tick(10);
  CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 21, SDL_CONTROLLER_BUTTON_A, 1)) ==
        0);
  CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
        cmds[0].action == RVN_ACT_MENU_CONFIRM && cmds[0].edge == RVN_EDGE_PRESS);
  CHECK(rvn_input_device_detach(21, RVN_DEV_PAD) == 0);
  CHECK(rvn_input_device_attach(22, RVN_DEV_PAD) == 0);
  CHECK(rvn_input_device_seat(22, RVN_DEV_PAD) == 0);
  /* the replacement pad starts clean: no phantom release, fresh edges only */
  CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 22, SDL_CONTROLLER_BUTTON_A, 0)) ==
        0);
  CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
        cmds[0].edge == RVN_EDGE_RELEASE); /* unplug closed the drained press */
  CHECK(rvn_input_take(0, &cmds[0]) == 0);
  CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 22, SDL_CONTROLLER_BUTTON_A, 0)) ==
        0); /* release without press is ignored */
  CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 22, SDL_CONTROLLER_BUTTON_A, 1)) ==
        0);
  CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 22, SDL_CONTROLLER_BUTTON_A, 1)) ==
        0); /* held repeat: no synthetic edge */
  CHECK(rvn_input_take(0, &cmds[0]) == 1 && cmds[0].edge == RVN_EDGE_PRESS);
  CHECK(rvn_input_take(0, &cmds[0]) == 0);

  /* pending devices pause admission: input counts as dropped, never queues */
  {
    uint32_t before = rvn_input_dropped();

    CHECK(rvn_input_device_attach(23, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_seat(23, RVN_DEV_PAD) == 1);
    CHECK(rvn_input_device_attach(24, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_seat(24, RVN_DEV_PAD) == 2);
    CHECK(rvn_input_device_attach(25, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_seat(25, RVN_DEV_PAD) == 3);
    CHECK(rvn_input_device_attach(26, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_seat(26, RVN_DEV_PAD) == RVN_SEAT_NONE);
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 26, SDL_CONTROLLER_BUTTON_A, 1)) ==
          0);
    n = drain(cmds, 32);
    CHECK(n == 0);
    CHECK(rvn_input_dropped() == before + 1);
  }

  /* --- menus-only touch policy incl. SDL_TOUCH_MOUSEID (D-003a) --------- */
  rvn_input_init();
  {
    SDL_Event se;

    /* menu context: the finger event is the authoritative touch pointer
     * (normalized 0..32767); the SDL_TOUCH_MOUSEID synthesis of the same
     * tap flows as menu input but its window pixels never clobber the
     * pointer with a second coordinate system */
    memset(&se, 0, sizeof se);
    se.type = SDL_FINGERDOWN;
    se.tfinger.touchId = 1;
    se.tfinger.x = 0.25f;  /* -> 8191 normalized */
    se.tfinger.y = 0.125f; /* -> 4095 */
    CHECK(rvn_input_sdl_event(&se) == 0);
    se.type = SDL_MOUSEBUTTONDOWN;
    se.button.which = SDL_TOUCH_MOUSEID;
    se.button.button = SDL_BUTTON_LEFT;
    se.button.x = 100; /* window pixels — must not reach the pointer */
    se.button.y = 50;
    CHECK(rvn_input_sdl_event(&se) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].kind == RVN_DEV_TOUCH &&
          cmds[0].action == RVN_ACT_MENU_CONFIRM);
    CHECK(rvn_input_pointer(&px, &py, &pk) == 1 && px == 8191 && py == 4095 &&
          pk == RVN_DEV_TOUCH);

    /* closing the menu purges queued touch commands and held state; the
     * finger carries the same coordinates so the "unchanged" check below
     * exercises the gameplay suppression, not a menu pointer move */
    CHECK(rvn_input_event(&(struct rvn_in_event){ RVN_DEV_TOUCH, 1, 1, 1, 100,
                                                  50, 0 }) == 0); /* finger dn */
    rvn_input_set_context(RVN_CTX_GAMEPLAY);
    CHECK(rvn_input_context() == RVN_CTX_GAMEPLAY);
    n = drain(cmds, 32);
    CHECK(n == 0); /* queued MENU_CONFIRM press purged, nothing leaks */

    /* gameplay: touch-synthesized mouse and finger input are suppressed */
    se.type = SDL_MOUSEBUTTONUP;
    CHECK(rvn_input_sdl_event(&se) == 0);
    se.type = SDL_FINGERDOWN;
    se.tfinger.touchId = 1;
    se.tfinger.x = 0.5f;
    se.tfinger.y = 0.25f;
    CHECK(rvn_input_sdl_event(&se) == 0);
    n = drain(cmds, 32);
    CHECK(n == 0);
    CHECK(rvn_input_pointer(&px, &py, &pk) == 1 && px == 100); /* unchanged */
    CHECK(rvn_input_dropped() == 2);

    /* real mouse is the reference path: unaffected in gameplay */
    se.type = SDL_MOUSEBUTTONDOWN;
    se.button.which = 0; /* a real mouse instance id */
    se.button.button = SDL_BUTTON_LEFT;
    se.button.x = 7;
    se.button.y = 9;
    CHECK(rvn_input_sdl_event(&se) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].kind == RVN_DEV_MOUSE && cmds[0].action == RVN_ACT_ATTACK);
    CHECK(rvn_input_pointer(&px, &py, &pk) == 1 && px == 7 && pk == RVN_DEV_MOUSE);

    /* back in a menu, the held finger ends: release-without-press stays
     * quiet (held state was cleared by the context switch) */
    rvn_input_set_context(RVN_CTX_MENU);
    se.type = SDL_FINGERUP;
    CHECK(rvn_input_sdl_event(&se) == 0);
    n = drain(cmds, 32);
    CHECK(n == 0);
    CHECK(rvn_input_dropped() == 2);
  }

  /* --- SDL adapter contracts -------------------------------------------- */
  rvn_input_init();
  {
    SDL_Event se;

    /* keyboard auto-repeat must not synthesize edges */
    memset(&se, 0, sizeof se);
    se.type = SDL_KEYDOWN;
    se.key.keysym.sym = SDLK_SPACE;
    se.key.repeat = 1;
    CHECK(rvn_input_sdl_event(&se) == 0);
    CHECK(drain(cmds, 32) == 0);
    se.key.repeat = 0;
    CHECK(rvn_input_sdl_event(&se) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1);
  }

  /* --- review-gate findings: stamps, overflow atomicity, detach purge,
   * registration-order readoption ---------------------------------------- */
  rvn_input_init();
  {
    /* consumption-tick stamping: undrained commands restamp to the new tick */
    rvn_input_begin_tick(5);
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_KB, 1, SDLK_w, 1)) == 0);
    rvn_input_begin_tick(9);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 && cmds[0].tick == 9);

    /* detach purges the device's queued commands and the seat readopts clean */
    CHECK(rvn_input_device_attach(30, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_seat(30, RVN_DEV_PAD) == 1);
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 30, SDL_CONTROLLER_BUTTON_A,
                                1)) == 0);
    CHECK(rvn_input_device_detach(30, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_take(1, &cmds[0]) == 1 &&
          cmds[0].edge == RVN_EDGE_RELEASE); /* undrained press purged, the
                                              * possibly-drained one closed */
    CHECK(rvn_input_take(1, &cmds[0]) == 0);
    CHECK(rvn_input_device_attach(31, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_seat(31, RVN_DEV_PAD) == 1);
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 31, SDL_CONTROLLER_BUTTON_A,
                                1)) == 0);
    CHECK(rvn_input_take(1, &cmds[0]) == 1); /* fresh pad, fresh edges */

    /* a queued-but-undrained closure survives the detach purge — its press
     * may already be consumed, and the cleared state cannot regenerate it */
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 31, SDL_CONTROLLER_BUTTON_A,
                                0)) == 0); /* RELEASE queued, undrained */
    CHECK(rvn_input_device_detach(31, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_take(1, &cmds[0]) == 1 &&
          cmds[0].edge == RVN_EDGE_RELEASE); /* survived the purge */
    CHECK(rvn_input_take(1, &cmds[0]) == 0);

    /* full-ring semantics: closure edges (release, axis zero) force-deliver
     * by dropping the OLDEST queued command — SDL never re-fires a
     * button-up, so a best-effort release could leave input stuck active;
     * presses stay best-effort and retry with the next event */
    CHECK(rvn_input_device_attach(40, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_seat(40, RVN_DEV_PAD) == 1);
    rvn_input_begin_tick(20);
    {
      uint32_t before = rvn_input_dropped();
      struct rvn_cmd tail3[3];

      for (int i = 0; i < (int)RVN_CMD_RING; i++) /* fill seat 2's ring */
        CHECK(rvn_input_event(&(struct rvn_in_event){
            RVN_DEV_PAD, 40, SDL_CONTROLLER_AXIS_LEFTX, 20000 + i * 10, 0, 0,
            RVN_IEV_AXIS}) == 0);
      CHECK(rvn_input_event(&(struct rvn_in_event){
                RVN_DEV_PAD, 40, SDL_CONTROLLER_AXIS_LEFTX, 0, 0, 0,
                RVN_IEV_AXIS }) == 0); /* axis zero forced past the full ring */
      CHECK(rvn_input_dropped() ==
            before + 2); /* overflowed fill + the displaced oldest */
      CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 40,
                                  SDL_CONTROLLER_BUTTON_A,
                                  1)) == 0); /* press: dropped, not held */
      CHECK(rvn_input_dropped() == before + 3);
      CHECK(rvn_input_take(1, &cmds[0]) == 1 && /* drain one slot */
            cmds[0].edge == RVN_EDGE_HOLD && cmds[0].value != 0);
      CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 40,
                                  SDL_CONTROLLER_BUTTON_A,
                                  1)) == 0); /* retried press: queued */
      n = 0;
      while (rvn_input_take(1, &cmds[0]) == 1) {
        tail3[n % 3] = cmds[0];
        CHECK(cmds[0].tick == 20);
        n++;
      }
      CHECK(n == RVN_CMD_RING - 1); /* ring capacity is RING-1 */
      CHECK(tail3[2].edge == RVN_EDGE_HOLD && tail3[2].value != 0);
      CHECK(tail3[0].value == 0); /* the forced axis zero, still delivered */
      CHECK(tail3[1].edge == RVN_EDGE_PRESS); /* the retried press */
      CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 40,
                                  SDL_CONTROLLER_BUTTON_A,
                                  0)) == 0);
      CHECK(rvn_input_take(1, &cmds[0]) == 1 &&
            cmds[0].edge == RVN_EDGE_RELEASE); /* release: always delivered */
      CHECK(rvn_input_take(1, &cmds[0]) == 0);
    }

    /* readoption follows registration order, not slot order: F (slot 5,
     * registered first) wins the freed seat over the later pad in slot 4 */
    rvn_input_init();
    for (uint32_t id = 50; id <= 57; id++)
      CHECK(rvn_input_device_attach(id, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_detach(54, RVN_DEV_PAD) == 0); /* frees slot 4 */
    CHECK(rvn_input_device_attach(58, RVN_DEV_PAD) == 0); /* recycles slot 4 */
    CHECK(rvn_input_device_seat(58, RVN_DEV_PAD) == RVN_SEAT_NONE);
    CHECK(rvn_input_device_detach(50, RVN_DEV_PAD) == 0); /* frees seat 0 */
    CHECK(rvn_input_device_seat(55, RVN_DEV_PAD) == 0); /* oldest pending */
    CHECK(rvn_input_device_seat(58, RVN_DEV_PAD) == RVN_SEAT_NONE);
  }

  /* --- second review-gate pass: kb direction, touch funnel, axis
   * saturation under negative scale, held-capacity neutralization -------- */
  rvn_input_init();
  {
    /* inverted kb bindings press with -1 (s = move_y -1000 by default) */
    rvn_input_begin_tick(30);
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_KB, 1, SDLK_s, 1)) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 && cmds[0].action == RVN_ACT_MOVE_Y &&
          cmds[0].edge == RVN_EDGE_PRESS && cmds[0].value == -1);

    /* all touch sources funnel into the single touch device: a finger with
     * an alien touchId and the SDL_TOUCH_MOUSEID synthesis of the same tap
     * must not produce a duplicate menu confirm */
    {
      SDL_Event se;

      memset(&se, 0, sizeof se);
      se.type = SDL_FINGERDOWN;
      se.tfinger.touchId = 7; /* != TOUCH_ID */
      se.tfinger.x = 0.75f;
      se.tfinger.y = 0.75f;
      CHECK(rvn_input_sdl_event(&se) == 0);
      se.type = SDL_MOUSEBUTTONDOWN;
      se.button.which = SDL_TOUCH_MOUSEID;
      se.button.button = SDL_BUTTON_LEFT;
      CHECK(rvn_input_sdl_event(&se) == 0);
      CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
            cmds[0].action == RVN_ACT_MENU_CONFIRM);
      CHECK(rvn_input_take(0, &cmds[0]) == 0); /* no duplicate */
    }

    /* negative axis scale saturates instead of wrapping: -32768 at -1000
     * permille shapes to +32767, never -32768-via-int16-wraparound */
    rvn_input_bindings_default(&bt);
    bt.b[bt.n].kind = RVN_DEV_PAD;
    bt.b[bt.n].code = SDL_CONTROLLER_AXIS_RIGHTX;
    bt.b[bt.n].action = RVN_ACT_MOVE_X;
    bt.b[bt.n].scale = -1000;
    bt.b[bt.n].deadzone = 0;
    bt.b[bt.n].axis = 1;
    bt.n++;
    CHECK(rvn_input_bindings_set(&bt) == 0);
    rvn_input_begin_tick(31);
    CHECK(rvn_input_event(&(struct rvn_in_event){
              RVN_DEV_PAD, 60, SDL_CONTROLLER_AXIS_RIGHTX, -32768, 0, 0,
              RVN_IEV_AXIS }) == 0);
    CHECK(rvn_input_take(1, &cmds[0]) == 1 && cmds[0].value == 32767);

    /* an untrackable press is refused rather than delivered and then
     * missing its release: RVN_HELD_MAX+1 held codes -> one drop, and every
     * delivered press still finds its release */
    rvn_input_init();
    rvn_input_bindings_default(&bt);
    bt.n = 0;
    for (uint32_t i = 0; i <= RVN_HELD_MAX; i++) {
      bt.b[i].kind = RVN_DEV_KB;
      bt.b[i].code = (int32_t)(32 + i); /* printable ASCII range */
      bt.b[i].action = RVN_ACT_MOVE_X;
      bt.b[i].scale = 1000;
      bt.b[i].deadzone = 0;
      bt.b[i].axis = 0;
    }
    bt.n = RVN_HELD_MAX + 1;
    CHECK(rvn_input_bindings_set(&bt) == 0);
    rvn_input_begin_tick(32);
    {
      uint32_t before = rvn_input_dropped();

      for (uint32_t i = 0; i <= RVN_HELD_MAX; i++)
        CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_KB, 1, (int32_t)(32 + i),
                                    1)) == 0);
      CHECK(rvn_input_dropped() == before + 1); /* the untrackable press */
      n = drain(cmds, 32);
      CHECK(n == RVN_HELD_MAX);
      for (uint32_t i = 0; i < RVN_HELD_MAX; i++)
        CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_KB, 1, (int32_t)(32 + i),
                                    0)) == 0);
      n = drain(cmds, 32);
      CHECK(n == RVN_HELD_MAX);
      for (uint32_t i = 0; i < n; i++)
        CHECK(cmds[i].edge == RVN_EDGE_RELEASE);
    }
  }

  /* --- third gate pass: reference-seat yield, rebind neutralization ------ */
  rvn_input_init();
  {
    /* a pad that adopted the empty seat 0 yields when the reference input
     * arrives — never sharing seat 0 — and readopts once a seat opens */
    CHECK(rvn_input_device_attach(70, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_seat(70, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_attach(71, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_attach(72, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_attach(73, RVN_DEV_PAD) == 0); /* seats 1,2,3 */
    CHECK(rvn_input_device_attach(1, RVN_DEV_KB) == 0); /* reference */
    CHECK(rvn_input_device_seat(1, RVN_DEV_KB) == 0);
    CHECK(rvn_input_device_seat(70, RVN_DEV_PAD) ==
          RVN_SEAT_NONE); /* yields, no seat left */
    CHECK(rvn_input_device_detach(72, RVN_DEV_PAD) == 0);
    CHECK(rvn_input_device_seat(70, RVN_DEV_PAD) == 2); /* readoption */

    /* rebind while held: SPACE attack -> interact releases ATTACK first;
     * unchanged mappings keep their state across the set */
    rvn_input_begin_tick(40);
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_KB, 1, SDLK_SPACE, 1)) == 0);
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_KB, 1, SDLK_w, 1)) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].action == RVN_ACT_ATTACK);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].action == RVN_ACT_MOVE_Y);
    rvn_input_bindings_default(&bt);
    for (uint32_t i = 0; i < bt.n; i++) {
      if (bt.b[i].kind == RVN_DEV_KB && bt.b[i].code == SDLK_SPACE)
        bt.b[i].action = RVN_ACT_INTERACT;
    }
    CHECK(rvn_input_bindings_set(&bt) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].action == RVN_ACT_ATTACK &&
          cmds[0].edge == RVN_EDGE_RELEASE); /* old action neutralized */
    CHECK(rvn_input_take(0, &cmds[0]) == 0); /* w kept its state */
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_KB, 1, SDLK_SPACE, 0)) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) ==
          0); /* physical release after neutralization stays quiet: the old
               * action saw both edges, the new one never saw a press */
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_KB, 1, SDLK_w, 0)) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].action == RVN_ACT_MOVE_Y); /* same mapping, normal release */

    /* rebind a deflected axis: MOVE_X zeroes out under the old action and
     * restarts tracking under the new one */
    rvn_input_init();
    CHECK(rvn_input_device_attach(80, RVN_DEV_PAD) == 0); /* seat 0 */
    rvn_input_begin_tick(41);
    CHECK(rvn_input_event(&(struct rvn_in_event){
              RVN_DEV_PAD, 80, SDL_CONTROLLER_AXIS_LEFTX, 20000, 0, 0,
              RVN_IEV_AXIS }) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].action == RVN_ACT_MOVE_X && cmds[0].value > 0);
    rvn_input_bindings_default(&bt);
    for (uint32_t i = 0; i < bt.n; i++) {
      if (bt.b[i].kind == RVN_DEV_PAD && bt.b[i].axis == 1 &&
          bt.b[i].code == SDL_CONTROLLER_AXIS_LEFTX)
        bt.b[i].action = RVN_ACT_MOVE_Y;
    }
    CHECK(rvn_input_bindings_set(&bt) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].action == RVN_ACT_MOVE_X &&
          cmds[0].value == 0); /* neutralized under the old action */
    CHECK(rvn_input_take(0, &cmds[0]) == 0);
    CHECK(rvn_input_event(&(struct rvn_in_event){
              RVN_DEV_PAD, 80, SDL_CONTROLLER_AXIS_LEFTX, 20000, 0, 0,
              RVN_IEV_AXIS }) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].action == RVN_ACT_MOVE_Y && cmds[0].value > 0);

    /* seat yield is a clean handoff: the undelivered press is purged from
     * the old seat (it must not trigger a menu action after the pad left),
     * held state closes there, the pad starts fresh on its next seat */
    rvn_input_init();
    CHECK(rvn_input_device_attach(90, RVN_DEV_PAD) == 0); /* seat 0 */
    rvn_input_begin_tick(42);
    CHECK(rvn_input_event(
              mk_ev(&ev, RVN_DEV_PAD, 90, SDL_CONTROLLER_BUTTON_A, 1)) == 0);
    CHECK(rvn_input_device_attach(1, RVN_DEV_KB) == 0); /* pad yields */
    CHECK(rvn_input_device_seat(90, RVN_DEV_PAD) == 1);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].edge == RVN_EDGE_RELEASE &&
          cmds[0].action == RVN_ACT_MENU_CONFIRM); /* closure only */
    CHECK(rvn_input_take(0, &cmds[0]) == 0); /* the press was purged */
    CHECK(rvn_input_event(
              mk_ev(&ev, RVN_DEV_PAD, 90, SDL_CONTROLLER_BUTTON_A, 0)) == 0);
    CHECK(rvn_input_take(1, &cmds[0]) == 0); /* fresh seat: quiet release */
    CHECK(rvn_input_event(
              mk_ev(&ev, RVN_DEV_PAD, 90, SDL_CONTROLLER_BUTTON_A, 1)) == 0);
    CHECK(rvn_input_take(1, &cmds[0]) == 1 &&
          cmds[0].edge == RVN_EDGE_PRESS);

    /* closure edges survive a full ring: the rebind neutralization drops
     * the OLDEST queued command instead of losing the zeroing edge */
    rvn_input_init();
    CHECK(rvn_input_device_attach(91, RVN_DEV_PAD) == 0); /* seat 0 */
    rvn_input_begin_tick(43);
    for (uint32_t i = 0; i < RVN_CMD_RING; i++) /* fill the seat-0 ring */
      CHECK(rvn_input_event(&(struct rvn_in_event){
          RVN_DEV_PAD, 91, SDL_CONTROLLER_AXIS_LEFTX,
          (int32_t)(20000 + i * 10), 0, 0, RVN_IEV_AXIS}) == 0);
    rvn_input_bindings_default(&bt);
    for (uint32_t i = 0; i < bt.n; i++) {
      if (bt.b[i].kind == RVN_DEV_PAD && bt.b[i].axis == 1 &&
          bt.b[i].code == SDL_CONTROLLER_AXIS_LEFTX)
        bt.b[i].action = RVN_ACT_MOVE_Y;
    }
    {
      uint32_t before = rvn_input_dropped();

      CHECK(rvn_input_bindings_set(&bt) == 0); /* neutralize at full ring */
      CHECK(rvn_input_dropped() == before + 1); /* the oldest HOLD gave way */
      n = drain(cmds, 32);
      while (rvn_input_take(0, &cmds[0]) == 1)
        n++;
      CHECK(n == RVN_CMD_RING - 1); /* the ring holds RING-1: stale HOLDs + the closing MOVE_X 0 */
      CHECK(cmds[0].action == RVN_ACT_MOVE_X && cmds[0].value == 0);
    }
  }

  /* --- fourth gate pass: focus-loss closure, closure-safe force eviction */
  rvn_input_init();
  {
    SDL_Event se;

    /* focus loss closes held kb state — releases outside the window never
     * arrive as events */
    memset(&se, 0, sizeof se);
    se.type = SDL_KEYDOWN;
    se.key.keysym.sym = SDLK_w;
    CHECK(rvn_input_sdl_event(&se) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].action == RVN_ACT_MOVE_Y);
    se.type = SDL_WINDOWEVENT;
    se.window.event = SDL_WINDOWEVENT_FOCUS_LOST;
    CHECK(rvn_input_sdl_event(&se) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].action == RVN_ACT_MOVE_Y &&
          cmds[0].edge == RVN_EDGE_RELEASE);
    CHECK(rvn_input_take(0, &cmds[0]) == 0);

    /* a forced closure evicts the oldest DATA command, never a queued
     * closure: RELEASE A survives a full ring, PRESS B gives way */
    rvn_input_init();
    CHECK(rvn_input_device_attach(95, RVN_DEV_PAD) == 0); /* seat 0 */
    rvn_input_begin_tick(50);
    CHECK(rvn_input_event(
              mk_ev(&ev, RVN_DEV_PAD, 95, SDL_CONTROLLER_BUTTON_A, 1)) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1); /* PRESS A drained */
    CHECK(rvn_input_event(
              mk_ev(&ev, RVN_DEV_PAD, 95, SDL_CONTROLLER_BUTTON_A, 0)) ==
          0); /* RELEASE A queued (closure) */
    CHECK(rvn_input_event(
              mk_ev(&ev, RVN_DEV_PAD, 95, SDL_CONTROLLER_BUTTON_B, 1)) ==
          0); /* PRESS B queued (data) */
    {
      uint32_t before = rvn_input_dropped();
      uint32_t i = 0;
      struct rvn_cmd first;
      int saw_press = 0;

      while (rvn_input_dropped() == before) /* fill with nonzero HOLDs */
        CHECK(rvn_input_event(&(struct rvn_in_event){
            RVN_DEV_PAD, 95, SDL_CONTROLLER_AXIS_LEFTX,
            (int32_t)(20000 + i++ * 10), 0, 0, RVN_IEV_AXIS}) == 0);
      CHECK(rvn_input_event(
                mk_ev(&ev, RVN_DEV_PAD, 95, SDL_CONTROLLER_BUTTON_B, 0)) ==
            0); /* forced RELEASE B: PRESS B is the victim */
      CHECK(rvn_input_dropped() == before + 2); /* fill overflow + victim */
      n = 0;
      while (rvn_input_take(0, &cmds[0]) == 1) {
        if (n == 0)
          first = cmds[0];
        if (cmds[0].edge == RVN_EDGE_PRESS)
          saw_press = 1;
        n++;
      }
      CHECK(n == RVN_CMD_RING - 1);
      CHECK(!saw_press); /* PRESS B evicted, not the closures */
      CHECK(first.edge == RVN_EDGE_RELEASE &&
            first.action == RVN_ACT_MENU_CONFIRM); /* RELEASE A survived */
      CHECK(cmds[0].edge == RVN_EDGE_RELEASE &&
            cmds[0].action == RVN_ACT_MENU_BACK); /* RELEASE B delivered */
    }
  }

  /* --- fifth gate pass: gameplay touch never mutates the registry, axis
   * state recovers after eviction, multi-finger count edges ------------- */
  rvn_input_init();
  {
    SDL_Event se;

    /* a gameplay finger tap must not even materialize the touch device:
     * with a pad on seat 0, suppressed touch may not displace it */
    CHECK(rvn_input_device_attach(96, RVN_DEV_PAD) == 0); /* seat 0 */
    memset(&se, 0, sizeof se);
    se.type = SDL_FINGERDOWN;
    se.tfinger.touchId = 1;
    se.tfinger.x = 0.5f;
    se.tfinger.y = 0.5f;
    rvn_input_set_context(RVN_CTX_GAMEPLAY);
    CHECK(rvn_input_sdl_event(&se) == 0);
    CHECK(rvn_input_device_seat(96, RVN_DEV_PAD) == 0); /* undisplaced */
    CHECK(rvn_input_device_count() == 1); /* no touch device materialized */
    se.type = SDL_FINGERUP; /* SDL still reports the lift: count stays true */
    CHECK(rvn_input_sdl_event(&se) == 0);
    rvn_input_set_context(RVN_CTX_MENU);

    /* multi-finger: edges follow the finger count, not single fingers */
    se.type = SDL_FINGERDOWN;
    se.tfinger.fingerId = 0;
    se.tfinger.x = 0.25f;
    CHECK(rvn_input_sdl_event(&se) == 0); /* 0 -> 1: PRESS */
    CHECK(rvn_input_take(0, &cmds[0]) == 1 && cmds[0].edge == RVN_EDGE_PRESS);
    se.tfinger.fingerId = 1;
    CHECK(rvn_input_sdl_event(&se) == 0); /* second finger: pointer only */
    CHECK(rvn_input_take(0, &cmds[0]) == 0);
    se.type = SDL_FINGERUP;
    se.tfinger.fingerId = 0;
    CHECK(rvn_input_sdl_event(&se) == 0); /* first lifts: still held */
    CHECK(rvn_input_take(0, &cmds[0]) == 0);
    se.tfinger.fingerId = 1;
    CHECK(rvn_input_sdl_event(&se) == 0); /* last lifts: RELEASE */
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].edge == RVN_EDGE_RELEASE);
    se.type = SDL_FINGERDOWN;
    se.tfinger.fingerId = 5;
    CHECK(rvn_input_sdl_event(&se) == 0); /* fresh tap presses again */
    CHECK(rvn_input_take(0, &cmds[0]) == 1 && cmds[0].edge == RVN_EDGE_PRESS);

    /* evicted axis data re-emits: the consumer's stale value is corrected
     * instead of being suppressed by surviving tracking state */
    rvn_input_init();
    CHECK(rvn_input_device_attach(97, RVN_DEV_PAD) == 0); /* seat 0 */
    rvn_input_begin_tick(60);
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 97, SDL_CONTROLLER_BUTTON_B,
                                1)) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1); /* PRESS B consumed */
    CHECK(rvn_input_event(&(struct rvn_in_event){
              RVN_DEV_PAD, 97, SDL_CONTROLLER_AXIS_LEFTX, 20000, 0, 0,
              RVN_IEV_AXIS }) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 && cmds[0].value > 0); /* +MOVE_X */
    CHECK(rvn_input_event(&(struct rvn_in_event){
              RVN_DEV_PAD, 97, SDL_CONTROLLER_AXIS_LEFTX, -20000, 0, 0,
              RVN_IEV_AXIS }) == 0); /* -MOVE_X queued (data) */
    {
      uint32_t before = rvn_input_dropped();
      uint32_t k = 0;

      while (rvn_input_dropped() == before) /* fill with distinct LEFTYs */
        CHECK(rvn_input_event(&(struct rvn_in_event){
            RVN_DEV_PAD, 97, SDL_CONTROLLER_AXIS_LEFTY,
            (int32_t)(20000 + k++ * 10), 0, 0, RVN_IEV_AXIS}) == 0);
      CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 97,
                                  SDL_CONTROLLER_BUTTON_B,
                                  0)) == 0); /* forced RELEASE evicts -MOVE_X */
      n = 0;
      while (rvn_input_take(0, &cmds[0]) == 1) {
        if (cmds[0].action == RVN_ACT_MOVE_X && cmds[0].value < 0)
          n++;
      }
      CHECK(n == 0); /* the negative never reached the consumer (evicted) */
      /* the owed correction flushes with the NEXT TICK — a resting stick
       * never re-sends the event itself */
      rvn_input_begin_tick(61);
      CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
            cmds[0].action == RVN_ACT_MOVE_X && cmds[0].value < 0 &&
            cmds[0].tick == 61);
    }

    /* eviction rollback is surgical: another held button of the same
     * device keeps its tracking and still delivers its release */
    rvn_input_init();
    CHECK(rvn_input_device_attach(98, RVN_DEV_PAD) == 0); /* seat 0 */
    rvn_input_begin_tick(70);
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 98, SDL_CONTROLLER_BUTTON_B,
                                1)) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1); /* PRESS B consumed, held */
    {
      uint32_t before = rvn_input_dropped();
      uint32_t k = 0;

      while (rvn_input_dropped() == before) /* fill with distinct LEFTYs */
        CHECK(rvn_input_event(&(struct rvn_in_event){
            RVN_DEV_PAD, 98, SDL_CONTROLLER_AXIS_LEFTY,
            (int32_t)(20000 + k++ * 10), 0, 0, RVN_IEV_AXIS}) == 0);
      rvn_input_bindings_default(&bt);
      for (uint32_t i = 0; i < bt.n; i++) {
        if (bt.b[i].kind == RVN_DEV_PAD && bt.b[i].axis == 1 &&
            bt.b[i].code == SDL_CONTROLLER_AXIS_LEFTY)
          bt.b[i].action = RVN_ACT_MOVE_X;
      }
      CHECK(rvn_input_bindings_set(&bt) == 0); /* forced closure evicts */
      n = 0;
      while (rvn_input_take(0, &cmds[0]) == 1) {
        if (cmds[0].action == RVN_ACT_MOVE_Y && cmds[0].value == 0)
          n++;
      }
      CHECK(n == 1); /* the LEFTY zero closure arrived */
      CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 98,
                                  SDL_CONTROLLER_BUTTON_B,
                                  0)) == 0);
      CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
            cmds[0].edge == RVN_EDGE_RELEASE &&
            cmds[0].action == RVN_ACT_MENU_BACK); /* B survived the evict */
      CHECK(rvn_input_take(0, &cmds[0]) == 0);
    }

    /* colliding finger ids count, not alias: 0 and 32 are two fingers */
    memset(&se, 0, sizeof se);
    se.tfinger.touchId = 1;
    se.tfinger.x = 0.25f;
    se.tfinger.y = 0.25f;
    se.type = SDL_FINGERDOWN;
    se.tfinger.fingerId = 0;
    CHECK(rvn_input_sdl_event(&se) == 0); /* 0 -> 1: PRESS */
    CHECK(rvn_input_take(0, &cmds[0]) == 1 && cmds[0].edge == RVN_EDGE_PRESS);
    se.tfinger.fingerId = 32;
    CHECK(rvn_input_sdl_event(&se) == 0); /* second finger, aliased-safe */
    CHECK(rvn_input_take(0, &cmds[0]) == 0);
    se.type = SDL_FINGERUP;
    se.tfinger.fingerId = 32;
    CHECK(rvn_input_sdl_event(&se) == 0); /* lift 32: finger 0 rests */
    CHECK(rvn_input_take(0, &cmds[0]) == 0);
    /* the mouse synthesis of the lifting finger obeys the count too */
    se.type = SDL_MOUSEBUTTONUP;
    se.button.which = SDL_TOUCH_MOUSEID;
    se.button.button = SDL_BUTTON_LEFT;
    CHECK(rvn_input_sdl_event(&se) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 0); /* no premature RELEASE */
    se.type = SDL_FINGERUP;
    se.tfinger.fingerId = 0;
    CHECK(rvn_input_sdl_event(&se) == 0); /* last finger: RELEASE */
    CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
          cmds[0].edge == RVN_EDGE_RELEASE);

    /* no resurrection: evicting an old nonzero HOLD must not owe it when
     * a newer zero (or value) of the same axis is still queued */
    rvn_input_init();
    CHECK(rvn_input_device_attach(101, RVN_DEV_PAD) == 0); /* seat 0 */
    rvn_input_begin_tick(90);
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 101,
                                SDL_CONTROLLER_BUTTON_B, 1)) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1); /* PRESS B drained, held */
    CHECK(rvn_input_event(&(struct rvn_in_event){
              RVN_DEV_PAD, 101, SDL_CONTROLLER_AXIS_LEFTX, 20000, 0, 0,
              RVN_IEV_AXIS }) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 && cmds[0].value > 0); /* +H */
    CHECK(rvn_input_event(&(struct rvn_in_event){
              RVN_DEV_PAD, 101, SDL_CONTROLLER_AXIS_LEFTX, 0, 0, 0,
              RVN_IEV_AXIS }) == 0); /* zero closure queued */
    {
      uint32_t before = rvn_input_dropped();
      uint32_t k = 0;
      int last_sign = 0;

      while (rvn_input_dropped() == before) /* fill with distinct LEFTYs */
        CHECK(rvn_input_event(&(struct rvn_in_event){
            RVN_DEV_PAD, 101, SDL_CONTROLLER_AXIS_LEFTY,
            (int32_t)(20000 + k++ * 10), 0, 0, RVN_IEV_AXIS}) == 0);
      CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 101,
                                  SDL_CONTROLLER_BUTTON_B,
                                  0)) == 0); /* forced RELEASE evicts +H */
      rvn_input_begin_tick(91); /* owed retry must NOT resurrect the +H */
      while (rvn_input_take(0, &cmds[0]) == 1) {
        if (cmds[0].action == RVN_ACT_MOVE_X)
          last_sign = cmds[0].value > 0 ? 1 : (cmds[0].value < 0 ? -1 : 0);
      }
      CHECK(last_sign == 0); /* the newest LEFTX the consumer saw is zero */
      CHECK(rvn_input_take(0, &cmds[0]) == 0);
    }

    /* rejected nonzero axis update (full ring) is owed and flushed by the
     * tick retry even though the stick never sends another event */
    rvn_input_init();
    CHECK(rvn_input_device_attach(102, RVN_DEV_PAD) == 0); /* seat 0 */
    rvn_input_begin_tick(92);
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 102,
                                SDL_CONTROLLER_BUTTON_B, 1)) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1); /* PRESS B drained, held */
    CHECK(rvn_input_event(&(struct rvn_in_event){
              RVN_DEV_PAD, 102, SDL_CONTROLLER_AXIS_LEFTX, 20000, 0, 0,
              RVN_IEV_AXIS }) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1 && cmds[0].value > 0);
    {
      uint32_t before = rvn_input_dropped();
      uint32_t k = 0;

      while (rvn_input_dropped() == before) /* fill with distinct LEFTYs */
        CHECK(rvn_input_event(&(struct rvn_in_event){
            RVN_DEV_PAD, 102, SDL_CONTROLLER_AXIS_LEFTY,
            (int32_t)(20000 + k++ * 10), 0, 0, RVN_IEV_AXIS}) == 0);
      CHECK(rvn_input_event(&(struct rvn_in_event){
                RVN_DEV_PAD, 102, SDL_CONTROLLER_AXIS_LEFTX, -20000, 0, 0,
                RVN_IEV_AXIS }) == 0); /* rejected: owed */
      CHECK(rvn_input_dropped() == before + 2);
      n = 0;
      while (rvn_input_take(0, &cmds[0]) == 1)
        n++;
      rvn_input_begin_tick(93); /* resting stick: the tick flushes the debt */
      CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
            cmds[0].action == RVN_ACT_MOVE_X && cmds[0].value < 0 &&
            cmds[0].tick == 93);
      CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
            cmds[0].action == RVN_ACT_MOVE_Y && cmds[0].tick == 93); /* owed fill */
      CHECK(rvn_input_take(0, &cmds[0]) == 0);
    }

    /* first value of an untracked axis, rejected by a full ring, is still
     * owed: the tick retry creates and flushes the debt */
    rvn_input_init();
    CHECK(rvn_input_device_attach(103, RVN_DEV_PAD) == 0); /* seat 0 */
    rvn_input_begin_tick(94);
    {
      uint32_t before = rvn_input_dropped();
      uint32_t k = 0;

      while (rvn_input_dropped() == before) /* fill with distinct LEFTYs */
        CHECK(rvn_input_event(&(struct rvn_in_event){
            RVN_DEV_PAD, 103, SDL_CONTROLLER_AXIS_LEFTY,
            (int32_t)(20000 + k++ * 10), 0, 0, RVN_IEV_AXIS}) == 0);
      CHECK(rvn_input_event(&(struct rvn_in_event){
                RVN_DEV_PAD, 103, SDL_CONTROLLER_AXIS_LEFTX, -20000, 0, 0,
                RVN_IEV_AXIS }) == 0); /* first LEFTX, rejected */
      n = 0;
      while (rvn_input_take(0, &cmds[0]) == 1)
        n++;
      rvn_input_begin_tick(95);
      CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
            cmds[0].action == RVN_ACT_MOVE_Y && cmds[0].value > 0); /* owed fill */
      CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
            cmds[0].action == RVN_ACT_MOVE_X && cmds[0].value < 0);
      CHECK(rvn_input_take(0, &cmds[0]) == 0);
    }

    /* an evicted OLD axis value never replaces a newer owed correction */
    rvn_input_init();
    CHECK(rvn_input_device_attach(104, RVN_DEV_PAD) == 0); /* seat 0 */
    rvn_input_begin_tick(96);
    CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 104,
                                SDL_CONTROLLER_BUTTON_B, 1)) == 0);
    CHECK(rvn_input_take(0, &cmds[0]) == 1); /* PRESS B drained, held */
    CHECK(rvn_input_event(&(struct rvn_in_event){
              RVN_DEV_PAD, 104, SDL_CONTROLLER_AXIS_LEFTX, 20000, 0, 0,
              RVN_IEV_AXIS }) == 0); /* A queued */
    {
      uint32_t before = rvn_input_dropped();
      uint32_t k = 0;

      while (rvn_input_dropped() == before) /* fill with distinct LEFTYs */
        CHECK(rvn_input_event(&(struct rvn_in_event){
            RVN_DEV_PAD, 104, SDL_CONTROLLER_AXIS_LEFTY,
            (int32_t)(20000 + k++ * 10), 0, 0, RVN_IEV_AXIS}) == 0);
      CHECK(rvn_input_event(&(struct rvn_in_event){
                RVN_DEV_PAD, 104, SDL_CONTROLLER_AXIS_LEFTX, -20000, 0, 0,
                RVN_IEV_AXIS }) == 0); /* B rejected: owed negative */
      CHECK(rvn_input_event(mk_ev(&ev, RVN_DEV_PAD, 104,
                                  SDL_CONTROLLER_BUTTON_B,
                                  0)) == 0); /* forced: evicts A */
      while (rvn_input_take(0, &cmds[0]) == 1)
        CHECK(!(cmds[0].action == RVN_ACT_MOVE_X && cmds[0].value > 0));
      rvn_input_begin_tick(97);
      CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
            cmds[0].action == RVN_ACT_MOVE_X && cmds[0].value < 0); /* B */
      CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
            cmds[0].action == RVN_ACT_MOVE_Y); /* owed LEFTY fill */
      CHECK(rvn_input_take(0, &cmds[0]) == 0);
    }

    /* press generations: evicting an OLD press of a code never untracks a
     * LATER press of the same code — its release still delivers */
    rvn_input_init();
    CHECK(rvn_input_device_attach(99, RVN_DEV_PAD) == 0); /* seat 0 */
    rvn_input_begin_tick(80);
    CHECK(rvn_input_event(
              mk_ev(&ev, RVN_DEV_PAD, 99, SDL_CONTROLLER_BUTTON_A, 1)) ==
          0); /* PRESS gen 1 */
    CHECK(rvn_input_event(
              mk_ev(&ev, RVN_DEV_PAD, 99, SDL_CONTROLLER_BUTTON_A, 0)) ==
          0); /* RELEASE */
    CHECK(rvn_input_event(
              mk_ev(&ev, RVN_DEV_PAD, 99, SDL_CONTROLLER_BUTTON_A, 1)) ==
          0); /* PRESS gen 2 — the physically held one */
    {
      uint32_t before = rvn_input_dropped();
      uint32_t k = 0;
      uint32_t presses = 0;

      while (rvn_input_dropped() == before) /* fill with distinct LEFTYs */
        CHECK(rvn_input_event(&(struct rvn_in_event){
            RVN_DEV_PAD, 99, SDL_CONTROLLER_AXIS_LEFTY,
            (int32_t)(20000 + k++ * 10), 0, 0, RVN_IEV_AXIS}) == 0);
      rvn_input_bindings_default(&bt);
      for (uint32_t i = 0; i < bt.n; i++) {
        if (bt.b[i].kind == RVN_DEV_PAD && bt.b[i].axis == 1 &&
            bt.b[i].code == SDL_CONTROLLER_AXIS_LEFTY)
          bt.b[i].action = RVN_ACT_MOVE_X;
      }
      CHECK(rvn_input_bindings_set(&bt) == 0); /* evicts PRESS gen 1 */
      while (rvn_input_take(0, &cmds[0]) == 1) {
        if (cmds[0].edge == RVN_EDGE_PRESS)
          presses++;
      }
      CHECK(presses == 1); /* only gen 2 remains in the stream */
      CHECK(rvn_input_event(
                mk_ev(&ev, RVN_DEV_PAD, 99, SDL_CONTROLLER_BUTTON_A, 0)) ==
            0); /* physical release of gen 2 */
      CHECK(rvn_input_take(0, &cmds[0]) == 1 &&
            cmds[0].edge == RVN_EDGE_RELEASE); /* still tracked */
      CHECK(rvn_input_take(0, &cmds[0]) == 0);
    }
  }

  /* --- determinism: same sequence => same command stream ---------------- */
  {
    static const struct rvn_in_event seq[] = {
      { RVN_DEV_KB, 1, SDLK_w, 1, 0, 0, 0 },
      { RVN_DEV_KB, 1, SDLK_w, 0, 0, 0, 0 },
      { RVN_DEV_PAD, 31, SDL_CONTROLLER_AXIS_LEFTX, 20000, 0, 0,
        RVN_IEV_AXIS },
      { RVN_DEV_PAD, 31, SDL_CONTROLLER_AXIS_LEFTX, 4000, 0, 0,
        RVN_IEV_AXIS },
      { RVN_DEV_PAD, 31, SDL_CONTROLLER_AXIS_LEFTX, 4000, 0, 0,
        RVN_IEV_AXIS },
      { RVN_DEV_PAD, 31, SDL_CONTROLLER_AXIS_LEFTX, -20000, 0, 0,
        RVN_IEV_AXIS },
      { RVN_DEV_PAD, 31, SDL_CONTROLLER_BUTTON_A, 1, 0, 0, 0 },
      { RVN_DEV_PAD, 31, SDL_CONTROLLER_BUTTON_A, 0, 0, 0, 0 },
      { RVN_DEV_TOUCH, 1, 1, 1, 120, 60, 0 },
      { RVN_DEV_TOUCH, 1, 1, 0, 120, 60, 0 },
      { RVN_DEV_MOUSE, 0, SDL_BUTTON_LEFT, 1, 5, 5, 0 },
      { RVN_DEV_MOUSE, 0, SDL_BUTTON_LEFT, 0, 5, 5, 0 },
    };
    struct rvn_cmd run[2][16];
    uint32_t cnt[2];
    uint32_t drop[2];

    for (uint32_t r = 0; r < 2; r++) {
      rvn_input_init();
      rvn_input_begin_tick(77);
      for (uint32_t i = 0; i < sizeof seq / sizeof seq[0]; i++)
        CHECK(rvn_input_event(&seq[i]) == 0);
      cnt[r] = drain(run[r], 16);
      drop[r] = rvn_input_dropped();
    }
    CHECK(cnt[0] > 0 && cnt[0] == cnt[1]);
    CHECK(drop[0] == drop[1]);
    CHECK(memcmp(run[0], run[1], cnt[0] * sizeof run[0][0]) == 0);
    /* seat 0 (kb, then touch, then mouse) drains before seat 1 (the pad);
     * the axis run proves deadzone zeroing and change-only coalescing
     * (four axis events -> three commands). */
    CHECK(run[0][0].action == RVN_ACT_MOVE_Y &&
          run[0][0].edge == RVN_EDGE_PRESS);
    CHECK(run[0][1].action == RVN_ACT_MOVE_Y &&
          run[0][1].edge == RVN_EDGE_RELEASE);
    CHECK(run[0][2].action == RVN_ACT_MENU_CONFIRM &&
          run[0][2].kind == RVN_DEV_TOUCH);
    CHECK(run[0][3].action == RVN_ACT_MENU_CONFIRM &&
          run[0][3].edge == RVN_EDGE_RELEASE);
    CHECK(run[0][4].action == RVN_ACT_ATTACK && run[0][4].kind == RVN_DEV_MOUSE);
    CHECK(run[0][5].action == RVN_ACT_ATTACK &&
          run[0][5].edge == RVN_EDGE_RELEASE);
    CHECK(run[0][6].action == RVN_ACT_MOVE_X && run[0][6].value > 0);
    CHECK(run[0][7].action == RVN_ACT_MOVE_X && run[0][7].value == 0);
    CHECK(run[0][8].action == RVN_ACT_MOVE_X && run[0][8].value < 0);
    CHECK(run[0][9].action == RVN_ACT_MENU_CONFIRM &&
          run[0][9].kind == RVN_DEV_PAD);
    CHECK(run[0][10].action == RVN_ACT_MENU_CONFIRM &&
          run[0][10].edge == RVN_EDGE_RELEASE);
    CHECK(cnt[0] == 11); /* 2 kb + 2 touch + 2 mouse edges + 3 axis + 2 pad */
  }

  rvn_input_shutdown();
  rvn_log_close();
  puts("input: registry/bindings/touch-policy gate ok");
  return 0;
}
