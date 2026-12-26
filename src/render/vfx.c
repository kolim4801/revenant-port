/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "render/vfx.h"

#include "fmt/cgsr.h"
#include "vfs/vfs.h"

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define VFX_MAX_MODELS 64u
#define VFX_MAX_INSTANCES 48u
#define VFX_MAX_PARTICLES 384u
#define VFX_MAX_SCROLLS 16u
#define VFX_MAX_FADES 8u
#define VFX_MAX_PLAYS 16u
#define VFX_MAX_EMITTERS 16u
#define VFX_MAX_RAMP 8u
#define VFX_MAX_SFX_QUEUE 16u
#define VFX_PI 3.14159265358979323846f

struct vfx_ramp_pt {
  float t;
  float v[3];
};

struct vfx_scroll_rule {
  uint32_t state, start_frame;
  uint64_t obj_mask;
  float du, dv;
};

struct vfx_fade_rule {
  uint32_t state;
  uint64_t obj_mask;
  uint32_t n;
  struct vfx_ramp_pt pts[VFX_MAX_RAMP];
  float norm_div;
};

struct vfx_play_cue {
  uint32_t state, frame;
  char sound[32];
};

struct vfx_blend_evt {
  uint32_t state, frame;
  enum rvn_i3d_blend_mode mode;
};

struct vfx_emitter_def {
  uint32_t state, start_frame;
  uint64_t emitter_mask;
  int32_t part_tex_idx;
  float part_base_px;
  float part_u0, part_v0, part_u1, part_v1;
  enum rvn_i3d_blend_mode part_blend;
  int has_part_blend;
  uint32_t pps_n, scale_n, color_n, alpha_n;
  struct vfx_ramp_pt pps[VFX_MAX_RAMP];
  struct vfx_ramp_pt scale[VFX_MAX_RAMP];
  struct vfx_ramp_pt color[VFX_MAX_RAMP];
  struct vfx_ramp_pt alpha[VFX_MAX_RAMP];
  float life_min, life_max;
  float vel_min, vel_max;
  float spread_deg, azimuth_deg;
  float gravity, friction, bounce;
  float emitter_circle_r;
  float local_rot[3], rlocal_rot[3], rglobal_rot[3];
  float relvel;
  uint32_t num_trails;
  uint8_t is_sphere;
  float scl_jit_min, scl_jit_max;
};

struct vfx_model {
  char key[128];
  struct rvn_cgsr c;
  struct rvn_cgsr_i3d_tex_bank tex;
  uint32_t obj_count;
  uint64_t partsys_template_mask;
  enum rvn_i3d_blend_mode default_blend;
  uint32_t scroll_count, fade_count, play_count, blend_count, emitter_count;
  struct vfx_scroll_rule scrolls[VFX_MAX_SCROLLS];
  struct vfx_fade_rule fades[VFX_MAX_FADES];
  struct vfx_play_cue plays[VFX_MAX_PLAYS];
  struct vfx_blend_evt blends[VFX_MAX_PLAYS];
  struct vfx_emitter_def emitters[VFX_MAX_EMITTERS];
};

struct vfx_particle {
  uint8_t active, emitter_idx;
  float x, y, z, base_z;
  float vx, vy, vz;
  float age, life, scale_jit;
  float rot, rvel, orbit_vel;
};

struct vfx_instance {
  uint8_t active, loop, has_light, force_no_ztest;
  uint8_t model_done;
  enum rvn_vfx_kind kind;
  uint32_t model_idx, state_idx, phase;
  int32_t x, y, z;
  int32_t target_x, target_y, target_z;
  float fx, fy, fz;
  float yaw_rad, scale_mul, frame_rate, speed_per_frame;
  float anim_frame, prev_frame, elapsed_frames, explode_ticks;
  uint32_t max_ticks, spawn_order;
  uint32_t rng;
  uint8_t light_r, light_g, light_b, light_intensity;
  uint16_t light_radius, light_mult;
  char tag[32];
  float emit_accum[VFX_MAX_EMITTERS];
  float prev_emit_pos[VFX_MAX_EMITTERS][3];
  uint8_t prev_emit_valid[VFX_MAX_EMITTERS];
  struct vfx_particle parts[VFX_MAX_PARTICLES];
  uint8_t *rgba;
  float *depth;
  size_t buf_cap;
  uint8_t *aux_rgba[3];
  float *aux_depth[3];
  size_t aux_cap[3];
  uint8_t *part_rgba[2];
  float *part_depth[2];
  size_t part_cap[2];
};

struct rvn_vfx_system {
  const struct rvn_vfs *vfs;
  struct vfx_model models[VFX_MAX_MODELS];
  uint32_t model_count, next_spawn_order;
  uint32_t evict_cursor;
  struct vfx_instance inst[VFX_MAX_INSTANCES];
  struct rvn_cgsr_i3d_trs *bones_scratch;
  uint32_t bones_cap;
  float *scroll_scratch;
  float *fade_scratch;
  float *uv_rect_scratch;
  uint32_t attr_obj_cap;
  char sfx_queue[VFX_MAX_SFX_QUEUE][32];
  uint32_t sfx_head, sfx_count;
};

static unsigned char vfx_lower(unsigned char c)
{
  return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static int vfx_ieq(const char *a, const char *b)
{
  if (!a || !b) return 0;
  while (*a && *b && vfx_lower((unsigned char)*a) == vfx_lower((unsigned char)*b)) {
    ++a;
    ++b;
  }
  return *a == *b;
}

static int vfx_fold_key(const char *src, char *dst, size_t cap)
{
  size_t n = 0;
  if (!src || !*src || !dst || cap < 2u) return 0;
  while (*src && *src != '#') {
    if (n + 1u >= cap) break;
    unsigned char ch = vfx_lower((unsigned char)*src++);
    dst[n++] = (ch == '\\') ? '/' : (char)ch;
  }
  dst[n] = 0;
  return n > 0u;
}

static void vfx_copy(char *dst, size_t cap, const char *src)
{
  size_t n = 0;
  if (!dst || !cap) return;
  if (src) {
    while (n + 1u < cap && src[n]) {
      dst[n] = src[n];
      ++n;
    }
  }
  dst[n] = 0;
}

static uint32_t vfx_u32_le(const uint8_t *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t vfx_u16_le(const uint8_t *p)
{
  return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}

static float vfx_f32_le(const uint8_t *p)
{
  uint32_t bits = vfx_u32_le(p);
  float f = 0.0f;
  memcpy(&f, &bits, sizeof f);
  return f;
}

static float vfx_rand01(uint32_t *state)
{
  *state = (*state) * 1664525u + 1013904223u;
  return (float)((*state >> 8) & 0xffffffu) / 16777216.0f;
}

static const char *vfx_skip_ws(const char *p)
{
  while (*p == ' ' || *p == '\t') ++p;
  return p;
}

static enum rvn_i3d_blend_mode vfx_parse_blend_name(const char *s)
{
  if (!s) return RVN_I3D_BLEND_OPAQUE;
  if (vfx_ieq(s, "alpha")) return RVN_I3D_BLEND_ALPHA;
  if (vfx_ieq(s, "litalpha")) return RVN_I3D_BLEND_LITALPHA;
  if (vfx_ieq(s, "add")) return RVN_I3D_BLEND_ADD;
  if (vfx_ieq(s, "litadd")) return RVN_I3D_BLEND_LITADD;
  if (vfx_ieq(s, "nocheckz")) return RVN_I3D_BLEND_NOCHECKZ;
  if (vfx_ieq(s, "litalphaz")) return RVN_I3D_BLEND_LITALPHAZ;
  if (vfx_ieq(s, "litaddz")) return RVN_I3D_BLEND_LITADDZ;
  if (vfx_ieq(s, "alphaadd")) return RVN_I3D_BLEND_ALPHAADD;
  return RVN_I3D_BLEND_OPAQUE;
}

static uint64_t vfx_match_obj_list(const struct rvn_cgsr *c, const char *expr)
{
  uint64_t mask = 0u;
  const char *p = vfx_skip_ws(expr);
  if (*p == '(') ++p;
  while (*p && *p != ')') {
    p = vfx_skip_ws(p);
    if (*p == ',' || *p == '"') {
      ++p;
      continue;
    }
    if (*p == ')' || !*p) break;
    char token[40];
    size_t n = 0;
    while (*p && *p != ',' && *p != ')' && *p != '"') {
      if (n + 1u < sizeof token) token[n++] = *p;
      ++p;
    }
    while (n > 0u && (token[n - 1u] == ' ' || token[n - 1u] == '\t')) --n;
    token[n] = 0;
    if (n > 0u) mask |= rvn_cgsr_i3d_object_mask(c, token);
    if (*p == '"') ++p;
    if (*p == ',') ++p;
  }
  return mask;
}

static const char *vfx_find_key(const char *arg, const char *key)
{
  size_t klen = strlen(key);
  int depth_paren = 0, depth_brack = 0, in_quote = 0;
  for (const char *p = arg; *p; ++p) {
    if (*p == '"') { if (in_quote || strchr(p + 1, '"')) in_quote = !in_quote; continue; }
    if (in_quote) continue;
    if (*p == '(') { ++depth_paren; continue; }
    if (*p == ')') { if (depth_paren > 0) --depth_paren; continue; }
    if (*p == '[') { ++depth_brack; continue; }
    if (*p == ']') { if (depth_brack > 0) --depth_brack; continue; }
    if (depth_paren || depth_brack) continue;
    if (p > arg && p[-1] != ',' && p[-1] != ' ' && p[-1] != '\t') continue;
    size_t i = 0;
    while (i < klen && p[i] && vfx_lower((unsigned char)p[i]) == vfx_lower((unsigned char)key[i]))
      ++i;
    if (i == klen) {
      const char *q = vfx_skip_ws(p + klen);
      if (*q == '=' || (*q == '(' && strcmp(key, "obj") == 0) ||
          (*q == '[' && strcmp(key, "color") == 0))
        return *q == '=' ? vfx_skip_ws(q + 1) : q;
    }
  }
  return NULL;
}

static float vfx_finite_clamp(float v, float lo, float hi, float fallback)
{
  if (!isfinite(v)) return fallback;
  return v < lo ? lo : (v > hi ? hi : v);
}

static void vfx_parse_range(const char *val, float def_a, float def_b,
                            float lo, float hi, float *out_a, float *out_b)
{
  if (!val) {
    *out_a = def_a;
    *out_b = def_b;
    return;
  }
  const char *p = vfx_skip_ws(val);
  if (*p == '[') ++p;
  char *end = NULL;
  float a = strtof(p, &end);
  if (end == p) {
    *out_a = def_a;
    *out_b = def_b;
    return;
  }
  if (*end == ':') {
    char *end2 = NULL;
    float b = strtof(end + 1, &end2);
    if (end2 != end + 1 && (*end2 == '\0' || *end2 == ',' || *end2 == ']')) {
      *out_a = vfx_finite_clamp(a, lo, hi, def_a);
      *out_b = vfx_finite_clamp(b, lo, hi, def_b);
      return;
    }
    if (*end == ':' && *end2 == '\0') {
      *out_a = vfx_finite_clamp(a, lo, hi, def_a);
      *out_b = vfx_finite_clamp(b, lo, hi, def_b);
      return;
    }
    if (strchr(end + 1, ',')) {
      /* Time-bracket scalar like [0:0.1]: pick first value. */
      *out_a = vfx_finite_clamp(b, lo, hi, def_a);
      *out_b = vfx_finite_clamp(b, lo, hi, def_b);
      return;
    }
  }
  *out_a = vfx_finite_clamp(a, lo, hi, def_a);
  *out_b = vfx_finite_clamp(a, lo, hi, def_b);
}

static void vfx_parse_ramp1(const char *val, float def_val, float lo, float hi,
                            struct vfx_ramp_pt pts[VFX_MAX_RAMP], uint32_t *out_n)
{
  *out_n = 0;
  if (!val) {
    pts[0] = (struct vfx_ramp_pt){0.0f, {def_val, def_val, def_val}};
    *out_n = 1u;
    return;
  }
  const char *p = vfx_skip_ws(val);
  if (*p != '[') {
    float v = vfx_finite_clamp(strtof(p, NULL), lo, hi, def_val);
    pts[0] = (struct vfx_ramp_pt){0.0f, {v, v, v}};
    *out_n = 1u;
    return;
  }
  ++p;
  while (*p && *p != ']' && *out_n < VFX_MAX_RAMP) {
    char *e1 = NULL, *e2 = NULL;
    float t = strtof(p, &e1);
    if (e1 == p || *e1 != ':') break;
    float v = strtof(e1 + 1, &e2);
    if (e2 == e1 + 1) break;
    t = vfx_finite_clamp(t, -FLT_MAX / 2.0f, FLT_MAX / 2.0f, 0.0f);
    v = vfx_finite_clamp(v, lo, hi, def_val);
    pts[(*out_n)++] = (struct vfx_ramp_pt){t, {v, v, v}};
    p = vfx_skip_ws(e2);
    if (*p == ',') ++p;
  }
  if (*out_n == 0u) {
    pts[0] = (struct vfx_ramp_pt){0.0f, {def_val, def_val, def_val}};
    *out_n = 1u;
  }
}

static void vfx_parse_ramp3(const char *val, struct vfx_ramp_pt pts[VFX_MAX_RAMP], uint32_t *out_n)
{
  *out_n = 0;
  if (!val) {
    pts[0] = (struct vfx_ramp_pt){0.0f, {255.0f, 255.0f, 255.0f}};
    *out_n = 1u;
    return;
  }
  const char *p = vfx_skip_ws(val);
  if (*p != '[') {
    pts[0] = (struct vfx_ramp_pt){0.0f, {255.0f, 255.0f, 255.0f}};
    *out_n = 1u;
    return;
  }
  ++p;
  while (*p && *p != ']' && *out_n < VFX_MAX_RAMP) {
    char *e1 = NULL;
    float t = strtof(p, &e1);
    if (e1 == p || *e1 != ':') break;
    const char *q = vfx_skip_ws(e1 + 1);
    if (*q != '(') break;
    ++q;
    char *er = NULL, *eg = NULL, *eb = NULL;
    float r = strtof(q, &er);
    if (er == q || *er != ',') break;
    float g = strtof(er + 1, &eg);
    if (eg == er + 1 || *eg != ',') break;
    float b = strtof(eg + 1, &eb);
    if (eb == eg + 1) break;
    t = vfx_finite_clamp(t, -FLT_MAX / 2.0f, FLT_MAX / 2.0f, 0.0f);
    r = vfx_finite_clamp(r, 0.0f, 255.0f, 255.0f);
    g = vfx_finite_clamp(g, 0.0f, 255.0f, 255.0f);
    b = vfx_finite_clamp(b, 0.0f, 255.0f, 255.0f);
    pts[(*out_n)++] = (struct vfx_ramp_pt){t, {r, g, b}};
    q = vfx_skip_ws(eb);
    if (*q == ')') ++q;
    q = vfx_skip_ws(q);
    if (*q == ',') ++q;
    p = q;
  }
  if (*out_n == 0u) {
    pts[0] = (struct vfx_ramp_pt){0.0f, {255.0f, 255.0f, 255.0f}};
    *out_n = 1u;
  }
}

static void vfx_eval_ramp(const struct vfx_ramp_pt *pts, uint32_t n, float t, float out[3])
{
  if (!n) {
    out[0] = out[1] = out[2] = 0.0f;
    return;
  }
  if (n == 1u || t <= pts[0].t) {
    memcpy(out, pts[0].v, 3u * sizeof(float));
    return;
  }
  for (uint32_t i = 1u; i < n; ++i) {
    if (t <= pts[i].t) {
      float span = pts[i].t - pts[i - 1u].t;
      float alpha = span > 1e-5f ? (t - pts[i - 1u].t) / span : 1.0f;
      for (unsigned k = 0; k < 3u; ++k)
        out[k] = pts[i - 1u].v[k] + (pts[i].v[k] - pts[i - 1u].v[k]) * alpha;
      return;
    }
  }
  memcpy(out, pts[n - 1u].v, 3u * sizeof(float));
}

static void vfx_lookup_part_obj(const struct vfx_model *m, const char *name_expr,
                                int32_t *out_tex_idx, float *out_base_px, uint64_t *out_mask,
                                float out_uv[4])
{
  *out_tex_idx = -1;
  *out_base_px = 16.0f;
  out_uv[0] = out_uv[1] = 0.0f;
  out_uv[2] = out_uv[3] = 1.0f;
  char clean[40];
  const char *p = vfx_skip_ws(name_expr);
  if (*p == '"') ++p;
  size_t n = 0;
  while (*p && *p != ',' && *p != ')' && *p != ' ' && *p != '\t') {
    if (n + 1u < sizeof clean) clean[n++] = *p;
    ++p;
  }
  if (n > 0u && clean[n - 1u] == '"') --n;
  clean[n] = 0;
  uint64_t mask = rvn_cgsr_i3d_object_mask(&m->c, clean);
  *out_mask = mask;
  if (!mask || m->c.kind != RVN_CGSR_KIND_MODEL3D) return;
  uint32_t obj_idx = 0;
  while (obj_idx < 64u && !(mask & (UINT64_C(1) << obj_idx))) ++obj_idx;
  if (obj_idx >= m->obj_count) return;
  const uint8_t *base = m->c.raw + m->c.data_base;
  size_t len = m->c.data_size;
  uint32_t tc = vfx_u32_le(base + 36u), vc = vfx_u32_le(base + 12u);
  uint64_t vo = 24u + (uint64_t)vfx_u32_le(base + 16u);
  uint64_t oo = 48u + (uint64_t)vfx_u32_le(base + 48u);
  if (oo + ((uint64_t)obj_idx + 1u) * 48u > len) return;
  uint64_t ob = oo + (uint64_t)obj_idx * 48u;
  uint32_t sv = vfx_u16_le(base + ob + 34u), nv = vfx_u32_le(base + ob + 36u);
  if (nv > 0u && sv + nv <= vc && vo + (uint64_t)(sv + nv) * 32u <= len) {
    float minx = 1e9f, maxx = -1e9f;
    float u_min = INFINITY, u_max = -INFINITY;
    float v_min = INFINITY, v_max = -INFINITY;
    for (uint32_t j = sv; j < sv + nv; ++j) {
      const uint8_t *vertex = base + vo + (uint64_t)j * 32u;
      float vx = vfx_f32_le(vertex);
      float u = vfx_f32_le(vertex + 24u);
      float v = vfx_f32_le(vertex + 28u);
      if (vx < minx) minx = vx;
      if (vx > maxx) maxx = vx;
      u_min = fminf(u_min, u);
      u_max = fmaxf(u_max, u);
      v_min = fminf(v_min, v);
      v_max = fmaxf(v_max, v);
    }
    if (u_max > u_min + 0.01f && v_max > v_min + 0.01f) {
      out_uv[0] = fminf(1.0f, fmaxf(0.0f, u_min));
      out_uv[1] = fminf(1.0f, fmaxf(0.0f, v_min));
      out_uv[2] = fminf(1.0f, fmaxf(0.0f, u_max));
      out_uv[3] = fminf(1.0f, fmaxf(0.0f, v_max));
    }
    if (maxx > minx) *out_base_px = (maxx - minx) * 1.41421356f;
    if (*out_base_px > 26.0f) *out_base_px = 26.0f;
  }
  uint64_t groups = ob + 40u + vfx_u32_le(base + ob + 40u);
  if (groups + ((uint64_t)tc + 1u) * 4u <= len) {
    for (uint32_t s = 1u; s <= tc; ++s) {
      if (vfx_u16_le(base + groups + (uint64_t)s * 4u + 2u) > 0u) {
        *out_tex_idx = (int32_t)(s - 1u);
        break;
      }
    }
  }
}

static void vfx_parse_rotation(const char *val, float out[3])
{
  if (!val) return;
  const char *p = strchr(val, '(');
  if (!p) return;
  ++p;
  for (unsigned i = 0; i < 3u; ++i) {
    char *end;
    float v = strtof(p, &end);
    if (end == p) return;
    out[i] = vfx_finite_clamp(v, -36000.0f, 36000.0f, 0.0f);
    p = vfx_skip_ws(end);
    if (i < 2u) {
      if (*p != ',') return;
      ++p;
    }
  }
}

static void vfx_parse_model_scripts(struct vfx_model *m)
{
  uint32_t sc = rvn_cgsr_i3d_script_count(&m->c);
  uint32_t st_count = m->c.state_count;
  uint64_t *st_base = calloc(st_count, sizeof *st_base);
  if (st_base) {
    for (uint32_t s = 1u; s < st_count; ++s)
      st_base[s] = st_base[s - 1u] + rvn_cgsr_i3d_state_frame_count(&m->c, s - 1u);
  }
  for (uint32_t i = 0; i < sc; ++i) {
    struct rvn_cgsr_i3d_script_event ev;
    if (!rvn_cgsr_i3d_script_get(&m->c, i, &ev)) continue;
    uint32_t local_frame = ev.frame;
    if (ev.state > 0u && ev.state < m->c.state_count) {
      uint64_t base = st_base ? st_base[ev.state] : 0u;
      if (!st_base)
        for (uint32_t s = 0; s < ev.state; ++s)
          base += rvn_cgsr_i3d_state_frame_count(&m->c, s);
      if (base <= ev.frame) local_frame = ev.frame - (uint32_t)base;
    }
    if (vfx_ieq(ev.cmd, "blendcont")) {
      if (m->blend_count < VFX_MAX_PLAYS) {
        m->blends[m->blend_count++] = (struct vfx_blend_evt){
          .state = ev.state, .frame = local_frame, .mode = vfx_parse_blend_name(ev.arg)
        };
      }
    } else if (vfx_ieq(ev.cmd, "play")) {
      if (m->play_count < VFX_MAX_PLAYS) {
        struct vfx_play_cue *pc = &m->plays[m->play_count++];
        pc->state = ev.state;
        pc->frame = local_frame;
        vfx_copy(pc->sound, sizeof pc->sound, ev.arg);
      }
    } else if (vfx_ieq(ev.cmd, "scrolltex")) {
      if (m->scroll_count < VFX_MAX_SCROLLS) {
        struct vfx_scroll_rule sr = {.state = ev.state, .start_frame = local_frame};
        const char *o = vfx_find_key(ev.arg, "obj");
        const char *du = vfx_find_key(ev.arg, "du");
        const char *dv = vfx_find_key(ev.arg, "dv");
        if (o) sr.obj_mask = vfx_match_obj_list(&m->c, o);
        if (du) sr.du = vfx_finite_clamp(strtof(du, NULL), -16.0f, 16.0f, 0.0f);
        if (dv) sr.dv = vfx_finite_clamp(strtof(dv, NULL), -16.0f, 16.0f, 0.0f);
        m->scrolls[m->scroll_count++] = sr;
      }
    } else if (vfx_ieq(ev.cmd, "fadeobj")) {
      if (m->fade_count < VFX_MAX_FADES) {
        struct vfx_fade_rule fr = {.state = ev.state};
        const char *o = vfx_find_key(ev.arg, "obj");
        const char *col = vfx_find_key(ev.arg, "color");
        if (o) fr.obj_mask = vfx_match_obj_list(&m->c, o);
        vfx_parse_ramp3(col, fr.pts, &fr.n);
        float max_c = 0.0f;
        for (uint32_t k = 0; k < fr.n; ++k)
          for (unsigned c = 0; c < 3u; ++c)
            if (fr.pts[k].v[c] > max_c) max_c = fr.pts[k].v[c];
        fr.norm_div = max_c <= 200.0f ? 100.0f : 255.0f;
        m->fades[m->fade_count++] = fr;
      }
    } else if (vfx_ieq(ev.cmd, "partsys")) {
      if (m->emitter_count < VFX_MAX_EMITTERS) {
        struct vfx_emitter_def ed = {
          .state = ev.state, .start_frame = local_frame,
          .part_tex_idx = -1, .part_base_px = 16.0f,
          .part_u0 = 0.0f, .part_v0 = 0.0f, .part_u1 = 1.0f, .part_v1 = 1.0f,
          .life_min = 15.0f, .life_max = 25.0f,
          .vel_min = 1.0f, .vel_max = 2.0f,
          .spread_deg = 360.0f, .azimuth_deg = 180.0f
        };
        const char *o = vfx_find_key(ev.arg, "obj");
        const char *part = vfx_find_key(ev.arg, "particle");
        uint64_t tmpl_mask = 0u;
        if (o) ed.emitter_mask = vfx_match_obj_list(&m->c, o);
        if (part) {
          float uv[4];
          vfx_lookup_part_obj(m, part, &ed.part_tex_idx, &ed.part_base_px, &tmpl_mask, uv);
          ed.part_u0 = uv[0];
          ed.part_v0 = uv[1];
          ed.part_u1 = uv[2];
          ed.part_v1 = uv[3];
          m->partsys_template_mask |= tmpl_mask;
        }
        vfx_parse_ramp1(vfx_find_key(ev.arg, "pps"), 25.0f, 0.0f, 500.0f, ed.pps, &ed.pps_n);
        vfx_parse_ramp1(vfx_find_key(ev.arg, "scale"), 1.0f, 0.0f, 20.0f, ed.scale, &ed.scale_n);
        vfx_parse_ramp3(vfx_find_key(ev.arg, "color"), ed.color, &ed.color_n);
        vfx_parse_ramp1(vfx_find_key(ev.arg, "alpha"), 1.0f, 0.0f, 1.0f, ed.alpha, &ed.alpha_n);
        vfx_parse_range(vfx_find_key(ev.arg, "lifespan"), 15.0f, 25.0f,
                        1.0f, 600.0f, &ed.life_min, &ed.life_max);
        vfx_parse_range(vfx_find_key(ev.arg, "initialvelocity"), 1.0f, 2.0f,
                        -200.0f, 200.0f, &ed.vel_min, &ed.vel_max);
        vfx_parse_range(vfx_find_key(ev.arg, "scljitter"), 0.0f, 0.0f,
                        -10.0f, 10.0f, &ed.scl_jit_min, &ed.scl_jit_max);
        float tmp_b = 0.0f;
        const char *sp = vfx_find_key(ev.arg, "spread");
        const char *az = vfx_find_key(ev.arg, "azimuth");
        const char *gr = vfx_find_key(ev.arg, "gravity");
        const char *fr = vfx_find_key(ev.arg, "friction");
        const char *bn = vfx_find_key(ev.arg, "bounce");
        const char *es = vfx_find_key(ev.arg, "emittersize");
        const char *et = vfx_find_key(ev.arg, "emittertype");
        const char *bm = vfx_find_key(ev.arg, "blendmode");
        const char *nt = vfx_find_key(ev.arg, "numtrails");
        const char *rv = vfx_find_key(ev.arg, "relvel");
        vfx_parse_rotation(vfx_find_key(ev.arg, "localrotation"), ed.local_rot);
        vfx_parse_rotation(vfx_find_key(ev.arg, "rlocalrotation"), ed.rlocal_rot);
        vfx_parse_rotation(vfx_find_key(ev.arg, "rglobalrotation"), ed.rglobal_rot);
        if (nt) ed.num_trails = (uint32_t)vfx_finite_clamp(strtof(nt, NULL), 0.0f, 3.0f, 0.0f);
        if (rv) ed.relvel = vfx_finite_clamp(strtof(rv, NULL), -2.0f, 2.0f, 0.0f);
        if (sp) vfx_parse_range(sp, 360.0f, 360.0f, -360.0f, 360.0f, &ed.spread_deg, &tmp_b);
        if (az) vfx_parse_range(az, 180.0f, 180.0f, -360.0f, 360.0f, &ed.azimuth_deg, &tmp_b);
        if (gr) vfx_parse_range(gr, 0.0f, 0.0f, -20.0f, 20.0f, &ed.gravity, &tmp_b);
        if (fr) vfx_parse_range(fr, 0.0f, 0.0f, 0.0f, 1.0f, &ed.friction, &tmp_b);
        if (bn) vfx_parse_range(bn, 0.0f, 0.0f, -100.0f, 100.0f, &ed.bounce, &tmp_b);
        if (et && *et == '"') ++et;
        if (et && vfx_lower((unsigned char)*et) == 's') ed.is_sphere = 1u;
        if (es && et && (ed.is_sphere || vfx_lower((unsigned char)*et) == 'c'))
          ed.emitter_circle_r = vfx_finite_clamp(strtof(es, NULL), 0.0f, 512.0f, 0.0f);
        if (bm) {
          char btok[24];
          size_t n = 0;
          while (bm[n] && bm[n] != ',' && n + 1u < sizeof btok) { btok[n] = bm[n]; ++n; }
          btok[n] = 0;
          ed.part_blend = vfx_parse_blend_name(btok);
          ed.has_part_blend = 1;
        }
        m->emitters[m->emitter_count++] = ed;
      }
    }
  }
  free(st_base);
}

static int vfx_vfs_read_model(const struct rvn_vfs *vfs, const char *folded,
                              uint8_t **out_raw, size_t *out_len)
{
  static const char *const prefixes[] = {
    "", "imagery/", "imagery/magic/", "imagery/misc/"
  };
  int has_ext = strstr(folded, ".i3d") != NULL;
  for (int pass = 0; pass < (has_ext ? 1 : 2); ++pass) {
    for (unsigned p = 0; p < 4u; ++p) {
      char cand[256];
      size_t pn = strlen(prefixes[p]), fn = strlen(folded);
      size_t ext = pass ? 4u : 0u;
      if (pn + fn + ext >= sizeof cand) continue;
      memcpy(cand, prefixes[p], pn);
      memcpy(cand + pn, folded, fn);
      if (pass) memcpy(cand + pn + fn, ".i3d", 4);
      cand[pn + fn + ext] = 0;
      if (rvn_vfs_read(vfs, cand, RVN_CGSR_MAX_BYTES, out_raw, out_len) == RVN_VFS_OK)
        return 1;
    }
  }
  if (vfx_ieq(folded, "vapor") || vfx_ieq(folded, "vapor.i3d") ||
      vfx_ieq(folded, "imagery/magic/vapor") || vfx_ieq(folded, "imagery/magic/vapor.i3d"))
    return rvn_vfs_read(vfs, "imagery/magic/sgeyser.i3d", RVN_CGSR_MAX_BYTES, out_raw, out_len) == RVN_VFS_OK;
  return 0;
}

static void vfx_free_models(struct rvn_vfx_system *sys)
{
  for (uint32_t i = 0; i < sys->model_count; ++i) {
    rvn_cgsr_free(&sys->models[i].c);
    rvn_cgsr_i3d_tex_bank_free(&sys->models[i].tex);
  }
  memset(sys->models, 0, sizeof sys->models);
  sys->model_count = 0u;
}

static int32_t vfx_load_model(struct rvn_vfx_system *sys, const char *path)
{
  char key[128];
  if (!sys || !sys->vfs || !vfx_fold_key(path, key, sizeof key)) return -1;
  for (uint32_t i = 0; i < sys->model_count; ++i) {
    if (!strcmp(sys->models[i].key, key)) return (int32_t)i;
  }
  uint32_t idx = sys->model_count;
  if (idx >= VFX_MAX_MODELS) {
    for (uint32_t off = 0; off < VFX_MAX_MODELS; ++off) {
      uint32_t cand = (sys->evict_cursor + off) % VFX_MAX_MODELS;
      uint32_t j = 0;
      for (; j < VFX_MAX_INSTANCES; ++j) {
        if (sys->inst[j].active && sys->inst[j].model_idx == cand) break;
      }
      if (j == VFX_MAX_INSTANCES) {
        idx = cand;
        break;
      }
    }
    if (idx >= VFX_MAX_MODELS) return -1;
  }
  uint8_t *raw = NULL;
  size_t len = 0;
  if (!vfx_vfs_read_model(sys->vfs, key, &raw, &len)) return -1;
  struct vfx_model m = {0};
  enum rvn_cgsr_err err = rvn_cgsr_parse(raw, len, &m.c);
  free(raw);
  struct rvn_cgsr_i3d_info info;
  if (err != RVN_CGSR_OK || rvn_cgsr_i3d_inspect(&m.c, &info) != RVN_CGSR_OK ||
      rvn_cgsr_i3d_tex_bank_decode(&m.c, &m.tex) != RVN_CGSR_OK) {
    rvn_cgsr_free(&m.c);
    rvn_cgsr_i3d_tex_bank_free(&m.tex);
    return -1;
  }
  m.obj_count = rvn_cgsr_i3d_object_count(&m.c);
  if (!m.obj_count) {
    rvn_cgsr_free(&m.c);
    rvn_cgsr_i3d_tex_bank_free(&m.tex);
    return -1;
  }
  m.default_blend = rvn_cgsr_i3d_default_blend(&m.c, &m.tex, 0u);
  vfx_copy(m.key, sizeof m.key, key);
  vfx_parse_model_scripts(&m);
  if (sys->model_count >= VFX_MAX_MODELS) {
    rvn_cgsr_free(&sys->models[idx].c);
    rvn_cgsr_i3d_tex_bank_free(&sys->models[idx].tex);
    memset(&sys->models[idx], 0, sizeof sys->models[idx]);
    sys->models[idx] = m;
    sys->evict_cursor = (idx + 1u) % VFX_MAX_MODELS;
    return (int32_t)idx;
  }
  ++sys->model_count;
  sys->models[idx] = m;
  return (int32_t)idx;
}

static uint32_t vfx_resolve_state(const struct vfx_model *m, const char *req)
{
  uint32_t st = 0u;
  if (req && *req && rvn_cgsr_find_state(&m->c, req, &st)) return st;
  if (rvn_cgsr_find_state(&m->c, "start", &st)) return st;
  if (rvn_cgsr_find_state(&m->c, "still", &st)) return st;
  return 0u;
}

static uint32_t vfx_state_frames(const struct vfx_model *m, uint32_t st)
{
  return rvn_cgsr_i3d_state_frame_count(&m->c, st);
}

static enum rvn_i3d_blend_mode vfx_blend_at(const struct vfx_model *m, uint32_t st, uint32_t frame)
{
  enum rvn_i3d_blend_mode mode = m->default_blend;
  for (uint32_t i = 0; i < m->blend_count; ++i) {
    if ((m->blends[i].state == st || (m->blends[i].state == 0u && st > 0u)) &&
        frame >= m->blends[i].frame)
      mode = m->blends[i].mode;
  }
  return mode;
}

static int vfx_reserve_bones(struct rvn_vfx_system *sys, uint32_t oc)
{
  if (oc > sys->bones_cap) {
    struct rvn_cgsr_i3d_trs *nb = realloc(sys->bones_scratch, (size_t)oc * sizeof *nb);
    if (!nb) return 0;
    sys->bones_scratch = nb;
    sys->bones_cap = oc;
  }
  if (oc > sys->attr_obj_cap) {
    float *sc = realloc(sys->scroll_scratch, (size_t)oc * 2u * sizeof(float));
    if (!sc) return 0;
    sys->scroll_scratch = sc;
    float *fd = realloc(sys->fade_scratch, (size_t)oc * 4u * sizeof(float));
    if (!fd) return 0;
    sys->fade_scratch = fd;
    float *uv = realloc(sys->uv_rect_scratch, (size_t)oc * 4u * sizeof(float));
    if (!uv) return 0;
    sys->uv_rect_scratch = uv;
    sys->attr_obj_cap = oc;
  }
  return 1;
}

static void vfx_push_sfx(struct rvn_vfx_system *sys, const char *name)
{
  if (!name || !*name || sys->sfx_count >= VFX_MAX_SFX_QUEUE) return;
  uint32_t tail = (sys->sfx_head + sys->sfx_count) % VFX_MAX_SFX_QUEUE;
  vfx_copy(sys->sfx_queue[tail], sizeof sys->sfx_queue[tail], name);
  ++sys->sfx_count;
}

struct rvn_vfx_system *rvn_vfx_create(const struct rvn_vfs *vfs)
{
  struct rvn_vfx_system *sys = calloc(1, sizeof *sys);
  if (!sys) return NULL;
  sys->vfs = vfs;
  return sys;
}

void rvn_vfx_destroy(struct rvn_vfx_system *sys)
{
  if (!sys) return;
  rvn_vfx_clear(sys);
  vfx_free_models(sys);
  for (uint32_t i = 0; i < VFX_MAX_INSTANCES; ++i) {
    free(sys->inst[i].rgba);
    free(sys->inst[i].depth);
    free(sys->inst[i].aux_rgba[2]);
    free(sys->inst[i].aux_depth[2]);
    for (size_t j = 0; j < 2; ++j) {
      free(sys->inst[i].aux_rgba[j]);
      free(sys->inst[i].aux_depth[j]);
      free(sys->inst[i].part_rgba[j]);
      free(sys->inst[i].part_depth[j]);
    }
  }
  free(sys->bones_scratch);
  free(sys->scroll_scratch);
  free(sys->fade_scratch);
  free(sys->uv_rect_scratch);
  free(sys);
}

void rvn_vfx_set_vfs(struct rvn_vfx_system *sys, const struct rvn_vfs *vfs)
{
  if (!sys) return;
  rvn_vfx_clear(sys);
  vfx_free_models(sys);
  sys->vfs = vfs;
}

void rvn_vfx_clear(struct rvn_vfx_system *sys)
{
  if (!sys) return;
  for (uint32_t i = 0; i < VFX_MAX_INSTANCES; ++i) {
    sys->inst[i].active = 0;
    sys->inst[i].model_done = 0u;
    memset(sys->inst[i].parts, 0, sizeof sys->inst[i].parts);
    memset(sys->inst[i].emit_accum, 0, sizeof sys->inst[i].emit_accum);
  }
  sys->sfx_head = sys->sfx_count = 0u;
}

int rvn_vfx_has_model(struct rvn_vfx_system *sys, const char *path)
{
  return vfx_load_model(sys, path) >= 0;
}

int rvn_vfx_prewarm(struct rvn_vfx_system *sys, const char *path)
{
  return vfx_load_model(sys, path) >= 0;
}

int rvn_vfx_spawn(struct rvn_vfx_system *sys, const struct rvn_vfx_spawn_params *params)
{
  if (!sys || !params) return -1;
  int32_t midx = vfx_load_model(sys, params->model_path);
  if (midx < 0) return -1;
  const struct vfx_model *m = &sys->models[midx];

  uint32_t slot = UINT32_MAX;
  if (params->tag[0]) {
    for (uint32_t i = 0; i < VFX_MAX_INSTANCES; ++i) {
      if (sys->inst[i].active && vfx_ieq(sys->inst[i].tag, params->tag)) {
        slot = i;
        break;
      }
    }
  }
  if (slot == UINT32_MAX) {
    uint32_t oldest_i = 0, oldest_order = UINT32_MAX;
    for (uint32_t i = 0; i < VFX_MAX_INSTANCES; ++i) {
      if (!sys->inst[i].active) { slot = i; break; }
      if (sys->inst[i].spawn_order < oldest_order) {
        oldest_order = sys->inst[i].spawn_order;
        oldest_i = i;
      }
    }
    if (slot == UINT32_MAX) slot = oldest_i;
  }

  struct vfx_instance *in = &sys->inst[slot];
  uint8_t *kept_rgba = in->rgba;
  float *kept_depth = in->depth;
  size_t kept_cap = in->buf_cap;
  uint8_t *kept_aux_rgba[3] = {in->aux_rgba[0], in->aux_rgba[1], in->aux_rgba[2]};
  float *kept_aux_depth[3] = {in->aux_depth[0], in->aux_depth[1], in->aux_depth[2]};
  size_t kept_aux_cap[3] = {in->aux_cap[0], in->aux_cap[1], in->aux_cap[2]};
  uint8_t *kept_part_rgba[2] = {in->part_rgba[0], in->part_rgba[1]};
  float *kept_part_depth[2] = {in->part_depth[0], in->part_depth[1]};
  size_t kept_part_cap[2] = {in->part_cap[0], in->part_cap[1]};
  memset(in, 0, sizeof *in);
  in->rgba = kept_rgba;
  in->depth = kept_depth;
  in->buf_cap = kept_cap;
  memcpy(in->aux_rgba, kept_aux_rgba, sizeof in->aux_rgba);
  memcpy(in->aux_depth, kept_aux_depth, sizeof in->aux_depth);
  memcpy(in->aux_cap, kept_aux_cap, sizeof in->aux_cap);
  memcpy(in->part_rgba, kept_part_rgba, sizeof in->part_rgba);
  memcpy(in->part_depth, kept_part_depth, sizeof in->part_depth);
  memcpy(in->part_cap, kept_part_cap, sizeof in->part_cap);

  in->active = 1u;
  in->kind = params->kind;
  in->model_idx = (uint32_t)midx;
  in->x = params->x;
  in->y = params->y;
  in->z = params->z;
  in->target_x = params->target_x;
  in->target_y = params->target_y;
  in->target_z = params->target_z;
  in->fx = (float)params->x;
  in->fy = (float)params->y;
  in->fz = (float)params->z;
  in->yaw_rad = isfinite(params->yaw_rad) ? params->yaw_rad : 0.0f;
  in->scale_mul = (isfinite(params->scale_mul) && params->scale_mul > 0.0f) ? fminf(params->scale_mul, 64.0f) : 1.0f;
  in->frame_rate = (isfinite(params->frame_rate) && params->frame_rate > 0.0f) ? fminf(params->frame_rate, 256.0f) : 1.0f;
  in->speed_per_frame = (isfinite(params->speed_per_frame) && params->speed_per_frame > 0.0f)
      ? fminf(params->speed_per_frame, 4096.0f) : 14.0f;
  in->max_ticks = params->max_ticks;
  in->loop = params->loop ? 1u : 0u;
  in->has_light = params->has_light ? 1u : 0u;
  in->force_no_ztest = params->force_no_ztest ? 1u : 0u;
  in->light_r = params->light_r;
  in->light_g = params->light_g;
  in->light_b = params->light_b;
  in->light_intensity = params->light_intensity;
  in->light_radius = params->light_radius;
  in->light_mult = params->light_mult;
  vfx_copy(in->tag, sizeof in->tag, params->tag);
  in->spawn_order = ++sys->next_spawn_order;
  in->rng = params->seed ? params->seed : (in->spawn_order * 2654435761u + 1u);
  in->prev_frame = -1.0f;

  if (in->kind == RVN_VFX_PROJECTILE) {
    uint32_t lst = 0, fst = 0;
    if (rvn_cgsr_find_state(&m->c, "launch", &lst)) {
      in->state_idx = lst;
      in->phase = 0u;
    } else if (rvn_cgsr_find_state(&m->c, "fly", &fst)) {
      in->state_idx = fst;
      in->phase = 1u;
    } else {
      in->state_idx = vfx_resolve_state(m, params->state_name);
      in->phase = 1u;
    }
    float dx = (float)((int64_t)in->target_x - (int64_t)in->x);
    float dy = (float)((int64_t)in->target_y - (int64_t)in->y);
    if (dx * dx + dy * dy > 1.0f) in->yaw_rad = atan2f(-dy, dx);
  } else if (in->kind == RVN_VFX_BEAM) {
    in->state_idx = vfx_resolve_state(m, params->state_name);
    float dx = (float)((int64_t)in->target_x - (int64_t)in->x);
    float dy = (float)((int64_t)in->target_y - (int64_t)in->y);
    if (dx * dx + dy * dy > 1.0f) in->yaw_rad = atan2f(dx, -dy);
  } else {
    in->state_idx = vfx_resolve_state(m, params->state_name);
  }
  if (in->kind != RVN_VFX_PROJECTILE && !in->loop && in->max_ticks == 0u &&
      vfx_state_frames(m, in->state_idx) <= 1u)
    in->max_ticks = 30u;
  return 0;
}

static int32_t vfx_clamp_i32(int64_t v)
{
  if (v < INT32_MIN) return INT32_MIN;
  if (v > INT32_MAX) return INT32_MAX;
  return (int32_t)v;
}

static int32_t vfx_f32_to_i32(float v)
{
  if (!isfinite(v)) return 0;
  double d = round((double)v);
  if (d <= (double)INT32_MIN) return INT32_MIN;
  if (d >= (double)INT32_MAX) return INT32_MAX;
  return (int32_t)d;
}

int rvn_vfx_move_tag(struct rvn_vfx_system *sys, const char *tag, int32_t x, int32_t y, int32_t z, int relative)
{
  if (!sys || !tag || !*tag) return -1;
  int moved = 0;
  for (uint32_t i = 0; i < VFX_MAX_INSTANCES; ++i) {
    struct vfx_instance *in = &sys->inst[i];
    if (!in->active || in->model_done || !vfx_ieq(in->tag, tag)) continue;
    if (relative) {
      in->x = vfx_clamp_i32((int64_t)in->x + (int64_t)x);
      in->y = vfx_clamp_i32((int64_t)in->y + (int64_t)y);
      in->z = vfx_clamp_i32((int64_t)in->z + (int64_t)z);
      in->fx = (float)in->x;
      in->fy = (float)in->y;
      in->fz = (float)in->z;
    } else {
      in->x = x; in->y = y; in->z = z;
      in->fx = (float)x; in->fy = (float)y; in->fz = (float)z;
    }
    ++moved;
  }
  return moved;
}

void rvn_vfx_stop_tag(struct rvn_vfx_system *sys, const char *tag)
{
  if (!sys || !tag || !*tag) return;
  for (uint32_t i = 0; i < VFX_MAX_INSTANCES; ++i) {
    if (sys->inst[i].active && vfx_ieq(sys->inst[i].tag, tag))
      sys->inst[i].active = 0u;
  }
}

uint32_t rvn_vfx_active_count(const struct rvn_vfx_system *sys)
{
  if (!sys) return 0u;
  uint32_t n = 0u;
  for (uint32_t i = 0; i < VFX_MAX_INSTANCES; ++i) n += sys->inst[i].active ? 1u : 0u;
  return n;
}

int rvn_vfx_pop_sfx(struct rvn_vfx_system *sys, char *out_name, size_t cap)
{
  if (!sys || !out_name || !cap || !sys->sfx_count) return 0;
  vfx_copy(out_name, cap, sys->sfx_queue[sys->sfx_head]);
  sys->sfx_head = (sys->sfx_head + 1u) % VFX_MAX_SFX_QUEUE;
  --sys->sfx_count;
  return 1;
}

struct vfx_mat34 { float a[12]; };

static struct vfx_mat34 vfx_mat34_identity(void)
{
  return (struct vfx_mat34){{1.0f, 0.0f, 0.0f, 0.0f,
                             0.0f, 1.0f, 0.0f, 0.0f,
                             0.0f, 0.0f, 1.0f, 0.0f}};
}

static struct vfx_mat34 vfx_trs_to_mat34(const float t[3], const float r[3], const float s[3])
{
  float cx = cosf(r[0]), sx = sinf(r[0]), cy = cosf(r[1]), sy = sinf(r[1]);
  float cz = cosf(r[2]), sz = sinf(r[2]);
  return (struct vfx_mat34){{
    cz*cy*s[0], (cz*sy*sx-sz*cx)*s[1], (cz*sy*cx+sz*sx)*s[2], t[0],
    sz*cy*s[0], (sz*sy*sx+cz*cx)*s[1], (sz*sy*cx-cz*sx)*s[2], t[1],
    -sy*s[0], cy*sx*s[1], cy*cx*s[2], t[2]
  }};
}

static struct vfx_mat34 vfx_mat34_mul(struct vfx_mat34 a, struct vfx_mat34 b)
{
  struct vfx_mat34 m;
  for (unsigned row = 0u; row < 12u; row += 4u) {
    for (unsigned col = 0u; col < 4u; ++col)
      m.a[row + col] = a.a[row] * b.a[col] + a.a[row + 1u] * b.a[4u + col] +
                       a.a[row + 2u] * b.a[8u + col];
    m.a[row + 3u] += a.a[row + 3u];
  }
  return m;
}

static struct vfx_mat34 vfx_bone_world_mat(const struct rvn_cgsr_i3d_trs *bones,
                                          uint32_t bc, uint32_t oi)
{
  uint32_t chain[128], depth = 0u, at = oi;
  while (at < bc && depth < bc && depth < 128u) {
    const struct rvn_cgsr_i3d_trs *bone = &bones[at];
    for (unsigned k = 0u; k < 3u; ++k) {
      if (!isfinite(bone->t[k]) || !isfinite(bone->r[k]) || !isfinite(bone->s[k]))
        return vfx_mat34_identity();
    }
    chain[depth++] = at;
    if (bone->parent < 0 || bone->parent >= (int64_t)bc) break;
    at = (uint32_t)bone->parent;
    uint32_t k = 0u;
    while (k < depth && chain[k] != at) ++k;
    if (k < depth) break;
  }

  struct vfx_mat34 wm = vfx_mat34_identity();
  while (depth > 0u) {
    const struct rvn_cgsr_i3d_trs *bone = &bones[chain[--depth]];
    wm = vfx_mat34_mul(wm, vfx_trs_to_mat34(bone->t, bone->r, bone->s));
  }
  return wm;
}

static void vfx_build_emitter_basis(const struct rvn_cgsr_i3d_trs *bones,
                                    uint32_t bc, int has_obj, uint32_t obj_idx,
                                    struct vfx_mat34 *out_wm, float out_col[3][3])
{
  *out_wm = has_obj ? vfx_bone_world_mat(bones, bc, obj_idx) : vfx_mat34_identity();
  for (unsigned k = 0u; k < 3u; ++k) {
    float x = out_wm->a[k], y = out_wm->a[4u + k], z = out_wm->a[8u + k];
    float len = sqrtf(x*x + y*y + z*z);
    if (len > 1e-5f && isfinite(len)) {
      out_col[k][0] = x / len;
      out_col[k][1] = y / len;
      out_col[k][2] = z / len;
    } else {
      for (unsigned j = 0u; j < 3u; ++j) out_col[k][j] = (float)(j == k);
    }
  }
}

static int vfx_has_living_particles(const struct vfx_instance *in)
{
  for (uint32_t p = 0; p < VFX_MAX_PARTICLES; ++p) {
    if (in->parts[p].active != 0u) return 1;
  }
  return 0;
}

static void vfx_retire_or_drain(struct vfx_instance *in)
{
  if (vfx_has_living_particles(in)) {
    in->model_done = 1u;
    in->has_light = 0u;
  } else {
    in->active = 0u;
  }
}

static void vfx_step_emitters(struct rvn_vfx_system *sys, struct vfx_instance *in,
                              const struct vfx_model *m, float dt_frames, int emit_new)
{
  if (!m->emitter_count) return;
  float s_z = in->scale_mul * 1.22474487f;
  uint32_t bc = 0u;
  if (emit_new && vfx_reserve_bones(sys, m->obj_count) &&
      rvn_cgsr_i3d_eval_trs(&m->c, in->state_idx, in->anim_frame, in->loop,
                            sys->bones_scratch, m->obj_count, &bc) == RVN_CGSR_OK) {
    float cy = cosf(in->yaw_rad), sy = sinf(in->yaw_rad);
    float s_xy = in->scale_mul * 0.70710678f;
    for (uint32_t ei = 0; ei < m->emitter_count && ei < VFX_MAX_EMITTERS; ++ei) {
      const struct vfx_emitter_def *ed = &m->emitters[ei];
      if (ed->state != in->state_idx || in->anim_frame < (float)ed->start_frame) continue;
      float pps_v[3];
      vfx_eval_ramp(ed->pps, ed->pps_n, in->anim_frame - (float)ed->start_frame, pps_v);
      float rate = pps_v[0] * (dt_frames / 30.0f);
      if (rate > 0.0f) in->emit_accum[ei] += rate;

      uint32_t objs[64];
      uint32_t obj_n = 0u;
      for (uint32_t oi = 0; oi < bc && oi < 64u; ++oi) {
        if (ed->emitter_mask & (UINT64_C(1) << oi)) objs[obj_n++] = oi;
      }
      uint32_t origin_count = obj_n ? obj_n : 1u;
      struct vfx_mat34 origin_wm;
      float origin_col[3][3];
      vfx_build_emitter_basis(sys->bones_scratch, bc, obj_n != 0u,
                              obj_n ? objs[0] : 0u, &origin_wm, origin_col);
      float ox = origin_wm.a[3] * cy - origin_wm.a[7] * sy;
      float oy = origin_wm.a[3] * sy + origin_wm.a[7] * cy;
      float origin[3] = {in->fx + s_xy * (ox + oy), in->fy + s_xy * (oy - ox),
                         in->fz + s_z * origin_wm.a[11]};
      float inherited[3] = {0.0f, 0.0f, 0.0f};
      for (unsigned k = 0; k < 3u; ++k) {
        if (in->prev_emit_valid[ei])
          inherited[k] = ed->relvel * (origin[k] - in->prev_emit_pos[ei][k]) / fmaxf(dt_frames, 1e-3f);
        in->prev_emit_pos[ei][k] = origin[k];
      }
      in->prev_emit_valid[ei] = 1u;
      if (!(in->emit_accum[ei] >= 1.0f)) continue;

      while (in->emit_accum[ei] >= 1.0f) {
        in->emit_accum[ei] -= 1.0f;
        int pool_full = 0;
        for (uint32_t oi_k = 0u; oi_k < origin_count; ++oi_k) {
          uint32_t free_p = VFX_MAX_PARTICLES;
          for (uint32_t p = 0; p < VFX_MAX_PARTICLES; ++p) {
            if (!in->parts[p].active) { free_p = p; break; }
          }
          if (free_p == VFX_MAX_PARTICLES) {
            in->emit_accum[ei] = 0.0f;
            pool_full = 1;
            break;
          }
          struct vfx_mat34 wm;
          float col[3][3];
          vfx_build_emitter_basis(sys->bones_scratch, bc, obj_n != 0u,
                                  obj_n ? objs[oi_k] : 0u, &wm, col);

          float lx = 0.0f, ly = 0.0f, lz = 0.0f;
          if (ed->emitter_circle_r > 0.0f) {
            float ang = vfx_rand01(&in->rng) * 2.0f * VFX_PI;
            float zdir = ed->is_sphere ? 2.0f * vfx_rand01(&in->rng) - 1.0f : 0.0f;
            float rad = (ed->is_sphere ? cbrtf(vfx_rand01(&in->rng)) :
                         sqrtf(vfx_rand01(&in->rng))) * ed->emitter_circle_r;
            lz = rad * zdir;
            rad *= sqrtf(fmaxf(0.0f, 1.0f - zdir * zdir));
            lx = cosf(ang) * rad;
            ly = sinf(ang) * rad;
          }
          float mx = wm.a[0]*lx + wm.a[1]*ly + wm.a[2]*lz + wm.a[3];
          float my = wm.a[4]*lx + wm.a[5]*ly + wm.a[6]*lz + wm.a[7];
          float mz = wm.a[8]*lx + wm.a[9]*ly + wm.a[10]*lz + wm.a[11];
          float rx = mx * cy - my * sy, ry = mx * sy + my * cy;
          float wx_off = s_xy * (rx + ry), wy_off = s_xy * (ry - rx), wz_off = s_z * mz;

          float az = (vfx_rand01(&in->rng) - 0.5f) * ed->azimuth_deg * (VFX_PI / 180.0f);
          float sp = (vfx_rand01(&in->rng) - 0.5f) * ed->spread_deg * (VFX_PI / 180.0f);
          float spd = ed->vel_min + vfx_rand01(&in->rng) * (ed->vel_max - ed->vel_min);
          float lvx = cosf(az) * sinf(sp) * spd;
          float lvy = sinf(az) * sinf(sp) * spd;
          float lvz = cosf(sp) * spd;
          float mvx = col[0][0]*lvx + col[1][0]*lvy + col[2][0]*lvz;
          float mvy = col[0][1]*lvx + col[1][1]*lvy + col[2][1]*lvz;
          float mvz = col[0][2]*lvx + col[1][2]*lvy + col[2][2]*lvz;
          float rvx = mvx * cy - mvy * sy, rvy = mvx * sy + mvy * cy;
          float wvx = s_xy * (rvx + rvy), wvy = s_xy * (rvy - rvx), wvz = s_z * mvz;
          wvx += inherited[0]; wvy += inherited[1]; wvz += inherited[2];

          float life = ed->life_min + vfx_rand01(&in->rng) * (ed->life_max - ed->life_min);
          if (life < 2.0f) life = 2.0f;
          float jit = ed->scl_jit_min + vfx_rand01(&in->rng) * (ed->scl_jit_max - ed->scl_jit_min);
          in->parts[free_p] = (struct vfx_particle){
            .active = 1u, .emitter_idx = (uint8_t)ei,
            .x = in->fx + (isfinite(wx_off) ? wx_off : 0.0f),
            .y = in->fy + (isfinite(wy_off) ? wy_off : 0.0f),
            .z = in->fz + (isfinite(wz_off) ? wz_off : 0.0f),
            .base_z = in->fz,
            .vx = isfinite(wvx) ? wvx : 0.0f,
            .vy = isfinite(wvy) ? wvy : 0.0f,
            .vz = isfinite(wvz) ? wvz : 0.0f,
            .age = 0.0f, .life = life, .scale_jit = jit,
            .rvel = (ed->local_rot[2] + (ed->rlocal_rot[2] != 0.0f ?
                     (2.0f * vfx_rand01(&in->rng) - 1.0f) * ed->rlocal_rot[2] : 0.0f)) *
                    (VFX_PI / (180.0f * 30.0f)),
            .orbit_vel = (ed->rglobal_rot[2] != 0.0f ?
                         (2.0f * vfx_rand01(&in->rng) - 1.0f) * ed->rglobal_rot[2] : 0.0f) *
                         (VFX_PI / (180.0f * 30.0f))
          };
        }
        if (pool_full) break;
      }
    }
  }

  for (uint32_t p = 0; p < VFX_MAX_PARTICLES; ++p) {
    struct vfx_particle *pt = &in->parts[p];
    if (!pt->active) continue;
    const struct vfx_emitter_def *ed = &m->emitters[pt->emitter_idx];
    pt->age += dt_frames;
    pt->rot += pt->rvel * dt_frames;
    if (pt->age >= pt->life) { pt->active = 0u; continue; }
    pt->vz -= ed->gravity * s_z * dt_frames;
    if (ed->friction >= 1.0f) {
      if (dt_frames > 0.0f) { pt->vx = 0.0f; pt->vy = 0.0f; pt->vz = 0.0f; }
    } else if (ed->friction > 0.0f) {
      float damp = powf(1.0f - ed->friction, dt_frames);
      pt->vx *= damp; pt->vy *= damp; pt->vz *= damp;
    }
    pt->x += pt->vx * dt_frames;
    pt->y += pt->vy * dt_frames;
    pt->z += pt->vz * dt_frames;
    if (pt->orbit_vel != 0.0f && in->prev_emit_valid[pt->emitter_idx]) {
      const float *origin = in->prev_emit_pos[pt->emitter_idx];
      float x = pt->x - origin[0], y = pt->y - origin[1];
      float angle = pt->orbit_vel * dt_frames;
      pt->x = origin[0] + x * cosf(angle) - y * sinf(angle);
      pt->y = origin[1] + x * sinf(angle) + y * cosf(angle);
    }
    if (!isfinite(pt->x) || !isfinite(pt->y) || !isfinite(pt->z)) {
      pt->active = 0u;
      continue;
    }
    if (pt->z < pt->base_z && ed->bounce < 0.0f) {
      pt->z = pt->base_z;
      pt->vz = fabsf(pt->vz) * fminf(0.95f, fabsf(ed->bounce) / 100.0f);
    }
  }
}

static void vfx_emit_play_cues(struct rvn_vfx_system *sys, const struct vfx_model *m,
                               uint32_t state_idx, int first_step, float start_frame,
                               float step, int loops, uint32_t nframes)
{
  const float period = (float)nframes;
  const float end = start_frame + step;
  for (uint32_t pi = 0; pi < m->play_count; ++pi) {
    const struct vfx_play_cue *cue = &m->plays[pi];
    if (cue->state != state_idx) continue;
    const float cue_f = (float)cue->frame;
    int play;
    if (!loops) {
      const float cue_lo = first_step ? -1.0f : start_frame;
      const float cue_hi = nframes > 1u ? fminf((float)(nframes - 1u), end) : end;
      play = cue_lo < cue_f && cue_f <= cue_hi;
    } else if (step >= period) {
      play = 0.0f <= cue_f && cue_f < period;
    } else {
      const int after_start = first_step ? start_frame <= cue_f : start_frame < cue_f;
      if (end < period) {
        play = after_start && cue_f <= end;
      } else {
        const float rem = end - period;
        play = (after_start && cue_f < period) || (0.0f <= cue_f && cue_f <= rem);
      }
    }
    if (play) vfx_push_sfx(sys, cue->sound);
  }
}

void rvn_vfx_step(struct rvn_vfx_system *sys, float dt_frames)
{
  if (!sys || !isfinite(dt_frames) || dt_frames < 0.0f) return;
  if (dt_frames > 1000.0f) dt_frames = 1000.0f;
  for (uint32_t i = 0; i < VFX_MAX_INSTANCES; ++i) {
    struct vfx_instance *in = &sys->inst[i];
    if (!in->active) continue;
    const struct vfx_model *m = &sys->models[in->model_idx];
    in->elapsed_frames = isfinite(in->elapsed_frames + dt_frames) ? fminf(1e9f, in->elapsed_frames + dt_frames) : 1e9f;
    if (in->model_done) {
      vfx_step_emitters(sys, in, m, dt_frames, 0);
      if (!vfx_has_living_particles(in)) in->active = 0u;
      continue;
    }

    float step = dt_frames * in->frame_rate;
    if (!isfinite(step) || step < 0.0f) step = 0.0f;
    const int expiring_now = in->max_ticks > 0u && in->elapsed_frames >= (float)in->max_ticks;
    const uint32_t nframes = vfx_state_frames(m, in->state_idx);
    const int loops_now = !expiring_now && nframes > 1u &&
        ((in->kind == RVN_VFX_PROJECTILE && in->phase == 1u) ||
         (in->kind != RVN_VFX_PROJECTILE && in->loop));
    const int first_step = in->prev_frame < 0.0f;
    vfx_emit_play_cues(sys, m, in->state_idx, first_step, in->anim_frame, step, loops_now, nframes);
    in->prev_frame = in->anim_frame;

    if (expiring_now) {
      vfx_retire_or_drain(in);
      if (in->active) {
        vfx_step_emitters(sys, in, m, dt_frames, 0);
        if (!vfx_has_living_particles(in)) in->active = 0u;
      }
      continue;
    }

    if (in->kind == RVN_VFX_PROJECTILE) {
      if (in->phase == 0u) {
        in->anim_frame += step;
        if (!isfinite(in->anim_frame) || in->anim_frame < 0.0f) in->anim_frame = 0.0f;
        if (in->anim_frame >= (float)(nframes - 1u)) {
          uint32_t fst = 0;
          in->state_idx = rvn_cgsr_find_state(&m->c, "fly", &fst) ? fst : in->state_idx;
          in->anim_frame = 0.0f;
          in->prev_frame = -1.0f;
          in->phase = 1u;
        }
      } else if (in->phase == 1u) {
        in->anim_frame = nframes > 1u ? fmodf(in->anim_frame + step, (float)nframes) : 0.0f;
        if (!isfinite(in->anim_frame) || in->anim_frame < 0.0f) in->anim_frame = 0.0f;
        float dx = (float)in->target_x - in->fx;
        float dy = (float)in->target_y - in->fy;
        float dz = (float)in->target_z - in->fz;
        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        float travel = in->speed_per_frame * dt_frames;
        if (dist <= travel || dist < 1.0f) {
          in->fx = (float)in->target_x; in->fy = (float)in->target_y; in->fz = (float)in->target_z;
          in->x = in->target_x; in->y = in->target_y; in->z = in->target_z;
          uint32_t est = 0;
          if (rvn_cgsr_find_state(&m->c, "explode", &est)) {
            in->state_idx = est; in->anim_frame = 0.0f; in->prev_frame = -1.0f; in->phase = 2u;
            in->explode_ticks = 0.0f;
          } else {
            vfx_retire_or_drain(in);
            if (in->active) {
              vfx_step_emitters(sys, in, m, dt_frames, 0);
              if (!vfx_has_living_particles(in)) in->active = 0u;
            }
            continue;
          }
        } else {
          float s = travel / dist;
          in->fx += dx * s; in->fy += dy * s; in->fz += dz * s;
          in->x = vfx_f32_to_i32(in->fx);
          in->y = vfx_f32_to_i32(in->fy);
          in->z = vfx_f32_to_i32(in->fz);
        }
      } else {
        if (nframes > 1u)
          in->anim_frame = fminf((float)(nframes - 1u), in->anim_frame + step);
        if (!isfinite(in->anim_frame) || in->anim_frame < 0.0f) in->anim_frame = 0.0f;
        if (nframes <= 1u) in->explode_ticks += dt_frames;
        if ((nframes <= 1u && in->explode_ticks >= 18.0f) ||
            (nframes > 1u && in->prev_frame >= (float)(nframes - 1u))) {
          vfx_retire_or_drain(in);
          if (in->active) {
            vfx_step_emitters(sys, in, m, dt_frames, 0);
            if (!vfx_has_living_particles(in)) in->active = 0u;
          }
          continue;
        }
      }
    } else {
      if (in->loop && nframes > 1u) {
        in->anim_frame = fmodf(in->anim_frame + step, (float)nframes);
      } else if (nframes > 1u) {
        in->anim_frame = fminf((float)(nframes - 1u), in->anim_frame + step);
      }
      if (!isfinite(in->anim_frame) || in->anim_frame < 0.0f) in->anim_frame = 0.0f;
      uint32_t next_st = 0u;
      int advanced = 0;
      if (!in->loop && in->anim_frame >= (float)(nframes - 1u)) {
        static const char *const chains[][3] = {
          {"start", "twist", "shrink"}, {"flare", "start", "spark"},
          {"start", "sparks", "end"}, {"start", "end", NULL}
        };
        for (size_t ci = 0; ci < sizeof chains / sizeof chains[0] && !advanced; ++ci) {
          uint32_t states[3];
          size_t count = chains[ci][2] ? 3u : 2u;
          for (size_t j = 0u; j + 1u < count; ++j) {
            if (rvn_cgsr_find_state(&m->c, chains[ci][j], &states[j]) &&
                rvn_cgsr_find_state(&m->c, chains[ci][j + 1u], &states[j + 1u]) &&
                in->state_idx == states[j] && states[j] != states[j + 1u]) {
              next_st = states[j + 1u]; advanced = 1; break;
            }
          }
        }
      }
      if (advanced) {
        in->state_idx = next_st;
        in->anim_frame = 0.0f;
        in->prev_frame = -1.0f;
      }
      if (!advanced && in->max_ticks == 0u && !in->loop &&
          in->prev_frame >= (float)(nframes - 1u)) {
        vfx_retire_or_drain(in);
        if (in->active) {
          vfx_step_emitters(sys, in, m, dt_frames, 0);
          if (!vfx_has_living_particles(in)) in->active = 0u;
        }
        continue;
      }
    }
    vfx_step_emitters(sys, in, m, dt_frames, 1);
  }
}

static void vfx_project_xy(uint32_t vw, uint32_t vh, const struct rvn_world_view *view,
                           int32_t x, int32_t y, int32_t z, int64_t *sx, int64_t *sy)
{
  if (!view) { *sx = (int64_t)(vw / 2u); *sy = (int64_t)(vh / 2u); return; }
  int64_t dx = (int64_t)x - view->cam_x;
  int64_t dy = (int64_t)y - view->cam_y;
  int64_t dz = (int64_t)z - view->cam_z;
  int shift = view->zoom_shift >= 0 && view->zoom_shift <= 8 ? view->zoom_shift : 0;
  int64_t half_xy = (dx + dy - (((dx + dy) < 0 && ((dx + dy) & 1)) ? 1 : 0)) / 2;
  *sx = (int64_t)(vw / 2u) + ((dx - dy) >> shift);
  *sy = (int64_t)(vh / 2u) + ((half_xy - dz) >> shift);
}

static float vfx_particle_radius(const struct vfx_instance *in,
                                 const struct vfx_emitter_def *ed,
                                 const struct vfx_particle *pt)
{
  float pct = fminf(100.0f, fmaxf(0.0f, (pt->age / pt->life) * 100.0f));
  float scl_v[3];
  vfx_eval_ramp(ed->scale, ed->scale_n, pct, scl_v);
  float r = (ed->part_base_px * (scl_v[0] + pt->scale_jit) * in->scale_mul) * 0.5f;
  return isfinite(r) ? fminf(256.0f, fmaxf(1.5f, r)) : 1.5f;
}

static int vfx_blend_is_alpha(enum rvn_i3d_blend_mode b)
{
  return b == RVN_I3D_BLEND_ALPHA || b == RVN_I3D_BLEND_LITALPHA ||
         b == RVN_I3D_BLEND_LITALPHAZ;
}

static void vfx_particle_texel_bounds(float uv_min, float uv_max, uint32_t size,
                                      uint32_t *min_texel, uint32_t *max_texel)
{
  float last = (float)(size - 1u);
  float lo = fmaxf(0.0f, uv_min * (float)size - 0.5f);
  float hi = fminf(last, uv_max * (float)size - 0.5f);
  float first_center = ceilf(lo), last_center = floorf(hi);
  if (first_center > last_center) {
    /* A sub-rect with no texel center uses the texel nearest its midpoint. */
    float center = floorf((lo + hi) * 0.5f + 0.5f);
    first_center = last_center = fminf(last, fmaxf(0.0f, center));
  }
  *min_texel = (uint32_t)first_center;
  *max_texel = (uint32_t)last_center;
}

static void vfx_splat_particles(const struct vfx_instance *in, const struct vfx_model *m,
                                enum rvn_i3d_blend_mode model_blend, int want_alpha,
                                int32_t wx, int32_t wy, int32_t wz,
                                uint8_t *rgba, float *depth, int32_t w, int32_t h,
                                int32_t regx, int32_t regy)
{
  for (uint32_t p = 0; p < VFX_MAX_PARTICLES; ++p) {
    const struct vfx_particle *pt = &in->parts[p];
    if (!pt->active) continue;
    const struct vfx_emitter_def *ed = &m->emitters[pt->emitter_idx];
    if (vfx_blend_is_alpha(ed->has_part_blend ? ed->part_blend : model_blend) != want_alpha)
      continue;
    float pct = fminf(100.0f, fmaxf(0.0f, (pt->age / pt->life) * 100.0f));
    float col_v[3], alp_v[3];
    vfx_eval_ramp(ed->color, ed->color_n, pct, col_v);
    vfx_eval_ramp(ed->alpha, ed->alpha_n, pct, alp_v);
    float rad = vfx_particle_radius(in, ed, pt);

    const uint8_t *tr = (ed->part_tex_idx >= 0 && (uint32_t)ed->part_tex_idx < m->tex.count)
        ? m->tex.rgba[ed->part_tex_idx] : NULL;
    uint32_t tw = tr ? m->tex.w[ed->part_tex_idx] : 0u;
    uint32_t th = tr ? m->tex.h[ed->part_tex_idx] : 0u;
    if (tw == 0u || th == 0u) tr = NULL;
    const int colorkey_alpha = tr && want_alpha && m->tex.has_alpha &&
                               !m->tex.has_alpha[ed->part_tex_idx];
    uint32_t min_tx = 0u, max_tx = 0u, min_ty = 0u, max_ty = 0u;
    if (tr) {
      float u_min = fminf(ed->part_u0, ed->part_u1);
      float u_max = fmaxf(ed->part_u0, ed->part_u1);
      float v_min = fminf(ed->part_v0, ed->part_v1);
      float v_max = fmaxf(ed->part_v0, ed->part_v1);
      vfx_particle_texel_bounds(u_min, u_max, tw, &min_tx, &max_tx);
      vfx_particle_texel_bounds(v_min, v_max, th, &min_ty, &max_ty);
    }

    for (uint32_t trail = 0u; trail <= ed->num_trails; ++trail) {
    float step = (float)trail * 0.65f;
    float rdx = pt->x - pt->vx * step - (float)wx;
    float rdy = pt->y - pt->vy * step - (float)wy;
    float rdz = pt->z - pt->vz * step - (float)wz;
    float cx = (float)regx + (rdx - rdy);
    float cy = (float)regy + (0.5f * (rdx + rdy) - rdz);
    float pz = -0.8660254f * (rdx + rdy) - 0.5773503f * rdz;
    if (!isfinite(cx) || !isfinite(cy) || !isfinite(pz)) continue;
    float fx0 = floorf(cx - rad), fx1 = ceilf(cx + rad);
    float fy0 = floorf(cy - rad), fy1 = ceilf(cy + rad);
    if (fx1 < 0.0f || fy1 < 0.0f || fx0 > (float)(w - 1) || fy0 > (float)(h - 1)) continue;
    int32_t x0 = fx0 < 0.0f ? 0 : (int32_t)fx0;
    int32_t y0 = fy0 < 0.0f ? 0 : (int32_t)fy0;
    int32_t x1 = fx1 > (float)(w - 1) ? w - 1 : (int32_t)fx1;
    int32_t y1 = fy1 > (float)(h - 1) ? h - 1 : (int32_t)fy1;
    if (x0 > x1 || y0 > y1) continue;

    float a_mul = fminf(1.0f, fmaxf(0.0f, alp_v[0])) * (1.0f - 0.28f * (float)trail);

    for (int32_t py = y0; py <= y1; ++py) {
      float v = ((float)py - (cy - rad)) / (2.0f * rad);
      for (int32_t px = x0; px <= x1; ++px) {
        float u = ((float)px - (cx - rad)) / (2.0f * rad);
        float sample_v = v;
        if (pt->rot != 0.0f) {
          float du = u - 0.5f, dv = v - 0.5f;
          u = 0.5f + du * cosf(pt->rot) - dv * sinf(pt->rot);
          sample_v = 0.5f + du * sinf(pt->rot) + dv * cosf(pt->rot);
          if (u < 0.0f || u > 1.0f || sample_v < 0.0f || sample_v > 1.0f) continue;
        }
        float sample_rgb[3] = {1.0f, 1.0f, 1.0f}, sa = a_mul;
        if (tr) {
          float tu = ed->part_u0 + u * (ed->part_u1 - ed->part_u0);
          float tv = ed->part_v0 + sample_v * (ed->part_v1 - ed->part_v0);
          float fx = tu * (float)tw - 0.5f;
          float fy = tv * (float)th - 0.5f;
          fx = fminf((float)max_tx, fmaxf((float)min_tx, fx));
          fy = fminf((float)max_ty, fmaxf((float)min_ty, fy));
          uint32_t tx0 = (uint32_t)fx, ty0 = (uint32_t)fy;
          uint32_t tx1 = tx0 < max_tx ? tx0 + 1u : max_tx;
          uint32_t ty1 = ty0 < max_ty ? ty0 + 1u : max_ty;
          float frac_x = fx - (float)tx0, frac_y = fy - (float)ty0;
          float w00 = (1.0f - frac_x) * (1.0f - frac_y);
          float w10 = frac_x * (1.0f - frac_y);
          float w01 = (1.0f - frac_x) * frac_y;
          float w11 = frac_x * frac_y;
          const uint8_t *texels[4] = {
            tr + ((size_t)ty0 * tw + tx0) * 4u,
            tr + ((size_t)ty0 * tw + tx1) * 4u,
            tr + ((size_t)ty1 * tw + tx0) * 4u,
            tr + ((size_t)ty1 * tw + tx1) * 4u
          };
          const float weights[4] = {w00, w10, w01, w11};
          float premul[3] = {0.0f, 0.0f, 0.0f}, a_out = 0.0f;
          for (unsigned i = 0; i < 4u; ++i) {
            const uint8_t *sp = texels[i];
            if (colorkey_alpha && sp[0] == 0u && sp[1] == 0u && sp[2] == 0u) continue;
            float wa = weights[i] * ((float)sp[3] / 255.0f);
            a_out += wa;
            for (unsigned k = 0; k < 3u; ++k) premul[k] += wa * (float)sp[k];
          }
          if (a_out <= 0.004f) continue;
          float inv_alpha = 1.0f / (a_out * 255.0f);
          for (unsigned k = 0; k < 3u; ++k) sample_rgb[k] = premul[k] * inv_alpha;
          sa = a_mul * a_out;
        } else {
          float dx = u * 2.0f - 1.0f, dy = sample_v * 2.0f - 1.0f;
          float d = 1.0f - (dx * dx + dy * dy);
          if (d <= 0.0f) continue;
          sa *= d * d;
        }
        if (sa <= 0.004f) continue;
        size_t at = (size_t)py * (size_t)w + (size_t)px;
        uint8_t *dst = rgba + at * 4u;
        float sr[3];
        for (unsigned k = 0; k < 3u; ++k)
          sr[k] = fminf(255.0f, fmaxf(0.0f, sample_rgb[k] * col_v[k]));
        if (want_alpha) {
          float da = (float)dst[3] / 255.0f;
          float oa = fminf(1.0f, sa + da * (1.0f - sa));
          if (oa <= 0.001f) continue;
          for (unsigned k = 0; k < 3u; ++k)
            dst[k] = (uint8_t)fminf(255.0f, (sr[k] * sa + (float)dst[k] * da * (1.0f - sa)) / oa + 0.5f);
          dst[3] = (uint8_t)fminf(255.0f, fmaxf(1.0f, oa * 255.0f + 0.5f));
        } else {
          unsigned add_max = 0u;
          for (unsigned k = 0; k < 3u; ++k) {
            unsigned add = (unsigned)(sr[k] * sa * 0.95f + 0.5f);
            if (add > add_max) add_max = add;
            unsigned sum = (unsigned)dst[k] + add;
            dst[k] = (uint8_t)(sum > 255u ? 255u : sum);
          }
          if (add_max == 0u) continue;
          dst[3] = 255u;
        }
        if (pz < depth[at]) depth[at] = pz;
      }
    }
    }
  }
}

static int vfx_clip_and_cap_bounds(const struct rvn_world_view *view, uint32_t vw, uint32_t vh,
                                   int32_t wx, int32_t wy, int32_t wz,
                                   int32_t *min_x_out, int32_t *min_y_out,
                                   int32_t *max_x_out, int32_t *max_y_out)
{
  if (*min_x_out > *max_x_out || *min_y_out > *max_y_out) return 0;
  int64_t min_x = (int64_t)*min_x_out - 8, min_y = (int64_t)*min_y_out - 8;
  int64_t max_x = (int64_t)*max_x_out + 8, max_y = (int64_t)*max_y_out + 8;

  if (view && vw > 0u && vh > 0u) {
    int64_t sx = 0, sy = 0;
    vfx_project_xy(vw, vh, view, wx, wy, wz, &sx, &sy);
    int shift = (view->zoom_shift >= 0 && view->zoom_shift <= 8) ? view->zoom_shift : 0;
    int64_t zscale = INT64_C(1) << shift;
    int64_t lo_x64 = (-sx - 16) * zscale;
    int64_t hi_x64 = ((int64_t)vw - sx + 16) * zscale;
    int64_t lo_y64 = (-sy - 16) * zscale;
    int64_t hi_y64 = ((int64_t)vh - sy + 16) * zscale;
    if (lo_x64 < -4096) lo_x64 = -4096;
    if (hi_x64 > 4096) hi_x64 = 4096;
    if (lo_y64 < -4096) lo_y64 = -4096;
    if (hi_y64 > 4096) hi_y64 = 4096;
    if (lo_x64 >= hi_x64 || lo_y64 >= hi_y64) return 0;
    if (min_x < lo_x64) min_x = lo_x64;
    if (max_x > hi_x64) max_x = hi_x64;
    if (min_y < lo_y64) min_y = lo_y64;
    if (max_y > hi_y64) max_y = hi_y64;
  } else {
    if (min_x < -384) min_x = -384;
    if (max_x > 384) max_x = 384;
    if (min_y < -288) min_y = -288;
    if (max_y > 288) max_y = 288;
  }
  if (max_x <= min_x || max_y <= min_y) return 0;

  const int32_t cap_w = 2048, cap_h = 1280;
  if (max_x - min_x + 1 > cap_w) {
    int32_t mid_x = (min_x + max_x) / 2;
    min_x = mid_x - cap_w / 2;
    max_x = min_x + cap_w - 1;
  }
  if (max_y - min_y + 1 > cap_h) {
    int32_t mid_y = (min_y + max_y) / 2;
    min_y = mid_y - cap_h / 2;
    max_y = min_y + cap_h - 1;
  }
  *min_x_out = (int32_t)min_x;
  *min_y_out = (int32_t)min_y;
  *max_x_out = (int32_t)max_x;
  *max_y_out = (int32_t)max_y;
  return 1;
}

static void vfx_emit_particle_layer(const struct vfx_instance *in, const struct vfx_model *m,
                                    enum rvn_i3d_blend_mode model_blend, int want_alpha,
                                    int32_t wx, int32_t wy, int32_t wz,
                                    uint8_t **buf_rgba, float **buf_depth, size_t *buf_cap,
                                    const struct rvn_world_view *view, uint32_t vw, uint32_t vh,
                                    struct rvn_world_sprite *sprites, uint32_t *sprite_count,
                                    uint32_t max_sprites)
{
  if (*sprite_count >= max_sprites) return;
  int32_t min_x = INT32_MAX, min_y = INT32_MAX, max_x = INT32_MIN, max_y = INT32_MIN;
  int need_ztest = 0;
  for (uint32_t p = 0; p < VFX_MAX_PARTICLES; ++p) {
    const struct vfx_particle *pt = &in->parts[p];
    if (!pt->active) continue;
    const struct vfx_emitter_def *ed = &m->emitters[pt->emitter_idx];
    enum rvn_i3d_blend_mode eff = ed->has_part_blend ? ed->part_blend : model_blend;
    if (vfx_blend_is_alpha(eff) != want_alpha) continue;
    if (eff == RVN_I3D_BLEND_LITADDZ || eff == RVN_I3D_BLEND_LITALPHAZ) need_ztest = 1;
    for (uint32_t trail = 0u; trail <= ed->num_trails; ++trail) {
    float step = (float)trail * 0.65f;
    float rdx = pt->x - pt->vx * step - (float)wx;
    float rdy = pt->y - pt->vy * step - (float)wy;
    float rdz = pt->z - pt->vz * step - (float)wz;
    if (!isfinite(rdx) || !isfinite(rdy) || !isfinite(rdz)) continue;
    float px = fminf(4096.0f, fmaxf(-4096.0f, rdx - rdy));
    float py = fminf(4096.0f, fmaxf(-4096.0f, 0.5f * (rdx + rdy) - rdz));
    int32_t x = (int32_t)roundf(px);
    int32_t y = (int32_t)roundf(py);
    int32_t pad = (int32_t)ceilf(vfx_particle_radius(in, ed, pt)) + 2;
    if (x - pad < min_x) min_x = x - pad;
    if (x + pad > max_x) max_x = x + pad;
    if (y - pad < min_y) min_y = y - pad;
    if (y + pad > max_y) max_y = y + pad;
    }
  }
  if (min_x > max_x || min_y > max_y) return;
  if (!vfx_clip_and_cap_bounds(view, vw, vh, wx, wy, wz, &min_x, &min_y, &max_x, &max_y))
    return;
  int32_t w = max_x - min_x + 1, h = max_y - min_y + 1;
  int32_t regx = -min_x, regy = -min_y;
  size_t need = (size_t)w * (size_t)h;
  if (need > *buf_cap) {
    uint8_t *nr = realloc(*buf_rgba, need * 4u);
    if (!nr) return;
    *buf_rgba = nr;
    float *nd = realloc(*buf_depth, need * sizeof(float));
    if (!nd) return;
    *buf_depth = nd;
    *buf_cap = need;
  }

  memset(*buf_rgba, 0, need * 4u);
  for (size_t k = 0u; k < need; ++k) (*buf_depth)[k] = 1e30f;
  vfx_splat_particles(in, m, model_blend, want_alpha, wx, wy, wz,
                      *buf_rgba, *buf_depth, w, h, regx, regy);

  uint8_t sflags = want_alpha ? RVN_SPRITE_FLAG_ALPHA : RVN_SPRITE_FLAG_ADDITIVE;
  if (in->force_no_ztest || !need_ztest) sflags |= RVN_SPRITE_FLAG_NO_ZTEST;

  sprites[(*sprite_count)++] = (struct rvn_world_sprite){
    .x = wx, .y = wy, .z = wz,
    .w = (uint32_t)w, .h = (uint32_t)h,
    .regx = regx, .regy = regy,
    .rgba = *buf_rgba,
    .flags = sflags,
    .actor_depth = *buf_depth
  };
}

static void vfx_emit_pass(struct rvn_vfx_system *sys, const struct vfx_instance *in,
                          const struct vfx_model *m, uint32_t st, float frame,
                          int32_t wx, int32_t wy, int32_t wz, float yaw, float scl,
                          uint8_t **buf_rgba, float **buf_depth, size_t *buf_cap,
                          const struct rvn_world_view *view, uint32_t vw, uint32_t vh,
                          struct rvn_world_sprite *sprites, uint32_t *sprite_count, uint32_t max_sprites)
{
  if (*sprite_count >= max_sprites) return;
  if (!isfinite(frame) || frame < 0.0f) frame = 0.0f;
  uint32_t blend_frame = frame >= (float)(UINT32_MAX - 1024u) ? (UINT32_MAX - 1024u) : (uint32_t)frame;
  enum rvn_i3d_blend_mode blend = vfx_blend_at(m, st, blend_frame);
  int32_t min_x = INT32_MAX, min_y = INT32_MAX, max_x = INT32_MIN, max_y = INT32_MIN;
  uint32_t bc = 0u;
  if (!vfx_reserve_bones(sys, m->obj_count)) return;
  if (rvn_cgsr_i3d_eval_trs(&m->c, st, frame, in->loop, sys->bones_scratch, m->obj_count, &bc) != RVN_CGSR_OK)
    return;

  memset(sys->scroll_scratch, 0, (size_t)m->obj_count * 2u * sizeof(float));
  memset(sys->uv_rect_scratch, 0, (size_t)m->obj_count * 4u * sizeof(float));
  for (uint32_t i = 0; i < (uint32_t)m->obj_count * 4u; ++i) sys->fade_scratch[i] = 1.0f;
  for (uint32_t si = 0; si < m->scroll_count; ++si) {
    const struct vfx_scroll_rule *sr = &m->scrolls[si];
    if (sr->state != st || frame < (float)sr->start_frame) continue;
    float elapsed = frame - (float)sr->start_frame;
    for (uint32_t oi = 0; oi < m->obj_count && oi < 64u; ++oi) {
      if (!sr->obj_mask || (sr->obj_mask & (UINT64_C(1) << oi))) {
        sys->scroll_scratch[oi * 2u + 0u] += sr->du * elapsed;
        sys->scroll_scratch[oi * 2u + 1u] += sr->dv * elapsed;
      }
    }
  }
  for (uint32_t fi = 0; fi < m->fade_count; ++fi) {
    const struct vfx_fade_rule *fr = &m->fades[fi];
    if (fr->state != st) continue;
    float c_val[3];
    vfx_eval_ramp(fr->pts, fr->n, frame, c_val);
    for (uint32_t oi = 0; oi < m->obj_count && oi < 64u; ++oi) {
      if (!fr->obj_mask || (fr->obj_mask & (UINT64_C(1) << oi))) {
        for (unsigned k = 0; k < 3u; ++k)
          sys->fade_scratch[oi * 4u + k] *= fminf(2.0f, fmaxf(0.0f, c_val[k] / fr->norm_div));
      }
    }
  }

  uint64_t extra_hidden = 0u;

  if (m->emitter_count == 0u) {
    const char *key = m->key;
    float t = in->elapsed_frames;
    int fireball = strstr(key, "fireball.i3d") != NULL;
    int ice = strstr(key, "icebolt.i3d") != NULL;
    int flash = strstr(key, "fireflash.i3d") != NULL;
    int wind = strstr(key, "firewind.i3d") != NULL;
    int cone = strstr(key, "firecone.i3d") != NULL;
    int cat = strstr(key, "cataclysm.i3d") != NULL;
    int heal = strstr(key, "heal.i3d") || strstr(key, "createfood.i3d") || strstr(key, "cure.i3d");
    int streamer = strstr(key, "streamer.i3d") != NULL;
    int drain = strstr(key, "manadrain.i3d") != NULL;
    int shell = strstr(key, "invisible.i3d") || strstr(key, "mshield.i3d");
    int rocks = strstr(key, "rocks.i3d") != NULL;
    int orbit = rocks || strstr(key, "paralize.i3d") || strstr(key, "shriek.i3d");
    int tornado = strstr(key, "tornado.i3d") != NULL;
    int puke = strstr(key, "puke.i3d") != NULL;
    int aura = strstr(key, "aura.i3d") || strstr(key, "fizzle.i3d") || strstr(key, "burnbabyburn.i3d");
    int sparks = strstr(key, "sparks.i3d") && bc == 4u;
    int blood = strstr(key, "blood.i3d") && bc == 8u;
    int procedural = fireball || ice || flash || wind || cone || cat || heal ||
                     streamer || drain || shell || orbit || tornado || puke || aura || sparks || blood;
    int burst = in->kind == RVN_VFX_PROJECTILE && in->phase == 2u &&
                vfx_state_frames(m, in->state_idx) <= 1u;
    float burst_t = fminf(1.0f, in->explode_ticks / 18.0f);
    float burst_fade = (1.0f - burst_t) * (1.0f - burst_t) * 1.65f;
    if (fireball && bc >= 3u) extra_hidden |= UINT64_C(1) << 2;
    if (cat && bc >= 5u) extra_hidden |= UINT64_C(1) << 2;
    if (procedural && !rocks && !puke && !blood) blend = RVN_I3D_BLEND_ADD;
    for (uint32_t k = 0u; procedural && k < bc; ++k) {
      struct rvn_cgsr_i3d_trs *bone = &sys->bones_scratch[k];
      float scale = 1.0f, red = 1.0f, green = 1.0f, blue = 1.0f;
      if (!blood) {
        bone->t[0] = bone->t[1] = 0.0f;
        bone->t[2] = 16.0f;
      }
      if (fireball) {
        if (k == 0u) {
          uint32_t cell = (uint32_t)fmodf(t * 0.65f, 15.0f);
          sys->uv_rect_scratch[k * 4u] = (float)(cell % 4u) * 0.25f;
          sys->uv_rect_scratch[k * 4u + 1u] = (float)(cell / 4u) * 0.25f;
          sys->uv_rect_scratch[k * 4u + 2u] = sys->uv_rect_scratch[k * 4u + 3u] = 0.25f;
        }
        scale = burst ? 1.0f + 1.85f * burst_t :
                (in->phase == 1u ? 0.78f + 0.14f * sinf(t * 0.8f) : 1.0f);
        red = burst ? burst_fade : 1.35f; green = red * 0.85f; blue = red * 0.65f;
      } else if (ice) {
        bone->r[2] = t * 0.25f;
        scale = burst ? 1.0f + 1.85f * burst_t :
                (in->phase == 1u ? 0.78f + 0.14f * sinf(t * 0.8f) : 1.0f);
        red = 1.15f; green = 1.35f; blue = 1.65f;
        if (burst) { red *= burst_fade / 1.65f; green *= burst_fade / 1.65f; blue *= burst_fade / 1.65f; }
      } else if (flash) {
        float life = in->max_ticks ? (float)in->max_ticks : (float)vfx_state_frames(m, in->state_idx);
        float fade = 1.0f - fminf(1.0f, fmaxf(0.0f, (t - life * 0.5f) / fmaxf(1.0f, life * 0.5f)));
        scale = 0.85f + 0.04f * t; red = 1.8f * fade; green = 1.5f * fade; blue = fade;
      } else if (wind || orbit) {
        float ang = (float)k * 6.2831853f / (float)bc + t * (wind ? 0.26f : 0.22f);
        float radius = wind ? 10.0f + 18.0f * sinf(fminf(1.0f, t / 24.0f) * 1.5707963f) :
                              16.0f + 6.0f * sinf(t * 0.15f + (float)k);
        bone->t[0] = radius * cosf(ang); bone->t[1] = radius * sinf(ang);
        bone->t[2] = wind ? 12.0f + (float)(k % 3u) * 10.0f + t * 0.6f :
                            12.0f + (float)(k % 3u) * 8.0f + sinf(t * 0.3f + (float)k) * 6.0f;
        if (wind) { red = 1.65f; green = 1.45f; blue = 1.25f; }
      } else if (cone) {
        bone->t[0] = bc > 1u ? 20.0f * (float)k / (float)(bc - 1u) : 0.0f;
        scale = 0.9f + 0.03f * t; red = 1.75f; green = 1.45f; blue = 1.15f;
      } else if (cat) {
        bone->t[2] = (k == 1u) ? 0.0f : 16.0f + (float)(k % 3u) * 3.0f;
        scale = (k == 1u) ? (0.72f + 0.025f * t) : (0.85f + 0.015f * t);
        red = 1.75f; green = 1.5f; blue = 1.2f;
      } else if (heal) {
        uint32_t pair = k / 2u;
        float ang = (float)pair * 1.5707963f + t * 0.14f;
        bone->t[0] = cosf(ang) * 8.0f;
        bone->t[1] = sinf(ang) * 8.0f;
        bone->t[2] = -6.0f + (float)pair * 8.0f + fmodf(t * 0.5f, 10.0f);
        bone->r[2] = t * 0.18f + (float)pair * 0.8f;
        scale = 1.0f;
      } else if (streamer) {
        bone->t[0] = sinf(t * 0.22f + (float)k) * 10.0f;
        bone->t[1] = cosf(t * 0.22f + (float)k) * 10.0f; bone->t[2] = 14.0f + (float)k * 4.0f;
      } else if (drain) {
        bone->t[2] = 18.0f; scale = 1.15f + 0.18f * sinf(t * 0.35f + (float)k); bone->r[2] = t * 0.22f;
      } else if (shell) {
        bone->t[2] = 18.0f; bone->r[2] = t * 0.12f; scale = 1.1f + 0.06f * sinf(t * 0.25f);
      } else if (tornado) {
        float ang = t * 0.34f + (float)k * 0.9f, radius = 4.0f + (float)k * 2.5f;
        bone->t[0] = cosf(ang) * radius; bone->t[1] = sinf(ang) * radius;
        bone->t[2] = 4.0f + (float)k * 7.0f; bone->r[2] = t * 0.38f + (float)k * 0.5f;
      } else if (puke) {
        float tk = fmaxf(0.0f, t - (float)k * 2.0f);
        bone->t[0] = tk * 1.5f; bone->t[2] = 22.0f + 2.0f * tk - 0.16f * tk * tk; scale = 1.1f;
      } else if (aura) {
        bone->t[2] = 14.0f + sinf(t * 0.2f + (float)k) * 3.0f;
        bone->r[2] = t * 0.16f + (float)k * 0.7f; scale = 1.15f + 0.12f * sinf(t * 0.25f);
      } else if (sparks) {
        float ang = (float)k * 1.5707963f + (float)(in->rng & 63u) * 0.05f;
        bone->t[0] = cosf(ang) * 2.6f * t; bone->t[1] = sinf(ang) * 2.6f * t;
        bone->t[2] = 16.0f + 2.8f * t - 0.18f * t * t; scale = 1.35f;
      } else if (blood) {
        bone->t[0] -= 24.0f; scale = 1.85f;
      }
      bone->s[0] = bone->s[1] = bone->s[2] = scale;
      sys->fade_scratch[k * 4u] = fminf(2.0f, fmaxf(0.0f, red));
      sys->fade_scratch[k * 4u + 1u] = fminf(2.0f, fmaxf(0.0f, green));
      sys->fade_scratch[k * 4u + 2u] = fminf(2.0f, fmaxf(0.0f, blue));
    }
  }

  uint64_t hidden_mask = m->partsys_template_mask | extra_hidden;
  if (rvn_cgsr_i3d_measure_trs(&m->c, sys->bones_scratch, bc, yaw, scl,
                               hidden_mask, 1, &min_x, &min_y, &max_x, &max_y) != RVN_CGSR_OK)
    return;
  if (!vfx_clip_and_cap_bounds(view, vw, vh, wx, wy, wz, &min_x, &min_y, &max_x, &max_y))
    return;
  int32_t w = max_x - min_x + 1, h = max_y - min_y + 1;
  int32_t regx = -min_x, regy = -min_y;
  size_t need = (size_t)w * (size_t)h;
  if (need > *buf_cap) {
    uint8_t *nr = realloc(*buf_rgba, need * 4u);
    if (!nr) return;
    *buf_rgba = nr;
    float *nd = realloc(*buf_depth, need * sizeof(float));
    if (!nd) return;
    *buf_depth = nd;
    *buf_cap = need;
  }

  if (strstr(m->key, "gvortex.i3d") != NULL) {
    static const float gv_mul[3] = {0.40f, 0.36f, 0.48f};
    for (uint32_t oi = 0u; oi < m->obj_count && oi < sys->attr_obj_cap; ++oi) {
      for (unsigned k = 0u; k < 3u; ++k)
        sys->fade_scratch[oi * 4u + k] *= gv_mul[k];
    }
  }

  struct rvn_i3d_fx_opts fx = {
    .blend = blend,
    .hidden_obj_mask = hidden_mask,
    .obj_scroll_uv = sys->scroll_scratch,
    .obj_fade_rgba = sys->fade_scratch,
    .obj_uv_rect = sys->uv_rect_scratch,
    .billboard_camera = 1
  };
  if (rvn_cgsr_i3d_raster_trs_fx(&m->c, sys->bones_scratch, bc, yaw, scl, 0,
                                 &fx, &m->tex, *buf_rgba, *buf_depth, NULL,
                                 w, h, regx, regy) != RVN_CGSR_OK)
    return;

  uint8_t sflags = 0u;
  if (blend == RVN_I3D_BLEND_ADD || blend == RVN_I3D_BLEND_LITADD ||
      blend == RVN_I3D_BLEND_LITADDZ || blend == RVN_I3D_BLEND_ALPHAADD)
    sflags |= RVN_SPRITE_FLAG_ADDITIVE;
  else if (vfx_blend_is_alpha(blend))
    sflags |= RVN_SPRITE_FLAG_ALPHA;

  if (in->force_no_ztest || (blend != RVN_I3D_BLEND_LITADDZ &&
      blend != RVN_I3D_BLEND_LITALPHAZ && blend != RVN_I3D_BLEND_OPAQUE))
    sflags |= RVN_SPRITE_FLAG_NO_ZTEST;

  sprites[(*sprite_count)++] = (struct rvn_world_sprite){
    .x = wx, .y = wy, .z = wz,
    .w = (uint32_t)w, .h = (uint32_t)h,
    .regx = regx, .regy = regy,
    .rgba = *buf_rgba,
    .flags = sflags,
    .actor_depth = *buf_depth
  };
}

void rvn_vfx_emit_sprites(struct rvn_vfx_system *sys, const struct rvn_world_view *view,
                          uint32_t vw, uint32_t vh, struct rvn_world_sprite *sprites,
                          uint32_t *sprite_count, uint32_t max_sprites,
                          struct rvn_world_light *lights, uint32_t *light_count,
                          uint32_t max_lights)
{
  if (!sys || !sprites || !sprite_count) return;
  for (uint32_t i = 0; i < VFX_MAX_INSTANCES; ++i) {
    struct vfx_instance *in = &sys->inst[i];
    if (!in->active) continue;
    const struct vfx_model *m = &sys->models[in->model_idx];

    if (!in->model_done && in->kind == RVN_VFX_BEAM) {
      int32_t mx = (int32_t)(((int64_t)in->x + (int64_t)in->target_x) / 2);
      int32_t my = (int32_t)(((int64_t)in->y + (int64_t)in->target_y) / 2);
      int32_t mz = (int32_t)(((int64_t)in->z + (int64_t)in->target_z) / 2);
      float bdx = (float)((int64_t)in->target_x - (int64_t)in->x);
      float bdy = (float)((int64_t)in->target_y - (int64_t)in->y);
      float bdz = (float)((int64_t)in->target_z - (int64_t)in->z);
      float bdist = sqrtf(bdx * bdx + bdy * bdy + bdz * bdz);
      float body_scl = in->scale_mul * fmaxf(0.4f, fminf(4.0f, bdist / 96.0f));
      vfx_emit_pass(sys, in, m, in->state_idx, in->anim_frame,
                    in->x, in->y, in->z, in->yaw_rad, body_scl,
                    &in->rgba, &in->depth, &in->buf_cap,
                    view, vw, vh, sprites, sprite_count, max_sprites);
      if (bdist > 140.0f) {
        vfx_emit_pass(sys, in, m, in->state_idx, in->anim_frame + 3.0f,
                      mx, my, mz, in->yaw_rad, body_scl,
                      &in->aux_rgba[2], &in->aux_depth[2], &in->aux_cap[2],
                      view, vw, vh, sprites, sprite_count, max_sprites);
      }
      uint32_t sst = 0u, est = 0u;
      if (rvn_cgsr_find_state(&m->c, "sparks", &sst)) {
        vfx_emit_pass(sys, in, m, sst, in->anim_frame,
                      mx, my, mz, in->yaw_rad, in->scale_mul,
                      &in->aux_rgba[0], &in->aux_depth[0], &in->aux_cap[0],
                      view, vw, vh, sprites, sprite_count, max_sprites);
      }
      if (rvn_cgsr_find_state(&m->c, "end", &est)) {
        vfx_emit_pass(sys, in, m, est, in->anim_frame,
                      in->target_x, in->target_y, in->target_z, in->yaw_rad, in->scale_mul,
                      &in->aux_rgba[1], &in->aux_depth[1], &in->aux_cap[1],
                      view, vw, vh, sprites, sprite_count, max_sprites);
      }
    } else if (!in->model_done) {
      vfx_emit_pass(sys, in, m, in->state_idx, in->anim_frame,
                    in->x, in->y, in->z, in->yaw_rad, in->scale_mul,
                    &in->rgba, &in->depth, &in->buf_cap,
                    view, vw, vh, sprites, sprite_count, max_sprites);
    }

    if (m->emitter_count > 0u) {
      float f = (isfinite(in->anim_frame) && in->anim_frame >= 0.0f) ? in->anim_frame : 0.0f;
      uint32_t blend_frame = f >= (float)(UINT32_MAX - 1024u) ? (UINT32_MAX - 1024u) : (uint32_t)f;
      enum rvn_i3d_blend_mode pbase = vfx_blend_at(m, in->state_idx, blend_frame);
      vfx_emit_particle_layer(in, m, pbase, 1, in->x, in->y, in->z,
                              &in->part_rgba[0], &in->part_depth[0], &in->part_cap[0],
                              view, vw, vh, sprites, sprite_count, max_sprites);
      vfx_emit_particle_layer(in, m, pbase, 0, in->x, in->y, in->z,
                              &in->part_rgba[1], &in->part_depth[1], &in->part_cap[1],
                              view, vw, vh, sprites, sprite_count, max_sprites);
    }

    if (!in->model_done && in->has_light && lights && light_count && *light_count < max_lights &&
        in->light_radius > 0u && in->light_intensity > 0u) {
      float env = 1.0f;
      if (in->max_ticks > 6u) {
        float t = fminf(1.0f, fmaxf(0.0f, in->elapsed_frames / (float)in->max_ticks));
        if (t < 0.25f) env = fmaxf(0.15f, t / 0.25f);
        else if (t > 0.70f) env = fmaxf(0.0f, (1.0f - t) / 0.30f);
      } else if (in->max_ticks == 0u &&
                 (in->loop || (in->kind == RVN_VFX_PROJECTILE && in->phase < 2u))) {
        env = fminf(1.0f, fmaxf(0.25f, in->elapsed_frames / 6.0f));
      } else if (in->max_ticks == 0u) {
        uint32_t dur = vfx_state_frames(m, in->state_idx);
        if (dur > 6u) {
          float t = fminf(1.0f, fmaxf(0.0f, in->anim_frame / (float)(dur - 1u)));
          if (t < 0.25f) env = fmaxf(0.15f, t / 0.25f);
          else if (t > 0.70f) env = fmaxf(0.0f, (1.0f - t) / 0.30f);
        }
      }
      uint32_t inten = (uint32_t)((float)in->light_intensity * env + 0.5f);
      if (inten > 0u) {
        lights[(*light_count)++] = (struct rvn_world_light){
          .x = in->x, .y = in->y, .z = vfx_clamp_i32((int64_t)in->z + 24),
          .radius = in->light_radius,
          .r = in->light_r, .g = in->light_g, .b = in->light_b,
          .intensity = (uint8_t)(inten > 255u ? 255u : inten),
          .mult = in->light_mult ? in->light_mult : 1u
        };
      }
    }
  }
}
