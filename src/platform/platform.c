/* SPDX-License-Identifier: GPL-3.0-or-later */
/* platform: SDL2 lifecycle/window/events/timing + fixed-tick run loop (L0-2).
 * Linux paths, file access and device capabilities arrive with their slices
 * (MASTER-PLAN §6). */
#include <inttypes.h>
#include <stdint.h>
#include <string.h>

#include <SDL.h>

#include "core/core.h"
#include "core/version.h"
#include "platform/platform.h"

static struct {
  int booted;
  int quit_requested;
  int sdl_inited;
  SDL_Window *win;
  Uint32 win_flags; /* creation flags, reusable for recreation (L0-3) */
} g_plat;

const char *rvn_platform_component(void)
{
  return "platform";
}

static uint64_t perf_ns(void)
{
  static uint64_t freq;
  uint64_t c;

  if (freq == 0)
    freq = SDL_GetPerformanceFrequency();
  if (freq == 0)
    return 0;
  c = (uint64_t)SDL_GetPerformanceCounter();
  /* Split before scaling so c * 1e9 cannot overflow; sub-ns remainder lost.
   * Pacing only — determinism comes from the pure core tick clock. */
  return c / freq * UINT64_C(1000000000) +
         c % freq * UINT64_C(1000000000) / freq;
}

static void precise_sleep_until(uint64_t t0, uint64_t target_rel_ns)
{
  while (!g_plat.quit_requested) {
    const uint64_t now = perf_ns() - t0;
    if (now >= target_rel_ns)
      break;
    const uint64_t rem = target_rel_ns - now;
    if (rem > UINT64_C(2000000)) {
      uint64_t ms = (rem - UINT64_C(1500000)) / UINT64_C(1000000);
      if (ms < 1u)
        ms = 1u;
      SDL_Delay((Uint32)(ms > 100u ? 100u : ms));
    }
  }
}

struct rvn_mutex *rvn_mutex_create(void)
{
  return (struct rvn_mutex *)SDL_CreateMutex();
}

void rvn_mutex_destroy(struct rvn_mutex *m)
{
  if (m)
    SDL_DestroyMutex((SDL_mutex *)m);
}

void rvn_mutex_lock(struct rvn_mutex *m)
{
  if (m)
    (void)SDL_LockMutex((SDL_mutex *)m);
}

void rvn_mutex_unlock(struct rvn_mutex *m)
{
  if (m)
    (void)SDL_UnlockMutex((SDL_mutex *)m);
}

struct rvn_cond *rvn_cond_create(void)
{
  return (struct rvn_cond *)SDL_CreateCond();
}

void rvn_cond_destroy(struct rvn_cond *c)
{
  if (c)
    SDL_DestroyCond((SDL_cond *)c);
}

void rvn_cond_signal(struct rvn_cond *c)
{
  if (c)
    (void)SDL_CondSignal((SDL_cond *)c);
}

void rvn_cond_broadcast(struct rvn_cond *c)
{
  if (c)
    (void)SDL_CondBroadcast((SDL_cond *)c);
}

void rvn_cond_wait(struct rvn_cond *c, struct rvn_mutex *m)
{
  if (c && m)
    (void)SDL_CondWait((SDL_cond *)c, (SDL_mutex *)m);
}

struct rvn_thread *rvn_thread_create(rvn_thread_fn fn, const char *name, void *ud)
{
  if (!fn)
    return NULL;
  return (struct rvn_thread *)SDL_CreateThread(fn, name, ud);
}

void rvn_thread_join(struct rvn_thread *t)
{
  if (t)
    SDL_WaitThread((SDL_Thread *)t, NULL);
}

int rvn_platform_boot(const struct rvn_app_settings *cfg, int headless,
                      char *err, size_t errsz)
{
  if (g_plat.booted) {
    if (err && errsz)
      snprintf(err, errsz, "platform: already booted");
    return -1;
  }
  g_plat.quit_requested = 0;
  if (headless)
    SDL_SetHint(SDL_HINT_VIDEODRIVER, "dummy");

  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
    if (!headless) {
      if (err && errsz)
        snprintf(err, errsz, "SDL_Init: %s", SDL_GetError());
      return -1;
    }
    rvn_log(RVN_LOG_WARN, "platform",
            "SDL video init failed (%s) — windowless headless run",
            SDL_GetError());
    if (SDL_Init(SDL_INIT_EVENTS) != 0) {
      if (err && errsz)
        snprintf(err, errsz, "SDL_Init(events): %s", SDL_GetError());
      return -1;
    }
    g_plat.sdl_inited = 1;
    g_plat.booted = 1; /* win stays NULL; the loop runs windowless */
    return 0;
  }
  g_plat.sdl_inited = 1;

  g_plat.win_flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
                     (cfg->fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
  /* Probe GL before creating the window: the GLES2 present path (L0-3) needs
   * SDL_WINDOW_OPENGL from creation. The ES profile must be set first — the
   * library probe and window already bind a profile, and GLES2-only systems
   * (VIM1S Mali) reject the desktop-GL default. Headless skips the probe on
   * purpose — dummy-driver windows cannot host a GL context, and AUTO
   * present resolves to the software backend there. */
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                      SDL_GL_CONTEXT_PROFILE_ES);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
  if (!headless && SDL_GL_LoadLibrary(NULL) == 0)
    g_plat.win_flags |= SDL_WINDOW_OPENGL;

  g_plat.win = SDL_CreateWindow("revenantport " RVN_VERSION_STR,
                                SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                (int)cfg->window_w, (int)cfg->window_h,
                                g_plat.win_flags);
  if (!g_plat.win && !headless && (g_plat.win_flags & SDL_WINDOW_OPENGL)) {
    /* The library probe said yes, the driver said no — retry without GL;
     * AUTO present then resolves to the software backend. */
    rvn_log(RVN_LOG_WARN, "platform",
            "window with OpenGL flag failed (%s) — retrying without GL",
            SDL_GetError());
    g_plat.win_flags &= ~(Uint32)SDL_WINDOW_OPENGL;
    g_plat.win = SDL_CreateWindow("revenantport " RVN_VERSION_STR,
                                  SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                  (int)cfg->window_w, (int)cfg->window_h,
                                  g_plat.win_flags);
  }
  if (!g_plat.win) {
    if (!headless) {
      if (err && errsz)
        snprintf(err, errsz, "SDL_CreateWindow: %s", SDL_GetError());
      SDL_Quit();
      memset(&g_plat, 0, sizeof g_plat);
      return -1;
    }
    rvn_log(RVN_LOG_WARN, "platform",
            "window creation failed (%s) — windowless headless run",
            SDL_GetError());
  } else {
    rvn_log(RVN_LOG_INFO, "platform", "window %ldx%ld (driver: %s)",
            cfg->window_w, cfg->window_h,
            SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "?");
  }
  g_plat.booted = 1;
  return 0;
}

struct SDL_Window *rvn_platform_window(void)
{
  return g_plat.win;
}

void rvn_platform_shutdown(void)
{
  g_plat.quit_requested = 0;
  if (g_plat.win)
    SDL_DestroyWindow(g_plat.win);
  if (g_plat.sdl_inited)
    SDL_Quit();
  memset(&g_plat, 0, sizeof g_plat);
}

int rvn_platform_window_drop_gl(void)
{
  int w, h;

  if (!g_plat.booted)
    return -1;
  if (!g_plat.win || !(g_plat.win_flags & SDL_WINDOW_OPENGL))
    return 0; /* plain window or windowless — nothing to do */

  /* AUTO present fallback (L0-3): after a GLES2 context failure the software
   * renderer wants a window without the OpenGL flag (mixing an SDL window
   * surface with a GL-flagged window is unsupported). Recreate in place,
   * preserving size and the base creation flags. */
  SDL_GetWindowSize(g_plat.win, &w, &h);
  SDL_DestroyWindow(g_plat.win);
  g_plat.win = NULL;
  g_plat.win_flags &= ~(Uint32)SDL_WINDOW_OPENGL;
  g_plat.win = SDL_CreateWindow("revenantport " RVN_VERSION_STR,
                                SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                w, h, g_plat.win_flags);
  if (!g_plat.win) {
    rvn_log(RVN_LOG_WARN, "platform",
            "window recreation without GL failed (%s)", SDL_GetError());
    return -1;
  }
  return 0;
}

void rvn_platform_request_quit(void)
{
  g_plat.quit_requested = 1;
}

static uint32_t window_present_rate(uint32_t present_hz)
{
  if (present_hz != 0u)
    return present_hz > 240u ? 240u : present_hz;

  if (g_plat.win) {
    SDL_DisplayMode mode;
    const int di = SDL_GetWindowDisplayIndex(g_plat.win);
    if (di >= 0 && SDL_GetCurrentDisplayMode(di, &mode) == 0 &&
        mode.refresh_rate > 0) {
      const uint32_t hz = (uint32_t)mode.refresh_rate;
      if (hz < 60u)
        return 60u;
      if (hz > 144u)
        return 144u;
      return hz;
    }
  }
  return 60u;
}

int rvn_platform_run_loop(const struct rvn_loop_cfg *cfg)
{
  struct rvn_tick_clock clk;
  SDL_Event ev;

  if (!g_plat.booted || !cfg || !cfg->on_tick || cfg->tick_rate == 0)
    return -1;
  g_plat.quit_requested = 0;

  rvn_tick_clock_init(&clk, cfg->tick_rate);

  if (cfg->max_ticks > 0) {
    /* Headless: the virtual clock jumps exactly to the next deadline, so
     * the sequence is machine-independent (D-010: no wall clock in the sim
     * path) while flowing through the same core tick clock as windowed. */
    uint64_t vnow = 0;
    while (clk.tick_index < cfg->max_ticks) {
      uint32_t ran = 0;
      while (ran < RVN_TICK_CATCHUP_MAX && clk.tick_index < cfg->max_ticks &&
             rvn_tick_clock_due(&clk, vnow) == 1) {
        cfg->on_tick(clk.tick_index - 1, cfg->ud);
        if (g_plat.quit_requested)
          break;
        /* Headless presents too (L0-3): one callback per tick —
         * the dummy/null backend keeps it side-effect-free while ctest and
         * board smoke runs exercise the compose+present path every tick. */
        if (cfg->on_present_interp)
          cfg->on_present_interp(clk.tick_index - 1, 1.0f, cfg->ud);
        else if (cfg->on_present)
          cfg->on_present(clk.tick_index - 1, cfg->ud);
        if (g_plat.quit_requested)
          break;
        ran++;
      }
      if (g_plat.quit_requested || clk.tick_index >= cfg->max_ticks)
        break;
      vnow = clk.next_deadline;
    }
    rvn_log(RVN_LOG_INFO, "platform",
            "headless run complete: %" PRIu64 " ticks @ %u Hz",
            clk.tick_index, clk.rate);
    return 0;
  }

  /* Windowed: pace against the SDL performance counter. Measure from loop
   * start so the counter's boot-time offset cannot read as a tick backlog. */
  {
    const uint64_t present_step_ns = cfg->on_present_interp
        ? UINT64_C(1000000000) / window_present_rate(cfg->present_rate) : 0;
    const uint64_t tick_step_ns = UINT64_C(1000000000) / cfg->tick_rate;
    uint64_t next_present_ns = 0;
    const uint64_t t0 = perf_ns();

    while (!g_plat.quit_requested) {
      uint64_t now;
      uint32_t ran = 0;

      while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT)
          return 0;
        /* Everything else flows to the input slice (L0-4) via the opaque
         * on_event hook — platform owns SDL, input interprets it. */
        if (cfg->on_event)
          cfg->on_event(&ev, cfg->ud);
        if (g_plat.quit_requested)
          return 0;
      }
      now = perf_ns() - t0;
      while (ran < RVN_TICK_CATCHUP_MAX && rvn_tick_clock_due(&clk, now) == 1) {
        cfg->on_tick(clk.tick_index - 1, cfg->ud);
        if (g_plat.quit_requested)
          return 0;
        ran++;
      }
      if (ran == RVN_TICK_CATCHUP_MAX) {
        /* Guard: a persistently overloaded sim must not spin in catch-up
         * forever (on_present would starve). Drop the accumulated backlog
         * and re-anchor the schedule one interval past the time measured
         * AFTER the callbacks — a stale `now` could already be behind. */
        rvn_log(RVN_LOG_WARN, "platform",
                "tick catch-up limit hit — schedule resampled, backlog dropped");
        rvn_tick_clock_resample(&clk, perf_ns() - t0);
      }
      if (cfg->on_present_interp) {
        now = perf_ns() - t0;
        if (clk.tick_index > 0 && now >= next_present_ns) {
          const uint64_t tick_start = clk.next_deadline >= tick_step_ns
              ? clk.next_deadline - tick_step_ns : 0;
          float alpha = 1.0f;
          if (now <= tick_start)
            alpha = 0.0f;
          else if (now < clk.next_deadline && tick_step_ns > 0)
            alpha = (float)((double)(now - tick_start) / (double)tick_step_ns);
          if (alpha < 0.0f)
            alpha = 0.0f;
          if (alpha > 1.0f)
            alpha = 1.0f;

          const uint64_t present_start = now;
          cfg->on_present_interp(clk.tick_index - 1, alpha, cfg->ud);
          if (g_plat.quit_requested)
            return 0;
          now = perf_ns() - t0;
          /* Anchor to the start to avoid half-rate vsync and catch-up bursts. */
          next_present_ns = present_start + present_step_ns;
        }
        uint64_t sleep_target = clk.next_deadline;
        if (clk.tick_index > 0 && next_present_ns < sleep_target)
          sleep_target = next_present_ns;
        precise_sleep_until(t0, sleep_target);
        continue;
      }
      if (now >= clk.next_deadline)
        continue; /* behind schedule: skip present, keep catching up */
      /* Present the state of the tick that last ran; before tick 0 there is
       * nothing to show (both paths stamp on_present identically). */
      if (cfg->on_present && clk.tick_index > 0)
        cfg->on_present(clk.tick_index - 1, cfg->ud);
      if (g_plat.quit_requested)
        return 0;
      precise_sleep_until(t0, clk.next_deadline);
    }
  }
  return 0;
}
