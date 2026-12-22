/* SPDX-License-Identifier: GPL-3.0-or-later */
/* L0-3 render gate: the SDL-free scene API composes the test pattern
 * bit-exactly — a double compose into separate buffers must be memcmp-equal
 * at 640x480 and 800x600, and the FNV-1a/64 digests must match the golden
 * constants (pattern regression = gate failure). Structural anchors pin the
 * band layout, the frame-counter block and the API contracts. Plain C11, no
 * framework: CHECK returns nonzero on first failure (NDEBUG-safe). */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/core.h"
#include "render/render.h"

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
      return 1;                                                        \
    }                                                                  \
  } while (0)

static int px_eq(const struct rvn_frame *fb, uint32_t x, uint32_t y,
                 uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
  const uint8_t *p = fb->px + ((size_t)y * fb->w + x) * 4;
  return p[0] == r && p[1] == g && p[2] == b && p[3] == a;
}

/* Golden FNV-1a/64 digests of the frame=0 test pattern (measured; any change
 * to pattern bytes or byte layout fails here and needs a reviewed update). */
static const struct {
  uint32_t w, h;
  uint64_t hash;
} kGolden[] = {
  { 640, 480, UINT64_C(0xa93c0d456639de03) },
  { 800, 600, UINT64_C(0xd66017a9403e5834) },
};

static int zbuf_occlusion_and_lighting_test(void)
{
  static const uint8_t red[] = {220, 20, 60, 255, 220, 20, 60, 255};
  static const uint8_t green[] = {20, 200, 40, 255, 20, 200, 40, 255};
  static const uint16_t red_z[] = {0, 64}, green_z[] = {64, 0};
  struct rvn_world_sprite sprites[] = {
    {.x = 0, .y = 0, .z = 0, .w = 2, .h = 1, .regz = 0,
     .rgba = red, .zbuf = red_z},
    {.x = 0, .y = 0, .z = 0, .w = 2, .h = 1, .regz = 0,
     .rgba = green, .zbuf = green_z}
  };
  struct rvn_scene scene;
  struct rvn_frame frame;
  CHECK(rvn_scene_init(&scene, 32, 32, RVN_SCENE_PATTERN_WORLD) == 0);
  CHECK(rvn_frame_alloc(&frame, scene.width, scene.height) == 0);
  scene.world = (struct rvn_world_view){
    .sprites = sprites, .sprite_count = 2,
    .ambient_enable = 1, .ambient_r = 255, .ambient_g = 255, .ambient_b = 255
  };

  /* Equal anchors preserve input order; each pixel has a different winner. */
  for (unsigned order = 0; order < 2; ++order) {
    CHECK(rvn_scene_compose(&scene, &frame) == 0);
    CHECK(px_eq(&frame, 16, 16, 220, 20, 60, 255));
    CHECK(px_eq(&frame, 17, 16, 20, 200, 40, 255));
    const struct rvn_world_sprite tmp = sprites[0];
    sprites[0] = sprites[1];
    sprites[1] = tmp;
  }

  uint8_t albedo[3u * 3u * 4u];
  const uint16_t flat_z[3u * 3u] = {0};
  for (size_t i = 0; i < 3u * 3u; ++i) {
    albedo[i * 4u] = albedo[i * 4u + 1u] = albedo[i * 4u + 2u] = 160;
    albedo[i * 4u + 3u] = 255;
  }
  const struct rvn_world_sprite tile = {
    .w = 3, .h = 3, .regx = 1, .regy = 1, .regz = 0,
    .rgba = albedo, .zbuf = flat_z
  };
  const struct rvn_world_light warm = {
    .x = 0, .y = 0, .z = 32, .radius = 128,
    .r = 255, .g = 128, .b = 32, .intensity = 255
  };
  scene.world = (struct rvn_world_view){
    .sprites = &tile, .sprite_count = 1,
    .ambient_enable = 1, .ambient_r = 20, .ambient_g = 20, .ambient_b = 30,
    .sun_r = 64, .sun_g = 64, .sun_b = 64,
    .sun_dx = 0.6124f, .sun_dy = 0.6124f, .sun_dz = 0.5f
  };
  CHECK(rvn_scene_compose(&scene, &frame) == 0);
  /* Ambient scales each albedo channel by its RGB intensity / 255. */
  CHECK(px_eq(&frame, 16, 16, 12, 12, 18, 255));
  uint8_t ambient[4], sunlight[4];
  const uint8_t *surface = frame.px + (16u * frame.w + 16u) * 4u;
  memcpy(ambient, surface, sizeof ambient);

  scene.world.sun_enable = 1;
  CHECK(rvn_scene_compose(&scene, &frame) == 0);
  memcpy(sunlight, surface, sizeof sunlight);
  for (unsigned c = 0; c < 3; ++c)
    CHECK(sunlight[c] > ambient[c] + 20);

  /* Zero-init sunlight is exactly unity; calibration increases linear light. */
  scene.world.sun_gain_x100 = 100;
  CHECK(rvn_scene_compose(&scene, &frame) == 0);
  CHECK(memcmp(sunlight, surface, sizeof sunlight) == 0);
  scene.world.sun_gain_x100 = 165;
  CHECK(rvn_scene_compose(&scene, &frame) == 0);
  for (unsigned c = 0; c < 3; ++c)
    CHECK(surface[c] > sunlight[c]);
  scene.world.sun_gain_x100 = 0;

  scene.world.lights = &warm;
  scene.world.light_count = 1;
  CHECK(rvn_scene_compose(&scene, &frame) == 0);
  CHECK(surface[0] > sunlight[0] + 38);
  CHECK(surface[1] > sunlight[1] + 18);
  CHECK(surface[2] > sunlight[2] + 3);
  CHECK(surface[0] > surface[1] + 18);
  CHECK(surface[1] > surface[2] + 14);
  CHECK(surface[3] == 255);
  uint8_t legacy_lit[4];
  memcpy(legacy_lit, surface, sizeof legacy_lit);
  scene.world.gain_cap_x100 = 320;
  CHECK(rvn_scene_compose(&scene, &frame) == 0);
  for (unsigned c = 0; c < 3; ++c)
    CHECK(surface[c] > legacy_lit[c]);
  rvn_frame_free(&frame);
  return 0;
}

static int tiled_light_smoothness_test(void)
{
  enum { SIDE = 64 };
  uint8_t rgba[SIDE * SIDE * 4];
  uint16_t zbuf[SIDE * SIDE];
  for (unsigned y = 0; y < SIDE; y++) {
    for (unsigned x = 0; x < SIDE; x++) {
      const size_t i = (size_t)y * SIDE + x;
      rgba[i * 4u] = rgba[i * 4u + 1u] = rgba[i * 4u + 2u] = 160;
      rgba[i * 4u + 3u] = 255;
      zbuf[i] = (uint16_t)(200u - (3u * y) / 2u);
    }
  }
  const struct rvn_world_sprite surface = {
    .w = SIDE, .h = SIDE, .regx = 32, .regy = 32, .regz = 152,
    .rgba = rgba, .zbuf = zbuf
  };
  const struct rvn_world_light light = {
    .x = 0, .y = 0, .z = 32, .radius = 72,
    .r = 255, .g = 160, .b = 80, .intensity = 255
  };
  struct rvn_scene scene;
  struct rvn_frame frame;
  CHECK(rvn_scene_init(&scene, SIDE, SIDE, RVN_SCENE_PATTERN_WORLD) == 0);
  CHECK(rvn_frame_alloc(&frame, SIDE, SIDE) == 0);
  scene.world = (struct rvn_world_view){
    .sprites = &surface, .sprite_count = 1,
    .lights = &light, .light_count = 1,
    .gain_cap_x100 = 300u, .diffuse_floor_pct = 48u,
    .ambient_enable = 1, .ambient_r = 42, .ambient_g = 42, .ambient_b = 56
  };
  CHECK(rvn_scene_compose(&scene, &frame) == 0);
  const unsigned near = frame.px[((size_t)32 * SIDE + 32u) * 4u];
  const unsigned far = frame.px[((size_t)58 * SIDE + 58u) * 4u];
  CHECK(far > 0u && near < 255u && far < 255u && near > far + 10u);
  for (unsigned axis = 0; axis < 2; axis++) {
    unsigned odd_changes = 0;
    for (unsigned p = 33; p <= 52; p++) {
      const size_t i = axis ? (size_t)p * SIDE + 32u : (size_t)32 * SIDE + p;
      const size_t prev = axis ? i - SIDE : i - 1u;
      const int delta = (int)frame.px[i * 4u] - (int)frame.px[prev * 4u];
      CHECK(delta <= 1 && delta >= -8);
      if ((p & 1u) && delta != 0)
        odd_changes++;
    }
    CHECK(odd_changes >= 2u);
  }
  rvn_frame_free(&frame);
  return 0;
}

static int pass2a_test(void)
{
  static const uint8_t rgba[] = {
    200, 100, 50, 255, 200, 100, 50, 255,
    200, 100, 50, 255, 200, 100, 50, 255,
    200, 100, 50, 255, 200, 100, 50, 255
  };
  static const uint16_t z[] = {0x7f7f, 0xfe00, 0xfeff, 0xffff, 0, 64};
  const struct rvn_world_sprite sprite = {
    .w = 6, .h = 1, .rgba = rgba, .zbuf = z
  };
  struct rvn_scene s;
  struct rvn_frame fb;
  CHECK(rvn_scene_init(&s, 32, 32, RVN_SCENE_PATTERN_WORLD) == 0);
  CHECK(rvn_frame_alloc(&fb, 32, 32) == 0);
  s.world = (struct rvn_world_view){
    .sprites = &sprite, .sprite_count = 1,
    .ambient_enable = 1, .ambient_r = 255, .ambient_g = 255, .ambient_b = 255
  };
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  for (unsigned x = 16; x < 20; x++)
    CHECK(px_eq(&fb, x, 16, 6, 7, 10, 255));
  CHECK(px_eq(&fb, 20, 16, 200, 100, 50, 255));
  CHECK(px_eq(&fb, 21, 16, 200, 100, 50, 255));

  /* Retained sorting scratch must handle unsorted inputs and size changes
   * without carrying stale depth, normals or coverage into another scene. */
  struct rvn_world_sprite unsorted[2] = {sprite, sprite};
  unsorted[0].z = 4;
  s.world.sprites = unsorted; s.world.sprite_count = 2;
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  const uint64_t unsorted_hash = rvn_frame_hash(&fb);
  CHECK(rvn_world_sprites_prepare(unsorted, 2) == 0);
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  CHECK(rvn_frame_hash(&fb) == unsorted_hash);
  rvn_frame_free(&fb);
  s.width = 48; s.height = 48;
  CHECK(rvn_frame_alloc(&fb, 48, 48) == 0);
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  rvn_frame_free(&fb);
  s.width = 32; s.height = 32;
  CHECK(rvn_frame_alloc(&fb, 32, 32) == 0);
  s.world.sprites = &sprite; s.world.sprite_count = 1;

  /* A nonzero clip origin protects every pixel outside the world viewport,
   * including the diagnostic frame-counter block and lighting operations. */
  s.world.clip_x0 = 8; s.world.clip_y0 = 8;
  s.world.clip_x1 = 21; s.world.clip_y1 = 24;
  memset(fb.px, 77, (size_t)fb.w * fb.h * 4u);
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  for (unsigned y = 0; y < fb.h; y++)
    for (unsigned x = 0; x < fb.w; x++)
      if (x < 8 || x >= 21 || y < 8 || y >= 24)
        CHECK(px_eq(&fb, x, y, 77, 77, 77, 77));
  CHECK(px_eq(&fb, 20, 16, 200, 100, 50, 255));
  CHECK(!rvn_world_sprite_overlaps_view(&s.world, 32, 32,
                                       5, -5, 0, 1, 1, 0, 0));
  /* HUD clipping must retain the full framebuffer's projection center. */
  struct rvn_world_view hud_view = { .clip_x1 = 468, .clip_y1 = 432 };
  CHECK(rvn_world_sprite_overlaps_view(&hud_view, 640, 480,
                                      147, 0, 0, 1, 1, 0, 0));
  CHECK(!rvn_world_sprite_overlaps_view(&hud_view, 640, 480,
                                       148, 0, 0, 1, 1, 0, 0));
  CHECK(!rvn_world_sprite_overlaps_view(&hud_view, 640, 480,
                                       192, 192, 0, 1, 1, 0, 0));
  hud_view = (struct rvn_world_view){0};
  CHECK(rvn_world_sprite_overlaps_view(&hud_view, 640, 480,
                                      148, 0, 0, 1, 1, 0, 0));
  s.world.fade_r = 31; s.world.fade_g = 32; s.world.fade_b = 33;
  s.world.fade_alpha = 255;
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  CHECK(px_eq(&fb, 0, 0, 31, 32, 33, 77)); /* fade remains full-frame */
  s.world.fade_alpha = 0;

  /* The clip may extend past the framebuffer, or lie wholly outside it. */
  s.world.clip_x0 = 31; s.world.clip_y0 = 31;
  s.world.clip_x1 = 65535; s.world.clip_y1 = 65535;
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  CHECK(px_eq(&fb, 31, 31, 6, 7, 10, 255));
  s.world.clip_x0 = s.world.clip_y0 = 40;
  const uint64_t clipped_hash = rvn_frame_hash(&fb);
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  CHECK(rvn_frame_hash(&fb) == clipped_hash);

  /* Clip-invalid defaults retain full rendering; 100 is identity, 200 is
   * square-law transfer. Repeated calls exercise cached LUT selection. */
  s.world.clip_x1 = s.world.clip_y1 = 0;
  s.world.display_gamma_x100 = 100;
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  CHECK(px_eq(&fb, 20, 16, 200, 100, 50, 255));
  s.world.display_gamma_x100 = 200;
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  CHECK(px_eq(&fb, 20, 16, 157, 39, 10, 255));
  const uint64_t gamma_hash = rvn_frame_hash(&fb);
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  CHECK(rvn_frame_hash(&fb) == gamma_hash);
  s.world.display_gamma_x100 = 0;

  s.world.bg_effect_id = 1;
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  const uint64_t haze_hash = rvn_frame_hash(&fb);
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  CHECK(rvn_frame_hash(&fb) == haze_hash);
  s.frame = 240;
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  /* Avoid the frame-counter block: this pixel changes through haze alone. */
  uint8_t animated[4];
  memcpy(animated, fb.px + (8u * fb.w + 8u) * 4u, 4u);
  s.frame = 0;
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  CHECK(memcmp(animated, fb.px + (8u * fb.w + 8u) * 4u, 4u) != 0);
  s.world.cam_x = -12345;
  CHECK(rvn_scene_compose(&s, &fb) == 0);
  CHECK(rvn_frame_hash(&fb) != haze_hash);
  for (unsigned y = 2; y < fb.h; y++) {
    for (unsigned x = 0; x < fb.w; x++) {
      const uint8_t *p = fb.px + ((size_t)y * fb.w + x) * 4u;
      CHECK(p[0] >= 2 && p[0] <= 26 && p[1] <= 2 && p[2] <= 2 && p[3] == 255);
    }
  }
  rvn_frame_free(&fb);
  return 0;
}

int main(void)
{
  struct rvn_scene s;
  struct rvn_frame a, b;
  struct rvn_present *pres;
  char err[128];

  rvn_log_init(RVN_LOG_OFF, NULL);
  CHECK(zbuf_occlusion_and_lighting_test() == 0);
  CHECK(tiled_light_smoothness_test() == 0);
  CHECK(pass2a_test() == 0);
  memset(&a, 0, sizeof a);
  memset(&b, 0, sizeof b);
  CHECK(strcmp(rvn_render_component(), "render") == 0);

  /* --- scene/frame validation ------------------------------------------ */
  CHECK(rvn_scene_init(&s, 0, 480, RVN_SCENE_PATTERN_TEST) == -1);
  CHECK(rvn_scene_init(&s, 640, 0, RVN_SCENE_PATTERN_TEST) == -1);
  CHECK(rvn_scene_init(&s, RVN_SCENE_MAX_DIM + 1, 480,
                       RVN_SCENE_PATTERN_TEST) == -1);
  CHECK(rvn_frame_alloc(&a, RVN_SCENE_MAX_DIM + 1, 480) == -1);
  CHECK(rvn_frame_alloc(&a, 16, 16) == 0 && a.px && a.w == 16 && a.h == 16);

  /* unknown pattern / size mismatch refuse at compose */
  CHECK(rvn_scene_init(&s, 16, 16, 99u) == 0);
  CHECK(rvn_scene_compose(&s, &a) == -1);
  CHECK(rvn_scene_init(&s, 32, 32, RVN_SCENE_PATTERN_TEST) == 0);
  CHECK(rvn_scene_compose(&s, &a) == -1); /* fb 16x16 vs scene 32x32 */
  rvn_frame_free(&a);

  /* --- bit-exact gate: 640x480 + 800x600 ------------------------------- */
  for (size_t i = 0; i < sizeof kGolden / sizeof kGolden[0]; i++) {
    const uint32_t w = kGolden[i].w, h = kGolden[i].h;
    uint64_t ha;

    CHECK(rvn_scene_init(&s, w, h, RVN_SCENE_PATTERN_TEST) == 0);
    s.frame = 0;
    CHECK(rvn_frame_alloc(&a, w, h) == 0);
    CHECK(rvn_frame_alloc(&b, w, h) == 0);
    CHECK(rvn_scene_compose(&s, &a) == 0);
    CHECK(rvn_scene_compose(&s, &b) == 0);
    CHECK(memcmp(a.px, b.px, (size_t)w * h * 4) == 0); /* bit-exact */
    ha = rvn_frame_hash(&a);
    if (ha != kGolden[i].hash)
      fprintf(stderr, "golden mismatch %ux%u: got 0x%016" PRIx64
              " want 0x%016" PRIx64 "\n",
              w, h, ha, kGolden[i].hash);
    CHECK(ha == kGolden[i].hash);

    /* a different frame counter must change the bytes (animation input) */
    s.frame = 1;
    CHECK(rvn_scene_compose(&s, &b) == 0);
    CHECK(memcmp(a.px, b.px, (size_t)w * h * 4) != 0);
    rvn_frame_free(&a);
    rvn_frame_free(&b);
  }

  /* --- structural anchors (640x480) ------------------------------------- */
  CHECK(rvn_scene_init(&s, 640, 480, RVN_SCENE_PATTERN_TEST) == 0);
  s.frame = 0;
  CHECK(rvn_frame_alloc(&a, 640, 480) == 0);
  CHECK(rvn_scene_compose(&s, &a) == 0);
  CHECK(px_eq(&a, 0, 0, 255, 255, 255, 255));   /* bar 0: white */
  CHECK(px_eq(&a, 319, 10, 0, 255, 0, 255));    /* bar 3: green */
  CHECK(px_eq(&a, 639, 120, 255, 64, 128, 255)); /* red ramp: x=639 */
  CHECK(px_eq(&a, 10, 300, 32, 159, 192, 255)); /* green ramp: y=300 */
  CHECK(px_eq(&a, 5, 470, 240, 80, 108, 255));  /* diagonal blue ramp */
  CHECK(px_eq(&a, 639, 0, 0, 0, 0, 255));       /* frame block bit 0 of 0 */
  CHECK(px_eq(&a, 639, 1, 0, 0, 0, 255));
  s.frame = 1;
  CHECK(rvn_scene_compose(&s, &a) == 0);
  CHECK(px_eq(&a, 639, 0, 255, 255, 255, 255)); /* frame block bit 0 of 1 */
  CHECK(px_eq(&a, 638, 0, 0, 0, 0, 255));       /* bit 1 still 0 */

  /* --- present API contracts (windowless) -------------------------------- */
  CHECK(rvn_present_init(&pres, NULL, RVN_BACKEND_AUTO, 0, err, sizeof err) ==
        0);
  CHECK(pres != NULL && rvn_present_backend(pres) == RVN_BACKEND_NULL);
  CHECK(strcmp(rvn_backend_name(RVN_BACKEND_NULL), "null") == 0);
  CHECK(rvn_present_frame(pres, &a) == 0);
  CHECK(rvn_present_frames(pres) == 1);
  rvn_present_shutdown(&pres);
  CHECK(pres == NULL);
  CHECK(rvn_present_init(&pres, NULL, RVN_BACKEND_GLES2, 0, err, sizeof err) ==
        -1);
  CHECK(rvn_present_init(&pres, NULL, RVN_BACKEND_SW, 0, err, sizeof err) ==
        -1);
  CHECK(pres == NULL);

  /* --- floor-layer sprites draw beneath later standing sprites even with larger x+y --- */
  {
    static const uint8_t px_green[4] = { 0, 255, 0, 255 };
    static const uint8_t px_red[4] = { 255, 0, 0, 255 };
    struct rvn_world_sprite sprites[2] = {
      { .x = 100, .y = 100, .z = 0, .w = 1, .h = 1, .regx = 0, .regy = 0,
        .rgba = px_green, .flags = RVN_SPRITE_FLAG_FLOOR },
      { .x = 0, .y = 0, .z = 0, .w = 1, .h = 1, .regx = 0, .regy = 0,
        .rgba = px_red, .flags = 0 }
    };
    struct rvn_world_sprite overlapping[2] = {
      { .x = 4, .y = 4, .z = 4, .w = 1, .h = 1, .regx = 0, .regy = 0,
        .rgba = px_green, .flags = RVN_SPRITE_FLAG_FLOOR },
      { .x = 0, .y = 0, .z = 0, .w = 1, .h = 1, .regx = 0, .regy = 0,
        .rgba = px_red, .flags = 0 }
    };
    struct rvn_scene ws;
    CHECK(rvn_world_sprites_prepare(sprites, 2) == 0);
    CHECK(sprites[0].flags & RVN_SPRITE_FLAG_FLOOR);
    CHECK(rvn_scene_init(&ws, 32, 32, RVN_SCENE_PATTERN_WORLD) == 0);
    ws.world.sprites = overlapping;
    ws.world.sprite_count = 2;
    CHECK(rvn_frame_alloc(&b, 32, 32) == 0);
    CHECK(rvn_scene_compose(&ws, &b) == 0);
    CHECK(px_eq(&b, 16, 16, 255, 0, 0, 255));
    rvn_frame_free(&b);
  }

  /* --- 3-layer ordering: FLOOR (0) < SHADOW (1) < standing (2) --- */
  {
    static const uint8_t px_green[4] = { 0, 200, 0, 255 };
    static const uint8_t px_shadow[4] = { 0, 0, 0, 255 };
    static const uint8_t px_red[4] = { 255, 0, 0, 255 };
    struct rvn_world_sprite layered[3] = {
      { .x = 0, .y = 0, .z = 0, .w = 2, .h = 2, .regx = 0, .regy = 0,
        .rgba = px_red, .flags = 0u },
      { .x = 0, .y = 0, .z = 0, .w = 4, .h = 4, .regx = 0, .regy = 0,
        .rgba = px_shadow, .flags = RVN_SPRITE_FLAG_SHADOW },
      { .x = 12, .y = 12, .z = 0, .w = 16, .h = 16, .regx = 12, .regy = 6,
        .rgba = px_green, .flags = RVN_SPRITE_FLAG_FLOOR }
    };
    uint8_t *big_floor = malloc(8u * 8u * 4u);
    uint8_t *big_shadow = malloc(4u * 4u * 4u);
    uint8_t *big_stand = malloc(2u * 2u * 4u);
    CHECK(big_floor && big_shadow && big_stand);
    for (size_t i = 0; i < 8u * 8u; ++i) memcpy(big_floor + i * 4u, px_green, 4u);
    for (size_t i = 0; i < 4u * 4u; ++i) memcpy(big_shadow + i * 4u, px_shadow, 4u);
    for (size_t i = 0; i < 2u * 2u; ++i) memcpy(big_stand + i * 4u, px_red, 4u);
    layered[0].rgba = big_stand;
    layered[1].rgba = big_shadow;
    layered[2] = (struct rvn_world_sprite){
      .x = 16, .y = 16, .z = 0, .w = 8, .h = 8, .regx = 4, .regy = 4,
      .rgba = big_floor, .flags = RVN_SPRITE_FLAG_FLOOR
    };
    /* Adjust floor coords to overlap (0,0) squarely: x=4,y=4,regx=4,regy=0 -> draws at (16..24, 16..24). */
    layered[2] = (struct rvn_world_sprite){
      .x = 20, .y = 20, .z = 0, .w = 8, .h = 8, .regx = 4, .regy = 4,
      .rgba = big_floor, .flags = RVN_SPRITE_FLAG_FLOOR
    };
    layered[0].regx = 0; layered[0].regy = 0;
    layered[1].regx = 0; layered[1].regy = 0;
    /* Align all three at screen (16, 16) via zeroed coordinates. */
    layered[2].x = 0; layered[2].y = 0; layered[2].regx = 0; layered[2].regy = 0;
    struct rvn_scene ws;
    CHECK(rvn_world_sprites_prepare(layered, 3) == 0);
    CHECK(layered[0].flags == RVN_SPRITE_FLAG_FLOOR);
    CHECK(layered[1].flags == RVN_SPRITE_FLAG_SHADOW);
    CHECK(layered[2].flags == 0u);
    CHECK(rvn_scene_init(&ws, 32, 32, RVN_SCENE_PATTERN_WORLD) == 0);
    ws.world.sprites = layered;
    ws.world.sprite_count = 3;
    CHECK(rvn_frame_alloc(&b, 32, 32) == 0);
    CHECK(rvn_scene_compose(&ws, &b) == 0);
    /* Standing red sprite sits cleanly on top at (16,16); shadow darkens floor at (19,19). */
    CHECK(px_eq(&b, 16, 16, 255, 0, 0, 255));
    CHECK(px_eq(&b, 19, 19, 0, 100, 0, 255));
    CHECK(px_eq(&b, 22, 22, 0, 200, 0, 255));
    rvn_frame_free(&b);
    free(big_floor);
    free(big_shadow);
    free(big_stand);
  }

  rvn_frame_free(&a);
  rvn_log_close();
  puts("render: pattern gate ok (640x480 + 800x600 bit-exact)");
  return 0;
}
