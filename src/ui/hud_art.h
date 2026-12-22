/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_UI_HUD_ART_H
#define RVN_UI_HUD_ART_H

#include <stdint.h>

struct rvn_vfs;
struct rvn_frame;
struct rvn_screen_mgr;
struct rvn_ui_font;
struct rvn_ui_hud_state;
struct rvn_coop_world;
struct rvn_actor3d_cache;
struct rvn_hud_art;

/* Step 2 Dialogue + Choice overlay description struct. */
struct rvn_hud_dialogue {
  const char *speaker_name;
  const char *speaker_model_path;
  const char *text;
  const char *choices[8];
  uint32_t choice_count;
  int32_t choice_focus;
};

/* Create an empty HUD art container. */
struct rvn_hud_art *rvn_hud_art_create(void);

/* Release all decoded HUD/menu sprites, fonts, and scratch buffers. */
void rvn_hud_art_destroy(struct rvn_hud_art *art);

/* Load 1999 retail menu and HUD artwork from a mounted VFS (resources.rvr). */
int rvn_hud_art_load_vfs(struct rvn_hud_art *art, const struct rvn_vfs *vfs);

/* Nonzero when the 1999 Main Menu backdrop and button plaques are loaded. */
int rvn_hud_art_has_menu(const struct rvn_hud_art *art);

/* Nonzero when both retail loading splash and progress strip are loaded. */
int rvn_hud_art_has_loading(const struct rvn_hud_art *art);

/* Nonzero when the gameplay ornate sidebar/bottombar chrome is loaded. */
int rvn_hud_art_has_hud(const struct rvn_hud_art *art);

/* Draw the 1999 Main Menu artwork with highlighted selected menu plaque. */
int rvn_hud_art_draw_menu(const struct rvn_hud_art *art, struct rvn_frame *fb,
                          const struct rvn_screen_mgr *scr,
                          const struct rvn_ui_font *font_opt);

/* Loading progress is clamped to 0..100; font and status may be NULL. */
void rvn_hud_art_draw_loading(const struct rvn_hud_art *art, struct rvn_frame *fb,
                              uint32_t progress_pct,
                              const struct rvn_ui_font *font_opt,
                              const char *status_opt);

/* Draw screen-manager panels with proportional text and retail menu framing. */
int rvn_hud_art_draw_screen(const struct rvn_hud_art *art, struct rvn_frame *fb,
                            const struct rvn_screen_mgr *scr,
                            const struct rvn_ui_font *font_opt);

/* Draw the 1999 ornate gameplay HUD (sidebars, live rotating 3D paperdoll,
 * circular portrait, stat bars, bottom orb bar, and non-overlapping overlays). */
int rvn_hud_art_draw_hud(struct rvn_hud_art *art, struct rvn_frame *fb,
                         const struct rvn_ui_font *font_opt,
                         const struct rvn_ui_hud_state *hud,
                         struct rvn_actor3d_cache *actor3d_opt,
                         const char *area_name_opt,
                         const char *banner_msg_opt,
                         uint32_t paperdoll_spin_tick,
                         const struct rvn_coop_world *coop_opt,
                         const char *endless_status_opt,
                         const char *toast_opt);

/* Draw Step 2 Dialogue + Choice overlay box and circular speaker bust. */
int rvn_hud_art_draw_dialogue(struct rvn_hud_art *art, struct rvn_frame *fb,
                              const struct rvn_ui_font *font_opt,
                              struct rvn_actor3d_cache *actor3d_opt,
                              const struct rvn_hud_dialogue *dlg);

#endif /* RVN_UI_HUD_ART_H */
