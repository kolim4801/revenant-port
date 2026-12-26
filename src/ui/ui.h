/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_UI_H
#define RVN_UI_H

#include <stdint.h>

#define RVN_UI_FIRST_CHAR 32u
#define RVN_UI_CHAR_COUNT 96u
#define RVN_UI_MAX_FONT_DEFS 32u

struct rvn_cgsr;
struct rvn_coop_world;
struct rvn_frame;
struct rvn_vfs;

struct rvn_ui_glyph {
  uint16_t w, h;
  int16_t y_off;
  uint8_t *rgba;
};

struct rvn_ui_font {
  struct rvn_ui_glyph glyphs[RVN_UI_CHAR_COUNT];
  uint16_t line_height, space_advance, line_extra;
  uint8_t def_r, def_g, def_b, has_tint;
  uint16_t char_extra;
  uint32_t draw_mode;
};

struct rvn_ui_font_def {
  char name[32];
  char normal_dat[64];
  uint8_t r, g, b, has_color;
  uint16_t line_extra;
};

#define RVN_UI_DM_TRANSPARENT 0x00000100u
#define RVN_UI_DM_ALIAS       0x00001000u
#define RVN_UI_DM_ALPHA       0x00002000u
#define RVN_UI_DM_TRANSLUCENT 0x00008000u
#define RVN_UI_DM_NODRAW      0x00400000u
#define RVN_UI_DM_CHANGECOLOR  0x00080000u
#define RVN_UI_DM_ALPHALIGHTEN 0x01000000u
#define RVN_UI_DM_USEDEFAULT   0x80000000u
#define RVN_UI_DM_SUPPORTED_MASK \
  (RVN_UI_DM_TRANSPARENT | RVN_UI_DM_ALIAS | RVN_UI_DM_ALPHA | \
   RVN_UI_DM_TRANSLUCENT | RVN_UI_DM_CHANGECOLOR | RVN_UI_DM_NODRAW | \
   RVN_UI_DM_ALPHALIGHTEN | RVN_UI_DM_USEDEFAULT)

enum rvn_ui_font_style {
  RVN_UI_FONT_NORMAL = 0,
  RVN_UI_FONT_SHADOW,
  RVN_UI_FONT_GLOW,
  RVN_UI_FONT_SELECT
};

struct rvn_ui_font_spec {
  char name[32];
  char normal_dat[64];
  char win_face[48];
  uint16_t win_size, line_extra;
  uint8_t is_winfont, bold, italics;
  uint8_t has_color, r, g, b;
  uint8_t has_gcolor, gr, gg, gb;
  uint8_t has_scolor, sr, sg, sb;
  char shadow_dat[64];
  char glow_dat[64];
  char select_dat[64];
  uint16_t char_extra;
  uint32_t draw_mode;
  uint8_t has_draw_mode;
};

struct rvn_hud_sidepane;

struct rvn_ui_hud_state {
  int32_t hp, max_hp;
  int32_t stamina, max_stamina;
  int32_t mana, max_mana;
  int32_t level, x, y, z;
  const char *actor_name;
  const char *state_label;
  const char *target_name;
  int32_t target_hp, target_max_hp;
  uint8_t armed;
  int32_t target_mana, target_max_mana;
  int32_t target_stamina, target_max_stamina;
  const char *target_model_path;
  const char *prev_area_name;
  uint32_t gold;
  const struct rvn_hud_sidepane *sidepane;
};

const char *rvn_ui_component(void);

/* Initialize before loading. A font owns its glyph buffers. */
void rvn_ui_font_init(struct rvn_ui_font *f);
void rvn_ui_font_free(struct rvn_ui_font *f);
int rvn_ui_font_init_builtin(struct rvn_ui_font *f);
int rvn_ui_font_load_cgsr(struct rvn_ui_font *f, const struct rvn_cgsr *c);
int rvn_ui_font_load_vfs(struct rvn_ui_font *f, const struct rvn_vfs *vfs, const char *path);
/* Store up to cap definitions in file order. */
int rvn_ui_parse_font_def(const struct rvn_vfs *vfs, const char *path,
                          struct rvn_ui_font_def *out_defs, uint32_t cap,
                          uint32_t *out_count);
int rvn_ui_parse_font_catalog(const struct rvn_vfs *vfs, const char *path,
                              struct rvn_ui_font_spec *out_specs, uint32_t cap,
                              uint32_t *out_count);
int rvn_ui_font_load_spec(struct rvn_ui_font *f, const struct rvn_vfs *vfs,
                          const struct rvn_ui_font_spec *spec);
int rvn_ui_font_load_spec_style(struct rvn_ui_font *f, const struct rvn_vfs *vfs,
                                const struct rvn_ui_font_spec *spec,
                                enum rvn_ui_font_style style);

void rvn_ui_measure_text(const struct rvn_ui_font *f, const char *text,
                         uint32_t *out_w, uint32_t *out_h);
int rvn_ui_draw_rect(struct rvn_frame *fb, int32_t x, int32_t y, int32_t w, int32_t h,
                     uint8_t r, uint8_t g, uint8_t b, uint8_t a);
int rvn_ui_draw_text(struct rvn_frame *fb, const struct rvn_ui_font *f,
                     int32_t x, int32_t y, uint8_t r, uint8_t g, uint8_t b,
                     const char *text);
int rvn_ui_draw_bar(struct rvn_frame *fb, int32_t x, int32_t y, int32_t w, int32_t h,
                    int32_t cur, int32_t max, uint8_t fill_r, uint8_t fill_g,
                    uint8_t fill_b);
int rvn_ui_draw_hud(struct rvn_frame *fb, const struct rvn_ui_font *f,
                    const struct rvn_ui_hud_state *hud);
int rvn_ui_draw_coop_hud(struct rvn_frame *fb, const struct rvn_ui_font *f,
                         const struct rvn_coop_world *cw);
int rvn_ui_draw_text_wrapped(struct rvn_frame *fb, const struct rvn_ui_font *f,
                             int32_t x, int32_t y, uint32_t max_w,
                             uint8_t r, uint8_t g, uint8_t b,
                             const char *text, uint32_t *out_h);

#endif /* RVN_UI_H */
