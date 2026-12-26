/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "fmt/cgsr.h"
#include "core/core.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static uint16_t le16(const uint8_t *p)
{
  return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
  return (uint32_t)le16(p) | (uint32_t)le16(p + 2) << 16;
}

const char *rvn_cgsr_strerror(enum rvn_cgsr_err err)
{
  static const char *const messages[] = {
    "success", "invalid argument", "invalid resource format",
    "unsupported resource format", "limit exceeded", "out of memory"
  };
  return (unsigned)err < sizeof messages / sizeof *messages
    ? messages[err] : "unknown resource error";
}

void rvn_cgsr_init(struct rvn_cgsr *c)
{
  if (c) *c = (struct rvn_cgsr){0};
}

void rvn_cgsr_free(struct rvn_cgsr *c)
{
  if (!c) return;
  free(c->states);
  free(c->bitmaps);
  free(c->raw);
  rvn_cgsr_init(c);
}

static enum rvn_cgsr_err parse_states(const uint8_t *p, struct rvn_cgsr *c)
{
  if (c->hdr_size < 8) return RVN_CGSR_ERR_FORMAT;
  c->hdr_version = le32(p);
  c->state_count = le32(p + 4);
  if (c->state_count > RVN_CGSR_MAX_STATES) return RVN_CGSR_ERR_LIMIT;
  uint32_t used = 8u + c->state_count * 76u;
  if (used > c->hdr_size) return RVN_CGSR_ERR_FORMAT;
  if (used < c->hdr_size) {
    c->walkmap_off = 20u + used;
    c->walkmap_len = c->hdr_size - used;
  }
  if (c->state_count) {
    c->states = calloc(c->state_count, sizeof *c->states);
    if (!c->states) return RVN_CGSR_ERR_OOM;
  }
  uint64_t walk_sum = 0;
  int walk_ok = 1;
  for (uint32_t i = 0; i < c->state_count; ++i) {
    const uint8_t *s = p + 8u + i * 76u;
    struct rvn_cgsr_state *state = &c->states[i];
    memcpy(state->name, s, 32);
    state->anim_flags = le32(s + 0x20);
    state->frames = le32(s + 0x24);
    state->anim_flags16 = le16(s + 0x28);
    state->anim_frames = le16(s + 0x2a);
    state->width = le16(s + 0x2c);
    state->height = le16(s + 0x2e);
    state->regx = (int16_t)le16(s + 0x30);
    state->regy = (int16_t)le16(s + 0x32);
    state->regz = (int16_t)le16(s + 0x34);
    state->anim_regx = (int16_t)le16(s + 0x36);
    state->anim_regy = (int16_t)le16(s + 0x38);
    state->anim_regz = (int16_t)le16(s + 0x3a);
    state->world_bm_index = UINT16_MAX;
    state->walk_regx = (int16_t)le16(s + 0x3c);
    state->walk_regy = (int16_t)le16(s + 0x3e);
    state->walk_regz = (int16_t)le16(s + 0x40);
    state->walk_w = le16(s + 0x42);
    state->walk_h = le16(s + 0x44);
    uint64_t cells = (uint64_t)state->walk_w * state->walk_h;
    if (cells > c->walkmap_len - walk_sum)
      walk_ok = 0;
    else
      walk_sum += cells;
  }
  if (walk_ok && walk_sum == 0 && c->walkmap_len == 0) {
    c->walkmap_state = RVN_CGSR_WALKMAP_NONE;
  } else if (walk_ok && walk_sum > 0 && ((walk_sum + 3u) & ~UINT64_C(3)) == c->walkmap_len) {
    c->walkmap_state = RVN_CGSR_WALKMAP_VALID;
    c->walkmap_packed_len = (uint32_t)walk_sum;
    uint32_t cur = 0;
    for (uint32_t i = 0; i < c->state_count; ++i) {
      struct rvn_cgsr_state *s = &c->states[i];
      if (s->walk_w && s->walk_h) {
        s->walk_off = cur;
        cur += (uint32_t)s->walk_w * s->walk_h;
      }
    }
  } else {
    c->walkmap_state = RVN_CGSR_WALKMAP_INVALID;
  }
  return RVN_CGSR_OK;
}

static int i3d_has_valid_header_tables(const uint8_t *p, size_t len, struct rvn_cgsr_i3d_table out[5])
{
  uint64_t prev = 0;
  for (unsigned t = 0; t < 5u; ++t) {
    uint64_t abs_off = 8u + (uint64_t)t * 8u + le32(p + 8u + t * 8u);
    uint32_t cnt = le32(p + 12u + t * 8u);
    if (abs_off < 48u || abs_off < prev || abs_off > len ||
        (t < 4u && cnt && abs_off == len))
      return 0;
    if (t == 4u && abs_off == len) cnt = 0u;
    out[t] = (struct rvn_cgsr_i3d_table){(uint32_t)abs_off, cnt};
    prev = abs_off;
  }
  return 1;
}

struct i3d_legacy_layout {
  uint32_t vc, fc, mc, tc, oc, total_frames;
  uint64_t vo, vpref, fo, mo, to, ob, af;
  uint64_t af_end;
};

static int i3d_parse_legacy_layout(const uint8_t *base, size_t len,
                                   const struct rvn_cgsr_state *states,
                                   uint32_t state_count,
                                   struct i3d_legacy_layout *out)
{
  if (!base || len < 0x75cu + 0x1180u || le32(base + 12u) != 0u) return 0;
  uint32_t vc = le32(base + 4u);
  uint64_t lvo = 8u + (uint64_t)le32(base + 8u);
  uint32_t fc = le32(base + 0x108u);
  uint64_t lfo = 0x10cu + (uint64_t)le32(base + 0x10cu);
  uint32_t mc = le32(base + 0x110u);
  uint32_t tc = le32(base + 0x394u);
  uint32_t oc = le32(base + 0x758u);
  if (!vc || vc > 50000u || !fc || fc > 50000u || mc > 8u || tc > 8u ||
      !oc || oc > 64u || lvo + 4u > lfo || lfo > len)
    return 0;
  uint32_t vpref = le32(base + lvo);
  if (vpref < 4u || lvo + vpref > lfo || lfo - (lvo + vpref) != (uint64_t)vc * 32u ||
      (uint64_t)fc * 6u > len - lfo)
    return 0;
  uint64_t ob = 0x75cu;
  uint64_t sum_f = 0;
  for (uint32_t i = 0; i < oc; ++i) {
    if (!memchr(base + ob + (uint64_t)i * 32u, 0, 32u)) return 0;
    uint32_t mat = le16(base + ob + 0x800u + (uint64_t)i * 2u);
    uint32_t sv = le16(base + ob + 0x880u + (uint64_t)i * 2u);
    uint32_t nv = le16(base + ob + 0x900u + (uint64_t)i * 2u);
    if ((mc && mat >= mc) || (uint64_t)sv + nv > vc) return 0;
    for (uint32_t s = 0; s < 8u; ++s) {
      uint32_t ff = le16(base + ob + 0x980u + (uint64_t)i * 16u + s * 2u);
      uint32_t nf = le16(base + ob + 0xd80u + (uint64_t)i * 16u + s * 2u);
      if ((uint64_t)ff + nf > fc) return 0;
      sum_f += nf;
    }
  }
  if (sum_f != fc) return 0;
  uint64_t af = lfo + (uint64_t)fc * 6u;
  uint64_t first_tpix = len;
  for (uint32_t ti = 0; ti < tc; ++ti) {
    uint64_t at = 0x398u + (uint64_t)ti * 108u;
    uint32_t th = le32(base + at + 8u), tw = le32(base + at + 12u);
    uint32_t bpp = le32(base + at + 84u);
    uint64_t tpix = 0x6f8u + (uint64_t)ti * 4u + (uint64_t)le32(base + 0x6f8u + (uint64_t)ti * 4u);
    if (!tw || !th || tw > 4096u || th > 4096u || (bpp != 16u && bpp != 24u && bpp != 32u) ||
        tpix > len || (uint64_t)tw * th > (len - tpix) / (bpp / 8u))
      return 0;
    if (tpix < first_tpix) first_tpix = tpix;
  }
  if (af > first_tpix) return 0;
  uint64_t avail_recs = (first_tpix - af) / 8u;
  uint32_t total_frames = (uint32_t)(avail_recs / oc);
  uint32_t state_frames = 0;
  for (uint32_t s = 0; s < state_count && states; ++s)
    state_frames += states[s].anim_frames > 1u ? states[s].anim_frames : 1u;
  if (state_frames && state_frames <= total_frames) total_frames = state_frames;
  if (out) {
    *out = (struct i3d_legacy_layout){
      .vc = vc, .fc = fc, .mc = mc, .tc = tc, .oc = oc, .total_frames = total_frames,
      .vo = lvo + vpref, .vpref = vpref, .fo = lfo, .mo = 0x114u, .to = 0x398u, .ob = ob, .af = af,
      .af_end = first_tpix
    };
  }
  return 1;
}

static void parse_i3d(const uint8_t *p, struct rvn_cgsr *c)
{
  c->i3d_legacy_valid = 0;
  if (!c->hdr_size || c->data_size < 48u) return;
  uint32_t flags = le32(p);
  uint32_t version = le32(p + 4);
  c->i3d_flags = flags;
  c->i3d_version = version;
  memset(c->i3d_tables, 0, sizeof c->i3d_tables);
  struct rvn_cgsr_i3d_table tmp[5];
  if (!flags || !i3d_has_valid_header_tables(p, c->data_size, tmp)) {
    c->kind = RVN_CGSR_KIND_EFFECT3D;
    if (i3d_parse_legacy_layout(p, c->data_size, c->states, c->state_count, NULL))
      c->i3d_legacy_valid = 1u;
    return;
  }
  c->kind = RVN_CGSR_KIND_MODEL3D;
  memcpy(c->i3d_tables, tmp, sizeof tmp);
}

static int valid_dims(uint32_t w, uint32_t h)
{
  return w && h && w <= RVN_CGSR_MAX_DIM && h <= RVN_CGSR_MAX_DIM;
}

static int parse_bitmap(const uint8_t *buf, size_t decl_end, uint32_t off,
                        const struct rvn_cgsr *c, struct rvn_cgsr_bitmap *b)
{
  if ((uint64_t)c->data_base + off + 72u > decl_end) return 0;
  uint32_t bm_off = c->data_base + off;
  const uint8_t *p = buf + bm_off;
  b->offset = off;
  b->width = b->raw_width = le32(p);
  b->height = b->raw_height = le32(p + 4);
  b->regx = (int32_t)le32(p + 8);
  b->regy = (int32_t)le32(p + 12);
  b->flags = le32(p + 16);
  b->drawmode = le32(p + 20);
  b->keycolor = le32(p + 24);
  b->data_size = le32(p + 0x44);
  b->data_off = bm_off + 0x48u;
  if ((uint64_t)b->data_off + b->data_size > decl_end) return 0;

  uint32_t *sizes[] = {&b->alias_size, &b->alpha_size, &b->zbuf_size,
                       &b->norm_size, &b->pal_size};
  uint32_t *offsets[] = {&b->alias_off, &b->alpha_off, &b->zbuf_off,
                         &b->norm_off, &b->pal_off};
  for (unsigned i = 0; i < 5; ++i) {
    uint32_t rel_pos = 0x20u + i * 8u;
    uint32_t size = le32(p + rel_pos - 4u);
    *sizes[i] = size;
    if (!size) continue;
    uint64_t stream = (uint64_t)bm_off + rel_pos + le32(p + rel_pos);
    if (stream + size > decl_end) return 0;
    *offsets[i] = (uint32_t)stream;
  }
  if (valid_dims(b->width, b->height)) return 1;
  if ((b->flags & 0xc001u) != 0xc001u || !c->state_count || b->data_size < 12u)
    return 0;
  b->width = c->states[0].width;
  b->height = c->states[0].height;
  b->dim_corrupt = 1;
  return valid_dims(b->width, b->height) &&
    le32(buf + b->data_off + 4) == (b->width + 63u) / 64u &&
    le32(buf + b->data_off + 8) == (b->height + 63u) / 64u;
}

static uint32_t i2d_anim_count(const struct rvn_cgsr_state *st)
{
  return (!st->frames || st->anim_frames > 1u) ? st->anim_frames : 0u;
}

static uint32_t i2d_world_count(const struct rvn_cgsr_state *st)
{
  return i2d_anim_count(st) + (st->frames || !st->anim_frames);
}

static int is_inventory_icon(const struct rvn_cgsr_bitmap *bm)
{
  return bm->width > 0 && bm->height > 0 && bm->regx == 0 && bm->regy == 0 &&
    !(bm->flags & RVN_BM_REG_CENTER);
}

static int solve_inventory_slices(const struct rvn_cgsr *c, uint16_t *prev_cur,
                                  int require_exact_base_dims)
{
  size_t stride = (size_t)c->n_offsets + 1;
  uint16_t icon_run[RVN_CGSR_MAX_OFFSETS + 1];
  uint8_t ways[RVN_CGSR_MAX_OFFSETS + 1] = {1};
  uint32_t pref[RVN_CGSR_MAX_OFFSETS + 2];
  uint16_t last_nonzero[RVN_CGSR_MAX_OFFSETS + 1];
  icon_run[0] = 0;
  for (uint32_t j = 0; j < c->n_offsets; ++j)
    icon_run[j + 1] = is_inventory_icon(&c->bitmaps[j]) ? icon_run[j] + 1u : 0u;

  for (uint32_t i = 0; i < c->state_count; ++i) {
    const struct rvn_cgsr_state *st = &c->states[i];
    uint32_t world = i2d_world_count(st);
    uint16_t last = 0;
    pref[0] = 0;
    for (uint32_t k = 0; k < stride; ++k) {
      pref[k + 1] = pref[k] + ways[k];
      if (ways[k]) last = (uint16_t)k;
      last_nonzero[k] = last;
    }
    memset(ways, 0, stride);
    for (uint32_t end = world + 1; end < stride; ++end) {
      uint32_t icons_end = end - world;
      if (!icon_run[icons_end]) continue;
      if (require_exact_base_dims && (st->frames || !st->anim_frames)) {
        const struct rvn_cgsr_bitmap *base = &c->bitmaps[end - 1];
        if (base->width != st->width || base->height != st->height) continue;
      }
      /* Any predecessor within the trailing icon run can start this state. */
      uint32_t lo = icons_end - icon_run[icons_end];
      uint32_t sum = pref[icons_end] - pref[lo];
      ways[end] = sum < 2 ? sum : 2;
      if (sum == 1) prev_cur[i * stride + end] = last_nonzero[icons_end - 1];
    }
  }
  return ways[c->n_offsets];
}

static enum rvn_cgsr_err resolve_bitmap_slices(struct rvn_cgsr *c)
{
  uint32_t world_count = 0;
  for (uint32_t i = 0; i < c->state_count; ++i)
    world_count += i2d_world_count(&c->states[i]);
  if (world_count > c->n_offsets) return RVN_CGSR_ERR_FORMAT;

  size_t stride = (size_t)c->n_offsets + 1;
  uint16_t *prev_cur = NULL;
  /* Exact-count files use SBitmap dimensions validated by parse_bitmap()
     with valid_dims(): 209 retail world .i2d files have cropped or padded
     bitmaps relative to their logical state dimensions. Match base bitmap
     dimensions to the state first when resolving surplus inventory prefixes. */
  if (world_count < c->n_offsets) {
    if (world_count + c->state_count > c->n_offsets) return RVN_CGSR_ERR_FORMAT;
    /* Parser limits: RVN_CGSR_MAX_STATES = 512, RVN_CGSR_MAX_OFFSETS = 4096.
       At most 512 * 4097 DP cells (~2.1M) and ~4 MiB of predecessors. */
    prev_cur = calloc((size_t)c->state_count * stride, sizeof *prev_cur);
    if (!prev_cur) return RVN_CGSR_ERR_OOM;
    int status = solve_inventory_slices(c, prev_cur, 1);
    if (!status) status = solve_inventory_slices(c, prev_cur, 0);
    if (status != 1) {
      free(prev_cur);
      return RVN_CGSR_ERR_FORMAT;
    }
  }

  uint32_t end = c->n_offsets;
  for (uint32_t i = c->state_count; i-- > 0;) {
    struct rvn_cgsr_state *st = &c->states[i];
    uint32_t anim_start = end - i2d_world_count(st);
    uint32_t inv_start = anim_start;
    if (prev_cur) {
      inv_start = prev_cur[i * stride + end];
      st->inv_bm_start = (uint16_t)inv_start;
      st->inv_bm_count = (uint16_t)(anim_start - inv_start);
    }
    uint32_t anim_count = i2d_anim_count(st);
    if (anim_count) {
      st->anim_bm_start = (uint16_t)anim_start;
      st->anim_bm_count = (uint16_t)anim_count;
    }
    if (st->frames || !st->anim_frames)
      st->world_bm_index = (uint16_t)(end - 1);
    end = inv_start;
  }
  free(prev_cur);
  return RVN_CGSR_OK;
}

static int i3d_compute_state_closes_loop(const struct rvn_cgsr *c, uint32_t state_index);

enum rvn_cgsr_err rvn_cgsr_parse(const uint8_t *buf, size_t len, struct rvn_cgsr *out)
{
  if (!buf || !out) return RVN_CGSR_ERR_ARG;
  if (len > RVN_CGSR_MAX_BYTES) return RVN_CGSR_ERR_LIMIT;
  if (len < 20 || memcmp(buf, "CGSR", 4)) return RVN_CGSR_ERR_FORMAT;
  struct rvn_cgsr c = {
    .n_offsets = le16(buf + 4), .hdr_flags = le16(buf + 6),
    .data_size = le32(buf + 8), .uncomp_size = le32(buf + 12),
    .hdr_size = le32(buf + 16)
  };
  if (c.n_offsets > RVN_CGSR_MAX_OFFSETS) return RVN_CGSR_ERR_LIMIT;
  if (c.data_size != c.uncomp_size) return RVN_CGSR_ERR_UNSUPPORTED;
  if (c.hdr_size > len - 20u || (size_t)c.n_offsets * 4u > len - 20u - c.hdr_size)
    return RVN_CGSR_ERR_FORMAT;
  c.data_base = 20u + c.hdr_size + 4u * c.n_offsets;
  if ((uint64_t)c.data_base + c.data_size > len) return RVN_CGSR_ERR_FORMAT;
  size_t decl_end = (size_t)c.data_base + c.data_size;
  c.payload_len = (uint32_t)(len - c.data_base);
  c.tail_slack = c.payload_len - c.data_size;

  enum rvn_cgsr_err err = c.hdr_size ? parse_states(buf + 20, &c) : RVN_CGSR_OK;
  if (err != RVN_CGSR_OK) goto fail;
  if (c.n_offsets) {
    c.kind = RVN_CGSR_KIND_BITMAPS;
    c.bitmaps = calloc(c.n_offsets, sizeof *c.bitmaps);
    if (!c.bitmaps) { err = RVN_CGSR_ERR_OOM; goto fail; }
    for (uint32_t i = 0; i < c.n_offsets; ++i) {
      uint32_t off = le32(buf + 20u + c.hdr_size + i * 4u);
      size_t bm_end = decl_end;
      if (i + 1u < c.n_offsets) {
        uint32_t next_off = le32(buf + 20u + c.hdr_size + (i + 1u) * 4u);
        if (next_off < off || (uint64_t)c.data_base + next_off > decl_end) {
          err = RVN_CGSR_ERR_FORMAT;
          goto fail;
        }
        bm_end = (size_t)c.data_base + next_off;
      }
      if (!parse_bitmap(buf, bm_end, off, &c, &c.bitmaps[i])) {
        err = RVN_CGSR_ERR_FORMAT;
        goto fail;
      }
    }
    if (c.state_count) {
      err = resolve_bitmap_slices(&c);
      if (err == RVN_CGSR_ERR_OOM) goto fail;
      /* Keep the container usable for raw bitmap decoding and walkmap access
         even when state slices cannot be resolved. */
      c.slice_state = err == RVN_CGSR_OK ? RVN_CGSR_SLICES_VALID : RVN_CGSR_SLICES_INVALID;
    }
  } else {
    parse_i3d(buf + c.data_base, &c);
  }
  c.raw = malloc(len);
  if (!c.raw) { err = RVN_CGSR_ERR_OOM; goto fail; }
  memcpy(c.raw, buf, len);
  c.raw_len = len;
  if (c.kind == RVN_CGSR_KIND_MODEL3D && c.states && c.state_count) {
    for (uint32_t s = 0; s < c.state_count; ++s)
      c.states[s].loop_closed = (uint8_t)i3d_compute_state_closes_loop(&c, s);
  }
  rvn_cgsr_free(out);
  *out = c;
  return RVN_CGSR_OK;
fail:
  rvn_cgsr_free(&c);
  return err;
}

const char *rvn_cgsr_state_base_name(const char *state_name, uint32_t *out_weight)
{
  if (out_weight) *out_weight = 0;
  if (!state_name) return "";
  const char *p = state_name;
  uint32_t weight = 0;
  while (*p >= '0' && *p <= '9') {
    uint32_t digit = (uint32_t)(*p++ - '0');
    if (weight > (UINT32_MAX - digit) / 10u) return state_name;
    weight = weight * 10u + digit;
  }
  if (p == state_name || *p != ':') return state_name;
  if (out_weight) *out_weight = weight;
  return p + 1;
}

static unsigned char ascii_lower(unsigned char c)
{
  return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static int ascii_equal(const char *a, const char *b)
{
  while (*a && ascii_lower((unsigned char)*a) == ascii_lower((unsigned char)*b)) {
    ++a;
    ++b;
  }
  return *a == *b;
}

int rvn_cgsr_find_state(const struct rvn_cgsr *c, const char *base_name,
                        uint32_t *out_state_index)
{
  if (!c || !c->states || !base_name || !*base_name) return 0;
  uint32_t best = UINT32_MAX, best_weight = 0;
  for (uint32_t i = 0; i < c->state_count; ++i) {
    uint32_t weight;
    const char *name = rvn_cgsr_state_base_name(c->states[i].name, &weight);
    if ((best == UINT32_MAX || weight > best_weight) && ascii_equal(name, base_name)) {
      best = i;
      best_weight = weight;
    }
  }
  if (best == UINT32_MAX) return 0;
  if (out_state_index) *out_state_index = best;
  return 1;
}

static int32_t clamp_i32(int64_t value)
{
  if (value < INT32_MIN) return INT32_MIN;
  if (value > INT32_MAX) return INT32_MAX;
  return (int32_t)value;
}

enum rvn_cgsr_err rvn_cgsr_i2d_resolve(const struct rvn_cgsr *c, uint32_t state_index,
                                      uint32_t frame_index, int prefer_anim,
                                      uint32_t *out_bm_index, int32_t *out_regx,
                                      int32_t *out_regy)
{
  return rvn_cgsr_i2d_resolve_z(c, state_index, frame_index, prefer_anim,
    out_bm_index, out_regx, out_regy, NULL);
}

enum rvn_cgsr_err rvn_cgsr_i2d_resolve_z(const struct rvn_cgsr *c, uint32_t state_index,
  uint32_t frame_index, int prefer_anim, uint32_t *out_bm_index,
  int32_t *out_regx, int32_t *out_regy, int32_t *out_regz)
{
  if (!c || c->kind != RVN_CGSR_KIND_BITMAPS || !c->n_offsets || !c->bitmaps || !out_bm_index)
    return RVN_CGSR_ERR_ARG;
  if (c->slice_state == RVN_CGSR_SLICES_INVALID) return RVN_CGSR_ERR_FORMAT;

  const struct rvn_cgsr_state *st = NULL;
  uint32_t idx = frame_index;
  int use_anim = 0;
  if (c->state_count) {
    if (!c->states || state_index >= c->state_count) return RVN_CGSR_ERR_ARG;
    st = &c->states[state_index];
    use_anim = (prefer_anim || st->world_bm_index == UINT16_MAX) && st->anim_bm_count;
    idx = use_anim ? st->anim_bm_start + (frame_index % st->anim_bm_count) : st->world_bm_index;
    if (idx >= c->n_offsets) return RVN_CGSR_ERR_FORMAT;
  } else if (state_index || frame_index >= c->n_offsets) {
    return RVN_CGSR_ERR_ARG;
  }

  const struct rvn_cgsr_bitmap *bm = &c->bitmaps[idx];
  int32_t rx = (bm->flags & RVN_BM_REG_CENTER) ? (int32_t)(bm->width / 2u) : bm->regx;
  int32_t ry = (bm->flags & RVN_BM_REG_CENTER) ? (int32_t)(bm->height / 2u) : bm->regy;
  int has_state_reg = st && (st->regx || st->regy);
  if (use_anim && (st->anim_regx || st->anim_regy)) {
    rx = clamp_i32((int64_t)rx - (int64_t)st->anim_regx);
    ry = clamp_i32((int64_t)ry - (int64_t)st->anim_regy);
  } else if (has_state_reg) {
    rx = use_anim ? clamp_i32((int64_t)rx + st->regx) : st->regx;
    ry = use_anim ? clamp_i32((int64_t)ry + st->regy) : st->regy;
  }
  *out_bm_index = idx;
  if (out_regx) *out_regx = rx;
  if (out_regy) *out_regy = ry;
  if (out_regz) *out_regz = st ? ((use_anim && st->anim_regz != 0) ?
    (int32_t)st->anim_regz : (int32_t)st->regz) : 0;
  return RVN_CGSR_OK;
}

enum { I3D_VERTEX_PREFIX = 8, I3D_VERTEX_BYTES = 32, I3D_MATERIAL_BYTES = 80 };

struct i3d_vec {
  int32_t x, y, z;
};

static int32_t i3d_coord_q16(uint32_t bits)
{
  unsigned exp = (bits >> 23) & 255u;
  /* Reserve INT32_MIN for invalid values. Round toward zero. */
  if (exp >= 142u) return INT32_MIN;
  if (exp < 111u) return 0;
  uint32_t mantissa = (bits & UINT32_C(0x7fffff)) | UINT32_C(0x800000);
  int32_t magnitude = (int32_t)(exp >= 134u ? mantissa << (exp - 134u) :
                                             mantissa >> (134u - exp));
  return bits >> 31 ? -magnitude : magnitude;
}

static int32_t i3d_unit_q16(uint32_t bits)
{
  unsigned exp = (bits >> 23) & 255u;
  if (exp == 255u) return INT32_MIN;
  if (bits >> 31) return 0;
  if (exp >= 127u) return 65536;
  return i3d_coord_q16(bits);
}

static struct i3d_vec i3d_read_vec(const uint8_t *p)
{
  return (struct i3d_vec){
    i3d_coord_q16(le32(p)), i3d_coord_q16(le32(p + 4)), i3d_coord_q16(le32(p + 8))
  };
}

static const uint8_t *i3d_vertices(const struct rvn_cgsr *c)
{
  return c->raw + c->data_base + c->i3d_tables[1].off + I3D_VERTEX_PREFIX;
}

static int i3d_scan_vertex_bbox(const uint8_t *verts, uint32_t vc,
                                  struct rvn_cgsr_i3d_info *info)
{
  const uint8_t *p = verts;
  for (uint32_t i = 0; i < vc; ++i, p += I3D_VERTEX_BYTES) {
    struct i3d_vec pos = i3d_read_vec(p);
    if (pos.x == INT32_MIN || pos.y == INT32_MIN || pos.z == INT32_MIN)
      return 0;
    for (unsigned off = 12; off <= 20; off += 4) {
      if (i3d_coord_q16(le32(p + off)) == INT32_MIN) return 0;
    }
    if (pos.x < info->min_x_q16) info->min_x_q16 = pos.x;
    if (pos.y < info->min_y_q16) info->min_y_q16 = pos.y;
    if (pos.z < info->min_z_q16) info->min_z_q16 = pos.z;
    if (pos.x > info->max_x_q16) info->max_x_q16 = pos.x;
    if (pos.y > info->max_y_q16) info->max_y_q16 = pos.y;
    if (pos.z > info->max_z_q16) info->max_z_q16 = pos.z;
  }
  return 1;
}

static enum rvn_cgsr_err i3d_finish_base_rgb(const uint8_t *mat_rgb_ptr, int has_mat,
                                             struct rvn_cgsr_i3d_info *info,
                                             uint32_t state_count, uint32_t data_size)
{
  int32_t diffuse[3] = {65536, 65536, 65536};
  if (has_mat) {
    for (unsigned i = 0; i < 3; ++i) {
      diffuse[i] = i3d_unit_q16(le32(mat_rgb_ptr + 4u * i));
      if (diffuse[i] == INT32_MIN) return RVN_CGSR_ERR_FORMAT;
    }
  }
  int tint = diffuse[0] > 58982 && diffuse[1] > 58982 && diffuse[2] > 58982;
  struct rvn_hash hash;
  rvn_hash_init(&hash);
  if (tint) {
    rvn_hash_u32(&hash, info->vertex_count);
    rvn_hash_u32(&hash, info->face_count);
    rvn_hash_u32(&hash, state_count);
    rvn_hash_u32(&hash, data_size);
  }
  for (unsigned i = 0; i < 3; ++i) {
    unsigned channel = (uint32_t)diffuse[i] * 255u / 65536u;
    if (tint) {
      unsigned byte = (unsigned)((hash.h >> (i * 8u)) & 255u);
      unsigned color = 56u + byte * (232u - 56u) / 255u;
      channel = (channel * 3u + color) / 4u;
    }
    info->base_rgb[i] = (uint8_t)(channel < 56u ? 56u : channel > 232u ? 232u : channel);
  }
  return RVN_CGSR_OK;
}

enum rvn_cgsr_err rvn_cgsr_i3d_inspect(const struct rvn_cgsr *c, struct rvn_cgsr_i3d_info *out)
{
  if (!c || !out) return RVN_CGSR_ERR_ARG;
  if (c->kind == RVN_CGSR_KIND_EFFECT3D && c->i3d_legacy_valid) {
    if (!c->raw || (uint64_t)c->data_base + c->data_size > c->raw_len)
      return RVN_CGSR_ERR_FORMAT;
    struct i3d_legacy_layout lay;
    const uint8_t *base = c->raw + c->data_base;
    if (!i3d_parse_legacy_layout(base, c->data_size, c->states, c->state_count, &lay))
      return RVN_CGSR_ERR_FORMAT;
    struct rvn_cgsr_i3d_info info = {
      .vertex_count = lay.vc, .face_count = lay.fc, .material_count = lay.mc,
      .texture_count = lay.tc, .bone_count = lay.oc,
      .min_x_q16 = INT32_MAX, .min_y_q16 = INT32_MAX, .min_z_q16 = INT32_MAX,
      .max_x_q16 = INT32_MIN, .max_y_q16 = INT32_MIN, .max_z_q16 = INT32_MIN
    };
    if (!i3d_scan_vertex_bbox(base + lay.vo, lay.vc, &info)) return RVN_CGSR_ERR_FORMAT;
    enum rvn_cgsr_err err = i3d_finish_base_rgb(base + lay.mo + 4u, lay.mc > 0u, &info,
                                                c->state_count, c->data_size);
    if (err != RVN_CGSR_OK) return err;
    *out = info;
    return RVN_CGSR_OK;
  }
  if (c->kind != RVN_CGSR_KIND_MODEL3D) return RVN_CGSR_ERR_UNSUPPORTED;
  if (!c->raw || (uint64_t)c->data_base + c->data_size > c->raw_len)
    return RVN_CGSR_ERR_FORMAT;
  const struct rvn_cgsr_i3d_table *t = c->i3d_tables;
  for (unsigned i = 0; i < 5; ++i) {
    if (t[i].off > c->data_size || (i && t[i].off < t[i - 1].off))
      return RVN_CGSR_ERR_FORMAT;
  }

  uint32_t vlen = t[2].off - t[1].off, mlen = t[4].off - t[3].off;
  uint32_t flen = t[3].off - t[2].off, tlen = c->data_size - t[4].off;
  if (flen < (uint64_t)t[1].count * 6u || (t[3].count && !tlen))
    return RVN_CGSR_ERR_FORMAT;
  if (!t[0].count) {
    if (vlen || mlen) return RVN_CGSR_ERR_FORMAT;
    *out = (struct rvn_cgsr_i3d_info){
      .face_count = t[1].count, .material_count = t[2].count,
      .texture_count = t[3].count, .bone_count = t[4].count,
      .base_rgb = {180, 172, 160}
    };
    return RVN_CGSR_OK;
  }
  if ((uint64_t)t[0].count * I3D_VERTEX_BYTES + I3D_VERTEX_PREFIX != vlen ||
      (uint64_t)t[2].count * I3D_MATERIAL_BYTES != mlen)
    return RVN_CGSR_ERR_FORMAT;

  struct rvn_cgsr_i3d_info info = {
    .vertex_count = t[0].count, .face_count = t[1].count, .material_count = t[2].count,
    .texture_count = t[3].count, .bone_count = t[4].count,
    .min_x_q16 = INT32_MAX, .min_y_q16 = INT32_MAX, .min_z_q16 = INT32_MAX,
    .max_x_q16 = INT32_MIN, .max_y_q16 = INT32_MIN, .max_z_q16 = INT32_MIN
  };
  if (!i3d_scan_vertex_bbox(i3d_vertices(c), info.vertex_count, &info))
    return RVN_CGSR_ERR_FORMAT;
  enum rvn_cgsr_err err = i3d_finish_base_rgb(c->raw + c->data_base + t[3].off + 4u,
                                              info.material_count > 0u, &info,
                                              c->state_count, c->data_size);
  if (err != RVN_CGSR_OK) return err;
  *out = info;
  return RVN_CGSR_OK;
}

static enum rvn_cgsr_err i3d_metrics_from_info(const struct rvn_cgsr *c,
                                              const struct rvn_cgsr_i3d_info *info,
                                              uint32_t state_index,
                                              uint32_t *out_w, uint32_t *out_h,
                                              int32_t *out_regx, int32_t *out_regy)
{
  if (!info->vertex_count) return RVN_CGSR_ERR_UNSUPPORTED;
  if (c->state_count ? !c->states || state_index >= c->state_count : state_index != 0)
    return RVN_CGSR_ERR_ARG;

  const struct rvn_cgsr_state *st = c->state_count ? &c->states[state_index] : NULL;
  uint32_t w, h;
  int32_t rx = 0, ry = 0;
  if (st && valid_dims(st->width, st->height)) {
    w = st->width;
    h = st->height;
    rx = st->regx;
    ry = st->regy;
  } else {
    int64_t ground = (int64_t)info->max_x_q16 - info->min_x_q16 +
                     (int64_t)info->max_z_q16 - info->min_z_q16;
    int64_t height = (int64_t)info->max_y_q16 - info->min_y_q16;
    /* Size the fallback at eight pixels per model unit. */
    int64_t width_px = 16 + ground / 8192;
    int64_t height_px = 16 + (height + ground / 2) / 8192;
    if (width_px < 16) width_px = 16;
    if (height_px < 16) height_px = 16;
    w = (uint32_t)(width_px < 128 ? width_px : 128);
    h = (uint32_t)(height_px < 128 ? height_px : 128);
  }
  if (!rx && !ry) {
    rx = (int32_t)(w / 2u);
    ry = (int32_t)(h - h / 8u);
  }
  *out_w = w;
  *out_h = h;
  if (out_regx) *out_regx = rx;
  if (out_regy) *out_regy = ry;
  return RVN_CGSR_OK;
}

enum rvn_cgsr_err rvn_cgsr_i3d_metrics(const struct rvn_cgsr *c, uint32_t state_index,
                                      uint32_t *out_w, uint32_t *out_h,
                                      int32_t *out_regx, int32_t *out_regy)
{
  if (!out_w || !out_h) return RVN_CGSR_ERR_ARG;
  struct rvn_cgsr_i3d_info info;
  enum rvn_cgsr_err err = rvn_cgsr_i3d_inspect(c, &info);
  if (err != RVN_CGSR_OK) return err;
  return i3d_metrics_from_info(c, &info, state_index, out_w, out_h, out_regx, out_regy);
}

struct i3d_projection {
  int64_t u, v, depth;
};

static void i3d_rotate_xz(struct i3d_vec vec, uint8_t facing, int64_t *rx, int64_t *rz)
{
  static const int16_t cos_q14[8] = {-16384, -11585, 0, 11585, 16384, 11585, 0, -11585};
  static const int16_t sin_q14[8] = {0, -11585, -16384, -11585, 0, 11585, 16384, 11585};
  if (facing == 4u) {
    *rx = vec.x;
    *rz = vec.z;
    return;
  }
  int64_t cosine = cos_q14[facing], sine = sin_q14[facing];
  *rx = (cosine * vec.x - sine * vec.z) / 16384;
  *rz = (sine * vec.x + cosine * vec.z) / 16384;
}

static struct i3d_projection i3d_project(const uint8_t *p, uint8_t facing)
{
  struct i3d_vec pos = i3d_read_vec(p);
  int64_t rx, rz;
  i3d_rotate_xz(pos, facing, &rx, &rz);
  int64_t ground = rx + rz;
  /* Floor the signed half-sum independently of the compiler's right shift. */
  int64_t half = (ground - (ground < 0 && ground % 2 != 0)) / 2;
  return (struct i3d_projection){rx - rz, half - pos.y, ground + pos.y};
}

static void i3d_outline(uint8_t *rgba, int32_t w, int32_t h)
{
  for (int32_t y = 0; y < h; ++y) {
    for (int32_t x = 0; x < w; ++x) {
      uint8_t *p = rgba + ((size_t)y * w + x) * 4u;
      /* Depths identify splats. Outlines and finalized splats have alpha 255. */
      if (!p[3] || p[3] == 255u) continue;
      for (int32_t yy = y - 1; yy <= y + 1; ++yy) {
        if (yy < 0 || yy >= h) continue;
        for (int32_t xx = x - 1; xx <= x + 1; ++xx) {
          if (xx < 0 || xx >= w) continue;
          uint8_t *neighbor = rgba + ((size_t)yy * w + xx) * 4u;
          if (neighbor[3]) continue;
          neighbor[0] = 24;
          neighbor[1] = 20;
          neighbor[2] = 18;
          neighbor[3] = 255;
        }
      }
      p[3] = 255;
    }
  }
}

static void i3d_raster(const struct rvn_cgsr *c, const struct rvn_cgsr_i3d_info *info,
                       uint32_t anim_frames, uint32_t frame_index, uint8_t facing,
                       uint8_t *rgba, int32_t w, int32_t h)
{
  memset(rgba, 0, (size_t)w * h * 4u);
  const uint8_t *verts = i3d_vertices(c);
  struct i3d_projection min = i3d_project(verts, facing), max = min;
  const uint8_t *p = verts + I3D_VERTEX_BYTES;
  for (uint32_t i = 1; i < info->vertex_count; ++i, p += I3D_VERTEX_BYTES) {
    struct i3d_projection v = i3d_project(p, facing);
    if (v.u < min.u) min.u = v.u;
    if (v.v < min.v) min.v = v.v;
    if (v.depth < min.depth) min.depth = v.depth;
    if (v.u > max.u) max.u = v.u;
    if (v.v > max.v) max.v = v.v;
    if (v.depth > max.depth) max.depth = v.depth;
  }

  int32_t inset_x = w >= 6 ? 2 : (w >= 4 ? 1 : 0);
  int32_t inset_y = h >= 6 ? 2 : (h >= 4 ? 1 : 0);
  int32_t fit_w = w - 1 - 2 * inset_x, fit_h = h - 1 - 2 * inset_y;
  int32_t bob_room = 0, bob = 0;
  if (anim_frames > 1 && fit_h >= 4) {
    uint32_t phase = frame_index % anim_frames;
    uint32_t distance = phase <= anim_frames / 2u ? phase : anim_frames - phase;
    bob_room = 2;
    bob = (int32_t)(2u * distance / (anim_frames / 2u));
  }
  fit_h -= bob_room;
  int64_t span_u = max.u - min.u, span_v = max.v - min.v;
  int64_t scale_num = 0, scale_den = 1;
  if (span_u && (!span_v || fit_w * span_v <= fit_h * span_u)) {
    scale_num = fit_w;
    scale_den = span_u;
  } else if (span_v) {
    scale_num = fit_h;
    scale_den = span_v;
  }
  int32_t left = inset_x + (fit_w - (int32_t)(span_u * scale_num / scale_den)) / 2;
  int32_t top = inset_y + bob_room - bob +
    (fit_h - (int32_t)(span_v * scale_num / scale_den)) / 2;
  int64_t depth_span = max.depth - min.depth;

  p = verts;
  for (uint32_t i = 0; i < info->vertex_count; ++i, p += I3D_VERTEX_BYTES) {
    struct i3d_projection v = i3d_project(p, facing);
    int32_t x = left + (int32_t)((v.u - min.u) * scale_num / scale_den);
    int32_t y = top + (int32_t)((v.v - min.v) * scale_num / scale_den);
    uint8_t depth = depth_span ? (uint8_t)(1 + (v.depth - min.depth) * 253 / depth_span) : 1;
    struct i3d_vec normal = i3d_read_vec(p + 12);
    int64_t n_rx, n_rz;
    i3d_rotate_xz(normal, facing, &n_rx, &n_rz);
    int64_t dot = n_rx * 3 + (int64_t)normal.y * 4 - n_rz * 3;
    int64_t shade = 192 + dot / 8192;
    shade = shade < 128 ? 128 : shade > 256 ? 256 : shade;
    for (int32_t yy = y - 1; yy <= y + 1; ++yy) {
      if (yy < 0 || yy >= h) continue;
      for (int32_t xx = x - 1; xx <= x + 1; ++xx) {
        if (xx < 0 || xx >= w) continue;
        uint8_t *pixel = rgba + ((size_t)yy * w + xx) * 4u;
        if (pixel[3] >= depth) continue;
        for (unsigned ch = 0; ch < 3; ++ch)
          pixel[ch] = (uint8_t)(info->base_rgb[ch] * shade / 256);
        pixel[3] = depth;
      }
    }
  }
  i3d_outline(rgba, w, h);
}

/* All offsets below are relative to the model data, including embedded bitmaps. */
struct i3d_matrix { float a[12]; };
struct i3d_object {
  struct i3d_matrix local, world;
  int64_t parent;
  unsigned mark;
};
struct i3d_texture { uint32_t w, h; uint8_t *rgba; };
struct i3d_vertex { float x, y, z, nx, ny, nz, u, v; };

static int i3d_range(size_t len, uint64_t off, uint64_t count, uint32_t stride)
{
  return off <= len && count <= (len - off) / stride;
}

static float i3d_float(const uint8_t *p)
{
  uint32_t bits = le32(p);
  float f;
  memcpy(&f, &bits, sizeof f);
  return f;
}

static int32_t i3d_signed(uint32_t w, unsigned bits)
{
  uint32_t mask = bits == 32u ? UINT32_MAX : (UINT32_C(1) << bits) - 1u;
  w &= mask;
  return (w & (UINT32_C(1) << (bits - 1u))) ?
    -(int32_t)(mask - w) - 1 : (int32_t)w;
}

static struct i3d_matrix i3d_multiply(struct i3d_matrix a, struct i3d_matrix b)
{
  struct i3d_matrix r;
  for (unsigned y = 0; y < 3; ++y) {
    for (unsigned x = 0; x < 4; ++x) {
      r.a[y * 4 + x] = x == 3 ? a.a[y * 4 + 3] : 0.0f;
      for (unsigned k = 0; k < 3; ++k)
        r.a[y * 4 + x] += a.a[y * 4 + k] * b.a[k * 4 + x];
    }
  }
  return r;
}

static int i3d_track(const uint8_t *base, size_t len, uint64_t table,
                     uint32_t state, uint64_t *keys, uint32_t *count, int64_t *parent)
{
  uint64_t td = table + (uint64_t)state * 12u;
  if (!i3d_range(len, td, 1, 12)) return 0;
  *count = le32(base + td + 4);
  *keys = td + 8u + le32(base + td + 8);
  *parent = i3d_signed(le32(base + td), 32u);
  return i3d_range(len, *keys, *count, 4);
}

static void i3d_local_trs(const uint8_t *base, uint64_t keys,
                         uint32_t count, uint32_t target,
                         float t[3], float r[3], float s[3])
{
  for (unsigned k = 0; k < 3; ++k) { t[k] = r[k] = 0; s[k] = 1; }
  int64_t cur = 0;
  unsigned seen = 0;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t w = le32(base + keys + (uint64_t)i * 4u), type = w & 3u;
    if (!type) {
      unsigned op = w & 255u;
      int32_t sv = i3d_signed(w >> 8, 24);
      if (op == 4u) {
        cur += sv;
        seen = 0;
        if (cur > (int64_t)target) break;
      } else if (op >= 8u && op <= 40u && !(op & 3u)) {
        unsigned channel = (op - 8u) / 4u;
        unsigned bit = 1u << channel;
        /* Channels arrive in order within a frame, but may be omitted. */
        if (seen >= bit) {
          ++cur;
          seen = 0;
          if (cur > (int64_t)target) break;
        }
        seen |= bit;
        float *values = channel < 3 ? t : channel < 6 ? r : s;
        values[channel % 3u] = (float)sv / 256.0f;
      }
    } else {
      unsigned lowbit = 1u << ((type - 1u) * 3u);
      if (seen >= lowbit) {
        ++cur;
        seen = 0;
        if (cur > (int64_t)target) break;
      }
      seen |= 7u * lowbit;
      for (unsigned k = 0; k < 3; ++k) {
        uint32_t v = (w >> (2u + k * 10u)) & 1023u;
        if (type == 1) t[k] = (float)i3d_signed(v, 10) / 4.0f;
        if (type == 2) r[k] = (float)i3d_signed(v, 10) * (3.14159265358979323846f / 512.0f);
        if (type == 3) s[k] = (float)v / 64.0f;
      }
    }
  }
}

static struct i3d_matrix i3d_trs_to_matrix(const float t[3], const float r[3],
                                         const float s[3])
{
  float cx = cosf(r[0]), sx = sinf(r[0]), cy = cosf(r[1]), sy = sinf(r[1]);
  float cz = cosf(r[2]), sz = sinf(r[2]);
  struct i3d_matrix m = {{
    cz*cy*s[0], (cz*sy*sx-sz*cx)*s[1], (cz*sy*cx+sz*sx)*s[2], t[0],
    sz*cy*s[0], (sz*sy*sx+cz*cx)*s[1], (sz*sy*cx-cz*sx)*s[2], t[1],
    -sy*s[0], cy*sx*s[1], cy*cx*s[2], t[2]
  }};
  return m;
}

static void i3d_decode_packed_8(const uint8_t *base, size_t len, uint64_t rec,
                                int64_t parent, struct rvn_cgsr_i3d_trs *out)
{
  const float pi = 3.14159265358979323846f;
  out->parent = parent;
  out->s[0] = out->s[1] = out->s[2] = 1.0f;
  if (rec + 8u <= len) {
    uint32_t w0 = le32(base + rec), w1 = le32(base + rec + 4u);
    out->t[0] = (float)((int32_t)(w0 & 0xfffu) - 0x800) / 4.0f;
    out->t[1] = (float)((int32_t)((w0 >> 12) & 0xfffu) - 0x800) / 4.0f;
    out->t[2] = (float)((int32_t)(((w0 >> 24) | ((w1 & 0xfu) << 8)) & 0xfffu) - 0x800) / 4.0f;
    out->r[0] = (float)((int32_t)((w1 >> 4) & 0x1ffu) - 0x100) * (pi / 256.0f);
    out->r[1] = (float)((int32_t)((w1 >> 13) & 0x1ffu) - 0x100) * (pi / 256.0f);
    out->r[2] = (float)((int32_t)((w1 >> 22) & 0x1ffu) - 0x100) * (pi / 256.0f);
  } else {
    out->t[0] = out->t[1] = out->t[2] = out->r[0] = out->r[1] = out->r[2] = 0.0f;
  }
}

static void i3d_decode_legacy_frame(const uint8_t *base, size_t len,
                                    const struct i3d_legacy_layout *lay,
                                    uint32_t obj_idx, uint32_t global_frame,
                                    struct rvn_cgsr_i3d_trs *out)
{
  if (!lay->total_frames || lay->af_end > len) {
    *out = (struct rvn_cgsr_i3d_trs){.s = {1.0f, 1.0f, 1.0f}, .parent = -1};
    return;
  }
  uint32_t gf = global_frame < lay->total_frames ? global_frame : lay->total_frames - 1u;
  uint64_t rec = lay->af + ((uint64_t)obj_idx * lay->total_frames + gf) * 8u;
  if (rec > lay->af_end || lay->af_end - rec < 8u) {
    *out = (struct rvn_cgsr_i3d_trs){.s = {1.0f, 1.0f, 1.0f}, .parent = -1};
    return;
  }
  i3d_decode_packed_8(base, (size_t)lay->af_end, rec, -1, out);
}

static int i3d_eval_v1_frame(const uint8_t *base, size_t len, uint64_t table,
                             uint32_t st_idx, uint32_t frame_idx,
                             struct rvn_cgsr_i3d_trs *out)
{
  uint64_t td = table + (uint64_t)st_idx * 8u;
  if (!i3d_range(len, td, 1u, 8u)) {
    td = table;
    if (!i3d_range(len, td, 1u, 8u)) return 0;
  }
  int64_t parent = i3d_signed(le32(base + td), 32u);
  uint64_t recs = td + 4u + (uint64_t)le32(base + td + 4u);
  if (!i3d_range(len, recs, 1u, 8u)) return 0;
  uint64_t rec = recs + (uint64_t)frame_idx * 8u;
  if (rec + 8u > len) rec = recs;
  i3d_decode_packed_8(base, len, rec, parent, out);
  return 1;
}

static int i3d_eval_world_matrices(const struct rvn_cgsr *c, const struct rvn_cgsr_i3d_trs *bones,
                                   uint32_t state_index, uint32_t anim_frames, uint32_t frame_index,
                                   struct i3d_object *objects, uint32_t oc, uint32_t *path)
{
  const uint8_t *base = c->raw + c->data_base;
  size_t len = c->data_size;
  struct i3d_legacy_layout lay = {0};
  int legacy = (c->kind == RVN_CGSR_KIND_EFFECT3D && c->i3d_legacy_valid);
  if (legacy && !i3d_parse_legacy_layout(base, len, c->states, c->state_count, &lay))
    return 0;
  uint64_t oo = 0;
  if (!legacy) oo = 48u + (uint64_t)le32(base + 48u);

  for (uint32_t i = 0; i < oc; ++i) {
    if (bones) {
      for (unsigned k = 0; k < 3; ++k) {
        if (!isfinite(bones[i].t[k]) || !isfinite(bones[i].r[k]) || !isfinite(bones[i].s[k]))
          return 0;
      }
      objects[i].parent = bones[i].parent;
      objects[i].local = i3d_trs_to_matrix(bones[i].t, bones[i].r, bones[i].s);
      continue;
    }
    if (legacy) {
      uint32_t prev = 0;
      uint32_t st = state_index < c->state_count ? state_index : 0u;
      for (uint32_t s = 0; s < st && s < c->state_count; ++s)
        prev += c->states[s].anim_frames > 1u ? c->states[s].anim_frames : 1u;
      uint32_t st_af = rvn_cgsr_i3d_state_frame_count(c, state_index);
      uint32_t lf = frame_index % st_af;
      struct rvn_cgsr_i3d_trs trs;
      i3d_decode_legacy_frame(base, len, &lay, i, lay.total_frames ? (prev + lf) : 0u, &trs);
      objects[i].parent = -1;
      objects[i].local = i3d_trs_to_matrix(trs.t, trs.r, trs.s);
      continue;
    }
    uint64_t ob = oo + (uint64_t)i * 48u, keys;
    uint64_t table = ob + 44u + le32(base + ob + 44u);
    uint32_t count, st = state_index < c->state_count ? state_index : 0u;
    uint32_t f = anim_frames ? frame_index % anim_frames : frame_index;
    if (c->i3d_version == 1u) {
      struct rvn_cgsr_i3d_trs trs;
      if (!i3d_eval_v1_frame(base, len, table, st, f, &trs)) return 0;
      objects[i].parent = trs.parent;
      objects[i].local = i3d_trs_to_matrix(trs.t, trs.r, trs.s);
      continue;
    }
    if (!i3d_track(base, len, table, st, &keys, &count, &objects[i].parent) &&
        !i3d_track(base, len, table, 0u, &keys, &count, &objects[i].parent))
      return 0;
    float t[3], r[3], s[3];
    i3d_local_trs(base, keys, count,
                  anim_frames ? frame_index % anim_frames : frame_index, t, r, s);
    objects[i].local = i3d_trs_to_matrix(t, r, s);
  }
  /* Iterative parent walks avoid recursion even for maliciously deep skeletons. */
  for (uint32_t i = 0; i < oc; ++i) {
    uint32_t n = 0, at = i;
    while (!objects[at].mark) {
      objects[at].mark = 1;
      path[n++] = at;
      int64_t parent = objects[at].parent;
      if (parent < 0 || parent >= (int64_t)oc || objects[parent].mark == 1) {
        objects[at].parent = -1;
        break;
      }
      at = (uint32_t)parent;
    }
    while (n) {
      struct i3d_object *o = &objects[path[--n]];
      o->world = o->parent >= 0 ? i3d_multiply(objects[o->parent].world, o->local) : o->local;
      o->mark = 2;
    }
  }
  return 1;
}

static uint8_t i3d_component(uint32_t pixel, uint32_t mask)
{
  if (!mask) return 0;
  unsigned shift = 0;
  while (!(mask & 1u)) { mask >>= 1; ++shift; }
  return (uint8_t)(((uint64_t)((pixel >> shift) & mask) * 255u) / mask);
}

static float i3d_edge(const struct i3d_vertex *a, const struct i3d_vertex *b,
                       float x, float y)
{
  return (b->x - a->x) * (y - a->y) - (b->y - a->y) * (x - a->x);
}

static void i3d_triangle(const struct i3d_vertex *a, const struct i3d_vertex *b,
                          const struct i3d_vertex *c, const float color[4],
                          const struct i3d_texture *tex, uint8_t *rgba, float *depth,
                          int light_mode, float *out_depth_px, int8_t *out_normals,
                          float scale, int32_t w, int32_t h)
{
  if (tex && (!tex->w || !tex->h)) return;
  float area = i3d_edge(a, b, c->x, c->y);
  if (!isfinite(area) || fabsf(area) < 0.000001f) return;
  float minx = fmaxf(0, floorf(fminf(a->x, fminf(b->x, c->x))));
  float maxx = fminf((float)(w - 1), ceilf(fmaxf(a->x, fmaxf(b->x, c->x))));
  float miny = fmaxf(0, floorf(fminf(a->y, fminf(b->y, c->y))));
  float maxy = fminf((float)(h - 1), ceilf(fmaxf(a->y, fmaxf(b->y, c->y))));
  if (minx > maxx || miny > maxy) return;
  const float inv_area = 1.0f / area;
  const float da_dx = (b->y - c->y) * inv_area;
  const float da_dy = (c->x - b->x) * inv_area;
  const float db_dx = (c->y - a->y) * inv_area;
  const float db_dy = (a->x - c->x) * inv_area;
  float aa_row = i3d_edge(b, c, minx + 0.5f, miny + 0.5f) * inv_area;
  float bb_row = i3d_edge(c, a, minx + 0.5f, miny + 0.5f) * inv_area;
  for (int32_t y = (int32_t)miny; y <= (int32_t)maxy; ++y, aa_row += da_dy, bb_row += db_dy) {
    float aa = aa_row, bb = bb_row;
    for (int32_t x = (int32_t)minx; x <= (int32_t)maxx; ++x, aa += da_dx, bb += db_dx) {
      float cc = 1.0f - aa - bb;
      if (aa < 0 || bb < 0 || cc < 0) continue;
      float z = aa*a->z + bb*b->z + cc*c->z;
      size_t at = (size_t)y * w + x;
      if (z <= depth[at]) continue;
      uint8_t rgb[3] = {255u, 255u, 255u};
      if (tex) {
        float u = aa*a->u + bb*b->u + cc*c->u;
        float v = aa*a->v + bb*b->v + cc*c->v;
        if (!isfinite(u) || !isfinite(v)) continue;
        const float fu = (u - floorf(u)) * (float)tex->w - 0.5f;
        const float fv = (v - floorf(v)) * (float)tex->h - 0.5f;
        const int32_t ix0 = (int32_t)floorf(fu);
        const int32_t iy0 = (int32_t)floorf(fv);
        const uint32_t fx = (uint32_t)fminf(256.0f,
          fmaxf(0.0f, (fu - (float)ix0) * 256.0f + 0.5f));
        const uint32_t fy = (uint32_t)fminf(256.0f,
          fmaxf(0.0f, (fv - (float)iy0) * 256.0f + 0.5f));
        const uint32_t x0 = ix0 < 0 ? tex->w - 1u :
          ((uint32_t)ix0 < tex->w ? (uint32_t)ix0 : 0u);
        const uint32_t y0 = iy0 < 0 ? tex->h - 1u :
          ((uint32_t)iy0 < tex->h ? (uint32_t)iy0 : 0u);
        const uint32_t x1 = x0 + 1u < tex->w ? x0 + 1u : 0u;
        const uint32_t y1 = y0 + 1u < tex->h ? y0 + 1u : 0u;
        const uint32_t w00 = (256u - fx) * (256u - fy);
        const uint32_t w10 = fx * (256u - fy);
        const uint32_t w01 = (256u - fx) * fy;
        const uint32_t w11 = fx * fy;
        const uint8_t *p00 = tex->rgba + ((size_t)y0 * tex->w + x0) * 4u;
        const uint8_t *p10 = tex->rgba + ((size_t)y0 * tex->w + x1) * 4u;
        const uint8_t *p01 = tex->rgba + ((size_t)y1 * tex->w + x0) * 4u;
        const uint8_t *p11 = tex->rgba + ((size_t)y1 * tex->w + x1) * 4u;
        if ((p00[3] & p10[3] & p01[3] & p11[3]) == 255u) {
          for (unsigned k = 0; k < 3u; ++k)
            rgb[k] = (uint8_t)((w00*p00[k] + w10*p10[k] +
                                w01*p01[k] + w11*p11[k] + 32768u) >> 16);
        } else {
          const uint32_t wa00 = w00 * p00[3], wa10 = w10 * p10[3];
          const uint32_t wa01 = w01 * p01[3], wa11 = w11 * p11[3];
          const uint32_t wa_sum = wa00 + wa10 + wa01 + wa11;
          const uint32_t a_out = (wa_sum + 32768u) >> 16;
          if (a_out < 128u) continue;
          for (unsigned k = 0; k < 3u; ++k) {
            const uint64_t premul = (uint64_t)wa00*p00[k] + (uint64_t)wa10*p10[k] +
                                    (uint64_t)wa01*p01[k] + (uint64_t)wa11*p11[k];
            const uint32_t ch = (uint32_t)((premul + wa_sum / 2u) / wa_sum);
            rgb[k] = (uint8_t)(ch <= 255u ? ch : 255u);
          }
        }
      }
      if (!tex && color[3] < 0.5f) continue;
      float nx = aa*a->nx + bb*b->nx + cc*c->nx;
      float ny = aa*a->ny + bb*b->ny + cc*c->ny;
      float nz = aa*a->nz + bb*b->nz + cc*c->nz;
      float norm = sqrtf(nx*nx + ny*ny + nz*nz);
      /* The light vector has length sqrt(0.995). */
      float dot = norm > 0 ? fmaxf(0.0f, (-0.45f*nx + 0.55f*ny + 0.70f*nz) /
                                  (norm * 0.997496867f)) : 0;
      /* Clamp surface shading below 1.0 so world lighting does not blow out skin highlights. */
      float shade = fminf(1.0f, 0.28f + 0.72f * dot);
      if (light_mode == RVN_I3D_LIGHT_UNLIT_ALBEDO)
        shade = 0.88f + 0.12f * fmaxf(0.0f, dot);
      float shade_rgb[3] = {shade, shade, shade};
      if (light_mode == RVN_I3D_LIGHT_PAPERDOLL) {
        const float vx = norm > 0 ? nx / norm : 0.0f;
        const float vy = norm > 0 ? ny / norm : 0.0f;
        const float vz = norm > 0 ? nz / norm : 0.0f;
        const float kdot = fmaxf(0.0f, -0.58f*vx + 0.42f*vy + 0.698f*vz);
        const float fdot = fmaxf(0.0f, 0.684f*vx - 0.435f*vy + 0.560f*vz);
        /* Half vector for the key light and the +Z view direction. */
        const float nh = fmaxf(0.0f, -0.31473417f*vx + 0.22791095f*vy + 0.92141142f*vz);
        const float nh2 = nh * nh;
        const float nh4 = nh2 * nh2;
        const float spec = nh4 * nh4 * 0.22f;
        shade_rgb[0] = fminf(0.90f, 0.21f + 0.55f * kdot + 0.06f * fdot + spec * 0.74f);
        shade_rgb[1] = fminf(0.83f, 0.18f + 0.47f * kdot + 0.06f * fdot + spec * 0.64f);
        shade_rgb[2] = fminf(0.72f, 0.14f + 0.34f * kdot + 0.07f * fdot + spec * 0.45f);
      }
      for (unsigned k = 0; k < 3; ++k) {
        float value = (float)rgb[k] * (tex ? 1.0f : color[k]) * shade_rgb[k];
        rgba[at * 4u + k] = (uint8_t)fminf(255, fmaxf(0, value));
      }
      rgba[at * 4u + 3] = 255u;
      depth[at] = z;
      if (out_depth_px) out_depth_px[at] = -z * scale;
      if (out_normals) {
        float vx = norm > 0 ? nx / norm : 0;
        float vy = norm > 0 ? ny / norm : 0;
        float vz = norm > 0 ? nz / norm : 0;
        const float world[3] = {0.70710678f * (vx + vy),
                                0.70710678f * (vy - vx), vz};
        for (unsigned k = 0; k < 3; ++k)
          out_normals[at * 3u + k] = (int8_t)(int)floorf(fminf(127.0f,
            fmaxf(-127.0f, world[k] * 127.0f + 0.5f)));
      }
    }
  }
}

void rvn_cgsr_i3d_tex_bank_free(struct rvn_cgsr_i3d_tex_bank *tb)
{
  if (!tb) return;
  if (tb->rgba) for (uint32_t i = 0; i < tb->count; ++i) free(tb->rgba[i]);
  free(tb->rgba); free(tb->w); free(tb->h); free(tb->has_alpha);
  memset(tb, 0, sizeof *tb);
}

static int i3d_valid(const struct rvn_cgsr *c)
{
  return c && c->raw && (uint64_t)c->data_base + c->data_size <= c->raw_len &&
    ((c->kind == RVN_CGSR_KIND_MODEL3D && c->data_size >= 60u) ||
     (c->kind == RVN_CGSR_KIND_EFFECT3D && c->i3d_legacy_valid));
}

uint32_t rvn_cgsr_i3d_state_frame_count(const struct rvn_cgsr *c, uint32_t state_index)
{
  if (!i3d_valid(c)) return 1u;
  if (c->kind == RVN_CGSR_KIND_EFFECT3D) {
    struct i3d_legacy_layout lay;
    if (!i3d_parse_legacy_layout(c->raw + c->data_base, c->data_size,
                                 c->states, c->state_count, &lay))
      return 1u;
    if (!lay.total_frames) return 1u;
    uint32_t frames = (c->state_count && state_index < c->state_count)
        ? c->states[state_index].anim_frames : lay.total_frames;
    if (frames <= 1u && lay.total_frames > 1u && c->state_count <= 1u)
      frames = lay.total_frames;
    return frames < 1u ? 1u : frames;
  }
  return (c->state_count && state_index < c->state_count &&
          c->states[state_index].anim_frames >= 1u)
      ? c->states[state_index].anim_frames : 1u;
}

static int i3d_is_alnum_ascii(unsigned char ch)
{
  return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

uint32_t rvn_cgsr_i3d_object_count(const struct rvn_cgsr *c)
{
  if (!i3d_valid(c)) return 0;
  const uint8_t *base = c->raw + c->data_base;
  if (c->kind == RVN_CGSR_KIND_EFFECT3D) {
    struct i3d_legacy_layout lay;
    return i3d_parse_legacy_layout(base, c->data_size, c->states, c->state_count, &lay) ? lay.oc : 0u;
  }
  uint32_t oc = le32(base + 44u);
  uint64_t oo = 48u + (uint64_t)le32(base + 48u);
  return i3d_range(c->data_size, oo, oc, 48u) ? oc : 0u;
}

int rvn_cgsr_i3d_object_name(const struct rvn_cgsr *c, uint32_t idx, char *buf, size_t cap)
{
  if (!buf || !cap || !i3d_valid(c)) return 0;
  const uint8_t *base = c->raw + c->data_base;
  const char *name = NULL;
  if (c->kind == RVN_CGSR_KIND_EFFECT3D) {
    struct i3d_legacy_layout lay;
    if (!i3d_parse_legacy_layout(base, c->data_size, c->states, c->state_count, &lay) || idx >= lay.oc)
      return 0;
    name = (const char *)(base + lay.ob + (uint64_t)idx * 32u);
  } else {
    uint32_t oc = le32(base + 44u);
    uint64_t oo = 48u + (uint64_t)le32(base + 48u);
    if (idx >= oc || !i3d_range(c->data_size, oo, oc, 48u)) return 0;
    name = (const char *)(base + oo + (uint64_t)idx * 48u);
  }
  const char *nul = memchr(name, 0, 32u);
  if (!nul) return 0;
  size_t len = (size_t)(nul - name);
  if (len >= cap) len = cap - 1u;
  memcpy(buf, name, len);
  buf[len] = 0;
  return 1;
}

int rvn_cgsr_i3d_find_object(const struct rvn_cgsr *c, const char *name_ci, uint32_t *out_idx)
{
  if (!name_ci || !out_idx) return 0;
  uint32_t oc = rvn_cgsr_i3d_object_count(c);
  for (uint32_t i = 0; i < oc; ++i) {
    char name[36];
    if (!rvn_cgsr_i3d_object_name(c, i, name, sizeof name)) return 0;
    if (ascii_equal(name, name_ci)) {
      *out_idx = i;
      return 1;
    }
  }
  return 0;
}

uint32_t rvn_cgsr_i3d_object_flags(const struct rvn_cgsr *c, uint32_t idx)
{
  char name[36];
  if (!rvn_cgsr_i3d_object_name(c, idx, name, sizeof name) || !name[0]) return 0u;
  if (i3d_is_alnum_ascii((unsigned char)name[0])) return 0u;
  uint32_t flags = 0u;
  if (strchr(name, '#')) flags |= RVN_I3D_OBJ_BILLBOARD;
  if (strchr(name, '*')) flags |= RVN_I3D_OBJ_HIDDEN;
  if (strchr(name, '$')) flags |= RVN_I3D_OBJ_NOCHECKZ;
  return flags;
}

uint64_t rvn_cgsr_i3d_object_mask(const struct rvn_cgsr *c, const char *name_ci)
{
  if (!i3d_valid(c) || !name_ci) return 0;
  uint32_t oc = rvn_cgsr_i3d_object_count(c);
  if (!oc) return 0;
  uint64_t mask = 0;
  for (uint32_t i = 0; i < oc; ++i) {
    char name[36];
    if (!rvn_cgsr_i3d_object_name(c, i, name, sizeof name)) return 0;
    if (i < 64u && ascii_equal(name, name_ci)) mask |= UINT64_C(1) << i;
  }
  return mask;
}

uint32_t rvn_cgsr_i3d_script_count(const struct rvn_cgsr *c)
{
  if (!c || c->kind != RVN_CGSR_KIND_MODEL3D || c->i3d_version < 3u ||
      !c->raw || c->data_size < 60u || (uint64_t)c->data_base + c->data_size > c->raw_len)
    return 0u;
  const uint8_t *base = c->raw + c->data_base;
  uint32_t sc = le32(base + 52u);
  uint64_t so = 56u + (uint64_t)le32(base + 56u);
  return i3d_range(c->data_size, so, sc, 16u) ? sc : 0u;
}

int rvn_cgsr_i3d_script_get(const struct rvn_cgsr *c, uint32_t idx,
                            struct rvn_cgsr_i3d_script_event *out)
{
  uint32_t sc = rvn_cgsr_i3d_script_count(c);
  if (!out || idx >= sc) return 0;
  const uint8_t *base = c->raw + c->data_base;
  uint64_t e = 56u + (uint64_t)le32(base + 56u) + (uint64_t)idx * 16u;
  uint32_t state = le32(base + e), frame = le32(base + e + 4u);
  uint64_t cmd_off = e + 8u + (uint64_t)le32(base + e + 8u);
  uint64_t arg_off = e + 12u + (uint64_t)le32(base + e + 12u);
  if (cmd_off >= c->data_size || arg_off >= c->data_size) return 0;
  const char *cmd = (const char *)(base + cmd_off);
  const char *arg = (const char *)(base + arg_off);
  const char *cmd_end = memchr(cmd, 0, c->data_size - (size_t)cmd_off);
  const char *arg_end = memchr(arg, 0, c->data_size - (size_t)arg_off);
  if (!cmd_end || !arg_end) return 0;
  memset(out, 0, sizeof *out);
  out->state = state;
  out->frame = frame;
  size_t clen = (size_t)(cmd_end - cmd);
  if (clen >= sizeof out->cmd) clen = sizeof out->cmd - 1u;
  memcpy(out->cmd, cmd, clen);
  size_t alen = (size_t)(arg_end - arg);
  if (alen >= sizeof out->arg) alen = sizeof out->arg - 1u;
  memcpy(out->arg, arg, alen);
  return 1;
}

enum rvn_i3d_blend_mode rvn_cgsr_i3d_default_blend(const struct rvn_cgsr *c,
    const struct rvn_cgsr_i3d_tex_bank *tex_opt, uint32_t state_index)
{
  if (!i3d_valid(c)) return RVN_I3D_BLEND_OPAQUE;
  uint32_t sc = rvn_cgsr_i3d_script_count(c);
  const char *picked = NULL;
  for (int pass = 0; pass < 2 && !picked; ++pass) {
    uint32_t want = pass == 0 ? state_index : 0u;
    for (uint32_t i = 0; i < sc; ++i) {
      struct rvn_cgsr_i3d_script_event ev;
      if (!rvn_cgsr_i3d_script_get(c, i, &ev)) continue;
      if (ev.state != want || !ascii_equal(ev.cmd, "blendcont")) continue;
      if (ascii_equal(ev.arg, "none") || ascii_equal(ev.arg, "normal"))
        return RVN_I3D_BLEND_OPAQUE;
      if (ascii_equal(ev.arg, "alpha")) return RVN_I3D_BLEND_ALPHA;
      if (ascii_equal(ev.arg, "litalpha")) return RVN_I3D_BLEND_LITALPHA;
      if (ascii_equal(ev.arg, "add")) return RVN_I3D_BLEND_ADD;
      if (ascii_equal(ev.arg, "litadd")) return RVN_I3D_BLEND_LITADD;
      if (ascii_equal(ev.arg, "nocheckz")) return RVN_I3D_BLEND_NOCHECKZ;
      if (ascii_equal(ev.arg, "litalphaz")) return RVN_I3D_BLEND_LITALPHAZ;
      if (ascii_equal(ev.arg, "litaddz")) return RVN_I3D_BLEND_LITADDZ;
      if (ascii_equal(ev.arg, "alphaadd")) return RVN_I3D_BLEND_ALPHAADD;
      picked = ev.arg;
      break;
    }
  }
  if (tex_opt && tex_opt->has_alpha) {
    for (uint32_t i = 0; i < tex_opt->count; ++i) {
      if (tex_opt->has_alpha[i]) return RVN_I3D_BLEND_LITALPHA;
    }
  }
  return RVN_I3D_BLEND_LITADD;
}

static enum rvn_cgsr_err i3d_decode_tex_pixels(const uint8_t *base, size_t len,
                                               uint64_t pixels, uint32_t tw, uint32_t th,
                                               uint32_t bpp, const uint32_t masks[4],
                                               uint8_t **out_rgba, uint8_t *out_has_alpha)
{
  if (!tw || !th || tw > 4096u || th > 4096u || (bpp != 16u && bpp != 24u && bpp != 32u) ||
      !i3d_range(len, pixels, (uint64_t)tw * th, bpp / 8u))
    return RVN_CGSR_ERR_FORMAT;
  uint8_t *rgba = malloc((size_t)tw * th * 4u);
  if (!rgba) return RVN_CGSR_ERR_OOM;
  for (size_t j = 0; j < (size_t)tw * th; ++j) {
    const uint8_t *p = base + pixels + j * (bpp / 8u);
    uint32_t pixel = le16(p);
    if (bpp >= 24u) pixel |= (uint32_t)p[2] << 16;
    if (bpp == 32u) pixel |= (uint32_t)p[3] << 24;
    for (unsigned k = 0; k < 3u; ++k)
      rgba[j * 4u + k] = i3d_component(pixel, masks[k]);
    rgba[j * 4u + 3u] = masks[3] ? i3d_component(pixel, masks[3]) : 255u;
  }
  *out_rgba = rgba;
  *out_has_alpha = masks[3] ? 1u : 0u;
  return RVN_CGSR_OK;
}

enum rvn_cgsr_err rvn_cgsr_i3d_tex_bank_decode(const struct rvn_cgsr *c,
  struct rvn_cgsr_i3d_tex_bank *out)
{
  if (!out || !i3d_valid(c)) return RVN_CGSR_ERR_ARG;
  const uint8_t *base = c->raw + c->data_base;
  size_t len = c->data_size;
  int legacy = (c->kind == RVN_CGSR_KIND_EFFECT3D);
  struct i3d_legacy_layout lay = {0};
  uint32_t tc = 0;
  uint64_t to = 0;
  if (legacy) {
    if (!i3d_parse_legacy_layout(base, len, c->states, c->state_count, &lay))
      return RVN_CGSR_ERR_FORMAT;
    tc = lay.tc;
    to = lay.to;
  } else {
    tc = le32(base + 36u);
    to = 40u + (uint64_t)le32(base + 40u);
    if (!i3d_range(len, to, tc, 120u)) return RVN_CGSR_ERR_FORMAT;
  }
  struct rvn_cgsr_i3d_tex_bank tb = {0};
  enum rvn_cgsr_err err = RVN_CGSR_ERR_OOM;
  tb.count = tc;
  tb.w = calloc(tc ? tc : 1u, sizeof *tb.w);
  tb.h = calloc(tc ? tc : 1u, sizeof *tb.h);
  tb.rgba = calloc(tc ? tc : 1u, sizeof *tb.rgba);
  tb.has_alpha = calloc(tc ? tc : 1u, sizeof *tb.has_alpha);
  if (!tb.w || !tb.h || !tb.rgba || !tb.has_alpha) goto done;
  for (uint32_t i = 0; i < tc; ++i) {
    uint32_t tw, th, bpp, masks[4];
    uint64_t pixels;
    if (legacy) {
      uint64_t at = to + (uint64_t)i * 108u;
      th = le32(base + at + 8u);
      tw = le32(base + at + 12u);
      bpp = le32(base + at + 84u);
      for (unsigned k = 0; k < 4u; ++k) masks[k] = le32(base + at + 88u + k * 4u);
      pixels = 0x6f8u + (uint64_t)i * 4u + (uint64_t)le32(base + 0x6f8u + (uint64_t)i * 4u);
    } else {
      uint64_t at = to + (uint64_t)i * 120u;
      tw = le32(base + at + 8u);
      th = le32(base + at + 12u);
      bpp = le32(base + at + 84u);
      for (unsigned k = 0; k < 4u; ++k) masks[k] = le32(base + at + 88u + k * 4u);
      pixels = at + 112u + (uint64_t)le32(base + at + 108u);
    }
    tb.w[i] = tw;
    tb.h[i] = th;
    err = i3d_decode_tex_pixels(base, len, pixels, tw, th, bpp, masks,
                                &tb.rgba[i], &tb.has_alpha[i]);
    if (err != RVN_CGSR_OK) goto done;
  }
  rvn_cgsr_i3d_tex_bank_free(out);
  *out = tb;
  return RVN_CGSR_OK;
done:
  rvn_cgsr_i3d_tex_bank_free(&tb);
  return err;
}

struct i3d_quat { float x, y, z, w; };

/* Rz * Ry * Rx, matching i3d_trs_to_matrix. */
static struct i3d_quat i3d_euler_to_quat(const float r[3])
{
  float cx = cosf(r[0] * 0.5f), sx = sinf(r[0] * 0.5f);
  float cy = cosf(r[1] * 0.5f), sy = sinf(r[1] * 0.5f);
  float cz = cosf(r[2] * 0.5f), sz = sinf(r[2] * 0.5f);
  return (struct i3d_quat){
    sx*cy*cz - cx*sy*sz, cx*sy*cz + sx*cy*sz,
    cx*cy*sz - sx*sy*cz, cx*cy*cz + sx*sy*sz
  };
}

static float i3d_quat_dot(struct i3d_quat a, struct i3d_quat b)
{
  return a.x*b.x + a.y*b.y + a.z*b.z + a.w*b.w;
}

static void i3d_quat_to_euler(struct i3d_quat q, float r[3])
{
  float xx = q.x*q.x, yy = q.y*q.y, zz = q.z*q.z, ww = q.w*q.w;
  float m00 = (ww - yy) + (xx - zz), m10 = 2.0f*(q.w*q.z + q.x*q.y);
  float m20 = 2.0f*(q.x*q.z - q.w*q.y);
  float cy = sqrtf(m00*m00 + m10*m10);
  r[1] = atan2f(-m20, cy);
  if (cy > 1e-5f) {
    r[0] = atan2f(2.0f*(q.w*q.x + q.y*q.z), (ww - yy) + (zz - xx));
    r[2] = atan2f(m10, m00);
  } else {
    /* At either pitch pole, absorb yaw into roll. */
    r[0] = atan2f(2.0f*(q.w*q.x - q.y*q.z), (ww - zz) + (yy - xx));
    r[2] = 0.0f;
  }
}

static void i3d_blend_rotation(const float a[3], const float b[3],
                              float alpha, float out[3])
{
  if (alpha == 0.0f || alpha == 1.0f ||
      (a[0] == b[0] && a[1] == b[1] && a[2] == b[2])) {
    const float *r = alpha == 1.0f ? b : a;
    for (unsigned k = 0; k < 3; ++k) out[k] = r[k];
    return;
  }
  struct i3d_quat q0 = i3d_euler_to_quat(a), q1 = i3d_euler_to_quat(b);
  float dot = i3d_quat_dot(q0, q1);
  if (dot < 0.0f) {
    q1 = (struct i3d_quat){-q1.x, -q1.y, -q1.z, -q1.w};
    dot = -dot;
  }
  float wa = 1.0f - alpha, wb = alpha;
  if (dot <= 0.9995f) {
    float angle = acosf(dot), inv_sin = 1.0f / sinf(angle);
    wa = sinf(wa * angle) * inv_sin;
    wb = sinf(wb * angle) * inv_sin;
  }
  struct i3d_quat q = {
    wa*q0.x + wb*q1.x, wa*q0.y + wb*q1.y,
    wa*q0.z + wb*q1.z, wa*q0.w + wb*q1.w
  };
  if (dot > 0.9995f) {
    float inv_len = 1.0f / sqrtf(i3d_quat_dot(q, q));
    q = (struct i3d_quat){q.x*inv_len, q.y*inv_len, q.z*inv_len, q.w*inv_len};
  }
  i3d_quat_to_euler(q, out);
}

void rvn_cgsr_i3d_blend_trs(const struct rvn_cgsr_i3d_trs *a,
  const struct rvn_cgsr_i3d_trs *b, uint32_t count, float alpha,
  struct rvn_cgsr_i3d_trs *out)
{
  if (!a || !b || !out) return;
  alpha = isfinite(alpha) ? fminf(1, fmaxf(0, alpha)) : 0;
  for (uint32_t i = 0; i < count; ++i) {
    for (unsigned k = 0; k < 3; ++k) {
      out[i].t[k] = a[i].t[k] + (b[i].t[k] - a[i].t[k]) * alpha;
      out[i].s[k] = a[i].s[k] + (b[i].s[k] - a[i].s[k]) * alpha;
    }
    i3d_blend_rotation(a[i].r, b[i].r, alpha, out[i].r);
    out[i].parent = b[i].parent;
  }
}

static int i3d_compute_state_closes_loop(const struct rvn_cgsr *c, uint32_t state_index)
{
  if (!i3d_valid(c) || c->kind != RVN_CGSR_KIND_MODEL3D || !c->states ||
      state_index >= c->state_count)
    return 0;
  uint32_t frames = c->states[state_index].anim_frames;
  if (frames < 3u) return 0;
  const uint8_t *base = c->raw + c->data_base;
  uint32_t oc = le32(base + 44u);
  uint64_t oo = 48u + (uint64_t)le32(base + 48u);
  if (!i3d_range(c->data_size, oo, oc, 48u)) return 0;
  for (uint32_t i = 0; i < oc; ++i) {
    uint64_t ob = oo + (uint64_t)i * 48u;
    uint64_t table = ob + 44u + le32(base + ob + 44u);
    struct rvn_cgsr_i3d_trs a, b;
    if (c->i3d_version == 1u) {
      if (!i3d_eval_v1_frame(base, c->data_size, table, state_index, 0u, &a) ||
          !i3d_eval_v1_frame(base, c->data_size, table, state_index, frames - 1u, &b))
        return 0;
    } else {
      uint64_t keys;
      uint32_t count;
      if (!i3d_track(base, c->data_size, table, state_index, &keys, &count, &a.parent) &&
          !i3d_track(base, c->data_size, table, 0u, &keys, &count, &a.parent))
        return 0;
      i3d_local_trs(base, keys, count, 0u, a.t, a.r, a.s);
      i3d_local_trs(base, keys, count, frames - 1u, b.t, b.r, b.s);
    }
    for (unsigned k = 0; k < 3u; ++k)
      if (!(fabsf(a.t[k] - b.t[k]) < 0.75f) ||
          !(fabsf(a.s[k] - b.s[k]) < 0.05f)) return 0;
    struct i3d_quat q0 = i3d_euler_to_quat(a.r), q1 = i3d_euler_to_quat(b.r);
    float angle = 2.0f * acosf(fminf(1.0f, fabsf(i3d_quat_dot(q0, q1))));
    if (!(angle < 5.0f * 3.14159265358979323846f / 180.0f)) return 0;
  }
  return 1;
}

int rvn_cgsr_i3d_state_closes_loop(const struct rvn_cgsr *c, uint32_t state_index)
{
  if (!c || c->kind != RVN_CGSR_KIND_MODEL3D || !c->states ||
      state_index >= c->state_count)
    return 0;
  return c->states[state_index].loop_closed != 0u;
}

enum rvn_cgsr_err rvn_cgsr_i3d_eval_trs(const struct rvn_cgsr *c,
  uint32_t state_index, float frame, int loop,
  struct rvn_cgsr_i3d_trs *out_bones, uint32_t bone_cap, uint32_t *out_count)
{
  if (out_count) *out_count = 0;
  if (!i3d_valid(c) || !out_bones || !isfinite(frame) ||
      (c->state_count && (!c->states || state_index >= c->state_count)))
    return RVN_CGSR_ERR_ARG;
  const uint8_t *base = c->raw + c->data_base;
  if (c->kind == RVN_CGSR_KIND_EFFECT3D) {
    struct i3d_legacy_layout lay;
    if (!i3d_parse_legacy_layout(base, c->data_size, c->states, c->state_count, &lay))
      return RVN_CGSR_ERR_FORMAT;
    if (bone_cap < lay.oc) return RVN_CGSR_ERR_LIMIT;
    uint32_t prev = 0;
    for (uint32_t s = 0; s < state_index && s < c->state_count; ++s)
      prev += c->states[s].anim_frames > 1u ? c->states[s].anim_frames : 1u;
    uint32_t frames = rvn_cgsr_i3d_state_frame_count(c, state_index);
    if (loop && frames > 1u) {
      frame = fmodf(frame, (float)frames);
      if (frame < 0) frame += (float)frames;
      if (frame >= (float)frames) frame = 0;
    } else frame = fminf((float)(frames - 1u), fmaxf(0, frame));
    uint32_t f0 = (uint32_t)frame, f1 = f0 + 1u;
    if (f1 >= frames) f1 = loop ? 0u : f0;
    for (uint32_t i = 0; i < lay.oc; ++i) {
      struct rvn_cgsr_i3d_trs a, b;
      i3d_decode_legacy_frame(base, c->data_size, &lay, i, prev + f0, &a);
      i3d_decode_legacy_frame(base, c->data_size, &lay, i, prev + f1, &b);
      rvn_cgsr_i3d_blend_trs(&a, &b, 1u, frame - (float)f0, &out_bones[i]);
    }
    if (out_count) *out_count = lay.oc;
    return RVN_CGSR_OK;
  }
  uint32_t oc = le32(base + 44);
  uint64_t oo = 48u + (uint64_t)le32(base + 48);
  if (bone_cap < oc) return RVN_CGSR_ERR_LIMIT;
  if (!i3d_range(c->data_size, oo, oc, 48)) return RVN_CGSR_ERR_FORMAT;
  uint32_t frames = c->state_count ? c->states[state_index].anim_frames : 1;
  if (frames < 1) frames = 1;
  uint32_t period = frames;
  if (loop && frames > 1) {
    if (frames >= 3u && rvn_cgsr_i3d_state_closes_loop(c, state_index)) period = frames - 1u;
    frame = fmodf(frame, (float)period);
    if (frame < 0) frame += (float)period;
    if (frame >= (float)period) frame = 0;
  } else frame = fminf((float)(frames - 1u), fmaxf(0, frame));
  uint32_t f0 = (uint32_t)frame, f1 = f0 + 1u;
  if (f1 >= period) f1 = loop ? 0u : f0;
  for (uint32_t i = 0; i < oc; ++i) {
    uint64_t ob = oo + (uint64_t)i * 48u;
    uint64_t table = ob + 44u + le32(base + ob + 44u);
    struct rvn_cgsr_i3d_trs a, b;
    if (c->i3d_version == 1u) {
      uint32_t st_idx = (c->state_count && state_index < c->state_count) ? state_index : 0u;
      if (!i3d_eval_v1_frame(base, c->data_size, table, st_idx, f0, &a) ||
          !i3d_eval_v1_frame(base, c->data_size, table, st_idx, f1, &b))
        return RVN_CGSR_ERR_FORMAT;
    } else {
      uint64_t keys;
      uint32_t count;
      if (!i3d_track(base, c->data_size, table, state_index, &keys, &count, &a.parent) &&
          !i3d_track(base, c->data_size, table, 0u, &keys, &count, &a.parent))
        return RVN_CGSR_ERR_FORMAT;
      b.parent = a.parent;
      i3d_local_trs(base, keys, count, f0, a.t, a.r, a.s);
      i3d_local_trs(base, keys, count, f1, b.t, b.r, b.s);
    }
    rvn_cgsr_i3d_blend_trs(&a, &b, 1u, frame - (float)f0, &out_bones[i]);
  }
  if (out_count) *out_count = oc;
  return RVN_CGSR_OK;
}

enum {
  I3D_OBJ_STACK_CAP = 64,
  I3D_TEX_STACK_CAP = 16,
  I3D_VERT_STACK_CAP = 1024,
  I3D_TRI_STACK_CAP = 2048
};

int rvn_cgsr_i3d_bone_matrix(const struct rvn_cgsr_i3d_trs *bones,
  uint32_t bone_count, uint32_t bone_idx, float out_mat[16])
{
  uint32_t path_stk[I3D_OBJ_STACK_CAP];
  if (!bones || !out_mat || bone_idx >= bone_count ||
      SIZE_MAX / bone_count < sizeof *path_stk) return 0;
  uint32_t *path = bone_count <= I3D_OBJ_STACK_CAP ? path_stk :
    malloc((size_t)bone_count * sizeof *path);
  if (!path) return 0;
  int ok = 0;
  uint32_t n = 0, at = bone_idx;
  const struct rvn_cgsr_i3d_trs *bone;
  for (;;) {
    if (n == bone_count) goto done;
    bone = &bones[at];
    for (unsigned k = 0; k < 3; ++k)
      if (!isfinite(bone->t[k]) || !isfinite(bone->r[k]) ||
          !isfinite(bone->s[k])) goto done;
    path[n++] = at;
    if (bone->parent < 0) break;
    if (bone->parent >= bone_count) goto done;
    at = (uint32_t)bone->parent;
  }

  struct i3d_matrix world = i3d_trs_to_matrix(bone->t, bone->r, bone->s);
  --n;
  while (n) {
    bone = &bones[path[--n]];
    world = i3d_multiply(world, i3d_trs_to_matrix(bone->t, bone->r, bone->s));
  }
  for (unsigned k = 0; k < 12; ++k)
    if (!isfinite(world.a[k])) goto done;
  memcpy(out_mat, world.a, sizeof world.a);
  out_mat[12] = out_mat[13] = out_mat[14] = 0.0f;
  out_mat[15] = 1.0f;
  ok = 1;
done:
  if (path != path_stk) free(path);
  return ok;
}

static enum rvn_cgsr_err i3d_build_fx_verts(
  const struct rvn_cgsr *c, const struct rvn_cgsr_i3d_trs *bones,
  uint32_t state_index, uint32_t anim_frames, uint32_t frame_index,
  float yaw, float scale_mul, int clamp, uint64_t hidden_obj_mask,
  int billboard_camera, int legacy, struct i3d_legacy_layout *lay_out,
  struct i3d_object *obj_stk, uint32_t *path_stk, size_t obj_cap,
  struct i3d_vertex *vert_stk, size_t vert_cap, struct i3d_vertex **out_verts,
  uint32_t *out_oc, uint32_t *out_vc, uint32_t *out_fc, uint32_t *out_mc,
  uint32_t *out_tc, float *out_scale,
  int32_t w, int32_t h, int32_t regx, int32_t regy)
{
  const uint8_t *base = c->raw + c->data_base;
  size_t len = c->data_size;
  struct i3d_legacy_layout lay = {0};
  uint32_t vc, fc, mc, tc, oc;
  uint64_t vo, fo, oo;
  if (legacy) {
    if (!i3d_parse_legacy_layout(base, len, c->states, c->state_count, &lay))
      return RVN_CGSR_ERR_FORMAT;
    vc = lay.vc; fc = lay.fc; mc = lay.mc; tc = lay.tc; oc = lay.oc;
    vo = lay.vo; fo = lay.fo; oo = lay.ob;
    if (lay_out) *lay_out = lay;
  } else {
    vc = le32(base + 12u); fc = le32(base + 20u); mc = le32(base + 28u);
    tc = le32(base + 36u); oc = le32(base + 44u);
    vo = 24u + (uint64_t)le32(base + 16u);
    fo = 24u + (uint64_t)le32(base + 24u);
    uint64_t mo = 32u + (uint64_t)le32(base + 32u);
    uint64_t to = 40u + (uint64_t)le32(base + 40u);
    oo = 48u + (uint64_t)le32(base + 48u);
    if (!oc || !i3d_range(len, vo, vc, 32u) || !i3d_range(len, fo, fc, 6u) ||
        !i3d_range(len, mo, mc, 80u) || !i3d_range(len, to, tc, 120u) ||
        !i3d_range(len, oo, oc, 48u))
      return RVN_CGSR_ERR_FORMAT;
  }

  struct i3d_object *objects = oc <= obj_cap ? obj_stk : calloc(oc, sizeof *objects);
  struct i3d_vertex *verts = vc <= vert_cap ? vert_stk : calloc(vc, sizeof *verts);
  uint32_t *path = oc <= obj_cap ? path_stk : calloc(oc, sizeof *path);
  enum rvn_cgsr_err err = RVN_CGSR_ERR_OOM;
  if (!objects || !verts || !path) goto done;
  if (objects == obj_stk) memset(objects, 0, oc * sizeof *objects);
  if (verts == vert_stk) memset(verts, 0, vc * sizeof *verts);
  if (path == path_stk) memset(path, 0, oc * sizeof *path);
  err = RVN_CGSR_ERR_FORMAT;
  if (!i3d_eval_world_matrices(c, bones, state_index, anim_frames, frame_index,
                               objects, oc, path)) goto done;

  float cosine = cosf(yaw), sine = sinf(yaw);
  float scale = (scale_mul > 0 ? scale_mul : 1.0f) * 1.41421356f;
  for (uint32_t i = 0; i < oc; ++i) {
    uint32_t start = legacy ? le16(base + oo + 0x880u + (uint64_t)i * 2u)
                            : le16(base + oo + (uint64_t)i * 48u + 34u);
    uint32_t count = legacy ? le16(base + oo + 0x900u + (uint64_t)i * 2u)
                            : le32(base + oo + (uint64_t)i * 48u + 36u);
    if (start > vc || count > vc - start) goto done;
    const float *m = objects[i].world.a;
    uint32_t oflags = rvn_cgsr_i3d_object_flags(c, i);
    int hidden = ((oflags & RVN_I3D_OBJ_HIDDEN) != 0u) ||
                 (i < 64u && (hidden_obj_mask & (UINT64_C(1) << i)));
    int is_xz_bb = 0;
    if (!hidden && billboard_camera && (oflags & RVN_I3D_OBJ_BILLBOARD) && count) {
      float min_y = FLT_MAX, max_y = -FLT_MAX;
      float min_x = FLT_MAX, max_x = -FLT_MAX;
      float min_z = FLT_MAX, max_z = -FLT_MAX;
      for (uint32_t j = start; j < start + count; ++j) {
        const uint8_t *p = base + vo + (uint64_t)j * 32u;
        float vx = i3d_float(p), vy = i3d_float(p + 4u), vz = i3d_float(p + 8u);
        if (!isfinite(vx) || !isfinite(vy) || !isfinite(vz)) goto done;
        if (vx < min_x) min_x = vx;
        if (vx > max_x) max_x = vx;
        if (vy < min_y) min_y = vy;
        if (vy > max_y) max_y = vy;
        if (vz < min_z) min_z = vz;
        if (vz > max_z) max_z = vz;
      }
      is_xz_bb = (max_y - min_y <= 0.5f && max_x - min_x > 0.1f && max_z - min_z > 0.1f);
    }

    float cyy = m[3] * sine + m[7] * cosine;
    float proj_cx = m[3] * cosine - m[7] * sine;
    float proj_cy = 0.5f * cyy - 0.8660254f * m[11];
    float proj_cz = 0.8660254f * cyy + 0.5f * m[11];

    for (uint32_t j = start; j < start + count; ++j) {
      const uint8_t *p = base + vo + (uint64_t)j * 32u;
      float input[8];
      for (unsigned k = 0; k < 8u; ++k) {
        input[k] = i3d_float(p + k * 4u);
        if (!isfinite(input[k])) goto done;
      }
      struct i3d_vertex *v = &verts[j];
      if (is_xz_bb) {
        float sx = sqrtf(m[0] * m[0] + m[4] * m[4] + m[8] * m[8]);
        float sz = sqrtf(m[2] * m[2] + m[6] * m[6] + m[10] * m[10]);
        float roll = (m[0] * m[0] + m[8] * m[8] > 1e-6f) ? atan2f(-m[8], m[0]) : 0.0f;
        float cr = cosf(roll), sr = sinf(roll);
        float lx = (cr * input[0] - sr * input[2]) * sx;
        float lz = (sr * input[0] + cr * input[2]) * sz;
        v->x = proj_cx + lx;
        v->y = proj_cy - lz;
        v->z = proj_cz;
        v->nx = 0.0f; v->ny = 0.0f; v->nz = 1.0f;
      } else {
        float pos[3], normal[3];
        for (unsigned k = 0; k < 3u; ++k) {
          unsigned a = (k + 1u) % 3u, b = (k + 2u) % 3u;
          pos[k] = m[k * 4u] * input[0] + m[k * 4u + 1u] * input[1] +
                   m[k * 4u + 2u] * input[2] + m[k * 4u + 3u];
          normal[k] = (m[a * 4u + 1u] * m[b * 4u + 2u] - m[a * 4u + 2u] * m[b * 4u + 1u]) * input[3] +
                      (m[a * 4u + 2u] * m[b * 4u] - m[a * 4u] * m[b * 4u + 2u]) * input[4] +
                      (m[a * 4u] * m[b * 4u + 1u] - m[a * 4u + 1u] * m[b * 4u]) * input[5];
        }
        float yy = pos[0] * sine + pos[1] * cosine;
        v->x = pos[0] * cosine - pos[1] * sine;
        v->y = 0.5f * yy - 0.8660254f * pos[2];
        v->z = 0.8660254f * yy + 0.5f * pos[2];
        v->nx = normal[0] * cosine - normal[1] * sine;
        v->ny = normal[0] * sine + normal[1] * cosine;
        v->nz = normal[2];
      }
      v->u = input[6];
      v->v = input[7];
      if (!isfinite(v->x) || !isfinite(v->y) || !isfinite(v->z) ||
          !isfinite(v->nx) || !isfinite(v->ny) || !isfinite(v->nz)) goto done;
      if (!clamp || hidden) continue;
      if (v->x > 0) scale = fminf(scale, ((float)w - 2 - (float)regx) / v->x);
      if (v->x < 0) scale = fminf(scale, (1 - (float)regx) / v->x);
      if (v->y > 0) scale = fminf(scale, ((float)h - 2 - (float)regy) / v->y);
      if (v->y < 0) scale = fminf(scale, (1 - (float)regy) / v->y);
    }
  }
  scale = fmaxf(0.0f, scale);
  *out_verts = verts;
  *out_oc = oc;
  *out_vc = vc;
  *out_fc = fc;
  *out_mc = mc;
  *out_tc = tc;
  *out_scale = scale;
  err = RVN_CGSR_OK;
done:
  if (path != path_stk) free(path);
  if (objects != obj_stk) free(objects);
  if (err != RVN_CGSR_OK && verts != vert_stk) free(verts);
  return err;
}

static int i3d_blend_is_additive(enum rvn_i3d_blend_mode blend)
{
  return blend == RVN_I3D_BLEND_ADD || blend == RVN_I3D_BLEND_LITADD ||
         blend == RVN_I3D_BLEND_LITADDZ || blend == RVN_I3D_BLEND_ALPHAADD;
}

static int i3d_blend_is_alpha(enum rvn_i3d_blend_mode blend)
{
  return blend == RVN_I3D_BLEND_ALPHA || blend == RVN_I3D_BLEND_LITALPHA ||
         blend == RVN_I3D_BLEND_LITALPHAZ;
}

static int i3d_blend_no_ztest(enum rvn_i3d_blend_mode blend)
{
  return blend == RVN_I3D_BLEND_NOCHECKZ || blend == RVN_I3D_BLEND_ADD ||
         blend == RVN_I3D_BLEND_LITADD || blend == RVN_I3D_BLEND_ALPHAADD ||
         blend == RVN_I3D_BLEND_ALPHA || blend == RVN_I3D_BLEND_LITALPHA;
}

struct i3d_fx_tri {
  uint32_t va, vb, vc;
  uint32_t obj_idx, mat_idx, tex_slot;
  float avg_z;
};

static int cmp_fx_tri_back_to_front(const void *pa, const void *pb)
{
  const struct i3d_fx_tri *a = (const struct i3d_fx_tri *)pa;
  const struct i3d_fx_tri *b = (const struct i3d_fx_tri *)pb;
  if (a->avg_z < b->avg_z) return -1;
  if (a->avg_z > b->avg_z) return 1;
  return 0;
}

static float a_eff_clamp(float v)
{
  return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

/* Rounded additive curve: 255 * powf(idx / 255.0f, 1.12f) * 0.94f. */
static const uint8_t k_i3d_add_lut[256] = {
    0,   0,   0,   0,   0,   3,   4,   4,   5,   6,   6,   7,   8,   9,   9,  10,
   11,  12,  12,  13,  14,  15,  15,  16,  17,  18,  19,  19,  20,  21,  22,  23,
   23,  24,  25,  26,  27,  28,  28,  29,  30,  31,  32,  33,  33,  34,  35,  36,
   37,  38,  39,  40,  40,  41,  42,  43,  44,  45,  46,  47,  47,  48,  49,  50,
   51,  52,  53,  54,  55,  55,  56,  57,  58,  59,  60,  61,  62,  63,  64,  65,
   65,  66,  67,  68,  69,  70,  71,  72,  73,  74,  75,  76,  77,  77,  78,  79,
   80,  81,  82,  83,  84,  85,  86,  87,  88,  89,  90,  91,  92,  93,  93,  94,
   95,  96,  97,  98,  99, 100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110,
  111, 112, 113, 114, 115, 116, 117, 118, 119, 120, 121, 121, 122, 123, 124, 125,
  126, 127, 128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140, 141,
  142, 143, 144, 145, 146, 147, 148, 149, 150, 151, 152, 153, 154, 155, 156, 157,
  158, 159, 160, 161, 162, 163, 164, 165, 166, 167, 168, 169, 170, 171, 172, 173,
  174, 175, 176, 177, 179, 180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190,
  191, 192, 193, 194, 195, 196, 197, 198, 199, 200, 201, 202, 203, 204, 205, 206,
  207, 208, 209, 210, 211, 212, 214, 215, 216, 217, 218, 219, 220, 221, 222, 223,
  224, 225, 226, 227, 228, 229, 230, 231, 232, 233, 234, 235, 237, 238, 239, 240,
};

static void i3d_triangle_fx(const struct i3d_vertex *a, const struct i3d_vertex *b,
                            const struct i3d_vertex *c, const float color[4],
                            const float scroll_uv[2], const struct i3d_texture *tex,
                            const float uv_rect[4], int tex_has_alpha,
                            enum rvn_i3d_blend_mode blend, uint32_t obj_flags,
                            const uint8_t add_lut[256],
                            uint8_t *rgba, float *depth, float *out_depth_px,
                            float scale, int32_t w, int32_t h)
{
  float area = i3d_edge(a, b, c->x, c->y);
  if (!isfinite(area) || fabsf(area) < 0.000001f) return;
  float minx = fmaxf(0, floorf(fminf(a->x, fminf(b->x, c->x))));
  float maxx = fminf((float)(w - 1), ceilf(fmaxf(a->x, fmaxf(b->x, c->x))));
  float miny = fmaxf(0, floorf(fminf(a->y, fminf(b->y, c->y))));
  float maxy = fminf((float)(h - 1), ceilf(fmaxf(a->y, fmaxf(b->y, c->y))));
  if (minx > maxx || miny > maxy) return;
  const int additive = add_lut != NULL;
  const int alpha_mode = i3d_blend_is_alpha(blend);
  const int unlit = (blend == RVN_I3D_BLEND_LITADD || blend == RVN_I3D_BLEND_LITADDZ ||
                     blend == RVN_I3D_BLEND_LITALPHA || blend == RVN_I3D_BLEND_LITALPHAZ ||
                     blend == RVN_I3D_BLEND_ADD || blend == RVN_I3D_BLEND_ALPHAADD ||
                     blend == RVN_I3D_BLEND_NOCHECKZ);
  const int no_z = ((obj_flags & RVN_I3D_OBJ_NOCHECKZ) != 0u) || i3d_blend_no_ztest(blend);
  const float su = scroll_uv ? scroll_uv[0] : 0.0f;
  const float sv = scroll_uv ? scroll_uv[1] : 0.0f;

  const float inv_area = 1.0f / area;
  const float da_dx = (b->y - c->y) * inv_area;
  const float da_dy = (c->x - b->x) * inv_area;
  const float db_dx = (c->y - a->y) * inv_area;
  const float db_dy = (a->x - c->x) * inv_area;
  float aa_row = i3d_edge(b, c, minx + 0.5f, miny + 0.5f) * inv_area;
  float bb_row = i3d_edge(c, a, minx + 0.5f, miny + 0.5f) * inv_area;
  for (int32_t y = (int32_t)miny; y <= (int32_t)maxy; ++y, aa_row += da_dy, bb_row += db_dy) {
    float aa = aa_row, bb = bb_row;
    for (int32_t x = (int32_t)minx; x <= (int32_t)maxx; ++x, aa += da_dx, bb += db_dx) {
      float cc = 1.0f - aa - bb;
      if (aa < 0 || bb < 0 || cc < 0) continue;
      float z = aa * a->z + bb * b->z + cc * c->z;
      size_t at = (size_t)y * (size_t)w + (size_t)x;
      if (!no_z && z <= depth[at]) continue;

      const uint8_t white[4] = {255, 255, 255, 255};
      uint8_t bsample[4];
      const uint8_t *sample = white;
      if (tex) {
        float u = aa * a->u + bb * b->u + cc * c->u + su;
        float v = aa * a->v + bb * b->v + cc * c->v + sv;
        if (!isfinite(u) || !isfinite(v)) continue;
        u -= floorf(u);
        v -= floorf(v);
        if (uv_rect && uv_rect[2] > 0.0f && uv_rect[3] > 0.0f) {
          u = fminf(0.9999f, fmaxf(0.0f, uv_rect[0] + u * uv_rect[2]));
          v = fminf(0.9999f, fmaxf(0.0f, uv_rect[1] + v * uv_rect[3]));
        }
        if (additive || alpha_mode) {
          float fx = u * (float)tex->w - 0.5f, fy = v * (float)tex->h - 0.5f;
          int32_t x0 = (int32_t)floorf(fx), y0 = (int32_t)floorf(fy);
          float ax = fx - (float)x0, ay = fy - (float)y0;
          int32_t x1 = x0 + 1, y1 = y0 + 1;
          int32_t tw = (int32_t)tex->w, th = (int32_t)tex->h;
          if (uv_rect && uv_rect[2] > 0.0f && uv_rect[3] > 0.0f) {
            int32_t rx0 = (int32_t)floorf(uv_rect[0] * (float)tw);
            int32_t ry0 = (int32_t)floorf(uv_rect[1] * (float)th);
            int32_t rx1 = (int32_t)ceilf((uv_rect[0] + uv_rect[2]) * (float)tw) - 1;
            int32_t ry1 = (int32_t)ceilf((uv_rect[1] + uv_rect[3]) * (float)th) - 1;
            if (rx0 < 0) rx0 = 0; else if (rx0 >= tw) rx0 = tw - 1;
            if (ry0 < 0) ry0 = 0; else if (ry0 >= th) ry0 = th - 1;
            if (rx1 < rx0) rx1 = rx0; else if (rx1 >= tw) rx1 = tw - 1;
            if (ry1 < ry0) ry1 = ry0; else if (ry1 >= th) ry1 = th - 1;
            x0 = x0 < rx0 ? rx0 : (x0 > rx1 ? rx1 : x0);
            x1 = x1 < rx0 ? rx0 : (x1 > rx1 ? rx1 : x1);
            y0 = y0 < ry0 ? ry0 : (y0 > ry1 ? ry1 : y0);
            y1 = y1 < ry0 ? ry0 : (y1 > ry1 ? ry1 : y1);
          } else {
            x0 = (x0 % tw + tw) % tw; x1 = (x1 % tw + tw) % tw;
            y0 = (y0 % th + th) % th; y1 = (y1 % th + th) % th;
          }
          const uint8_t *p00 = tex->rgba + ((size_t)y0 * tex->w + (size_t)x0) * 4u;
          const uint8_t *p10 = tex->rgba + ((size_t)y0 * tex->w + (size_t)x1) * 4u;
          const uint8_t *p01 = tex->rgba + ((size_t)y1 * tex->w + (size_t)x0) * 4u;
          const uint8_t *p11 = tex->rgba + ((size_t)y1 * tex->w + (size_t)x1) * 4u;
          if (alpha_mode && !tex_has_alpha) {
            float a00 = (p00[0] || p00[1] || p00[2]) ? (float)p00[3] : 0.0f;
            float a10 = (p10[0] || p10[1] || p10[2]) ? (float)p10[3] : 0.0f;
            float a01 = (p01[0] || p01[1] || p01[2]) ? (float)p01[3] : 0.0f;
            float a11 = (p11[0] || p11[1] || p11[2]) ? (float)p11[3] : 0.0f;
            float w00 = (1.0f - ax) * (1.0f - ay);
            float w10 = ax * (1.0f - ay);
            float w01 = (1.0f - ax) * ay;
            float w11 = ax * ay;
            float a_out = w00 * a00 + w10 * a10 + w01 * a01 + w11 * a11;
            if (a_out <= 0.5f) continue;
            for (unsigned ch = 0; ch < 3u; ++ch) {
              float rgb = (w00 * a00 * (float)p00[ch] + w10 * a10 * (float)p10[ch] +
                           w01 * a01 * (float)p01[ch] + w11 * a11 * (float)p11[ch]) / a_out;
              bsample[ch] = (uint8_t)fminf(255.0f, rgb + 0.5f);
            }
            bsample[3] = (uint8_t)fminf(255.0f, a_out + 0.5f);
          } else {
            for (unsigned ch = 0; ch < 4u; ++ch) {
              float top = (float)p00[ch] + ((float)p10[ch] - (float)p00[ch]) * ax;
              float bottom = (float)p01[ch] + ((float)p11[ch] - (float)p01[ch]) * ax;
              bsample[ch] = (uint8_t)(top + (bottom - top) * ay + 0.5f);
            }
          }
          sample = bsample;
        } else {
          uint32_t tx = (uint32_t)(u * tex->w);
          uint32_t ty = (uint32_t)(v * tex->h);
          if (tx >= tex->w) tx = tex->w - 1u;
          if (ty >= tex->h) ty = tex->h - 1u;
          sample = tex->rgba + ((size_t)ty * tex->w + tx) * 4u;
          if (alpha_mode && !tex_has_alpha && sample[0] == 0u &&
              sample[1] == 0u && sample[2] == 0u) continue;
        }
      }

      float a_norm = ((float)sample[3] / 255.0f) * fminf(1.0f, fmaxf(0.0f, color[3]));
      if (alpha_mode || blend == RVN_I3D_BLEND_ALPHAADD || (additive && tex && tex_has_alpha)) {
        if (a_norm <= 0.002f) continue;
      } else if (!additive && a_norm < 0.5f) {
        continue;
      }

      float shade = 1.0f;
      if (!unlit) {
        float nx = aa * a->nx + bb * b->nx + cc * c->nx;
        float ny = aa * a->ny + bb * b->ny + cc * c->ny;
        float nz = aa * a->nz + bb * b->nz + cc * c->nz;
        float norm = sqrtf(nx * nx + ny * ny + nz * nz);
        float dot = norm > 0 ? fmaxf(0.0f, (-0.45f * nx + 0.55f * ny + 0.70f * nz) /
                                    (norm * 0.997496867f)) : 0.0f;
        shade = fminf(1.0f, 0.35f + 0.65f * dot);
      }

      float src_rgb[3];
      unsigned max_src = 0u;
      for (unsigned k = 0; k < 3u; ++k) {
        float v = (float)sample[k] * fminf(2.0f, fmaxf(0.0f, color[k])) * shade;
        if (blend == RVN_I3D_BLEND_ALPHAADD || (additive && tex && tex_has_alpha)) v *= a_norm;
        if (v > 255.0f) v = 255.0f;
        if (v < 0.0f) v = 0.0f;
        if (additive) v = v < 5.0f ? 0.0f : add_lut[(unsigned)(v + 0.5f)];
        src_rgb[k] = v;
        if ((unsigned)(v + 0.5f) > max_src) max_src = (unsigned)(v + 0.5f);
      }

      uint8_t *dst = rgba + at * 4u;
      if (additive) {
        if (max_src == 0u) continue;
        for (unsigned k = 0; k < 3u; ++k) {
          unsigned sum = (unsigned)dst[k] + (unsigned)(src_rgb[k] + 0.5f);
          dst[k] = (uint8_t)(sum > 255u ? 255u : sum);
        }
        dst[3] = 255u;
      } else if (alpha_mode) {
        float da = (float)dst[3] / 255.0f;
        float oa = a_eff_clamp(a_norm + da * (1.0f - a_norm));
        if (oa <= 0.001f) continue;
        for (unsigned k = 0; k < 3u; ++k) {
          float blended = (src_rgb[k] * a_norm + (float)dst[k] * da * (1.0f - a_norm)) / oa;
          dst[k] = (uint8_t)fminf(255.0f, fmaxf(0.0f, blended + 0.5f));
        }
        dst[3] = (uint8_t)fminf(255.0f, fmaxf(1.0f, oa * 255.0f + 0.5f));
      } else {
        for (unsigned k = 0; k < 3u; ++k)
          dst[k] = (uint8_t)(src_rgb[k] + 0.5f);
        dst[3] = 255u;
        depth[at] = z;
      }
      if (out_depth_px) {
        float px_z = no_z ? -1e6f : -z * scale;
        if (px_z < out_depth_px[at]) out_depth_px[at] = px_z;
      }
    }
  }
}

static enum rvn_cgsr_err i3d_pose_raster(const struct rvn_cgsr *c,
  uint32_t state_index, uint32_t anim_frames, uint32_t frame_index,
  const struct rvn_cgsr_i3d_trs *bones, float yaw, float scale_mul, int clamp,
  uint64_t hidden_obj_mask,
  const struct rvn_cgsr_i3d_tex_bank *tex_opt, float *scratch_depth,
  uint8_t *rgba, int light_mode, float *out_depth_px, int8_t *out_normals,
  int32_t w, int32_t h, int32_t regx, int32_t regy,
  const float *attach_mat_opt, int preserve_target)
{
  const uint8_t *base = c->raw + c->data_base;
  size_t len = c->data_size;
  uint32_t vc = le32(base + 12), fc = le32(base + 20), mc = le32(base + 28);
  uint32_t tc = le32(base + 36), oc = le32(base + 44);
  uint64_t vo = 24u + (uint64_t)le32(base + 16);
  uint64_t fo = 24u + (uint64_t)le32(base + 24);
  uint64_t mo = 32u + (uint64_t)le32(base + 32);
  uint64_t to = 40u + (uint64_t)le32(base + 40);
  uint64_t oo = 48u + (uint64_t)le32(base + 48);
  if (!oc || !i3d_range(len, vo, vc, 32) || !i3d_range(len, fo, fc, 6) ||
      !i3d_range(len, mo, mc, 80) || !i3d_range(len, to, tc, 120) ||
      !i3d_range(len, oo, oc, 48)) return RVN_CGSR_ERR_FORMAT;
  struct i3d_object obj_stk[I3D_OBJ_STACK_CAP];
  struct i3d_texture tex_stk[I3D_TEX_STACK_CAP];
  struct i3d_vertex vert_stk[I3D_VERT_STACK_CAP];
  uint32_t path_stk[I3D_OBJ_STACK_CAP];
  struct i3d_object *objects = oc <= I3D_OBJ_STACK_CAP ? obj_stk : calloc(oc, sizeof *objects);
  struct i3d_texture *textures = tc <= I3D_TEX_STACK_CAP ? tex_stk : calloc(tc, sizeof *textures);
  struct i3d_vertex *verts = vc <= I3D_VERT_STACK_CAP ? vert_stk : calloc(vc, sizeof *verts);
  uint32_t *path = oc <= I3D_OBJ_STACK_CAP ? path_stk : calloc(oc, sizeof *path);
  float *depth = scratch_depth ? scratch_depth : malloc((size_t)w * h * sizeof *depth);
  struct rvn_cgsr_i3d_tex_bank owned = {0};
  enum rvn_cgsr_err err = RVN_CGSR_ERR_OOM;
  if (!objects || !textures || !verts || !path || !depth) goto done;
  if (objects == obj_stk) memset(objects, 0, oc * sizeof *objects);
  if (textures == tex_stk) memset(textures, 0, tc * sizeof *textures);
  if (verts == vert_stk) memset(verts, 0, vc * sizeof *verts);
  if (path == path_stk) memset(path, 0, oc * sizeof *path);
  err = tex_opt ? RVN_CGSR_OK : rvn_cgsr_i3d_tex_bank_decode(c, &owned);
  if (err != RVN_CGSR_OK) goto done;
  const struct rvn_cgsr_i3d_tex_bank *bank = tex_opt ? tex_opt : &owned;
  if (bank->count != tc || (tc && (!bank->w || !bank->h || !bank->rgba))) {
    err = RVN_CGSR_ERR_ARG; goto done;
  }
  for (uint32_t i = 0; i < tc; ++i) {
    if (!bank->w[i] || !bank->h[i] || !bank->rgba[i]) {
      err = RVN_CGSR_ERR_ARG; goto done;
    }
    textures[i] = (struct i3d_texture){bank->w[i], bank->h[i], bank->rgba[i]};
  }
  err = RVN_CGSR_ERR_FORMAT;
  for (uint32_t i = 0; i < oc; ++i) {
    if (bones) {
      for (unsigned k = 0; k < 3; ++k)
        if (!isfinite(bones[i].t[k]) || !isfinite(bones[i].r[k]) ||
            !isfinite(bones[i].s[k])) goto done;
      objects[i].parent = bones[i].parent;
      objects[i].local = i3d_trs_to_matrix(bones[i].t, bones[i].r, bones[i].s);
      continue;
    }
    uint64_t ob = oo + (uint64_t)i * 48u, keys;
    uint64_t table = ob + 44u + le32(base + ob + 44);
    uint32_t count, st = state_index < c->state_count ? state_index : 0;
    uint32_t f = anim_frames ? frame_index % anim_frames : frame_index;
    if (c->i3d_version == 1u) {
      struct rvn_cgsr_i3d_trs trs;
      if (!i3d_eval_v1_frame(base, len, table, st, f, &trs)) goto done;
      objects[i].parent = trs.parent;
      objects[i].local = i3d_trs_to_matrix(trs.t, trs.r, trs.s);
      continue;
    }
    if (!i3d_track(base, len, table, st, &keys, &count, &objects[i].parent) &&
        !i3d_track(base, len, table, 0, &keys, &count, &objects[i].parent)) goto done;
    float t[3], r[3], s[3];
    i3d_local_trs(base, keys, count,
                 anim_frames ? frame_index % anim_frames : frame_index, t, r, s);
    objects[i].local = i3d_trs_to_matrix(t, r, s);
  }
  /* Iterative parent walks avoid recursion even for maliciously deep skeletons.
     A back edge cuts the cycle at the current object. */
  for (uint32_t i = 0; i < oc; ++i) {
    uint32_t n = 0, at = i;
    while (!objects[at].mark) {
      objects[at].mark = 1;
      path[n++] = at;
      int64_t parent = objects[at].parent;
      if (parent < 0 || parent >= oc || objects[parent].mark == 1) {
        objects[at].parent = -1;
        break;
      }
      at = (uint32_t)parent;
    }
    while (n) {
      struct i3d_object *o = &objects[path[--n]];
      o->world = o->parent >= 0 ? i3d_multiply(objects[o->parent].world, o->local) : o->local;
      o->mark = 2;
    }
  }
  if (attach_mat_opt) {
    struct i3d_matrix attach;
    memcpy(attach.a, attach_mat_opt, sizeof attach.a);
    for (uint32_t i = 0; i < oc; ++i)
      objects[i].world = i3d_multiply(attach, objects[i].world);
  }
  float cosine = cosf(yaw), sine = sinf(yaw);
  float scale = (scale_mul > 0 ? scale_mul : 1.0f) * 1.41421356f;
  for (uint32_t i = 0; i < oc; ++i) {
    const uint8_t *ob = base + oo + (uint64_t)i * 48u;
    uint32_t start = le16(ob + 34), count = le32(ob + 36);
    if (start > vc || count > vc - start) goto done;
    const float *m = objects[i].world.a;
    for (uint32_t j = start; j < start + count; ++j) {
      const uint8_t *p = base + vo + (uint64_t)j * 32u;
      float input[8];
      for (unsigned k = 0; k < 8; ++k) {
        input[k] = i3d_float(p + k * 4u);
        if (!isfinite(input[k])) goto done;
      }
      float pos[3], normal[3];
      /* Cofactors give inverse-transpose normals up to a common scalar. */
      for (unsigned k = 0; k < 3; ++k) {
        unsigned a = (k + 1u) % 3u, b = (k + 2u) % 3u;
        pos[k] = m[k*4]*input[0] + m[k*4+1]*input[1] + m[k*4+2]*input[2] + m[k*4+3];
        normal[k] = (m[a*4+1]*m[b*4+2]-m[a*4+2]*m[b*4+1])*input[3] +
                    (m[a*4+2]*m[b*4]-m[a*4]*m[b*4+2])*input[4] +
                    (m[a*4]*m[b*4+1]-m[a*4+1]*m[b*4])*input[5];
      }
      struct i3d_vertex *v = &verts[j];
      float yy = pos[0]*sine + pos[1]*cosine;
      v->x = pos[0]*cosine - pos[1]*sine;
      v->y = 0.5f*yy - 0.8660254f*pos[2];
      v->z = 0.8660254f*yy + 0.5f*pos[2];
      v->nx = normal[0]*cosine - normal[1]*sine;
      v->ny = normal[0]*sine + normal[1]*cosine;
      v->nz = normal[2];
      v->u = input[6]; v->v = input[7];
      if (!isfinite(v->x) || !isfinite(v->y) || !isfinite(v->z) ||
          !isfinite(v->nx) || !isfinite(v->ny) || !isfinite(v->nz)) goto done;
      if (!clamp) continue;
      if (v->x > 0) scale = fminf(scale, ((float)w - 2 - (float)regx) / v->x);
      if (v->x < 0) scale = fminf(scale, (1 - (float)regx) / v->x);
      if (v->y > 0) scale = fminf(scale, ((float)h - 2 - (float)regy) / v->y);
      if (v->y < 0) scale = fminf(scale, (1 - (float)regy) / v->y);
    }
  }
  scale = fmaxf(0, scale);
  for (uint32_t i = 0; i < vc; ++i) {
    verts[i].x = (float)regx + verts[i].x * scale;
    verts[i].y = (float)regy + verts[i].y * scale;
  }
  if (!preserve_target) {
    memset(rgba, 0, (size_t)w * h * 4u);
    for (size_t i = 0; i < (size_t)w * h; ++i) {
      depth[i] = -FLT_MAX;
      if (out_depth_px) out_depth_px[i] = 1e30f;
    }
    if (out_normals) memset(out_normals, 0, (size_t)w * h * 3u);
  }
  for (uint32_t i = 0; i < oc; ++i) {
    if (i < 64u && (hidden_obj_mask & (UINT64_C(1) << i))) continue;
    uint64_t ob = oo + (uint64_t)i * 48u;
    uint32_t mat = le16(base + ob + 32), start = le16(base + ob + 34);
    uint32_t count = le32(base + ob + 36);
    uint64_t groups = ob + 40u + le32(base + ob + 40);
    float color[4] = {1, 1, 1, 1};
    if (!i3d_range(len, groups, (uint64_t)tc + 1u, 4)) goto done;
    if (mat < mc) {
      for (unsigned k = 0; k < 4; ++k) {
        color[k] = i3d_float(base + mo + (uint64_t)mat * 80u + 4u + k * 4u);
        if (!isfinite(color[k])) goto done;
      }
    }
    for (uint64_t slot = 0; slot <= tc; ++slot) {
      uint32_t first = le16(base + groups + slot * 4u);
      uint32_t faces = le16(base + groups + slot * 4u + 2u);
      if (first > fc || faces > fc - first) goto done;
      for (uint32_t j = first; j < first + faces; ++j) {
        const uint8_t *f = base + fo + (uint64_t)j * 6u;
        uint32_t a = le16(f), b = le16(f + 2), d = le16(f + 4);
        if (a >= count || b >= count || d >= count) goto done;
        i3d_triangle(&verts[start+a], &verts[start+b], &verts[start+d], color,
                     slot ? &textures[slot-1u] : NULL, rgba, depth,
                     light_mode, out_depth_px, out_normals, scale, w, h);
      }
    }
  }
  err = RVN_CGSR_OK;
done:
  rvn_cgsr_i3d_tex_bank_free(&owned);
  if (!scratch_depth) free(depth);
  if (path != path_stk) free(path);
  if (verts != vert_stk) free(verts);
  if (textures != tex_stk) free(textures);
  if (objects != obj_stk) free(objects);
  return err;
}

enum rvn_cgsr_err rvn_cgsr_i3d_raster_trs(const struct rvn_cgsr *c,
  const struct rvn_cgsr_i3d_trs *bones, uint32_t bone_count,
  float yaw_rad, float scale_mul, int clamp_to_bounds,
  const struct rvn_cgsr_i3d_tex_bank *tex_opt, uint8_t *dst_rgba,
  float *scratch_depth, int32_t w, int32_t h, int32_t regx, int32_t regy)
{
  return rvn_cgsr_i3d_raster_trs_masked(c, bones, bone_count, yaw_rad, scale_mul,
    clamp_to_bounds, 0u, tex_opt, dst_rgba, scratch_depth, w, h, regx, regy);
}

enum rvn_cgsr_err rvn_cgsr_i3d_raster_trs_masked(const struct rvn_cgsr *c,
  const struct rvn_cgsr_i3d_trs *bones, uint32_t bone_count,
  float yaw_rad, float scale_mul, int clamp_to_bounds, uint64_t hidden_obj_mask,
  const struct rvn_cgsr_i3d_tex_bank *tex_opt, uint8_t *dst_rgba,
  float *scratch_depth, int32_t w, int32_t h, int32_t regx, int32_t regy)
{
  return rvn_cgsr_i3d_raster_trs_gbuf(c, bones, bone_count, yaw_rad, scale_mul,
    clamp_to_bounds, hidden_obj_mask, tex_opt, RVN_I3D_LIGHT_DEFAULT,
    dst_rgba, NULL, NULL, scratch_depth, w, h, regx, regy);
}

enum rvn_cgsr_err rvn_cgsr_i3d_raster_trs_gbuf(const struct rvn_cgsr *c,
  const struct rvn_cgsr_i3d_trs *bones, uint32_t bone_count,
  float yaw_rad, float scale_mul, int clamp_to_bounds, uint64_t hidden_obj_mask,
  const struct rvn_cgsr_i3d_tex_bank *tex_opt, int light_mode,
  uint8_t *dst_rgba, float *out_depth_px, int8_t *out_normals,
  float *scratch_depth, int32_t w, int32_t h, int32_t regx, int32_t regy)
{
  if (!i3d_valid(c) || !bones || !dst_rgba || !isfinite(yaw_rad) ||
      !isfinite(scale_mul) || w <= 0 || h <= 0 ||
      (size_t)w > SIZE_MAX / (size_t)h / 4u ||
      (size_t)w > SIZE_MAX / (size_t)h / sizeof(float)) return RVN_CGSR_ERR_ARG;
  if (bone_count < le32(c->raw + c->data_base + 44)) return RVN_CGSR_ERR_LIMIT;
  return i3d_pose_raster(c, 0, 0, 0, bones, yaw_rad, scale_mul,
    clamp_to_bounds, hidden_obj_mask, tex_opt, scratch_depth, dst_rgba,
    light_mode, out_depth_px, out_normals, w, h, regx, regy, NULL, 0);
}

enum rvn_cgsr_err rvn_cgsr_i3d_raster_trs_attach(const struct rvn_cgsr *c,
  const struct rvn_cgsr_i3d_trs *bones, uint32_t bone_count,
  const float attach_mat[16], float yaw_rad, float scale_mul,
  const struct rvn_cgsr_i3d_tex_bank *tex_opt, int light_mode,
  uint8_t *dst_rgba, float *out_depth_px, int8_t *out_normals,
  float *shared_depth, int32_t w, int32_t h, int32_t regx, int32_t regy)
{
  if (!attach_mat || !shared_depth || !i3d_valid(c) || !bones || !dst_rgba ||
      !isfinite(yaw_rad) || !isfinite(scale_mul) || w <= 0 || h <= 0 ||
      (size_t)w > SIZE_MAX / (size_t)h / 4u ||
      (size_t)w > SIZE_MAX / (size_t)h / sizeof(float)) return RVN_CGSR_ERR_ARG;
  for (unsigned k = 0; k < 16; ++k)
    if (!isfinite(attach_mat[k])) return RVN_CGSR_ERR_ARG;
  if (bone_count < le32(c->raw + c->data_base + 44)) return RVN_CGSR_ERR_LIMIT;
  return i3d_pose_raster(c, 0, 0, 0, bones, yaw_rad, scale_mul, 0, 0u,
    tex_opt, shared_depth, dst_rgba, light_mode, out_depth_px, out_normals,
    w, h, regx, regy, attach_mat, 1);
}

enum rvn_cgsr_err rvn_cgsr_i3d_measure_trs(const struct rvn_cgsr *c,
  const struct rvn_cgsr_i3d_trs *bones, uint32_t bone_count,
  float yaw_rad, float scale_mul, uint64_t hidden_obj_mask, int billboard_camera,
  int32_t *out_min_x, int32_t *out_min_y, int32_t *out_max_x, int32_t *out_max_y)
{
  if (!i3d_valid(c) || !out_min_x || !out_min_y || !out_max_x || !out_max_y ||
      !isfinite(yaw_rad) || !isfinite(scale_mul))
    return RVN_CGSR_ERR_ARG;
  uint32_t exp_oc = rvn_cgsr_i3d_object_count(c);
  if (bones && bone_count < exp_oc) return RVN_CGSR_ERR_LIMIT;
  const uint8_t *base = c->raw + c->data_base;
  int legacy = (c->kind == RVN_CGSR_KIND_EFFECT3D);
  struct i3d_legacy_layout lay = {0};
  struct i3d_object obj_stk[I3D_OBJ_STACK_CAP];
  struct i3d_vertex vert_stk[I3D_VERT_STACK_CAP];
  uint32_t path_stk[I3D_OBJ_STACK_CAP];
  struct i3d_vertex *verts = NULL;
  uint32_t oc = 0, vc = 0, fc = 0, mc = 0, tc = 0;
  float scale = 1.0f;
  enum rvn_cgsr_err err = i3d_build_fx_verts(c, bones, 0u, 0u, 0u, yaw_rad, scale_mul, 0,
    hidden_obj_mask, billboard_camera, legacy, &lay,
    obj_stk, path_stk, I3D_OBJ_STACK_CAP, vert_stk, I3D_VERT_STACK_CAP, &verts,
    &oc, &vc, &fc, &mc, &tc, &scale, 1, 1, 0, 0);
  if (err != RVN_CGSR_OK) return err;

  float min_x = FLT_MAX, min_y = FLT_MAX, max_x = -FLT_MAX, max_y = -FLT_MAX;
  int any = 0;
  int nonfinite = 0;
  uint64_t oo = legacy ? lay.ob : 48u + (uint64_t)le32(base + 48u);
  for (uint32_t i = 0; i < oc && !nonfinite; ++i) {
    uint32_t oflags = rvn_cgsr_i3d_object_flags(c, i);
    if ((oflags & RVN_I3D_OBJ_HIDDEN) || (i < 64u && (hidden_obj_mask & (UINT64_C(1) << i))))
      continue;
    uint32_t start = legacy ? le16(base + oo + 0x880u + (uint64_t)i * 2u)
                            : le16(base + oo + (uint64_t)i * 48u + 34u);
    uint32_t count = legacy ? le16(base + oo + 0x900u + (uint64_t)i * 2u)
                            : le32(base + oo + (uint64_t)i * 48u + 36u);
    for (uint32_t j = start; j < start + count; ++j) {
      float vx = verts[j].x * scale, vy = verts[j].y * scale;
      if (!isfinite(vx) || !isfinite(vy)) {
        nonfinite = 1;
        break;
      }
      if (vx < min_x) min_x = vx;
      if (vx > max_x) max_x = vx;
      if (vy < min_y) min_y = vy;
      if (vy > max_y) max_y = vy;
      any = 1;
    }
  }
  if (verts != vert_stk) free(verts);
  if (!any || nonfinite) {
    *out_min_x = *out_min_y = -8;
    *out_max_x = *out_max_y = 8;
  } else {
    const float limit = 1048576.0f;
    min_x = fminf(limit, fmaxf(-limit, min_x));
    min_y = fminf(limit, fmaxf(-limit, min_y));
    max_x = fminf(limit, fmaxf(-limit, max_x));
    max_y = fminf(limit, fmaxf(-limit, max_y));
    *out_min_x = (int32_t)floorf(min_x) - 2;
    *out_min_y = (int32_t)floorf(min_y) - 2;
    *out_max_x = (int32_t)ceilf(max_x) + 2;
    *out_max_y = (int32_t)ceilf(max_y) + 2;
  }
  return RVN_CGSR_OK;
}

enum rvn_cgsr_err rvn_cgsr_i3d_raster_trs_fx(const struct rvn_cgsr *c,
  const struct rvn_cgsr_i3d_trs *bones, uint32_t bone_count,
  float yaw_rad, float scale_mul, int clamp_to_bounds,
  const struct rvn_i3d_fx_opts *fx_opt, const struct rvn_cgsr_i3d_tex_bank *tex_opt,
  uint8_t *dst_rgba, float *out_depth_px, float *scratch_depth,
  int32_t w, int32_t h, int32_t regx, int32_t regy)
{
  if (!i3d_valid(c) || !dst_rgba || !isfinite(yaw_rad) || !isfinite(scale_mul) ||
      w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / (size_t)h / 4u ||
      (size_t)w > SIZE_MAX / (size_t)h / sizeof(float))
    return RVN_CGSR_ERR_ARG;
  uint32_t exp_oc = rvn_cgsr_i3d_object_count(c);
  if (bones && bone_count < exp_oc) return RVN_CGSR_ERR_LIMIT;

  const uint8_t *base = c->raw + c->data_base;
  size_t len = c->data_size;
  int legacy = (c->kind == RVN_CGSR_KIND_EFFECT3D);
  struct i3d_legacy_layout lay = {0};
  struct i3d_object obj_stk[I3D_OBJ_STACK_CAP];
  struct i3d_texture tex_stk[I3D_TEX_STACK_CAP];
  struct i3d_vertex vert_stk[I3D_VERT_STACK_CAP];
  uint32_t path_stk[I3D_OBJ_STACK_CAP];
  struct i3d_fx_tri tri_stk[I3D_TRI_STACK_CAP];
  struct i3d_vertex *verts = NULL;
  uint32_t oc = 0, vc = 0, fc = 0, mc = 0, tc = 0;
  float scale = 1.0f;
  uint64_t hidden = fx_opt ? fx_opt->hidden_obj_mask : 0u;
  int bb = fx_opt ? fx_opt->billboard_camera : 0;

  enum rvn_cgsr_err err = i3d_build_fx_verts(c, bones, 0u, 0u, 0u, yaw_rad, scale_mul,
    clamp_to_bounds, hidden, bb, legacy, &lay,
    obj_stk, path_stk, I3D_OBJ_STACK_CAP, vert_stk, I3D_VERT_STACK_CAP, &verts,
    &oc, &vc, &fc, &mc, &tc, &scale, w, h, regx, regy);
  if (err != RVN_CGSR_OK) return err;

  struct i3d_texture *textures = tc <= I3D_TEX_STACK_CAP ? tex_stk : calloc(tc, sizeof *textures);
  float *depth = scratch_depth ? scratch_depth : malloc((size_t)w * h * sizeof *depth);
  struct rvn_cgsr_i3d_tex_bank owned = {0};
  struct i3d_fx_tri *tris = NULL;
  if (!textures || !depth) { err = RVN_CGSR_ERR_OOM; goto done; }
  if (textures == tex_stk) memset(textures, 0, tc * sizeof *textures);

  err = tex_opt ? RVN_CGSR_OK : rvn_cgsr_i3d_tex_bank_decode(c, &owned);
  if (err != RVN_CGSR_OK) goto done;
  const struct rvn_cgsr_i3d_tex_bank *bank = tex_opt ? tex_opt : &owned;
  if (bank->count != tc || (tc && (!bank->w || !bank->h || !bank->rgba))) {
    err = RVN_CGSR_ERR_ARG; goto done;
  }
  for (uint32_t i = 0; i < tc; ++i) {
    if (!bank->w[i] || !bank->h[i] || !bank->rgba[i]) { err = RVN_CGSR_ERR_ARG; goto done; }
    textures[i] = (struct i3d_texture){bank->w[i], bank->h[i], bank->rgba[i]};
  }

  for (uint32_t i = 0; i < vc; ++i) {
    verts[i].x = (float)regx + verts[i].x * scale;
    verts[i].y = (float)regy + verts[i].y * scale;
  }
  memset(dst_rgba, 0, (size_t)w * h * 4u);
  for (size_t i = 0; i < (size_t)w * h; ++i) {
    depth[i] = -FLT_MAX;
    if (out_depth_px) out_depth_px[i] = 1e30f;
  }

  enum rvn_i3d_blend_mode blend = fx_opt ? fx_opt->blend :
      rvn_cgsr_i3d_default_blend(c, bank, 0u);
  const uint8_t *add_lut = i3d_blend_is_additive(blend) ? k_i3d_add_lut : NULL;
  uint64_t fo = legacy ? lay.fo : 24u + (uint64_t)le32(base + 24u);
  uint64_t mo = legacy ? lay.mo : 32u + (uint64_t)le32(base + 32u);
  uint64_t oo = legacy ? lay.ob : 48u + (uint64_t)le32(base + 48u);

  tris = fc <= I3D_TRI_STACK_CAP ? tri_stk : calloc(fc, sizeof *tris);
  if (!tris) { err = RVN_CGSR_ERR_OOM; goto done; }
  uint32_t tri_n = 0;
  err = RVN_CGSR_ERR_FORMAT;

  for (uint32_t i = 0; i < oc; ++i) {
    uint32_t oflags = rvn_cgsr_i3d_object_flags(c, i);
    if ((oflags & RVN_I3D_OBJ_HIDDEN) || (i < 64u && (hidden & (UINT64_C(1) << i))))
      continue;
    uint32_t mat, start, count, max_slots;
    uint64_t groups = 0;
    if (legacy) {
      mat = le16(base + oo + 0x800u + (uint64_t)i * 2u);
      start = le16(base + oo + 0x880u + (uint64_t)i * 2u);
      count = le16(base + oo + 0x900u + (uint64_t)i * 2u);
      max_slots = 8u;
    } else {
      uint64_t ob = oo + (uint64_t)i * 48u;
      mat = le16(base + ob + 32u);
      start = le16(base + ob + 34u);
      count = le32(base + ob + 36u);
      groups = ob + 40u + le32(base + ob + 40u);
      if (!i3d_range(len, groups, (uint64_t)tc + 1u, 4u)) goto done;
      max_slots = tc + 1u;
    }
    for (uint32_t slot = 0; slot < max_slots; ++slot) {
      uint32_t first = legacy ? le16(base + oo + 0x980u + (uint64_t)i * 16u + slot * 2u)
                              : le16(base + groups + (uint64_t)slot * 4u);
      uint32_t faces = legacy ? le16(base + oo + 0xd80u + (uint64_t)i * 16u + slot * 2u)
                              : le16(base + groups + (uint64_t)slot * 4u + 2u);
      if (first > fc || faces > fc - first) goto done;
      for (uint32_t j = first; j < first + faces; ++j) {
        const uint8_t *f = base + fo + (uint64_t)j * 6u;
        uint32_t a = le16(f), b = le16(f + 2u), d = le16(f + 4u);
        if (a >= count || b >= count || d >= count) goto done;
        if (tri_n < fc) {
          uint32_t va = start + a, vb = start + b, vd = start + d;
          float az = (verts[va].z + verts[vb].z + verts[vd].z) / 3.0f;
          tris[tri_n++] = (struct i3d_fx_tri){
            .va = va, .vb = vb, .vc = vd, .obj_idx = i, .mat_idx = mat,
            .tex_slot = (slot && slot <= tc) ? slot : 0u, .avg_z = az
          };
        }
      }
    }
  }
  if (i3d_blend_is_alpha(blend) && tri_n > 1u)
    qsort(tris, tri_n, sizeof *tris, cmp_fx_tri_back_to_front);

  for (uint32_t ti = 0; ti < tri_n; ++ti) {
    const struct i3d_fx_tri *t = &tris[ti];
    float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    if (t->mat_idx < mc) {
      for (unsigned k = 0; k < 4u; ++k) {
        color[k] = i3d_float(base + mo + (uint64_t)t->mat_idx * 80u + 4u + k * 4u);
        if (!isfinite(color[k])) goto done;
      }
    }
    if (fx_opt && fx_opt->obj_fade_rgba) {
      const float *fc4 = fx_opt->obj_fade_rgba + (size_t)t->obj_idx * 4u;
      for (unsigned k = 0; k < 4u; ++k) color[k] *= fc4[k];
    }
    const float *suv = (fx_opt && fx_opt->obj_scroll_uv)
        ? fx_opt->obj_scroll_uv + (size_t)t->obj_idx * 2u : NULL;
    const float *uv_rect = (fx_opt && fx_opt->obj_uv_rect)
        ? fx_opt->obj_uv_rect + (size_t)t->obj_idx * 4u : NULL;
    const int tex_has_alpha = (t->tex_slot && bank->has_alpha)
        ? (bank->has_alpha[t->tex_slot - 1u] != 0u) : 1;
    uint32_t oflags = rvn_cgsr_i3d_object_flags(c, t->obj_idx);
    i3d_triangle_fx(&verts[t->va], &verts[t->vb], &verts[t->vc], color, suv,
                    t->tex_slot ? &textures[t->tex_slot - 1u] : NULL,
                    uv_rect, tex_has_alpha,
                    blend, oflags, add_lut, dst_rgba, depth, out_depth_px, scale, w, h);
  }
  err = RVN_CGSR_OK;
done:
  if (tris != tri_stk) free(tris);
  rvn_cgsr_i3d_tex_bank_free(&owned);
  if (!scratch_depth) free(depth);
  if (verts != vert_stk) free(verts);
  if (textures != tex_stk) free(textures);
  return err;
}

static enum rvn_cgsr_err i3d_skeletal_raster(const struct rvn_cgsr *c,
  uint32_t state_index, uint32_t anim_frames, uint32_t frame_index, uint8_t facing,
  uint8_t *rgba, int32_t w, int32_t h, int32_t regx, int32_t regy)
{
  return i3d_pose_raster(c, state_index, anim_frames, frame_index, NULL,
    (float)facing * (3.14159265358979323846f / 4.0f), 1, 1, 0u, NULL, NULL,
    rgba, RVN_I3D_LIGHT_DEFAULT, NULL, NULL, w, h, regx, regy, NULL, 0);
}

static enum rvn_cgsr_err i3d_render(const struct rvn_cgsr *c,
  const struct rvn_cgsr_i3d_info *info, uint32_t state_index, uint32_t anim_frames,
  uint32_t frame_index, uint8_t facing, uint8_t *rgba, int32_t w, int32_t h,
  int32_t regx, int32_t regy)
{
  if (c->kind == RVN_CGSR_KIND_EFFECT3D && c->i3d_legacy_valid) {
    struct rvn_cgsr_i3d_trs bones[64];
    uint32_t count = 0;
    enum rvn_cgsr_err err = rvn_cgsr_i3d_eval_trs(c, state_index, (float)frame_index,
                                                  1, bones, 64u, &count);
    if (err != RVN_CGSR_OK) return err;
    struct rvn_cgsr_i3d_tex_bank bank = {0};
    err = rvn_cgsr_i3d_tex_bank_decode(c, &bank);
    if (err != RVN_CGSR_OK) return err;
    struct rvn_i3d_fx_opts fx = {
      .blend = rvn_cgsr_i3d_default_blend(c, &bank, state_index),
      .billboard_camera = 1
    };
    err = rvn_cgsr_i3d_raster_trs_fx(c, bones, count,
      (float)facing * (3.14159265358979323846f / 4.0f), 1.0f, 1, &fx, &bank,
      rgba, NULL, NULL, w, h, regx, regy);
    rvn_cgsr_i3d_tex_bank_free(&bank);
    return err;
  }
  if (!info->bone_count || (c->data_size >= 52u && !le32(c->raw + c->data_base + 48))) {
    i3d_raster(c, info, anim_frames, frame_index, facing, rgba, w, h);
    return RVN_CGSR_OK;
  }
  if (c->data_size < 60u || !le32(c->raw + c->data_base + 44))
    return RVN_CGSR_ERR_FORMAT;
  return i3d_skeletal_raster(c, state_index, anim_frames, frame_index, facing,
                            rgba, w, h, regx, regy);
}

enum rvn_cgsr_err rvn_cgsr_i3d_decode_rgba_into(const struct rvn_cgsr *c, uint32_t state_index,
                                               uint32_t frame_index, uint8_t *dst_rgba,
                                               size_t dst_bytes)
{
  return rvn_cgsr_i3d_decode_rgba_facing_into(c, state_index, frame_index, 4u,
                                              dst_rgba, dst_bytes);
}

enum rvn_cgsr_err rvn_cgsr_i3d_decode_rgba_facing_into(
  const struct rvn_cgsr *c, uint32_t state_index, uint32_t frame_index,
  uint8_t facing, uint8_t *dst_rgba, size_t dst_bytes)
{
  if (!c || !dst_rgba || facing > 7u) return RVN_CGSR_ERR_ARG;
  struct rvn_cgsr_i3d_info info;
  enum rvn_cgsr_err err = rvn_cgsr_i3d_inspect(c, &info);
  if (err != RVN_CGSR_OK) return err;
  uint32_t w, h;
  int32_t rx, ry;
  err = i3d_metrics_from_info(c, &info, state_index, &w, &h, &rx, &ry);
  if (err != RVN_CGSR_OK) return err;
  uint64_t bytes = (uint64_t)w * h * 4u;
  if (bytes > SIZE_MAX || dst_bytes < (size_t)bytes) return RVN_CGSR_ERR_ARG;

  uint32_t anim_frames = c->state_count ? c->states[state_index].anim_frames : 0u;
  return i3d_render(c, &info, state_index, anim_frames, frame_index, facing,
                    dst_rgba, (int32_t)w, (int32_t)h, rx, ry);
}

enum rvn_cgsr_err rvn_cgsr_i3d_decode_rgba(const struct rvn_cgsr *c, uint32_t state_index,
                                          uint32_t frame_index, uint8_t **out_rgba,
                                          uint32_t *out_w, uint32_t *out_h,
                                          int32_t *out_regx, int32_t *out_regy)
{
  if (!c || !out_rgba || !out_w || !out_h) return RVN_CGSR_ERR_ARG;
  uint32_t w, h;
  int32_t rx, ry;
  struct rvn_cgsr_i3d_info info;
  enum rvn_cgsr_err err = rvn_cgsr_i3d_inspect(c, &info);
  if (err != RVN_CGSR_OK) return err;
  err = i3d_metrics_from_info(c, &info, state_index, &w, &h, &rx, &ry);
  if (err != RVN_CGSR_OK) return err;
  uint64_t bytes = (uint64_t)w * h * 4u;
  if (bytes > SIZE_MAX) return RVN_CGSR_ERR_ARG;
  uint8_t *rgba = malloc((size_t)bytes);
  if (!rgba) return RVN_CGSR_ERR_OOM;
  uint32_t anim_frames = c->state_count ? c->states[state_index].anim_frames : 0u;
  err = i3d_render(c, &info, state_index, anim_frames, frame_index, 4u,
                   rgba, (int32_t)w, (int32_t)h, rx, ry);
  if (err != RVN_CGSR_OK) { free(rgba); return err; }
  *out_rgba = rgba;
  *out_w = w;
  *out_h = h;
  if (out_regx) *out_regx = rx;
  if (out_regy) *out_regy = ry;
  return RVN_CGSR_OK;
}

static void decode_rgb555(uint16_t pixel, uint8_t *rgb)
{
  for (unsigned i = 0; i < 3; ++i) {
    unsigned v = (pixel >> (10u - 5u * i)) & 31u;
    rgb[i] = (uint8_t)((v << 3) | (v >> 2));
  }
}

static void write_rle_pixel(uint8_t *idx, uint8_t (*pal)[4], uint8_t *rgba,
                            size_t off, uint8_t val)
{
  if (idx)
    idx[off] = val;
  else if (rgba && pal)
    memcpy(rgba + off * 4u, pal[val], 4u);
}

static enum rvn_cgsr_err decode_rle8(const uint8_t *s, size_t slen, uint8_t e1,
                                    uint8_t e2, size_t start, uint32_t rw,
                                    uint32_t rh, uint8_t *idx, uint8_t (*pal)[4],
                                    uint8_t *rgba)
{
  size_t row = 0, col = 0;
  size_t p = start;
  while (p < slen) {
    if (row >= rh) return RVN_CGSR_ERR_FORMAT;
    uint8_t byte = s[p++];
    if (byte == e1) {
      if (p == slen) return RVN_CGSR_ERR_FORMAT;
      uint8_t op = s[p++];
      if (op == 0) {
        if (col != rw) return RVN_CGSR_ERR_FORMAT;
        ++row;
        col = 0;
      } else if (op & 0x80u) {
        unsigned run = op & 0x7fu;
        if (col + run > rw) return RVN_CGSR_ERR_FORMAT;
        col += run;
      } else {
        if (p == slen || col + op > rw) return RVN_CGSR_ERR_FORMAT;
        uint8_t val = s[p++];
        for (unsigned i = 0; i < op; ++i, ++col)
          write_rle_pixel(idx, pal, rgba, row * rw + col, val);
      }
    } else if (byte == e2) {
      size_t e2_off = (p - 1u) - start;
      if (slen - p < 3u) return RVN_CGSR_ERR_FORMAT;
      uint8_t count = s[p++];
      uint16_t dist = le16(s + p);
      p += 2u;
      if (!dist || dist > e2_off || count > dist || col + count > rw)
        return RVN_CGSR_ERR_FORMAT;
      size_t ref = start + e2_off - dist;
      for (unsigned i = 0; i < count; ++i, ++col)
        write_rle_pixel(idx, pal, rgba, row * rw + col, s[ref + i]);
    } else {
      if (col >= rw) return RVN_CGSR_ERR_FORMAT;
      write_rle_pixel(idx, pal, rgba, row * rw + col, byte);
      ++col;
    }
  }
  return row == rh && col == 0 ? RVN_CGSR_OK : RVN_CGSR_ERR_FORMAT;
}

static enum rvn_cgsr_err decode_chunks(const uint8_t *d, size_t dsz, uint32_t w,
                                      uint32_t h, uint8_t (*pal)[4], uint8_t *rgba)
{
  if (rgba) memset(rgba, 0, (size_t)w * h * 4u);
  uint32_t nx = (w + 63u) / 64u, ny = (h + 63u) / 64u;
  uint32_t count = nx * ny;
  uint64_t table_end = 12u + 4u * (uint64_t)count;
  if (dsz < table_end || le32(d) != 5u ||
      le32(d + 4) != nx || le32(d + 8) != ny)
    return RVN_CGSR_ERR_FORMAT;

  uint8_t chunk[4096];
  enum rvn_cgsr_err err = RVN_CGSR_OK;
  for (uint32_t ci = 0; ci < count; ++ci) {
    size_t entry = 12u + 4u * ci;
    uint32_t rel = le32(d + entry);
    if (!rel) continue;
    uint64_t end = dsz;
    for (uint32_t cj = ci + 1u; cj < count; ++cj) {
      size_t next = 12u + 4u * cj;
      uint32_t next_rel = le32(d + next);
      if (next_rel) {
        end = (uint64_t)next + next_rel;
        break;
      }
    }
    uint64_t abs = (uint64_t)entry + rel;
    if (abs < table_end || abs + 6u > end || end > dsz) {
      err = RVN_CGSR_ERR_FORMAT;
      break;
    }
    const uint8_t *s = d + abs;
    if (rgba) memset(chunk, 0, sizeof chunk);
    err = decode_rle8(s, (size_t)(end - abs), s[4], s[5], 6u, 64u, 64u,
                      rgba ? chunk : NULL, NULL, NULL);
    if (err != RVN_CGSR_OK) break;

    if (rgba) {
      uint32_t x0 = (ci % nx) * 64u, y0 = (ci / nx) * 64u;
      uint32_t cols = w - x0 < 64u ? w - x0 : 64u;
      uint32_t rows = h - y0 < 64u ? h - y0 : 64u;
      for (uint32_t y = 0; y < rows; ++y) {
        uint8_t *dst = rgba + ((size_t)(y0 + y) * w + x0) * 4u;
        for (uint32_t x = 0; x < cols; ++x)
          memcpy(dst + x * 4u, pal[chunk[y * 64u + x]], 4u);
      }
    }
  }
  return err;
}

static enum rvn_cgsr_err decode_bitmap8(const struct rvn_cgsr *c,
                                       const struct rvn_cgsr_bitmap *b, uint8_t *rgba)
{
  uint8_t pal[256][4];
  for (unsigned k = 0; k < 256; ++k) {
    uint16_t raw555 = 0;
    if (b->pal_size >= 512u) {
      raw555 = le16(c->raw + b->pal_off + k * 2u);
      decode_rgb555(raw555, pal[k]);
    } else
      memset(pal[k], (int)k, 3u);
    pal[k][3] = (k == 0u || ((b->drawmode & 0x0100u) != 0u &&
      b->pal_size >= 512u && (raw555 & 0x7fffu) ==
      (uint16_t)(b->keycolor & 0x7fffu))) ? 0u : 255u;
  }

  const uint8_t *d = c->raw + b->data_off;
  size_t dsz = b->data_size;
  size_t pixels = (size_t)b->width * b->height;
  if (!(b->flags & RVN_BM_COMPRESSED)) {
    if (dsz < pixels) return RVN_CGSR_ERR_FORMAT;
    for (size_t i = 0; i < pixels; ++i)
      memcpy(rgba + i * 4u, pal[d[i]], 4u);
    return RVN_CGSR_OK;
  }
  if (b->flags & RVN_BM_CHUNKED)
    return decode_chunks(d, dsz, b->width, b->height, pal, rgba);

  if (dsz < 2u) return RVN_CGSR_ERR_FORMAT;
  for (size_t i = 0; i < pixels; ++i)
    memcpy(rgba + i * 4u, pal[0], 4u);
  return decode_rle8(d, dsz, d[0], d[1], 2u, b->width, b->height, NULL, pal, rgba);
}

static enum rvn_cgsr_err decode_rle_zbuf(const uint8_t *s, size_t slen,
  size_t start, uint8_t e1, uint8_t e2, uint32_t rw, uint32_t rh, uint16_t *dst)
{
  size_t p = start;
  uint32_t row = 0, col = 0;
  uint16_t hi = 0;
  while (p < slen && row < rh) {
    uint8_t byte = s[p++];
    if (byte == e1) {
      if (p == slen) return RVN_CGSR_ERR_FORMAT;
      uint8_t op = s[p++];
      if (op == 0) {
        ++row;
        col = 0;
      } else if ((op & 0x80u) == 0u && op <= rw - col && p < slen) {
        uint16_t val = (uint16_t)(hi | s[p++]);
        for (unsigned i = 0; i < op; ++i)
          dst[(size_t)row * rw + col++] = val;
      } else {
        --p;
        if (col < rw) dst[(size_t)row * rw + col++] = (uint16_t)(hi | byte);
      }
    } else if (byte == e2) {
      if (p == slen) return RVN_CGSR_ERR_FORMAT;
      uint8_t sub = s[p++];
      if (sub == 0) {
        if (p == slen) return RVN_CGSR_ERR_FORMAT;
        hi = (uint16_t)((uint16_t)s[p++] << 8);
      } else if (slen - p >= 2u) {
        size_t e2_off = (p - 2u) - start;
        uint16_t dist = le16(s + p);
        p += 2u;
        if (dist > 0 && dist <= e2_off && sub <= dist && col + sub <= rw) {
          for (unsigned i = 0; i < sub; ++i)
            dst[(size_t)row * rw + col++] =
              (uint16_t)(hi | s[start + e2_off - dist + i]);
        } else {
          p -= 3u;
          if (col < rw) dst[(size_t)row * rw + col++] = (uint16_t)(hi | byte);
        }
      } else {
        return RVN_CGSR_ERR_FORMAT;
      }
    } else {
      if (col < rw) dst[(size_t)row * rw + col++] = (uint16_t)(hi | byte);
    }
  }
  return RVN_CGSR_OK;
}

enum rvn_cgsr_err rvn_cgsr_decode_zbuf_into(const struct rvn_cgsr *c, uint32_t index,
  uint16_t *dst_zbuf, size_t dst_pixels)
{
  if (!c || !c->raw || !c->bitmaps || !dst_zbuf || index >= c->n_offsets)
    return RVN_CGSR_ERR_ARG;
  const struct rvn_cgsr_bitmap *b = &c->bitmaps[index];
  if (!b->zbuf_size) return RVN_CGSR_ERR_UNSUPPORTED;
  if ((uint64_t)b->zbuf_off + b->zbuf_size > c->raw_len)
    return RVN_CGSR_ERR_FORMAT;
  uint32_t w = b->width, h = b->height;
  if (!w || !h) return RVN_CGSR_ERR_FORMAT;
  if ((uint64_t)w * h > SIZE_MAX / sizeof *dst_zbuf || dst_pixels < (size_t)w * h)
    return RVN_CGSR_ERR_ARG;
  for (size_t i = 0; i < (size_t)w * h; ++i) dst_zbuf[i] = 0x7f7fu;
  const uint8_t *d = c->raw + b->zbuf_off;
  size_t dsz = b->zbuf_size;
  if (!(b->flags & RVN_BM_COMPRESSED)) {
    size_t row_bytes = (size_t)w * 2u;
    size_t pad_row = (row_bytes + 3u) & ~(size_t)3u;
    if (dsz == (uint64_t)pad_row * h) row_bytes = pad_row;
    else if (dsz != (uint64_t)row_bytes * h) return RVN_CGSR_ERR_FORMAT;
    for (uint32_t y = 0; y < h; ++y)
      for (uint32_t x = 0; x < w; ++x)
        dst_zbuf[(size_t)y * w + x] = le16(d + (size_t)y * row_bytes + (size_t)x * 2u);
    return RVN_CGSR_OK;
  }
  if (!(b->flags & RVN_BM_CHUNKED)) {
    if (dsz < 2u) return RVN_CGSR_ERR_FORMAT;
    return decode_rle_zbuf(d, dsz, 2u, d[0], d[1], w, h, dst_zbuf);
  }

  uint32_t nx = (w - 1u) / 64u + 1u, ny = (h - 1u) / 64u + 1u;
  uint64_t count = (uint64_t)nx * ny;
  uint64_t table_end = 12u + 4u * count;
  if (dsz < table_end || le32(d) != 5u || le32(d + 4) != nx || le32(d + 8) != ny)
    return RVN_CGSR_ERR_FORMAT;
  uint16_t chunk[4096];
  for (uint64_t ci = 0; ci < count; ++ci) {
    size_t entry = 12u + 4u * (size_t)ci;
    uint32_t rel = le32(d + entry);
    if (!rel) continue;
    uint64_t end = dsz;
    for (uint64_t cj = ci + 1u; cj < count; ++cj) {
      size_t next = 12u + 4u * (size_t)cj;
      uint32_t next_rel = le32(d + next);
      if (next_rel) {
        end = (uint64_t)next + next_rel;
        break;
      }
    }
    uint64_t abs = (uint64_t)entry + rel;
    if (abs < table_end || abs + 6u > end || end > dsz)
      return RVN_CGSR_ERR_FORMAT;
    const uint8_t *s = d + (size_t)abs;
    for (size_t i = 0; i < 4096u; ++i) chunk[i] = 0x7f7fu;
    enum rvn_cgsr_err err = decode_rle_zbuf(s, (size_t)(end - abs),
      6u, s[4], s[5], 64u, 64u, chunk);
    if (err != RVN_CGSR_OK) return err;
    uint32_t x0 = (uint32_t)(ci % nx) * 64u, y0 = (uint32_t)(ci / nx) * 64u;
    uint32_t cols = w - x0 < 64u ? w - x0 : 64u;
    uint32_t rows = h - y0 < 64u ? h - y0 : 64u;
    for (uint32_t y = 0; y < rows; ++y)
      memcpy(dst_zbuf + (size_t)(y0 + y) * w + x0,
        chunk + y * 64u, (size_t)cols * sizeof *chunk);
  }
  return RVN_CGSR_OK;
}

enum rvn_cgsr_err rvn_cgsr_decode_zbuf(const struct rvn_cgsr *c, uint32_t index,
  uint16_t **out_zbuf, uint32_t *out_w, uint32_t *out_h)
{
  if (!c || !c->raw || !c->bitmaps || !out_zbuf || !out_w || !out_h ||
      index >= c->n_offsets) return RVN_CGSR_ERR_ARG;
  const struct rvn_cgsr_bitmap *b = &c->bitmaps[index];
  if (!b->zbuf_size) return RVN_CGSR_ERR_UNSUPPORTED;
  if ((uint64_t)b->zbuf_off + b->zbuf_size > c->raw_len)
    return RVN_CGSR_ERR_FORMAT;
  if (!b->width || !b->height) return RVN_CGSR_ERR_FORMAT;
  if ((uint64_t)b->width * b->height > SIZE_MAX / sizeof(uint16_t))
    return RVN_CGSR_ERR_ARG;
  size_t pixels = (size_t)b->width * b->height;
  uint16_t *zbuf = malloc(pixels * sizeof *zbuf);
  if (!zbuf) return RVN_CGSR_ERR_OOM;
  enum rvn_cgsr_err err = rvn_cgsr_decode_zbuf_into(c, index, zbuf, pixels);
  if (err != RVN_CGSR_OK) { free(zbuf); return err; }
  *out_zbuf = zbuf;
  *out_w = b->width;
  *out_h = b->height;
  return RVN_CGSR_OK;
}

static enum rvn_cgsr_err decode_bitmap16(const struct rvn_cgsr *c,
                                        const struct rvn_cgsr_bitmap *b, uint8_t *rgba)
{
  uint32_t w = b->width, h = b->height;
  const uint8_t *d = c->raw + b->data_off;
  size_t row_bytes = (size_t)w * 2u;
  size_t pad_row = (row_bytes + 3u) & ~(size_t)3u;
  if (b->data_size == pad_row * h) row_bytes = pad_row;
  else if (b->data_size != row_bytes * h) return RVN_CGSR_ERR_FORMAT;

  const int has_alpha = !(b->flags & RVN_BM_ARGB4444) &&
                        b->alpha_size >= (uint64_t)w * h;
  /* Retail RVN_BM_15BIT stores alpha in [0..31], with optional 4-byte
     row alignment (e.g. shadow_barrel.i2d). RVN_BM_16BIT stores raw 8-bit alpha. */
  size_t alpha_row = (size_t)w;
  const size_t alpha_pad = (alpha_row + 3u) & ~(size_t)3u;
  if (has_alpha && b->alpha_size == alpha_pad * (size_t)h)
    alpha_row = alpha_pad;
  const int alpha_5bit = (b->flags & RVN_BM_15BIT) != 0u;
  const uint8_t *alpha = has_alpha ? c->raw + b->alpha_off : NULL;
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      size_t i = (size_t)y * w + x;
      uint8_t *dst = rgba + i * 4u;
      uint16_t px = le16(d + y * row_bytes + x * 2u);
      if (b->flags & RVN_BM_ARGB4444) {
        dst[0] = (uint8_t)(((px >> 8) & 15u) * 17u);
        dst[1] = (uint8_t)(((px >> 4) & 15u) * 17u);
        dst[2] = (uint8_t)((px & 15u) * 17u);
        dst[3] = (uint8_t)((px >> 12) * 17u);
      } else {
        decode_rgb555(px, dst);
        if (has_alpha) {
          const uint8_t a = alpha[(size_t)y * alpha_row + x];
          dst[3] = alpha_5bit
            ? (a >= 31u ? 255u : (uint8_t)(((uint32_t)a * 255u + 15u) / 31u))
            : a;
        } else {
          dst[3] = (b->drawmode & 0x0100u) != 0u && px == (uint16_t)b->keycolor ? 0u : 255u;
        }
      }
    }
  }
  return RVN_CGSR_OK;
}

static enum rvn_cgsr_err validate_decode_preconditions(const struct rvn_cgsr *c,
                                                      const struct rvn_cgsr_bitmap *b)
{
  if (b->flags & RVN_BM_8BIT) {
    if (!(b->flags & RVN_BM_COMPRESSED)) {
      if (b->data_size < (uint64_t)b->width * b->height) return RVN_CGSR_ERR_FORMAT;
    } else if (b->flags & RVN_BM_CHUNKED) {
      uint32_t nx = (b->width + 63u) / 64u;
      uint32_t ny = (b->height + 63u) / 64u;
      uint32_t count = nx * ny;
      const uint8_t *d = c->raw + b->data_off;
      if (b->data_size < 12u + 4u * (uint64_t)count ||
          le32(d) != 5u || le32(d + 4) != nx || le32(d + 8) != ny)
        return RVN_CGSR_ERR_FORMAT;
    } else if (b->data_size < 2u + 3u * (uint64_t)b->height) {
      return RVN_CGSR_ERR_FORMAT;
    }
  } else if (!(b->flags & RVN_BM_COMPRESSED) &&
             (b->flags & (RVN_BM_15BIT | RVN_BM_16BIT | RVN_BM_ARGB4444))) {
    size_t row_bytes = (size_t)b->width * 2u;
    size_t pad_row = (row_bytes + 3u) & ~(size_t)3u;
    if (b->data_size != (uint64_t)row_bytes * b->height &&
        b->data_size != (uint64_t)pad_row * b->height)
      return RVN_CGSR_ERR_FORMAT;
    if (b->alpha_size && b->alpha_size < (uint64_t)b->width * b->height)
      return RVN_CGSR_ERR_FORMAT;
  } else {
    return RVN_CGSR_ERR_UNSUPPORTED;
  }
  return RVN_CGSR_OK;
}

enum rvn_cgsr_err rvn_cgsr_validate_rgba(const struct rvn_cgsr *c, uint32_t index)
{
  if (!c || !c->raw || !c->bitmaps || index >= c->n_offsets)
    return RVN_CGSR_ERR_ARG;
  const struct rvn_cgsr_bitmap *b = &c->bitmaps[index];
  enum rvn_cgsr_err err = validate_decode_preconditions(c, b);
  if (err != RVN_CGSR_OK) return err;
  if ((b->flags & RVN_BM_8BIT) && (b->flags & RVN_BM_COMPRESSED)) {
    const uint8_t *d = c->raw + b->data_off;
    if (b->flags & RVN_BM_CHUNKED)
      return decode_chunks(d, b->data_size, b->width, b->height, NULL, NULL);
    if (b->data_size < 2u) return RVN_CGSR_ERR_FORMAT;
    return decode_rle8(d, b->data_size, d[0], d[1], 2u, b->width, b->height,
                       NULL, NULL, NULL);
  }
  return RVN_CGSR_OK;
}

enum rvn_cgsr_err rvn_cgsr_decode_rgba_into(const struct rvn_cgsr *c, uint32_t index,
                                          uint8_t *dst_rgba, size_t dst_bytes)
{
  if (!c || !c->raw || !c->bitmaps || !dst_rgba || index >= c->n_offsets)
    return RVN_CGSR_ERR_ARG;
  const struct rvn_cgsr_bitmap *b = &c->bitmaps[index];
  enum rvn_cgsr_err err = validate_decode_preconditions(c, b);
  if (err != RVN_CGSR_OK) return err;
  if (!b->width || !b->height) return RVN_CGSR_ERR_FORMAT;
  if ((uint64_t)b->width * b->height > SIZE_MAX / 4u ||
      dst_bytes < (size_t)b->width * b->height * 4u)
    return RVN_CGSR_ERR_ARG;
  if (b->flags & RVN_BM_8BIT) return decode_bitmap8(c, b, dst_rgba);
  return decode_bitmap16(c, b, dst_rgba);
}

enum rvn_cgsr_err rvn_cgsr_decode_rgba(const struct rvn_cgsr *c, uint32_t index,
                                     uint8_t **out_rgba, uint32_t *out_w, uint32_t *out_h)
{
  if (!c || !c->raw || !c->bitmaps || !out_rgba || !out_w || !out_h ||
      index >= c->n_offsets)
    return RVN_CGSR_ERR_ARG;
  const struct rvn_cgsr_bitmap *b = &c->bitmaps[index];
  enum rvn_cgsr_err err = validate_decode_preconditions(c, b);
  if (err != RVN_CGSR_OK) return err;
  if (!b->width || !b->height) return RVN_CGSR_ERR_FORMAT;
  if ((uint64_t)b->width * b->height > SIZE_MAX / 4u) return RVN_CGSR_ERR_ARG;
  uint8_t *rgba = calloc((size_t)b->width * b->height, 4u);
  if (!rgba) return RVN_CGSR_ERR_OOM;

  err = rvn_cgsr_decode_rgba_into(c, index, rgba, (size_t)b->width * b->height * 4u);
  if (err != RVN_CGSR_OK) {
    free(rgba);
    return err;
  }
  *out_rgba = rgba;
  *out_w = b->width;
  *out_h = b->height;
  return RVN_CGSR_OK;
}

enum rvn_cgsr_err rvn_cgsr_walkmap(const struct rvn_cgsr *c, uint32_t state_index,
                                  const uint8_t **out_cells, uint16_t *out_w, uint16_t *out_h)
{
  if (!c || !c->raw || !out_cells || !out_w || !out_h ||
      state_index >= c->state_count || (c->state_count && !c->states))
    return RVN_CGSR_ERR_ARG;
  const struct rvn_cgsr_state *s = &c->states[state_index];
  if (c->walkmap_state == RVN_CGSR_WALKMAP_NONE) {
    if (c->walkmap_len != 0 || c->walkmap_packed_len != 0 || (s->walk_w && s->walk_h))
      return RVN_CGSR_ERR_FORMAT;
  } else {
    if (c->walkmap_state != RVN_CGSR_WALKMAP_VALID || c->walkmap_packed_len == 0 ||
        (((uint64_t)c->walkmap_packed_len + 3u) & ~UINT64_C(3)) != c->walkmap_len ||
        (uint64_t)c->walkmap_off + c->walkmap_len > c->raw_len)
      return RVN_CGSR_ERR_FORMAT;

    if (s->walk_w && s->walk_h) {
      if ((uint64_t)s->walk_off + (uint64_t)s->walk_w * s->walk_h > c->walkmap_packed_len)
        return RVN_CGSR_ERR_FORMAT;
      *out_cells = c->raw + c->walkmap_off + s->walk_off;
      *out_w = s->walk_w;
      *out_h = s->walk_h;
      return RVN_CGSR_OK;
    }
  }
  *out_cells = NULL;
  *out_w = 0;
  *out_h = 0;
  return RVN_CGSR_OK;
}

static void hash_words(struct rvn_hash *h, const uint32_t *words, size_t count)
{
  for (size_t i = 0; i < count; ++i)
    rvn_hash_u32(h, words[i]);
}

static uint64_t cgsr_hash_impl(const struct rvn_cgsr *c, int include_walkmap)
{
  if (!c || (c->state_count && !c->states) || (c->n_offsets && !c->bitmaps) ||
      (c->raw_len && !c->raw)) return 0;
  struct rvn_hash h;
  rvn_hash_init(&h);
  const uint32_t header[] = {
    c->kind, c->n_offsets, c->hdr_flags, c->data_size, c->uncomp_size, c->hdr_size,
    c->data_base, c->payload_len, c->tail_slack, c->hdr_version, c->state_count,
    c->walkmap_off, c->walkmap_len, c->i3d_flags, c->i3d_version
  };
  hash_words(&h, header, sizeof header / sizeof *header);
  for (unsigned i = 0; i < 5; ++i) {
    rvn_hash_u32(&h, c->i3d_tables[i].off);
    rvn_hash_u32(&h, c->i3d_tables[i].count);
  }
  for (uint32_t i = 0; i < c->state_count; ++i) {
    const struct rvn_cgsr_state *s = &c->states[i];
    const uint32_t fields[] = {s->anim_flags, s->frames, s->width, s->height,
                               (uint16_t)s->regx, (uint16_t)s->regy};
    rvn_hash_bytes(&h, s->name, sizeof s->name);
    hash_words(&h, fields, sizeof fields / sizeof *fields);
  }
  for (uint32_t i = 0; i < c->n_offsets; ++i) {
    const struct rvn_cgsr_bitmap *b = &c->bitmaps[i];
    const uint32_t fields[] = {
      b->width, b->height, b->raw_width, b->raw_height, (uint32_t)b->regx,
      (uint32_t)b->regy, b->flags, b->drawmode, b->keycolor, b->offset,
      b->data_off, b->data_size, b->pal_off, b->pal_size, b->alpha_off, b->alpha_size,
      b->zbuf_off, b->zbuf_size, b->norm_off, b->norm_size, b->alias_off, b->alias_size,
      b->dim_corrupt
    };
    hash_words(&h, fields, sizeof fields / sizeof *fields);
  }
  rvn_hash_u64(&h, c->raw_len);
  rvn_hash_bytes(&h, c->raw, c->raw_len);
  if (include_walkmap) {
    rvn_hash_u32(&h, 0x57414c4bu); /* "WALK" */
    rvn_hash_u32(&h, (uint32_t)c->walkmap_state);
    rvn_hash_u32(&h, c->walkmap_packed_len);
    for (uint32_t i = 0; i < c->state_count; ++i) {
      const struct rvn_cgsr_state *s = &c->states[i];
      const uint32_t fields[] = {
        (uint16_t)s->walk_regx, (uint16_t)s->walk_regy, (uint16_t)s->walk_regz,
        s->walk_w, s->walk_h, s->walk_off
      };
      hash_words(&h, fields, sizeof fields / sizeof *fields);
    }
    if (c->walkmap_state == RVN_CGSR_WALKMAP_VALID && c->walkmap_packed_len &&
        (uint64_t)c->walkmap_off + c->walkmap_packed_len <= c->raw_len)
      rvn_hash_bytes(&h, c->raw + c->walkmap_off, c->walkmap_packed_len);
  }
  return rvn_hash_digest(&h);
}

uint64_t rvn_cgsr_hash(const struct rvn_cgsr *c)
{
  return cgsr_hash_impl(c, 0);
}

uint64_t rvn_cgsr_full_hash(const struct rvn_cgsr *c)
{
  return cgsr_hash_impl(c, 1);
}

enum rvn_cgsr_err rvn_tn_parse(const uint8_t *buf, size_t len, struct rvn_tn *out)
{
  if (!out) return RVN_CGSR_ERR_ARG;
  if (len && len != RVN_TN_BYTES) return RVN_CGSR_ERR_FORMAT;
  if (len && !buf) return RVN_CGSR_ERR_ARG;
  struct rvn_tn tn = {.is_empty = len == 0, .w = 24, .h = 16};
  for (size_t i = 0; i < len / 2u; ++i) {
    uint16_t pixel = le16(buf + i * 2u);
    tn.raw555[i] = pixel;
    decode_rgb555(pixel, tn.rgba + i * 4u);
    tn.rgba[i * 4u + 3u] = 255u;
  }
  *out = tn;
  return RVN_CGSR_OK;
}

void rvn_hdrs_init(struct rvn_hdrs *h)
{
  if (h) *h = (struct rvn_hdrs){0};
}

void rvn_hdrs_free(struct rvn_hdrs *h)
{
  if (!h) return;
  free(h->entries);
  free(h->raw);
  rvn_hdrs_init(h);
}

enum rvn_cgsr_err rvn_hdrs_parse(const uint8_t *buf, size_t len, struct rvn_hdrs *out)
{
  if (!buf || !out) return RVN_CGSR_ERR_ARG;
  if (len > RVN_CGSR_MAX_BYTES) return RVN_CGSR_ERR_LIMIT;
  if (len < 12 || memcmp(buf, "HDRS", 4)) return RVN_CGSR_ERR_FORMAT;
  struct rvn_hdrs h = {.version = le32(buf + 4), .count = le32(buf + 8)};
  if (h.version != 1 && h.version != 2) return RVN_CGSR_ERR_UNSUPPORTED;
  if (h.count > RVN_HDRS_MAX_ENTRIES) return RVN_CGSR_ERR_LIMIT;
  size_t pos = 12;
  size_t min_entry_size = h.version == 2 ? 88u : 84u;
  if (h.count > (len - pos) / min_entry_size) return RVN_CGSR_ERR_FORMAT;
  if (h.count) {
    h.entries = calloc(h.count, sizeof *h.entries);
    if (!h.entries) return RVN_CGSR_ERR_OOM;
  }
  for (uint32_t i = 0; i < h.count; ++i) {
    struct rvn_hdrs_entry *e = &h.entries[i];
    if (len - pos < 84u || !memchr(buf + pos, 0, sizeof e->path)) goto invalid;
    memcpy(e->path, buf + pos, sizeof e->path);
    e->hdr_size = le32(buf + pos + 80);
    pos += 84u;
    if (e->hdr_size > len - pos) goto invalid;
    e->hdr_off = (uint32_t)pos;
    pos += e->hdr_size;
    if (h.version == 2) {
      if (len - pos < 4u) goto invalid;
      e->thumb_size = le32(buf + pos);
      pos += 4u;
      e->thumb_off = (uint32_t)pos;
      if (e->thumb_size > len - pos) goto invalid;
      pos += e->thumb_size;
    }
  }
  if (pos != len) goto invalid;
  h.raw = malloc(len);
  if (!h.raw) { rvn_hdrs_free(&h); return RVN_CGSR_ERR_OOM; }
  memcpy(h.raw, buf, len);
  h.raw_len = len;
  rvn_hdrs_free(out);
  *out = h;
  return RVN_CGSR_OK;
invalid:
  rvn_hdrs_free(&h);
  return RVN_CGSR_ERR_FORMAT;
}
