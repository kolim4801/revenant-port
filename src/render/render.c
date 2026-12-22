/* SPDX-License-Identifier: GPL-3.0-or-later */
/* render: Shared scene representation, software composer and presentation.
 * L0-3: SDL-free scene -> deterministic RGBA8 composition (the pixel truth),
 * then GLES2 or software present of that frame, AUTO fallback included. The
 * projection/depth/lighting scene graph arrives with the game-data slices. */
#include <inttypes.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <SDL.h>

#include "core/core.h"
#include "platform/platform.h"
#include "render/render.h"

const char *rvn_render_component(void)
{
  return "render";
}

/* --- Scene + framebuffer core (SDL-free, pure) ---------------------------- */

int rvn_scene_init(struct rvn_scene *s, uint32_t w, uint32_t h, uint32_t pattern)
{
  if (!s)
    return -1;
  memset(s, 0, sizeof *s);
  if (w == 0 || h == 0 || w > RVN_SCENE_MAX_DIM || h > RVN_SCENE_MAX_DIM)
    return -1;
  s->width = w;
  s->height = h;
  s->pattern = pattern;
  s->frame = 0;
  return 0;
}

int rvn_frame_alloc(struct rvn_frame *fb, uint32_t w, uint32_t h)
{
  if (!fb || w == 0 || h == 0 || w > RVN_SCENE_MAX_DIM ||
      h > RVN_SCENE_MAX_DIM)
    return -1;
  /* w,h <= 8192 keep the byte count far from size_t limits. */
  fb->px = malloc((size_t)w * h * 4);
  if (!fb->px) {
    fb->w = fb->h = 0;
    return -1;
  }
  fb->w = w;
  fb->h = h;
  return 0;
}

void rvn_frame_free(struct rvn_frame *fb)
{
  if (!fb)
    return;
  free(fb->px);
  fb->px = NULL;
  fb->w = fb->h = 0;
}

uint64_t rvn_frame_hash(const struct rvn_frame *fb)
{
  /* FNV-1a/64 over the raw bytes — core's canonical digest since L0-5
   * (single implementation; golden digests unchanged). */
  struct rvn_hash hs;
  const size_t n = fb ? (size_t)fb->w * fb->h * 4 : 0;

  rvn_hash_init(&hs);
  rvn_hash_bytes(&hs, fb ? fb->px : NULL, n);
  return rvn_hash_digest(&hs);
}

/* Test pattern (RVN_SCENE_PATTERN_TEST), top-down bands:
 *   [0, h/8)      8 vertical color bars (white/yellow/cyan/green/magenta/
 *                 red/blue/dark) — column x picks bar x*8/w;
 *   [h/8, h/2)    horizontal red ramp, r = x*255/(w-1);
 *   [h/2, 3h/4)   vertical green ramp, g = y*255/(h-1);
 *   [3h/4, h)     diagonal blue ramp, b = (x+y)*255/(w+h-2).
 * An 8x2 block in the top-right corner encodes the frame counter LSB-first
 * in black/white pixels, so present-path animation stays deterministic.
 * Integer math only — bit-exact on every architecture (D-010). */
static void pattern_test(struct rvn_frame *fb, uint32_t frame)
{
  static const uint8_t bars[8][3] = {
      { 255, 255, 255 }, { 255, 255, 0 },   { 0, 255, 255 }, { 0, 255, 0 },
      { 255, 0, 255 },   { 255, 0, 0 },     { 0, 0, 255 },   { 16, 16, 16 }
  };
  const uint32_t w = fb->w, h = fb->h;
  const uint32_t b1 = h / 8, b2 = h / 2, b3 = h * 3 / 4;
  const uint32_t dx = w > 1 ? w - 1 : 1;
  const uint32_t dy = h > 1 ? h - 1 : 1;
  const uint32_t dd = w + h > 2 ? w + h - 2 : 1;

  for (uint32_t y = 0; y < h; y++) {
    uint8_t *row = fb->px + (size_t)y * w * 4;
    for (uint32_t x = 0; x < w; x++) {
      uint8_t r, g, b;
      if (y < b1) {
        const uint8_t *c = bars[x * 8u / w];
        r = c[0];
        g = c[1];
        b = c[2];
      } else if (y < b2) {
        r = (uint8_t)(x * 255u / dx);
        g = 64;
        b = 128;
      } else if (y < b3) {
        r = 32;
        g = (uint8_t)(y * 255u / dy);
        b = 192;
      } else {
        r = 240;
        g = 80;
        b = (uint8_t)((x + y) * 255u / dd);
      }
      row[x * 4u + 0] = r;
      row[x * 4u + 1] = g;
      row[x * 4u + 2] = b;
      row[x * 4u + 3] = 255;
    }
  }
  for (uint32_t k = 0; k < 8 && k < w; k++) {
    const uint8_t v = (frame >> k) & 1u ? 255 : 0;
    for (uint32_t yy = 0; yy < 2 && yy < h; yy++) {
      uint8_t *p = fb->px + ((size_t)yy * w + (w - 1 - k)) * 4;
      p[0] = v;
      p[1] = v;
      p[2] = v;
      p[3] = 255;
    }
  }
}

static int64_t floor_div_pow2(int64_t val, int shift)
{
  return shift == 0 ? val :
      (val < 0 ? -((-(val + 1)) / ((int64_t)1 << shift)) - 1 :
                 val / ((int64_t)1 << shift));
}

static int64_t mod_pos64(int64_t val, int64_t m)
{
  const int64_t rem = val % m;
  return rem < 0 ? rem + m : rem;
}

/* World zoom is validated to [0, 8] before composition. */
static int64_t world_zoom(int64_t val, int shift)
{
  return floor_div_pow2(val, shift);
}

struct world_clip {
  uint32_t x0, y0, x1, y1;
};

static struct world_clip world_clip_rect(const struct rvn_world_view *v,
                                          uint32_t w, uint32_t h)
{
  struct world_clip c = {0, 0, w, h};
  if (v->clip_x1 > v->clip_x0 && v->clip_y1 > v->clip_y0) {
    c.x0 = v->clip_x0 < w ? v->clip_x0 : w;
    c.y0 = v->clip_y0 < h ? v->clip_y0 : h;
    c.x1 = v->clip_x1 < w ? v->clip_x1 : w;
    c.y1 = v->clip_y1 < h ? v->clip_y1 : h;
  }
  return c;
}

void rvn_frame_apply_gamma_lut(struct rvn_frame *fb, uint8_t gamma_x100)
{
  static uint8_t cached_gamma, lut[256];
  if (!fb || !fb->px || !gamma_x100 || gamma_x100 == 100u)
    return;
  if (cached_gamma != gamma_x100) {
    const double exponent = gamma_x100 / 100.0;
    for (unsigned c = 0; c < 256; c++)
      lut[c] = (uint8_t)(255.0 * pow(c / 255.0, exponent) + 0.5);
    cached_gamma = gamma_x100;
  }
  for (size_t i = 0, count = (size_t)fb->w * fb->h; i < count; i++) {
    uint8_t *p = fb->px + i * 4u;
    for (unsigned c = 0; c < 3; c++)
      p[c] = lut[p[c]];
  }
}

void rvn_frame_apply_display_gamma(struct rvn_frame *fb, uint8_t gamma_x100)
{
  rvn_frame_apply_gamma_lut(fb, gamma_x100);
}

struct sprite_order {
  uint8_t layer;
  int64_t depth;
  int32_t z;
  uint32_t idx;
};

static uint8_t sprite_layer(const struct rvn_world_sprite *s)
{
  if (s->flags & RVN_SPRITE_FLAG_FLOOR)
    return 0u;
  if (s->flags & RVN_SPRITE_FLAG_SHADOW)
    return 1u;
  return 2u;
}

static struct sprite_order sprite_key(const struct rvn_world_sprite *s,
                                      uint32_t idx)
{
  return (struct sprite_order){
    sprite_layer(s), (int64_t)s->x + (int64_t)s->y, s->z, idx
  };
}

static int compare_sprite_order(const void *lhs, const void *rhs)
{
  const struct sprite_order *a = lhs, *b = rhs;

  if (a->layer != b->layer)
    return a->layer < b->layer ? -1 : 1;
  if (a->depth != b->depth)
    return a->depth < b->depth ? -1 : 1;
  if (a->z != b->z)
    return a->z < b->z ? -1 : 1;
  return (a->idx > b->idx) - (a->idx < b->idx);
}

static int valid_sprites(const struct rvn_world_sprite *sprites, uint32_t count)
{
  if (count > RVN_SCENE_MAX_WORLD_SPRITES || (count && !sprites))
    return 0;
  for (uint32_t i = 0; i < count; i++) {
    const struct rvn_world_sprite *s = &sprites[i];
    if (!s->rgba || !s->w || !s->h ||
        s->w > RVN_SCENE_MAX_SPRITE_DIM || s->h > RVN_SCENE_MAX_SPRITE_DIM ||
        (uint64_t)s->w * s->h > (uint64_t)SIZE_MAX / 4u)
      return 0;
  }
  return 1;
}

static int sprites_depth_sorted(const struct rvn_world_sprite *sprites,
                                uint32_t count)
{
  for (uint32_t i = 1; i < count; i++) {
    const uint8_t prev_layer = sprite_layer(&sprites[i - 1]);
    const uint8_t cur_layer = sprite_layer(&sprites[i]);
    if (prev_layer != cur_layer) {
      if (prev_layer > cur_layer)
        return 0;
      continue;
    }
    const int64_t prev_depth =
        (int64_t)sprites[i - 1].x + (int64_t)sprites[i - 1].y;
    const int64_t cur_depth = (int64_t)sprites[i].x + (int64_t)sprites[i].y;
    if (prev_depth > cur_depth ||
        (prev_depth == cur_depth && sprites[i - 1].z > sprites[i].z))
      return 0;
  }
  return 1;
}

static struct sprite_order *sort_sprite_order(
    const struct rvn_world_sprite *sprites, uint32_t count)
{
  struct sprite_order *order = malloc(count * sizeof *order);
  if (!order)
    return NULL;
  for (uint32_t i = 0; i < count; i++)
    order[i] = sprite_key(&sprites[i], i);
  qsort(order, count, sizeof *order, compare_sprite_order);
  return order;
}

int rvn_world_sprites_prepare(struct rvn_world_sprite *sprites,
                              uint32_t sprite_count)
{
  if (!valid_sprites(sprites, sprite_count))
    return -1;
  if (sprites_depth_sorted(sprites, sprite_count))
    return 0;

  struct sprite_order *order = sort_sprite_order(sprites, sprite_count);
  if (!order)
    return -1;
  struct rvn_world_sprite *sorted = malloc(sprite_count * sizeof *sorted);
  if (!sorted) {
    free(order);
    return -1;
  }
  for (uint32_t i = 0; i < sprite_count; i++)
    sorted[i] = sprites[order[i].idx];
  memcpy(sprites, sorted, sprite_count * sizeof *sprites);
  free(sorted);
  free(order);
  return 0;
}

struct sector_order {
  struct rvn_world_sector_box box;
  uint32_t idx;
};

static int compare_sector_order(const void *lhs, const void *rhs)
{
  const struct sector_order *a = lhs, *b = rhs;

  if (a->box.sx != b->box.sx)
    return a->box.sx < b->box.sx ? -1 : 1;
  if (a->box.sy != b->box.sy)
    return a->box.sy < b->box.sy ? -1 : 1;
  if (a->idx < b->idx)
    return -1;
  return a->idx > b->idx ? 1 : 0;
}

struct marker_order {
  int64_t depth;
  int32_t z;
  uint32_t idx;
};

static int compare_marker_order(const void *lhs, const void *rhs)
{
  const struct marker_order *a = lhs, *b = rhs;

  if (a->depth != b->depth)
    return a->depth < b->depth ? -1 : 1;
  if (a->z != b->z)
    return a->z < b->z ? -1 : 1;
  return (a->idx > b->idx) - (a->idx < b->idx);
}

static int sectors_sorted_unique(const struct rvn_world_sector_box *s,
                                 uint32_t count)
{
  for (uint32_t i = 1; i < count; i++) {
    if (s[i - 1].sx > s[i].sx ||
        (s[i - 1].sx == s[i].sx && s[i - 1].sy >= s[i].sy))
      return 0;
  }
  return 1;
}

static int markers_depth_sorted(const struct rvn_world_marker *m,
                                uint32_t count)
{
  for (uint32_t i = 1; i < count; i++) {
    const int64_t prev = (int64_t)m[i - 1].x + (int64_t)m[i - 1].y;
    const int64_t cur = (int64_t)m[i].x + (int64_t)m[i].y;
    if (prev > cur || (prev == cur && m[i - 1].z > m[i].z))
      return 0;
  }
  return 1;
}

static uint32_t sort_sector_order(struct sector_order *order,
                                  const struct rvn_world_sector_box *sectors,
                                  uint32_t count)
{
  for (uint32_t i = 0; i < count; i++)
    order[i] = (struct sector_order){ sectors[i], i };
  qsort(order, count, sizeof *order, compare_sector_order);

  uint32_t unique = 0;
  for (uint32_t i = 0; i < count; i++) {
    const struct rvn_world_sector_box *box = &order[i].box;
    if (i + 1 < count &&
        box->sx == order[i + 1].box.sx && box->sy == order[i + 1].box.sy)
      continue;
    order[unique++] = order[i];
  }
  return unique;
}

static void sort_marker_order(struct marker_order *order,
                              const struct rvn_world_marker *markers,
                              uint32_t count)
{
  for (uint32_t i = 0; i < count; i++) {
    const struct rvn_world_marker *m = &markers[i];
    order[i] = (struct marker_order){ (int64_t)m->x + (int64_t)m->y, m->z, i };
  }
  qsort(order, count, sizeof *order, compare_marker_order);
}

int rvn_world_view_prepare(struct rvn_world_sector_box *sectors,
                           uint32_t *sector_count,
                           struct rvn_world_marker *markers,
                           uint32_t marker_count)
{
  if ((sectors && !sector_count) ||
      (sector_count && *sector_count > 0 && !sectors) ||
      (sector_count && *sector_count > RVN_SCENE_MAX_WORLD_SECTORS) ||
      (marker_count > 0 && !markers) ||
      marker_count > RVN_SCENE_MAX_WORLD_MARKERS)
    return -1;

  struct sector_order *sec_order = NULL;
  struct marker_order *mark_order = NULL;
  struct rvn_world_marker *mark_tmp = NULL;

  if (sector_count && !sectors_sorted_unique(sectors, *sector_count)) {
    sec_order = malloc(*sector_count * sizeof *sec_order);
    if (!sec_order)
      goto fail;
  }
  if (!markers_depth_sorted(markers, marker_count)) {
    mark_order = malloc(marker_count * sizeof *mark_order);
    mark_tmp = malloc(marker_count * sizeof *mark_tmp);
    if (!mark_order || !mark_tmp)
      goto fail;
  }

  if (sec_order) {
    const uint32_t unique = sort_sector_order(sec_order, sectors, *sector_count);
    for (uint32_t i = 0; i < unique; i++)
      sectors[i] = sec_order[i].box;
    *sector_count = unique;
    free(sec_order);
  }
  if (mark_order) {
    sort_marker_order(mark_order, markers, marker_count);
    for (uint32_t i = 0; i < marker_count; i++)
      mark_tmp[i] = markers[mark_order[i].idx];
    memcpy(markers, mark_tmp, marker_count * sizeof *markers);
    free(mark_tmp);
    free(mark_order);
  }
  return 0;

fail:
  free(mark_tmp);
  free(mark_order);
  free(sec_order);
  return -1;
}

static void draw_sector_box(struct rvn_frame *fb, const struct rvn_world_view *v,
                            int32_t sx, int32_t sy, uint8_t is_opaque)
{
  static const uint8_t sector_colors[2][2][3] = {
    { { 34, 48, 64 }, { 66, 92, 120 } },
    { { 58, 44, 68 }, { 104, 82, 122 } }
  };
  const uint32_t w = fb->w, h = fb->h;
  const int64_t cx = w / 2u, cy = h / 2u;
  const int shift = v->zoom_shift;
  const int64_t scale = (int64_t)1 << shift;
  const int64_t x0 = (int64_t)sx * 1024 - v->cam_x, x1 = x0 + 1024;
  const int64_t y0 = (int64_t)sy * 1024 - v->cam_y, y1 = y0 + 1024;
  int64_t px_min = cx + world_zoom(x0 - y1, shift) - 2;
  int64_t px_max = cx + world_zoom(x1 - y0, shift) + 2;
  int64_t py_min = cy + world_zoom(floor_div_pow2(x0 + y0, 1), shift) - 2;
  int64_t py_max = cy + world_zoom(floor_div_pow2(x1 + y1, 1), shift) + 2;
  const int64_t wx_min = 2 * x0, wx_max = 2 * x1;
  const int64_t wy_min = 2 * y0, wy_max = 2 * y1;

  const struct world_clip clip = world_clip_rect(v, w, h);
  if (px_min < clip.x0)
    px_min = clip.x0;
  if (px_max >= clip.x1)
    px_max = (int64_t)clip.x1 - 1;
  if (py_min < clip.y0)
    py_min = clip.y0;
  if (py_max >= clip.y1)
    py_max = (int64_t)clip.y1 - 1;
  if (px_min > px_max || py_min > py_max)
    return;

  for (int64_t py = py_min; py <= py_max; py++) {
    const int64_t iso_y = (py - cy) * scale;
    for (int64_t px = px_min; px <= px_max; px++) {
      const int64_t iso_x = (px - cx) * scale;
      const int64_t wx2 = 2 * iso_y + iso_x;
      const int64_t wy2 = 2 * iso_y - iso_x;
      if (wx2 >= wx_min && wx2 <= wx_max && wy2 >= wy_min && wy2 <= wy_max) {
        const int border = wx2 - wx_min < 2 * scale ||
                           wx_max - wx2 < 2 * scale ||
                           wy2 - wy_min < 2 * scale ||
                           wy_max - wy2 < 2 * scale;
        const uint8_t *color = sector_colors[is_opaque != 0][border];
        uint8_t *p = fb->px + ((size_t)py * w + (size_t)px) * 4;
        p[0] = color[0];
        p[1] = color[1];
        p[2] = color[2];
        p[3] = 255;
      }
    }
  }
}

static void project_world_xy(uint32_t vw, uint32_t vh,
                             const struct rvn_world_view *v,
                             int32_t x, int32_t y, int32_t z,
                             int64_t *sx, int64_t *sy)
{
  const int64_t dx = (int64_t)x - v->cam_x;
  const int64_t dy = (int64_t)y - v->cam_y;
  const int64_t dz = (int64_t)z - (int64_t)v->cam_z;
  *sx = vw / 2u + world_zoom(dx - dy, v->zoom_shift);
  *sy = vh / 2u + world_zoom(floor_div_pow2(dx + dy, 1) - dz, v->zoom_shift);
}

static void project_world(const struct rvn_frame *fb,
                          const struct rvn_world_view *v,
                          int32_t x, int32_t y, int32_t z,
                          int64_t *sx, int64_t *sy)
{
  project_world_xy(fb->w, fb->h, v, x, y, z, sx, sy);
}

int rvn_world_sprite_overlaps_view(const struct rvn_world_view *v,
                                   uint32_t vw, uint32_t vh,
                                   int32_t x, int32_t y, int32_t z,
                                   uint32_t w, uint32_t h,
                                   int32_t regx, int32_t regy)
{
  if (!v || vw == 0 || vh == 0 || vw > RVN_SCENE_MAX_DIM ||
      vh > RVN_SCENE_MAX_DIM || v->zoom_shift < 0 || v->zoom_shift > 8 ||
      w == 0 || h == 0 || w > RVN_SCENE_MAX_SPRITE_DIM ||
      h > RVN_SCENE_MAX_SPRITE_DIM)
    return 0;

  int64_t sx, sy;
  project_world_xy(vw, vh, v, x, y, z, &sx, &sy);
  const int shift = v->zoom_shift;
  const int64_t dst_x0 = sx - world_zoom(regx, shift);
  const int64_t dst_y0 = sy - world_zoom(regy, shift);
  const int64_t dst_w = ((int64_t)(w - 1u) >> shift) + 1;
  const int64_t dst_h = ((int64_t)(h - 1u) >> shift) + 1;
  const struct world_clip clip = world_clip_rect(v, vw, vh);
  return clip.x0 < clip.x1 && clip.y0 < clip.y1 &&
         dst_x0 + dst_w > clip.x0 && dst_y0 + dst_h > clip.y0 &&
         dst_x0 < clip.x1 && dst_y0 < clip.y1;
}

int rvn_world_marker_overlaps_view(const struct rvn_world_view *v,
                                   uint32_t vw, uint32_t vh,
                                   int32_t x, int32_t y, int32_t z)
{
  if (!v || vw == 0 || vh == 0 || vw > RVN_SCENE_MAX_DIM ||
      vh > RVN_SCENE_MAX_DIM || v->zoom_shift < 0 || v->zoom_shift > 8)
    return 0;

  int64_t sx, sy;
  project_world_xy(vw, vh, v, x, y, z, &sx, &sy);
  const struct world_clip clip = world_clip_rect(v, vw, vh);
  return clip.x0 < clip.x1 && clip.y0 < clip.y1 &&
         sx + 1 >= clip.x0 && sx - 1 < clip.x1 &&
         sy + 1 >= clip.y0 && sy - 1 < clip.y1;
}

static void draw_sprite(struct rvn_frame *fb, const struct rvn_world_view *v,
                        const struct rvn_world_sprite *s)
{
  const int shift = v->zoom_shift;
  int64_t sx, sy;
  project_world(fb, v, s->x, s->y, s->z, &sx, &sy);
  const int64_t dst_x0 = sx - world_zoom(s->regx, shift);
  const int64_t dst_y0 = sy - world_zoom(s->regy, shift);
  const int64_t dst_w = ((int64_t)(s->w - 1u) >> shift) + 1;
  const int64_t dst_h = ((int64_t)(s->h - 1u) >> shift) + 1;
  const struct world_clip clip = world_clip_rect(v, fb->w, fb->h);
  const int64_t x0 = dst_x0 < clip.x0 ? clip.x0 : dst_x0;
  const int64_t y0 = dst_y0 < clip.y0 ? clip.y0 : dst_y0;
  int64_t x1 = dst_x0 + dst_w;
  int64_t y1 = dst_y0 + dst_h;
  if (x1 > clip.x1)
    x1 = clip.x1;
  if (y1 > clip.y1)
    y1 = clip.y1;
  if (x0 >= x1 || y0 >= y1)
    return;

  const uint8_t tint[3] = { s->tint_r, s->tint_g, s->tint_b };
  for (int64_t py = y0; py < y1; py++) {
    const size_t src_y = (size_t)((py - dst_y0) << shift);
    for (int64_t px = x0; px < x1; px++) {
      const size_t src_x = (size_t)((px - dst_x0) << shift);
      const uint8_t *src = s->rgba + (src_y * s->w + src_x) * 4u;
      const unsigned a = src[3];
      if (!a)
        continue;
      uint8_t *dst = fb->px + ((size_t)py * fb->w + (size_t)px) * 4u;
      if (s->flags & RVN_SPRITE_FLAG_SHADOW) {
        for (unsigned c = 0; c < 3; c++)
          dst[c] = (uint8_t)((dst[c] * (255u - (a >> 1)) + 127u) / 255u);
        dst[3] = 255u;
        continue;
      }
      if (!(s->flags & (RVN_SPRITE_FLAG_TINT | RVN_SPRITE_FLAG_ADDITIVE)) &&
          a == 255u) {
        memcpy(dst, src, 4);
        continue;
      }
      for (unsigned c = 0; c < 3; c++) {
        const uint8_t sc = (s->flags & RVN_SPRITE_FLAG_TINT) ?
            (uint8_t)((src[c] * tint[c] + 127u) / 255u) : src[c];
        if (s->flags & RVN_SPRITE_FLAG_ADDITIVE) {
          const uint32_t value = dst[c] + (sc * a + 127u) / 255u;
          dst[c] = (uint8_t)(value > 255u ? 255u : value);
        } else {
          dst[c] = (uint8_t)((sc * a + dst[c] * (255u - a) + 127u) / 255u);
        }
      }
      dst[3] = 255u;
    }
  }
}

static void draw_marker(struct rvn_frame *fb, const struct rvn_world_view *v,
                        const struct rvn_world_marker *m)
{
  static const uint8_t palette[6][3] = {
    { 112, 128, 144 }, { 255, 191, 0 }, { 220, 20, 60 },
    { 0, 255, 255 }, { 255, 215, 0 }, { 156, 175, 136 }
  };
  const uint32_t w = fb->w, h = fb->h;
  int64_t sx, sy;
  const struct world_clip clip = world_clip_rect(v, w, h);
  project_world(fb, v, m->x, m->y, m->z, &sx, &sy);
  const uint8_t *color;

  switch (m->class_id) {
  case 0x09: color = palette[0]; break; /* slate */
  case 0x19: color = palette[1]; break; /* amber */
  case 0x0f: color = palette[2]; break; /* crimson */
  case 0x0c: color = palette[3]; break; /* cyan */
  case 0x05: color = palette[4]; break; /* gold */
  default:   color = palette[5]; break; /* sage */
  }
  for (int64_t y = sy - 1; y <= sy + 1; y++) {
    if (y < clip.y0 || y >= clip.y1)
      continue;
    for (int64_t x = sx - 1; x <= sx + 1; x++) {
      if (x < clip.x0 || x >= clip.x1)
        continue;
      uint8_t *p = fb->px + ((size_t)y * w + (size_t)x) * 4;
      p[0] = color[0];
      p[1] = color[1];
      p[2] = color[2];
      p[3] = 255;
    }
  }
}

static void apply_world_lighting(struct rvn_frame *fb,
                                 const struct rvn_world_view *v)
{
  if (!v->ambient_enable && v->light_count == 0)
    return;

  struct projected_light {
    int64_t x, y, radius, radius_sq;
    uint8_t rgb[3], intensity;
  } lights[RVN_SCENE_MAX_WORLD_LIGHTS];
  uint32_t count = 0;
  for (uint32_t i = 0; i < v->light_count; i++) {
    const struct rvn_world_light *light = &v->lights[i];
    if (!light->radius || !light->intensity)
      continue;
    int64_t lx, ly;
    project_world(fb, v, light->x, light->y, light->z, &lx, &ly);
    int64_t lr = world_zoom((int64_t)light->radius, v->zoom_shift);
    if (lr < 1)
      lr = 1;
    if (lr > 4096)
      lr = 4096;
    lights[count++] = (struct projected_light){
      lx, ly, lr, lr * lr, { light->r, light->g, light->b }, light->intensity
    };
  }

  const uint32_t ambient[3] = {
    v->ambient_enable ? v->ambient_r : 255u,
    v->ambient_enable ? v->ambient_g : 255u,
    v->ambient_enable ? v->ambient_b : 255u
  };
  const struct world_clip clip = world_clip_rect(v, fb->w, fb->h);
  for (uint32_t y = clip.y0; y < clip.y1; y++) {
    uint8_t *px = fb->px + ((size_t)y * fb->w + clip.x0) * 4u;
    for (uint32_t x = clip.x0; x < clip.x1; x++, px += 4) {
      uint32_t acc[3] = { ambient[0], ambient[1], ambient[2] };
      for (uint32_t i = 0; i < count; i++) {
        const struct projected_light *light = &lights[i];
        const int64_t dx = (int64_t)x - light->x;
        const int64_t dy = (int64_t)y - light->y;
        const int64_t lr = light->radius;
        if (dx <= -lr || dx >= lr || dy <= -lr || dy >= lr)
          continue;
        const int64_t d2 = dx * dx + dy * dy;
        if (d2 >= light->radius_sq)
          continue;
        const uint32_t fall = (uint32_t)(((light->radius_sq - d2) *
                                         light->intensity) / light->radius_sq);
        for (unsigned c = 0; c < 3; c++)
          acc[c] += (light->rgb[c] * fall + 127u) / 255u;
      }
      for (unsigned c = 0; c < 3; c++) {
        const uint32_t value = (px[c] * acc[c] + 127u) / 255u;
        px[c] = (uint8_t)(value > 255u ? 255u : value);
      }
    }
  }
}

static void apply_world_fade(struct rvn_frame *fb, const struct rvn_world_view *v)
{
  const unsigned a = v->fade_alpha;
  if (!a)
    return;

  const uint8_t fade[3] = { v->fade_r, v->fade_g, v->fade_b };
  uint8_t *px = fb->px;
  for (size_t i = 0, count = (size_t)fb->w * fb->h; i < count; i++, px += 4)
    for (unsigned c = 0; c < 3; c++)
      px[c] = (uint8_t)((px[c] * (255u - a) + fade[c] * a + 127u) / 255u);
}

static float z_anchor(const struct rvn_world_sprite *sp,
                      const struct rvn_world_view *v, float bias)
{
  return bias - 0.8660254f *
      (float)((int64_t)sp->x - v->cam_x + (int64_t)sp->y - v->cam_y) -
      0.5773503f * (float)((int64_t)sp->z - v->cam_z);
}

enum world_3d_pass {
  WORLD_3D_OPAQUE, WORLD_3D_SHADOW, WORLD_3D_ADDITIVE, WORLD_3D_ALPHA
};

static void draw_sprite_3d(struct rvn_frame *fb,
                            const struct rvn_world_view *v,
                            const struct rvn_world_sprite *sp,
                            float *zbuf_px, int8_t *norm_px,
                            uint8_t *lit_mask, float za,
                            enum world_3d_pass pass)
{
  const int shift = v->zoom_shift;
  int64_t sx, sy;
  project_world(fb, v, sp->x, sp->y, sp->z, &sx, &sy);
  if (pass == WORLD_3D_SHADOW) {
    sx += 4 >> shift;
    sy += 2 >> shift;
  }
  const int64_t dst_x0 = sx - world_zoom(sp->regx, shift);
  const int64_t dst_y0 = sy - world_zoom(sp->regy, shift);
  const int64_t dst_w = ((int64_t)(sp->w - 1u) >> shift) + 1;
  const int64_t dst_h = ((int64_t)(sp->h - 1u) >> shift) + 1;
  const struct world_clip clip = world_clip_rect(v, fb->w, fb->h);
  const int64_t x0 = dst_x0 < clip.x0 ? clip.x0 : dst_x0;
  const int64_t y0 = dst_y0 < clip.y0 ? clip.y0 : dst_y0;
  const int64_t x1 = dst_x0 + dst_w > clip.x1 ? clip.x1 : dst_x0 + dst_w;
  const int64_t y1 = dst_y0 + dst_h > clip.y1 ? clip.y1 : dst_y0 + dst_h;
  const uint8_t tint[3] = { sp->tint_r, sp->tint_g, sp->tint_b };

  for (int64_t py = y0; py < y1; py++) {
    const size_t src_y = (size_t)((py - dst_y0) << shift);
    for (int64_t px = x0; px < x1; px++) {
      const size_t src_x = (size_t)((px - dst_x0) << shift);
      const size_t p = src_y * sp->w + src_x;
      const uint8_t *src = sp->rgba + p * 4u;
      const unsigned a = src[3];
      if (a == 0)
        continue;
      const size_t idx = (size_t)py * fb->w + (size_t)px;
      uint8_t *dst = fb->px + idx * 4u;
      if (pass == WORLD_3D_SHADOW) {
        if (lit_mask[idx] == 1u && zbuf_px[idx] < 1e20f &&
            fabsf(zbuf_px[idx] - za) <= 32.0f) {
          const float factor = 1.0f - 0.52f * (float)a / 255.0f;
          for (unsigned c = 0; c < 3; c++)
            dst[c] = (uint8_t)((float)dst[c] * factor);
        }
        continue;
      }

      float z_sc = za - 2.0f;
      if (pass == WORLD_3D_ADDITIVE || pass == WORLD_3D_ALPHA) {
        if (sp->flags & RVN_SPRITE_FLAG_NO_ZTEST) {
          z_sc = -1e20f;
        } else if (sp->actor_depth) {
          if (sp->actor_depth[p] >= 1e20f)
            continue;
          if (sp->actor_depth[p] <= -9e5f)
            z_sc = -1e20f;
          else
            z_sc = za + sp->actor_depth[p] - 6.0f;
        } else {
          z_sc = za - 12.0f;
        }
      } else if (sp->zbuf) {
        const uint16_t zp = sp->zbuf[p];
        if (zp == 0x7f7fu || zp >= 0xfe00u)
          continue;
        z_sc = za + (float)((int32_t)zp - sp->regz);
      } else if (sp->actor_depth) {
        if (sp->actor_depth[p] >= 1e20f)
          continue;
        z_sc = za + sp->actor_depth[p] - (pass == WORLD_3D_OPAQUE ? 4.5f : 0.0f);
      }
      if (!(sp->flags & RVN_SPRITE_FLAG_NO_ZTEST) && !(z_sc <= zbuf_px[idx]))
        continue;

      if (pass == WORLD_3D_OPAQUE && a == 255u &&
          !(sp->flags & RVN_SPRITE_FLAG_TINT)) {
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        dst[3] = 255u;
      } else {
        for (unsigned c = 0; c < 3; c++) {
          const uint8_t sc = (sp->flags & RVN_SPRITE_FLAG_TINT) ?
              (uint8_t)((src[c] * tint[c] + 127u) / 255u) : src[c];
          if (pass == WORLD_3D_ADDITIVE) {
            const unsigned value = dst[c] + (sc * a + 127u) / 255u;
            dst[c] = (uint8_t)(value > 255u ? 255u : value);
          } else {
            dst[c] = (uint8_t)((sc * a + dst[c] * (255u - a) + 127u) / 255u);
          }
        }
        dst[3] = 255u;
      }
      if (pass == WORLD_3D_OPAQUE &&
          (a >= 128u || (!sp->zbuf && sp->actor_depth))) {
        zbuf_px[idx] = z_sc;
        memset(norm_px + idx * 3u, 0, 3u);
        if (!sp->zbuf && sp->actor_depth && sp->actor_normals)
          memcpy(norm_px + idx * 3u, sp->actor_normals + p * 3u, 3u);
        lit_mask[idx] = (sp->flags & RVN_SPRITE_FLAG_ACTOR3D) ? 2u : 1u;
      }
    }
  }
}

static float world_z_gradient(const float *zbuf_px, size_t idx, size_t step,
                               int have_prev, int have_next, float scale,
                               float fallback)
{
  const float z = zbuf_px[idx];
  const int prev = have_prev && fabsf(zbuf_px[idx - step] - z) <= 10.0f;
  const int next = have_next && fabsf(zbuf_px[idx + step] - z) <= 10.0f;
  if (prev && next)
    return (zbuf_px[idx + step] - zbuf_px[idx - step]) / (2.0f * scale);
  if (next)
    return (zbuf_px[idx + step] - z) / scale;
  if (prev)
    return (z - zbuf_px[idx - step]) / scale;
  return fallback;
}

static float world_z_gradient_smooth(const float *zbuf_px, uint32_t w, uint32_t h,
                                     uint32_t px, uint32_t py,
                                     struct world_clip clip, int horizontal,
                                     float scale, float fallback)
{
  const size_t idx = (size_t)py * w + px;
  const float z = zbuf_px[idx];
  float num = 0.0f, den = 0.0f;
  (void)h;
  for (uint32_t k = 1; k <= 3; k++) {
    const size_t step = horizontal ? (size_t)k : (size_t)k * w;
    const float thresh = 10.0f * (float)k;
    const uint32_t pos = horizontal ? px : py;
    const uint32_t lo = horizontal ? clip.x0 : clip.y0;
    const uint32_t hi = horizontal ? clip.x1 : clip.y1;
    const int prev = pos - lo >= k && fabsf(zbuf_px[idx - step] - z) <= thresh;
    const int next = hi - pos > k && fabsf(zbuf_px[idx + step] - z) <= thresh;
    if (prev && next) {
      num += (zbuf_px[idx + step] - zbuf_px[idx - step]) * (float)k;
      den += 2.0f * (float)(k * k);
    } else if (next) {
      num += (zbuf_px[idx + step] - z) * (float)k;
      den += (float)(k * k);
    } else if (prev) {
      num += (z - zbuf_px[idx - step]) * (float)k;
      den += (float)(k * k);
    }
  }
  return den > 0.0f ? num / (den * scale) : fallback;
}

struct active_light {
  float x, y, z, radius_f, inv_r, radius_sq, rgb[3], int_scale;
};

static void eval_pixel_lighting_gain(uint32_t px, uint32_t py,
                                     uint32_t w, uint32_t h,
                                     float scale, float bias,
                                     const struct rvn_world_view *v,
                                     const float *zbuf_px, const int8_t *norm_px,
                                     struct world_clip clip, const float sun[3],
                                     const struct active_light *lights,
                                     const uint8_t *tlights, uint32_t lcount,
                                     int is_actor3d, float out_gain[3])
{
  const size_t idx = (size_t)py * w + px;
  const float dx_s = ((float)px - (float)(w / 2u)) * scale;
  const float dy_s = ((float)py - (float)(h / 2u)) * scale;
  const float dz_c = zbuf_px[idx] - bias;
  const float u = 0.5f * dy_s - 0.8660254f * dz_c;
  const float wx = (float)v->cam_x + 0.5f * (u + dx_s);
  const float wy = (float)v->cam_y + 0.5f * (u - dx_s);
  const float wz = (float)v->cam_z + 0.5f * u - dy_s;
  const int8_t *normal = norm_px + idx * 3u;
  const int tiled = v->gain_cap_x100 > 0;
  float nx, ny, nz;
  if (normal[0] || normal[1] || normal[2]) {
    nx = (float)normal[0];
    ny = (float)normal[1];
    nz = (float)normal[2];
  } else {
    const float gx = tiled ? world_z_gradient_smooth(zbuf_px, w, h, px, py,
        clip, 1, scale, 0.0f) : world_z_gradient(zbuf_px, idx, 1u,
        px > clip.x0, px + 1u < clip.x1, scale, 0.0f);
    const float gy = tiled ? world_z_gradient_smooth(zbuf_px, w, h, px, py,
        clip, 0, scale, -1.7320508f) : world_z_gradient(zbuf_px, idx, w,
        py > clip.y0, py + 1u < clip.y1, scale, -1.7320508f);
    const float tx[3] = {
      0.5f * (1.0f - 0.8660254f * gx),
      0.5f * (-1.0f - 0.8660254f * gx), -0.4330127f * gx
    };
    const float ty[3] = {
      0.5f * (0.5f - 0.8660254f * gy),
      0.5f * (0.5f - 0.8660254f * gy), -0.75f - 0.4330127f * gy
    };
    nx = tx[1] * ty[2] - tx[2] * ty[1];
    ny = tx[2] * ty[0] - tx[0] * ty[2];
    nz = tx[0] * ty[1] - tx[1] * ty[0];
    if (nx * 0.6124f + ny * 0.6124f + nz * 0.5f < 0.0f) {
      nx = -nx;
      ny = -ny;
      nz = -nz;
    }
  }
  const float nlen = sqrtf(nx * nx + ny * ny + nz * nz);
  if (nlen > 0.0f) {
    nx /= nlen;
    ny /= nlen;
    nz /= nlen;
  }
  const float dfloor = v->diffuse_floor_pct > 0 ? v->diffuse_floor_pct / 100.0f : 0.22f;
  const float drange = 1.0f - dfloor;
  const float sun_scale = v->sun_gain_x100 > 0 ? (float)v->sun_gain_x100 / 100.0f : 1.0f;
  float acc[3];
  if (is_actor3d) {
    const float ar = v->ambient_r / 255.0f;
    const float ag = v->ambient_g / 255.0f;
    const float ab = v->ambient_b / 255.0f;
    const float amb_lum = 0.299f * ar + 0.587f * ag + 0.114f * ab;
    const float base_lum = fmaxf(amb_lum, 0.10f);
    acc[0] = fmaxf(0.11f, 0.72f * base_lum + 0.28f * ar);
    acc[1] = fmaxf(0.11f, 0.72f * base_lum + 0.28f * ag);
    acc[2] = fmaxf(0.11f, 0.72f * base_lum + 0.28f * ab);
    /* Direct3D directional character key light preserves 3D fold shading and ivory albedo. */
    const float kdot = fmaxf(0.0f, nx * -0.38f + ny * -0.42f + nz * 0.824f);
    const float key_gain = (v->sun_enable ? 0.62f : 0.44f) * (0.14f + 0.86f * kdot);
    acc[0] += key_gain * 1.00f;
    acc[1] += key_gain * 0.96f;
    acc[2] += key_gain * 0.90f;
  } else {
    acc[0] = v->ambient_r / 255.0f;
    acc[1] = v->ambient_g / 255.0f;
    acc[2] = v->ambient_b / 255.0f;
    if (v->sun_enable) {
      const float diff = dfloor + drange * fmaxf(0.0f,
          nx * v->sun_dx + ny * v->sun_dy + nz * v->sun_dz);
      for (unsigned c = 0; c < 3; c++)
        acc[c] += sun[c] * sun_scale * diff;
    }
  }
  for (uint32_t i = 0; i < lcount; i++) {
    const struct active_light *light = &lights[tlights ? tlights[i] : i];
    const float lx = light->x - wx;
    const float ly = light->y - wy;
    const float lz = light->z - wz;
    const float lr = light->radius_f;
    if (fabsf(lx) >= lr || fabsf(ly) >= lr || fabsf(lz) >= lr)
      continue;
    const float d2 = lx * lx + ly * ly + lz * lz;
    if (d2 >= light->radius_sq)
      continue;
    const float dist = sqrtf(d2);
    const float t = 1.0f - dist * light->inv_r;
    const float atten = is_actor3d ? t * (0.35f + 0.65f * t) :
        tiled ? t * t * (1.75f - 0.75f * t) : t * t * (0.20f + 0.80f * t);
    const float dot = dist > 0.0f ? (nx * lx + ny * ly + nz * lz) / dist : 0.0f;
    if (is_actor3d) {
      const float diff = 0.20f + 0.80f * fmaxf(0.0f, dot);
      const float gain = light->int_scale * atten * diff * 1.15f;
      const float llum = 0.299f * light->rgb[0] + 0.587f * light->rgb[1] + 0.114f * light->rgb[2];
      for (unsigned c = 0; c < 3; c++)
        acc[c] += (0.45f * light->rgb[c] + 0.55f * llum) * gain;
    } else {
      const float diff = dfloor + drange * fmaxf(0.0f, dot);
      const float gain = light->int_scale * atten * diff * (tiled ? 1.95f : 1.72f);
      for (unsigned c = 0; c < 3; c++)
        acc[c] += light->rgb[c] * gain;
    }
  }
  const float gcap = (float)v->gain_cap_x100 / 100.0f;
  for (unsigned c = 0; c < 3; c++) {
    float gain = acc[c];
    if (is_actor3d) {
      if (gain > 0.88f)
        gain = fminf(1.12f, 0.88f + (gain - 0.88f) * 0.42f);
    } else if (tiled) {
      if (gain > 1.40f)
        gain = fminf(gcap, 1.40f + (gain - 1.40f) * 0.55f);
    } else if (gain > 1.0f) {
      gain = fminf(1.28f, 1.0f + (gain - 1.0f) * 0.28f);
    }
    out_gain[c] = gain;
  }
}

static void eval_pixel_lighting_256(uint32_t px, uint32_t py,
                                    uint32_t w, uint32_t h,
                                    float scale, float bias,
                                    const struct rvn_world_view *v,
                                    const float *zbuf_px, const int8_t *norm_px,
                                    struct world_clip clip, const float sun[3],
                                    const struct active_light *lights,
                                    const uint8_t *tlights, uint32_t tcount,
                                    int is_actor3d, uint32_t out_g256[3])
{
  float gain[3];
  eval_pixel_lighting_gain(px, py, w, h, scale, bias, v, zbuf_px, norm_px,
                           clip, sun, lights, tlights, tcount, is_actor3d, gain);
  for (unsigned c = 0; c < 3; c++)
    out_g256[c] = (uint32_t)fminf(1024.0f, fmaxf(0.0f, gain[c] * 256.0f + 0.5f));
}

static void apply_world_lighting_3d(struct rvn_frame *fb,
                                     const struct rvn_world_view *v,
                                     const float *zbuf_px,
                                     const int8_t *norm_px,
                                     const uint8_t *lit_mask,
                                     float bias, float scale)
{
  const uint32_t w = fb->w, h = fb->h;
  const float sun[3] = {
    v->sun_r / 255.0f, v->sun_g / 255.0f, v->sun_b / 255.0f
  };
  struct active_light lights[RVN_SCENE_MAX_WORLD_LIGHTS];
  struct light_bounds {
    int64_t bx0, by0, bx1, by1;
  } bounds[RVN_SCENE_MAX_WORLD_LIGHTS];
  uint32_t light_count = 0;
  for (uint32_t i = 0; i < v->light_count; i++) {
    const struct rvn_world_light *light = &v->lights[i];
    if (!light->radius || !light->intensity)
      continue;
    const float radius = (float)light->radius;
    lights[light_count++] = (struct active_light){
      (float)light->x, (float)light->y, (float)light->z,
      radius, 1.0f / radius, radius * radius,
      {light->r / 255.0f, light->g / 255.0f, light->b / 255.0f},
      light->intensity / 255.0f
    };
    if (v->gain_cap_x100 > 0) {
      /* Use the source coordinates to retain integer projection precision. */
      int64_t lsx, lsy;
      project_world_xy(w, h, v, light->x, light->y, light->z, &lsx, &lsy);
      const int64_t rx = (int64_t)(1.45f * radius / scale) + 4;
      const int64_t ry = (int64_t)(1.28f * radius / scale) + 4;
      bounds[light_count - 1u] = (struct light_bounds){
        lsx - rx, lsy - ry, lsx + rx, lsy + ry
      };
    }
  }
  const struct world_clip clip = world_clip_rect(v, w, h);
  if (v->gain_cap_x100 > 0) {
    for (uint32_t ty = clip.y0; ty < clip.y1; ty += 32u) {
      const uint32_t ty1 = clip.y1 - ty < 32u ? clip.y1 : ty + 32u;
      for (uint32_t tx = clip.x0; tx < clip.x1; tx += 32u) {
        const uint32_t tx1 = clip.x1 - tx < 32u ? clip.x1 : tx + 32u;
        uint8_t tlights[RVN_SCENE_MAX_WORLD_LIGHTS];
        uint32_t tcount = 0;
        for (uint32_t i = 0; i < light_count; i++) {
          if (bounds[i].bx1 >= (int64_t)tx && bounds[i].bx0 < (int64_t)tx1 &&
              bounds[i].by1 >= (int64_t)ty && bounds[i].by0 < (int64_t)ty1)
            tlights[tcount++] = (uint8_t)i;
        }
        for (uint32_t py = ty; py < ty1; py++) {
          for (uint32_t px = tx; px < tx1; px++) {
            const size_t idx = (size_t)py * w + px;
            const uint8_t lm = lit_mask[idx];
            if ((lm != 1u && lm != 2u) || !(zbuf_px[idx] < 1e20f))
              continue;
            uint32_t gain[3];
            eval_pixel_lighting_256(px, py, w, h, scale, bias,
                v, zbuf_px, norm_px, clip, sun, lights, tlights, tcount,
                lm == 2u, gain);
            uint8_t *dst = fb->px + idx * 4u;
            for (unsigned c = 0; c < 3; c++) {
              const uint32_t value = (dst[c] * gain[c] + 128u) >> 8;
              dst[c] = (uint8_t)(value > 255u ? 255u : value);
            }
          }
        }
      }
    }
    return;
  }
  for (uint32_t py = clip.y0; py < clip.y1; py++) {
    for (uint32_t px = clip.x0; px < clip.x1; px++) {
      const size_t idx = (size_t)py * w + px;
      const uint8_t lm = lit_mask[idx];
      if ((lm != 1u && lm != 2u) || !(zbuf_px[idx] < 1e20f))
        continue;
      float gain[3];
      eval_pixel_lighting_gain(px, py, w, h, scale, bias, v, zbuf_px, norm_px,
                               clip, sun, lights, NULL, light_count, lm == 2u, gain);
      uint8_t *dst = fb->px + idx * 4u;
      for (unsigned c = 0; c < 3; c++) {
        const float value = (float)dst[c] * gain[c];
        dst[c] = (uint8_t)fminf(255.0f, value);
      }
    }
  }
}

/* Composer-owned scratch: only the render thread composes scenes. Retain
 * capacity across frames/scenes, including partial growth on allocation failure. */
static struct {
  float *zbuf;
  int8_t *norm;
  uint8_t *lit;
  struct sprite_order *order;
  size_t pixel_cap, order_cap;
  int cleanup_registered;
} world_scratch;

static void free_world_scratch(void)
{
  free(world_scratch.zbuf);
  free(world_scratch.norm);
  free(world_scratch.lit);
  free(world_scratch.order);
  memset(&world_scratch, 0, sizeof world_scratch);
}

static int reserve_world_scratch(size_t count, size_t order_count)
{
  if (!world_scratch.cleanup_registered) {
    if (atexit(free_world_scratch) != 0)
      return -1;
    world_scratch.cleanup_registered = 1;
  }
  if (count > world_scratch.pixel_cap) {
    float *z = realloc(world_scratch.zbuf, count * sizeof *z);
    if (!z) return -1;
    world_scratch.zbuf = z;
    int8_t *n = realloc(world_scratch.norm, count * 3u);
    if (!n) return -1;
    world_scratch.norm = n;
    uint8_t *l = realloc(world_scratch.lit, count);
    if (!l) return -1;
    world_scratch.lit = l;
    world_scratch.pixel_cap = count;
  }
  if (order_count > world_scratch.order_cap) {
    struct sprite_order *o = realloc(world_scratch.order, order_count * sizeof *o);
    if (!o) return -1;
    world_scratch.order = o;
    world_scratch.order_cap = order_count;
  }
  return 0;
}

static unsigned haze_cell(int64_t x, int64_t y)
{
  uint32_t n = (uint32_t)x * UINT32_C(0x9e3779b9) ^
               (uint32_t)y * UINT32_C(0x85ebca6b);
  n ^= n >> 16;
  n *= UINT32_C(0x7feb352d);
  return (n ^ (n >> 15)) & 255u;
}

/* Smooth lattice noise in fixed point; no per-pixel trigonometry or RNG. */
static unsigned haze_noise(int64_t x, int64_t y)
{
  const int64_t cx = floor_div_pow2(x, 7), cy = floor_div_pow2(y, 7);
  unsigned tx = (unsigned)mod_pos64(x, 128) * 2u;
  unsigned ty = (unsigned)mod_pos64(y, 128) * 2u;
  tx = tx * tx * (768u - 2u * tx) >> 16;
  ty = ty * ty * (768u - 2u * ty) >> 16;
  const unsigned a = haze_cell(cx, cy) * (256u - tx) + haze_cell(cx + 1, cy) * tx;
  const unsigned b = haze_cell(cx, cy + 1) * (256u - tx) + haze_cell(cx + 1, cy + 1) * tx;
  return (a * (256u - ty) + b * ty) >> 16;
}

static void fill_world_backdrop(struct rvn_frame *fb, uint32_t frame,
                                 const struct rvn_world_view *v)
{
  const struct world_clip clip = world_clip_rect(v, fb->w, fb->h);
  const int64_t drift = frame / 4u;
  const int64_t ox = floor_div_pow2(v->cam_x, 3) + drift;
  const int64_t oy = floor_div_pow2(v->cam_y, 3) - drift / 2;
  for (uint32_t y = clip.y0; y < clip.y1; y++) {
    for (uint32_t x = clip.x0; x < clip.x1; x++) {
      uint8_t *dst = fb->px + ((size_t)y * fb->w + x) * 4u;
      if (v->bg_effect_id == 1u) {
        const unsigned mist = (2u * haze_noise(x + ox, y + oy) +
            haze_noise(2 * (int64_t)x + ox - drift / 2,
                         2 * (int64_t)y + oy + drift / 3)) / 3u;
        if (v->display_gamma_x100 > 0 || v->gain_cap_x100 > 0) {
          dst[0] = (uint8_t)(16u + 34u * mist / 255u);
          dst[1] = dst[2] = 0u;
        } else {
          dst[0] = (uint8_t)(2u + 24u * mist / 255u);
          dst[1] = dst[2] = (uint8_t)(2u * mist / 255u);
        }
      } else {
        dst[0] = 6u;
        dst[1] = 7u;
        dst[2] = 10u;
      }
      dst[3] = 255u;
    }
  }
}

static int pattern_world_3d(struct rvn_frame *fb, uint32_t frame,
                             const struct rvn_world_view *v)
{
  const float Z_BIAS = 32768.0f;
  const float scale = (float)(1u << v->zoom_shift);
  const size_t count = (size_t)fb->w * fb->h;
  const int needs_order = !sprites_depth_sorted(v->sprites, v->sprite_count);
  if (reserve_world_scratch(count, needs_order ? v->sprite_count : 0u) != 0)
    return -1;
  fill_world_backdrop(fb, frame, v);
  float *zbuf_px = world_scratch.zbuf;
  int8_t *norm_px = world_scratch.norm;
  uint8_t *lit_mask = world_scratch.lit;
  const struct world_clip clip = world_clip_rect(v, fb->w, fb->h);
  for (uint32_t y = clip.y0; y < clip.y1; y++) {
    const size_t start = (size_t)y * fb->w + clip.x0;
    const size_t width = clip.x1 - clip.x0;
    memset(norm_px + start * 3u, 0, width * 3u);
    memset(lit_mask + start, 0, width);
    for (size_t i = start; i < start + width; i++)
      zbuf_px[i] = 1e30f;
  }
  struct sprite_order *s_order = NULL;
  if (needs_order) {
    s_order = world_scratch.order;
    for (uint32_t i = 0; i < v->sprite_count; i++)
      s_order[i] = sprite_key(&v->sprites[i], i);
    qsort(s_order, v->sprite_count, sizeof *s_order, compare_sprite_order);
  }

  /* Pass 1: opaque world tiles, 3D actors and fallback decals. */
  for (uint32_t i = 0; i < v->sprite_count; i++) {
    const struct rvn_world_sprite *sp = &v->sprites[s_order ? s_order[i].idx : i];
    if (!(sp->flags & (RVN_SPRITE_FLAG_SHADOW | RVN_SPRITE_FLAG_ADDITIVE | RVN_SPRITE_FLAG_ALPHA)))
      draw_sprite_3d(fb, v, sp, zbuf_px, norm_px, lit_mask,
                     z_anchor(sp, v, Z_BIAS), WORLD_3D_OPAQUE);
  }
  /* Pass 2: grounded actor shadows only affect nearby visible surfaces. */
  for (uint32_t i = 0; i < v->sprite_count; i++) {
    const struct rvn_world_sprite *sp = &v->sprites[s_order ? s_order[i].idx : i];
    if (sp->flags & RVN_SPRITE_FLAG_SHADOW)
      draw_sprite_3d(fb, v, sp, zbuf_px, norm_px, lit_mask,
                     z_anchor(sp, v, Z_BIAS), WORLD_3D_SHADOW);
  }
  /* Pass 3: reconstruct world positions and light visible geometry. */
  apply_world_lighting_3d(fb, v, zbuf_px, norm_px, lit_mask, Z_BIAS, scale);
  /* Pass 4: depth-tested additive and alpha effects. */
  for (uint32_t i = 0; i < v->sprite_count; i++) {
    const struct rvn_world_sprite *sp = &v->sprites[s_order ? s_order[i].idx : i];
    if (sp->flags & RVN_SPRITE_FLAG_ADDITIVE)
      draw_sprite_3d(fb, v, sp, zbuf_px, norm_px, lit_mask,
                     z_anchor(sp, v, Z_BIAS), WORLD_3D_ADDITIVE);
    else if (sp->flags & RVN_SPRITE_FLAG_ALPHA)
      draw_sprite_3d(fb, v, sp, zbuf_px, norm_px, lit_mask,
                     z_anchor(sp, v, Z_BIAS), WORLD_3D_ALPHA);
  }
  return 0;
}

static int pattern_world(struct rvn_frame *fb, uint32_t frame,
                         const struct rvn_world_view *v)
{
  const uint32_t w = fb->w, h = fb->h;
  const struct world_clip clip = world_clip_rect(v, w, h);
  int has_any_z = 0;
  for (uint32_t i = 0; i < v->sprite_count; i++) {
    const struct rvn_world_sprite *sp = &v->sprites[i];
    if (sp->zbuf != NULL || sp->actor_depth != NULL)
      has_any_z = 1;
  }

  if (!has_any_z) {
    const int64_t cx = w / 2u, cy = h / 2u;
    const int64_t grid_x = world_zoom((int64_t)v->cam_x - v->cam_y, v->zoom_shift);
    const int64_t grid_y = world_zoom(
        floor_div_pow2((int64_t)v->cam_x + v->cam_y, 1), v->zoom_shift);
    const int64_t span = h > 1 ? h - 1 : 1;

    if (v->bg_effect_id == 1u)
      fill_world_backdrop(fb, frame, v);
    for (int64_t y = clip.y0; v->bg_effect_id != 1u && y < clip.y1; y++) {
      const int64_t ramp = 12 * y / span;
      const int64_t iso_y2 = 2 * (y - cy + grid_y);
      uint8_t *row = fb->px + (size_t)y * w * 4;
      for (int64_t x = clip.x0; x < clip.x1; x++) {
        const int64_t iso_x = x - cx + grid_x;
        const int64_t line = (mod_pos64(iso_x + iso_y2, 64) < 2 ||
                              mod_pos64(iso_x - iso_y2, 64) < 2) ? 6 : 0;
        row[x * 4 + 0] = (uint8_t)(12 + ramp + line);
        row[x * 4 + 1] = (uint8_t)(16 + ramp + line);
        row[x * 4 + 2] = (uint8_t)(22 + ramp + line);
        row[x * 4 + 3] = 255;
      }
    }

    if (sectors_sorted_unique(v->sectors, v->sector_count)) {
      for (uint32_t i = 0; i < v->sector_count; i++) {
        const struct rvn_world_sector_box *box = &v->sectors[i];
        draw_sector_box(fb, v, box->sx, box->sy, box->is_opaque);
      }
    } else {
      struct sector_order *order = malloc(v->sector_count * sizeof *order);
      if (!order)
        return -1;
      const uint32_t unique = sort_sector_order(order, v->sectors, v->sector_count);
      for (uint32_t i = 0; i < unique; i++) {
        const struct rvn_world_sector_box *box = &order[i].box;
        draw_sector_box(fb, v, box->sx, box->sy, box->is_opaque);
      }
      free(order);
    }

    struct sprite_order *s_order = NULL;
    struct marker_order *m_order = NULL;

    if (!sprites_depth_sorted(v->sprites, v->sprite_count)) {
      s_order = sort_sprite_order(v->sprites, v->sprite_count);
      if (!s_order)
        return -1;
    }
    if (!markers_depth_sorted(v->markers, v->marker_count)) {
      m_order = malloc(v->marker_count * sizeof *m_order);
      if (!m_order) {
        free(s_order);
        return -1;
      }
      sort_marker_order(m_order, v->markers, v->marker_count);
    }

    uint32_t si = 0, mi = 0;
    while (si < v->sprite_count) {
      const struct rvn_world_sprite *sp = &v->sprites[s_order ? s_order[si].idx : si];
      if (sprite_layer(sp) >= 2u)
        break;
      draw_sprite(fb, v, sp);
      si++;
    }
    while (si < v->sprite_count && mi < v->marker_count) {
      const struct rvn_world_sprite *sp = &v->sprites[s_order ? s_order[si].idx : si];
      const struct rvn_world_marker *mk = &v->markers[m_order ? m_order[mi].idx : mi];
      const int64_t s_depth = (int64_t)sp->x + (int64_t)sp->y;
      const int64_t m_depth = (int64_t)mk->x + (int64_t)mk->y;
      if (s_depth < m_depth || (s_depth == m_depth && sp->z <= mk->z)) {
        draw_sprite(fb, v, sp);
        si++;
      } else {
        draw_marker(fb, v, mk);
        mi++;
      }
    }
    while (si < v->sprite_count) {
      draw_sprite(fb, v, &v->sprites[s_order ? s_order[si].idx : si]);
      si++;
    }
    while (mi < v->marker_count) {
      draw_marker(fb, v, &v->markers[m_order ? m_order[mi].idx : mi]);
      mi++;
    }
    free(m_order);
    free(s_order);

    apply_world_lighting(fb, v);
  } else if (pattern_world_3d(fb, frame, v) != 0) {
    return -1;
  }

  for (uint32_t k = 0; k < 8 && k < w; k++) {
    const uint8_t bit = (frame >> k) & 1u ? 255 : 0;
    for (uint32_t y = 0; y < 2 && y < h; y++) {
      if (w - 1u - k < clip.x0 || w - 1u - k >= clip.x1 ||
          y < clip.y0 || y >= clip.y1)
        continue;
      uint8_t *p = fb->px + ((size_t)y * w + (w - 1 - k)) * 4;
      p[0] = bit;
      p[1] = bit;
      p[2] = bit;
      p[3] = 255;
    }
  }
  apply_world_fade(fb, v);
  if (v->display_gamma_x100)
    rvn_frame_apply_gamma_lut(fb, v->display_gamma_x100);
  return 0;
}

int rvn_scene_compose(const struct rvn_scene *s, struct rvn_frame *fb)
{
  if (!s || !fb || !fb->px || s->width != fb->w || s->height != fb->h)
    return -1;
  switch (s->pattern) {
  case RVN_SCENE_PATTERN_TEST:
    pattern_test(fb, s->frame);
    return 0;
  case RVN_SCENE_PATTERN_WORLD:
    if (s->world.zoom_shift < 0 || s->world.zoom_shift > 8 ||
        (s->world.marker_count > 0 && !s->world.markers) ||
        s->world.marker_count > RVN_SCENE_MAX_WORLD_MARKERS ||
        (s->world.sector_count > 0 && !s->world.sectors) ||
        s->world.sector_count > RVN_SCENE_MAX_WORLD_SECTORS ||
        s->world.light_count > RVN_SCENE_MAX_WORLD_LIGHTS ||
        (s->world.light_count > 0 && !s->world.lights) ||
        !valid_sprites(s->world.sprites, s->world.sprite_count))
      return -1;
    return pattern_world(fb, s->frame, &s->world);
  default:
    return -1;
  }
}

/* --- Presentation backends ------------------------------------------------ */

const char *rvn_backend_name(enum rvn_backend b)
{
  switch (b) {
  case RVN_BACKEND_AUTO:
    return "auto";
  case RVN_BACKEND_GLES2:
    return "gles2";
  case RVN_BACKEND_SW:
    return "sw";
  case RVN_BACKEND_NULL:
    return "null";
  }
  return "?";
}

/* GLES2 subset loaded through SDL_GL_GetProcAddress — no link-time GL
 * dependency, so the same binary runs on GLES2 (VIM1S Mali), desktop GL and
 * GPU-less machines (D-009: no new library dependency). Types/constants are
 * the public Khronos ES2 API surface used here, ABI-stable on our targets. */
typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef int GLint;
typedef int GLsizei;
typedef ptrdiff_t GLsizeiptr;
typedef unsigned int GLuint;
typedef unsigned short GLushort;
typedef float GLfloat;
typedef char GLchar;

#define GL_FALSE_ 0
#define GL_TRUE_ 1
#define GL_TRIANGLES 0x0004u
#define GL_UNSIGNED_BYTE 0x1401u
#define GL_UNSIGNED_SHORT 0x1403u
#define GL_FLOAT 0x1406u
#define GL_RGBA 0x1908u
#define GL_TEXTURE_2D 0x0DE1u
#define GL_NEAREST 0x2600u
#define GL_TEXTURE_MAG_FILTER 0x2800u
#define GL_TEXTURE_MIN_FILTER 0x2801u
#define GL_TEXTURE_WRAP_S 0x2802u
#define GL_TEXTURE_WRAP_T 0x2803u
#define GL_COLOR_BUFFER_BIT 0x4000u
#define GL_ARRAY_BUFFER 0x8892u
#define GL_ELEMENT_ARRAY_BUFFER 0x8893u
#define GL_STATIC_DRAW 0x88E4u
#define GL_DYNAMIC_DRAW 0x88E8u
#define GL_VERTEX_SHADER 0x8B31u
#define GL_FRAGMENT_SHADER 0x8B30u
#define GL_COMPILE_STATUS 0x8B81u
#define GL_LINK_STATUS 0x8B82u
#define GL_ACTIVE_TEXTURE 0x84E0u
#define GL_TEXTURE0 0x84C0u
#define GL_CLAMP_TO_EDGE 0x812Fu

struct gl2 {
  GLuint (*CreateShader)(GLenum);
  void (*ShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
  void (*CompileShader)(GLuint);
  void (*GetShaderiv)(GLuint, GLenum, GLint *);
  void (*GetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
  void (*DeleteShader)(GLuint);
  GLuint (*CreateProgram)(void);
  void (*AttachShader)(GLuint, GLuint);
  void (*LinkProgram)(GLuint);
  void (*GetProgramiv)(GLuint, GLenum, GLint *);
  void (*UseProgram)(GLuint);
  GLint (*GetAttribLocation)(GLuint, const GLchar *);
  GLint (*GetUniformLocation)(GLuint, const GLchar *);
  void (*Uniform1i)(GLint, GLint);
  void (*ActiveTexture)(GLenum);
  void (*GenTextures)(GLsizei, GLuint *);
  void (*BindTexture)(GLenum, GLuint);
  void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum,
                     GLenum, const void *);
  void (*TexParameteri)(GLenum, GLenum, GLint);
  void (*GenBuffers)(GLsizei, GLuint *);
  void (*BindBuffer)(GLenum, GLuint);
  void (*BufferData)(GLenum, GLsizeiptr, const void *, GLenum);
  void (*EnableVertexAttribArray)(GLuint);
  void (*VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei,
                              const void *);
  void (*DrawElements)(GLenum, GLsizei, GLenum, const void *);
  void (*Viewport)(GLint, GLint, GLsizei, GLsizei);
  void (*ClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
  void (*Clear)(GLbitfield);
  GLenum (*GetError)(void);
};

/* Load through memcpy: an explicit void*-to-function-pointer cast is not ISO
 * C and would trip -Wpedantic; the byte copy keeps the ABI-identical
 * representation without a diagnostic. */
#define GLFN(name)                                                       \
  do {                                                                   \
    void *fn_ = SDL_GL_GetProcAddress("gl" #name);                       \
    memcpy(&gl->name, &fn_, sizeof fn_);                                 \
  } while (0)

static int gl2_load(struct gl2 *gl)
{
  memset(gl, 0, sizeof *gl);
  GLFN(CreateShader);
  GLFN(ShaderSource);
  GLFN(CompileShader);
  GLFN(GetShaderiv);
  GLFN(GetShaderInfoLog);
  GLFN(DeleteShader);
  GLFN(CreateProgram);
  GLFN(AttachShader);
  GLFN(LinkProgram);
  GLFN(GetProgramiv);
  GLFN(UseProgram);
  GLFN(GetAttribLocation);
  GLFN(GetUniformLocation);
  GLFN(Uniform1i);
  GLFN(ActiveTexture);
  GLFN(GenTextures);
  GLFN(BindTexture);
  GLFN(TexImage2D);
  GLFN(TexParameteri);
  GLFN(GenBuffers);
  GLFN(BindBuffer);
  GLFN(BufferData);
  GLFN(EnableVertexAttribArray);
  GLFN(VertexAttribPointer);
  GLFN(DrawElements);
  GLFN(Viewport);
  GLFN(ClearColor);
  GLFN(Clear);
  GLFN(GetError);
  /* Every entry point called below must be non-NULL — a missing one would
   * crash instead of falling back (AUTO -> software). */
  return gl->CreateShader && gl->ShaderSource && gl->CompileShader &&
         gl->GetShaderiv && gl->GetShaderInfoLog && gl->DeleteShader &&
         gl->CreateProgram && gl->AttachShader && gl->LinkProgram &&
         gl->GetProgramiv && gl->UseProgram && gl->GetAttribLocation &&
         gl->GetUniformLocation && gl->Uniform1i && gl->ActiveTexture &&
         gl->GenTextures && gl->BindTexture && gl->TexImage2D &&
         gl->TexParameteri && gl->GenBuffers && gl->BindBuffer &&
         gl->BufferData && gl->EnableVertexAttribArray &&
         gl->VertexAttribPointer && gl->DrawElements && gl->Viewport &&
         gl->ClearColor && gl->Clear && gl->GetError;
}

/* v_uv is mediump in BOTH stages — GLES2 requires matching precision for
 * connected varyings (vertex default is highp). */
static const char *kVS = "attribute vec2 a_pos;\n"
                         "attribute vec2 a_uv;\n"
                         "varying mediump vec2 v_uv;\n"
                         "void main() { v_uv = a_uv; gl_Position = "
                         "vec4(a_pos, 0.0, 1.0); }\n";
static const char *kFS = "precision mediump float;\n"
                         "varying mediump vec2 v_uv;\n"
                         "uniform sampler2D u_tex;\n"
                         "void main() { gl_FragColor = texture2D(u_tex, "
                         "v_uv); }\n";

struct rvn_present {
  enum rvn_backend backend;
  int vsync;
  SDL_Window *win; /* NULL in the null backend (windowless run) */
  uint64_t frames;
  /* software path */
  SDL_Renderer *ren;
  SDL_Texture *tex;
  uint32_t tex_w, tex_h;
  /* GLES2 path */
  SDL_GLContext ctx;
  struct gl2 gl;
  GLuint prog, texgl, vbo, ibo;
  GLint a_pos, a_uv, u_tex;
};

/* Aspect-preserving letterbox rectangle (integer math, shared by both
 * backends so the visible content agrees — ARCHITECTURE.md "Render paths"). */
static void letterbox(int win_w, int win_h, uint32_t fw, uint32_t fh, int *dx,
                      int *dy, int *dw, int *dh)
{
  int w = win_w, h;

  if (fw == 0 || fh == 0 || win_w <= 0 || win_h <= 0) {
    *dx = *dy = *dw = *dh = 0;
    return;
  }
  h = (int)((int64_t)win_w * fh / fw);
  if (h > win_h) {
    h = win_h;
    w = (int)((int64_t)win_h * fw / fh);
  }
  *dx = (win_w - w) / 2;
  *dy = (win_h - h) / 2;
  *dw = w;
  *dh = h;
}

static void gl_fini(struct rvn_present *p)
{
  if (p->ctx)
    SDL_GL_DeleteContext(p->ctx);
  p->ctx = NULL;
  p->prog = p->texgl = p->vbo = p->ibo = 0;
}

static int gl_compile(const struct gl2 *gl, GLenum kind, const char *src,
                      GLuint *out)
{
  GLuint sh = gl->CreateShader(kind);
  GLint ok = 0;

  gl->ShaderSource(sh, 1, &src, NULL);
  gl->CompileShader(sh);
  gl->GetShaderiv(sh, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[256];
    GLsizei n = 0;
    log[0] = 0;
    gl->GetShaderInfoLog(sh, sizeof log - 1, &n, log);
    log[n > 0 && n < (GLsizei)sizeof log ? n : 0] = 0;
    rvn_log(RVN_LOG_WARN, "render", "shader compile failed: %s", log);
    gl->DeleteShader(sh);
    return -1;
  }
  *out = sh;
  return 0;
}

/* Full GL setup after a context exists. 0 on success; -1 logs and leaves
 * caller-owned cleanup to gl_fini(). */
static int gl_init(struct rvn_present *p)
{
  static const GLushort idx[6] = { 0, 1, 2, 2, 1, 3 };
  struct gl2 *gl = &p->gl;
  GLuint vs = 0, fs = 0;
  GLint ok = 0;

  if (!gl2_load(gl)) {
    rvn_log(RVN_LOG_INFO, "render", "GLES2 entry points missing");
    return -1;
  }
  if (gl_compile(gl, GL_VERTEX_SHADER, kVS, &vs) != 0)
    return -1;
  if (gl_compile(gl, GL_FRAGMENT_SHADER, kFS, &fs) != 0) {
    gl->DeleteShader(vs);
    return -1;
  }
  p->prog = gl->CreateProgram();
  gl->AttachShader(p->prog, vs);
  gl->AttachShader(p->prog, fs);
  gl->DeleteShader(vs);
  gl->DeleteShader(fs);
  gl->LinkProgram(p->prog);
  gl->GetProgramiv(p->prog, GL_LINK_STATUS, &ok);
  if (!ok) {
    rvn_log(RVN_LOG_WARN, "render", "shader link failed");
    return -1;
  }
  /* a_pos/a_uv are vertex attributes — GetUniformLocation would return -1
   * and fail every GLES2 init (caught by the pre-commit review). */
  p->a_pos = gl->GetAttribLocation(p->prog, "a_pos");
  p->a_uv = gl->GetAttribLocation(p->prog, "a_uv");
  p->u_tex = gl->GetUniformLocation(p->prog, "u_tex");
  if (p->a_pos < 0 || p->a_uv < 0 || p->u_tex < 0) {
    rvn_log(RVN_LOG_WARN, "render", "shader attribute/uniform lookup failed");
    return -1;
  }
  gl->GenBuffers(1, &p->vbo);
  gl->GenBuffers(1, &p->ibo);
  gl->BindBuffer(GL_ELEMENT_ARRAY_BUFFER, p->ibo);
  gl->BufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof idx, idx, GL_STATIC_DRAW);
  gl->GenTextures(1, &p->texgl);
  gl->ActiveTexture(GL_TEXTURE0);
  gl->BindTexture(GL_TEXTURE_2D, p->texgl);
  gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  return 0;
}

static int sw_init(struct rvn_present *p)
{
  /* Requested without PRESENTVSYNC: the software renderer's vsync support is
   * driver-dependent and combining the flags can fail renderer selection.
   * Vsync is applied afterwards where SDL supports it (2.0.18+). */
  p->ren = SDL_CreateRenderer(p->win, -1, SDL_RENDERER_SOFTWARE);
  if (!p->ren)
    return -1;
  if (p->vsync && SDL_RenderSetVSync(p->ren, 1) != 0)
    rvn_log(RVN_LOG_DEBUG, "render", "software vsync unavailable: %s",
            SDL_GetError());
  p->tex = NULL;
  p->tex_w = p->tex_h = 0;
  return 0;
}

int rvn_present_init(struct rvn_present **out, struct SDL_Window *win,
                     enum rvn_backend want, int vsync, char *err, size_t errsz)
{
  struct rvn_present *p;

  *out = NULL;
  p = calloc(1, sizeof *p);
  if (!p) {
    if (err && errsz)
      snprintf(err, errsz, "render: present alloc failed");
    return -1;
  }
  p->vsync = vsync ? 1 : 0;
  p->win = win;

  if (!win) {
    if (want == RVN_BACKEND_AUTO) {
      rvn_log(RVN_LOG_INFO, "render",
              "no window — null present backend (windowless run)");
      p->backend = RVN_BACKEND_NULL;
    } else {
      free(p);
      if (err && errsz)
        snprintf(err, errsz, "render: %s backend needs a window",
                 rvn_backend_name(want));
      return -1;
    }
  } else if (want == RVN_BACKEND_SW) {
    /* Software presentation cannot attach to a GL-flagged window, and only
     * the window's owner can recreate it without the flag. For the platform
     * window the presenter asks the platform to drop it; a foreign GL
     * window is the caller's to recreate. */
    if (win == rvn_platform_window()) {
      if (rvn_platform_window_drop_gl() != 0 ||
          !(p->win = rvn_platform_window())) {
        free(p);
        if (err && errsz)
          snprintf(err, errsz, "render: software backend needs a window");
        return -1;
      }
    } else if (SDL_GetWindowFlags(win) & SDL_WINDOW_OPENGL) {
      free(p);
      if (err && errsz)
        snprintf(err, errsz,
                 "render: foreign GL-flagged window cannot host the "
                 "software backend");
      return -1;
    }
    if (sw_init(p) != 0) {
      free(p);
      if (err && errsz)
        snprintf(err, errsz, "render: software renderer: %s", SDL_GetError());
      return -1;
    }
    p->backend = RVN_BACKEND_SW;
  } else {
    /* GLES2 first (explicit, or the head of the AUTO chain). The ES profile
     * is already set at platform boot before the GL probe; re-asserting here
     * keeps the render module correct for callers that booted differently. */
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                        SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    p->ctx = SDL_GL_CreateContext(win);
    if (p->ctx && gl_init(p) == 0) {
      if (SDL_GL_MakeCurrent(win, p->ctx) == 0) {
        if (SDL_GL_SetSwapInterval(p->vsync) != 0)
          rvn_log(RVN_LOG_DEBUG, "render", "vsync not honored: %s",
                  SDL_GetError());
        p->backend = RVN_BACKEND_GLES2;
        rvn_log(RVN_LOG_INFO, "render", "present backend: gles2");
        *out = p;
        return 0;
      }
    } else if (p->ctx) {
      rvn_log(RVN_LOG_INFO, "render", "GLES2 context unusable — %s",
              SDL_GetError());
    } else {
      rvn_log(RVN_LOG_INFO, "render", "GLES2 context unavailable — %s",
              SDL_GetError());
    }
    gl_fini(p);
    SDL_GL_ResetAttributes();
    if (want == RVN_BACKEND_GLES2) {
      free(p);
      if (err && errsz)
        snprintf(err, errsz, "render: GLES2 present failed: %s",
                 SDL_GetError());
      return -1;
    }
    /* AUTO fallback: software presentation wants a plain window. For the
     * platform window drop_gl recreates it (re-query the live pointer);
     * foreign windows are used as passed — if that fails, the null backend
     * is the AUTO chain's tail. */
    if (win == rvn_platform_window()) {
      rvn_platform_window_drop_gl();
      p->win = rvn_platform_window();
    }
    if (p->win && sw_init(p) == 0) {
      p->backend = RVN_BACKEND_SW;
      rvn_log(RVN_LOG_INFO, "render", "present backend: sw (AUTO fallback)");
    } else {
      rvn_log(RVN_LOG_WARN, "render",
              "software renderer failed too (%s) — null present backend",
              SDL_GetError());
      p->backend = RVN_BACKEND_NULL;
    }
  }

  *out = p;
  return 0;
}

static int present_gl(struct rvn_present *p, const struct rvn_frame *fb)
{
  struct gl2 *gl = &p->gl;
  float v[16];
  int ww = 0, wh = 0, dx, dy, dw, dh;

  SDL_GetWindowSize(p->win, &ww, &wh);
  letterbox(ww, wh, fb->w, fb->h, &dx, &dy, &dw, &dh);
  /* Clip-space quad; y flips because GL's origin is bottom-left. */
  {
    /* Interleaved pos+uv quads (x,y,u,v per vertex) — the attribute setup
     * below reads stride 16 with offsets 0/8, so planar arrays would show
     * garbage once the GLES2 path is live. */
    const float quad[4][4] = {
      { (float)dx / ww * 2.0f - 1.0f, 1.0f - (float)dy / wh * 2.0f, 0.0f, 0.0f },
      { (float)(dx + dw) / ww * 2.0f - 1.0f, 1.0f - (float)dy / wh * 2.0f, 1.0f, 0.0f },
      { (float)dx / ww * 2.0f - 1.0f, 1.0f - (float)(dy + dh) / wh * 2.0f, 0.0f, 1.0f },
      { (float)(dx + dw) / ww * 2.0f - 1.0f, 1.0f - (float)(dy + dh) / wh * 2.0f, 1.0f, 1.0f },
    };
    memcpy(v, quad, sizeof quad);
  }
  gl->Viewport(0, 0, ww, wh);
  gl->ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  gl->Clear(GL_COLOR_BUFFER_BIT);
  gl->UseProgram(p->prog);
  gl->ActiveTexture(GL_TEXTURE0);
  gl->BindTexture(GL_TEXTURE_2D, p->texgl);
  gl->TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)fb->w, (GLsizei)fb->h, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, fb->px);
  gl->Uniform1i(p->u_tex, 0);
  gl->BindBuffer(GL_ARRAY_BUFFER, p->vbo);
  gl->BufferData(GL_ARRAY_BUFFER, sizeof v, v, GL_DYNAMIC_DRAW);
  gl->EnableVertexAttribArray((GLuint)p->a_pos);
  gl->VertexAttribPointer((GLuint)p->a_pos, 2, GL_FLOAT, GL_FALSE_, 16,
                          (void *)0);
  gl->EnableVertexAttribArray((GLuint)p->a_uv);
  gl->VertexAttribPointer((GLuint)p->a_uv, 2, GL_FLOAT, GL_FALSE_, 16,
                          (void *)8);
  gl->BindBuffer(GL_ELEMENT_ARRAY_BUFFER, p->ibo);
  gl->DrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
  {
    /* Drain and report GL errors before the swap — a failed upload/draw
     * must not count as a presented frame (0 = GL_NO_ERROR). */
    const GLenum e = gl->GetError();
    if (e != 0u) {
      rvn_log(RVN_LOG_ERROR, "render", "GL error 0x%04x during present",
              (unsigned)e);
      return -1;
    }
  }
  SDL_GL_SwapWindow(p->win);
  return 0;
}

static int present_sw(struct rvn_present *p, const struct rvn_frame *fb)
{
  /* Memory-order R,G,B,A maps to SDL_PIXELFORMAT_ABGR8888 on little-endian
   * (RGBA8888 on big-endian) — same bytes, no swizzle. */
#if SDL_BYTEORDER == SDL_BIG_ENDIAN
  const Uint32 fmt = SDL_PIXELFORMAT_RGBA8888;
#else
  const Uint32 fmt = SDL_PIXELFORMAT_ABGR8888;
#endif
  SDL_Rect dst;
  int ww, wh;

  if (p->tex_w != fb->w || p->tex_h != fb->h) {
    if (p->tex)
      SDL_DestroyTexture(p->tex);
    p->tex = SDL_CreateTexture(p->ren, fmt, SDL_TEXTUREACCESS_STREAMING,
                               (int)fb->w, (int)fb->h);
    if (!p->tex) {
      p->tex_w = p->tex_h = 0;
      rvn_log(RVN_LOG_ERROR, "render", "SDL_CreateTexture: %s", SDL_GetError());
      return -1;
    }
    p->tex_w = fb->w;
    p->tex_h = fb->h;
  }
  if (SDL_UpdateTexture(p->tex, NULL, fb->px, (int)fb->w * 4) != 0) {
    rvn_log(RVN_LOG_ERROR, "render", "SDL_UpdateTexture: %s", SDL_GetError());
    return -1;
  }
  SDL_GetRendererOutputSize(p->ren, &ww, &wh);
  letterbox(ww, wh, fb->w, fb->h, &dst.x, &dst.y, &dst.w, &dst.h);
  SDL_SetRenderDrawColor(p->ren, 0, 0, 0, 255);
  if (SDL_RenderClear(p->ren) != 0 || SDL_RenderCopy(p->ren, p->tex, NULL,
                                                     &dst) != 0) {
    rvn_log(RVN_LOG_ERROR, "render", "SDL draw failed: %s", SDL_GetError());
    return -1;
  }
  SDL_RenderPresent(p->ren);
  return 0;
}

int rvn_present_frame(struct rvn_present *p, const struct rvn_frame *fb)
{
  if (!p || !fb || !fb->px)
    return -1;
  switch (p->backend) {
  case RVN_BACKEND_GLES2:
    if (present_gl(p, fb) != 0)
      return -1;
    break;
  case RVN_BACKEND_SW:
    if (present_sw(p, fb) != 0)
      return -1;
    break;
  case RVN_BACKEND_NULL:
  case RVN_BACKEND_AUTO: /* never active: AUTO resolves during init */
    break;
  }
  p->frames++;
  if (p->frames % 300 == 0)
    rvn_log(RVN_LOG_TRACE, "render", "presented %" PRIu64 " frames (%s)",
            p->frames, rvn_backend_name(p->backend));
  return 0;
}

void rvn_present_shutdown(struct rvn_present **pp)
{
  struct rvn_present *p;

  if (!pp || !*pp)
    return;
  p = *pp;
  if (p->tex)
    SDL_DestroyTexture(p->tex);
  if (p->ren)
    SDL_DestroyRenderer(p->ren);
  gl_fini(p);
  free(p);
  *pp = NULL;
}

enum rvn_backend rvn_present_backend(const struct rvn_present *p)
{
  return p ? p->backend : RVN_BACKEND_NULL;
}

uint64_t rvn_present_frames(const struct rvn_present *p)
{
  return p ? p->frames : 0;
}
