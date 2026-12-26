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

#if defined(__SSE__)
#include <xmmintrin.h>
#endif
#if defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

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

/* Composer-owned scratch: only the render thread composes scenes. Retain
 * capacity across frames/scenes, including partial growth on allocation failure. */
static struct {
  float *zbuf;
  int8_t *norm;
  uint8_t *lit;
  uint8_t *vfx_premul, *gpu_depth, *gpu_norm;
  size_t gpu_pixel_cap;
  uint32_t gbuf_w, gbuf_h, gbuf_frame;
  uint32_t gbuf_clip_x0, gbuf_clip_y0, gbuf_clip_x1, gbuf_clip_y1;
  uint32_t gbuf_norm_y0, gbuf_norm_y1;
  uint8_t row_has_actor[RVN_SCENE_MAX_DIM];
  uint8_t row_depth_oor[RVN_SCENE_MAX_DIM];
  int gbuf_valid, gbuf_has_vfx;
  const struct rvn_scene *gbuf_scene;
  const uint8_t *gbuf_pixels;
  struct sprite_order *order;
  struct sprite_order *sprite_sort_order;
  struct rvn_world_sprite *sprite_sort_tmp;
  struct sector_order *sec_order;
  struct marker_order *mark_order;
  struct rvn_world_marker *mark_tmp;
  size_t sprite_sort_order_cap, sprite_sort_tmp_cap;
  size_t sec_order_cap, mark_order_cap, mark_tmp_cap;
  struct sprite_proj *proj;
  size_t proj_cap;
  uint16_t *bloom_a, *bloom_b;
  size_t bloom_cap;
  size_t pixel_cap, order_cap;
  int cleanup_registered;
  SDL_Thread *threads[5];
  uint32_t worker_count;
  SDL_mutex *mu;
  SDL_cond *cv_work, *cv_done;
  uint64_t job_gen;
  uint32_t next_y, end_y, active_workers;
  int stop;
  void (*job_fn)(void *ctx, uint32_t y0, uint32_t y1);
  void *job_ctx;
  uint32_t job_step;
  int pool_inited;
} world_scratch;

static void free_world_scratch(void);

static int register_world_scratch_cleanup(void)
{
  if (!world_scratch.cleanup_registered) {
    if (atexit(free_world_scratch) != 0)
      return -1;
    world_scratch.cleanup_registered = 1;
  }
  return 0;
}

static void *reserve_sort_scratch(void *buffer, size_t *cap, size_t count,
                                  size_t element_size)
{
  if (count <= *cap)
    return buffer;
  if (count > SIZE_MAX / element_size || register_world_scratch_cleanup() != 0)
    return NULL;
  void *grown = realloc(buffer, count * element_size);
  if (grown)
    *cap = count;
  return grown;
}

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
  struct sprite_order *order = reserve_sort_scratch(
      world_scratch.sprite_sort_order, &world_scratch.sprite_sort_order_cap,
      count, sizeof *order);
  if (!order)
    return NULL;
  world_scratch.sprite_sort_order = order;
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
  struct rvn_world_sprite *sorted = reserve_sort_scratch(
      world_scratch.sprite_sort_tmp, &world_scratch.sprite_sort_tmp_cap,
      sprite_count, sizeof *sorted);
  if (!sorted)
    return -1;
  world_scratch.sprite_sort_tmp = sorted;
  for (uint32_t i = 0; i < sprite_count; i++)
    sorted[i] = sprites[order[i].idx];
  memcpy(sprites, sorted, sprite_count * sizeof *sprites);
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

static struct sector_order *reserve_sector_order(size_t count)
{
  struct sector_order *order = reserve_sort_scratch(
      world_scratch.sec_order, &world_scratch.sec_order_cap, count, sizeof *order);
  if (order)
    world_scratch.sec_order = order;
  return order;
}

static struct marker_order *reserve_marker_order(size_t count)
{
  struct marker_order *order = reserve_sort_scratch(
      world_scratch.mark_order, &world_scratch.mark_order_cap, count, sizeof *order);
  if (order)
    world_scratch.mark_order = order;
  return order;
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
    sec_order = reserve_sector_order(*sector_count);
    if (!sec_order)
      return -1;
  }
  if (!markers_depth_sorted(markers, marker_count)) {
    mark_order = reserve_marker_order(marker_count);
    if (!mark_order)
      return -1;
    mark_tmp = reserve_sort_scratch(world_scratch.mark_tmp, &world_scratch.mark_tmp_cap,
                                    marker_count, sizeof *mark_tmp);
    if (!mark_tmp)
      return -1;
    world_scratch.mark_tmp = mark_tmp;
  }

  if (sec_order) {
    const uint32_t unique = sort_sector_order(sec_order, sectors, *sector_count);
    for (uint32_t i = 0; i < unique; i++)
      sectors[i] = sec_order[i].box;
    *sector_count = unique;
  }
  if (mark_order) {
    sort_marker_order(mark_order, markers, marker_count);
    for (uint32_t i = 0; i < marker_count; i++)
      mark_tmp[i] = markers[mark_order[i].idx];
    memcpy(markers, mark_tmp, marker_count * sizeof *markers);
  }
  return 0;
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

/* Round x / 255 for products of two 8-bit values. */
static inline uint32_t round_u8_product(uint32_t x)
{
  return ((x + 128u) * 257u) >> 16;
}

static void apply_world_ambient(struct rvn_frame *fb, struct world_clip clip,
                                const uint32_t ambient[3])
{
  if (ambient[0] == 255u && ambient[1] == 255u && ambient[2] == 255u)
    return;
  for (uint32_t y = clip.y0; y < clip.y1; y++) {
    uint8_t *px = fb->px + ((size_t)y * fb->w + clip.x0) * 4u;
    for (uint32_t x = clip.x0; x < clip.x1; x++, px += 4)
      for (unsigned c = 0; c < 3; c++)
        px[c] = (uint8_t)round_u8_product(px[c] * ambient[c]);
  }
}

static void apply_world_lighting(struct rvn_frame *fb,
                                 const struct rvn_world_view *v)
{
  if (!v->ambient_enable && v->light_count == 0)
    return;

  const struct world_clip clip = world_clip_rect(v, fb->w, fb->h);
  if (clip.x0 == clip.x1 || clip.y0 == clip.y1)
    return;
  const int32_t x_end = (int32_t)clip.x1, y_end = (int32_t)clip.y1;
  struct projected_light {
    int32_t x, y, radius, radius_sq;
    uint64_t recip_r2;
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
    /* Reject distant centers before narrowing the projected coordinates. */
    if (lx <= (int64_t)clip.x0 - lr || lx >= (int64_t)clip.x1 + lr - 1 ||
        ly <= (int64_t)clip.y0 - lr || ly >= (int64_t)clip.y1 + lr - 1)
      continue;
    const int32_t r2 = (int32_t)(lr * lr);
    lights[count++] = (struct projected_light){
      (int32_t)lx, (int32_t)ly, (int32_t)lr, r2,
      (UINT64_C(1) << 32) / (uint32_t)r2,
      { light->r, light->g, light->b }, light->intensity
    };
  }

  const uint32_t ambient[3] = {
    v->ambient_enable ? v->ambient_r : 255u,
    v->ambient_enable ? v->ambient_g : 255u,
    v->ambient_enable ? v->ambient_b : 255u
  };
  if (count == 0) {
    apply_world_ambient(fb, clip, ambient);
    return;
  }
  for (int32_t ty = (int32_t)clip.y0; ty < y_end; ty += 32) {
    const int32_t ty1 = y_end - ty < 32 ? y_end : ty + 32;
    for (int32_t tx = (int32_t)clip.x0; tx < x_end; tx += 32) {
      const int32_t tx1 = x_end - tx < 32 ? x_end : tx + 32;
      uint8_t tlights[RVN_SCENE_MAX_WORLD_LIGHTS];
      uint32_t tcount = 0;
      for (uint32_t i = 0; i < count; i++) {
        const struct projected_light *light = &lights[i];
        const int32_t lr = light->radius;
        if (light->x + lr > tx && light->x - lr + 1 < tx1 &&
            light->y + lr > ty && light->y - lr + 1 < ty1)
          tlights[tcount++] = (uint8_t)i;
      }
      if (tcount == 0) {
        const struct world_clip tile = {
          (uint32_t)tx, (uint32_t)ty, (uint32_t)tx1, (uint32_t)ty1
        };
        apply_world_ambient(fb, tile, ambient);
        continue;
      }
      const int32_t tw = tx1 - tx, th = ty1 - ty;
      uint32_t acc[32u * 32u * 3u];
      for (int32_t p = 0; p < th * tw * 3; p += 3) {
        acc[p] = ambient[0];
        acc[p + 1] = ambient[1];
        acc[p + 2] = ambient[2];
      }
      for (uint32_t i = 0; i < tcount; i++) {
        const struct projected_light *light = &lights[tlights[i]];
        const int32_t lx = light->x, ly = light->y;
        const int32_t lr = light->radius, r2 = light->radius_sq;
        const int32_t lx0 = lx - lr + 1 > tx ? lx - lr + 1 : tx;
        const int32_t lx1 = lx + lr < tx1 ? lx + lr : tx1;
        const int32_t ly0 = ly - lr + 1 > ty ? ly - lr + 1 : ty;
        const int32_t ly1 = ly + lr < ty1 ? ly + lr : ty1;
        for (int32_t y = ly0; y < ly1; y++) {
          const int32_t dy = y - ly, dy2 = dy * dy;
          const int32_t rem_r2 = r2 - dy2;
          if (rem_r2 <= 0)
            continue;
          int32_t span = (int32_t)sqrt((double)(rem_r2 - 1));
          if ((span + 1) * (span + 1) < rem_r2)
            span++;
          else if (span * span >= rem_r2)
            span--;
          const int32_t x0 = lx - span > lx0 ? lx - span : lx0;
          const int32_t x1 = lx + span + 1 < lx1 ? lx + span + 1 : lx1;
          if (x0 >= x1)
            continue;
          uint32_t *gain = acc + ((y - ty) * tw + (x0 - tx)) * 3;
          for (int32_t dx = x0 - lx; dx < x1 - lx; dx++, gain += 3) {
            const int32_t d2 = dx * dx + dy2;
            const uint32_t num = (uint32_t)(r2 - d2) * light->intensity;
            uint32_t fall = (uint32_t)(((uint64_t)num * light->recip_r2) >> 32);
            /* The floored reciprocal can underestimate by at most one. */
            fall += num - fall * (uint32_t)r2 >= (uint32_t)r2;
            gain[0] += round_u8_product(light->rgb[0] * fall);
            gain[1] += round_u8_product(light->rgb[1] * fall);
            gain[2] += round_u8_product(light->rgb[2] * fall);
          }
        }
      }
      const uint32_t *gain = acc;
      for (int32_t y = ty; y < ty1; y++) {
        uint8_t *px = fb->px + ((size_t)y * fb->w + (size_t)tx) * 4u;
        for (int32_t x = tx; x < tx1; x++, px += 4, gain += 3) {
          for (unsigned c = 0; c < 3; c++) {
            const uint32_t prod = px[c] * gain[c];
            px[c] = (uint8_t)(prod > 65025u ? 255u : round_u8_product(prod));
          }
        }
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
  const size_t count = (size_t)fb->w * fb->h;
  size_t i = 0;
#if defined(__SSE2__) || defined(__aarch64__)
  const uint8_t rgba[4] = {fade[0], fade[1], fade[2], 0};
  uint32_t fade32;
  memcpy(&fade32, rgba, sizeof fade32);
#endif
#if defined(__SSE2__)
  const __m128i zero = _mm_setzero_si128();
  const __m128i src_weight = _mm_set1_epi16((short)(255u - a));
  const __m128i fade_bytes = _mm_set1_epi32((int)fade32);
  const __m128i offset = _mm_add_epi16(
      _mm_mullo_epi16(_mm_unpacklo_epi8(fade_bytes, zero), _mm_set1_epi16((short)a)),
      _mm_set1_epi16(128));
  const __m128i alpha_mask = _mm_set1_epi32(-16777216);
  for (; count - i >= 4u; i += 4, px += 16) {
    const __m128i src = _mm_loadu_si128((const __m128i *)(const void *)px);
    __m128i lo = _mm_add_epi16(offset,
        _mm_mullo_epi16(_mm_unpacklo_epi8(src, zero), src_weight));
    __m128i hi = _mm_add_epi16(offset,
        _mm_mullo_epi16(_mm_unpackhi_epi8(src, zero), src_weight));
    /* For 8-bit blends, (x + (x >> 8)) >> 8 divides the biased sum by 255. */
    lo = _mm_srli_epi16(_mm_add_epi16(lo, _mm_srli_epi16(lo, 8)), 8);
    hi = _mm_srli_epi16(_mm_add_epi16(hi, _mm_srli_epi16(hi, 8)), 8);
    const __m128i rgb = _mm_packus_epi16(lo, hi);
    _mm_storeu_si128((__m128i *)(void *)px,
        _mm_or_si128(_mm_and_si128(alpha_mask, src), _mm_andnot_si128(alpha_mask, rgb)));
  }
#elif defined(__aarch64__)
  const uint8_t mask_bytes[4] = {0, 0, 0, 255};
  uint32_t mask32;
  memcpy(&mask32, mask_bytes, sizeof mask32);
  const uint8x16_t alpha_mask = vreinterpretq_u8_u32(vdupq_n_u32(mask32));
  const uint8x8_t src_weight = vdup_n_u8((uint8_t)(255u - a));
  const uint8x8_t fade_bytes = vreinterpret_u8_u32(vdup_n_u32(fade32));
  const uint16x8_t offset = vaddq_u16(vmull_u8(fade_bytes, vdup_n_u8((uint8_t)a)),
                                        vdupq_n_u16(128));
  for (; count - i >= 4u; i += 4, px += 16) {
    const uint8x16_t src = vld1q_u8(px);
    const uint16x8_t lo = vmlal_u8(offset, vget_low_u8(src), src_weight);
    const uint16x8_t hi = vmlal_u8(offset, vget_high_u8(src), src_weight);
    const uint8x16_t rgb = vcombine_u8(
        vshrn_n_u16(vaddq_u16(lo, vshrq_n_u16(lo, 8)), 8),
        vshrn_n_u16(vaddq_u16(hi, vshrq_n_u16(hi, 8)), 8));
    vst1q_u8(px, vbslq_u8(alpha_mask, src, rgb));
  }
#endif
  for (; i < count; i++, px += 4)
    for (unsigned c = 0; c < 3; c++)
      px[c] = (uint8_t)((px[c] * (255u - a) + fade[c] * a + 127u) / 255u);
}

static inline uint8_t clamp_pct(uint8_t pct)
{
  return pct > 100u ? 100u : pct;
}

static float z_anchor(const struct rvn_world_sprite *sp,
                      const struct rvn_world_view *v, float bias)
{
  return bias - 0.8660254f *
      (float)((int64_t)sp->x - v->cam_x + (int64_t)sp->y - v->cam_y) -
      0.5773503f * (float)((int64_t)sp->z - v->cam_z);
}

enum world_3d_pass {
  WORLD_3D_OPAQUE, WORLD_3D_SHADOW, WORLD_3D_ADDITIVE, WORLD_3D_ALPHA,
  WORLD_3D_PREMUL_ADD, WORLD_3D_PREMUL_OVER
};

struct sprite_proj {
  const struct rvn_world_sprite *sp;
  int64_t dst_x0, dst_y0, x0, y0, x1, y1;
  float za;
  uint8_t kind; /* 0=opaque, 1=shadow, 2=additive, 3=alpha */
};

static inline void draw_sprite_3d_pixel(const struct rvn_world_sprite *sp,
                                        enum world_3d_pass pass, float za,
                                        const uint8_t tint[3], size_t p,
                                        const uint8_t *src, uint8_t *dst,
                                        float *z, int8_t *norm, uint8_t *lit)
{
  const unsigned a = src[3];
  if (a == 0)
    return;
  if (pass == WORLD_3D_SHADOW) {
    if (*lit == 1u && *z < 1e20f &&
        fabsf(*z - za) <= 32.0f) {
      const float factor = 1.0f - 0.58f * (float)a / 255.0f;
      for (unsigned c = 0; c < 3; c++)
        dst[c] = (uint8_t)((float)dst[c] * factor);
    }
    return;
  }

  float z_sc = za - 2.0f;
  if (pass >= WORLD_3D_ADDITIVE) {
    if (sp->flags & RVN_SPRITE_FLAG_NO_ZTEST) {
      z_sc = -1e20f;
    } else if (sp->actor_depth) {
      if (sp->actor_depth[p] >= 1e20f)
        return;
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
      return;
    z_sc = za + (float)((int32_t)zp - sp->regz);
  } else if (sp->actor_depth) {
    if (sp->actor_depth[p] >= 1e20f)
      return;
    z_sc = za + sp->actor_depth[p] - (pass == WORLD_3D_OPAQUE ? 4.5f : 0.0f);
  }
  if (!(sp->flags & RVN_SPRITE_FLAG_NO_ZTEST) && !(z_sc <= *z))
    return;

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
      if (pass == WORLD_3D_ADDITIVE || pass == WORLD_3D_PREMUL_ADD) {
        const unsigned value = dst[c] + (sc * a + 127u) / 255u;
        dst[c] = (uint8_t)(value > 255u ? 255u : value);
      } else {
        dst[c] = (uint8_t)((sc * a + dst[c] * (255u - a) + 127u) / 255u);
      }
    }
    if (pass == WORLD_3D_PREMUL_OVER)
      dst[3] = (uint8_t)(a + (dst[3] * (255u - a) + 127u) / 255u);
    else if (pass != WORLD_3D_PREMUL_ADD)
      dst[3] = 255u;
  }
  if (pass == WORLD_3D_OPAQUE && a >= 128u) {
    *z = z_sc;
    if (!sp->zbuf && sp->actor_depth && sp->actor_normals)
      memcpy(norm, sp->actor_normals + p * 3u, 3u);
    else if (*lit == 2u)
      memset(norm, 0, 3u);
    *lit = (sp->flags & RVN_SPRITE_FLAG_ACTOR3D) ? 2u : 1u;
  }
}

static inline void blend_opaque_sprite_pixel(const uint8_t *src, uint8_t *dst,
                                             unsigned a)
{
  if (a == 255u) {
    uint32_t px32;
    memcpy(&px32, src, 4);
    memcpy(dst, &px32, 4);
  } else {
    for (unsigned c = 0; c < 3; c++)
      dst[c] = (uint8_t)((src[c] * a + dst[c] * (255u - a) + 127u) / 255u);
    dst[3] = 255u;
  }
}

static int project_sprite_3d(struct sprite_proj *pr, struct world_clip clip,
                             int64_t sx, int64_t sy, int shift,
                             const struct rvn_world_sprite *sp, float za,
                             enum world_3d_pass kind)
{
  if (kind == WORLD_3D_SHADOW) {
    sx += 4 >> shift;
    sy += 2 >> shift;
  }
  const int64_t dst_x0 = sx - world_zoom(sp->regx, shift);
  const int64_t dst_y0 = sy - world_zoom(sp->regy, shift);
  const int64_t dst_w = ((int64_t)(sp->w - 1u) >> shift) + 1;
  const int64_t dst_h = ((int64_t)(sp->h - 1u) >> shift) + 1;
  const int64_t x0 = dst_x0 < clip.x0 ? clip.x0 : dst_x0;
  const int64_t y0 = dst_y0 < clip.y0 ? clip.y0 : dst_y0;
  const int64_t x1 = dst_x0 + dst_w > clip.x1 ? clip.x1 : dst_x0 + dst_w;
  const int64_t y1 = dst_y0 + dst_h > clip.y1 ? clip.y1 : dst_y0 + dst_h;
  if (x0 >= x1 || y0 >= y1)
    return 0;
  *pr = (struct sprite_proj){sp, dst_x0, dst_y0, x0, y0, x1, y1, za, (uint8_t)kind};
  return 1;
}

static void draw_sprite_3d_proj(struct rvn_frame *fb,
                                 const struct rvn_world_view *v,
                                 struct world_clip clip,
                                 const struct sprite_proj *pr,
                                 float *zbuf_px, int8_t *norm_px,
                                 uint8_t *lit_mask, enum world_3d_pass pass)
{
  const int64_t y0 = pr->y0 < clip.y0 ? clip.y0 : pr->y0;
  const int64_t y1 = pr->y1 > clip.y1 ? clip.y1 : pr->y1;
  if (y0 >= y1)
    return;

  const struct rvn_world_sprite *sp = pr->sp;
  const int shift = v->zoom_shift;
  const int64_t x0 = pr->x0, x1 = pr->x1;
  const float za = pr->za;
  const uint8_t tint[3] = { sp->tint_r, sp->tint_g, sp->tint_b };
  const int fast_opaque = shift == 0 && pass == WORLD_3D_OPAQUE &&
      !(sp->flags & (RVN_SPRITE_FLAG_TINT | RVN_SPRITE_FLAG_NO_ZTEST));
  const uint8_t lit_value = (sp->flags & RVN_SPRITE_FLAG_ACTOR3D) ? 2u : 1u;
  const size_t width = (size_t)(x1 - x0);
  const size_t src_x0 = (size_t)((x0 - pr->dst_x0) << shift);
  /* Preserve depth rounding at ties with the generic opaque path. */
  for (int64_t py = y0; py < y1; py++) {
    const size_t src_y = (size_t)((py - pr->dst_y0) << shift);
    const size_t src_base = src_y * sp->w + src_x0;
    const size_t dst_base = (size_t)py * fb->w + (size_t)x0;
    uint8_t *dst = fb->px + dst_base * 4u;
    float *z_row = zbuf_px + dst_base;
    int8_t *norm_row = norm_px + dst_base * 3u;
    uint8_t *lit_row = lit_mask + dst_base;
    if (fast_opaque && sp->zbuf) {
      const uint16_t *depth = sp->zbuf + src_base;
      const uint8_t *src = sp->rgba + src_base * 4u;
      for (size_t x = 0; x < width; x++, src += 4, dst += 4, norm_row += 3) {
        const unsigned a = src[3];
        const uint16_t zp = depth[x];
        if (a == 0 || zp == 0x7f7fu || zp >= 0xfe00u)
          continue;
        const float z_sc = za + (float)((int32_t)zp - sp->regz);
        if (!(z_sc <= z_row[x]))
          continue;
        blend_opaque_sprite_pixel(src, dst, a);
        if (a >= 128u) {
          z_row[x] = z_sc;
          if (lit_row[x] == 2u)
            memset(norm_row, 0, 3u);
          lit_row[x] = lit_value;
        }
      }
    } else if (fast_opaque && sp->actor_depth && sp->actor_normals) {
      const float *depth = sp->actor_depth + src_base;
      const int8_t *normal = sp->actor_normals + src_base * 3u;
      const uint8_t *src = sp->rgba + src_base * 4u;
      for (size_t x = 0; x < width;
           x++, src += 4, dst += 4, normal += 3, norm_row += 3) {
        const unsigned a = src[3];
        const float zp = depth[x];
        if (a == 0 || zp >= 1e20f)
          continue;
        const float z_sc = za + zp - 4.5f;
        if (!(z_sc <= z_row[x]))
          continue;
        blend_opaque_sprite_pixel(src, dst, a);
        if (a >= 128u) {
          z_row[x] = z_sc;
          memcpy(norm_row, normal, 3u);
          lit_row[x] = lit_value;
        }
      }
    } else if (shift == 0) {
      size_t p = src_base;
      const uint8_t *src = sp->rgba + p * 4u;
      for (int64_t px = x0; px < x1;
           ++px, src += 4, dst += 4, ++z_row, norm_row += 3, ++lit_row, ++p)
        draw_sprite_3d_pixel(sp, pass, za, tint, p, src, dst, z_row, norm_row, lit_row);
    } else {
      for (size_t x = 0; x < width; ++x) {
        const size_t p = src_base + (x << shift);
        draw_sprite_3d_pixel(sp, pass, za, tint, p, sp->rgba + p * 4u,
                             dst + x * 4u, z_row + x, norm_row + x * 3u, lit_row + x);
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

static float world_z_gradient_smooth(const float *zbuf_px, uint32_t w,
                                     uint32_t px, uint32_t py,
                                     struct world_clip clip, int horizontal,
                                     float inv_scale, float fallback)
{
  const size_t idx = (size_t)py * w + px;
  const float z = zbuf_px[idx];
  float num = 0.0f, den = 0.0f;
  const size_t stride = horizontal ? 1u : w;
  const uint32_t pos = horizontal ? px : py;
  const uint32_t lo = horizontal ? clip.x0 : clip.y0;
  const uint32_t hi = horizontal ? clip.x1 : clip.y1;
  if (pos >= lo + 3u && pos + 3u < hi) {
    {
      const size_t step = stride;
      const float zp = zbuf_px[idx - step];
      const float zn = zbuf_px[idx + step];
      const int prev = fabsf(zp - z) <= 10.0f;
      const int next = fabsf(zn - z) <= 10.0f;
      if (prev && next) {
        num += (zn - zp);
        den += 2.0f;
      } else if (next) {
        num += (zn - z);
        den += 1.0f;
      } else if (prev) {
        num += (z - zp);
        den += 1.0f;
      }
    }
    {
      const size_t step = stride * 2u;
      const float zp = zbuf_px[idx - step];
      const float zn = zbuf_px[idx + step];
      const int prev = fabsf(zp - z) <= 20.0f;
      const int next = fabsf(zn - z) <= 20.0f;
      if (prev && next) {
        num += (zn - zp) * 2.0f;
        den += 8.0f;
      } else if (next) {
        num += (zn - z) * 2.0f;
        den += 4.0f;
      } else if (prev) {
        num += (z - zp) * 2.0f;
        den += 4.0f;
      }
    }
    {
      const size_t step = stride * 3u;
      const float zp = zbuf_px[idx - step];
      const float zn = zbuf_px[idx + step];
      const int prev = fabsf(zp - z) <= 30.0f;
      const int next = fabsf(zn - z) <= 30.0f;
      if (prev && next) {
        num += (zn - zp) * 3.0f;
        den += 18.0f;
      } else if (next) {
        num += (zn - z) * 3.0f;
        den += 9.0f;
      } else if (prev) {
        num += (z - zp) * 3.0f;
        den += 9.0f;
      }
    }
  } else {
    for (uint32_t k = 1; k <= 3; k++) {
      const size_t step = stride * k;
      const float thresh = 10.0f * (float)k;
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
  }
  return den > 0.0f ? (num / den) * inv_scale : fallback;
}

struct active_light {
  float x, y, z, inv_r, radius_sq, rgb[3], actor_rgb[3], int_scale;
};

struct light_bounds {
  int64_t bx0, by0, bx1, by1;
};

struct light3d_ctx {
  uint32_t w, h;
  float half_w, half_h, scale, inv_scale, bias;
  float cam_x, cam_y, cam_z;
  float amb_r, amb_g, amb_b, actor_base[3], key_gain_base;
  uint32_t amb_256[3];
  float dfloor, drange, sun_scaled[3];
  int sun_enable;
  float sun_dx, sun_dy, sun_dz, gcap;
  int tiled;
  int fast_lighting;
  uint8_t rim_pct, ao_pct, fog_enable, fog_r, fog_g, fog_b, fog_density;
  struct world_clip clip;
  uint8_t *fb_px;
  const float *zbuf_px;
  const int8_t *norm_px;
  const uint8_t *lit_mask;
  const struct active_light *lights;
  const struct light_bounds *bounds;
  uint32_t light_count;
};

static inline float fast_rsqrtf(float x)
{
#if defined(__SSE__)
  float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
  y *= 1.5f - 0.5f * x * y * y;
  return y;
#elif defined(__aarch64__)
  float32x2_t vx = vdup_n_f32(x);
  float32x2_t y = vrsqrte_f32(vx);
  y = vmul_f32(y, vrsqrts_f32(vmul_f32(vx, y), y));
  return vget_lane_f32(y, 0);
#else
  return 1.0f / sqrtf(x);
#endif
}

static inline float actor_specular(float nx, float ny, float nz,
                                   float hx, float hy, float hz, int fast)
{
  const float hlen2 = hx * hx + hy * hy + hz * hz;
  if (hlen2 <= 0.0f)
    return 0.0f;
  const float inv_h = fast ? fast_rsqrtf(hlen2) : 1.0f / sqrtf(hlen2);
  const float nh = fminf(1.0f, fmaxf(0.0f, (nx * hx + ny * hy + nz * hz) * inv_h));
  const float nh2 = nh * nh;
  const float nh4 = nh2 * nh2;
  return nh4 * nh4;
}

struct light_sample {
  float lx, ly, lz, inv_d, dot, t;
};

static inline int sample_point_light(const struct active_light *light,
                                      float wx, float wy, float wz,
                                      float nx, float ny, float nz,
                                      struct light_sample *sample, int fast)
{
  const float lx = light->x - wx;
  const float ly = light->y - wy;
  const float lz = light->z - wz;
  const float d2 = lx * lx + ly * ly + lz * lz;
  if (d2 >= light->radius_sq)
    return 0;
  float dist = 0.0f, dot = 0.0f, inv_d = 0.0f;
  if (d2 > 0.0f) {
    inv_d = fast ? fast_rsqrtf(d2) : 1.0f / sqrtf(d2);
    dist = d2 * inv_d;
    dot = (nx * lx + ny * ly + nz * lz) * inv_d;
  }
  *sample = (struct light_sample){
    lx, ly, lz, inv_d, dot, 1.0f - dist * light->inv_r
  };
  return 1;
}

static inline float accumulate_actor_light(const struct active_light *light,
                                            float t, float dot, float acc[3])
{
  const float atten = t * (0.35f + 0.65f * t);
  const float diff = 0.20f + 0.80f * fmaxf(0.0f, dot);
  const float gain = light->int_scale * atten * diff * 1.15f;
  for (unsigned c = 0; c < 3; c++)
    acc[c] += light->actor_rgb[c] * gain;
  return atten;
}

static inline float depth_edge_occlusion(float center, float neighbor)
{
  const float dz = center - neighbor;
  return neighbor < 1e20f && dz > 2.0f && dz < 36.0f
      ? fminf(1.0f, (dz - 2.0f) / 18.0f) * 0.25f : 0.0f;
}

static float depth_edge_gain(const struct light3d_ctx *ctx, uint32_t px,
                             uint32_t py, size_t idx)
{
  const struct world_clip clip = ctx->clip;
  const float *z = ctx->zbuf_px;
  const float center = z[idx];
  float occ = 0.0f;
  if (px > clip.x0)
    occ += depth_edge_occlusion(center, z[idx - 1u]);
  if (px + 1u < clip.x1)
    occ += depth_edge_occlusion(center, z[idx + 1u]);
  if (py > clip.y0)
    occ += depth_edge_occlusion(center, z[idx - ctx->w]);
  if (py + 1u < clip.y1)
    occ += depth_edge_occlusion(center, z[idx + ctx->w]);
  occ = fminf(1.0f, fmaxf(0.0f, occ));
  return 1.0f - occ * ((float)ctx->ao_pct / 100.0f) * 0.42f;
}

static void eval_pixel_lighting_gain(const struct light3d_ctx *ctx,
                                     uint32_t px, uint32_t py,
                                     const uint8_t *tlights, uint32_t lcount,
                                     int is_actor3d, float out_gain[3])
{
  const uint32_t w = ctx->w;
  const size_t idx = (size_t)py * w + px;
  const int tiled = ctx->tiled;
  const int use_ao = tiled && ctx->ao_pct > 0 && !is_actor3d;
  if (!is_actor3d && lcount == 0 && !ctx->sun_enable) {
    const float ao = use_ao ? depth_edge_gain(ctx, px, py, idx) : 1.0f;
    out_gain[0] = ctx->amb_r * ao;
    out_gain[1] = ctx->amb_g * ao;
    out_gain[2] = ctx->amb_b * ao;
    return;
  }

  const struct world_clip clip = ctx->clip;
  const float *zbuf_px = ctx->zbuf_px;
  const int fast = ctx->fast_lighting;
  const float dx_s = ((float)px - ctx->half_w) * ctx->scale;
  const float dy_s = ((float)py - ctx->half_h) * ctx->scale;
  const float dz_c = zbuf_px[idx] - ctx->bias;
  const float u = 0.5f * dy_s - 0.8660254f * dz_c;
  const float wx = ctx->cam_x + 0.5f * (u + dx_s);
  const float wy = ctx->cam_y + 0.5f * (u - dx_s);
  const float wz = ctx->cam_z + 0.5f * u - dy_s;
  const int8_t *normal = ctx->norm_px + idx * 3u;
  float nx, ny, nz;
  if (normal[0] || normal[1] || normal[2]) {
    nx = (float)normal[0];
    ny = (float)normal[1];
    nz = (float)normal[2];
  } else {
    const float gx = tiled ? world_z_gradient_smooth(zbuf_px, w, px, py,
        clip, 1, ctx->inv_scale, 0.0f) : world_z_gradient(zbuf_px, idx, 1u,
        px > clip.x0, px + 1u < clip.x1, ctx->scale, 0.0f);
    const float gy = tiled ? world_z_gradient_smooth(zbuf_px, w, px, py,
        clip, 0, ctx->inv_scale, -1.7320508f) : world_z_gradient(zbuf_px, idx, w,
        py > clip.y0, py + 1u < clip.y1, ctx->scale, -1.7320508f);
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
  const float nlen2 = nx * nx + ny * ny + nz * nz;
  if (nlen2 > 0.0f) {
    const float inv = fast ? fast_rsqrtf(nlen2) : 1.0f / sqrtf(nlen2);
    nx *= inv;
    ny *= inv;
    nz *= inv;
  }
  const float dfloor = ctx->dfloor, drange = ctx->drange;
  float acc[3];
  if (is_actor3d) {
    /* Direct3D directional character key light preserves 3D fold shading and ivory albedo. */
    const float kdot = fmaxf(0.0f, nx * -0.38f + ny * -0.42f + nz * 0.824f);
    const float key_gain = ctx->key_gain_base * (0.14f + 0.86f * kdot);
    acc[0] = ctx->actor_base[0] + key_gain * 1.00f;
    acc[1] = ctx->actor_base[1] + key_gain * 0.96f;
    acc[2] = ctx->actor_base[2] + key_gain * 0.90f;
    if (tiled) {
      const float spec_k = actor_specular(nx, ny, nz,
          -0.38f + 0.6124f, -0.42f + 0.6124f, 0.824f + 0.5f, fast) *
          ctx->key_gain_base * 0.24f;
      acc[0] += spec_k * 1.00f;
      acc[1] += spec_k * 0.96f;
      acc[2] += spec_k * 0.90f;
    }
    if (ctx->rim_pct > 0) {
      const float nv = fmaxf(0.0f, nx * 0.6124f + ny * 0.6124f + nz * 0.5f);
      const float inv_nv = 1.0f - nv;
      const float rim = inv_nv * inv_nv * inv_nv * ((float)ctx->rim_pct / 100.0f) * 0.65f;
      acc[0] += rim * (0.55f + 0.45f * ctx->amb_r);
      acc[1] += rim * (0.55f + 0.45f * ctx->amb_g);
      acc[2] += rim * (0.60f + 0.40f * ctx->amb_b);
    }
  } else {
    acc[0] = ctx->amb_r;
    acc[1] = ctx->amb_g;
    acc[2] = ctx->amb_b;
    if (ctx->sun_enable) {
      const float diff = dfloor + drange * fmaxf(0.0f,
          nx * ctx->sun_dx + ny * ctx->sun_dy + nz * ctx->sun_dz);
      for (unsigned c = 0; c < 3; c++)
        acc[c] += ctx->sun_scaled[c] * diff;
    }
  }
  if (is_actor3d) {
    if (tiled) {
      for (uint32_t i = 0; i < lcount; i++) {
        const struct active_light *light = &ctx->lights[tlights[i]];
        struct light_sample sample;
        if (!sample_point_light(light, wx, wy, wz, nx, ny, nz, &sample, fast))
          continue;
        const float atten = accumulate_actor_light(light, sample.t, sample.dot, acc);
        if (sample.dot > 0.0f) {
          const float spec_l = actor_specular(nx, ny, nz,
              sample.lx * sample.inv_d + 0.6124f, sample.ly * sample.inv_d + 0.6124f,
              sample.lz * sample.inv_d + 0.5f, fast) * light->int_scale * atten * 0.32f;
          for (unsigned c = 0; c < 3; c++)
            acc[c] += light->actor_rgb[c] * spec_l;
        }
      }
    } else {
      for (uint32_t i = 0; i < lcount; i++) {
        const struct active_light *light = &ctx->lights[i];
        struct light_sample sample;
        if (!sample_point_light(light, wx, wy, wz, nx, ny, nz, &sample, fast))
          continue;
        accumulate_actor_light(light, sample.t, sample.dot, acc);
      }
    }
  } else if (tiled) {
    for (uint32_t i = 0; i < lcount; i++) {
      const struct active_light *light = &ctx->lights[tlights[i]];
      struct light_sample sample;
      if (!sample_point_light(light, wx, wy, wz, nx, ny, nz, &sample, fast))
        continue;
      const float t = sample.t;
      const float atten = t * t * (1.75f - 0.75f * t);
      const float diff = dfloor + drange * fmaxf(0.0f, sample.dot);
      const float gain = light->int_scale * atten * diff * 1.95f;
      for (unsigned c = 0; c < 3; c++)
        acc[c] += light->rgb[c] * gain;
    }
  } else {
    for (uint32_t i = 0; i < lcount; i++) {
      const struct active_light *light = &ctx->lights[i];
      struct light_sample sample;
      if (!sample_point_light(light, wx, wy, wz, nx, ny, nz, &sample, fast))
        continue;
      const float t = sample.t;
      const float atten = t * t * (0.20f + 0.80f * t);
      const float diff = dfloor + drange * fmaxf(0.0f, sample.dot);
      const float gain = light->int_scale * atten * diff * 1.72f;
      for (unsigned c = 0; c < 3; c++)
        acc[c] += light->rgb[c] * gain;
    }
  }
  for (unsigned c = 0; c < 3; c++) {
    float gain = acc[c];
    if (is_actor3d) {
      if (gain > 0.88f)
        gain = fminf(1.12f, 0.88f + (gain - 0.88f) * 0.42f);
    } else if (tiled) {
      if (gain > 1.40f)
        gain = fminf(ctx->gcap, 1.40f + (gain - 1.40f) * 0.55f);
    } else if (gain > 1.0f) {
      gain = fminf(1.28f, 1.0f + (gain - 1.0f) * 0.28f);
    }
    out_gain[c] = gain;
  }
  if (use_ao) {
    const float ao = depth_edge_gain(ctx, px, py, idx);
    for (unsigned c = 0; c < 3; c++)
      out_gain[c] *= ao;
  }
}

static inline uint32_t lighting_gain_256(float gain)
{
  return (uint32_t)fminf(1024.0f, fmaxf(0.0f, gain * 256.0f + 0.5f));
}

static void eval_pixel_lighting_256(const struct light3d_ctx *ctx,
                                    uint32_t px, uint32_t py,
                                    const uint8_t *tlights, uint32_t tcount,
                                    int is_actor3d, uint32_t out_g256[3])
{
  float gain[3];
  eval_pixel_lighting_gain(ctx, px, py, tlights, tcount, is_actor3d, gain);
  for (unsigned c = 0; c < 3; c++)
    out_g256[c] = lighting_gain_256(gain[c]);
}

static inline void apply_dithered_lighting(uint8_t *dst, const uint32_t gain[3],
                                           uint32_t bayer)
{
  for (unsigned c = 0; c < 3; c++) {
    const uint32_t value = (dst[c] * gain[c] + bayer) >> 8;
    dst[c] = (uint8_t)(value > 255u ? 255u : value);
  }
}

static void light3d_process_rows(const struct light3d_ctx *ctx,
                                 uint32_t y0, uint32_t y1)
{
  const uint32_t w = ctx->w;
  const struct world_clip clip = ctx->clip;
  if (ctx->tiled) {
    const uint8_t fog_rgb[3] = {ctx->fog_r, ctx->fog_g, ctx->fog_b};
    const float fog_density = ctx->fog_enable ? (float)ctx->fog_density / 100.0f : 0.0f;
    static const uint32_t k_bayer4x4[16] = {
       0u,  8u,  2u, 10u,
      12u,  4u, 14u,  6u,
       3u, 11u,  1u,  9u,
      15u,  7u, 13u,  5u
    };
    uint32_t ty1;
    for (uint32_t ty = y0; ty < y1; ty = ty1) {
      ty1 = y1 - ty < 32u ? y1 : ty + 32u;
      for (uint32_t tx = clip.x0; tx < clip.x1; tx += 32u) {
        const uint32_t tx1 = clip.x1 - tx < 32u ? clip.x1 : tx + 32u;
        uint8_t tlights[RVN_SCENE_MAX_WORLD_LIGHTS];
        uint32_t tcount = 0;
        for (uint32_t i = 0; i < ctx->light_count; i++) {
          if (ctx->bounds[i].bx1 >= (int64_t)tx && ctx->bounds[i].bx0 < (int64_t)tx1 &&
              ctx->bounds[i].by1 >= (int64_t)ty && ctx->bounds[i].by0 < (int64_t)ty1)
            tlights[tcount++] = (uint8_t)i;
        }
        const int ambient_only = tcount == 0 && !ctx->sun_enable &&
                                 ctx->ao_pct == 0 && !ctx->fog_enable;
        for (uint32_t py = ty; py < ty1; py++) {
          const uint32_t bayer_row = (py & 3u) << 2;
          const size_t row_start = (size_t)py * w + tx;
          const uint8_t *lit_row = ctx->lit_mask + row_start;
          const float *z_row = ctx->zbuf_px + row_start;
          uint8_t *dst = ctx->fb_px + row_start * 4u;
          for (uint32_t px = tx; px < tx1; px++, lit_row++, z_row++, dst += 4) {
            const uint8_t lm = *lit_row;
            if ((lm != 1u && lm != 2u) || !(*z_row < 1e20f))
              continue;
            const uint32_t bayer = k_bayer4x4[bayer_row | (px & 3u)] * 16u + 8u;
            if (ambient_only && lm == 1u) {
              apply_dithered_lighting(dst, ctx->amb_256, bayer);
            } else {
              uint32_t gain[3];
              eval_pixel_lighting_256(ctx, px, py, tlights, tcount, lm == 2u, gain);
              apply_dithered_lighting(dst, gain, bayer);
            }
            if (fog_density > 0.0f) {
              const float dz_c = *z_row - ctx->bias;
              const float depth_far = fmaxf(0.0f, (dz_c + 120.0f) / 760.0f);
              const float f = fminf(0.45f, depth_far * depth_far * fog_density);
              if (f > 0.0f) {
                for (unsigned c = 0; c < 3; c++) {
                  const float value = dst[c] + f * ((float)fog_rgb[c] - dst[c]);
                  dst[c] = (uint8_t)fminf(255.0f, fmaxf(0.0f, value));
                }
              }
            }
          }
        }
      }
    }
    return;
  }
  for (uint32_t py = y0; py < y1; py++) {
    for (uint32_t px = clip.x0; px < clip.x1; px++) {
      const size_t idx = (size_t)py * w + px;
      const uint8_t lm = ctx->lit_mask[idx];
      if ((lm != 1u && lm != 2u) || !(ctx->zbuf_px[idx] < 1e20f))
        continue;
      float gain[3];
      eval_pixel_lighting_gain(ctx, px, py, NULL, ctx->light_count, lm == 2u, gain);
      uint8_t *dst = ctx->fb_px + idx * 4u;
      for (unsigned c = 0; c < 3; c++) {
        const float value = (float)dst[c] * gain[c];
        dst[c] = (uint8_t)fminf(255.0f, value);
      }
    }
  }
}

static void light3d_shutdown_pool(void)
{
  if (world_scratch.worker_count > 0) {
    SDL_LockMutex(world_scratch.mu);
    world_scratch.stop = 1;
    SDL_CondBroadcast(world_scratch.cv_work);
    SDL_UnlockMutex(world_scratch.mu);
    for (uint32_t i = 0; i < world_scratch.worker_count; ++i) {
      SDL_WaitThread(world_scratch.threads[i], NULL);
      world_scratch.threads[i] = NULL;
    }
    world_scratch.worker_count = 0;
  }
  if (world_scratch.cv_done)
    SDL_DestroyCond(world_scratch.cv_done);
  if (world_scratch.cv_work)
    SDL_DestroyCond(world_scratch.cv_work);
  if (world_scratch.mu)
    SDL_DestroyMutex(world_scratch.mu);
  world_scratch.cv_done = world_scratch.cv_work = NULL;
  world_scratch.mu = NULL;
}

static void free_world_scratch(void)
{
  light3d_shutdown_pool();
  free(world_scratch.zbuf);
  free(world_scratch.norm);
  free(world_scratch.lit);
  free(world_scratch.vfx_premul);
  free(world_scratch.gpu_depth);
  free(world_scratch.gpu_norm);
  free(world_scratch.order);
  free(world_scratch.sprite_sort_order);
  free(world_scratch.sprite_sort_tmp);
  free(world_scratch.sec_order);
  free(world_scratch.mark_order);
  free(world_scratch.mark_tmp);
  free(world_scratch.proj);
  free(world_scratch.bloom_a);
  free(world_scratch.bloom_b);
  memset(&world_scratch, 0, sizeof world_scratch);
}

/* Called with mu held. Execute each claimed band outside the lock. */
static void light3d_run_job(void)
{
  while (world_scratch.next_y < world_scratch.end_y) {
    const uint32_t y0 = world_scratch.next_y;
    const uint32_t end_y = world_scratch.end_y;
    const uint32_t step = world_scratch.job_step;
    const uint32_t y1 = end_y - y0 < step ? end_y : y0 + step;
    world_scratch.next_y = y1;
    SDL_UnlockMutex(world_scratch.mu);
    world_scratch.job_fn(world_scratch.job_ctx, y0, y1);
    SDL_LockMutex(world_scratch.mu);
  }
}

static int light3d_worker(void *unused)
{
  uint64_t seen_gen = 0;
  (void)unused;
  SDL_LockMutex(world_scratch.mu);
  for (;;) {
    while (!world_scratch.stop && seen_gen == world_scratch.job_gen)
      SDL_CondWait(world_scratch.cv_work, world_scratch.mu);
    if (world_scratch.stop)
      break;
    seen_gen = world_scratch.job_gen;
    if (world_scratch.next_y < world_scratch.end_y) {
      ++world_scratch.active_workers;
      light3d_run_job();
      if (--world_scratch.active_workers == 0)
        SDL_CondSignal(world_scratch.cv_done);
    }
  }
  SDL_UnlockMutex(world_scratch.mu);
  return 0;
}

static void light3d_init_pool(void)
{
  world_scratch.pool_inited = 1;
  const int cpus = SDL_GetCPUCount();
  const int nworkers = cpus < 1 ? 0 : (cpus > 6 ? 6 : cpus) - 1;
  if (nworkers == 0)
    return;

  world_scratch.mu = SDL_CreateMutex();
  world_scratch.cv_work = SDL_CreateCond();
  world_scratch.cv_done = SDL_CreateCond();
  if (!world_scratch.mu || !world_scratch.cv_work || !world_scratch.cv_done) {
    light3d_shutdown_pool();
    return;
  }
  for (int i = 0; i < nworkers; ++i) {
    SDL_Thread *thread = SDL_CreateThread(light3d_worker, "rvn-light3d", NULL);
    if (!thread) {
      light3d_shutdown_pool();
      return;
    }
    world_scratch.threads[world_scratch.worker_count++] = thread;
  }
}

static void world_pool_run(void (*fn)(void *, uint32_t, uint32_t), void *ctx,
                           uint32_t y0, uint32_t y1, uint32_t step)
{
  if (y1 - y0 > step && !world_scratch.pool_inited)
    light3d_init_pool();
  if (world_scratch.worker_count == 0 || y1 - y0 <= step) {
    fn(ctx, y0, y1);
    return;
  }

  SDL_LockMutex(world_scratch.mu);
  world_scratch.job_fn = fn;
  world_scratch.job_ctx = ctx;
  world_scratch.job_step = step;
  world_scratch.next_y = y0;
  world_scratch.end_y = y1;
  ++world_scratch.job_gen;
  SDL_CondBroadcast(world_scratch.cv_work);
  light3d_run_job();
  while (world_scratch.active_workers > 0)
    SDL_CondWait(world_scratch.cv_done, world_scratch.mu);
  world_scratch.job_fn = NULL;
  world_scratch.job_ctx = NULL;
  SDL_UnlockMutex(world_scratch.mu);
}

static void light3d_band_trampoline(void *ctx, uint32_t y0, uint32_t y1)
{
  light3d_process_rows((const struct light3d_ctx *)ctx, y0, y1);
}

static void apply_world_lighting_3d(struct rvn_frame *fb,
                                    const struct rvn_world_view *v,
                                    const float *zbuf_px,
                                    const int8_t *norm_px,
                                    const uint8_t *lit_mask,
                                    float bias, float scale)
{
  const float ar = v->ambient_r / 255.0f;
  const float ag = v->ambient_g / 255.0f;
  const float ab = v->ambient_b / 255.0f;
  const float amb_lum = 0.299f * ar + 0.587f * ag + 0.114f * ab;
  const float base_lum = fmaxf(amb_lum, 0.10f);
  const float dfloor = v->diffuse_floor_pct > 0 ? v->diffuse_floor_pct / 100.0f : 0.22f;
  const float sun_scale = v->sun_gain_x100 > 0 ? (float)v->sun_gain_x100 / 100.0f : 1.0f;
  struct active_light lights[RVN_SCENE_MAX_WORLD_LIGHTS];
  struct light_bounds bounds[RVN_SCENE_MAX_WORLD_LIGHTS];
  struct light3d_ctx ctx = {
    .w = fb->w, .h = fb->h,
    .half_w = (float)(fb->w / 2u), .half_h = (float)(fb->h / 2u),
    .scale = scale, .inv_scale = 1.0f / scale, .bias = bias,
    .cam_x = (float)v->cam_x, .cam_y = (float)v->cam_y, .cam_z = (float)v->cam_z,
    .amb_r = ar, .amb_g = ag, .amb_b = ab,
    .amb_256 = {lighting_gain_256(ar), lighting_gain_256(ag), lighting_gain_256(ab)},
    .actor_base = {
      fmaxf(0.11f, 0.72f * base_lum + 0.28f * ar),
      fmaxf(0.11f, 0.72f * base_lum + 0.28f * ag),
      fmaxf(0.11f, 0.72f * base_lum + 0.28f * ab)
    },
    .key_gain_base = v->sun_enable ? 0.62f : 0.44f,
    .dfloor = dfloor, .drange = 1.0f - dfloor,
    .sun_scaled = {
      (v->sun_r / 255.0f) * sun_scale,
      (v->sun_g / 255.0f) * sun_scale,
      (v->sun_b / 255.0f) * sun_scale
    },
    .sun_enable = v->sun_enable,
    .sun_dx = v->sun_dx, .sun_dy = v->sun_dy, .sun_dz = v->sun_dz,
    .gcap = (float)v->gain_cap_x100 / 100.0f,
    .tiled = v->gain_cap_x100 > 0,
    .rim_pct = clamp_pct(v->rim_pct), .ao_pct = clamp_pct(v->ao_pct),
    .fog_enable = v->fog_enable,
    .fog_r = v->fog_r, .fog_g = v->fog_g, .fog_b = v->fog_b,
    .fog_density = clamp_pct(v->fog_density),
    /* Keep legacy gain quantization byte-exact. */
    .fast_lighting = v->rim_pct > 0 || (v->gain_cap_x100 > 0 &&
        (v->ao_pct > 0 || (v->fog_enable && v->fog_density > 0))),
    .clip = world_clip_rect(v, fb->w, fb->h),
    .fb_px = fb->px, .zbuf_px = zbuf_px, .norm_px = norm_px, .lit_mask = lit_mask,
    .lights = lights, .bounds = bounds
  };
  for (uint32_t i = 0; i < v->light_count; i++) {
    const struct rvn_world_light *light = &v->lights[i];
    if (!light->radius || !light->intensity)
      continue;
    const float radius = (float)light->radius;
    const uint32_t index = ctx.light_count++;
    struct active_light *active = &lights[index];
    *active = (struct active_light){
      .x = (float)light->x, .y = (float)light->y, .z = (float)light->z,
      .inv_r = 1.0f / radius, .radius_sq = radius * radius,
      .rgb = {light->r / 255.0f, light->g / 255.0f, light->b / 255.0f},
      .int_scale = light->intensity / 255.0f
    };
    const float llum = 0.299f * active->rgb[0] + 0.587f * active->rgb[1] +
                       0.114f * active->rgb[2];
    for (unsigned c = 0; c < 3; c++)
      active->actor_rgb[c] = 0.45f * active->rgb[c] + 0.55f * llum;
    if (ctx.tiled) {
      /* Use the source coordinates to retain integer projection precision. */
      int64_t lsx, lsy;
      project_world_xy(ctx.w, ctx.h, v, light->x, light->y, light->z, &lsx, &lsy);
      const int64_t rx = (int64_t)(1.45f * radius / scale) + 4;
      const int64_t ry = (int64_t)(1.28f * radius / scale) + 4;
      bounds[index] = (struct light_bounds){
        lsx - rx, lsy - ry, lsx + rx, lsy + ry
      };
    }
  }

  const struct world_clip clip = ctx.clip;
  const uint64_t area = (uint64_t)(clip.x1 - clip.x0) * (uint64_t)(clip.y1 - clip.y0);
  if (area >= 16384u && (ctx.light_count || ctx.sun_enable ||
                         ctx.ao_pct || ctx.fog_enable || ctx.rim_pct))
    world_pool_run(light3d_band_trampoline, &ctx, clip.y0, clip.y1, 32u);
  else
    light3d_process_rows(&ctx, clip.y0, clip.y1);
}

static int reserve_world_scratch(size_t count, size_t order_count, size_t proj_count)
{
  if (register_world_scratch_cleanup() != 0)
    return -1;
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
  if (proj_count > world_scratch.proj_cap) {
    struct sprite_proj *p = realloc(world_scratch.proj, proj_count * sizeof *p);
    if (!p) return -1;
    world_scratch.proj = p;
    world_scratch.proj_cap = proj_count;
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

static void fill_world_backdrop_rows(struct rvn_frame *fb, uint32_t frame,
                                     const struct rvn_world_view *v,
                                     struct world_clip clip,
                                     uint32_t y0, uint32_t y1)
{
  if (v->bg_effect_id != 1u) {
    const uint8_t bg[4] = {6u, 7u, 10u, 255u};
    uint32_t bg32;
    memcpy(&bg32, bg, sizeof bg32);
#if defined(__SSE2__)
    const __m128i pixels = _mm_set1_epi32((int)bg32);
#elif defined(__aarch64__)
    const uint8x16_t pixels = vreinterpretq_u8_u32(vdupq_n_u32(bg32));
#endif
    for (uint32_t y = y0; y < y1; y++) {
      uint8_t *dst = fb->px + ((size_t)y * fb->w + clip.x0) * 4u;
      uint32_t x = clip.x0;
#if defined(__SSE2__)
      for (; clip.x1 - x >= 4u; x += 4, dst += 16)
        _mm_storeu_si128((__m128i *)(void *)dst, pixels);
#elif defined(__aarch64__)
      for (; clip.x1 - x >= 4u; x += 4, dst += 16)
        vst1q_u8(dst, pixels);
#endif
      for (; x < clip.x1; x++, dst += 4)
        memcpy(dst, &bg32, sizeof bg32);
    }
    return;
  }

  const int64_t drift = frame / 4u;
  const int64_t ox = floor_div_pow2(v->cam_x, 3) + drift;
  const int64_t oy = floor_div_pow2(v->cam_y, 3) - drift / 2;
  const int enhanced = v->display_gamma_x100 > 0 || v->gain_cap_x100 > 0;
  for (uint32_t y = y0; y < y1; y++) {
    for (uint32_t x = clip.x0; x < clip.x1; x++) {
      uint8_t *dst = fb->px + ((size_t)y * fb->w + x) * 4u;
      const unsigned mist = (2u * haze_noise(x + ox, y + oy) +
          haze_noise(2 * (int64_t)x + ox - drift / 2,
                     2 * (int64_t)y + oy + drift / 3)) / 3u;
      if (enhanced) {
        dst[0] = (uint8_t)(16u + 34u * mist / 255u);
        dst[1] = dst[2] = 0u;
      } else {
        dst[0] = (uint8_t)(2u + 24u * mist / 255u);
        dst[1] = dst[2] = (uint8_t)(2u * mist / 255u);
      }
      dst[3] = 255u;
    }
  }
}

static void fill_world_backdrop(struct rvn_frame *fb, uint32_t frame,
                                 const struct rvn_world_view *v)
{
  const struct world_clip clip = world_clip_rect(v, fb->w, fb->h);
  fill_world_backdrop_rows(fb, frame, v, clip, clip.y0, clip.y1);
}

static int reserve_bloom(size_t count)
{
  if (count <= world_scratch.bloom_cap)
    return 0;
  uint16_t *a = realloc(world_scratch.bloom_a, count * sizeof *a);
  if (!a)
    return -1;
  world_scratch.bloom_a = a;
  uint16_t *b = realloc(world_scratch.bloom_b, count * sizeof *b);
  if (!b)
    return -1;
  world_scratch.bloom_b = b;
  world_scratch.bloom_cap = count;
  return 0;
}

static void blur_bloom(const uint16_t *src, uint16_t *dst, uint32_t w,
                       uint32_t h, int vertical)
{
  const size_t stride = vertical ? (size_t)w * 3u : 3u;
  const uint32_t limit = vertical ? h : w;
  for (uint32_t y = 0; y < h; y++) {
    for (uint32_t x = 0; x < w; x++, src += 3, dst += 3) {
      const uint32_t pos = vertical ? y : x;
      const uint16_t *p2, *p1, *n1, *n2;
      if (pos >= 2u && limit - pos > 2u) {
        p2 = src - 2u * stride;
        p1 = src - stride;
        n1 = src + stride;
        n2 = src + 2u * stride;
      } else {
        p1 = src - (pos > 0u) * stride;
        p2 = p1 - (pos > 1u) * stride;
        n1 = src + (limit - pos > 1u) * stride;
        n2 = n1 + (limit - pos > 2u) * stride;
      }
      for (unsigned c = 0; c < 3; c++)
        dst[c] = (uint16_t)((p2[c] + 4u * p1[c] + 6u * src[c] +
                             4u * n1[c] + n2[c]) >> 4);
    }
  }
}

static void apply_world_bloom(struct rvn_frame *fb, struct world_clip clip,
                              unsigned pct)
{
  const uint32_t clip_w = clip.x1 - clip.x0, clip_h = clip.y1 - clip.y0;
  const uint32_t bw = (clip_w + 3u) >> 2, bh = (clip_h + 3u) >> 2;
  if (!bw || !bh || (size_t)bw > SIZE_MAX / sizeof(uint16_t) / 3u / bh)
    return;
  const size_t bcount = (size_t)bw * bh * 3u;
  if (reserve_bloom(bcount) != 0)
    return;
  uint16_t *a = world_scratch.bloom_a;
  uint16_t *b = world_scratch.bloom_b;
  int any_bright = 0;

  for (uint32_t by = 0; by < bh; by++) {
    const uint32_t y0 = clip.y0 + by * 4u;
    const uint32_t rows = clip.y1 - y0 < 4u ? clip.y1 - y0 : 4u;
    for (uint32_t bx = 0; bx < bw; bx++) {
      const uint32_t x0 = clip.x0 + bx * 4u;
      const uint32_t cols = clip.x1 - x0 < 4u ? clip.x1 - x0 : 4u;
      unsigned rgb[3] = {0, 0, 0};
      for (uint32_t y = 0; y < rows; y++) {
        const uint8_t *src = fb->px + ((size_t)(y0 + y) * fb->w + x0) * 4u;
        for (uint32_t x = 0; x < cols; x++, src += 4)
          for (unsigned c = 0; c < 3; c++)
            rgb[c] += src[c];
      }
      unsigned peak = 0;
      for (unsigned c = 0; c < 3; c++) {
        if (rows == 4u && cols == 4u)
          rgb[c] >>= 4;
        else
          rgb[c] /= rows * cols;
        if (rgb[c] > peak)
          peak = rgb[c];
      }
      const unsigned scale = peak > 168u ? (peak - 168u) * 255u / 87u : 0u;
      if (scale != 0u)
        any_bright = 1;
      uint16_t *dst = a + ((size_t)by * bw + bx) * 3u;
      for (unsigned c = 0; c < 3; c++)
        dst[c] = (uint16_t)(rgb[c] * scale / 255u);
    }
  }

  if (!any_bright)
    return;
  blur_bloom(a, b, bw, bh, 0);
  blur_bloom(b, a, bw, bh, 1);

  /* The first quarter-res sample is centered at full-res pixel coordinate 1.5. */
  for (uint32_t y = 0; y < clip_h; y++) {
    const uint32_t sy = y > 1u ? y * 2u - 3u : 0u;
    const uint32_t y0 = sy >> 3, fy = sy & 7u;
    const uint32_t y1 = y0 + (y0 + 1u < bh);
    const uint16_t *top = a + (size_t)y0 * bw * 3u;
    const uint16_t *bottom = a + (size_t)y1 * bw * 3u;
    uint8_t *dst = fb->px + ((size_t)(clip.y0 + y) * fb->w + clip.x0) * 4u;
    for (uint32_t x = 0; x < clip_w; x++, dst += 4) {
      const uint32_t sx = x > 1u ? x * 2u - 3u : 0u;
      const uint32_t fx = sx & 7u;
      const size_t x0 = (size_t)(sx >> 3) * 3u;
      const size_t x1 = x0 + ((sx >> 3) + 1u < bw ? 3u : 0u);
      if ((top[x0] | top[x0 + 1u] | top[x0 + 2u] |
           top[x1] | top[x1 + 1u] | top[x1 + 2u] |
           bottom[x0] | bottom[x0 + 1u] | bottom[x0 + 2u] |
           bottom[x1] | bottom[x1 + 1u] | bottom[x1 + 2u]) == 0u)
        continue;
      for (unsigned c = 0; c < 3; c++) {
        const unsigned upper = top[x0 + c] * (8u - fx) + top[x1 + c] * fx;
        const unsigned lower = bottom[x0 + c] * (8u - fx) + bottom[x1 + c] * fx;
        const unsigned val = (upper * (8u - fy) + lower * fy) / 64u;
        const unsigned sum = dst[c] + val * pct / 100u;
        dst[c] = (uint8_t)(sum > 255u ? 255u : sum);
      }
    }
  }
}

static int reserve_gbuf_scratch(void)
{
  const size_t count = world_scratch.pixel_cap;
  if (count <= world_scratch.gpu_pixel_cap)
    return 0;
  uint8_t *vfx = realloc(world_scratch.vfx_premul, count * 4u);
  if (!vfx)
    return -1;
  world_scratch.vfx_premul = vfx;
  uint8_t *depth = realloc(world_scratch.gpu_depth, count * 4u);
  if (!depth)
    return -1;
  world_scratch.gpu_depth = depth;
  uint8_t *norm = realloc(world_scratch.gpu_norm, count * 4u);
  if (!norm)
    return -1;
  world_scratch.gpu_norm = norm;
  world_scratch.gpu_pixel_cap = count;
  world_scratch.gbuf_w = 0;
  return 0;
}

struct gbuf_band_ctx {
  struct rvn_frame *fb;
  const struct rvn_world_view *v;
  struct world_clip clip;
  uint32_t frame;
  float *zbuf_px;
  int8_t *norm_px;
  uint8_t *lit_mask;
  uint8_t *vfx_premul, *gpu_depth, *gpu_norm;
  const struct sprite_proj *proj;
  size_t proj_count;
  int has_shadow, has_trans, gbuf, pack_gbuf;
};

static void pack_gbuf_rows(const struct gbuf_band_ctx *ctx, struct world_clip band)
{
  const uint8_t empty_depth[4] = {255u, 255u, 0u, 0u};
  const uint8_t flat_norm[4] = {128u, 128u, 128u, 0u};
  for (uint32_t y = band.y0; y < band.y1; y++) {
    const size_t start = (size_t)y * ctx->fb->w + band.x0;
    uint8_t *depth = ctx->gpu_depth + start * 4u;
    uint8_t *norm = ctx->gpu_norm + start * 4u;
    uint8_t *px = ctx->fb->px + start * 4u;
    const uint8_t *lit = ctx->lit_mask + start;
    const float *zbuf = ctx->zbuf_px + start;
    const int8_t *norm_src = ctx->norm_px + start * 3u;
    uint8_t oor = 0, has_actor = 0;
    for (uint32_t x = band.x0; x < band.x1;
         x++, depth += 4, norm += 4, px += 4, lit++, zbuf++, norm_src += 3) {
      const uint8_t mask = *lit;
      if (mask == 0u) {
        px[3] = 0u;
        memcpy(depth, empty_depth, 4u);
        memcpy(norm, flat_norm, 4u);
        continue;
      }
      px[3] = mask == 2u ? 255u : 128u;
      const float z = *zbuf;
      if (z >= 1e20f) {
        memcpy(depth, empty_depth, 4u);
      } else {
        const float qf = (z - 28672.0f) * 8.0f;
        if (!(qf >= 0.0f && qf <= 65534.0f)) {
          oor = 1;
          memcpy(depth, empty_depth, 4u);
        } else {
          const unsigned q = (unsigned)qf;
          depth[0] = (uint8_t)(q >> 8);
          depth[1] = (uint8_t)q;
          depth[2] = 0u;
          depth[3] = 255u;
        }
      }
      if (mask != 2u) {
        memcpy(norm, flat_norm, 4u);
      } else {
        has_actor = 1;
        norm[0] = (uint8_t)(norm_src[0] + 128);
        norm[1] = (uint8_t)(norm_src[1] + 128);
        norm[2] = (uint8_t)(norm_src[2] + 128);
        norm[3] = norm_src[0] || norm_src[1] || norm_src[2] ? 255u : 0u;
      }
    }
    world_scratch.row_depth_oor[y] = oor;
    world_scratch.row_has_actor[y] = has_actor;
  }
}

/* Pass 4: depth-tested additive and alpha effects in sprite order. */
static void draw_world_trans_rows(void *data, uint32_t by0, uint32_t by1)
{
  const struct gbuf_band_ctx *ctx = data;
  const struct world_clip band = {ctx->clip.x0, by0, ctx->clip.x1, by1};
  struct rvn_frame dst = *ctx->fb;
  if (ctx->gbuf)
    dst.px = ctx->vfx_premul;

  for (size_t i = 0; i < ctx->proj_count; i++) {
    const struct sprite_proj *pr = &ctx->proj[i];
    if (pr->kind < WORLD_3D_ADDITIVE || pr->y0 >= by1 || pr->y1 <= by0)
      continue;
    const enum world_3d_pass pass = ctx->gbuf ?
        (pr->kind == WORLD_3D_ADDITIVE ? WORLD_3D_PREMUL_ADD : WORLD_3D_PREMUL_OVER) :
        (enum world_3d_pass)pr->kind;
    draw_sprite_3d_proj(&dst, ctx->v, band, pr, ctx->zbuf_px, ctx->norm_px,
                        ctx->lit_mask, pass);
  }
}

static void compose_gbuf_band(void *data, uint32_t by0, uint32_t by1)
{
  const struct gbuf_band_ctx *ctx = data;
  struct rvn_frame *fb = ctx->fb;
  const struct world_clip band = {ctx->clip.x0, by0, ctx->clip.x1, by1};
  const size_t width = band.x1 - band.x0;
  fill_world_backdrop_rows(fb, ctx->frame, ctx->v, ctx->clip, by0, by1);

  if (width && by0 < by1) {
    float *first_z = ctx->zbuf_px + (size_t)by0 * fb->w + band.x0;
    size_t x = 0;
#if defined(__SSE2__)
    const __m128 z = _mm_set1_ps(1e30f);
    for (; width - x >= 4u; x += 4)
      _mm_storeu_ps(first_z + x, z);
#elif defined(__aarch64__)
    const float32x4_t z = vdupq_n_f32(1e30f);
    for (; width - x >= 4u; x += 4)
      vst1q_f32(first_z + x, z);
#endif
    for (; x < width; x++)
      first_z[x] = 1e30f;
    for (uint32_t y = by0; y < by1; y++) {
      const size_t start = (size_t)y * fb->w + band.x0;
      memset(ctx->norm_px + start * 3u, 0, width * 3u);
      memset(ctx->lit_mask + start, 0, width);
      if (y != by0)
        memcpy(ctx->zbuf_px + start, first_z, width * sizeof *first_z);
    }
  }
  if (ctx->gbuf && ctx->has_trans) {
    const size_t stride = (size_t)fb->w * 4u;
    memset(ctx->vfx_premul + by0 * stride, 0, (by1 - by0) * stride);
  }

  /* Pass 1: opaque world tiles, 3D actors and fallback decals.
   * Pass 2: grounded actor shadows on nearby visible surfaces. */
  for (unsigned pass = WORLD_3D_OPAQUE;
       pass <= (ctx->has_shadow ? WORLD_3D_SHADOW : WORLD_3D_OPAQUE); pass++) {
    for (size_t i = 0; i < ctx->proj_count; i++) {
      const struct sprite_proj *pr = &ctx->proj[i];
      if (pr->kind == pass && pr->y0 < by1 && pr->y1 > by0)
        draw_sprite_3d_proj(fb, ctx->v, band, pr, ctx->zbuf_px, ctx->norm_px,
                            ctx->lit_mask, (enum world_3d_pass)pass);
    }
  }
  if (ctx->gbuf && ctx->has_trans)
    draw_world_trans_rows(data, by0, by1);
  if (ctx->pack_gbuf)
    pack_gbuf_rows(ctx, band);
}

static int pattern_world_3d(struct rvn_frame *fb, uint32_t frame,
                           const struct rvn_world_view *v, int gbuf)
{
  world_scratch.gbuf_valid = 0;
  const float Z_BIAS = 32768.0f;
  const float scale = (float)(1u << v->zoom_shift);
  const size_t count = (size_t)fb->w * fb->h;
  const int needs_order = !sprites_depth_sorted(v->sprites, v->sprite_count);
  const unsigned trans_flags = RVN_SPRITE_FLAG_ADDITIVE | RVN_SPRITE_FLAG_ALPHA;
  size_t proj_capacity = v->sprite_count;
  int has_trans = 0;
  for (uint32_t i = 0; i < v->sprite_count; i++) {
    const unsigned flags = v->sprites[i].flags;
    if (flags & trans_flags) {
      has_trans = 1;
      proj_capacity += (flags & RVN_SPRITE_FLAG_SHADOW) != 0;
    }
  }
  if (reserve_world_scratch(count, needs_order ? v->sprite_count : 0u,
                            proj_capacity) != 0)
    return -1;

  struct sprite_order *s_order = NULL;
  if (needs_order) {
    s_order = world_scratch.order;
    for (uint32_t i = 0; i < v->sprite_count; i++)
      s_order[i] = sprite_key(&v->sprites[i], i);
    qsort(s_order, v->sprite_count, sizeof *s_order, compare_sprite_order);
  }

  const struct world_clip clip = world_clip_rect(v, fb->w, fb->h);
  struct sprite_proj *proj = world_scratch.proj;
  size_t proj_count = 0;
  int has_shadow = 0, has_visible_trans = 0;
  for (uint32_t i = 0; i < v->sprite_count; i++) {
    const struct rvn_world_sprite *sp = &v->sprites[s_order ? s_order[i].idx : i];
    const unsigned flags = sp->flags;
    const float za = z_anchor(sp, v, Z_BIAS);
    int64_t sx, sy;
    project_world(fb, v, sp->x, sp->y, sp->z, &sx, &sy);
    /* A sprite with both flags contributes to both passes. */
    if (flags & RVN_SPRITE_FLAG_SHADOW) {
      const int visible = project_sprite_3d(&proj[proj_count], clip, sx, sy,
          v->zoom_shift, sp, za, WORLD_3D_SHADOW);
      proj_count += (size_t)visible;
      has_shadow |= visible;
    }
    if (flags & trans_flags) {
      const enum world_3d_pass kind = (flags & RVN_SPRITE_FLAG_ADDITIVE) ?
          WORLD_3D_ADDITIVE : WORLD_3D_ALPHA;
      const int visible = project_sprite_3d(&proj[proj_count], clip, sx, sy,
          v->zoom_shift, sp, za, kind);
      proj_count += (size_t)visible;
      has_visible_trans |= visible;
    } else if (!(flags & RVN_SPRITE_FLAG_SHADOW)) {
      proj_count += (size_t)project_sprite_3d(&proj[proj_count], clip, sx, sy,
          v->zoom_shift, sp, za, WORLD_3D_OPAQUE);
    }
  }

  struct gbuf_band_ctx ctx = {
    .fb = fb, .v = v, .clip = clip, .frame = frame,
    .zbuf_px = world_scratch.zbuf, .norm_px = world_scratch.norm,
    .lit_mask = world_scratch.lit, .vfx_premul = world_scratch.vfx_premul,
    .gpu_depth = world_scratch.gpu_depth, .gpu_norm = world_scratch.gpu_norm,
    .proj = proj, .proj_count = proj_count, .has_shadow = has_shadow,
    .has_trans = has_trans, .gbuf = gbuf, .pack_gbuf = gbuf
  };
  if (gbuf) {
    world_scratch.gbuf_has_vfx = has_trans;
    if (has_trans) {
      /* The GPU composites VFX over the full frame. Bands clear the clip rows. */
      const size_t stride = (size_t)fb->w * 4u;
      memset(ctx.vfx_premul, 0, clip.y0 * stride);
      memset(ctx.vfx_premul + clip.y1 * stride, 0, (fb->h - clip.y1) * stride);
    }
  }

  const uint32_t height = clip.y1 - clip.y0;
  const uint64_t area = (uint64_t)(clip.x1 - clip.x0) * height;
  const uint32_t step = area >= 16384u ? 32u : height;
  world_pool_run(compose_gbuf_band, &ctx, clip.y0, clip.y1, step);
  if (!gbuf) {
    /* Pass 3 reads neighboring depth rows, so geometry must be complete. */
    apply_world_lighting_3d(fb, v, ctx.zbuf_px, ctx.norm_px, ctx.lit_mask,
                            Z_BIAS, scale);
    if (has_visible_trans)
      world_pool_run(draw_world_trans_rows, &ctx, clip.y0, clip.y1, step);
    if (v->bloom_pct > 0)
      apply_world_bloom(fb, clip, clamp_pct(v->bloom_pct));
  }
  return 0;
}

enum { RVN_GPU_WORLD_MAX_LIGHTS = 16u };

static uint32_t count_active_lights(const struct rvn_world_view *v)
{
  uint32_t count = 0;
  for (uint32_t i = 0; i < v->light_count; i++)
    if (v->lights[i].radius && v->lights[i].intensity)
      count++;
  return count;
}

static int world_has_depth(const struct rvn_world_view *v)
{
  for (uint32_t i = 0; i < v->sprite_count; i++)
    if (v->sprites[i].zbuf || v->sprites[i].actor_depth)
      return 1;
  return 0;
}

static void stamp_world_frame(struct rvn_frame *fb, struct world_clip clip,
                              uint32_t frame)
{
  for (uint32_t k = 0; k < 8 && k < fb->w; k++) {
    const uint8_t bit = (frame >> k) & 1u ? 255 : 0;
    const uint32_t x = fb->w - 1u - k;
    for (uint32_t y = 0; y < 2 && y < fb->h; y++) {
      if (x < clip.x0 || x >= clip.x1 || y < clip.y0 || y >= clip.y1)
        continue;
      uint8_t *p = fb->px + ((size_t)y * fb->w + x) * 4u;
      p[0] = p[1] = p[2] = bit;
      p[3] = 255;
    }
  }
}

static int pattern_world(struct rvn_frame *fb, uint32_t frame,
                         const struct rvn_world_view *v)
{
  const uint32_t w = fb->w, h = fb->h;
  const struct world_clip clip = world_clip_rect(v, w, h);
  if (!world_has_depth(v)) {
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
        const int64_t line = (((uint64_t)(iso_x + iso_y2) & 63u) < 2u ||
                              ((uint64_t)(iso_x - iso_y2) & 63u) < 2u) ? 6 : 0;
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
      struct sector_order *order = reserve_sector_order(v->sector_count);
      if (!order)
        return -1;
      const uint32_t unique = sort_sector_order(order, v->sectors, v->sector_count);
      for (uint32_t i = 0; i < unique; i++) {
        const struct rvn_world_sector_box *box = &order[i].box;
        draw_sector_box(fb, v, box->sx, box->sy, box->is_opaque);
      }
    }

    struct sprite_order *s_order = NULL;
    struct marker_order *m_order = NULL;

    if (!sprites_depth_sorted(v->sprites, v->sprite_count)) {
      s_order = sort_sprite_order(v->sprites, v->sprite_count);
      if (!s_order)
        return -1;
    }
    if (!markers_depth_sorted(v->markers, v->marker_count)) {
      m_order = reserve_marker_order(v->marker_count);
      if (!m_order)
        return -1;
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

    apply_world_lighting(fb, v);
  } else if (pattern_world_3d(fb, frame, v, 0) != 0) {
    return -1;
  }

  stamp_world_frame(fb, clip, frame);
  apply_world_fade(fb, v);
  if (v->display_gamma_x100)
    rvn_frame_apply_gamma_lut(fb, v->display_gamma_x100);
  return 0;
}

static int valid_world_view(const struct rvn_world_view *v)
{
  return v->zoom_shift >= 0 && v->zoom_shift <= 8 &&
      (v->marker_count == 0 || v->markers) &&
      v->marker_count <= RVN_SCENE_MAX_WORLD_MARKERS &&
      (v->sector_count == 0 || v->sectors) &&
      v->sector_count <= RVN_SCENE_MAX_WORLD_SECTORS &&
      v->light_count <= RVN_SCENE_MAX_WORLD_LIGHTS &&
      (v->light_count == 0 || v->lights) &&
      valid_sprites(v->sprites, v->sprite_count);
}

int rvn_scene_compose(const struct rvn_scene *s, struct rvn_frame *fb)
{
  if (!s || !fb || !fb->px || s->width != fb->w || s->height != fb->h)
    return -1;
  world_scratch.gbuf_valid = 0;
  switch (s->pattern) {
  case RVN_SCENE_PATTERN_TEST:
    pattern_test(fb, s->frame);
    return 0;
  case RVN_SCENE_PATTERN_WORLD:
    if (!valid_world_view(&s->world))
      return -1;
    return pattern_world(fb, s->frame, &s->world);
  default:
    return -1;
  }
}

int rvn_scene_compose_gbuf(const struct rvn_scene *s, struct rvn_frame *fb)
{
  world_scratch.gbuf_valid = 0;
  if (!s || !fb || !fb->px || s->width != fb->w || s->height != fb->h)
    return -1;
  const struct rvn_world_view *v = &s->world;
  if (s->pattern != RVN_SCENE_PATTERN_WORLD)
    return rvn_scene_compose(s, fb);
  if (!valid_world_view(v))
    return -1;
  if (!world_has_depth(v))
    return rvn_scene_compose(s, fb);
  if (count_active_lights(v) > RVN_GPU_WORLD_MAX_LIGHTS)
    return rvn_scene_compose(s, fb);
  if (!fb->w || !fb->h || fb->w > RVN_SCENE_MAX_DIM || fb->h > RVN_SCENE_MAX_DIM)
    return -1;

  const size_t count = (size_t)fb->w * fb->h;
  if (reserve_world_scratch(count, 0, 0) != 0 || reserve_gbuf_scratch() != 0)
    return -1;
  const struct world_clip clip = world_clip_rect(v, fb->w, fb->h);
  if (world_scratch.gbuf_w != fb->w || world_scratch.gbuf_h != fb->h ||
      world_scratch.gbuf_clip_x0 != clip.x0 || world_scratch.gbuf_clip_y0 != clip.y0 ||
      world_scratch.gbuf_clip_x1 != clip.x1 || world_scratch.gbuf_clip_y1 != clip.y1) {
    memset(world_scratch.gpu_depth, 0, count * 4u);
    memset(world_scratch.gpu_norm, 0, count * 4u);
    world_scratch.gbuf_w = 0;
  }
  if (pattern_world_3d(fb, s->frame, v, 1) != 0)
    return -1;
  world_scratch.gbuf_clip_x0 = clip.x0;
  world_scratch.gbuf_clip_y0 = clip.y0;
  world_scratch.gbuf_clip_x1 = clip.x1;
  world_scratch.gbuf_clip_y1 = clip.y1;
  uint32_t norm_y0 = 0, norm_y1 = 0;
  for (uint32_t y = clip.y0; y < clip.y1; y++) {
    if (world_scratch.row_depth_oor[y]) {
      world_scratch.gbuf_valid = 0;
      return rvn_scene_compose(s, fb);
    }
    if (world_scratch.row_has_actor[y]) {
      if (norm_y1 == 0)
        norm_y0 = y;
      norm_y1 = y + 1u;
    }
  }
  world_scratch.gbuf_norm_y0 = norm_y0;
  world_scratch.gbuf_norm_y1 = norm_y1;
  if (world_scratch.gbuf_has_vfx) {
    struct rvn_frame vfx = {fb->w, fb->h, world_scratch.vfx_premul};
    stamp_world_frame(&vfx, clip, s->frame);
  } else {
    stamp_world_frame(fb, clip, s->frame);
    for (uint32_t y = clip.y0; y < clip.y1 && y < 2u; y++)
      for (uint32_t k = 0; k < 8u && k < fb->w; k++) {
        const uint32_t x = fb->w - 1u - k;
        if (x >= clip.x0 && x < clip.x1)
          fb->px[((size_t)y * fb->w + x) * 4u + 3u] = 0u;
      }
  }
  world_scratch.gbuf_w = fb->w;
  world_scratch.gbuf_h = fb->h;
  world_scratch.gbuf_frame = s->frame;
  world_scratch.gbuf_scene = s;
  world_scratch.gbuf_pixels = fb->px;
  world_scratch.gbuf_valid = 1;
  return 1;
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
#define GL_LINEAR 0x2601u
#define GL_NO_ERROR 0u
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
#define GL_TEXTURE1 0x84C1u
#define GL_TEXTURE2 0x84C2u
#define GL_TEXTURE3 0x84C3u
#define GL_TEXTURE4 0x84C4u
#define GL_CLAMP_TO_EDGE 0x812Fu
#define GL_FRAMEBUFFER 0x8D40u
#define GL_COLOR_ATTACHMENT0 0x8CE0u
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5u
#define GL_MAX_FRAGMENT_UNIFORM_VECTORS 0x8DFDu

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
  void (*DeleteProgram)(GLuint);
  void (*UseProgram)(GLuint);
  GLint (*GetAttribLocation)(GLuint, const GLchar *);
  GLint (*GetUniformLocation)(GLuint, const GLchar *);
  void (*Uniform1i)(GLint, GLint);
  void (*Uniform1f)(GLint, GLfloat);
  void (*Uniform2f)(GLint, GLfloat, GLfloat);
  void (*ActiveTexture)(GLenum);
  void (*GenTextures)(GLsizei, GLuint *);
  void (*DeleteTextures)(GLsizei, const GLuint *);
  void (*BindTexture)(GLenum, GLuint);
  void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum,
                     GLenum, const void *);
  void (*TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum,
                        GLenum, const void *);
  void (*TexParameteri)(GLenum, GLenum, GLint);
  void (*GenBuffers)(GLsizei, GLuint *);
  void (*DeleteBuffers)(GLsizei, const GLuint *);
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
  void (*GetIntegerv)(GLenum, GLint *);
  void (*Uniform3f)(GLint, GLfloat, GLfloat, GLfloat);
  void (*Uniform4f)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
  void (*Uniform4fv)(GLint, GLsizei, const GLfloat *);
  void (*GenFramebuffers)(GLsizei, GLuint *);
  void (*BindFramebuffer)(GLenum, GLuint);
  void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
  GLenum (*CheckFramebufferStatus)(GLenum);
  void (*DeleteFramebuffers)(GLsizei, const GLuint *);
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
  GLFN(DeleteProgram);
  GLFN(UseProgram);
  GLFN(GetAttribLocation);
  GLFN(GetUniformLocation);
  GLFN(Uniform1i);
  GLFN(Uniform1f);
  GLFN(Uniform2f);
  GLFN(ActiveTexture);
  GLFN(GenTextures);
  GLFN(DeleteTextures);
  GLFN(BindTexture);
  GLFN(TexImage2D);
  GLFN(TexSubImage2D);
  GLFN(TexParameteri);
  GLFN(GenBuffers);
  GLFN(DeleteBuffers);
  GLFN(BindBuffer);
  GLFN(BufferData);
  GLFN(EnableVertexAttribArray);
  GLFN(VertexAttribPointer);
  GLFN(DrawElements);
  GLFN(Viewport);
  GLFN(ClearColor);
  GLFN(Clear);
  GLFN(GetError);
  GLFN(GetIntegerv);
  GLFN(Uniform3f);
  GLFN(Uniform4f);
  GLFN(Uniform4fv);
  GLFN(GenFramebuffers);
  GLFN(BindFramebuffer);
  GLFN(FramebufferTexture2D);
  GLFN(CheckFramebufferStatus);
  GLFN(DeleteFramebuffers);
  /* Every entry point called below must be non-NULL — a missing one would
   * crash instead of falling back (AUTO -> software). */
  return gl->CreateShader && gl->ShaderSource && gl->CompileShader &&
         gl->GetShaderiv && gl->GetShaderInfoLog && gl->DeleteShader &&
         gl->CreateProgram && gl->AttachShader && gl->LinkProgram &&
         gl->GetProgramiv && gl->DeleteProgram && gl->UseProgram && gl->GetAttribLocation &&
         gl->GetUniformLocation && gl->Uniform1i && gl->Uniform1f && gl->Uniform2f &&
         gl->ActiveTexture && gl->GenTextures && gl->DeleteTextures && gl->BindTexture &&
         gl->TexImage2D && gl->TexSubImage2D &&
         gl->TexParameteri && gl->GenBuffers && gl->DeleteBuffers && gl->BindBuffer &&
         gl->BufferData && gl->EnableVertexAttribArray &&
         gl->VertexAttribPointer && gl->DrawElements && gl->Viewport &&
         gl->ClearColor && gl->Clear && gl->GetError;
}

static int gl2_has_world(const struct gl2 *gl)
{
  return gl->GetIntegerv && gl->Uniform3f && gl->Uniform4f && gl->Uniform4fv &&
         gl->GenFramebuffers && gl->BindFramebuffer && gl->FramebufferTexture2D &&
         gl->CheckFramebufferStatus && gl->DeleteFramebuffers;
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
                         "uniform vec2 u_tex_size;\n"
                         "uniform vec2 u_scale;\n"
                         "uniform float u_gamma;\n"
                         "uniform float u_vignette;\n"
                         "void main() {\n"
                         "  vec2 p = v_uv * u_tex_size - 0.5;\n"
                         "  vec2 f = fract(p);\n"
                         "  vec2 s = clamp((f - 0.5) * u_scale + 0.5, 0.0, 1.0);\n"
                         "  vec2 uv = (floor(p) + s + 0.5) / u_tex_size;\n"
                         "  vec4 c = texture2D(u_tex, uv);\n"
                         "  if (u_vignette > 0.0) {\n"
                         "    vec2 d = v_uv * 2.0 - 1.0;\n"
                         "    float v = 1.0 - u_vignette * dot(d, d);\n"
                         "    c.rgb *= clamp(v, 0.72, 1.0);\n"
                         "  }\n"
                         "  if (abs(u_gamma - 1.0) > 0.001) {\n"
                         "    c.rgb = pow(max(c.rgb, 0.0), vec3(u_gamma));\n"
                         "  }\n"
                         "  gl_FragColor = c;\n"
                         "}\n";

enum gl_world_pass { GLW_LIGHT, GLW_DOWNSAMPLE, GLW_BLUR, GLW_FINAL, GLW_PASSES };
enum gl_world_tex {
  GLW_ALBEDO, GLW_DEPTH, GLW_NORM, GLW_VFX, GLW_HUD,
  GLW_LIT, GLW_BLOOM_A, GLW_BLOOM_B, GLW_TEXTURES
};
enum gl_world_fbo { GLW_FBO_LIT, GLW_FBO_BLOOM_A, GLW_FBO_BLOOM_B, GLW_FBOS };
enum gl_world_light_uniform {
  WL_ALBEDO, WL_DEPTH, WL_NORM, WL_VFX, WL_SIZE, WL_VIEW, WL_CLIP, WL_AMB,
  WL_ACTOR, WL_SUN_DIR, WL_SUN_COL, WL_FX, WL_FOG, WL_COUNT, WL_POS, WL_COL, WL_HAS_VFX,
  WL_UNIFORMS
};
enum gl_world_final_uniform {
  WF_LIT, WF_BLOOM, WF_HUD, WF_SIZE, WF_SCALE, WF_STRENGTH, WF_FADE,
  WF_WORLD_GAMMA, WF_HAS_HUD, WF_VIGNETTE, WF_GAMMA, WF_UNIFORMS
};
enum { GLW_MAX_LIGHTS = RVN_GPU_WORLD_MAX_LIGHTS };

struct gl_world {
  GLuint prog[GLW_PASSES], vbo;
  GLuint out_tex[3], in_tex[2][5], fbo[GLW_FBOS];
  uint8_t in_ring;
  uint32_t in_clip[2][4];
  GLint pos[GLW_PASSES], final_uv;
  GLint light[WL_UNIFORMS], downsample[2], blur[2], final[WF_UNIFORMS];
  uint32_t w, h;
};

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
  uint32_t texgl_w, texgl_h, quad_fw, quad_fh;
  int quad_ww, quad_wh;
  GLint a_pos, a_uv, u_tex, u_tex_size, u_scale;
  GLint u_gamma, u_vignette;
  uint8_t post_gamma_x100, post_vignette_pct;
  int gl_world_ready;
  struct gl_world world;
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

static void gl_world_free_targets(struct rvn_present *p)
{
  struct gl_world *w = &p->world;
  if (p->gl.DeleteFramebuffers)
    p->gl.DeleteFramebuffers(GLW_FBOS, w->fbo);
  if (p->gl.DeleteTextures) {
    p->gl.DeleteTextures(3, w->out_tex);
    p->gl.DeleteTextures(5, w->in_tex[0]);
    p->gl.DeleteTextures(5, w->in_tex[1]);
  }
  memset(w->fbo, 0, sizeof w->fbo);
  memset(w->out_tex, 0, sizeof w->out_tex);
  memset(w->in_tex, 0, sizeof w->in_tex);
  memset(w->in_clip, 0, sizeof w->in_clip);
  w->in_ring = 0;
  w->w = w->h = 0;
}

static void gl_world_fini(struct rvn_present *p)
{
  struct gl_world *w = &p->world;
  if (w->vbo && p->gl.DeleteBuffers)
    p->gl.DeleteBuffers(1, &w->vbo);
  for (unsigned i = 0; i < GLW_PASSES; i++)
    if (w->prog[i] && p->gl.DeleteProgram)
      p->gl.DeleteProgram(w->prog[i]);
  if (w->w)
    gl_world_free_targets(p);
  memset(w, 0, sizeof *w);
  p->gl_world_ready = 0;
}

static void gl_fini(struct rvn_present *p)
{
  if (p->ctx) {
    if (p->win)
      SDL_GL_MakeCurrent(p->win, p->ctx);
    gl_world_fini(p);
    if (p->prog && p->gl.DeleteProgram)
      p->gl.DeleteProgram(p->prog);
    if (p->texgl && p->gl.DeleteTextures)
      p->gl.DeleteTextures(1, &p->texgl);
    if (p->vbo && p->gl.DeleteBuffers)
      p->gl.DeleteBuffers(1, &p->vbo);
    if (p->ibo && p->gl.DeleteBuffers)
      p->gl.DeleteBuffers(1, &p->ibo);
    SDL_GL_DeleteContext(p->ctx);
  }
  p->ctx = NULL;
  p->prog = p->texgl = p->vbo = p->ibo = 0;
  p->texgl_w = p->texgl_h = p->quad_fw = p->quad_fh = 0;
  p->quad_ww = p->quad_wh = 0;
  p->u_tex_size = p->u_scale = -1;
  p->u_gamma = p->u_vignette = -1;
}

static int gl_compile_sources(const struct gl2 *gl, GLenum kind, GLsizei count,
                              const char *const *sources, GLuint *out)
{
  GLuint sh = gl->CreateShader(kind);
  GLint ok = 0;

  if (!sh)
    return -1;
  gl->ShaderSource(sh, count, sources, NULL);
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

static int gl_compile(const struct gl2 *gl, GLenum kind, const char *src,
                      GLuint *out)
{
  return gl_compile_sources(gl, kind, 1, &src, out);
}

static const char *kVS_fbo =
    "attribute vec2 a_pos;\n"
    "varying mediump vec2 v_uv;\n"
    "void main() {\n"
    "  v_uv = a_pos * 0.5 + 0.5;\n"
    "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

/* Pixel coordinates in the FBO match the top-down G-buffer rows. */
static const char *const kFS_light[] = {
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "#define HI highp\n"
    "#else\n"
    "#define HI mediump\n"
    "#endif\n"
    "precision mediump float;\n"
    "uniform sampler2D u_albedo, u_vfx;\n"
    "uniform mediump sampler2D u_depth, u_norm;\n"
    "uniform HI vec4 u_size;\n"
    "uniform HI vec3 u_view;\n" /* integer half-width/height, world units per pixel */
    "uniform HI vec4 u_clip;\n"
    "uniform vec4 u_amb, u_actor, u_fx, u_fog;\n"
    "uniform vec4 u_sun_dir; uniform vec3 u_sun_col;\n"
    "uniform int u_light_count;\n"
    "uniform float u_has_vfx;\n"
    "uniform HI vec4 u_light_pos[16]; uniform vec4 u_light_col[16];\n"
    "const vec3 view_dir = vec3(0.6124, 0.6124, 0.5);\n"
    "const vec3 key_dir = vec3(-0.38, -0.42, 0.824);\n"
    "const vec3 luma = vec3(0.299, 0.587, 0.114);\n"
    "HI vec2 bytes(vec4 depth) { return floor(depth.rg * 255.0 + 0.5); }\n"
    "bool valid_depth(vec4 depth) { return depth.a > 0.5; }\n"
    "HI float depth_delta(HI vec2 a, HI vec2 b) {\n"
    "  return dot(a - b, vec2(32.0, 0.125));\n"
    "}\n"
    "vec4 read_depth(HI vec2 pixel) {\n"
    "  return texture2D(u_depth, (pixel + 0.5) * u_size.zw);\n"
    "}\n"
    "bool in_clip(HI vec2 p) {\n"
    "  return all(greaterThanEqual(p, u_clip.xy)) && all(lessThan(p, u_clip.zw));\n"
    "}\n"
    "float ao_tap(HI vec2 p, HI vec2 center, vec4 neighbor) {\n"
    "  HI float dz = depth_delta(center, bytes(neighbor));\n"
    "  return neighbor.a > 0.5 && dz > 2.0 && dz < 36.0 && in_clip(p)\n"
    "       ? min(1.0, (dz - 2.0) / 18.0) * 0.25 : 0.0;\n"
    "}\n"
    "float gradient(HI vec2 p, HI vec2 center, HI vec2 axis, float fallback, bool enhanced, inout float occ) {\n"
    "  float num = 0.0, den = 0.0;\n"
    "  for (int i = 1; i <= 3; ++i) {\n"
    "    if (i > 1 && !enhanced) break;\n"
    "    float k = float(i);\n"
    "    HI vec2 lo = p - axis * k, hi = p + axis * k;\n"
    "    vec4 prev = read_depth(lo), next = read_depth(hi);\n"
    "    HI float a = depth_delta(bytes(prev), center);\n"
    "    HI float b = depth_delta(bytes(next), center);\n"
    "    if (i == 1) { occ += ao_tap(lo, center, prev); occ += ao_tap(hi, center, next); }\n"
    "    if (prev.a > 0.5 && abs(a) <= 10.0 * k && in_clip(lo)) {\n"
    "      num -= a * k;\n"
    "      den += k * k;\n"
    "    }\n"
    "    if (next.a > 0.5 && abs(b) <= 10.0 * k && in_clip(hi)) {\n"
    "      num += b * k;\n"
    "      den += k * k;\n"
    "    }\n"
    "  }\n"
    "  return den > 0.0 ? num / den / u_view.z : fallback;\n"
    "}\n"
    "void gradient_and_ao(HI vec2 p, HI vec2 center, bool enhanced, out float gx, out float gy, out float occ) {\n"
    "  occ = 0.0;\n"
    "  gx = gradient(p, center, vec2(1.0, 0.0), 0.0, enhanced, occ);\n"
    "  gy = gradient(p, center, vec2(0.0, 1.0), -1.7320508, enhanced, occ);\n"
    "}\n"
    "float specular(vec3 n, vec3 h) {\n"
    "  float nh = clamp(dot(n, normalize(h)), 0.0, 1.0);\n"
    "  float nh2 = nh * nh, nh4 = nh2 * nh2;\n"
    "  return nh4 * nh4;\n"
    "}\n"
    "float rolloff(float gain, float knee, float slope, float cap) {\n"
    "  return gain > knee ? min(cap, knee + (gain - knee) * slope) : gain;\n"
    "}\n",

    "vec3 shade(HI vec2 p, HI vec2 uv, HI vec2 zbytes, vec3 albedo, bool actor) {\n"
    "  bool enhanced = u_fx.z > 0.0;\n"
    "  HI float z = depth_delta(zbytes, vec2(128.0, 0.0));\n"
    "  HI vec2 d = (p - u_view.xy) * u_view.z;\n"
    "  HI float u = 0.5 * d.y - 0.8660254 * z;\n"
    "  HI vec3 world = vec3(0.5 * (u + d.x), 0.5 * (u - d.x), 0.5 * u - d.y);\n"
    "  vec3 gain = u_amb.rgb;\n"
    "  float occ = 0.0;\n"
    "  if (actor || u_light_count > 0 || u_sun_dir.w > 0.0) {\n"
    "    vec3 n;\n"
    "    vec4 packed_norm = vec4(0.0);\n"
    "    if (actor) packed_norm = texture2D(u_norm, uv);\n"
    "    if (packed_norm.a > 0.5) {\n"
    "      n = (floor(packed_norm.rgb * 255.0 + 0.5) - 128.0) / 127.0;\n"
    "    } else {\n"
    "      float gx, gy;\n"
    "      gradient_and_ao(p, zbytes, enhanced, gx, gy, occ);\n"
    "      vec3 tx = vec3(0.5, -0.5, 0.0) - 0.4330127 * gx;\n"
    "      vec3 ty = vec3(0.25, 0.25, -0.75) - 0.4330127 * gy;\n"
    "      n = cross(tx, ty);\n"
    "      if (dot(n, view_dir) < 0.0) n = -n;\n"
    "    }\n"
    "    n = normalize(n);\n"
    "    if (actor) {\n"
    "      float key = 0.14 + 0.86 * max(0.0, dot(n, key_dir));\n"
    "      if (enhanced) key += 0.24 * specular(n, key_dir + view_dir);\n"
    "      float rim = 1.0 - max(0.0, dot(n, view_dir));\n"
    "      rim = rim * rim * rim * u_fx.x * 0.65;\n"
    "      gain = u_actor.rgb + u_actor.a * key * vec3(1.0, 0.96, 0.90);\n"
    "      gain += rim * mix(vec3(0.55, 0.55, 0.60), vec3(1.0), u_amb.rgb);\n"
    "    } else {\n"
    "      float diff = mix(u_amb.a, 1.0, max(0.0, dot(n, u_sun_dir.xyz)));\n"
    "      gain += u_sun_col * diff;\n"
    "    }\n"
    "if (actor) {\n"
    "  for (int i = 0; i < 16; ++i) {\n"
    "    if (i >= u_light_count) break;\n"
    "    vec3 radial = (u_light_pos[i].xyz - world) * u_light_pos[i].w;\n"
    "    float d2 = dot(radial, radial);\n"
    "    if (d2 >= 1.0) continue;\n"
    "    float inv_d = d2 > 1e-8 ? inversesqrt(d2) : 0.0;\n"
    "    float dist = d2 * inv_d;\n"
    "    vec3 dir = radial * inv_d;\n"
    "    float nd = max(0.0, dot(n, dir));\n"
    "    float t = 1.0 - dist;\n"
    "    vec3 rgb = u_light_col[i].rgb;\n"
    "    rgb = mix(vec3(dot(rgb, luma)), rgb, 0.45);\n"
    "    float atten = t * (0.35 + 0.65 * t);\n"
    "    float diff = (0.20 + 0.80 * nd) * 1.15;\n"
    "    if (enhanced && nd > 0.0) diff += 0.32 * specular(n, dir + view_dir);\n"
    "    gain += rgb * (u_light_col[i].a * atten * diff);\n"
    "  }\n"
    "} else {\n"
    "  for (int i = 0; i < 16; ++i) {\n"
    "    if (i >= u_light_count) break;\n"
    "    vec3 radial = (u_light_pos[i].xyz - world) * u_light_pos[i].w;\n"
    "    float d2 = dot(radial, radial);\n"
    "    if (d2 >= 1.0) continue;\n"
    "    float inv_d = d2 > 1e-8 ? inversesqrt(d2) : 0.0;\n"
    "    float dist = d2 * inv_d;\n"
    "    vec3 dir = radial * inv_d;\n"
    "    float nd = max(0.0, dot(n, dir));\n"
    "    float t = 1.0 - dist;\n"
    "    float atten = t * t * (enhanced ? 1.95 * (1.75 - 0.75 * t)\n"
    "                                         : 1.72 * (0.20 + 0.80 * t));\n"
    "    gain += u_light_col[i].rgb * (u_light_col[i].a * atten * mix(u_amb.a, 1.0, nd));\n"
    "  }\n"
    "}\n"
    "  }\n"
    "  float knee = actor ? 0.88 : (enhanced ? 1.40 : 1.0);\n"
    "  float slope = actor ? 0.42 : (enhanced ? 0.55 : 0.28);\n"
    "  float cap = actor ? 1.12 : (enhanced ? u_fx.z : 1.28);\n"
    "  gain = vec3(rolloff(gain.r, knee, slope, cap), rolloff(gain.g, knee, slope, cap),\n"
    "              rolloff(gain.b, knee, slope, cap));\n",

    "  if (!actor && enhanced && u_fx.y > 0.0) {\n"
    "    if (u_light_count == 0 && u_sun_dir.w == 0.0) {\n"
    "      HI vec2 a = p - vec2(1.0, 0.0), b = p + vec2(1.0, 0.0);\n"
    "      HI vec2 c = p - vec2(0.0, 1.0), d = p + vec2(0.0, 1.0);\n"
    "      occ = ao_tap(a, zbytes, read_depth(a)) + ao_tap(b, zbytes, read_depth(b)) +\n"
    "            ao_tap(c, zbytes, read_depth(c)) + ao_tap(d, zbytes, read_depth(d));\n"
    "    }\n"
    "    gain *= 1.0 - min(1.0, occ) * u_fx.y * 0.42;\n"
    "  }\n"
    "  vec3 lit = clamp(albedo * gain, 0.0, 1.0);\n"
    "  if (enhanced && u_fog.a > 0.0) {\n"
    "    float far_depth = max(0.0, (z + 120.0) / 760.0);\n"
    "    lit = mix(lit, u_fog.rgb, min(0.45, far_depth * far_depth * u_fog.a));\n"
    "  }\n"
    "  return lit;\n"
    "}\n"
    "void main() {\n"
    "  HI vec2 p = gl_FragCoord.xy - 0.5;\n"
    "  HI vec2 uv = gl_FragCoord.xy * u_size.zw;\n"
    "  vec4 albedo = texture2D(u_albedo, uv);\n"
    "  vec3 lit = albedo.rgb;\n"
    "  if (in_clip(p) && albedo.a > 0.25) {\n"
    "    vec4 depth = texture2D(u_depth, uv);\n"
    "    if (valid_depth(depth)) lit = shade(p, uv, bytes(depth), lit, albedo.a > 0.75);\n"
    "  }\n"
    "  vec4 vfx = u_has_vfx > 0.5 ? texture2D(u_vfx, uv) : vec4(0.0);\n"
    "  gl_FragColor = vec4(lit * (1.0 - vfx.a) + vfx.rgb, 1.0);\n"
    "}\n"
};

static const char *const kFS_downsample[] = {
    "precision mediump float;\n"
    "varying mediump vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "uniform vec2 u_step;\n"
    "void main() {\n"
    "  vec2 d = vec2(u_step.x, -u_step.y);\n"
    "  vec3 c = (texture2D(u_tex, v_uv - u_step).rgb +\n"
    "            texture2D(u_tex, v_uv + u_step).rgb +\n"
    "            texture2D(u_tex, v_uv - d).rgb +\n"
    "            texture2D(u_tex, v_uv + d).rgb) * 0.25;\n"
    "  float peak = max(c.r, max(c.g, c.b));\n"
    "  float knee = clamp((peak - 168.0 / 255.0) * (255.0 / 87.0), 0.0, 1.0);\n"
    "  gl_FragColor = vec4(c * knee, 1.0);\n"
    "}\n"
};

static const char *const kFS_blur[] = {
    "precision mediump float;\n"
    "varying mediump vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "uniform vec2 u_dir;\n"
    "void main() {\n"
    "  vec3 c = texture2D(u_tex, v_uv - 2.0 * u_dir).rgb +\n"
    "           texture2D(u_tex, v_uv + 2.0 * u_dir).rgb;\n"
    "  c += 4.0 * (texture2D(u_tex, v_uv - u_dir).rgb +\n"
    "              texture2D(u_tex, v_uv + u_dir).rgb);\n"
    "  c += 6.0 * texture2D(u_tex, v_uv).rgb;\n"
    "  gl_FragColor = vec4(c * 0.0625, 1.0);\n"
    "}\n"
};

static const char *const kFS_final[] = {
    "precision mediump float;\n"
    "varying mediump vec2 v_uv;\n"
    "uniform sampler2D u_lit, u_bloom, u_hud;\n"
    "uniform vec2 u_tex_size, u_scale;\n"
    "uniform vec4 u_fade;\n"
    "uniform float u_bloom_strength, u_world_gamma, u_has_hud, u_vignette, u_gamma;\n"
    "void main() {\n"
    "  vec2 p = v_uv * u_tex_size - 0.5;\n"
    "  vec2 s = clamp((fract(p) - 0.5) * u_scale + 0.5, 0.0, 1.0);\n"
    "  vec2 uv = (floor(p) + s + 0.5) / u_tex_size;\n"
    "  vec3 col = texture2D(u_lit, uv).rgb;\n"
    "  if (u_bloom_strength > 0.0)\n"
    "    col = min(col + texture2D(u_bloom, v_uv).rgb * u_bloom_strength, 1.0);\n"
    "  col = mix(col, u_fade.rgb, u_fade.a);\n"
    "  if (abs(u_world_gamma - 1.0) > 0.001) col = pow(max(col, 0.0), vec3(u_world_gamma));\n"
    "  if (u_has_hud > 0.5) {\n"
    "    vec4 hud = texture2D(u_hud, uv);\n"
    "    col = mix(col, hud.rgb, hud.a);\n"
    "  }\n"
    "  vec2 d = v_uv * 2.0 - 1.0;\n"
    "  col *= clamp(1.0 - u_vignette * dot(d, d), 0.72, 1.0);\n"
    "  if (abs(u_gamma - 1.0) > 0.001) col = pow(max(col, 0.0), vec3(u_gamma));\n"
    "  gl_FragColor = vec4(col, 1.0);\n"
    "}\n"
};

static int gl_world_init(struct rvn_present *p)
{
  static const char *const ln[WL_UNIFORMS] = {
    "u_albedo", "u_depth", "u_norm", "u_vfx", "u_size", "u_view", "u_clip",
    "u_amb", "u_actor", "u_sun_dir", "u_sun_col", "u_fx", "u_fog",
    "u_light_count", "u_light_pos[0]", "u_light_col[0]", "u_has_vfx"
  };
  static const char *const fn[WF_UNIFORMS] = {
    "u_lit", "u_bloom", "u_hud", "u_tex_size", "u_scale", "u_bloom_strength",
    "u_fade", "u_world_gamma", "u_has_hud", "u_vignette", "u_gamma"
  };
  static const GLfloat vertices[] = {-1,-1, 1,-1, -1,1, 1,1};
  const char *const *fragments[] = {kFS_light, kFS_downsample, kFS_blur, kFS_final};
  const GLsizei counts[] = {3, 1, 1, 1};
  struct gl2 *gl = &p->gl;
  struct gl_world *w = &p->world;
  GLint max_u = 0;
  if (!gl2_has_world(gl)) goto fail;
  gl->GetIntegerv(GL_MAX_FRAGMENT_UNIFORM_VECTORS, &max_u);
  if (max_u < 48) goto fail;
  for (unsigned i = 0; i < GLW_PASSES; ++i) {
    GLuint vs = 0, fs = 0;
    GLint ok = 0;
    if (gl_compile(gl, GL_VERTEX_SHADER, i == GLW_FINAL ? kVS : kVS_fbo, &vs))
      goto fail;
    if (gl_compile_sources(gl, GL_FRAGMENT_SHADER, counts[i], fragments[i], &fs)) {
      gl->DeleteShader(vs);
      goto fail;
    }
    w->prog[i] = gl->CreateProgram();
    if (w->prog[i]) {
      gl->AttachShader(w->prog[i], vs);
      gl->AttachShader(w->prog[i], fs);
      gl->LinkProgram(w->prog[i]);
      gl->GetProgramiv(w->prog[i], GL_LINK_STATUS, &ok);
    }
    gl->DeleteShader(vs);
    gl->DeleteShader(fs);
    if (!ok) goto fail;
    w->pos[i] = gl->GetAttribLocation(w->prog[i], "a_pos");
    if (w->pos[i] < 0) goto fail;
  }
  w->final_uv = gl->GetAttribLocation(w->prog[GLW_FINAL], "a_uv");
  if (w->final_uv < 0) goto fail;
  for (unsigned i = 0; i < WL_UNIFORMS; ++i) {
    w->light[i] = gl->GetUniformLocation(w->prog[GLW_LIGHT], ln[i]);
    if (w->light[i] < 0) goto fail;
  }
  for (unsigned i = 0; i < WF_UNIFORMS; ++i) {
    w->final[i] = gl->GetUniformLocation(w->prog[GLW_FINAL], fn[i]);
    if (w->final[i] < 0) goto fail;
  }
  w->downsample[0] = gl->GetUniformLocation(w->prog[GLW_DOWNSAMPLE], "u_tex");
  w->downsample[1] = gl->GetUniformLocation(w->prog[GLW_DOWNSAMPLE], "u_step");
  w->blur[0] = gl->GetUniformLocation(w->prog[GLW_BLUR], "u_tex");
  w->blur[1] = gl->GetUniformLocation(w->prog[GLW_BLUR], "u_dir");
  if (w->downsample[0] < 0 || w->downsample[1] < 0 ||
      w->blur[0] < 0 || w->blur[1] < 0) goto fail;
  gl->GenBuffers(1, &w->vbo);
  if (!w->vbo) goto fail;
  gl->BindBuffer(GL_ARRAY_BUFFER, w->vbo);
  gl->BufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices, GL_STATIC_DRAW);
  if (gl->GetError()) goto fail;
  p->gl_world_ready = 1;
  return 0;
fail:
  gl_world_fini(p);
  return -1;
}

static int gl_world_ensure_targets(struct rvn_present *p, uint32_t width, uint32_t height)
{
  struct gl2 *gl = &p->gl;
  struct gl_world *w = &p->world;
  const uint32_t bw = (width + 3u) / 4u, bh = (height + 3u) / 4u;
  if (w->w == width && w->h == height) return 0;
  gl_world_free_targets(p);
  gl->GenTextures(3, w->out_tex);
  gl->GenTextures(5, w->in_tex[0]);
  gl->GenTextures(5, w->in_tex[1]);
  gl->GenFramebuffers(GLW_FBOS, w->fbo);
  for (unsigned i = 0; i < 13; ++i) {
    const unsigned input = i >= 3, index = input ? (i - 3u) % 5u : i;
    const GLuint tex = input ? w->in_tex[(i - 3u) / 5u][index] : w->out_tex[index];
    const int bloom = !input && index != 0;
    const GLint filter = input && index != GLW_HUD ? GL_NEAREST : GL_LINEAR;
    const GLenum format = GL_RGBA;
    if (!tex) goto fail;
    gl->BindTexture(GL_TEXTURE_2D, tex);
    gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl->TexImage2D(GL_TEXTURE_2D, 0, (GLint)format, (GLsizei)(bloom ? bw : width),
                   (GLsizei)(bloom ? bh : height), 0, format, GL_UNSIGNED_BYTE, NULL);
  }
  for (unsigned i = 0; i < GLW_FBOS; ++i) {
    if (!w->fbo[i]) goto fail;
    gl->BindFramebuffer(GL_FRAMEBUFFER, w->fbo[i]);
    gl->FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                             w->out_tex[i], 0);
    if (gl->CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) goto fail;
  }
  gl->BindFramebuffer(GL_FRAMEBUFFER, 0);
  if (gl->GetError()) goto fail;
  w->in_ring = 0;
  w->in_clip[0][0] = w->in_clip[1][0] = UINT32_MAX;
  w->w = width; w->h = height;
  return 0;
fail:
  gl->BindFramebuffer(GL_FRAMEBUFFER, 0);
  gl_world_free_targets(p);
  p->gl_world_ready = 0;
  return -1;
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
  p->u_tex_size = gl->GetUniformLocation(p->prog, "u_tex_size");
  p->u_scale = gl->GetUniformLocation(p->prog, "u_scale");
  p->u_gamma = gl->GetUniformLocation(p->prog, "u_gamma");
  p->u_vignette = gl->GetUniformLocation(p->prog, "u_vignette");
  if (p->a_pos < 0 || p->a_uv < 0 || p->u_tex < 0 ||
      p->u_tex_size < 0 || p->u_scale < 0 || p->u_gamma < 0 ||
      p->u_vignette < 0) {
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
  gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  (void)gl_world_init(p);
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

  SDL_GL_GetDrawableSize(p->win, &ww, &wh);
  if (ww <= 0 || wh <= 0)
    SDL_GetWindowSize(p->win, &ww, &wh);
  if (ww <= 0 || wh <= 0)
    return 0;
  letterbox(ww, wh, fb->w, fb->h, &dx, &dy, &dw, &dh);
  gl->Viewport(0, 0, ww, wh);
  gl->ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  gl->Clear(GL_COLOR_BUFFER_BIT);
  gl->UseProgram(p->prog);
  gl->ActiveTexture(GL_TEXTURE0);
  gl->BindTexture(GL_TEXTURE_2D, p->texgl);
  if (p->texgl_w != fb->w || p->texgl_h != fb->h) {
    gl->TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)fb->w, (GLsizei)fb->h,
                   0, GL_RGBA, GL_UNSIGNED_BYTE, fb->px);
    p->texgl_w = fb->w;
    p->texgl_h = fb->h;
  } else {
    gl->TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)fb->w, (GLsizei)fb->h,
                      GL_RGBA, GL_UNSIGNED_BYTE, fb->px);
  }
  gl->Uniform1i(p->u_tex, 0);
  {
    const GLfloat gamma = (p->post_gamma_x100 && p->post_gamma_x100 != 100u)
        ? (GLfloat)p->post_gamma_x100 / 100.0f : 1.0f;
    const GLfloat vignette = (GLfloat)p->post_vignette_pct / 100.0f;
    gl->Uniform1f(p->u_gamma, gamma);
    gl->Uniform1f(p->u_vignette, vignette);
  }
  gl->Uniform2f(p->u_tex_size, (GLfloat)fb->w, (GLfloat)fb->h);
  {
    const GLfloat sx = (GLfloat)dw / (GLfloat)fb->w;
    const GLfloat sy = (GLfloat)dh / (GLfloat)fb->h;
    gl->Uniform2f(p->u_scale, sx > 1.0f ? sx : 1.0f,
                  sy > 1.0f ? sy : 1.0f);
  }
  gl->BindBuffer(GL_ARRAY_BUFFER, p->vbo);
  if (ww != p->quad_ww || wh != p->quad_wh || fb->w != p->quad_fw ||
      fb->h != p->quad_fh) {
    /* Clip-space quad; y flips because GL's origin is bottom-left. */
    const float quad[4][4] = {
      { (float)dx / ww * 2.0f - 1.0f, 1.0f - (float)dy / wh * 2.0f, 0.0f, 0.0f },
      { (float)(dx + dw) / ww * 2.0f - 1.0f, 1.0f - (float)dy / wh * 2.0f, 1.0f, 0.0f },
      { (float)dx / ww * 2.0f - 1.0f, 1.0f - (float)(dy + dh) / wh * 2.0f, 0.0f, 1.0f },
      { (float)(dx + dw) / ww * 2.0f - 1.0f, 1.0f - (float)(dy + dh) / wh * 2.0f, 1.0f, 1.0f },
    };
    memcpy(v, quad, sizeof quad);
    gl->BufferData(GL_ARRAY_BUFFER, sizeof v, v, GL_DYNAMIC_DRAW);
    p->quad_ww = ww;
    p->quad_wh = wh;
    p->quad_fw = fb->w;
    p->quad_fh = fb->h;
  }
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
      p->texgl_w = p->texgl_h = 0;
      p->quad_ww = p->quad_wh = 0;
      return -1;
    }
  }
  SDL_GL_SwapWindow(p->win);
  return 0;
}

int rvn_present_has_gpu_world(const struct rvn_present *p)
{
  return p && p->backend == RVN_BACKEND_GLES2 && p->gl_world_ready;
}

static void gl_world_texture(struct gl2 *gl, GLuint tex, unsigned unit)
{
  gl->ActiveTexture(GL_TEXTURE0 + unit);
  gl->BindTexture(GL_TEXTURE_2D, tex);
}

static void gl_world_draw_fbo(struct rvn_present *p, unsigned pass, unsigned target,
                              uint32_t width, uint32_t height)
{
  struct gl2 *gl = &p->gl;
  struct gl_world *w = &p->world;
  gl->BindFramebuffer(GL_FRAMEBUFFER, w->fbo[target]);
  gl->Viewport(0, 0, (GLsizei)width, (GLsizei)height);
  gl->UseProgram(w->prog[pass]);
  gl->BindBuffer(GL_ARRAY_BUFFER, w->vbo);
  gl->EnableVertexAttribArray((GLuint)w->pos[pass]);
  gl->VertexAttribPointer((GLuint)w->pos[pass], 2, GL_FLOAT, GL_FALSE_, 0, NULL);
  gl->BindBuffer(GL_ELEMENT_ARRAY_BUFFER, p->ibo);
}

int rvn_present_world_gpu(struct rvn_present *p, const struct rvn_scene *s,
                          const struct rvn_frame *fb, const struct rvn_frame *hud_overlay_opt)
{
  if (!rvn_present_has_gpu_world(p) || !s || !fb || !fb->px || !fb->w || !fb->h ||
      s->width != fb->w || s->height != fb->h || !valid_world_view(&s->world) ||
      !world_scratch.gbuf_valid || world_scratch.gbuf_w != fb->w ||
      world_scratch.gbuf_h != fb->h || world_scratch.gbuf_scene != s ||
      world_scratch.gbuf_frame != s->frame || world_scratch.gbuf_pixels != fb->px)
    return -1;
  if (count_active_lights(&s->world) > GLW_MAX_LIGHTS)
    return -1;
  if (p->win && SDL_GL_MakeCurrent(p->win, p->ctx) != 0) return -1;
  if (gl_world_ensure_targets(p, fb->w, fb->h)) return -1;
  struct gl2 *gl = &p->gl;
  struct gl_world *w = &p->world;
  const struct rvn_world_view *v = &s->world;
  const struct world_clip clip = world_clip_rect(v, fb->w, fb->h);
  const uint32_t bw = (fb->w + 3u) / 4u, bh = (fb->h + 3u) / 4u;
  const int has_hud = hud_overlay_opt && hud_overlay_opt->px &&
      hud_overlay_opt->w == fb->w && hud_overlay_opt->h == fb->h;
  w->in_ring ^= 1u;
  GLuint *itex = w->in_tex[w->in_ring];
  uint32_t *saved_clip = w->in_clip[w->in_ring];
  const int clip_changed = saved_clip[0] != clip.x0 || saved_clip[1] != clip.y0 ||
      saved_clip[2] != clip.x1 || saved_clip[3] != clip.y1;
  gl_world_texture(gl, itex[GLW_ALBEDO], GLW_ALBEDO);
  gl->TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)fb->w, (GLsizei)fb->h,
                    GL_RGBA, GL_UNSIGNED_BYTE, fb->px);
  const uint32_t depth_y0 = clip_changed ? 0u : clip.y0;
  const uint32_t depth_y1 = clip_changed ? fb->h : clip.y1;
  gl_world_texture(gl, itex[GLW_DEPTH], GLW_DEPTH);
  if (depth_y0 < depth_y1)
    gl->TexSubImage2D(GL_TEXTURE_2D, 0, 0, (GLint)depth_y0, (GLsizei)fb->w,
                      (GLsizei)(depth_y1 - depth_y0), GL_RGBA, GL_UNSIGNED_BYTE,
                      world_scratch.gpu_depth + (size_t)depth_y0 * fb->w * 4u);
  saved_clip[0] = clip.x0; saved_clip[1] = clip.y0;
  saved_clip[2] = clip.x1; saved_clip[3] = clip.y1;
  const uint32_t norm_y0 = world_scratch.gbuf_norm_y0, norm_y1 = world_scratch.gbuf_norm_y1;
  if (norm_y0 < norm_y1) {
    gl_world_texture(gl, itex[GLW_NORM], GLW_NORM);
    gl->TexSubImage2D(GL_TEXTURE_2D, 0, 0, (GLint)norm_y0, (GLsizei)fb->w,
                      (GLsizei)(norm_y1 - norm_y0), GL_RGBA, GL_UNSIGNED_BYTE,
                      world_scratch.gpu_norm + (size_t)norm_y0 * fb->w * 4u);
  }
  if (world_scratch.gbuf_has_vfx) {
    gl_world_texture(gl, itex[GLW_VFX], GLW_VFX);
    gl->TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)fb->w, (GLsizei)fb->h,
                      GL_RGBA, GL_UNSIGNED_BYTE, world_scratch.vfx_premul);
  }
  if (has_hud) {
    gl_world_texture(gl, itex[GLW_HUD], GLW_HUD);
    gl->TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)fb->w, (GLsizei)fb->h,
                      GL_RGBA, GL_UNSIGNED_BYTE, hud_overlay_opt->px);
  }
  gl_world_draw_fbo(p, GLW_LIGHT, GLW_FBO_LIT, fb->w, fb->h);
  for (unsigned i = 0; i < 4; ++i) {
    gl_world_texture(gl, itex[i], i);
    gl->Uniform1i(w->light[WL_ALBEDO + i], (GLint)i);
  }
  gl->Uniform1f(w->light[WL_HAS_VFX], (float)world_scratch.gbuf_has_vfx);
  gl->Uniform4f(w->light[WL_SIZE], (float)fb->w, (float)fb->h,
                1.0f / (float)fb->w, 1.0f / (float)fb->h);
  gl->Uniform3f(w->light[WL_VIEW], (float)(fb->w / 2u), (float)(fb->h / 2u),
                (float)(1u << v->zoom_shift));
  gl->Uniform4f(w->light[WL_CLIP], (float)clip.x0, (float)clip.y0,
                (float)clip.x1, (float)clip.y1);
  const float ar = v->ambient_r / 255.0f, ag = v->ambient_g / 255.0f;
  const float ab = v->ambient_b / 255.0f;
  const float lum = fmaxf(0.10f, 0.299f * ar + 0.587f * ag + 0.114f * ab);
  gl->Uniform4f(w->light[WL_AMB], ar, ag, ab,
                v->diffuse_floor_pct ? v->diffuse_floor_pct / 100.0f : 0.22f);
  gl->Uniform4f(w->light[WL_ACTOR], fmaxf(0.11f, 0.72f * lum + 0.28f * ar),
                fmaxf(0.11f, 0.72f * lum + 0.28f * ag),
                fmaxf(0.11f, 0.72f * lum + 0.28f * ab), v->sun_enable ? 0.62f : 0.44f);
  gl->Uniform4f(w->light[WL_SUN_DIR], v->sun_dx, v->sun_dy, v->sun_dz,
                v->sun_enable ? 1.0f : 0.0f);
  const float sun = v->sun_enable ? (v->sun_gain_x100 ? v->sun_gain_x100 / 100.0f : 1.0f) : 0.0f;
  gl->Uniform3f(w->light[WL_SUN_COL], v->sun_r / 255.0f * sun,
                v->sun_g / 255.0f * sun, v->sun_b / 255.0f * sun);
  gl->Uniform4f(w->light[WL_FX], clamp_pct(v->rim_pct) / 100.0f,
                clamp_pct(v->ao_pct) / 100.0f, v->gain_cap_x100 / 100.0f, 0.0f);
  gl->Uniform4f(w->light[WL_FOG], v->fog_r / 255.0f, v->fog_g / 255.0f,
                v->fog_b / 255.0f, v->fog_enable ? clamp_pct(v->fog_density) / 100.0f : 0.0f);
  GLfloat pos[GLW_MAX_LIGHTS * 4], col[GLW_MAX_LIGHTS * 4];
  unsigned count = 0;
  for (uint32_t i = 0; i < v->light_count && count < GLW_MAX_LIGHTS; ++i) {
    const struct rvn_world_light *l = &v->lights[i];
    if (!l->radius || !l->intensity) continue;
    pos[4*count] = (float)l->x - (float)v->cam_x;
    pos[4*count+1] = (float)l->y - (float)v->cam_y;
    pos[4*count+2] = (float)l->z - (float)v->cam_z;
    pos[4*count+3] = 1.0f / (float)l->radius;
    col[4*count] = l->r / 255.0f; col[4*count+1] = l->g / 255.0f;
    col[4*count+2] = l->b / 255.0f; col[4*count+3] = l->intensity / 255.0f;
    ++count;
  }
  gl->Uniform1i(w->light[WL_COUNT], (GLint)count);
  if (count) {
    gl->Uniform4fv(w->light[WL_POS], (GLsizei)count, pos);
    gl->Uniform4fv(w->light[WL_COL], (GLsizei)count, col);
  }
  gl->DrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
  if (v->bloom_pct) {
    gl_world_draw_fbo(p, GLW_DOWNSAMPLE, GLW_FBO_BLOOM_A, bw, bh);
    gl_world_texture(gl, w->out_tex[0], 0);
    gl->Uniform1i(w->downsample[0], 0);
    gl->Uniform2f(w->downsample[1], 0.5f / fb->w, 0.5f / fb->h);
    gl->DrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
    for (unsigned i = 0; i < 2; ++i) {
      gl_world_draw_fbo(p, GLW_BLUR, i ? GLW_FBO_BLOOM_A : GLW_FBO_BLOOM_B, bw, bh);
      gl_world_texture(gl, w->out_tex[i ? 2 : 1], 0);
      gl->Uniform1i(w->blur[0], 0);
      gl->Uniform2f(w->blur[1], i ? 0.0f : 1.0f / bw, i ? 1.0f / bh : 0.0f);
      gl->DrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
    }
  }
  int ww = 0, wh = 0, dx, dy, dw, dh;
  SDL_GL_GetDrawableSize(p->win, &ww, &wh);
  if (ww <= 0 || wh <= 0) SDL_GetWindowSize(p->win, &ww, &wh);
  if (ww <= 0 || wh <= 0) { gl->BindFramebuffer(GL_FRAMEBUFFER, 0); return 0; }
  letterbox(ww, wh, fb->w, fb->h, &dx, &dy, &dw, &dh);
  gl->BindFramebuffer(GL_FRAMEBUFFER, 0);
  gl->Viewport(0, 0, ww, wh);
  gl->ClearColor(0, 0, 0, 1);
  gl->Clear(GL_COLOR_BUFFER_BIT);
  gl->UseProgram(w->prog[GLW_FINAL]);
  for (unsigned i = 0; i < 3; ++i) {
    gl_world_texture(gl, i == 2 ? itex[GLW_HUD] : w->out_tex[i], i);
    gl->Uniform1i(w->final[WF_LIT + i], (GLint)i);
  }
  gl->Uniform2f(w->final[WF_SIZE], (float)fb->w, (float)fb->h);
  gl->Uniform2f(w->final[WF_SCALE], fmaxf(1.0f, (float)dw / fb->w), fmaxf(1.0f, (float)dh / fb->h));
  gl->Uniform1f(w->final[WF_STRENGTH], clamp_pct(v->bloom_pct) / 100.0f);
  gl->Uniform4f(w->final[WF_FADE], v->fade_r / 255.0f, v->fade_g / 255.0f,
                v->fade_b / 255.0f, v->fade_alpha / 255.0f);
  gl->Uniform1f(w->final[WF_WORLD_GAMMA],
                (v->display_gamma_x100 && v->display_gamma_x100 != 100u)
                    ? (GLfloat)v->display_gamma_x100 / 100.0f : 1.0f);
  gl->Uniform1f(w->final[WF_HAS_HUD], (float)has_hud);
  gl->Uniform1f(w->final[WF_VIGNETTE], p->post_vignette_pct / 100.0f);
  gl->Uniform1f(w->final[WF_GAMMA], p->post_gamma_x100 ? p->post_gamma_x100 / 100.0f : 1.0f);
  gl->BindBuffer(GL_ARRAY_BUFFER, p->vbo);
  if (ww != p->quad_ww || wh != p->quad_wh || fb->w != p->quad_fw || fb->h != p->quad_fh) {
    const float quad[4][4] = {
      {(float)dx / ww * 2 - 1, 1 - (float)dy / wh * 2, 0, 0},
      {(float)(dx + dw) / ww * 2 - 1, 1 - (float)dy / wh * 2, 1, 0},
      {(float)dx / ww * 2 - 1, 1 - (float)(dy + dh) / wh * 2, 0, 1},
      {(float)(dx + dw) / ww * 2 - 1, 1 - (float)(dy + dh) / wh * 2, 1, 1}
    };
    gl->BufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_DYNAMIC_DRAW);
    p->quad_ww = ww; p->quad_wh = wh; p->quad_fw = fb->w; p->quad_fh = fb->h;
  }
  gl->EnableVertexAttribArray((GLuint)w->pos[GLW_FINAL]);
  gl->VertexAttribPointer((GLuint)w->pos[GLW_FINAL], 2, GL_FLOAT, GL_FALSE_, 16, (void *)0);
  gl->EnableVertexAttribArray((GLuint)w->final_uv);
  gl->VertexAttribPointer((GLuint)w->final_uv, 2, GL_FLOAT, GL_FALSE_, 16, (void *)8);
  gl->BindBuffer(GL_ELEMENT_ARRAY_BUFFER, p->ibo);
  gl->DrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
  if (gl->GetError()) { gl_world_free_targets(p); p->gl_world_ready = 0; return -1; }
  SDL_GL_SwapWindow(p->win);
  ++p->frames;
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
#if SDL_VERSION_ATLEAST(2, 0, 12)
    SDL_SetTextureScaleMode(p->tex, SDL_ScaleModeLinear);
#endif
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

void rvn_present_set_postfx(struct rvn_present *p, uint8_t gamma_x100,
                            uint8_t vignette_pct)
{
  if (!p)
    return;
  p->post_gamma_x100 = gamma_x100;
  p->post_vignette_pct = vignette_pct > 100u ? 100u : vignette_pct;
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
