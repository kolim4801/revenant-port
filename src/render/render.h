/* SPDX-License-Identifier: GPL-3.0-or-later */
/* render: Shared scene representation, projection/depth, GLES2 backend, C11 software rasterizer and presentation (MASTER-PLAN §6). */
#ifndef RVN_RENDER_H
#define RVN_RENDER_H

#include <stddef.h>
#include <stdint.h>

/* Component identity — one per src/ module (family convention swat3-port L0-1). */
const char *rvn_render_component(void);

/* --- Scene API (L0-3) — deliberately SDL-free ------------------------------
 * A scene is a plain C description of one frame; composing it into pixels is
 * a pure integer function with no platform, GPU, wall-clock or RNG input, so
 * identical scenes compose bit-identically on every machine (D-010). Game
 * scenes (sprites, actors, lighting) extend this struct with later slices;
 * L0-3 ships the deterministic test-pattern producer the render gate needs. */
#define RVN_SCENE_PATTERN_TEST 0u
#define RVN_SCENE_PATTERN_WORLD 1u
#define RVN_SCENE_MAX_WORLD_MARKERS 65536u
#define RVN_SCENE_MAX_WORLD_SECTORS 4096u
#define RVN_SCENE_MAX_WORLD_SPRITES 16384u
#define RVN_SCENE_MAX_WORLD_LIGHTS 64u
#define RVN_SPRITE_FLAG_ADDITIVE 1u
#define RVN_SPRITE_FLAG_TINT 2u
#define RVN_SPRITE_FLAG_SHADOW 4u
#define RVN_SPRITE_FLAG_FLOOR 8u
#define RVN_SPRITE_FLAG_ACTOR3D 16u
#define RVN_SPRITE_FLAG_ALPHA 32u
#define RVN_SPRITE_FLAG_NO_ZTEST 64u
#define RVN_SCENE_MAX_SPRITE_DIM 8192u
#define RVN_SCENE_MAX_DIM 8192u /* VIM1S memory budgets; larger frames refuse */

struct rvn_world_marker {
  int32_t x, y, z;
  uint8_t class_id;
  uint8_t _pad[3];
};

struct rvn_world_sector_box {
  int32_t sx, sy;
  uint8_t is_opaque;
  uint8_t _pad[3];
};

struct rvn_world_sprite {
  int32_t x, y, z;
  uint32_t w, h;
  int32_t regx, regy;
  const uint8_t *rgba;
  uint8_t tint_r, tint_g, tint_b, flags;
  int32_t regz;
  const uint16_t *zbuf;
  const float *actor_depth;
  const int8_t *actor_normals;
};

struct rvn_world_light {
  int32_t x, y, z;
  uint32_t radius;
  uint8_t r, g, b, intensity;
  uint16_t mult;
  uint8_t flags;
  uint8_t _lpad;
};

struct rvn_world_view {
  int32_t cam_x, cam_y;
  int32_t zoom_shift;
  uint32_t marker_count;
  const struct rvn_world_marker *markers;
  uint32_t sector_count;
  const struct rvn_world_sector_box *sectors;
  uint32_t sprite_count;
  const struct rvn_world_sprite *sprites;
  uint32_t light_count;
  const struct rvn_world_light *lights;
  uint8_t ambient_r, ambient_g, ambient_b, ambient_enable;
  uint8_t fade_r, fade_g, fade_b, fade_alpha;
  int32_t cam_z;
  uint8_t sun_enable, sun_r, sun_g, sun_b;
  float sun_dx, sun_dy, sun_dz;
  /* Half-open world clip; invalid/zero extents select the whole frame. */
  uint16_t clip_x0, clip_y0, clip_x1, clip_y1;
  uint8_t bg_effect_id; /* 0: legacy backdrop, 1: labback */
  uint8_t display_gamma_x100; /* 0: legacy linear, otherwise exponent / 100 */
  uint16_t gain_cap_x100; /* 0: legacy 1.28 cap/rolloff, otherwise cap / 100 */
  uint16_t sun_gain_x100; /* 0: legacy 1.0 gain, otherwise gain / 100 */
  uint8_t diffuse_floor_pct; /* 0: legacy 22%, otherwise floor / 100 */
  uint8_t rim_pct;       /* 0 = off; 1..100 actor Fresnel rim lighting */
  uint8_t ao_pct;        /* 0 = off; 1..100 depth-edge crevice darkening */
  uint8_t bloom_pct;     /* 0 = off; 1..100 quarter-res emissive bloom */
  uint8_t fog_enable;    /* 0 = off; 1 = atmospheric depth fog */
  uint8_t fog_r, fog_g, fog_b, fog_density; /* fog_density: 0..100 */
};

/* Deterministically stable-sorts world sprites back-to-front by (x + y, z)
 * for painter's order, matching rvn_world_view_prepare(). Returns 0 on success
 * or -1 on invalid input or OOM. */
int rvn_world_sprites_prepare(struct rvn_world_sprite *sprites,
                              uint32_t sprite_count);

/* Return 1 when a sprite at (x, y, z) with dimensions w×h and registration
 * origin (regx, regy) overlaps a vw×vh framebuffer for view v, else 0.
 * Matches rvn_scene_compose() projection and clipping exactly. */
int rvn_world_sprite_overlaps_view(const struct rvn_world_view *v,
                                   uint32_t vw, uint32_t vh,
                                   int32_t x, int32_t y, int32_t z,
                                   uint32_t w, uint32_t h,
                                   int32_t regx, int32_t regy);

/* Return 1 when a 3×3 world marker at (x, y, z) overlaps a vw×vh framebuffer
 * for view v, else 0. Matches rvn_scene_compose() marker clipping exactly. */
int rvn_world_marker_overlaps_view(const struct rvn_world_view *v,
                                   uint32_t vw, uint32_t vh,
                                   int32_t x, int32_t y, int32_t z);

/* Sorts/deduplicates sector boxes (last entry wins per (sx, sy)) and
 * stable-sorts markers back-to-front by (x + y, z), preserving input order on
 * equal (x + y, z) ties, so rvn_scene_compose runs allocation-free on
 * subsequent frames. Returns 0, or -1 on invalid
 * arguments or allocation failure (leaving inputs untouched on failure). */
int rvn_world_view_prepare(struct rvn_world_sector_box *sectors,
                           uint32_t *sector_count,
                           struct rvn_world_marker *markers,
                           uint32_t marker_count);

struct rvn_scene {
  uint32_t width;  /* logical render target width, 1..8192 */
  uint32_t height; /* logical render target height, 1..8192 */
  uint32_t pattern; /* RVN_SCENE_PATTERN_*; unknown => compose refuses */
  uint32_t frame;   /* animation input (e.g. test-pattern frame counter) */
  struct rvn_world_view world;
};

/* Validates and zeroes-initializes s for a w×h target. Returns 0, or -1 when
 * w/h are outside 1..RVN_SCENE_MAX_DIM (s left zeroed). */
int rvn_scene_init(struct rvn_scene *s, uint32_t w, uint32_t h, uint32_t pattern);

/* --- Framebuffer (L0-3) ----------------------------------------------------
 * Top-down, row-major, 4 bytes/pixel in memory order R,G,B,A — identical
 * bytes on little- and big-endian hosts, and the exact layout GL_RGBA with
 * GL_UNSIGNED_BYTE expects. */
struct rvn_frame {
  uint32_t w, h;
  uint8_t *px; /* w*h*4 bytes while owned; NULL after free */
};

int rvn_frame_alloc(struct rvn_frame *fb, uint32_t w, uint32_t h);
void rvn_frame_free(struct rvn_frame *fb);
/* FNV-1a/64 over the frame bytes — frame digest for gates and diagnostics.
 * (The L0-5 sim replay digest is a separate core concern.) */
uint64_t rvn_frame_hash(const struct rvn_frame *fb);

/* Cached RGB transfer, alpha unchanged. Call after HUD composition for a
 * common world+HUD display transform; zero and 100 are exact no-ops. */
void rvn_frame_apply_gamma_lut(struct rvn_frame *fb, uint8_t gamma_x100);
/* Compatibility name for existing callers. */
void rvn_frame_apply_display_gamma(struct rvn_frame *fb, uint8_t gamma_x100);

/* Composes scene s into fb. Pure: same scene => same bytes, every call, every
 * machine on success. Returns 0, or -1 on invalid input or allocation failure. */
int rvn_scene_compose(const struct rvn_scene *s, struct rvn_frame *fb);

/* Compose 3D world G-buffer on CPU (Pass 1 opaque + Pass 2 shadows into fb,
 * Pass 4 additive/alpha VFX into internal premultiplied scratch), skipping
 * CPU Pass 3 3D lighting and CPU bloom.
 * Returns 1 if ready for rvn_present_world_gpu(), 0 if scene composed fully
 * on CPU into fb (non-3D fallback), or -1 on error. */
int rvn_scene_compose_gbuf(const struct rvn_scene *s, struct rvn_frame *fb);

/* --- Presentation (L0-3) ---------------------------------------------------
 * Takes composed frames to the platform window. Exactly one accelerated path
 * (GLES2 through SDL2) and one software path (SDL2 software renderer) exist;
 * both show identical pixels because both upload the same composed frame.
 * Selection modes: AUTO tries GLES2 first and falls back to software, then to
 * a no-op presenter, so machines without any GPU still run (ARCHITECTURE.md
 * "Render paths"). An explicitly requested backend never silently downgrades
 * — it fails with an error instead. */
enum rvn_backend {
  RVN_BACKEND_AUTO = 0, /* GLES2 -> software -> null fallback chain */
  RVN_BACKEND_GLES2,    /* required accelerated path (VIM1S: Mali ES2) */
  RVN_BACKEND_SW,       /* required software path (SDL2 software renderer) */
  RVN_BACKEND_NULL,     /* no-op tail of the AUTO chain (windowless runs) */
};

const char *rvn_backend_name(enum rvn_backend b);

/* Forward declaration only — the render public header never includes SDL. */
struct SDL_Window;

struct rvn_present; /* opaque; owns the live backend + its resources */

/* Creates a presenter for win. win may be NULL (windowless headless runs):
 * AUTO then degrades to the null backend, explicit backends fail. vsync != 0
 * requests synchronized swaps where the backend supports it. Returns 0 with
 * *out set; -1 with a bounded message in err when the explicit request cannot
 * be honored. */
int rvn_present_init(struct rvn_present **out, struct SDL_Window *win,
                     enum rvn_backend want, int vsync, char *err,
                     size_t errsz);
/* GLES2 postprocessing. Gamma 0 or 100 and vignette 0 are neutral. */
void rvn_present_set_postfx(struct rvn_present *p, uint8_t gamma_x100,
                            uint8_t vignette_pct);
/* Presents fb aspect-preserving and letterboxed into the window (640×480 is
 * the initial logical presentation, ARCHITECTURE.md). Returns 0; -1 when a
 * previously working backend lost its resources (caller may re-init). */
int rvn_present_frame(struct rvn_present *p, const struct rvn_frame *fb);

/* Returns 1 when presenter has live GLES2 FBO 3D world lighting ready. */
int rvn_present_has_gpu_world(const struct rvn_present *p);

/* Present the G-buffer composed by rvn_scene_compose_gbuf() via GLES2 GPU
 * 3D lighting, rim, crevice AO, depth fog, quarter-res GPU bloom, world fade,
 * optional RGBA8 HUD/UI overlay, vignette, and gamma. Returns 0 or -1. */
int rvn_present_world_gpu(struct rvn_present *p, const struct rvn_scene *s,
                          const struct rvn_frame *fb,
                          const struct rvn_frame *hud_overlay_opt);

void rvn_present_shutdown(struct rvn_present **p);
/* The backend actually active after the AUTO fallback chain resolved. */
enum rvn_backend rvn_present_backend(const struct rvn_present *p);
/* Frames pushed through this presenter so far (all backends count). */
uint64_t rvn_present_frames(const struct rvn_present *p);

#endif /* RVN_RENDER_H */
