/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ui/hud_art.h"

#include "fmt/cgsr.h"
#include "render/actor3d.h"
#include "render/render.h"
#include "sim/coop.h"
#include "ui/screen.h"
#include "ui/ui.h"
#include "vfs/vfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
  struct rvn_hud_sprite menu_hover[5];
  struct rvn_hud_sprite menu_norm[5];
  struct rvn_hud_sprite bottombar;
  struct rvn_hud_sprite orb_socket;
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
  art->target_portrait_valid = 0;
  art->target_portrait_path[0] = '\0';
  art->speaker_portrait_valid = 0;
  art->speaker_portrait_path[0] = '\0';
  free_sprite(&art->menu_bg);
  free_sprite(&art->load_bg);
  free_sprite(&art->load_bar);
  for (unsigned i = 0; i < 5u; ++i) {
    free_sprite(&art->menu_hover[i]);
    free_sprite(&art->menu_norm[i]);
  }
  free_sprite(&art->bottombar);
  free_sprite(&art->orb_socket);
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
static int decode_cgsr_bm_565_a5(const struct rvn_vfs *vfs, const char *path,
                                 uint32_t bm_idx, struct rvn_hud_sprite *out)
{
  uint8_t *raw = NULL;
  size_t len = 0;
  if (!vfs || !path || !out ||
      rvn_vfs_read(vfs, path, 8u << 20, &raw, &len) != RVN_VFS_OK)
    return -1;
  struct rvn_cgsr c;
  rvn_cgsr_init(&c);
  const enum rvn_cgsr_err err = rvn_cgsr_parse(raw, len, &c);
  free(raw);
  if (err != RVN_CGSR_OK || !c.bitmaps || bm_idx >= c.n_offsets) {
    rvn_cgsr_free(&c);
    return -1;
  }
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
    rvn_cgsr_free(&c);
    return -1;
  }
  uint8_t *rgba = malloc(pixels * 4u);
  if (!rgba) {
    rvn_cgsr_free(&c);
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
  rvn_cgsr_free(&c);
  return 0;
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
  (void)decode_cgsr_bm(vfs, "bottombar.dat", 0, &art->bottombar);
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
  if (rvn_ui_font_load_vfs(&art->dlg_font, vfs, "sysfont.dat") == 0)
    art->has_dlg_font = 1;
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
                                   int32_t x640, int32_t y480, uint32_t clip_w,
                                   int flip_x)
{
  struct rvn_frame *fb = c->fb;
  if (!fb || !fb->px || !src || !rw || !rh || !clip_w ||
      sx0 >= sw || sy0 >= sh || rw > sw - sx0 || rh > sh - sy0)
    return;
  if (clip_w > rw)
    clip_w = rw;

  const int32_t dx0 = canvas_x(c, x640);
  const int32_t dy0 = canvas_y(c, y480);
  const int32_t dx1 = canvas_x(c, x640 + (int32_t)clip_w);
  const int32_t dy1 = canvas_y(c, y480 + (int32_t)rh);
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

  const int fast_one_to_one = (dw == (int32_t)clip_w && dh == (int32_t)rh);
  for (int32_t py = y_start; py < y_end; ++py) {
    const uint32_t sy = fast_one_to_one ? (uint32_t)(py - dy0) :
        (uint32_t)(((int64_t)(py - dy0) * rh) / dh);
    const uint8_t *row_src = src + ((size_t)(sy0 + sy) * sw + sx0) * 4u;
    uint8_t *row_dst = fb->px + (size_t)py * fb->w * 4u;
    for (int32_t px = x_start; px < x_end; ++px) {
      const uint32_t lx = fast_one_to_one ? (uint32_t)(px - dx0) :
          (uint32_t)(((int64_t)(px - dx0) * clip_w) / dw);
      const uint32_t sx = flip_x ? (clip_w - 1u - lx) : lx;
      const uint8_t *s = row_src + (size_t)sx * 4u;
      const uint32_t a = s[3];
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
  blit_canvas_subrect_ex(c, src, sw, sh, sx0, sy0, rw, rh, x640, y480, clip_w, 0);
}

static void blit_rgba_subrect(struct rvn_frame *fb, const uint8_t *src,
                               uint32_t sw, uint32_t sh,
                               uint32_t sx0, uint32_t sy0,
                               uint32_t rw, uint32_t rh,
                               int32_t x640, int32_t y480, uint32_t clip_w)
{
  const struct hud_canvas c = hud_full_canvas(fb);
  blit_canvas_subrect_ex(&c, src, sw, sh, sx0, sy0, rw, rh, x640, y480, clip_w, 0);
}

static void blit_rgba_subrect_flipped_x(struct rvn_frame *fb, const uint8_t *src,
                                         uint32_t sw, uint32_t sh,
                                         uint32_t sx0, uint32_t sy0,
                                         uint32_t rw, uint32_t rh,
                                         int32_t x640, int32_t y480, uint32_t clip_w)
{
  const struct hud_canvas c = hud_full_canvas(fb);
  blit_canvas_subrect_ex(&c, src, sw, sh, sx0, sy0, rw, rh, x640, y480, clip_w, 1);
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
  size_t used = 0;
  int32_t line_w = 0, lines = 1;
  const int32_t max_lines = rect.h / (12 * scale);
  for (const unsigned char *p = (const unsigned char *)txt;
       *p && used + 2u < sizeof wrapped; ++p) {
    const unsigned ch = *p >= 32u && *p <= 126u ? *p : '?';
    const int32_t advance = hud_prop_font[ch - 32u].width + 1;
    if (*p == '\n' || line_w + advance - 1 > limit) {
      if (lines >= max_lines)
        break;
      wrapped[used++] = '\n';
      line_w = 0;
      ++lines;
      if (*p == '\n')
        continue;
    }
    wrapped[used++] = (char)ch;
    line_w += advance;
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
  rvn_ui_draw_rect(fb, bounds.x, bounds.y, bounds.w, bounds.h, 22, 25, 29, 248);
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

  for (uint32_t py = 0; py < 30u; ++py) {
    const uint32_t sy = (uint32_t)y0 + (py * (uint32_t)side) / 30u;
    for (uint32_t px = 0; px < 30u; ++px) {
      const uint32_t sx = (uint32_t)x0 + (px * (uint32_t)side) / 30u;
      const uint8_t *s = buf + ((size_t)sy * 96u + sx) * 4u;
      uint8_t *d = dst_rgba + ((size_t)py * 30u + px) * 4u;
      const float dx = (float)px - 14.5f;
      const float dy = (float)py - 14.5f;
      if (dx * dx + dy * dy > 14.5f * 14.5f) {
        d[0] = d[1] = d[2] = d[3] = 0u;
        continue;
      }
      if (s[3] >= 128u) {
        const uint32_t r = ((uint32_t)s[0] * 135u) / 100u;
        const uint32_t g = ((uint32_t)s[1] * 135u) / 100u;
        const uint32_t b = ((uint32_t)s[2] * 135u) / 100u;
        d[0] = (uint8_t)(r > 255u ? 255u : r);
        d[1] = (uint8_t)(g > 255u ? 255u : g);
        d[2] = (uint8_t)(b > 255u ? 255u : b);
        d[3] = 255u;
      } else {
        d[0] = 12u; d[1] = 10u; d[2] = 14u; d[3] = 255u;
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

  /* Bottom bar and spell orb sockets rendered before right sidebar seams. */
  blit_sprite(fb, &art->bottombar, 0, 420);
  for (int32_t i = 0; i < 4; ++i)
    blit_sprite(fb, &art->orb_socket, 6 + i * 50, 427);

  /* Retail stone sockets and their keyed equipment silhouettes. */
  blit_sprite(fb, &art->equippane, 452, 0);
  static const int16_t equip_xy[11][2] = {
    {583, 6}, {596, 55}, {596, 199}, {456, 103}, {596, 103},
    {526, 29}, {456, 199}, {456, 55}, {469, 6}, {456, 151}, {596, 151}
  };
  for (unsigned i = 0; i < 11u; ++i)
    blit_sprite(fb, &art->equip_slots[i], equip_xy[i][0], equip_xy[i][1]);

  /* Live steady 3D Locke paperdoll facing forward on golden pedestal (matching 1999 UI). */
  if (actor3d_opt && art->paperdoll_rgba) {
    const uint32_t bucket = paperdoll_spin_tick >> 1;
    const uint8_t armed = hud->armed != 0;
    if (!art->paperdoll_cached_valid || art->paperdoll_cached_armed != armed ||
        art->paperdoll_cached_bucket != bucket) {
      const float anim_f = (float)paperdoll_spin_tick * 0.35f;
      art->paperdoll_cached_valid = rvn_actor3d_render_rgba_ex(actor3d_opt, "Imagery/Chars/locke.i3d",
                                "stand",
                                anim_f, HUD_ART_PI, 1.72f, hud->armed != 0, 0,
                                art->paperdoll_rgba,
                                (int32_t)HUD_PAPERDOLL_W, (int32_t)HUD_PAPERDOLL_H,
                                64, 206) == 1;
      art->paperdoll_cached_armed = armed;
      art->paperdoll_cached_bucket = bucket;
    }
    if (art->paperdoll_cached_valid) {
      blit_rgba_clipped(fb, art->paperdoll_rgba, HUD_PAPERDOLL_W,
                        HUD_PAPERDOLL_H, 482, 64, HUD_PAPERDOLL_W);
    }
  }

  blit_sprite(fb, &art->sidepane, 452, 306);
  blit_sprite(fb, &art->inv_pouch, 462, 315);
  if (art->has_gold_font && fb->w == 640u) {
    rvn_ui_draw_text(fb, &art->gold_font, 529, scale_y(fb, 321), 0, 0, 0, "0 Gp");
    rvn_ui_draw_text(fb, &art->gold_font, 528, scale_y(fb, 320),
                     248, 206, 98, "0 Gp");
  } else {
    hud_draw_prop_text(fb, 528, 320, 246, 204, 92, 1, "0 Gp");
  }
  blit_sprite(fb, &art->inv_arrow_left, 590, 314);
  blit_sprite(fb, &art->inv_arrow_right, 612, 314);

  /* Active atlas slices share the exact registration of the bronze tabs. */
  blit_sprite(fb, &art->sidebartabs, 400, 176);
  const struct rvn_hud_sprite *tabs = &art->sidebartabs_active;
  blit_rgba_subrect(fb, tabs->rgba, tabs->w, tabs->h,
                    0, 152, 52, 40, 400, 328, 52);
  if (hud->armed)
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

static void dlg_draw_text(const struct rvn_hud_art *art, struct rvn_frame *fb,
                          const struct rvn_ui_font *font_opt,
                          int32_t x640, int32_t y480,
                          uint8_t r, uint8_t g, uint8_t b, const char *txt)
{
  if (!txt || !*txt) return;
  if (art->has_hud_font && fb->w == 640u) {
    hud_draw_sys_text(art, fb, x640, y480, r, g, b, txt);
  } else if (font_opt && fb->w == 640u) {
    rvn_ui_draw_text(fb, font_opt, x640 + 1, scale_y(fb, y480 + 1), 0, 0, 0, txt);
    rvn_ui_draw_text(fb, font_opt, x640, scale_y(fb, y480), r, g, b, txt);
  } else {
    hud_draw_prop_text(fb, x640, y480, r, g, b, 1, txt);
  }
}

static int32_t dlg_measure_width(const struct rvn_hud_art *art,
                                 const struct rvn_frame *fb,
                                 const struct rvn_ui_font *font_opt,
                                 const char *txt)
{
  if (!txt || !*txt) return 0;
  if (art->has_hud_font && fb->w == 640u)
    return hud_measure_sys_width(art, fb, txt);
  if (font_opt && fb->w == 640u) {
    uint32_t w = 0;
    rvn_ui_measure_text(font_opt, txt, &w, NULL);
    return (int32_t)w;
  }
  return hud_measure_prop_width(txt);
}

int rvn_hud_art_draw_dialogue(struct rvn_hud_art *art, struct rvn_frame *fb,
                              const struct rvn_ui_font *font_opt,
                              struct rvn_actor3d_cache *actor3d_opt,
                              const struct rvn_hud_dialogue *dlg)
{
  if (!art || !fb || !fb->px || !dlg) return 0;
  const int has_text = dlg->text && dlg->text[0];
  const uint32_t choices_n = dlg->choice_count > 8u ? 8u : dlg->choice_count;
  if (!has_text && choices_n == 0u) return 0;

  const int use_hero_face = !dlg->speaker_model_path || !dlg->speaker_model_path[0] ||
      dlg_ascii_ieq(dlg->speaker_name, "Locke") ||
      dlg_ascii_ieq(dlg->speaker_name, "Player");
  if (!use_hero_face && actor3d_opt) {
    render_bust_portrait(actor3d_opt, dlg->speaker_model_path,
                         art->speaker_portrait_path, art->speaker_portrait_rgba,
                         &art->speaker_portrait_valid);
  }

  char lines[6][96];
  uint32_t line_count = 0;
  if (has_text) {
    const char *p = dlg->text;
    while (*p && line_count < 6u) {
      while (*p == ' ' || *p == '\t') ++p;
      if (!*p) break;
      char *dst = lines[line_count];
      size_t len = 0;
      while (*p && *p != '\n' && len + 1u < sizeof lines[0]) {
        const char *wp = p;
        while (*wp && *wp != ' ' && *wp != '\t' && *wp != '\n') ++wp;
        size_t wlen = (size_t)(wp - p);
        if (wlen == 0u) {
          ++p;
          continue;
        }
        char cand[96];
        size_t clen = len;
        memcpy(cand, dst, clen);
        if (clen > 0 && clen + 1u < sizeof cand) cand[clen++] = ' ';
        size_t copy_w = wlen;
        if (clen + copy_w >= sizeof cand) copy_w = sizeof cand - 1u - clen;
        memcpy(cand + clen, p, copy_w);
        clen += copy_w;
        cand[clen] = '\0';
        if (len > 0 && dlg_measure_width(art, fb, font_opt, cand) > 386)
          break;
        memcpy(dst, cand, clen + 1u);
        len = clen;
        p = wp;
        while (*p == ' ' || *p == '\t') ++p;
      }
      if (*p == '\n') ++p;
      if (len == 0u) {
        size_t take = 0;
        while (p[take] && p[take] != '\n' && take + 1u < sizeof lines[0]) ++take;
        memcpy(dst, p, take);
        dst[take] = '\0';
        p += take;
      }
      ++line_count;
    }
  }

  const int has_speaker = dlg->speaker_name && dlg->speaker_name[0];
  int32_t content_h = 8 + (has_speaker ? 13 : 0) + (int32_t)line_count * 12 +
      (choices_n > 0u ? 4 + (int32_t)choices_n * 13 : 0);
  if (content_h < 42) content_h = 42;
  if (content_h > 280) content_h = 280;

  const int32_t bx = scale_x(fb, 48);
  const int32_t by = scale_y(fb, 101);
  const int32_t bw = scale_x(fb, 404) - scale_x(fb, 0);
  const int32_t bh = scale_y(fb, content_h) - scale_y(fb, 0);
  rvn_ui_draw_rect(fb, bx, by, bw, bh, 12, 10, 16, 196);
  rvn_ui_draw_rect(fb, bx, by, bw, 1, 112, 88, 52, 220);
  rvn_ui_draw_rect(fb, bx, by + bh - 1, bw, 1, 112, 88, 52, 220);
  rvn_ui_draw_rect(fb, bx, by, 1, bh, 112, 88, 52, 220);
  rvn_ui_draw_rect(fb, bx + bw - 1, by, 1, bh, 112, 88, 52, 220);

  if (!use_hero_face && art->speaker_portrait_valid && dlg->speaker_model_path &&
      strcmp(art->speaker_portrait_path, dlg->speaker_model_path) == 0) {
    blit_rgba_clipped(fb, art->speaker_portrait_rgba, 30u, 30u, 13, 108, 30u);
  } else if (art->portrait_face.rgba) {
    blit_sprite(fb, &art->portrait_face, 13, 108);
  } else {
    rvn_ui_draw_rect(fb, scale_x(fb, 16), scale_y(fb, 111),
                     scale_x(fb, 24) - scale_x(fb, 0),
                     scale_y(fb, 24) - scale_y(fb, 0), 18, 16, 22, 255);
  }
  if (art->portrait_ring.rgba)
    blit_sprite(fb, &art->portrait_ring, 6, 101);

  int32_t ty = 105;
  if (has_speaker) {
    dlg_draw_text(art, fb, font_opt, 54, ty, 238, 206, 124, dlg->speaker_name);
    ty += 13;
  } else {
    ty = 106;
  }
  for (uint32_t i = 0; i < line_count; ++i) {
    dlg_draw_text(art, fb, font_opt, 54, ty, 246, 226, 152, lines[i]);
    ty += 12;
  }
  if (choices_n > 0u) {
    ty += 2;
    for (uint32_t i = 0; i < choices_n; ++i) {
      const char *ct = dlg->choices[i] ? dlg->choices[i] : "";
      char opt[128];
      snprintf(opt, sizeof opt, "[%u] %s", (unsigned)(i + 1u), ct);
      const int focused = dlg->choice_focus >= 0 && (uint32_t)dlg->choice_focus == i;
      if (focused) {
        rvn_ui_draw_rect(fb, scale_x(fb, 51), scale_y(fb, ty - 1),
                         scale_x(fb, 396) - scale_x(fb, 0),
                         scale_y(fb, 12) - scale_y(fb, 0), 52, 40, 22, 180);
        dlg_draw_text(art, fb, font_opt, 54, ty, 255, 232, 118, opt);
      } else {
        dlg_draw_text(art, fb, font_opt, 54, ty, 220, 210, 186, opt);
      }
      ty += 13;
    }
  }
  return 0;
}
