/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ui/hud_art.h"

#include "fmt/cgsr.h"
#include "render/actor3d.h"
#include "render/render.h"
#include "sim/coop.h"
#include "sim/catalog.h"
#include "sim/item.h"
#include "sim/spell.h"
#include "sim/walkmap.h"
#include "ui/screen.h"
#include "ui/ui.h"
#include "vfs/vfs.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define HUD_ART_PI 3.14159265358979323846f
#define HUD_PAPERDOLL_W 128u
#define HUD_PAPERDOLL_H 224u

struct rvn_hud_sprite {
  uint32_t w, h;
  int32_t regx, regy;
  uint8_t *rgba;
};

struct rvn_hud_art {
  struct rvn_hud_sprite menu_bg;
  struct rvn_hud_sprite load_bg;
  struct rvn_hud_sprite load_bar;
  struct rvn_hud_sprite buysell_bg;
  struct rvn_hud_sprite menu_hover[5];
  struct rvn_hud_sprite menu_norm[5];
  struct rvn_hud_sprite bottombar;
  struct rvn_hud_sprite orb_socket;
  struct rvn_hud_sprite statspane, spellpane, automap_bg, scroll_bg, death_bg;
  struct rvn_hud_sprite ingame_menu_tex, save_menu_tex, load_menu_tex, options_menu_tex;
  struct rvn_hud_sprite spell_icons[54];
  struct rvn_hud_sprite equippane;
  struct rvn_hud_sprite equip_slots[11];
  struct rvn_hud_sprite sidepane;
  struct rvn_hud_sprite inv_pouch;
  struct rvn_hud_sprite inv_arrow_left;
  struct rvn_hud_sprite inv_arrow_right;
  struct rvn_hud_sprite sidebartabs;
  struct rvn_hud_sprite sidebartabs_active;
  struct rvn_hud_sprite status_plaque;
  struct rvn_hud_sprite status_bars;
  struct rvn_hud_sprite icon_heart;
  struct rvn_hud_sprite icon_mana;
  struct rvn_hud_sprite icon_stam;
  struct rvn_hud_sprite portrait_ring;
  struct rvn_hud_sprite portrait_face;
  struct rvn_ui_font hud_font;
  struct rvn_ui_font dlg_font;
  struct rvn_ui_font gold_font;
  int has_hud_font;
  int has_dlg_font;
  int has_gold_font;
  uint8_t *paperdoll_rgba;
  uint32_t paperdoll_cached_bucket;
  uint8_t paperdoll_cached_armed;
  uint8_t paperdoll_cached_valid;
  uint32_t paperdoll_gear_hash;
  struct hud_item_icon { char path[128]; uint8_t rgba[24u * 24u * 4u]; uint8_t valid, tried; } item_icons[64];
  uint32_t item_icon_cursor;
  uint8_t target_portrait_rgba[30u * 30u * 4u];
  char target_portrait_path[128];
  uint8_t target_portrait_valid;
  uint8_t speaker_portrait_rgba[30u * 30u * 4u];
  char speaker_portrait_path[128];
  uint8_t speaker_portrait_valid;
};

static void free_sprite(struct rvn_hud_sprite *sp)
{
  if (!sp)
    return;
  free(sp->rgba);
  *sp = (struct rvn_hud_sprite){0};
}

static void reset_art_assets(struct rvn_hud_art *art)
{
  art->paperdoll_cached_valid = 0;
  memset(art->item_icons, 0, sizeof art->item_icons);
  art->item_icon_cursor = 0;
  art->target_portrait_valid = 0;
  art->target_portrait_path[0] = '\0';
  art->speaker_portrait_valid = 0;
  art->speaker_portrait_path[0] = '\0';
  free_sprite(&art->menu_bg);
  free_sprite(&art->load_bg);
  free_sprite(&art->load_bar);
  free_sprite(&art->buysell_bg);
  for (unsigned i = 0; i < 5u; ++i) {
    free_sprite(&art->menu_hover[i]);
    free_sprite(&art->menu_norm[i]);
  }
  free_sprite(&art->bottombar);
  free_sprite(&art->orb_socket);
  free_sprite(&art->statspane); free_sprite(&art->spellpane);
  free_sprite(&art->automap_bg); free_sprite(&art->scroll_bg); free_sprite(&art->death_bg);
  free_sprite(&art->ingame_menu_tex); free_sprite(&art->save_menu_tex);
  free_sprite(&art->load_menu_tex); free_sprite(&art->options_menu_tex);
  for (unsigned i = 0; i < 54u; ++i) free_sprite(&art->spell_icons[i]);
  free_sprite(&art->equippane);
  for (unsigned i = 0; i < 11u; ++i)
    free_sprite(&art->equip_slots[i]);
  free_sprite(&art->sidepane);
  free_sprite(&art->inv_pouch);
  free_sprite(&art->inv_arrow_left);
  free_sprite(&art->inv_arrow_right);
  free_sprite(&art->sidebartabs);
  free_sprite(&art->sidebartabs_active);
  free_sprite(&art->status_plaque);
  free_sprite(&art->status_bars);
  free_sprite(&art->icon_heart);
  free_sprite(&art->icon_mana);
  free_sprite(&art->icon_stam);
  free_sprite(&art->portrait_ring);
  free_sprite(&art->portrait_face);
  rvn_ui_font_free(&art->hud_font);
  rvn_ui_font_free(&art->dlg_font);
  rvn_ui_font_free(&art->gold_font);
  art->has_hud_font = 0;
  art->has_dlg_font = 0;
  art->has_gold_font = 0;
}

static int decode_cgsr_bm(const struct rvn_vfs *vfs, const char *path,
                          uint32_t bm_idx, struct rvn_hud_sprite *out)
{
  uint8_t *raw = NULL;
  size_t len = 0;
  if (!vfs || !path || !out)
    return -1;
  if (rvn_vfs_read(vfs, path, 8u << 20, &raw, &len) != RVN_VFS_OK)
    return -1;
  struct rvn_cgsr c;
  rvn_cgsr_init(&c);
  enum rvn_cgsr_err err = rvn_cgsr_parse(raw, len, &c);
  free(raw);
  if (err != RVN_CGSR_OK || bm_idx >= c.n_offsets) {
    rvn_cgsr_free(&c);
    return -1;
  }
  uint8_t *rgba = NULL;
  uint32_t w = 0, h = 0;
  err = rvn_cgsr_decode_rgba(&c, bm_idx, &rgba, &w, &h);
  if (err != RVN_CGSR_OK || !rgba || !w || !h) {
    free(rgba);
    rvn_cgsr_free(&c);
    return -1;
  }
  out->w = w;
  out->h = h;
  out->regx = c.bitmaps[bm_idx].regx;
  out->regy = c.bitmaps[bm_idx].regy;
  out->rgba = rgba;
  rvn_cgsr_free(&c);
  return 0;
}

static void decode_multi(const struct rvn_vfs *vfs, const char *path,
                         const uint32_t *indices, struct rvn_hud_sprite **outs,
                         size_t count)
{
  uint8_t *raw = NULL;
  size_t len = 0;
  if (!vfs || !path || rvn_vfs_read(vfs, path, 8u << 20, &raw, &len) != RVN_VFS_OK)
    return;
  struct rvn_cgsr c;
  rvn_cgsr_init(&c);
  if (rvn_cgsr_parse(raw, len, &c) == RVN_CGSR_OK) {
    for (size_t i = 0; i < count; ++i) {
      uint32_t idx = indices[i];
      if (idx >= c.n_offsets)
        continue;
      uint8_t *rgba = NULL;
      uint32_t w = 0, h = 0;
      if (rvn_cgsr_decode_rgba(&c, idx, &rgba, &w, &h) == RVN_CGSR_OK &&
          rgba && w && h) {
        free_sprite(outs[i]);
        outs[i]->w = w;
        outs[i]->h = h;
        outs[i]->regx = c.bitmaps[idx].regx;
        outs[i]->regy = c.bitmaps[idx].regy;
        outs[i]->rgba = rgba;
      } else {
        free(rgba);
      }
    }
  }
  rvn_cgsr_free(&c);
  free(raw);
}

/* Retail UI 0x104 sprites use RGB565 plus a separate, tightly packed A5 plane.
 * Keep this interpretation local: other CGSR consumers use different formats. */
static int decode_parsed_565_a5(const struct rvn_cgsr *cp, uint32_t bm_idx,
                                 struct rvn_hud_sprite *out)
{
  if (!cp || !cp->bitmaps || bm_idx >= cp->n_offsets) return -1;
  const struct rvn_cgsr c = *cp;
  const struct rvn_cgsr_bitmap *bm = &c.bitmaps[bm_idx];
  const uint32_t w = bm->width, h = bm->height;
  const size_t pixels = (size_t)w * h;
  size_t row = (size_t)w * 2u;
  const size_t pad_row = (row + 3u) & ~(size_t)3u;
  if (bm->data_size == pad_row * h)
    row = pad_row;
  if (bm->flags != (RVN_BM_16BIT | RVN_BM_ALPHA) || !w || !h ||
      w > RVN_CGSR_MAX_DIM || h > RVN_CGSR_MAX_DIM ||
      bm->data_size != row * h || bm->alpha_size < pixels ||
      (uint64_t)bm->data_off + bm->data_size > c.raw_len ||
      (uint64_t)bm->alpha_off + pixels > c.raw_len) {
    return -1;
  }
  uint8_t *rgba = malloc(pixels * 4u);
  if (!rgba) {
    return -1;
  }
  const uint8_t *data = c.raw + bm->data_off;
  const uint8_t *alpha = c.raw + bm->alpha_off;
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      const size_t i = (size_t)y * w + x;
      const uint8_t *s = data + (size_t)y * row + x * 2u;
      const uint16_t px = (uint16_t)((uint16_t)s[0] | ((uint16_t)s[1] << 8));
      uint8_t *p = rgba + i * 4u;
      p[0] = (uint8_t)(((px >> 11) & 31u) * 255u / 31u);
      p[1] = (uint8_t)(((px >> 5) & 63u) * 255u / 63u);
      p[2] = (uint8_t)((px & 31u) * 255u / 31u);
      const uint32_t a = alpha[i] * 255u / 31u;
      p[3] = (uint8_t)(a > 255u ? 255u : a);
    }
  }
  free_sprite(out);
  *out = (struct rvn_hud_sprite){w, h, bm->regx, bm->regy, rgba};
  return 0;
}

static int decode_cgsr_bm_565_a5(const struct rvn_vfs *vfs, const char *path,
                                 uint32_t idx, struct rvn_hud_sprite *out)
{
  uint8_t *raw = NULL; size_t len = 0;
  if (!vfs || !path || !out || rvn_vfs_read(vfs, path, 8u << 20, &raw, &len) != RVN_VFS_OK) return -1;
  struct rvn_cgsr c; rvn_cgsr_init(&c);
  int ok = rvn_cgsr_parse(raw, len, &c) == RVN_CGSR_OK ? decode_parsed_565_a5(&c, idx, out) : -1;
  rvn_cgsr_free(&c); free(raw); return ok;
}

static void load_spell_icons(const struct rvn_vfs *vfs, struct rvn_hud_art *art)
{
  uint8_t *raw = NULL; size_t len = 0;
  if (rvn_vfs_read(vfs, "SpellIcons.dat", 8u << 20, &raw, &len) != RVN_VFS_OK) return;
  struct rvn_cgsr c; rvn_cgsr_init(&c);
  if (rvn_cgsr_parse(raw, len, &c) == RVN_CGSR_OK) {
    for (uint32_t i = 0; i < 54u && i < c.n_offsets; ++i) {
      struct rvn_hud_sprite *icon = &art->spell_icons[i];
      if (decode_parsed_565_a5(&c, i, icon) != 0) {
        uint8_t *rgba = NULL; uint32_t w = 0, h = 0;
        if (rvn_cgsr_decode_rgba(&c, i, &rgba, &w, &h) != RVN_CGSR_OK || !rgba || !w || !h) {
          free(rgba);
          continue;
        }
        *icon = (struct rvn_hud_sprite){w, h, c.bitmaps[i].regx, c.bitmaps[i].regy, rgba};
      }
      for (size_t j = 0; j < (size_t)icon->w * icon->h; ++j) {
        uint8_t *p = icon->rgba + j * 4u;
        if (p[0] >= 190u && p[1] <= 65u && p[2] >= 190u) p[3] = 0u;
      }
    }
  }
  rvn_cgsr_free(&c); free(raw);
}

static void key_dark_pixels(struct rvn_hud_sprite *sp, uint8_t thresh)
{
  if (!sp || !sp->rgba)
    return;
  for (size_t i = 0; i < (size_t)sp->w * sp->h; ++i) {
    uint8_t *p = sp->rgba + i * 4u;
    if ((unsigned)p[0] + p[1] + p[2] <= thresh)
      p[3] = 0u;
  }
}

static void mask_portrait_circle(struct rvn_hud_sprite *sp)
{
  if (!sp || !sp->rgba || !sp->w || !sp->h)
    return;
  const float cx = 14.5f;
  const float cy = 14.5f;
  const float r2 = 14.5f * 14.5f;
  for (uint32_t y = 0; y < sp->h; ++y) {
    for (uint32_t x = 0; x < sp->w; ++x) {
      uint8_t *p = sp->rgba + ((size_t)y * sp->w + x) * 4u;
      const float dx = (float)x - cx;
      const float dy = (float)y - cy;
      if ((dx * dx + dy * dy) > r2 ||
          (p[0] >= 190u && p[1] <= 65u && p[2] >= 190u))
        p[3] = 0u;
    }
  }
}

struct rvn_hud_art *rvn_hud_art_create(void)
{
  struct rvn_hud_art *art = calloc(1, sizeof *art);
  if (!art)
    return NULL;
  rvn_ui_font_init(&art->hud_font);
  rvn_ui_font_init(&art->dlg_font);
  rvn_ui_font_init(&art->gold_font);
  art->paperdoll_rgba = malloc((size_t)HUD_PAPERDOLL_W * HUD_PAPERDOLL_H * 4u);
  if (!art->paperdoll_rgba) {
    free(art);
    return NULL;
  }
  return art;
}

void rvn_hud_art_destroy(struct rvn_hud_art *art)
{
  if (!art)
    return;
  reset_art_assets(art);
  free(art->paperdoll_rgba);
  free(art);
}

int rvn_hud_art_load_vfs(struct rvn_hud_art *art, const struct rvn_vfs *vfs)
{
  if (!art || !vfs)
    return -1;
  reset_art_assets(art);

  {
    static const uint32_t idx[11] = {0, 11, 12, 13, 14, 15, 1, 2, 3, 4, 5};
    struct rvn_hud_sprite *dst[11] = {
      &art->menu_bg,
      &art->menu_hover[0], &art->menu_hover[1], &art->menu_hover[2],
      &art->menu_hover[3], &art->menu_hover[4],
      &art->menu_norm[0],  &art->menu_norm[1],  &art->menu_norm[2],
      &art->menu_norm[3],  &art->menu_norm[4]
    };
    decode_multi(vfs, "menus.dat", idx, dst, 11);
  }
  {
    static const uint32_t idx[2] = {0, 1};
    struct rvn_hud_sprite *dst[2] = {&art->load_bg, &art->load_bar};
    decode_multi(vfs, "loadbar.dat", idx, dst, 2);
  }
  (void)decode_cgsr_bm(vfs, "statspane.dat", 0, &art->statspane);
  (void)decode_cgsr_bm(vfs, "spellpane.dat", 0, &art->spellpane);
  (void)decode_cgsr_bm(vfs, "automap.dat", 0, &art->automap_bg);
  (void)decode_cgsr_bm(vfs, "scroll.dat", 0, &art->scroll_bg);
  key_dark_pixels(&art->scroll_bg, 8);
  (void)decode_cgsr_bm(vfs, "death.dat", 0, &art->death_bg);
  (void)decode_cgsr_bm(vfs, "ingamemenutex.dat", 0, &art->ingame_menu_tex);
  (void)decode_cgsr_bm(vfs, "savegametex.dat", 0, &art->save_menu_tex);
  (void)decode_cgsr_bm(vfs, "loadgametex.dat", 0, &art->load_menu_tex);
  (void)decode_cgsr_bm(vfs, "optionstex.dat", 0, &art->options_menu_tex);
  load_spell_icons(vfs, art);
  (void)decode_cgsr_bm(vfs, "bottombar.dat", 0, &art->bottombar);
  (void)decode_cgsr_bm(vfs, "buysell.dat", 0, &art->buysell_bg);
  (void)decode_cgsr_bm_565_a5(vfs, "SpellIcons.dat", 54, &art->orb_socket);
  {
    static const uint32_t idx[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    struct rvn_hud_sprite *dst[12] = {&art->equippane};
    for (unsigned i = 0; i < 11u; ++i)
      dst[i + 1u] = &art->equip_slots[i];
    decode_multi(vfs, "equippane.dat", idx, dst, 12);
    for (unsigned i = 0; i < 11u; ++i)
      key_dark_pixels(&art->equip_slots[i], 14);
  }
  (void)decode_cgsr_bm(vfs, "sidepane.dat", 1, &art->sidepane);
  (void)decode_cgsr_bm(vfs, "inventory.dat", 1, &art->inv_pouch);
  key_dark_pixels(&art->inv_pouch, 14);
  (void)decode_cgsr_bm_565_a5(vfs, "inventory.dat", 7, &art->inv_arrow_left);
  (void)decode_cgsr_bm_565_a5(vfs, "inventory.dat", 2, &art->inv_arrow_right);
  {
    static const uint32_t idx[2] = {0, 1};
    struct rvn_hud_sprite *dst[2] = {&art->sidebartabs, &art->sidebartabs_active};
    decode_multi(vfs, "sidebartabs.dat", idx, dst, 2);
  }
  {
    static const uint32_t idx[6] = {0, 1, 2, 3, 4, 5};
    struct rvn_hud_sprite *dst[6] = {
      &art->status_plaque, &art->status_bars,
      &art->icon_heart, &art->icon_mana, &art->icon_stam, &art->portrait_ring
    };
    decode_multi(vfs, "statusbar.dat", idx, dst, 6);
  }
  if (decode_cgsr_bm(vfs, "portraits.dat", 0, &art->portrait_face) == 0)
    mask_portrait_circle(&art->portrait_face);

  if (rvn_ui_font_load_vfs(&art->hud_font, vfs, "sysfont.dat") == 0)
    art->has_hud_font = 1;
  if (rvn_ui_font_load_vfs(&art->dlg_font, vfs, "dlgfonts.dat") == 0 &&
      art->dlg_font.line_height >= 8 && art->dlg_font.line_height <= 16) {
    art->has_dlg_font = 1;
  } else {
    rvn_ui_font_free(&art->dlg_font);
    art->has_dlg_font = rvn_ui_font_load_vfs(&art->dlg_font, vfs, "sysfont.dat") == 0;
  }
  if (rvn_ui_font_load_vfs(&art->gold_font, vfs, "smallgold.dat") == 0)
    art->has_gold_font = 1;

  return (rvn_hud_art_has_menu(art) || rvn_hud_art_has_loading(art) ||
          rvn_hud_art_has_hud(art)) ? 0 : -1;
}

int rvn_hud_art_has_menu(const struct rvn_hud_art *art)
{
  return art && art->menu_bg.rgba != NULL;
}

int rvn_hud_art_has_loading(const struct rvn_hud_art *art)
{
  return art && art->load_bg.rgba && art->load_bg.w && art->load_bg.h &&
         art->load_bar.rgba && art->load_bar.w && art->load_bar.h;
}

int rvn_hud_art_has_hud(const struct rvn_hud_art *art)
{
  return art && art->bottombar.rgba && art->equippane.rgba &&
         art->sidepane.rgba && art->portrait_ring.rgba;
}

static int32_t scale_x(const struct rvn_frame *fb, int32_t x640)
{
  return fb->w == 640u ? x640 : (int32_t)(((int64_t)x640 * fb->w) / 640);
}

static int32_t scale_y(const struct rvn_frame *fb, int32_t y480)
{
  return fb->h == 480u ? y480 : (int32_t)(((int64_t)y480 * fb->h) / 480);
}

struct hud_canvas {
  struct rvn_frame *fb;
  int32_t x, y, w, h;
};

static struct hud_canvas hud_full_canvas(struct rvn_frame *fb)
{
  return (struct hud_canvas){fb, 0, 0, (int32_t)fb->w, (int32_t)fb->h};
}

/* All full-screen retail art shares one centered, aspect-preserving 4:3 view. */
static struct hud_canvas hud_menu_canvas(struct rvn_frame *fb)
{
  struct hud_canvas c = hud_full_canvas(fb);
  if ((int64_t)c.w * 3 > (int64_t)c.h * 4)
    c.w = (int32_t)((int64_t)c.h * 4 / 3);
  else
    c.h = (int32_t)((int64_t)c.w * 3 / 4);
  c.x = ((int32_t)fb->w - c.w) / 2;
  c.y = ((int32_t)fb->h - c.h) / 2;
  rvn_ui_draw_rect(fb, 0, 0, (int32_t)fb->w, (int32_t)fb->h, 5, 6, 9, 255);
  return c;
}

static int32_t canvas_x(const struct hud_canvas *c, int32_t x)
{
  return c->x + (int32_t)((int64_t)x * c->w / 640);
}

static int32_t canvas_y(const struct hud_canvas *c, int32_t y)
{
  return c->y + (int32_t)((int64_t)y * c->h / 480);
}

static void hud_canvas_rect(const struct hud_canvas *c, int32_t x, int32_t y,
                             int32_t w, int32_t h,
                             uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
  rvn_ui_draw_rect(c->fb, canvas_x(c, x), canvas_y(c, y),
                   canvas_x(c, x + w) - canvas_x(c, x),
                   canvas_y(c, y + h) - canvas_y(c, y), r, g, b, a);
}

static void blit_canvas_subrect_ex(const struct hud_canvas *c, const uint8_t *src,
                                   uint32_t sw, uint32_t sh,
                                   uint32_t sx0, uint32_t sy0,
                                   uint32_t rw, uint32_t rh,
                                   struct rvn_screen_rect dst, int flip_x,
                                   uint8_t alpha)
{
  struct rvn_frame *fb = c->fb;
  if (!fb || !fb->px || !src || !rw || !rh || !alpha ||
      sx0 >= sw || sy0 >= sh || rw > sw - sx0 || rh > sh - sy0)
    return;

  const int32_t dx0 = canvas_x(c, dst.x);
  const int32_t dy0 = canvas_y(c, dst.y);
  const int32_t dx1 = canvas_x(c, dst.x + dst.w);
  const int32_t dy1 = canvas_y(c, dst.y + dst.h);
  const int32_t dw = dx1 - dx0;
  const int32_t dh = dy1 - dy0;
  if (dw <= 0 || dh <= 0)
    return;

  const int32_t x_start = dx0 < 0 ? 0 : dx0;
  const int32_t y_start = dy0 < 0 ? 0 : dy0;
  const int32_t x_end = dx1 > (int32_t)fb->w ? (int32_t)fb->w : dx1;
  const int32_t y_end = dy1 > (int32_t)fb->h ? (int32_t)fb->h : dy1;
  if (x_start >= x_end || y_start >= y_end)
    return;

  const int fast_one_to_one = (dw == (int32_t)rw && dh == (int32_t)rh);
  for (int32_t py = y_start; py < y_end; ++py) {
    const uint32_t sy = fast_one_to_one ? (uint32_t)(py - dy0) :
        (uint32_t)(((int64_t)(py - dy0) * rh) / dh);
    const uint8_t *row_src = src + ((size_t)(sy0 + sy) * sw + sx0) * 4u;
    uint8_t *row_dst = fb->px + (size_t)py * fb->w * 4u;
    for (int32_t px = x_start; px < x_end; ++px) {
      const uint32_t lx = fast_one_to_one ? (uint32_t)(px - dx0) :
          (uint32_t)(((int64_t)(px - dx0) * rw) / dw);
      const uint32_t sx = flip_x ? (rw - 1u - lx) : lx;
      const uint8_t *s = row_src + (size_t)sx * 4u;
      const uint32_t a = alpha == 255u ? s[3] : (s[3] * alpha + 127u) / 255u;
      if (!a)
        continue;
      uint8_t *d = row_dst + (size_t)px * 4u;
      if (a == 255u) {
        memcpy(d, s, 4u);
      } else {
        const uint32_t inv = 255u - a;
        d[0] = (uint8_t)((s[0] * a + d[0] * inv + 127u) / 255u);
        d[1] = (uint8_t)((s[1] * a + d[1] * inv + 127u) / 255u);
        d[2] = (uint8_t)((s[2] * a + d[2] * inv + 127u) / 255u);
        d[3] = 255u;
      }
    }
  }
}

static void blit_canvas_subrect(const struct hud_canvas *c, const uint8_t *src,
                               uint32_t sw, uint32_t sh,
                               uint32_t sx0, uint32_t sy0,
                               uint32_t rw, uint32_t rh,
                               int32_t x640, int32_t y480, uint32_t clip_w)
{
  if (clip_w > rw)
    clip_w = rw;
  if (sx0 >= sw || rw > sw - sx0)
    return;
  const struct rvn_screen_rect dst = {x640, y480, (int32_t)clip_w, (int32_t)rh};
  blit_canvas_subrect_ex(c, src, sw, sh, sx0, sy0, clip_w, rh, dst, 0, 255);
}

static void blit_rgba_subrect(struct rvn_frame *fb, const uint8_t *src,
                               uint32_t sw, uint32_t sh,
                               uint32_t sx0, uint32_t sy0,
                               uint32_t rw, uint32_t rh,
                               int32_t x640, int32_t y480, uint32_t clip_w)
{
  const struct hud_canvas c = hud_full_canvas(fb);
  blit_canvas_subrect(&c, src, sw, sh, sx0, sy0, rw, rh, x640, y480, clip_w);
}

static void blit_rgba_subrect_flipped_x(struct rvn_frame *fb, const uint8_t *src,
                                         uint32_t sw, uint32_t sh,
                                         uint32_t sx0, uint32_t sy0,
                                         uint32_t rw, uint32_t rh,
                                         int32_t x640, int32_t y480, uint32_t clip_w)
{
  const struct hud_canvas c = hud_full_canvas(fb);
  if (clip_w > rw)
    clip_w = rw;
  if (sx0 >= sw || rw > sw - sx0)
    return;
  const struct rvn_screen_rect dst = {x640, y480, (int32_t)clip_w, (int32_t)rh};
  blit_canvas_subrect_ex(&c, src, sw, sh, sx0, sy0, clip_w, rh, dst, 1, 255);
}

static void blit_canvas_sprite(const struct hud_canvas *c,
                                const struct rvn_hud_sprite *sp,
                                int32_t x, int32_t y)
{
  blit_canvas_subrect(c, sp->rgba, sp->w, sp->h,
                       0, 0, sp->w, sp->h, x, y, sp->w);
}

static void blit_rgba_clipped(struct rvn_frame *fb, const uint8_t *src,
                              uint32_t sw, uint32_t sh,
                              int32_t x640, int32_t y480, uint32_t clip_w)
{
  blit_rgba_subrect(fb, src, sw, sh, 0, 0, sw, sh, x640, y480, clip_w);
}

static void blit_sprite(struct rvn_frame *fb, const struct rvn_hud_sprite *sp,
                        int32_t x640, int32_t y640)
{
  if (sp && sp->rgba)
    blit_rgba_clipped(fb, sp->rgba, sp->w, sp->h, x640, y640, sp->w);
}

static void blit_sprite_flipped_x(struct rvn_frame *fb, const struct rvn_hud_sprite *sp,
                                  int32_t x640, int32_t y480)
{
  if (sp && sp->rgba)
    blit_rgba_subrect_flipped_x(fb, sp->rgba, sp->w, sp->h, 0, 0, sp->w, sp->h,
                                x640, y480, sp->w);
}

/* Independently drawn compact sans-serif ASCII. Baseline is row 8; lowercase
 * descenders occupy rows 9..10. Each row's high used bit is its left pixel.
 * 95 * 26 = 2470 bytes of read-only storage, with no runtime glyph allocation. */
static const struct hud_prop_glyph {
  uint16_t rows[12];
  uint8_t width;
} hud_prop_font[95] = {
  [' ' - 32] = {{0}, 3},
  ['!' - 32] = {{0, 2, 2, 2, 2, 2, 0, 2, 2}, 3},
  ['"' - 32] = {{0, 10, 10, 10}, 4},
  ['#' - 32] = {{0, 18, 18, 63, 18, 18, 63, 18, 18}, 6},
  ['$' - 32] = {{4, 14, 21, 20, 14, 5, 21, 14, 4}, 5},
  ['%' - 32] = {{0, 98, 101, 10, 8, 16, 40, 83, 35}, 7},
  ['&' - 32] = {{0, 24, 36, 36, 24, 42, 37, 34, 29}, 6},
  ['\'' - 32] = {{0, 2, 2, 2}, 3},
  ['(' - 32] = {{1, 2, 4, 4, 4, 4, 4, 2, 1}, 3},
  [')' - 32] = {{4, 2, 1, 1, 1, 1, 1, 2, 4}, 3},
  ['*' - 32] = {{0, 4, 21, 14, 21, 4}, 5},
  ['+' - 32] = {{0, 0, 4, 4, 31, 4, 4}, 5},
  [',' - 32] = {{0, 0, 0, 0, 0, 0, 0, 2, 2, 4}, 3},
  ['-' - 32] = {{0, 0, 0, 0, 15}, 4},
  ['.' - 32] = {{0, 0, 0, 0, 0, 0, 0, 2, 2}, 3},
  ['/' - 32] = {{0, 1, 1, 2, 2, 4, 4, 8, 8}, 4},
  ['0' - 32] = {{0, 14, 17, 19, 21, 25, 17, 17, 14}, 5},
  ['1' - 32] = {{0, 2, 6, 10, 2, 2, 2, 2, 15}, 4},
  ['2' - 32] = {{0, 14, 17, 1, 2, 4, 8, 16, 31}, 5},
  ['3' - 32] = {{0, 14, 17, 1, 6, 1, 1, 17, 14}, 5},
  ['4' - 32] = {{0, 2, 6, 10, 18, 18, 31, 2, 2}, 5},
  ['5' - 32] = {{0, 31, 16, 16, 30, 1, 1, 17, 14}, 5},
  ['6' - 32] = {{0, 14, 17, 16, 30, 17, 17, 17, 14}, 5},
  ['7' - 32] = {{0, 31, 1, 2, 2, 4, 4, 8, 8}, 5},
  ['8' - 32] = {{0, 14, 17, 17, 14, 17, 17, 17, 14}, 5},
  ['9' - 32] = {{0, 14, 17, 17, 17, 15, 1, 17, 14}, 5},
  [':' - 32] = {{0, 0, 0, 2, 2, 0, 0, 2, 2}, 3},
  [';' - 32] = {{0, 0, 0, 2, 2, 0, 0, 2, 2, 4}, 3},
  ['<' - 32] = {{0, 0, 1, 2, 4, 8, 4, 2, 1}, 4},
  ['=' - 32] = {{0, 0, 0, 31, 0, 31}, 5},
  ['>' - 32] = {{0, 0, 8, 4, 2, 1, 2, 4, 8}, 4},
  ['?' - 32] = {{0, 14, 17, 1, 2, 4, 4, 0, 4}, 5},
  ['@' - 32] = {{0, 60, 66, 157, 165, 165, 158, 64, 62}, 8},
  ['A' - 32] = {{0, 14, 17, 17, 17, 31, 17, 17, 17}, 5},
  ['B' - 32] = {{0, 30, 17, 17, 30, 17, 17, 17, 30}, 5},
  ['C' - 32] = {{0, 14, 17, 16, 16, 16, 16, 17, 14}, 5},
  ['D' - 32] = {{0, 30, 17, 17, 17, 17, 17, 17, 30}, 5},
  ['E' - 32] = {{0, 31, 16, 16, 30, 16, 16, 16, 31}, 5},
  ['F' - 32] = {{0, 31, 16, 16, 30, 16, 16, 16, 16}, 5},
  ['G' - 32] = {{0, 14, 17, 16, 16, 23, 17, 17, 15}, 5},
  ['H' - 32] = {{0, 17, 17, 17, 31, 17, 17, 17, 17}, 5},
  ['I' - 32] = {{0, 7, 2, 2, 2, 2, 2, 2, 7}, 3},
  ['J' - 32] = {{0, 7, 2, 2, 2, 2, 18, 18, 12}, 5},
  ['K' - 32] = {{0, 17, 18, 20, 24, 24, 20, 18, 17}, 5},
  ['L' - 32] = {{0, 16, 16, 16, 16, 16, 16, 16, 31}, 5},
  ['M' - 32] = {{0, 65, 99, 85, 73, 65, 65, 65, 65}, 7},
  ['N' - 32] = {{0, 33, 49, 41, 41, 37, 37, 35, 33}, 6},
  ['O' - 32] = {{0, 14, 17, 17, 17, 17, 17, 17, 14}, 5},
  ['P' - 32] = {{0, 30, 17, 17, 17, 30, 16, 16, 16}, 5},
  ['Q' - 32] = {{0, 14, 17, 17, 17, 17, 21, 18, 13, 1}, 5},
  ['R' - 32] = {{0, 30, 17, 17, 17, 30, 20, 18, 17}, 5},
  ['S' - 32] = {{0, 14, 17, 16, 14, 1, 1, 17, 14}, 5},
  ['T' - 32] = {{0, 31, 4, 4, 4, 4, 4, 4, 4}, 5},
  ['U' - 32] = {{0, 17, 17, 17, 17, 17, 17, 17, 14}, 5},
  ['V' - 32] = {{0, 17, 17, 17, 17, 17, 10, 10, 4}, 5},
  ['W' - 32] = {{0, 65, 65, 65, 73, 73, 85, 85, 34}, 7},
  ['X' - 32] = {{0, 17, 17, 10, 4, 4, 10, 17, 17}, 5},
  ['Y' - 32] = {{0, 17, 17, 10, 4, 4, 4, 4, 4}, 5},
  ['Z' - 32] = {{0, 31, 1, 2, 4, 4, 8, 16, 31}, 5},
  ['[' - 32] = {{7, 4, 4, 4, 4, 4, 4, 4, 7}, 3},
  ['\\' - 32] = {{0, 8, 8, 4, 4, 2, 2, 1, 1}, 4},
  [']' - 32] = {{7, 1, 1, 1, 1, 1, 1, 1, 7}, 3},
  ['^' - 32] = {{4, 10, 17}, 5},
  ['_' - 32] = {{0, 0, 0, 0, 0, 0, 0, 0, 0, 31}, 5},
  ['`' - 32] = {{4, 2}, 3},
  ['a' - 32] = {{0, 0, 0, 14, 1, 15, 17, 17, 15}, 5},
  ['b' - 32] = {{0, 16, 16, 22, 25, 17, 17, 17, 30}, 5},
  ['c' - 32] = {{0, 0, 0, 14, 17, 16, 16, 17, 14}, 5},
  ['d' - 32] = {{0, 1, 1, 13, 19, 17, 17, 17, 15}, 5},
  ['e' - 32] = {{0, 0, 0, 14, 17, 31, 16, 17, 14}, 5},
  ['f' - 32] = {{0, 3, 4, 14, 4, 4, 4, 4, 4}, 4},
  ['g' - 32] = {{0, 0, 0, 15, 17, 17, 17, 19, 13, 1, 14}, 5},
  ['h' - 32] = {{0, 16, 16, 22, 25, 17, 17, 17, 17}, 5},
  ['i' - 32] = {{0, 2, 0, 6, 2, 2, 2, 2, 7}, 3},
  ['j' - 32] = {{0, 1, 0, 3, 1, 1, 1, 1, 1, 1, 6}, 3},
  ['k' - 32] = {{0, 16, 16, 17, 18, 28, 20, 18, 17}, 5},
  ['l' - 32] = {{0, 6, 2, 2, 2, 2, 2, 2, 7}, 3},
  ['m' - 32] = {{0, 0, 0, 118, 73, 73, 73, 73, 73}, 7},
  ['n' - 32] = {{0, 0, 0, 22, 25, 17, 17, 17, 17}, 5},
  ['o' - 32] = {{0, 0, 0, 14, 17, 17, 17, 17, 14}, 5},
  ['p' - 32] = {{0, 0, 0, 30, 17, 17, 17, 25, 22, 16, 16}, 5},
  ['q' - 32] = {{0, 0, 0, 15, 17, 17, 17, 19, 13, 1, 1}, 5},
  ['r' - 32] = {{0, 0, 0, 11, 12, 8, 8, 8, 8}, 4},
  ['s' - 32] = {{0, 0, 0, 14, 16, 14, 1, 17, 14}, 5},
  ['t' - 32] = {{0, 4, 4, 14, 4, 4, 4, 4, 3}, 4},
  ['u' - 32] = {{0, 0, 0, 17, 17, 17, 17, 19, 13}, 5},
  ['v' - 32] = {{0, 0, 0, 17, 17, 17, 10, 10, 4}, 5},
  ['w' - 32] = {{0, 0, 0, 65, 65, 73, 73, 85, 34}, 7},
  ['x' - 32] = {{0, 0, 0, 17, 10, 4, 4, 10, 17}, 5},
  ['y' - 32] = {{0, 0, 0, 17, 17, 17, 17, 19, 13, 1, 14}, 5},
  ['z' - 32] = {{0, 0, 0, 31, 2, 4, 8, 16, 31}, 5},
  ['{' - 32] = {{3, 4, 4, 4, 8, 4, 4, 4, 3}, 4},
  ['|' - 32] = {{2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2}, 3},
  ['}' - 32] = {{12, 2, 2, 2, 1, 2, 2, 2, 12}, 4},
  ['~' - 32] = {{0, 0, 0, 25, 38}, 6}
};

static int32_t hud_measure_prop_width(const char *txt)
{
  int32_t w = 0, max_w = 0;
  if (!txt)
    return 0;
  for (const unsigned char *p = (const unsigned char *)txt; *p; ++p) {
    if (*p == '\n') {
      if (w > max_w)
        max_w = w;
      w = 0;
    } else {
      const unsigned ch = *p >= 32u && *p <= 126u ? *p : '?';
      w += hud_prop_font[ch - 32u].width + 1;
    }
  }
  if (w > max_w)
    max_w = w;
  return max_w > 0 ? max_w - 1 : 0;
}

static void hud_draw_canvas_text(const struct hud_canvas *c,
                               int32_t x640, int32_t y480,
                               uint8_t r, uint8_t g, uint8_t b,
                               int shadow, const char *txt)
{
  struct rvn_frame *fb = c->fb;
  if (!fb || !fb->px || !txt)
    return;
  /* Draw the whole shadow first so adjacent letters cannot overwrite ink. */
  for (int pass = shadow ? 0 : 1; pass < 2; ++pass) {
    int32_t x = x640, y = y480;
    const int32_t off = pass == 0 ? 1 : 0;
    for (const unsigned char *p = (const unsigned char *)txt; *p; ++p) {
      if (*p == '\n') {
        x = x640;
        y += 12;
        continue;
      }
      const unsigned ch = *p >= 32u && *p <= 126u ? *p : '?';
      const struct hud_prop_glyph *gl = &hud_prop_font[ch - 32u];
      for (unsigned row = 0; row < 12u; ++row) {
        for (unsigned col = 0; col < gl->width; ++col) {
          if (!(gl->rows[row] & (1u << (gl->width - 1u - col))))
            continue;
          const int32_t px = canvas_x(c, x + (int32_t)col + off);
          const int32_t py = canvas_y(c, y + (int32_t)row + off);
          rvn_ui_draw_rect(fb, px, py,
              canvas_x(c, x + (int32_t)col + off + 1) - px,
              canvas_y(c, y + (int32_t)row + off + 1) - py,
              pass ? r : 0, pass ? g : 0, pass ? b : 0, 255);
        }
      }
      x += gl->width + 1;
    }
  }
}

static void hud_draw_prop_text(struct rvn_frame *fb, int32_t x640, int32_t y480,
                               uint8_t r, uint8_t g, uint8_t b,
                               int shadow, const char *txt)
{
  const struct hud_canvas c = hud_full_canvas(fb);
  hud_draw_canvas_text(&c, x640, y480, r, g, b, shadow, txt);
}

/* Integer glyph scaling with a framebuffer origin keeps text crisp and leaves
 * screen-manager hit rectangles untouched, including on widescreen displays. */
static void hud_draw_prop_text_rect(struct rvn_frame *fb,
                                    struct rvn_screen_rect rect,
                                    uint8_t r, uint8_t g, uint8_t b,
                                    const char *txt)
{
  if (!txt || rect.w <= 8 || rect.h < 12)
    return;
  const int32_t width = hud_measure_prop_width(txt);
  const int32_t scale = rect.h >= 26 && width <= (rect.w - 8) / 2 ? 2 : 1;
  const int32_t limit = (rect.w - 8) / scale;
  char wrapped[256];
  size_t used = 0, line_start = 0, space_pos = 0;
  const unsigned char *space = NULL;
  int32_t line_w = 0, lines = 1;
  const int32_t max_lines = rect.h / (12 * scale);
  for (const unsigned char *p = (const unsigned char *)txt;
       *p && used + 2u < sizeof wrapped;) {
    const unsigned ch = *p >= 32u && *p <= 126u ? *p : '?';
    const int32_t advance = hud_prop_font[ch - 32u].width + 1;
    if (*p == '\n' || (line_w && line_w + advance - 1 > limit)) {
      if (*p == '\n') {
        ++p;
      } else if (*p == ' ') {
        while (used > line_start && wrapped[used - 1u] == ' ') --used;
        while (*p == ' ') ++p;
      } else if (space) {
        p = space;
        used = space_pos;
        while (*p == ' ') ++p;
      }
      if (!*p || lines >= max_lines)
        break;
      wrapped[used++] = '\n';
      line_start = used;
      line_w = 0;
      space = NULL;
      ++lines;
      continue;
    }
    if (*p == ' ' && used > line_start && wrapped[used - 1u] != ' ') {
      space = p;
      space_pos = used;
    }
    wrapped[used++] = (char)ch;
    line_w += advance;
    ++p;
  }
  wrapped[used] = '\0';
  const int32_t text_w = hud_measure_prop_width(wrapped) * scale;
  const struct hud_canvas c = {
    fb, rect.x + (rect.w - text_w) / 2,
    rect.y + (rect.h - lines * 12 * scale) / 2, 640 * scale, 480 * scale
  };
  hud_draw_canvas_text(&c, 0, 0, r, g, b, 1, wrapped);
}

static void hud_screen_outline(struct rvn_frame *fb, struct rvn_screen_rect r,
                                 uint8_t red, uint8_t green, uint8_t blue)
{
  if (r.w <= 0 || r.h <= 0)
    return;
  rvn_ui_draw_rect(fb, r.x, r.y, r.w, 1, red, green, blue, 255);
  rvn_ui_draw_rect(fb, r.x, r.y + r.h - 1, r.w, 1, red, green, blue, 255);
  rvn_ui_draw_rect(fb, r.x, r.y, 1, r.h, red, green, blue, 255);
  rvn_ui_draw_rect(fb, r.x + r.w - 1, r.y, 1, r.h, red, green, blue, 255);
}

static void hud_screen_button(struct rvn_frame *fb,
                                const struct rvn_screen_item *item, int focused)
{
  const struct rvn_screen_rect r = item->rect;
  rvn_ui_draw_rect(fb, r.x, r.y, r.w, r.h,
                   focused ? 88 : 36, focused ? 62 : 31, focused ? 24 : 27, 255);
  hud_screen_outline(fb, r, focused ? 225 : 107,
                       focused ? 179 : 82, focused ? 87 : 49);
  if (r.w > 4 && r.h > 4) {
    hud_screen_outline(fb, (struct rvn_screen_rect){r.x + 2, r.y + 2, r.w - 4, r.h - 4},
                         focused ? 155 : 61, focused ? 111 : 49, focused ? 46 : 33);
    rvn_ui_draw_rect(fb, r.x + 2, r.y + r.h - 2, r.w - 4, 1, 20, 16, 12, 255);
  }
  hud_draw_prop_text_rect(fb, r,
      !item->enabled ? 130 : (focused ? 255 : 224),
      !item->enabled ? 125 : (focused ? 228 : 214),
      !item->enabled ? 118 : (focused ? 140 : 192), item->label);
}

/* Match screen.c's dedicated text_key_rect: its generic Cancel item is not a
 * keyboard hit target. Keep the forty actual keys aligned with pointer input. */
static struct rvn_screen_rect hud_screen_key_rect(const struct rvn_screen_mgr *scr,
                                                   uint32_t idx)
{
  const int32_t vw = scr->viewport_w > 0 ? scr->viewport_w : 640;
  const int32_t vh = scr->viewport_h > 0 ? scr->viewport_h : 480;
  const int32_t w = vw > 496 ? 480 : (vw >= 80 ? vw - 16 : vw);
  int32_t top = vh >= 160 ? 96 : vh / 3;
  int32_t h = vh - top;
  if (h > 152) {
    top += (h - 152) / 2;
    h = 152;
  }
  const int32_t col = (int32_t)idx % 10, row = (int32_t)idx / 10;
  const int32_t x = col * w / 10, y = row * h / 4;
  const int32_t cw = (col + 1) * w / 10 - x;
  const int32_t ch = (row + 1) * h / 4 - y;
  return (struct rvn_screen_rect){(vw - w) / 2 + x, top + y,
                                 cw > 8 ? cw - 3 : cw, ch > 8 ? ch - 3 : ch};
}

void rvn_hud_art_draw_loading(const struct rvn_hud_art *art, struct rvn_frame *fb,
                              uint32_t progress_pct,
                              const struct rvn_ui_font *font_opt,
                              const char *status_opt)
{
  (void)font_opt;
  if (!art || !fb || !fb->px || !fb->w || !fb->h ||
      fb->w > INT32_MAX || fb->h > INT32_MAX || !rvn_hud_art_has_loading(art))
    return;
  const struct hud_canvas c = hud_menu_canvas(fb);
  blit_canvas_sprite(&c, &art->load_bg, 0, 0);
  if (progress_pct > 100u)
    progress_pct = 100u;
  const uint32_t clip_w = (uint32_t)((uint64_t)art->load_bar.w * progress_pct / 100u);
  int32_t bx = (640 - (int32_t)art->load_bar.w) / 2, by = 416;
  /* Widen before negating registration coordinates to avoid signed overflow. */
  const int64_t rx = -(int64_t)art->load_bar.regx;
  const int64_t ry = -(int64_t)art->load_bar.regy;
  if ((art->load_bar.regx != 0 || art->load_bar.regy != 0) &&
      rx >= 0 && rx + art->load_bar.w <= 640 &&
      ry >= 0 && ry + art->load_bar.h <= 480) {
    bx = (int32_t)rx;
    by = (int32_t)ry;
  }
  blit_canvas_subrect(&c, art->load_bar.rgba, art->load_bar.w, art->load_bar.h,
                       0, 0, art->load_bar.w, art->load_bar.h, bx, by, clip_w);
  if (status_opt && *status_opt)
    hud_draw_canvas_text(&c, (640 - hud_measure_prop_width(status_opt)) / 2,
                         by > 20 ? by - 18 : 398, 255, 224, 148, 1, status_opt);
}

static const char *screen_display_title(enum rvn_screen_id id, int save_mode)
{
  switch (id) {
  case RVN_SCREEN_NEW_GAME: return "New Game";
  case RVN_SCREEN_LOAD_SAVE: return save_mode ? "Save Game" : "Load Game";
  case RVN_SCREEN_OPTIONS: return "Game Options";
  case RVN_SCREEN_PAUSE: return "Pause";
  case RVN_SCREEN_CREDITS: return "Credits";
  case RVN_SCREEN_MP_LOBBY: return "Multiplayer";
  case RVN_SCREEN_CONFIRM: return "Confirm";
  case RVN_SCREEN_ERROR: return "Notice";
  case RVN_SCREEN_QUIT: return "Quit Game";
  case RVN_SCREEN_TEXT_ENTRY: return "Enter Text";
  case RVN_SCREEN_ENDLESS_SETUP: return "Endless Setup";
  case RVN_SCREEN_ENDLESS_ALTAR: return "Misthaven Altar";
  case RVN_SCREEN_ENDLESS_STASH: return "Shared Stash";
  case RVN_SCREEN_ENDLESS_MASTERY: return "Mastery Trees";
  case RVN_SCREEN_ENDLESS_CHALLENGE: return "Ranked Challenges";
  case RVN_SCREEN_ENDLESS_FALLEN: return "Hall of the Fallen";
  default: return rvn_screen_name(id);
  }
}

int rvn_hud_art_draw_screen(const struct rvn_hud_art *art, struct rvn_frame *fb,
                            const struct rvn_screen_mgr *scr,
                            const struct rvn_ui_font *font_opt)
{
  (void)font_opt;
  if (!art || !fb || !fb->px || !fb->w || !fb->h ||
      fb->w > INT32_MAX || fb->h > INT32_MAX || !rvn_hud_art_has_menu(art) ||
      !scr || !scr->depth || scr->depth > RVN_SCREEN_STACK_MAX)
    return -1;
  const struct hud_canvas c = hud_menu_canvas(fb);
  blit_canvas_sprite(&c, &art->menu_bg, 0, 0);
  rvn_ui_draw_rect(fb, 0, 0, (int32_t)fb->w, (int32_t)fb->h, 8, 8, 12, 175);

  const enum rvn_screen_id cur = rvn_screen_current(scr);
  struct rvn_screen_item items[RVN_SCREEN_MAX_ITEMS];
  uint32_t n = rvn_screen_items(scr, items, RVN_SCREEN_MAX_ITEMS);
  if (n > RVN_SCREEN_MAX_ITEMS)
    n = RVN_SCREEN_MAX_ITEMS;
  const int text_entry = cur == RVN_SCREEN_TEXT_ENTRY;
  struct rvn_screen_rect bounds = {0, 0, (int32_t)fb->w, (int32_t)fb->h};
  if (text_entry || n > 0u) {
    bounds = text_entry ? hud_screen_key_rect(scr, 0) : items[0].rect;
    int32_t right = bounds.x + bounds.w, bottom = bounds.y + bounds.h;
    const uint32_t count = text_entry ? RVN_SCREEN_KB_KEYS : n;
    for (uint32_t i = 1; i < count; ++i) {
      const struct rvn_screen_rect r = text_entry ? hud_screen_key_rect(scr, i) : items[i].rect;
      if (r.x < bounds.x) bounds.x = r.x;
      if (r.y < bounds.y) bounds.y = r.y;
      if (r.x + r.w > right) right = r.x + r.w;
      if (r.y + r.h > bottom) bottom = r.y + r.h;
    }
    const int32_t top_pad = text_entry ? 104 : (cur == RVN_SCREEN_ERROR ? 96 : 48);
    bounds.x = bounds.x > 28 ? bounds.x - 28 : 0;
    bounds.y = bounds.y > top_pad ? bounds.y - top_pad : 0;
    right = (int32_t)fb->w - right > 28 ? right + 28 : (int32_t)fb->w;
    bottom = (int32_t)fb->h - bottom > 36 ? bottom + 36 : (int32_t)fb->h;
    bounds.w = right - bounds.x;
    bounds.h = bottom - bounds.y;
  }
  const struct rvn_hud_sprite *panel_tex = NULL;
  if (cur == RVN_SCREEN_PAUSE)
    panel_tex = &art->ingame_menu_tex;
  else if (cur == RVN_SCREEN_LOAD_SAVE)
    panel_tex = scr->save_mode ? &art->save_menu_tex : &art->load_menu_tex;
  else if (cur == RVN_SCREEN_OPTIONS)
    panel_tex = &art->options_menu_tex;
  if (panel_tex && panel_tex->rgba && panel_tex->w && panel_tex->h) {
    /* A unit canvas maps the destination directly to framebuffer coordinates. */
    const struct hud_canvas pixels = {fb, 0, 0, 640, 480};
    blit_canvas_subrect_ex(&pixels, panel_tex->rgba, panel_tex->w, panel_tex->h,
                           0, 0, panel_tex->w, panel_tex->h, bounds, 0, 255);
    rvn_ui_draw_rect(fb, bounds.x, bounds.y, bounds.w, bounds.h, 10, 10, 14, 96);
  } else {
    rvn_ui_draw_rect(fb, bounds.x, bounds.y, bounds.w, bounds.h, 22, 25, 29, 248);
  }
  hud_screen_outline(fb, bounds, 176, 133, 66);
  hud_screen_outline(fb, (struct rvn_screen_rect){bounds.x + 3, bounds.y + 3,
                       bounds.w - 6, bounds.h - 6}, 91, 70, 44);
  rvn_ui_draw_rect(fb, bounds.x + 6, bounds.y + 6, bounds.w - 12, 2, 63, 52, 38, 255);
  hud_draw_prop_text_rect(fb, (struct rvn_screen_rect){bounds.x + 8, bounds.y + 12,
                           bounds.w - 16, 28}, 255, 224, 148,
                           screen_display_title(cur, scr->save_mode));

  if (text_entry) {
    const struct rvn_screen_rect first = hud_screen_key_rect(scr, 0);
    const struct rvn_screen_rect last = hud_screen_key_rect(scr, 9);
    const int32_t box_h = first.y >= 72 ? 30 : first.y / 2;
    const int32_t box_y = first.y >= 72 ? first.y - 42 : first.y - box_h;
    struct rvn_screen_rect box = {first.x, box_y, last.x + last.w - first.x, box_h};
    hud_draw_prop_text_rect(fb, (struct rvn_screen_rect){box.x, box.y - 24, box.w, 20},
                             224, 214, 192, scr->text_prompt);
    rvn_ui_draw_rect(fb, box.x, box.y, box.w, box.h, 12, 14, 18, 255);
    hud_screen_outline(fb, box, 120, 93, 49);
    char entry[RVN_SCREEN_TEXT_CAP + 2u];
    snprintf(entry, sizeof entry, "%.*s_", (int)RVN_SCREEN_TEXT_CAP - 1, scr->text_buf);
    hud_draw_prop_text_rect(fb, box, 255, 228, 140, entry);
    static const char keys[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
    for (uint32_t i = 0; i < RVN_SCREEN_KB_KEYS; ++i) {
      struct rvn_screen_item key = {.rect = hud_screen_key_rect(scr, i), .enabled = 1};
      if (i < sizeof keys - 1u) {
        key.label[0] = keys[i];
      } else {
        snprintf(key.label, sizeof key.label, "%s", i == 38u ? "DEL" : "OK");
      }
      hud_screen_button(fb, &key, i == scr->text_cursor);
    }
  } else {
    const uint32_t focus = n ? scr->focus[scr->depth - 1u] % n : 0u;
    for (uint32_t i = 0; i < n; ++i)
      hud_screen_button(fb, &items[i], i == focus);
    if (cur == RVN_SCREEN_ERROR)
      hud_draw_prop_text_rect(fb, (struct rvn_screen_rect){bounds.x + 12, bounds.y + 44,
                               bounds.w - 24, 40}, 246, 174, 146, scr->error_msg);
  }
  hud_draw_prop_text_rect(fb, (struct rvn_screen_rect){bounds.x + 8,
      bounds.y + bounds.h - 28, bounds.w - 16, 24}, 160, 151, 131,
      "Up/Down: Select   Enter: Confirm   Esc: Back");
  return 0;
}

int rvn_hud_art_draw_death(const struct rvn_hud_art *art, struct rvn_frame *fb,
                           const struct rvn_ui_font *font_opt, int32_t focus)
{
  (void)font_opt;
  if (!fb || !fb->px || !fb->w || !fb->h ||
      fb->w > INT32_MAX || fb->h > INT32_MAX)
    return -1;
  const struct hud_canvas c = hud_menu_canvas(fb);
  if (art && art->death_bg.rgba)
    blit_canvas_subrect_ex(&c, art->death_bg.rgba, art->death_bg.w, art->death_bg.h,
                           0, 0, art->death_bg.w, art->death_bg.h,
                           (struct rvn_screen_rect){0, 0, 640, 480}, 0, 255);
  else
    hud_canvas_rect(&c, 0, 0, 640, 480, 24, 6, 8, 255);
  hud_canvas_rect(&c, 160, 286, 320, 160, 10, 8, 12, 170);
  hud_draw_prop_text_rect(fb, (struct rvn_screen_rect){
      canvas_x(&c, 160), canvas_y(&c, 294),
      canvas_x(&c, 480) - canvas_x(&c, 160),
      canvas_y(&c, 322) - canvas_y(&c, 294)}, 255, 196, 132, "You Have Died");
  static const char *const labels[] = {
    "Respawn at Keep", "Load Saved Game", "Quit to Main Menu"
  };
  for (int32_t i = 0; i < 3; ++i) {
    const int32_t y = 330 + i * 36;
    struct rvn_screen_item item = {.rect = {
      canvas_x(&c, 212), canvas_y(&c, y),
      canvas_x(&c, 428) - canvas_x(&c, 212),
      canvas_y(&c, y + 28) - canvas_y(&c, y)}, .enabled = 1};
    snprintf(item.label, sizeof item.label, "%s", labels[i]);
    hud_screen_button(fb, &item, i == focus);
  }
  return 0;
}

int32_t rvn_hud_art_death_hit(uint32_t fb_w, uint32_t fb_h,
                              int32_t fb_x, int32_t fb_y)
{
  if (!fb_w || !fb_h || fb_x < 0 || fb_y < 0 ||
      (uint32_t)fb_x >= fb_w || (uint32_t)fb_y >= fb_h)
    return -1;
  int64_t w = fb_w, h = fb_h;
  if (w * 3 > h * 4)
    w = h * 4 / 3;
  else
    h = w * 3 / 4;
  const int64_t x = ((int64_t)fb_w - w) / 2;
  const int64_t y = ((int64_t)fb_h - h) / 2;
  for (int32_t i = 0; i < 3; ++i) {
    const int64_t top = 330 + i * 36;
    if (fb_x >= x + 212 * w / 640 && fb_x < x + 428 * w / 640 &&
        fb_y >= y + top * h / 480 && fb_y < y + (top + 28) * h / 480)
      return i;
  }
  return -1;
}

int rvn_hud_art_draw_menu(const struct rvn_hud_art *art, struct rvn_frame *fb,
                          const struct rvn_screen_mgr *scr,
                          const struct rvn_ui_font *font_opt)
{
  if (!art || !fb || !fb->px || !fb->w || !fb->h ||
      fb->w > INT32_MAX || fb->h > INT32_MAX || !art->menu_bg.rgba)
    return -1;
  (void)font_opt;
  const struct hud_canvas c = hud_menu_canvas(fb);
  blit_canvas_sprite(&c, &art->menu_bg, 0, 0);

  uint32_t n = scr ? rvn_screen_items(scr, NULL, 0) : 0u;
  uint32_t focus = 0u;
  if (scr && scr->depth && scr->depth <= RVN_SCREEN_STACK_MAX && n > 0u)
    focus = scr->focus[scr->depth - 1u] % n;

  /* Map RVN_SCREEN_MAIN_MENU indices {0,1,2,4,6} onto the 5 plaques. */
  static const uint32_t item_for_plaque[5] = {0u, 1u, 2u, 4u, 6u};
  for (uint32_t k = 0; k < 5u; ++k) {
    const struct rvn_hud_sprite *sp =
        (focus == item_for_plaque[k] && art->menu_hover[k].rgba)
            ? &art->menu_hover[k]
            : &art->menu_norm[k];
    if (sp && sp->rgba)
      blit_canvas_sprite(&c, sp, -sp->regx, -sp->regy);
  }

  if (focus == 3u || focus == 5u) {
    const char *label = focus == 3u ? "Map Editor" : "Credits";
    hud_canvas_rect(&c, 344, 396, 180, 22, 52, 34, 18, 220);
    hud_draw_canvas_text(&c, 360, 401, 255, 220, 130, 1, label);
  }
  hud_draw_canvas_text(&c, 8, 464, 175, 72, 255, 1, "Revenant v1.22");
  return 0;
}

static uint32_t stat_fill_width(int32_t cur, int32_t max, uint32_t full_w)
{
  if (max <= 0 || cur <= 0)
    return 0;
  if (cur > max)
    cur = max;
  return (uint32_t)(((uint64_t)cur * full_w) / (uint32_t)max);
}

static void hud_draw_sys_text(const struct rvn_hud_art *art, struct rvn_frame *fb,
                              int32_t x640, int32_t y480,
                              uint8_t r, uint8_t g, uint8_t b, const char *txt)
{
  if (!txt || !*txt)
    return;
  if (art->has_hud_font && fb->w == 640u) {
    rvn_ui_draw_text(fb, &art->hud_font, x640 + 1, scale_y(fb, y480 + 1), 0, 0, 0, txt);
    rvn_ui_draw_text(fb, &art->hud_font, x640, scale_y(fb, y480), r, g, b, txt);
  } else {
    hud_draw_prop_text(fb, x640, y480, r, g, b, 1, txt);
  }
}

static int32_t hud_measure_sys_width(const struct rvn_hud_art *art,
                                     const struct rvn_frame *fb, const char *txt)
{
  if (!txt || !*txt)
    return 0;
  if (art->has_hud_font && fb->w == 640u) {
    uint32_t w = 0;
    rvn_ui_measure_text(&art->hud_font, txt, &w, NULL);
    return (int32_t)w;
  }
  return hud_measure_prop_width(txt);
}

static void render_bust_portrait(struct rvn_actor3d_cache *actor3d,
                                 const char *model_path,
                                 char cached_path[128],
                                 uint8_t dst_rgba[30u * 30u * 4u],
                                 uint8_t *valid_io)
{
  if (!actor3d || !model_path || !*model_path || !cached_path || !dst_rgba || !valid_io)
    return;
  if (*valid_io && strcmp(cached_path, model_path) == 0)
    return;

  uint8_t *buf = calloc(96u * 96u, 4u);
  if (!buf)
    return;
  if (rvn_actor3d_render_rgba_ex(actor3d, model_path, "stand", 0.0f,
                                 HUD_ART_PI + 0.35f, 1.0f, 0, 0,
                                 buf, 96, 96, 48, 84) != 1) {
    free(buf);
    return;
  }

  int32_t minx = 96, miny = 96, maxx = -1, maxy = -1;
  for (int32_t y = 0; y < 96; ++y) {
    for (int32_t x = 0; x < 96; ++x) {
      if (buf[((size_t)y * 96u + (size_t)x) * 4u + 3u] >= 128u) {
        if (x < minx) minx = x;
        if (x > maxx) maxx = x;
        if (y < miny) miny = y;
        if (y > maxy) maxy = y;
      }
    }
  }
  if (maxx < minx || maxy < miny) {
    free(buf);
    return;
  }

  const int32_t bh = maxy - miny + 1;
  const int32_t top_y1 = miny + (bh * 35) / 100;
  int64_t sum_x = 0, top_cnt = 0;
  for (int32_t y = miny; y <= top_y1 && y < 96; ++y) {
    for (int32_t x = minx; x <= maxx; ++x) {
      if (buf[((size_t)y * 96u + (size_t)x) * 4u + 3u] >= 128u) {
        sum_x += x;
        ++top_cnt;
      }
    }
  }
  const int32_t cx = top_cnt > 0 ? (int32_t)(sum_x / top_cnt) : (minx + maxx) / 2;
  int32_t side = (bh * 34) / 100;
  if (side < 16) side = 16;
  if (side > 80) side = 80;
  int32_t x0 = cx - side / 2;
  int32_t y0 = miny - bh / 32;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x0 + side > 96) x0 = 96 - side;
  if (y0 + side > 96) y0 = 96 - side;

  static const float backdrop[3] = {12.0f, 10.0f, 14.0f};
  for (uint32_t py = 0; py < 30u; ++py) {
    const float fy0 = (float)y0 + ((float)py * (float)side) / 30.0f;
    const float fy1 = (float)y0 + ((float)(py + 1u) * (float)side) / 30.0f;
    const int32_t sy0 = (int32_t)fmaxf(0.0f, floorf(fy0));
    const int32_t sy1 = (int32_t)fminf(96.0f, ceilf(fy1));
    for (uint32_t px = 0; px < 30u; ++px) {
      uint8_t *d = dst_rgba + ((size_t)py * 30u + px) * 4u;
      const float dx = (float)px - 14.5f;
      const float dy = (float)py - 14.5f;
      const float r = sqrtf(dx*dx + dy*dy);
      if (r >= 14.8f) {
        d[0] = d[1] = d[2] = d[3] = 0u;
        continue;
      }
      const float fx0 = (float)x0 + ((float)px * (float)side) / 30.0f;
      const float fx1 = (float)x0 + ((float)(px + 1u) * (float)side) / 30.0f;
      const int32_t sx0 = (int32_t)fmaxf(0.0f, floorf(fx0));
      const int32_t sx1 = (int32_t)fminf(96.0f, ceilf(fx1));
      float sum[3] = {0.0f};
      for (int32_t sy = sy0; sy < sy1; ++sy) {
        const float wy = fminf(fy1, (float)(sy + 1)) - fmaxf(fy0, (float)sy);
        for (int32_t sx = sx0; sx < sx1; ++sx) {
          const uint8_t *s = buf + ((size_t)sy * 96u + (size_t)sx) * 4u;
          if (s[3] < 128u)
            continue;
          const float wx = fminf(fx1, (float)(sx + 1)) - fmaxf(fx0, (float)sx);
          const float weight = wx * wy * ((float)s[3] / 255.0f);
          for (unsigned k = 0; k < 3u; ++k) {
            const float foreground = fminf(255.0f, (float)s[k] * 1.35f);
            sum[k] += weight * (foreground - backdrop[k]);
          }
        }
      }
      const float area = (fx1 - fx0) * (fy1 - fy0);
      for (unsigned k = 0; k < 3u; ++k) {
        const float color = backdrop[k] + sum[k] / area;
        d[k] = (uint8_t)lroundf(fminf(255.0f, fmaxf(0.0f, color)));
      }
      d[3] = 255u;
      if (r > 13.5f) {
        const float alpha = 255.0f * (14.8f - r) / (14.8f - 13.5f);
        d[3] = (uint8_t)lroundf(fminf(255.0f, fmaxf(0.0f, alpha)));
      }
    }
  }
  free(buf);
  snprintf(cached_path, 128u, "%s", model_path);
  *valid_io = 1u;
}

static void update_target_portrait(struct rvn_hud_art *art,
                                   struct rvn_actor3d_cache *actor3d,
                                   const char *model_path)
{
  if (!art)
    return;
  render_bust_portrait(actor3d, model_path, art->target_portrait_path,
                       art->target_portrait_rgba, &art->target_portrait_valid);
}

static const int16_t hud_equip_xy[11][2] = {
  {583, 6}, {596, 55}, {596, 199}, {456, 103}, {596, 103},
  {526, 29}, {456, 199}, {456, 55}, {469, 6}, {456, 151}, {596, 151}
};
static const uint8_t hud_equip_eqslot[11] = {
  8,  /* Arrows/Ammo */
  2,  /* Chest/Shirt */
  10, /* Boots/Feet */
  3,  /* Gloves/Gauntlets */
  4,  /* Primary Weapon */
  0,  /* Helmet/Head */
  9,  /* Legs/Pants */
  1,  /* Neck/Collar */
  7,  /* Bow/Ranged */
  5,  /* Ring 1 */
  6   /* Ring 2 / Lightsource */
};

static const uint8_t *get_item_icon(struct rvn_hud_art *art, const struct rvn_vfs *vfs,
                                    struct rvn_actor3d_cache *actor3d, const char *path)
{
  if (!path || !*path || strlen(path) >= sizeof art->item_icons[0].path) return NULL;
  for (unsigned i = 0; i < 64u; ++i)
    if (art->item_icons[i].tried && !strcasecmp(art->item_icons[i].path, path))
      return art->item_icons[i].valid ? art->item_icons[i].rgba : NULL;
  struct hud_item_icon *icon = &art->item_icons[art->item_icon_cursor++ % 64u];
  memset(icon, 0, sizeof *icon);
  memcpy(icon->path, path, strlen(path) + 1u);
  icon->tried = 1;
  char norm[256], pref[272] = {0};
  size_t n = 0;
  while (path[n] && path[n] != '#' && n + 1u < sizeof norm) {
    norm[n] = path[n] == '\\' ? '/' : path[n];
    ++n;
  }
  norm[n] = 0;
  if (path[n] && path[n] != '#') return NULL;
  if (strncasecmp(norm, "imagery/", 8u))
    snprintf(pref, sizeof pref, "Imagery/%s", norm);
  if (n >= 4u && !strcasecmp(norm + n - 4u, ".i2d") && vfs) {
    struct rvn_hud_sprite image = {0};
    if (decode_cgsr_bm(vfs, norm, 0, &image) == 0 ||
        (pref[0] && decode_cgsr_bm(vfs, pref, 0, &image) == 0)) {
      for (uint32_t y = 0; y < 24u; ++y) for (uint32_t x = 0; x < 24u; ++x)
        memcpy(&icon->rgba[(y * 24u + x) * 4u],
               &image.rgba[((size_t)(y * (uint64_t)image.h / 24u) * image.w +
                            x * (uint64_t)image.w / 24u) * 4u], 4u);
      icon->valid = 1;
    }
    free_sprite(&image);
  } else if (n >= 4u && !strcasecmp(norm + n - 4u, ".i3d") && actor3d) {
    icon->valid = rvn_actor3d_render_rgba(actor3d, norm, NULL, 0.0f, 0.785f,
                                          1.0f, icon->rgba, 24, 24, 12, 18) == 1;
  }
  return icon->valid ? icon->rgba : NULL;
}

static void hud_icon(struct rvn_frame *fb, const uint8_t *rgba, int x, int y, int size)
{
  if (!rgba) return;
  struct hud_canvas c = hud_full_canvas(fb);
  blit_canvas_subrect_ex(&c, rgba, 24, 24, 0, 0, 24, 24,
                         (struct rvn_screen_rect){x,y,size,size}, 0, 255);
}

static int hud_explored(const struct rvn_hud_sidepane *sp, int64_t wx, int64_t wy)
{
  if (sp->map_fog_explored) return sp->map_fog_explored(sp->map_fog_ctx, wx, wy) != 0;
  if (!sp->map_fog_bits) return 1;
  int64_t dx = wx - sp->map_fog_origin_x, dy = wy - sp->map_fog_origin_y;
  if (dx < 0 || dy < 0 || dx >= 128 * 64 || dy >= 128 * 64) return 0;
  size_t bit = (size_t)(dy / 64) * 128u + (size_t)(dx / 64);
  return (sp->map_fog_bits[bit / 8u] & (1u << (bit % 8u))) != 0;
}

static void hud_rect(struct rvn_frame *fb, int x, int y, int w, int h,
                     uint8_t r, uint8_t g, uint8_t b)
{
  rvn_ui_draw_rect(fb, scale_x(fb, x), scale_y(fb, y),
                   scale_x(fb, x + w) - scale_x(fb, x),
                   scale_y(fb, y + h) - scale_y(fb, y), r, g, b, 255);
}

static inline void hud_plot_2x2(struct rvn_frame *fb, int x, int y,
                                uint32_t rgba_packed)
{
  if (fb->w != 640u || fb->h != 480u ||
      (unsigned)x >= 639u || (unsigned)y >= 479u) {
    uint8_t rgba[4];
    memcpy(rgba, &rgba_packed, sizeof rgba);
    hud_rect(fb, x, y, 2, 2, rgba[0], rgba[1], rgba[2]);
    return;
  }
  if (!fb->px)
    return;
  const uint32_t pair[2] = {rgba_packed, rgba_packed};
  const size_t stride = (size_t)fb->w * 4u;
  uint8_t *dst = fb->px + (size_t)y * stride + (size_t)x * 4u;
  memcpy(dst, pair, sizeof pair);
  memcpy(dst + stride, pair, sizeof pair);
}

static void hud_border(struct rvn_frame *fb, int x, int y, int w, int h)
{
  hud_rect(fb,x,y,w,1,210,165,65); hud_rect(fb,x,y+h-1,w,1,210,165,65);
  hud_rect(fb,x,y,1,h,210,165,65); hud_rect(fb,x+w-1,y,1,h,210,165,65);
}
static void hud_label(struct rvn_frame *fb, int x, int y, const char *text)
{ hud_draw_prop_text(fb, x, y, 246, 214, 140, 1, text); }

static const char *const hud_talisman_labels[] = {
  "Sun", "Lif", "Ocn", "Law", "Sol", "Str", "Dth", "Chs", "Sky", "Eth", "Wrd", "Mon"
};
enum {
  HUD_TALISMAN_COUNT = sizeof hud_talisman_labels / sizeof hud_talisman_labels[0],
  HUD_TALISMAN_X = 462, HUD_TALISMAN_Y = 229,
  HUD_TALISMAN_W = 38, HUD_TALISMAN_H = 18,
  HUD_TALISMAN_X_STEP = 42, HUD_TALISMAN_Y_STEP = 19,
  HUD_TALISMAN_ACTION_Y = 288
};

static void hud_draw_pane(struct rvn_frame *fb, const struct rvn_hud_art *art,
                          const struct rvn_hud_sidepane *sp, unsigned tab,
                          const char *area)
{
  const struct rvn_hud_sprite *bg = tab == 1 ? &art->statspane : tab == 2 ? &art->spellpane :
                                    tab == 3 ? &art->automap_bg : &art->scroll_bg;
  if (bg->rgba) {
    if (tab == 4) hud_rect(fb, 452, 0, 188, 306, 28, 25, 24);
    blit_sprite(fb, bg, 452, 0);
  }
  else { hud_rect(fb,452,0,188,306,tab == 4 ? 115 : 28,tab == 4 ? 95 : 25,tab == 4 ? 62 : 24); hud_border(fb,452,0,188,306); }
  char buf[128];
  if (tab == 1) {
    hud_label(fb,515,108,"[1]"); hud_label(fb,541,108,"[2]");
    if (!sp || !sp->sheet) return;
    const struct rvn_char_sheet *sh = sp->sheet;
    snprintf(buf,sizeof buf,"Level %d  XP %d/%d",sh->level,sh->xp,sh->next_level_xp); hud_label(fb,460,35,buf);
    snprintf(buf,sizeof buf,sp->stat_page ? "Skill Pts: %d" : "Pts: %d",sp->stat_page ? sh->skill_points : sh->stat_points); hud_label(fb,460,51,buf);
    static const char *stats[] = {"STR","CON","AGL","RFLX","LUCK","MIND"};
    static const char *skills[] = {"ATK","DEF","INV","HND","KNF","SWD","BLD","AXE","BOW","STL","LCK"};
    int count = sp->stat_page ? 11 : 6;
    for (int i=0;i<count;++i) {
      snprintf(buf,sizeof buf,"%s %d %s",sp->stat_page ? skills[i] : stats[i],sp->stat_page ? sh->skills[i] : sh->stats[i],(sp->stat_page ? sh->skill_points : sh->stat_points)>0 ? "[+]" : "");
      hud_label(fb,476,120+i*12,buf);
    }
  } else if (tab == 2) {
    hud_label(fb,460,29,"Spells");
    hud_border(fb,548,26,36,18); hud_label(fb,556,29,"[<]");
    hud_border(fb,590,26,36,18); hud_label(fb,598,29,"[>]");
    if (sp && sp->spells && sp->spells->variants) for (uint32_t i=0;i<6u;++i) {
      uint64_t idx=(uint64_t)sp->spell_scroll+i; if (idx>=sp->spells->variant_count) break;
      const struct rvn_spell_variant *v=&sp->spells->variants[idx];
      snprintf(buf,sizeof buf,"%.11s %d",v->name,v->mana_cost); hud_label(fb,460,48+(int)i*24,buf);
      for (int j=0;j<4;++j) { snprintf(buf,sizeof buf,"%d",j+1); hud_label(fb,576+j*15,48+(int)i*24,buf); }
    }
    if (sp) { snprintf(buf,sizeof buf,"Runes: %.8s",sp->talisman_buf); hud_label(fb,462,200,buf); snprintf(buf,sizeof buf,"%.24s",sp->resolved_spell_name); hud_label(fb,462,214,buf); }
    for (int i = 0; i < HUD_TALISMAN_COUNT; ++i) {
      int x = HUD_TALISMAN_X + (i % 4) * HUD_TALISMAN_X_STEP;
      int y = HUD_TALISMAN_Y + (i / 4) * HUD_TALISMAN_Y_STEP;
      int owned = sp && (sp->owned_runes_mask & (1u << i));
      uint8_t r=owned?255:120,g=owned?224:118,b=owned?120:112;
      hud_rect(fb,x,y,HUD_TALISMAN_W,1,r,g,b);
      hud_rect(fb,x,y+HUD_TALISMAN_H-1,HUD_TALISMAN_W,1,r,g,b);
      hud_rect(fb,x,y,1,HUD_TALISMAN_H,r,g,b);
      hud_rect(fb,x+HUD_TALISMAN_W-1,y,1,HUD_TALISMAN_H,r,g,b);
      hud_draw_prop_text(fb,x+9,y+3,r,g,b,1,hud_talisman_labels[i]);
    }
    hud_border(fb,462,HUD_TALISMAN_ACTION_Y,80,18); hud_label(fb,480,HUD_TALISMAN_ACTION_Y+3,"[Cast]");
    hud_border(fb,548,HUD_TALISMAN_ACTION_Y,80,18); hud_label(fb,568,HUD_TALISMAN_ACTION_Y+3,"[Clear]");
  } else if (tab == 3) {
    hud_rect(fb,466,28,160,224,38,36,33);
    if (sp && sp->walkmap) {
      const uint8_t terrain_rgba[2][4] = {{25, 23, 21, 255}, {142, 125, 94, 255}};
      uint32_t terrain_packed[2];
      memcpy(terrain_packed, terrain_rgba, sizeof terrain_packed);
      int step = sp->map_zoom == 1 ? 14 : sp->map_zoom == 2 ? 40 : 24;
      for (int y=0;y<112;++y) for (int x=0;x<80;++x) {
        int64_t wx=(int64_t)sp->player_x+(x-40)*step, wy=(int64_t)sp->player_y+(y-56)*step;
        if (wx<INT32_MIN || wx>INT32_MAX || wy<INT32_MIN || wy>INT32_MAX) continue;
        if (!hud_explored(sp,wx,wy)) {
          hud_plot_2x2(fb, 466 + x * 2, 28 + y * 2, terrain_packed[0]);
          continue;
        }
        int16_t z=rvn_walkmap_sample(sp->walkmap,(int32_t)wx,(int32_t)wy);
        if (z!=RVN_WALK_VOID && z!=RVN_WALK_BLOCKED)
          hud_plot_2x2(fb, 466 + x * 2, 28 + y * 2, terrain_packed[1]);
      }
      for (uint32_t i=0;i<sp->enemy_count && i<32u;++i) {
        if (!hud_explored(sp,sp->enemy_x[i],sp->enemy_y[i])) continue;
        int64_t x=((int64_t)sp->enemy_x[i]-sp->player_x)/step+40,y=((int64_t)sp->enemy_y[i]-sp->player_y)/step+56;
        if (x>=0 && x<80 && y>=0 && y<112) hud_rect(fb,466+(int)x*2,28+(int)y*2,2,2,240,40,40);
      }
      if (sp->catalog && sp->catalog->exits) for (uint32_t i=0;i<sp->catalog->exit_count;++i) {
        const struct rvn_catalog_exit *e=&sp->catalog->exits[i]; if (e->level!=sp->level_id) continue;
        int64_t x=((int64_t)e->x-sp->player_x)/step+40,y=((int64_t)e->y-sp->player_y)/step+56;
        if (x>=0 && x<80 && y>=0 && y<112) hud_rect(fb,466+(int)x*2,28+(int)y*2,2,2,40,230,240);
      }
      hud_rect(fb,545,139,3,3,255,215,40);
    }
    if (area) { snprintf(buf,sizeof buf,"%.25s",area); hud_label(fb,466,260,buf); }
    hud_border(fb,590,256,18,16); hud_label(fb,592,258,"[+]");
    hud_border(fb,610,256,18,16); hud_label(fb,612,258,"[-]");
  } else if (tab == 4) {
    if (sp && sp->scroll_title) { snprintf(buf,sizeof buf,"%.25s",sp->scroll_title); hud_label(fb,466,20,buf); }
    if (sp && sp->scroll_body) {
      const int32_t sx0 = scale_x(fb, 466), sy0 = scale_y(fb, 40);
      const int32_t sx1 = scale_x(fb, 626), sy1 = scale_y(fb, 264);
      hud_draw_prop_text_rect(fb, (struct rvn_screen_rect){sx0, sy0, sx1 - sx0, sy1 - sy0},
                              246, 214, 140, sp->scroll_body);
    }
    hud_border(fb,466,276,36,18); hud_label(fb,474,279,"[<]");
    hud_border(fb,590,276,36,18); hud_label(fb,598,279,"[>]");
  }
}

static void hud_hover(struct rvn_hud_art *art, struct rvn_frame *fb,
                      const struct rvn_hud_sidepane *sp, struct rvn_actor3d_cache *actor3d)
{
  if (!sp || sp->hover_x < 0 || sp->hover_y < 0 || !fb->w || !fb->h ||
      (uint32_t)sp->hover_x >= fb->w || (uint32_t)sp->hover_y >= fb->h) return;
  int x=(int)((int64_t)sp->hover_x*640/fb->w), y=(int)((int64_t)sp->hover_y*480/fb->h);
  const struct rvn_item_def *def=NULL;
  const char *name=NULL;
  char detail[128] = {0};
  if (sp->drag_active) {
    if (sp->items) def=rvn_item_catalog_find_type(sp->items,sp->drag_type_id);
    if (def) hud_icon(fb,get_item_icon(art,sp->imagery_vfs,actor3d,def->imagery),x,y,24);
    name=sp->drag_label && *sp->drag_label ? sp->drag_label : def ? def->name : "Item";
    x += 26;
  } else {
    struct rvn_hud_hit hit;
    const struct rvn_spell_variant *v = NULL;
    if (!rvn_hud_art_hud_hit(fb->w,fb->h,sp,sp->hover_x,sp->hover_y,&hit)) return;
    if (sp->inv && sp->items && hit.kind == RVN_HUD_HIT_BAG_ITEM && hit.index >= 0 &&
        (size_t)hit.index < sp->inv->bag_count && hit.index < RVN_INV_CAP)
      def=rvn_item_catalog_find_type(sp->items,sp->inv->bag[hit.index].type_id);
    else if (sp->inv && sp->items && hit.kind == RVN_HUD_HIT_EQUIP_SLOT && hit.index >= 0 &&
             hit.index < RVN_EQ_SLOTS && sp->inv->equipped_valid[hit.index])
      def=rvn_item_catalog_find_type(sp->items,sp->inv->equipped[hit.index].type_id);
    else if (hit.kind == RVN_HUD_HIT_ORB && hit.index >= 0 && hit.index < 4 && sp->spells && sp->spells->variants) {
      int idx=sp->orb_spell_idx[hit.index];
      if (idx >= 0 && (uint32_t)idx < sp->spells->variant_count)
        v = &sp->spells->variants[idx];
    } else if (hit.kind == RVN_HUD_HIT_SPELL_ROW && sp->spells && sp->spells->variants &&
               hit.index >= 0 && (uint32_t)hit.index < sp->spells->variant_count) {
      v = &sp->spells->variants[hit.index];
    }
    if (v) {
      const struct rvn_spell_def *sd =
          (v->spell_idx >= 0 && (uint32_t)v->spell_idx < sp->spells->spell_count)
          ? &sp->spells->spells[v->spell_idx] : NULL;
      name = v->name;
      if (sd && sd->statline[0])
        snprintf(detail, sizeof detail, "MANA %d | %.48s", v->mana_cost, sd->statline);
      else if (sd && sd->description[0])
        snprintf(detail, sizeof detail, "MANA %d | %.64s", v->mana_cost, sd->description);
      else
        snprintf(detail, sizeof detail, "MANA %d", v->mana_cost);
    }
    if (def) {
      const struct {
        const char *label;
        int32_t value;
      } stats[] = {
        {"DMG", def->damage},
        {"PROT", def->protection},
        {"HEAL", def->heal_hp},
        {"STR", def->min_strength > 0 ? def->min_strength : 0},
        {"CON", def->min_constitution > 0 ? def->min_constitution : 0},
      };
      size_t used = 0;
      name = def->name;
      for (size_t i = 0; i < sizeof stats / sizeof stats[0]; i++) {
        if (!stats[i].value) continue;
        snprintf(detail + used, sizeof detail - used, "%s %d ", stats[i].label, stats[i].value);
        used += strlen(detail + used);
      }
      snprintf(detail + used, sizeof detail - used, "VAL %d", def->value);
    }
    x += 12; y += 14;
  }
  if (!name) return;
  char title[48]; snprintf(title,sizeof title,"%.32s",name);
  int width=hud_measure_prop_width(title), dw=hud_measure_prop_width(detail);
  if (dw > width) width=dw;
  width += 10; if (width > 640) width=640;
  int height=detail[0] ? 30 : 17;
  if (x > 640-width) x=640-width;
  if (y > 480-height) y=480-height;
  if (x < 0) x=0;
  if (y < 0) y=0;
  hud_rect(fb,x,y,width,height,24,20,14); hud_border(fb,x,y,width,height);
  hud_draw_prop_text(fb,x+4,y+3,255,224,120,0,title);
  if (detail[0]) hud_draw_prop_text(fb,x+4,y+16,230,207,157,0,detail);
}

int rvn_hud_art_draw_hud(struct rvn_hud_art *art, struct rvn_frame *fb,
                         const struct rvn_ui_font *font_opt,
                         const struct rvn_ui_hud_state *hud,
                         struct rvn_actor3d_cache *actor3d_opt,
                         const char *area_name_opt,
                         const char *banner_msg_opt,
                         uint32_t paperdoll_spin_tick,
                         const struct rvn_coop_world *coop_opt,
                         const char *endless_status_opt,
                         const char *toast_opt)
{
  if (!art || !fb || !fb->px || !hud || !rvn_hud_art_has_hud(art))
    return -1;

  (void)font_opt;

  const struct rvn_hud_sidepane *sp = hud->sidepane;
  const unsigned tab = sp && sp->active_tab < 5u ? sp->active_tab : 0u;
  /* Bottom bar and spell orb sockets rendered before right sidebar seams. */
  blit_sprite(fb, &art->bottombar, 0, 420);
for (int32_t i = 0; i < 4; ++i) {
  int x = 6 + i * 50;
  blit_sprite(fb, &art->orb_socket, x, 427);
  if (sp && sp->orb_icon_idx[i] >= 0 && sp->orb_icon_idx[i] < 54) {
    const struct rvn_hud_sprite *icon = &art->spell_icons[sp->orb_icon_idx[i]];
    if (icon->rgba) {
      int w = icon->w > 30u ? 30 : (int)icon->w, h = icon->h > 30u ? 30 : (int)icon->h;
      struct hud_canvas c = hud_full_canvas(fb);
      blit_canvas_subrect_ex(&c, icon->rgba, icon->w, icon->h, 0, 0, icon->w, icon->h,
                             (struct rvn_screen_rect){x+6+(30-w)/2,433+(30-h)/2,w,h},0,255);
    }
  }
  if (sp && sp->selected_orb == (uint8_t)i) hud_border(fb,x,427,42,42);
  char label[16]; snprintf(label,sizeof label,"F%d",(int)i+1); hud_label(fb,x+13,467,label);
}

  /* Retail stone sockets and their keyed equipment silhouettes. */
  if (tab == 0) {
  blit_sprite(fb, &art->equippane, 452, 0);
  for (unsigned i = 0; i < 11u; ++i) {
    const uint8_t eq_slot = hud_equip_eqslot[i];
    blit_sprite(fb, &art->equip_slots[i], hud_equip_xy[i][0], hud_equip_xy[i][1]);
    if (sp && sp->inv && sp->inv->equipped_valid[eq_slot]) {
      hud_border(fb,hud_equip_xy[i][0],hud_equip_xy[i][1],40,40);
      const struct rvn_item_def *def = sp->items ?
          rvn_item_catalog_find_type(sp->items, sp->inv->equipped[eq_slot].type_id) : NULL;
      if (def) hud_icon(fb,get_item_icon(art,sp->imagery_vfs,actor3d_opt,def->imagery),hud_equip_xy[i][0]+8,hud_equip_xy[i][1]+8,24);
    }
  }

  /* Live steady 3D Locke paperdoll facing forward on golden pedestal (matching 1999 UI). */
  if (actor3d_opt && art->paperdoll_rgba) {
    const uint32_t bucket = paperdoll_spin_tick >> 2;
    const uint8_t armed = hud->armed != 0;
    uint32_t gear_hash=2166136261u;
    const char *weapon=sp ? sp->equip_weapon_path : NULL;
    if (weapon) for (const unsigned char *p=(const unsigned char *)weapon; *p; ++p) gear_hash=(gear_hash ^ *p)*16777619u;
    if (sp) { gear_hash=(gear_hash ^ sp->has_armor_tint)*16777619u; gear_hash=(gear_hash ^ sp->armor_tint_r)*16777619u; gear_hash=(gear_hash ^ sp->armor_tint_g)*16777619u; gear_hash=(gear_hash ^ sp->armor_tint_b)*16777619u; }
    if (!art->paperdoll_cached_valid || art->paperdoll_cached_armed != armed ||
        art->paperdoll_cached_bucket != bucket || art->paperdoll_gear_hash != gear_hash) {
      const float anim_f = (float)paperdoll_spin_tick * 0.35f;
      art->paperdoll_cached_valid = rvn_actor3d_render_rgba_gear(actor3d_opt, "Imagery/Chars/locke.i3d",
                                "stand",
                                anim_f, HUD_ART_PI, 1.72f, hud->armed != 0, 0,
                                weapon, sp ? sp->has_armor_tint : 0,
                                sp ? sp->armor_tint_r : 0, sp ? sp->armor_tint_g : 0, sp ? sp->armor_tint_b : 0,
                                art->paperdoll_rgba,
                                (int32_t)HUD_PAPERDOLL_W, (int32_t)HUD_PAPERDOLL_H,
                                64, 206) == 1;
      art->paperdoll_cached_armed = armed;
      art->paperdoll_cached_bucket = bucket;
      art->paperdoll_gear_hash = gear_hash;
    }
    if (art->paperdoll_cached_valid) {
      blit_rgba_clipped(fb, art->paperdoll_rgba, HUD_PAPERDOLL_W,
                        HUD_PAPERDOLL_H, 482, 64, HUD_PAPERDOLL_W);
    }
  }

  } else {
    hud_draw_pane(fb, art, sp, tab, area_name_opt);
  }

  blit_sprite(fb, &art->sidepane, 452, 306);
  blit_sprite(fb, &art->inv_pouch, 462, 315);
  char gold_buf[32];
  snprintf(gold_buf, sizeof gold_buf, "%u Gp", (unsigned)hud->gold);
  if (art->has_gold_font && fb->w == 640u) {
    rvn_ui_draw_text(fb, &art->gold_font, 529, scale_y(fb, 321), 0, 0, 0, gold_buf);
    rvn_ui_draw_text(fb, &art->gold_font, 528, scale_y(fb, 320),
                     248, 206, 98, gold_buf);
  } else {
    hud_draw_prop_text(fb, 528, 320, 246, 204, 92, 1, gold_buf);
  }
  blit_sprite(fb, &art->inv_arrow_left, 590, 314);
  blit_sprite(fb, &art->inv_arrow_right, 612, 314);

if (sp && sp->inv && sp->items) for (uint32_t i=0;i<6u;++i) {
  uint64_t idx=(uint64_t)sp->bag_scroll+i;
  if (idx>=sp->inv->bag_count || idx>=RVN_INV_CAP) break;
  const struct rvn_item_stack *stack=&sp->inv->bag[idx];
  const struct rvn_item_def *def=rvn_item_catalog_find_type(sp->items,stack->type_id);
  char line[64]; snprintf(line,sizeof line,"%.20s x%u",def ? def->name : "Unknown",(unsigned)stack->count);
  if (def && def->imagery[0]) hud_icon(fb,get_item_icon(art,sp->imagery_vfs,actor3d_opt,def->imagery),461,344+(int)i*19,16);
  hud_label(fb,479,344+(int)i*19,line);
}

  /* Active atlas slices share the exact registration of the bronze tabs. */
  blit_sprite(fb, &art->sidebartabs, 400, 176);
  const struct rvn_hud_sprite *tabs = &art->sidebartabs_active;
  const uint32_t tab_y = 152u - tab * 38u;
  blit_rgba_subrect(fb, tabs->rgba, tabs->w, tabs->h,
                    0, tab_y, 52, 38, 400, 176 + (int32_t)tab_y, 52);
  if (hud->armed && tab != 2u)
    blit_rgba_subrect(fb, tabs->rgba, tabs->w, tabs->h,
                      0, 76, 52, 38, 400, 252, 52);

  /* Top-left portrait bezel, circular portrait, name/level, and stat bars. */
  blit_sprite(fb, &art->status_plaque, 22, 4);
  const struct rvn_hud_sprite *bars = &art->status_bars;
  blit_rgba_subrect(fb, bars->rgba, bars->w, bars->h,
                    2, 49, 124, 16, 60, 14, 124);
  blit_rgba_subrect(fb, bars->rgba, bars->w, bars->h,
                    1, 2, 125, 16, 59, 14, stat_fill_width(hud->hp, hud->max_hp, 125));
  blit_rgba_subrect(fb, bars->rgba, bars->w, bars->h,
                    2, 67, 75, 12, 60, 30, 75);
  blit_rgba_subrect(fb, bars->rgba, bars->w, bars->h,
                    2, 20, 76, 12, 60, 30, stat_fill_width(hud->mana, hud->max_mana, 76));
  blit_rgba_subrect(fb, bars->rgba, bars->w, bars->h,
                    2, 82, 49, 12, 60, 44, 49);
  blit_rgba_subrect(fb, bars->rgba, bars->w, bars->h,
                    2, 35, 50, 12, 60, 44,
                    stat_fill_width(hud->stamina, hud->max_stamina, 50));
  blit_sprite(fb, &art->icon_heart, 46, 8);
  blit_sprite(fb, &art->icon_mana, 46, 23);
  blit_sprite(fb, &art->icon_stam, 46, 37);
  blit_sprite(fb, &art->portrait_face, 15, 18);
  blit_sprite(fb, &art->portrait_ring, 8, 11);

  const char *name = hud->actor_name && *hud->actor_name ? hud->actor_name : "Locke";
  char lvl_buf[24];
  snprintf(lvl_buf, sizeof lvl_buf, "Level %d", hud->level > 0 ? hud->level : 1);
  hud_draw_sys_text(art, fb, 30 - hud_measure_sys_width(art, fb, name) / 2,
                    57, 248, 246, 240, name);
  hud_draw_sys_text(art, fb, 30 - hud_measure_sys_width(art, fb, lvl_buf) / 2,
                    69, 248, 246, 240, lvl_buf);

  {
    char num[16];
    snprintf(num, sizeof num, "%d", hud->hp);
    hud_draw_sys_text(art, fb, 68, 4, 255, 255, 255, num);
    snprintf(num, sizeof num, "%d", hud->mana);
    hud_draw_sys_text(art, fb, 68, 19, 255, 255, 255, num);
    snprintf(num, sizeof num, "%d", hud->stamina);
    hud_draw_sys_text(art, fb, 68, 33, 255, 255, 255, num);
  }

  /* Area entry toast above bottom bar (up to 2 lines matching 1999 UI). */
  if (area_name_opt && *area_name_opt) {
    char enter_buf[96];
    if (hud->prev_area_name && *hud->prev_area_name &&
        strcmp(hud->prev_area_name, area_name_opt) != 0) {
      snprintf(enter_buf, sizeof enter_buf, "%s entered %s", name, hud->prev_area_name);
      hud_draw_sys_text(art, fb, 6, 396, 236, 194, 88, enter_buf);
    }
    snprintf(enter_buf, sizeof enter_buf, "%s entered %s", name, area_name_opt);
    hud_draw_sys_text(art, fb, 6, 407, 236, 194, 88, enter_buf);
  }

  /* 1:1 mirrored top-right retail target enemy HUD inside the 452px viewport. */
  if (hud->target_name && *hud->target_name && hud->target_max_hp > 0) {
    blit_sprite_flipped_x(fb, &art->status_plaque, 302, 4);
    blit_rgba_subrect_flipped_x(fb, bars->rgba, bars->w, bars->h,
                                2, 49, 124, 16, 268, 14, 124);
    const uint32_t thp_w = stat_fill_width(hud->target_hp, hud->target_max_hp, 125);
    if (thp_w > 0)
      blit_rgba_subrect_flipped_x(fb, bars->rgba, bars->w, bars->h,
                                  1, 2, thp_w, 16, 393 - (int32_t)thp_w, 14, thp_w);
    blit_rgba_subrect_flipped_x(fb, bars->rgba, bars->w, bars->h,
                                2, 67, 75, 12, 317, 30, 75);
    const uint32_t tmp_w = stat_fill_width(hud->target_mana, hud->target_max_mana, 76);
    if (tmp_w > 0)
      blit_rgba_subrect_flipped_x(fb, bars->rgba, bars->w, bars->h,
                                  2, 20, tmp_w, 12, 392 - (int32_t)tmp_w, 30, tmp_w);
    blit_rgba_subrect_flipped_x(fb, bars->rgba, bars->w, bars->h,
                                2, 82, 49, 12, 343, 44, 49);
    const uint32_t tst_w = stat_fill_width(hud->target_stamina, hud->target_max_stamina, 50);
    if (tst_w > 0)
      blit_rgba_subrect_flipped_x(fb, bars->rgba, bars->w, bars->h,
                                  2, 35, tst_w, 12, 392 - (int32_t)tst_w, 44, tst_w);
    blit_sprite(fb, &art->icon_heart, 382, 8);
    blit_sprite(fb, &art->icon_mana, 382, 23);
    blit_sprite(fb, &art->icon_stam, 382, 37);

    update_target_portrait(art, actor3d_opt, hud->target_model_path);
    if (art->target_portrait_valid && hud->target_model_path &&
        strcmp(art->target_portrait_path, hud->target_model_path) == 0) {
      blit_rgba_clipped(fb, art->target_portrait_rgba, 30u, 30u, 407, 18, 30u);
    } else {
      rvn_ui_draw_rect(fb, scale_x(fb, 410), scale_y(fb, 21),
                       scale_x(fb, 24) - scale_x(fb, 0),
                       scale_y(fb, 24) - scale_y(fb, 0), 14, 12, 16, 255);
    }
    blit_sprite(fb, &art->portrait_ring, 400, 11);

    char num[16];
    snprintf(num, sizeof num, "%d", hud->target_hp > 0 ? hud->target_hp : 0);
    hud_draw_sys_text(art, fb, 384 - hud_measure_sys_width(art, fb, num), 4,
                      255, 255, 255, num);
    snprintf(num, sizeof num, "%d", hud->target_mana > 0 ? hud->target_mana : 0);
    hud_draw_sys_text(art, fb, 384 - hud_measure_sys_width(art, fb, num), 19,
                      255, 255, 255, num);
    snprintf(num, sizeof num, "%d", hud->target_stamina > 0 ? hud->target_stamina : 0);
    hud_draw_sys_text(art, fb, 384 - hud_measure_sys_width(art, fb, num), 33,
                      255, 255, 255, num);

    const char *space = strchr(hud->target_name, ' ');
    if (space && hud_measure_sys_width(art, fb, hud->target_name) > 56) {
      char line1[64], line2[64];
      size_t n1 = (size_t)(space - hud->target_name);
      if (n1 >= sizeof line1) n1 = sizeof line1 - 1u;
      memcpy(line1, hud->target_name, n1);
      line1[n1] = '\0';
      snprintf(line2, sizeof line2, "%s", space + 1);
      hud_draw_sys_text(art, fb, 422 - hud_measure_sys_width(art, fb, line1) / 2,
                        57, 248, 246, 240, line1);
      hud_draw_sys_text(art, fb, 422 - hud_measure_sys_width(art, fb, line2) / 2,
                        68, 248, 246, 240, line2);
    } else {
      hud_draw_sys_text(art, fb, 422 - hud_measure_sys_width(art, fb, hud->target_name) / 2,
                        57, 248, 246, 240, hud->target_name);
    }
  }

  /* Keep summoning dialogue banner. */
  if (banner_msg_opt && *banner_msg_opt) {
    blit_sprite(fb, &art->portrait_face, 13, 108);
    blit_sprite(fb, &art->portrait_ring, 6, 101);
    hud_draw_prop_text(fb, 54, 114, 246, 214, 72, 1, banner_msg_opt);
  }

  /* Non-overlapping co-op companion plates (seats 1..3) stacked down left. */
  if (coop_opt && coop_opt->on) {
    static const char *const seat_names[RVN_COOP_PLAYERS] = {
      "Locke", "Navarro", "Morganna", "Bayne"
    };
    int32_t slot_idx = 0;
    for (uint8_t s = 1; s < RVN_COOP_PLAYERS; ++s) {
      const struct rvn_coop_seat *st = &coop_opt->seats[s];
      if (!st->active)
        continue;
      const int32_t py = 176 + slot_idx * 28;
      rvn_ui_draw_rect(fb, scale_x(fb, 6), scale_y(fb, py),
                       scale_x(fb, 128) - scale_x(fb, 0),
                       scale_y(fb, 24) - scale_y(fb, 0), 18, 16, 24, 198);
      hud_draw_prop_text(fb, 10, py + 2, 232, 216, 178, 1, seat_names[s]);
      int32_t mhp = st->max_hp > 0 ? st->max_hp : 100;
      int32_t chp = st->hp < 0 ? 0 : (st->hp > mhp ? mhp : st->hp);
      int32_t barw = (int32_t)(((int64_t)chp * 120) / mhp);
      rvn_ui_draw_rect(fb, scale_x(fb, 10), scale_y(fb, py + 15),
                       scale_x(fb, barw > 0 ? barw : 1) - scale_x(fb, 0),
                       scale_y(fb, 5) - scale_y(fb, 0), 190, 42, 42, 255);
      ++slot_idx;
    }
  }

  /* Non-overlapping Endless Surge / proc plaque centered clear of sidebars. */
  if (endless_status_opt && *endless_status_opt) {
    rvn_ui_draw_rect(fb, scale_x(fb, 188), scale_y(fb, 34),
                     scale_x(fb, 256) - scale_x(fb, 0),
                     scale_y(fb, 18) - scale_y(fb, 0), 18, 22, 34, 210);
    hud_draw_prop_text(fb, 194, 37, 236, 222, 174, 1, endless_status_opt);
  }
  if (toast_opt && *toast_opt) {
    rvn_ui_draw_rect(fb, scale_x(fb, 188), scale_y(fb, 54),
                     scale_x(fb, 256) - scale_x(fb, 0),
                     scale_y(fb, 18) - scale_y(fb, 0), 46, 31, 76, 220);
    hud_draw_prop_text(fb, 194, 57, 255, 227, 152, 1, toast_opt);
  }
  hud_hover(art,fb,sp,actor3d_opt);
  return 0;
}

static int dlg_ascii_ieq(const char *a, const char *b)
{
  if (!a || !b) return 0;
  for (; *a && *b; ++a, ++b) {
    char ca = *a, cb = *b;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
    if (ca != cb) return 0;
  }
  return *a == *b;
}

static const struct rvn_ui_font *dlg_font(const struct rvn_hud_art *art,
                                          const struct rvn_ui_font *fallback)
{
  if (!art) return fallback;
  return art->has_dlg_font ? &art->dlg_font :
      (art->has_hud_font ? &art->hud_font : fallback);
}

static int32_t dlg_width(const struct rvn_ui_font *font, const char *text)
{
  uint32_t width = 0;
  if (!font) return hud_measure_prop_width(text);
  rvn_ui_measure_text(font, text, &width, NULL);
  return (int32_t)width;
}

/* Draw a tinted glyph mask in virtual pixels, retaining its alpha. */
static void dlg_ink(struct rvn_frame *fb, const struct rvn_ui_font *font,
                    int32_t x, int32_t y, uint8_t r, uint8_t g, uint8_t b,
                    uint8_t alpha, const char *text)
{
  const struct hud_canvas c = hud_full_canvas(fb);
  int32_t pen = 0;
  for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
    if (font) {
      const struct rvn_ui_glyph *gl = NULL;
      if (*p > RVN_UI_FIRST_CHAR && *p < RVN_UI_FIRST_CHAR + RVN_UI_CHAR_COUNT) {
        gl = &font->glyphs[*p - RVN_UI_FIRST_CHAR];
        if (!gl->rgba && *p >= 'a' && *p <= 'z')
          gl = &font->glyphs[*p - 'a' + 'A' - RVN_UI_FIRST_CHAR];
        if (!gl->rgba) gl = NULL;
      }
      if (pen > 0) pen += 1 + font->char_extra;
      if (gl) {
        for (uint32_t gy = 0; gy < gl->h; ++gy)
          for (uint32_t gx = 0; gx < gl->w; ++gx) {
            uint8_t a = (uint8_t)((gl->rgba[((size_t)gy * gl->w + gx) * 4u + 3u] * alpha + 127u) / 255u);
            if (a) hud_canvas_rect(&c, x + pen + (int32_t)gx, y + gl->y_off + (int32_t)gy, 1, 1, r, g, b, a);
          }
        pen += gl->w;
      } else pen += font->space_advance;
    } else {
      unsigned ch = *p >= 32u && *p <= 126u ? *p : '?';
      const struct hud_prop_glyph *gl = &hud_prop_font[ch - 32u];
      for (unsigned gy = 0; gy < 12u; ++gy)
        for (unsigned gx = 0; gx < gl->width; ++gx)
          if (gl->rows[gy] & (1u << (gl->width - 1u - gx)))
            hud_canvas_rect(&c, x + pen + (int32_t)gx, y + (int32_t)gy, 1, 1, r, g, b, alpha);
      pen += gl->width + 1;
    }
  }
}

static void dlg_text(struct rvn_frame *fb, const struct rvn_ui_font *font,
                     int32_t x, int32_t y, uint8_t r, uint8_t g, uint8_t b,
                     uint8_t alpha, int glow, const char *text)
{
  dlg_ink(fb, font, x + 1, y + 1, 0, 0, 0, alpha, text);
  dlg_ink(fb, font, x + 1, y, 0, 0, 0, alpha, text);
  dlg_ink(fb, font, x, y + 1, 0, 0, 0, alpha, text);
  if (glow) {
    dlg_ink(fb, font, x - 1, y, 50, 140, 255, alpha, text);
    dlg_ink(fb, font, x + 1, y, 50, 140, 255, alpha, text);
  }
  dlg_ink(fb, font, x, y, r, g, b, alpha, text);
}

static uint32_t dlg_wrap(const struct rvn_ui_font *font, const char *text,
                         char lines[][256], uint32_t max_lines)
{
  uint32_t count = 0;
  const char *p = text ? text : "";
  while (*p && count < max_lines) {
    size_t n = 0, last_space = 0;
    while (*p == ' ' || *p == '\t') ++p;
    while (*p && *p != '\n' && n < 255u) {
      lines[count][n] = *p;
      lines[count][n + 1u] = '\0';
      if (dlg_width(font, lines[count]) > 350 && n > 0) {
        if (last_space) { p -= n - last_space; n = last_space; }
        break;
      }
      if (*p == ' ' || *p == '\t') last_space = n;
      ++n; ++p;
    }
    while (n && (lines[count][n - 1u] == ' ' || lines[count][n - 1u] == '\t')) --n;
    lines[count][n] = '\0';
    if (*p == '\n') ++p;
    ++count;
  }
  return count;
}

struct dlg_choice_layout {
  char lines[8][2][256];
  uint32_t count[8];
  int32_t y[8], end[8], top;
};

static int32_t dlg_line_step(const struct rvn_ui_font *font)
{
  int32_t h = font ? (int32_t)font->line_height + 1 : 12;
  return h < 12 ? 12 : h;
}

static void dlg_layout_choices(const struct rvn_ui_font *font,
                               const struct rvn_hud_dialogue *dlg,
                               struct dlg_choice_layout *layout)
{
  uint32_t n = dlg->choice_count > 8u ? 8u : dlg->choice_count;
  int32_t step = dlg_line_step(font);
  int32_t height = 0;
  for (uint32_t i = 0; i < n; ++i) {
    char quoted[512];
    snprintf(quoted, sizeof quoted, "\"%s\"", dlg->choices[i] ? dlg->choices[i] : "");
    layout->count[i] = dlg_wrap(font, quoted, layout->lines[i], 2);
    if (!layout->count[i]) layout->count[i] = 1;
    height += (int32_t)layout->count[i] * step + 1;
  }
  layout->top = 408 - height;
  if (layout->top < 175) layout->top = 175;
  if (layout->top > 366) layout->top = 366;
  int32_t y = layout->top;
  for (uint32_t i = 0; i < n; ++i) {
    layout->y[i] = y;
    y += (int32_t)layout->count[i] * step + 1;
    layout->end[i] = y;
  }
}

static void dlg_portrait(struct rvn_hud_art *art, struct rvn_frame *fb,
                         int32_t y, int npc, uint8_t alpha)
{
  const struct hud_canvas c = hud_full_canvas(fb);
  const uint8_t *face = npc && art->speaker_portrait_valid ? art->speaker_portrait_rgba : art->portrait_face.rgba;
  uint32_t w = npc && art->speaker_portrait_valid ? 30u : art->portrait_face.w;
  uint32_t h = npc && art->speaker_portrait_valid ? 30u : art->portrait_face.h;
  if (face && w && h)
    blit_canvas_subrect_ex(&c, face, w, h, 0, 0, w, h, (struct rvn_screen_rect){33, y + 7, 30, 30}, 0, alpha);
  else {
    for (int32_t dy = -10; dy <= 10; ++dy)
      for (int32_t dx = -10; dx <= 10; ++dx)
        if (dx * dx + dy * dy <= 100)
          hud_canvas_rect(&c, 48 + dx, y + 22 + dy, 1, 1, 80, 74, 65, alpha);
  }
  if (art->portrait_ring.rgba)
    blit_canvas_subrect_ex(&c, art->portrait_ring.rgba, art->portrait_ring.w, art->portrait_ring.h,
                           0, 0, art->portrait_ring.w, art->portrait_ring.h,
                           (struct rvn_screen_rect){26, y, (int32_t)art->portrait_ring.w, (int32_t)art->portrait_ring.h}, 0, alpha);
}

int rvn_hud_art_draw_dialogue(struct rvn_hud_art *art, struct rvn_frame *fb,
                              const struct rvn_ui_font *font_opt,
                              struct rvn_actor3d_cache *actor3d_opt,
                              const struct rvn_hud_dialogue *dlg)
{
  if (!art || !fb || !fb->px || !dlg) return 0;
  const int has_text = dlg->text && dlg->text[0];
  const uint32_t choices_n = dlg->choice_count > 8u ? 8u : dlg->choice_count;
  const int is_player = dlg->is_player_line || dlg_ascii_ieq(dlg->speaker_name, "Locke") || dlg_ascii_ieq(dlg->speaker_name, "Player");
  const uint8_t alpha = dlg->fade_alpha ? dlg->fade_alpha : 255u;
  const struct rvn_ui_font *font = dlg_font(art, font_opt);
  int32_t step = dlg_line_step(font);
  if (has_text) {
    char lines[6][256];
    uint32_t count = dlg_wrap(font, dlg->text, lines, 6);
    int has_name = dlg->speaker_name && *dlg->speaker_name;
    int32_t height = (int32_t)(count + (uint32_t)has_name) * step;
    int32_t y = 101;
    if (is_player && !choices_n) {
      y = 408 - (height < 42 ? 42 : height);
      if (y < 220) y = 220;
      if (y > 366) y = 366;
    }
    int npc = !is_player && actor3d_opt && dlg->speaker_model_path && *dlg->speaker_model_path;
    if (npc) {
      render_bust_portrait(actor3d_opt, dlg->speaker_model_path, art->speaker_portrait_path,
                           art->speaker_portrait_rgba, &art->speaker_portrait_valid);
      npc = art->speaker_portrait_valid && strcmp(art->speaker_portrait_path, dlg->speaker_model_path) == 0;
    }
    dlg_portrait(art, fb, y, npc, alpha);
    static const uint8_t colors[4][3] = {{255,236,72},{72,238,255},{120,245,120},{255,136,112}};
    uint32_t hash = 0;
    if (dlg->speaker_name) for (const unsigned char *p = (const unsigned char *)dlg->speaker_name; *p; ++p) {
      unsigned char ch = *p >= 'A' && *p <= 'Z' ? (unsigned char)(*p + ('a' - 'A')) : *p;
      hash = hash * 33u + ch;
    }
    const uint8_t *color = colors[dlg_ascii_ieq(dlg->speaker_name, "Sardok") ? 0u : hash % 4u];
    uint8_t r = is_player ? 60 : color[0], g = is_player ? 175 : color[1], b = is_player ? 255 : color[2];
    int32_t ty = y;
    if (has_name) { dlg_text(fb, font, 76, ty, r, g, b, alpha, 0, dlg->speaker_name); ty += step; }
    for (uint32_t i = 0; i < count; ++i, ty += step)
      dlg_text(fb, font, 76, ty, r, g, b, alpha, 0, lines[i]);
  }
  if (choices_n) {
    struct dlg_choice_layout layout = {0};
    dlg_layout_choices(font, dlg, &layout);
    dlg_portrait(art, fb, layout.top, 0, alpha);
    for (uint32_t i = 0; i < choices_n; ++i) {
      int focus = dlg->choice_focus == (int32_t)i;
      for (uint32_t j = 0; j < layout.count[i]; ++j)
        dlg_text(fb, font, 76, layout.y[i] + (int32_t)j * step,
                 focus ? 255 : 60, focus ? 255 : 175, 255, alpha, focus, layout.lines[i][j]);
    }
  }
  return 0;
}

int32_t rvn_hud_art_dialogue_hit_choice(const struct rvn_hud_art *art,
                                         uint32_t fb_w, uint32_t fb_h,
                                         const struct rvn_ui_font *font_opt,
                                         const struct rvn_hud_dialogue *dlg,
                                         int32_t fb_x, int32_t fb_y)
{
  if (!art || !dlg || !fb_w || !fb_h || fb_x < 0 || fb_y < 0 ||
      (uint32_t)fb_x >= fb_w || (uint32_t)fb_y >= fb_h) return -1;
  int32_t x = (int32_t)((int64_t)fb_x * 640 / fb_w);
  int32_t y = (int32_t)((int64_t)fb_y * 480 / fb_h);
  if (x < 74 || x > 426) return -1;
  struct dlg_choice_layout layout = {0};
  dlg_layout_choices(dlg_font(art, font_opt), dlg, &layout);
  uint32_t n = dlg->choice_count > 8u ? 8u : dlg->choice_count;
  for (uint32_t i = 0; i < n; ++i)
    if (y >= layout.y[i] && y < layout.end[i]) return (int32_t)i;
  return -1;
}

static uint32_t shop_first(const struct rvn_hud_shop *shop)
{
  uint32_t max_scroll = shop->item_count > 10u ? shop->item_count - 10u : 0u;
  return shop->scroll < max_scroll ? shop->scroll : max_scroll;
}

int rvn_hud_art_draw_shop(struct rvn_hud_art *art, struct rvn_frame *fb,
                           const struct rvn_ui_font *font_opt,
                           const struct rvn_hud_shop *shop)
{
  if (!fb || !fb->px || !shop) return 0;
  const struct hud_canvas c = hud_full_canvas(fb);
  const struct rvn_ui_font *font = dlg_font(art, font_opt);
  if (art && art->buysell_bg.rgba) {
    blit_canvas_subrect_ex(&c, art->buysell_bg.rgba, art->buysell_bg.w, art->buysell_bg.h,
                           0, 0, art->buysell_bg.w, art->buysell_bg.h,
                           (struct rvn_screen_rect){40,56,372,344}, 0, 255);
    hud_canvas_rect(&c, 52,118,348,224,10,12,18,155);
  } else {
    hud_canvas_rect(&c,40,56,372,344,135,105,47,255);
    hud_canvas_rect(&c,42,58,368,340,35,32,31,255);
    hud_canvas_rect(&c,46,62,360,332,20,20,23,255);
  }
  char buf[256];
  snprintf(buf, sizeof buf, "%s - %s", shop->shop_type ? shop->shop_type : "Shop", shop->salesperson ? shop->salesperson : "");
  dlg_text(fb,font,52,68,255,186,0,255,0,buf);
  snprintf(buf, sizeof buf, "Gold: %u", (unsigned)shop->gold);
  dlg_text(fb,font,300,68,255,186,0,255,0,buf);
  hud_canvas_rect(&c,52,92,96,18,90,68,30,200);
  hud_canvas_rect(&c,324,92,76,18,90,68,30,200);
  dlg_text(fb,font,56,95,255,186,0,255,0,shop->mode ? "[Sell]" : "[Buy]");
  dlg_text(fb,font,328,95,255,186,0,255,0,"[Close]");
  uint32_t first = shop_first(shop);
  for (uint32_t row = 0; row < 10u && first + row < shop->item_count; ++row) {
    uint32_t i = first + row;
    int32_t y = 124 + (int32_t)row * 21;
    int focused = shop->focus >= 0 && (uint32_t)shop->focus == i;
    if (focused) hud_canvas_rect(&c,52,y,348,21,130,96,25,180);
    const char *label = shop->item_labels && shop->item_labels[i] ? shop->item_labels[i] : "";
    dlg_text(fb,font,56,y + 3,focused ? 255 : 235,focused ? 255 : 226,focused ? 255 : 200,255,0,label);
  }
  if (shop->mode == 1 && !shop->item_count)
    dlg_text(fb,font,56,127,235,226,200,255,0,"Nothing sellable here");
  dlg_text(fb,font,52,376,255,186,0,255,0,"TAB:Mode  ENTER:Act  ESC:Close");
  return 0;
}

int32_t rvn_hud_art_shop_hit(uint32_t fb_w, uint32_t fb_h,
                              const struct rvn_hud_shop *shop,
                              int32_t fb_x, int32_t fb_y)
{
  if (!shop || !fb_w || !fb_h || fb_x < 0 || fb_y < 0 ||
      (uint32_t)fb_x >= fb_w || (uint32_t)fb_y >= fb_h) return -1;
  int32_t x = (int32_t)((int64_t)fb_x * 640 / fb_w);
  int32_t y = (int32_t)((int64_t)fb_y * 480 / fb_h);
  if (y >= 92 && y < 110) {
    if (x >= 52 && x < 148) return -2;
    if (x >= 324 && x < 400) return -3;
  }
  if (x >= 52 && x < 400 && y >= 124 && y < 334) {
    uint32_t i = shop_first(shop) + (uint32_t)(y - 124) / 21u;
    if (i < shop->item_count && i <= INT32_MAX) return (int32_t)i;
  }
  return -1;
}

static int hud_hit_rect(int x, int y, int rx, int ry, int w, int h)
{
  return x >= rx && x < rx + w && y >= ry && y < ry + h;
}

int rvn_hud_art_hud_hit(uint32_t fb_w, uint32_t fb_h,
                        const struct rvn_hud_sidepane *sp_opt,
                        int32_t fb_x, int32_t fb_y, struct rvn_hud_hit *out)
{
  if (out) *out = (struct rvn_hud_hit){RVN_HUD_HIT_NONE, -1, -1};
  if (!out || !fb_w || !fb_h || fb_x < 0 || fb_y < 0 ||
      (uint32_t)fb_x >= fb_w || (uint32_t)fb_y >= fb_h) return 0;
  int x = (int)(((int64_t)(fb_x + 1) * 640 - 1) / fb_w);
  int y = (int)(((int64_t)(fb_y + 1) * 480 - 1) / fb_h);
  unsigned tab = sp_opt && sp_opt->active_tab < 5u ? sp_opt->active_tab : 0u;
#define HIT(k, i, s) do { *out = (struct rvn_hud_hit){(k), (i), (s)}; return 1; } while (0)
  for (int i=0;i<4;++i)
    if (hud_hit_rect(x,y,6+i*50,427,42,42)) HIT(RVN_HUD_HIT_ORB,i,-1);
  for (int i=0;i<5;++i)
    if (hud_hit_rect(x,y,400,176+152-i*38,52,38)) HIT(RVN_HUD_HIT_TAB,i,-1);
  if (hud_hit_rect(x,y,590,314,22,22)) HIT(RVN_HUD_HIT_BAG_PREV,-1,-1);
  if (hud_hit_rect(x,y,612,314,22,22)) HIT(RVN_HUD_HIT_BAG_NEXT,-1,-1);
  if (sp_opt && sp_opt->inv && hud_hit_rect(x,y,460,344,172,114)) {
    uint64_t idx=(uint64_t)sp_opt->bag_scroll+(unsigned)((y-344)/19);
    if (idx<sp_opt->inv->bag_count && idx<RVN_INV_CAP) HIT(RVN_HUD_HIT_BAG_ITEM,(int32_t)idx,-1);
  }
  if (tab == 0) {
    for (int i = 0; i < 11; ++i) {
      const uint8_t eq_slot = hud_equip_eqslot[i];
      if (hud_hit_rect(x,y,hud_equip_xy[i][0],hud_equip_xy[i][1],40,40)) HIT(RVN_HUD_HIT_EQUIP_SLOT,eq_slot,-1);
    }
  } else if (tab == 1) {
    if (hud_hit_rect(x,y,515,108,25,14)) HIT(RVN_HUD_HIT_STAT_PAGE,0,-1);
    if (hud_hit_rect(x,y,541,108,29,14)) HIT(RVN_HUD_HIT_STAT_PAGE,1,-1);
    int page=sp_opt && sp_opt->stat_page != 0;
    int count=page ? 11 : 6;
    for (int i=0;i<count;++i)
      if (hud_hit_rect(x,y,476,120+i*12,62,12)) HIT(page ? RVN_HUD_HIT_SKILL_TRAIN : RVN_HUD_HIT_STAT_TRAIN,i,-1);
  } else if (tab == 2) {
    if (hud_hit_rect(x,y,548,26,36,18)) HIT(RVN_HUD_HIT_SPELL_PREV,-1,-1);
    if (hud_hit_rect(x,y,590,26,36,18)) HIT(RVN_HUD_HIT_SPELL_NEXT,-1,-1);
    if (sp_opt && sp_opt->spells && sp_opt->spells->variants) for (int i=0;i<6;++i) {
      uint64_t idx=(uint64_t)sp_opt->spell_scroll+(unsigned)i;
      if (idx>=sp_opt->spells->variant_count || idx>INT32_MAX) break;
      for (int j=0;j<4;++j)
        if (hud_hit_rect(x,y,576+j*15,48+i*24,15,22)) HIT(RVN_HUD_HIT_SPELL_BIND_ORB,(int32_t)idx,j);
      if (hud_hit_rect(x,y,460,48+i*24,116,22)) HIT(RVN_HUD_HIT_SPELL_ROW,(int32_t)idx,-1);
    }
    for (int i = 0; i < HUD_TALISMAN_COUNT; ++i) {
      int rx = HUD_TALISMAN_X + (i % 4) * HUD_TALISMAN_X_STEP;
      int ry = HUD_TALISMAN_Y + (i / 4) * HUD_TALISMAN_Y_STEP;
      if (hud_hit_rect(x,y,rx,ry,HUD_TALISMAN_W,HUD_TALISMAN_H)) HIT(RVN_HUD_HIT_TALISMAN_ADD,i,-1);
    }
    if (hud_hit_rect(x,y,462,HUD_TALISMAN_ACTION_Y,80,18)) HIT(RVN_HUD_HIT_TALISMAN_CAST,-1,-1);
    if (hud_hit_rect(x,y,548,HUD_TALISMAN_ACTION_Y,80,18)) HIT(RVN_HUD_HIT_TALISMAN_CLEAR,-1,-1);
  } else if (tab == 3) {
    if (hud_hit_rect(x,y,590,256,18,16)) HIT(RVN_HUD_HIT_MAP_ZOOM_IN,-1,-1);
    if (hud_hit_rect(x,y,610,256,18,16)) HIT(RVN_HUD_HIT_MAP_ZOOM_OUT,-1,-1);
  } else if (tab == 4) {
    if (hud_hit_rect(x,y,466,276,36,18)) HIT(RVN_HUD_HIT_SCROLL_PREV,-1,-1);
    if (hud_hit_rect(x,y,590,276,36,18)) HIT(RVN_HUD_HIT_SCROLL_NEXT,-1,-1);
  }
  if (x >= 452 || y >= 420) HIT(RVN_HUD_HIT_CHROME_CONSUME,-1,-1);
#undef HIT
  return 0;
}

void rvn_hud_art_draw_cursor(const struct rvn_hud_art *art, struct rvn_frame *fb,
                             int32_t fb_x, int32_t fb_y, enum rvn_cursor_kind kind)
{
  static const char *const shapes[6][14] = {
    {"#             ","##            ","#o#           ","#oo#          ","#ooo#         ","#oooo#        ","#ooooo#       ","#oooooo#      ","#oooo####     ","#oo#o#        ","#o# #o#       ","##  #o#       ","#    ##       ","              "},
    {" #         #  "," oo       oo  ","  oo     oo   ","   oo   oo    ","    oo oo     ","     ooo      ","      o       ","     ooo      ","    oo oo     ","   oo   oo    ","  ###   ###   ","   o     o    ","  #       #   ","              "},
    {"   ########   ","  #oooooooo#  "," #oooooooooo# "," #oooooooooo# "," #oooooooooo# "," #oooooooooo# "," #oooooooooo# ","  #oooooooo#  ","   ####oo##   ","      #o#     ","     #o#      ","    ##        ","              ","              "},
    {"     ####     ","    #oooo#    ","     #oo#     ","   ##oooo##   ","  #oooooooo#  "," #oooooooooo# "," #oooooooooo# "," #oooooooooo# "," #oooooooooo# ","  #oooooooo#  ","   ########   ","              ","              ","              "},
    {"    ######    ","   #oooooo#   ","  #oo####oo#  "," #oo#    #oo# "," #oo#    #oo# "," #oo#    #oo# "," #oo#    #oo# "," #oo#    #oo# "," #oo#    #oo# "," #oo#    #oo# "," #oo#    #oo# "," #oo######oo# "," ############ ","              "},
    {"      o       ","      o       ","  o   o   o   ","   o  o  o    ","    o o o     ","     ooo      ","ooooooooooooo ","     ooo      ","    o o o     ","   o  o  o    ","  o   o   o   ","      o       ","      o       ","              "}
  };
  static const uint8_t colors[6][3]={{255,210,90},{210,45,55},{255,210,90},
                                     {255,210,90},{80,220,235},{190,120,255}};
  (void)art;
  if (!fb || !fb->px || !fb->w || !fb->h) return;
  unsigned k=(unsigned)kind < 6u ? (unsigned)kind : 0u;
  for (int y=0;y<14;++y) for (int x=0;x<14;++x) {
    char ch=shapes[k][y][x];
    int64_t px=(int64_t)fb_x+x, py=(int64_t)fb_y+y;
    if (ch == ' ' || px < 0 || py < 0 || px >= fb->w || py >= fb->h) continue;
    size_t off=((size_t)py*fb->w+(size_t)px)*4u;
    fb->px[off]=ch=='#' ? 45 : colors[k][0];
    fb->px[off+1]=ch=='#' ? 32 : colors[k][1];
    fb->px[off+2]=ch=='#' ? 24 : colors[k][2];
    fb->px[off+3]=255;
  }
}
