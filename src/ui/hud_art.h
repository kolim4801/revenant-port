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

struct rvn_inventory;
struct rvn_item_catalog;
struct rvn_char_sheet;
struct rvn_spell_catalog;
struct rvn_walkmap;
struct rvn_catalog;

struct rvn_hud_sidepane {
  uint8_t active_tab, stat_page, selected_orb, talisman_len;
  uint32_t bag_scroll, spell_scroll, scroll_idx;
  int32_t orb_spell_idx[4], orb_icon_idx[4];
  char talisman_buf[8], resolved_spell_name[48];
  const struct rvn_inventory *inv;
  const struct rvn_item_catalog *items;
  const struct rvn_char_sheet *sheet;
  const struct rvn_spell_catalog *spells;
  const struct rvn_walkmap *walkmap;
  const struct rvn_catalog *catalog;
  int32_t player_x, player_y, level_id;
  uint32_t enemy_count;
  int32_t enemy_x[32], enemy_y[32];
  const char *scroll_title, *scroll_body;
  const struct rvn_vfs *imagery_vfs;
  int32_t hover_x, hover_y; /* -1, -1 if none */
  uint8_t drag_active;
  uint32_t drag_type_id;
  const char *drag_label;
  uint8_t map_zoom; /* 0=24u/px, 1=14u/px, 2=40u/px */
  const uint8_t *map_fog_bits;
  int32_t map_fog_origin_x, map_fog_origin_y;
  int (*map_fog_explored)(const void *ctx, int64_t wx, int64_t wy);
  const void *map_fog_ctx;
  uint16_t owned_runes_mask;
  const char *equip_weapon_path;
  uint8_t has_armor_tint, armor_tint_r, armor_tint_g, armor_tint_b;
};

enum rvn_hud_hit_kind {
  RVN_HUD_HIT_NONE = 0, RVN_HUD_HIT_CHROME_CONSUME, RVN_HUD_HIT_TAB,
  RVN_HUD_HIT_ORB, RVN_HUD_HIT_BAG_ITEM, RVN_HUD_HIT_BAG_PREV,
  RVN_HUD_HIT_BAG_NEXT, RVN_HUD_HIT_EQUIP_SLOT, RVN_HUD_HIT_STAT_PAGE,
  RVN_HUD_HIT_STAT_TRAIN, RVN_HUD_HIT_SKILL_TRAIN, RVN_HUD_HIT_SPELL_ROW,
  RVN_HUD_HIT_SPELL_BIND_ORB, RVN_HUD_HIT_TALISMAN_ADD,
  RVN_HUD_HIT_TALISMAN_CAST, RVN_HUD_HIT_TALISMAN_CLEAR,
  RVN_HUD_HIT_SCROLL_PREV, RVN_HUD_HIT_SCROLL_NEXT,
  RVN_HUD_HIT_SPELL_PREV, RVN_HUD_HIT_SPELL_NEXT,
  RVN_HUD_HIT_MAP_ZOOM_IN, RVN_HUD_HIT_MAP_ZOOM_OUT
};
enum rvn_cursor_kind {
  RVN_CURSOR_DEFAULT = 0, RVN_CURSOR_ATTACK, RVN_CURSOR_TALK,
  RVN_CURSOR_LOOT, RVN_CURSOR_DOOR, RVN_CURSOR_SPELL
};
void rvn_hud_art_draw_cursor(const struct rvn_hud_art *art, struct rvn_frame *fb,
                             int32_t fb_x, int32_t fb_y, enum rvn_cursor_kind kind);
struct rvn_hud_hit { enum rvn_hud_hit_kind kind; int32_t index, sub; };
int rvn_hud_art_hud_hit(uint32_t fb_w, uint32_t fb_h,
                        const struct rvn_hud_sidepane *sp_opt,
                        int32_t fb_x, int32_t fb_y, struct rvn_hud_hit *out);

/* Floating speech and choice overlay. */

struct rvn_hud_dialogue {
  const char *speaker_name;
  const char *speaker_model_path;
  const char *text;
  const char *choices[8];
  uint32_t choice_count;
  int32_t choice_focus;
  uint8_t is_player_line; /* Nonzero for a Locke/Player line. */
  uint8_t fade_alpha;     /* Zero defaults to opaque. */
};

struct rvn_hud_shop {
  const char *salesperson;
  const char *shop_type;
  uint8_t mode; /* 0 = Buy, 1 = Sell */
  uint32_t gold;
  int32_t focus;
  uint32_t scroll;
  uint32_t item_count;
  const char *const *item_labels;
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

int rvn_hud_art_draw_death(const struct rvn_hud_art *art, struct rvn_frame *fb,
                           const struct rvn_ui_font *font_opt, int32_t focus);
/* Returns 0=Respawn, 1=Load Game, 2=Quit to Menu, or -1 on miss. */
int32_t rvn_hud_art_death_hit(uint32_t fb_w, uint32_t fb_h,
                              int32_t fb_x, int32_t fb_y);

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

/* Draw floating speech, circular portraits, and player choices. */
int rvn_hud_art_draw_dialogue(struct rvn_hud_art *art, struct rvn_frame *fb,
                              const struct rvn_ui_font *font_opt,
                              struct rvn_actor3d_cache *actor3d_opt,
                              const struct rvn_hud_dialogue *dlg);

/* Return the choice index hit by the framebuffer pixel, or -1. */
int32_t rvn_hud_art_dialogue_hit_choice(const struct rvn_hud_art *art,
                                         uint32_t fb_w, uint32_t fb_h,
                                         const struct rvn_ui_font *font_opt,
                                         const struct rvn_hud_dialogue *dlg,
                                         int32_t fb_x, int32_t fb_y);

int rvn_hud_art_draw_shop(struct rvn_hud_art *art, struct rvn_frame *fb,
                           const struct rvn_ui_font *font_opt,
                           const struct rvn_hud_shop *shop);

/* Return an item index, -2 for Buy/Sell, -3 for Close, or -1 for a miss. */
int32_t rvn_hud_art_shop_hit(uint32_t fb_w, uint32_t fb_h,
                              const struct rvn_hud_shop *shop,
                              int32_t fb_x, int32_t fb_y);

#endif /* RVN_UI_HUD_ART_H */
