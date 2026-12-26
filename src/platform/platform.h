/* SPDX-License-Identifier: GPL-3.0-or-later */
/* platform: SDL2 lifecycle/window/events/timing, Linux paths, file access and device capabilities (MASTER-PLAN §6). */
#ifndef RVN_PLATFORM_H
#define RVN_PLATFORM_H

#include <stddef.h>

#include "core/core.h"

/* Component identity — one per src/ module (family convention swat3-port L0-1). */
const char *rvn_platform_component(void);

/* --- SDL2 lifecycle + window (L0-2) -------------------------------------- */
/* Initializes SDL2 (video + events) and opens the window described by the
 * app settings. headless != 0 forces the dummy video driver so CI, ctest
 * and board smoke runs create a window object without a display; if even
 * that fails, headless degrades to a windowless run instead of an error.
 * Returns 0 on success, -1 with a bounded message in err otherwise. */
int rvn_platform_boot(const struct rvn_app_settings *cfg, int headless,
                      char *err, size_t errsz);
void rvn_platform_shutdown(void);
/* The live window, or NULL while windowless/not booted. */
struct SDL_Window;
struct SDL_Window *rvn_platform_window(void);

/* AUTO present fallback hook (L0-3): recreates the window without the OpenGL
 * flag after a GLES2 context failure, so the software presenter can attach
 * to a plain window. No-op for plain/windowless windows. Returns 0 on
 * success, -1 when not booted or recreation failed (then there is no window). */
int rvn_platform_window_drop_gl(void);

/* --- Fixed-tick run loop (L0-2) -------------------------------------------
 * Windowed mode paces ticks against the SDL performance counter and sleeps
 * to the next tick or presentation deadline. max_ticks > 0 switches to the
 * headless path: a virtual clock advances exactly to each deadline, so the
 * tick sequence is identical on every machine and no wall clock touches the
 * sim (D-010).
 * Tick rate is provisional 30/s until OPEN-016 resolves the original timing. */
struct rvn_loop_cfg {
  uint32_t tick_rate; /* ticks per second, 1..240 */
  uint32_t max_ticks; /* >0: run exactly N ticks, then stop */
  void (*on_tick)(uint64_t tick_index, void *ud); /* required; 0-based index
                                                   * of the tick just run */
  void (*on_present)(uint64_t tick_index, void *ud); /* optional; render
                                                      * presents from L0-3;
                                                      * receives the 0-based
                                                      * index of the last
                                                      * executed tick */
  void (*on_event)(const void *sdl_event, void *ud); /* optional (L0-4);
                                                      * each polled SDL_Event
                                                      * except SDL_QUIT,
                                                      * forwarded opaquely so
                                                      * platform stays free
                                                      * of an input link;
                                                      * never called on the
                                                      * headless path (no
                                                      * event source there) */
  void *ud;
  uint32_t present_rate; /* 0 = auto display refresh clamped 60..144 (fallback 60) */
  /* Optional; takes precedence over on_present and enables independent pacing. */
  void (*on_present_interp)(uint64_t tick_index, float alpha, void *ud);
};

/* Returns 0 after a completed run (quit event or max_ticks reached), -1 on
 * a missing boot/callcontract (boot-less, NULL on_tick, rate 0). */
int rvn_platform_run_loop(const struct rvn_loop_cfg *cfg);
/* Requests that an active rvn_platform_run_loop exit cleanly after the current callback. */
void rvn_platform_request_quit(void);

struct rvn_thread;
struct rvn_mutex;
struct rvn_cond;
typedef int (*rvn_thread_fn)(void *ud);

struct rvn_mutex *rvn_mutex_create(void);
void rvn_mutex_destroy(struct rvn_mutex *m);
void rvn_mutex_lock(struct rvn_mutex *m);
void rvn_mutex_unlock(struct rvn_mutex *m);

struct rvn_cond *rvn_cond_create(void);
void rvn_cond_destroy(struct rvn_cond *c);
void rvn_cond_signal(struct rvn_cond *c);
void rvn_cond_broadcast(struct rvn_cond *c);
void rvn_cond_wait(struct rvn_cond *c, struct rvn_mutex *m);

struct rvn_thread *rvn_thread_create(rvn_thread_fn fn, const char *name, void *ud);
void rvn_thread_join(struct rvn_thread *t);

#endif /* RVN_PLATFORM_H */
