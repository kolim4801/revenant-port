/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "core/core.h"
#include "audio/audio.h"
#include "fmt/cgsr.h"
#include "render/actor3d.h"
#include "render/render.h"
#include "sim/nav.h"
#include "sim/script.h"
#include "sim/walkmap.h"
#include "vfs/vfs.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
  if (!(cond)) { \
    fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
    exit(EXIT_FAILURE); \
  } \
} while (0)

static uint64_t bytes_hash(const uint8_t *p, size_t n)
{
  uint64_t h = UINT64_C(14695981039346656037);
  for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= UINT64_C(1099511628211); }
  return h;
}

static void test_mt_lighting_determinism(void)
{
  const size_t pixels = 640u * 480u;
  uint8_t *rgba = malloc(pixels * 4u);
  uint16_t *zbuf = malloc(pixels * sizeof *zbuf);
  struct rvn_frame fb1 = {0}, fb2 = {0};
  CHECK(rgba != NULL && zbuf != NULL);
  for (size_t i = 0; i < pixels; ++i) {
    rgba[i * 4u] = 180; rgba[i * 4u + 1u] = 180;
    rgba[i * 4u + 2u] = 180; rgba[i * 4u + 3u] = 255;
  }
  for (uint32_t y = 0; y < 480u; ++y)
    for (uint32_t x = 0; x < 640u; ++x)
      zbuf[(size_t)y * 640u + x] = (uint16_t)(100u + (x * 100u) / 640u);
  struct rvn_world_light lights[4] = {
    {-140,-100,32,260,255,190,120,220,0,0,0}, {140,-100,32,260,120,200,255,220,0,0,0},
    {-120,120,32,260,255,140,140,220,0,0,0}, {120,120,32,260,150,255,160,220,0,0,0}
  };
  struct rvn_world_sprite sp = {.x=0,.y=0,.z=0,.w=640,.h=480,.regx=320,.regy=240,
    .rgba=rgba,.tint_r=255,.tint_g=255,.tint_b=255,.flags=0,.regz=150,.zbuf=zbuf};
  struct rvn_scene s;
  CHECK(rvn_scene_init(&s, 640, 480, RVN_SCENE_PATTERN_WORLD) == 0);
  s.world.sprite_count = 1; s.world.sprites = &sp;
  s.world.light_count = 4; s.world.lights = lights;
  s.world.ambient_enable = 1; s.world.ambient_r = 40; s.world.ambient_g = 40; s.world.ambient_b = 40;
  s.world.sun_enable = 0; s.world.gain_cap_x100 = 160;
  CHECK(rvn_frame_alloc(&fb1, 640, 480) == 0 && rvn_frame_alloc(&fb2, 640, 480) == 0);
  CHECK(rvn_scene_compose(&s, &fb1) == 0 && rvn_scene_compose(&s, &fb2) == 0);
  CHECK(rvn_frame_hash(&fb1) == rvn_frame_hash(&fb2));
  CHECK(memcmp(fb1.px, fb2.px, pixels * 4u) == 0);
  unsigned odd_changes = 0;
  for (int x = 240; x <= 360; ++x) {
    int d = (int)fb1.px[((size_t)240 * 640u + (size_t)x) * 4u] -
            (int)fb1.px[((size_t)240 * 640u + (size_t)x - 1u) * 4u];
    if (x & 1) { if (d < 0) d = -d; if (d > 0) ++odd_changes; }
    if (d < 0) d = -d;
    CHECK(d <= 20);
  }
  CHECK(odd_changes >= 2u);
  rvn_frame_free(&fb1); rvn_frame_free(&fb2); free(rgba); free(zbuf);
}

static void test_mt_lighting_actor_spec_determinism(void)
{
  enum { W = 640, H = 480, ACTOR = 32 };
  const size_t frame_bytes = (size_t)W * H * 4u;
  uint8_t *background = malloc(frame_bytes);
  uint8_t actor_rgba[ACTOR * ACTOR * 4];
  float actor_depth[ACTOR * ACTOR] = {0};
  int8_t actor_normals[ACTOR * ACTOR * 3];
  struct rvn_frame fb1 = {0}, fb2 = {0};
  CHECK(background != NULL);

  for (size_t i = 0; i < (size_t)W * H; ++i) {
    memset(background + i * 4u, (int)(125u + (i % W) / 16u), 3u);
    background[i * 4u + 3u] = 255u;
  }
  for (size_t i = 0; i < ACTOR * ACTOR; ++i) {
    memset(actor_rgba + i * 4u, 180, 3u);
    actor_rgba[i * 4u + 3u] = 255u;
    actor_normals[i * 3u] = 20;
    actor_normals[i * 3u + 1u] = 17;
    actor_normals[i * 3u + 2u] = 124;
  }
  const struct rvn_world_light lights[] = {
    {.x = -30, .y = -30, .z = 65, .radius = 160, .r = 255, .g = 220, .b = 190, .intensity = 95},
    {.x = -18, .y = -42, .z = 55, .radius = 160, .r = 180, .g = 210, .b = 255, .intensity = 70}
  };
  struct rvn_world_sprite sprites[] = {
    {.w = W, .h = H, .regx = W / 2, .regy = H / 2, .rgba = background},
    {.w = ACTOR, .h = ACTOR, .regx = ACTOR / 2, .regy = ACTOR / 2,
     .rgba = actor_rgba, .flags = RVN_SPRITE_FLAG_ACTOR3D,
     .actor_depth = actor_depth, .actor_normals = actor_normals}
  };
  struct rvn_scene s;
  CHECK(rvn_scene_init(&s, W, H, RVN_SCENE_PATTERN_WORLD) == 0);
  s.world.sprite_count = 2;
  s.world.sprites = sprites;
  s.world.light_count = 2;
  s.world.lights = lights;
  s.world.ambient_enable = 1;
  s.world.ambient_r = s.world.ambient_g = s.world.ambient_b = 40;
  s.world.gain_cap_x100 = 300u;
  CHECK(rvn_frame_alloc(&fb1, W, H) == 0 && rvn_frame_alloc(&fb2, W, H) == 0);
  CHECK(rvn_scene_compose(&s, &fb1) == 0 && rvn_scene_compose(&s, &fb2) == 0);
  CHECK(rvn_frame_hash(&fb1) == rvn_frame_hash(&fb2));
  CHECK(memcmp(fb1.px, fb2.px, frame_bytes) == 0);

  /* The left end of the ramp receives only ambient. Its constant input
   * within each 16-pixel step exposes the repeating Bayer phases. */
  const uint8_t *ramp = fb1.px + (size_t)(H / 2) * W * 4u;
  CHECK(ramp[4] == ramp[0] + 1 && ramp[16] == ramp[0] && ramp[20] == ramp[4]);

  /* The legacy path keeps the actor diffuse terms and disables specular.
   * Require a difference larger than the Bayer quantization can produce. */
  s.world.gain_cap_x100 = 0;
  CHECK(rvn_scene_compose(&s, &fb2) == 0);
  int max_spec = 0;
  for (size_t y = (H - ACTOR) / 2; y < (H + ACTOR) / 2; ++y) {
    for (size_t x = (W - ACTOR) / 2; x < (W + ACTOR) / 2; ++x) {
      const size_t red = (y * W + x) * 4u;
      const int delta = (int)fb1.px[red] - (int)fb2.px[red];
      if (delta > max_spec) max_spec = delta;
    }
  }
  CHECK(max_spec > 2);

  s.world.gain_cap_x100 = 300u;
  s.world.light_count = 0;
  sprites[1].flags = 0;
  CHECK(rvn_scene_compose(&s, &fb2) == 0);
  const size_t center = ((size_t)(H / 2) * W + W / 2) * 4u;
  CHECK(fb1.px[center] > fb2.px[center]);

  rvn_frame_free(&fb1);
  rvn_frame_free(&fb2);
  free(background);
}

static void init_const_stream(struct rvn_audio_stream *s, int16_t val, uint32_t frames)
{
  rvn_audio_stream_init(s); s->kind = 2; s->src_rate = RVN_AUDIO_RATE; s->src_ch = 2; s->loop = 1;
  s->mem_clip.frame_count = frames; s->mem_clip.sample_rate = RVN_AUDIO_RATE;
  s->mem_clip.orig_sample_rate = RVN_AUDIO_RATE; s->mem_clip.orig_channels = 2;
  s->mem_clip.samples = calloc((size_t)frames * 2u, sizeof(int16_t));
  CHECK(s->mem_clip.samples != NULL);
  for (size_t i = 0; i < (size_t)frames * 2u; ++i) s->mem_clip.samples[i] = val;
}

static void test_audio_crossfade(void)
{
  int16_t pcm1[1024u * 2u], pcm2[1024u * 2u];
  for (int run = 0; run < 2; ++run) {
    struct rvn_audio_stream a, b; struct rvn_audio_mixer m;
    int16_t *pcm = run == 0 ? pcm1 : pcm2;
    init_const_stream(&a, 4000, 2048); init_const_stream(&b, 20000, 2048);
    rvn_audio_mixer_init(&m); rvn_audio_mixer_set_volumes(&m, 100, 100, 100);
    rvn_audio_mixer_set_music(&m, &a); rvn_audio_mixer_crossfade_music(&m, &b, 1024u);
    CHECK(rvn_audio_mixer_music_fading(&m) == 1);
    int64_t avg[4] = {0};
    for (int chunk = 0; chunk < 4; ++chunk) {
      rvn_audio_mixer_render(&m, pcm + (size_t)chunk * 512u, 256u);
      if (run == 0) {
        for (int i = 0; i < 256; ++i) avg[chunk] += pcm[((size_t)chunk * 256u + (size_t)i) * 2u];
        avg[chunk] /= 256;
      }
    }
    if (run == 0) {
      CHECK(avg[0] < avg[1] && avg[1] < avg[2] && avg[2] < avg[3]);
      CHECK(avg[0] >= 4000 && avg[0] < 9000 && avg[3] > 15000 && avg[3] <= 20000);
    }
    CHECK(rvn_audio_mixer_music_fading(&m) == 0);
    rvn_audio_stream_close(&a); rvn_audio_stream_close(&b);
  }
  CHECK(rvn_audio_pcm_digest(pcm1, 1024u) == rvn_audio_pcm_digest(pcm2, 1024u));
}

static void test_nav_astar(void)
{
  uint8_t grid[64u * 64u]; memset(grid, 1, sizeof grid);
  for (int y = 14; y <= 26; ++y) grid[(size_t)y * 64u + 16u] = 255;
  for (int x = 13; x <= 16; ++x) { grid[14u * 64u + (size_t)x] = 255; grid[26u * 64u + (size_t)x] = 255; }
  struct rvn_walkmap wm; rvn_walkmap_init(&wm);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0,0,0,0,0,0,grid,64,64) == RVN_WALK_OK);
  struct rvn_nav_actor a = {0}, b = {0}, c = {0};
  CHECK(rvn_nav_spawn(&a,&wm,0,168,328,0,0) == RVN_WALK_OK);
  CHECK(rvn_nav_spawn(&b,&wm,0,168,328,0,0) == RVN_WALK_OK);
  const int32_t gx = 360, gy = 328;
  CHECK(rvn_nav_plan_goal(&a,&wm,gx,gy) > 0 && a.path_count >= 2u);
  CHECK(rvn_nav_plan_goal(&b,&wm,gx,gy) > 0 && b.path_count == a.path_count);
  for (int i = 0; i < 400; ++i) {
    CHECK(rvn_nav_step(&a,&wm,0,0,8) == RVN_WALK_OK);
    CHECK(rvn_nav_step(&b,&wm,0,0,8) == RVN_WALK_OK);
  }
  CHECK(abs(a.walker.x-gx) <= 24 && abs(a.walker.y-gy) <= 24);
  CHECK(rvn_nav_digest(&a) == rvn_nav_digest(&b));
  CHECK(rvn_nav_spawn(&c,&wm,0,168,328,0,0) == RVN_WALK_OK);
  CHECK(rvn_nav_plan_goal(&c,&wm,264,328) > 0 && c.path_count > 0u);
  CHECK(rvn_walkmap_sample(&wm, 264, 328) == RVN_WALK_BLOCKED);
  CHECK(c.path_partial == 0u);
  const int32_t snapped_x = c.path_x[c.path_count - 1u];
  const int32_t snapped_y = c.path_y[c.path_count - 1u];
  CHECK(snapped_x != 264 || snapped_y != 328);
  for (int i = 0; i < 400 && c.has_goal; ++i)
    CHECK(rvn_nav_step(&c, &wm, 0, 0, 4) == RVN_WALK_OK);
  CHECK(!c.has_goal && !c.moving && c.anim_tick == 0u);
  CHECK(c.walker.x == snapped_x && c.walker.y == snapped_y);
  rvn_walkmap_free(&wm);

  enum { LONG_WIDTH = 80, LONG_HEIGHT = 48 };
  uint8_t long_grid[LONG_WIDTH * LONG_HEIGHT];
  memset(long_grid, 1, sizeof long_grid);
  for (size_t y = 22; y <= 24; ++y)
    long_grid[y * LONG_WIDTH + 38u] = UINT8_MAX;
  rvn_walkmap_init(&wm);
  CHECK(rvn_walkmap_stamp_grid(&wm, 0, 0, 0, 0, 0, 0,
                               long_grid, LONG_WIDTH, LONG_HEIGHT) == RVN_WALK_OK);
  struct rvn_nav_actor distant = {0};
  const int32_t center = RVN_WALK_CELL_SIZE / 2;
  const int32_t start_x = 4 * RVN_WALK_CELL_SIZE + center;
  const int32_t long_x = 72 * RVN_WALK_CELL_SIZE + center;
  const int32_t long_y = 24 * RVN_WALK_CELL_SIZE + center;
  CHECK(rvn_nav_spawn(&distant, &wm, 0, start_x, long_y, 0, 0) == RVN_WALK_OK);
  CHECK(rvn_nav_plan_goal(&distant, &wm, long_x, long_y) > 0 && distant.path_partial);
  int saw_partial_replan = 0;
  for (int i = 0; i < 400 && (distant.has_goal || distant.moving); ++i) {
    CHECK(rvn_nav_step(&distant, &wm, 0, 0, 8) == RVN_WALK_OK);
    if (distant.path_replans > 0u && !distant.path_replanned)
      saw_partial_replan = 1;
  }
  CHECK(saw_partial_replan);
  CHECK(!distant.has_goal && !distant.moving);
  CHECK(abs(distant.walker.x - long_x) <= 12 && abs(distant.walker.y - long_y) <= 12);
  rvn_walkmap_free(&wm);
}

static struct rvn_vfs *mount_actor3d_vfs(const char *owner_dir)
{
  struct rvn_vfs *vfs = calloc(1, sizeof *vfs);
  CHECK(vfs != NULL);
  rvn_vfs_init(vfs);
  CHECK(rvn_vfs_mount_dir(vfs, owner_dir) == RVN_VFS_OK);
  CHECK(rvn_vfs_mount_zip_under(vfs, owner_dir, "imagery.rvi") == RVN_VFS_OK);
  CHECK(rvn_vfs_mount_zip_under(vfs, owner_dir, "resources.rvr") == RVN_VFS_OK);
  return vfs;
}

static void test_enhanced_gfx_determinism(const char *owner_dir)
{
  enum { W = 320, H = 240, A = 32 };
  const size_t bytes = (size_t)W * H * 4u;
  uint8_t *bg = malloc(bytes);
  uint16_t *depth = malloc((size_t)W * H * sizeof *depth);
  uint8_t actor[A * A * 4];
  float actor_depth[A * A] = {0};
  int8_t normals[A * A * 3];
  struct rvn_frame base = {0}, first = {0}, second = {0};
  CHECK(bg && depth);
  for (size_t y = 0; y < H; ++y) for (size_t x = 0; x < W; ++x) {
    size_t i = y * W + x;
    int spot = x >= 220 && x < 244 && y >= 100 && y < 124;
    bg[i * 4u] = bg[i * 4u + 1u] = spot ? 255 : 20;
    bg[i * 4u + 2u] = spot ? 220 : 20;
    bg[i * 4u + 3u] = 255;
    depth[i] = (uint16_t)(x < 100 ? 100 : 120);
  }
  for (size_t i = 0; i < A * A; ++i) {
    actor[i * 4u] = actor[i * 4u + 1u] = actor[i * 4u + 2u] = 100;
    actor[i * 4u + 3u] = 255;
    actor_depth[i] = -100.0f;
    normals[i * 3u] = 100; normals[i * 3u + 1u] = -40; normals[i * 3u + 2u] = 20;
  }
  struct rvn_world_sprite sprites[] = {
    {.w=W, .h=H, .regx=W/2, .regy=H/2, .rgba=bg, .zbuf=depth, .regz=150},
    {.w=A, .h=A, .regx=A/2, .regy=A/2, .rgba=actor,
     .flags=RVN_SPRITE_FLAG_ACTOR3D, .actor_depth=actor_depth, .actor_normals=normals}
  };
  struct rvn_scene scene;
  CHECK(rvn_scene_init(&scene, W, H, RVN_SCENE_PATTERN_WORLD) == 0);
  scene.world.sprites = sprites; scene.world.sprite_count = 2;
  scene.world.ambient_enable = 1;
  scene.world.ambient_r = scene.world.ambient_g = scene.world.ambient_b = 255;
  scene.world.gain_cap_x100 = 160;
  CHECK(rvn_frame_alloc(&base, W, H) == 0 && rvn_frame_alloc(&first, W, H) == 0 &&
        rvn_frame_alloc(&second, W, H) == 0);
  CHECK(rvn_scene_compose(&scene, &base) == 0);
  scene.world.rim_pct = 28; scene.world.ao_pct = 26; scene.world.bloom_pct = 32;
  scene.world.fog_enable = 1; scene.world.fog_r = 20; scene.world.fog_g = 26;
  scene.world.fog_b = 36; scene.world.fog_density = 34;
  CHECK(rvn_scene_compose(&scene, &first) == 0 && rvn_scene_compose(&scene, &second) == 0);
  CHECK(memcmp(first.px, second.px, bytes) == 0 && memcmp(first.px, base.px, bytes) != 0);
  int halo = 0, rim = 0;
  for (size_t y = 96; y < 128; ++y) for (size_t x = 216; x < 248; ++x) {
    size_t i = (y * W + x) * 4u;
    if ((x < 220 || x >= 244 || y < 100 || y >= 124) && first.px[i] > base.px[i]) halo = 1;
  }
  for (size_t y = 104; y < 136; ++y) for (size_t x = 144; x < 176; ++x) {
    size_t i = (y * W + x) * 4u;
    if (first.px[i] > base.px[i]) rim = 1;
  }
  CHECK(halo && rim);
  rvn_frame_free(&base); rvn_frame_free(&first); rvn_frame_free(&second);
  free(bg); free(depth);
  if (owner_dir && *owner_dir) {
    struct rvn_vfs *vfs = mount_actor3d_vfs(owner_dir);
    struct rvn_actor3d_cache *cache = rvn_actor3d_cache_create(vfs);
    struct rvn_actor3d_slot slot = {0};
    struct rvn_world_sprite sp = {0}, sh = {0}, sh2 = {0};
    CHECK(cache != NULL);
    CHECK(rvn_actor3d_slot_render(cache, &slot, "Imagery/Chars/locke.i3d", 0, 0, 0, 0, 0, &sp) == 1);
    rvn_actor3d_slot_shadow_sprite(cache, &slot, 0, 0, 0, &sh);
    rvn_actor3d_slot_shadow_sprite(cache, &slot, 0, 0, 0, &sh2);
    CHECK(sh.w == 64 && sh.h == 36 && (sh.flags & RVN_SPRITE_FLAG_SHADOW) && sh.rgba);
    CHECK(sh.rgba == sh2.rgba);
    size_t opaque = 0;
    for (size_t i = 3; i < (size_t)sh.w * sh.h * 4u; i += 4u) opaque += sh.rgba[i] != 0;
    CHECK(opaque > 0);
    rvn_actor3d_slot_free(&slot); rvn_actor3d_cache_destroy(cache);
    rvn_vfs_destroy(vfs); free(vfs);
  }
}

static void test_actor3d_interp_and_cache(const char *owner_dir)
{
  CHECK(rvn_actor3d_prewarm(NULL,NULL) == 0);
  struct rvn_world_sprite sp = {0};
  CHECK(rvn_actor3d_slot_render_at(NULL,NULL,NULL,0,0,0,0,0,0.5f,&sp) == 0);
  if (!owner_dir || !*owner_dir) return;
  struct rvn_vfs *vfs = mount_actor3d_vfs(owner_dir);
  struct rvn_actor3d_cache *cache = rvn_actor3d_cache_create(vfs); CHECK(cache != NULL);
  CHECK(rvn_actor3d_prewarm(cache,"Imagery/Chars/locke.i3d") == 1);
  struct rvn_actor3d_slot slot = {0};
  rvn_actor3d_slot_step(cache,&slot,"Imagery/Chars/locke.i3d","walk",0u,0.0f);
  rvn_actor3d_slot_step(cache,&slot,"Imagery/Chars/locke.i3d","walk",3u,1.0f);
  CHECK(slot.snap_cur_yaw != slot.cur_yaw);
  uint64_t h[4]; uint32_t h_crop = 0u;
  const float alphas[4] = {0.0f,0.5f,0.5f,1.0f};
  for (int i=0;i<4;++i) {
    CHECK(rvn_actor3d_slot_render_at(cache,&slot,"Imagery/Chars/locke.i3d",0,0,0,0,0,alphas[i],&sp) == 1);
    size_t n=(size_t)sp.w*sp.h*4u; uint8_t *copy=malloc(n); CHECK(copy != NULL);
    memcpy(copy,sp.rgba,n); h[i]=bytes_hash(copy,n); free(copy);
    if (i==1) h_crop=sp.h;
  }
  CHECK(h[1] == h[2]); CHECK(h[1] != h[0] && h[1] != h[3] && h[0] != h[3]);
  CHECK(h_crop > 0u && h_crop < slot.h);
  rvn_actor3d_slot_free(&slot); rvn_actor3d_cache_destroy(cache); rvn_vfs_destroy(vfs); free(vfs);
}

static void test_actor3d_ssaa_edges(const char *owner_dir)
{
  if (!owner_dir || !*owner_dir) return;
  const char model[] = "Imagery/Chars/locke.i3d";
  struct rvn_vfs *vfs = mount_actor3d_vfs(owner_dir);
  struct rvn_actor3d_cache *cache = rvn_actor3d_cache_create(vfs);
  CHECK(cache != NULL);
  struct rvn_actor3d_slot first = {0}, second = {0};
  struct rvn_world_sprite sp1 = {0}, sp2 = {0};

  /* Fresh slots rasterize the same pose independently. */
  CHECK(rvn_actor3d_slot_render(cache, &first, model, 0, 0, 0, 0, 0, &sp1) == 1);
  CHECK(rvn_actor3d_slot_render(cache, &second, model, 0, 0, 0, 0, 0, &sp2) == 1);
  CHECK(sp1.w == sp2.w && sp1.h == sp2.h);
  const size_t bytes = (size_t)sp1.w * sp1.h * 4u;
  CHECK(memcmp(sp1.rgba, sp2.rgba, bytes) == 0);
  size_t partial_coverage = 0;
  for (size_t i = 3; i < bytes; i += 4u) {
    const uint8_t alpha = sp1.rgba[i];
    if (alpha == 64u || alpha == 128u || alpha == 191u) ++partial_coverage;
  }
  CHECK(partial_coverage > 0);

  rvn_actor3d_slot_free(&first);
  rvn_actor3d_slot_free(&second);
  rvn_actor3d_cache_destroy(cache);
  rvn_vfs_destroy(vfs);
  free(vfs);
}

static void test_cgsr_alpha_5bit_and_8bit(void)
{
  enum {
    BITMAP = 20 + 4, BITMAP_HEADER = 72, RGB_BYTES = 8, ALPHA_BYTES = 8,
    PAYLOAD = BITMAP_HEADER + RGB_BYTES + ALPHA_BYTES,
    ALPHA = BITMAP + BITMAP_HEADER + RGB_BYTES
  };
  /* Little-endian fields fit in one byte each, except the bitmap flags. */
  uint8_t buf[BITMAP + PAYLOAD] = {
    'C', 'G', 'S', 'R', [4] = 1, [8] = PAYLOAD, [12] = PAYLOAD,
    [BITMAP] = 2, [BITMAP + 4] = 2,
    [BITMAP + 16] = RVN_BM_15BIT, [BITMAP + 17] = RVN_BM_ALPHA >> 8,
    [BITMAP + 36] = ALPHA_BYTES, [BITMAP + 40] = ALPHA - (BITMAP + 40),
    [BITMAP + 68] = RGB_BYTES,
    [ALPHA] = 0, 15, 31, 0
  };
  const struct {
    uint8_t flags, alpha_size;
    uint8_t alpha[ALPHA_BYTES], expected[4];
  } cases[] = {
    {RVN_BM_15BIT, 4, {0, 15, 31, 0}, {0, 123, 255, 0}},
    {RVN_BM_15BIT, 8, {0, 15, 0xCD, 0xCD, 31, 0, 0xCD, 0xCD},
     {0, 123, 255, 0}},
    {RVN_BM_16BIT, 4, {0, 15, 31, 0}, {0, 15, 31, 0}},
    {RVN_BM_16BIT, 4, {0, 15, 127, 0}, {0, 15, 127, 0}}
  };
  struct rvn_cgsr c;
  rvn_cgsr_init(&c);
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
    uint8_t *rgba = NULL;
    uint32_t w = 0, h = 0;
    const size_t payload = BITMAP_HEADER + RGB_BYTES + cases[i].alpha_size;
    buf[8] = (uint8_t)payload;
    buf[12] = (uint8_t)payload;
    buf[BITMAP + 16] = cases[i].flags;
    buf[BITMAP + 36] = cases[i].alpha_size;
    memcpy(buf + ALPHA, cases[i].alpha, cases[i].alpha_size);
    CHECK(rvn_cgsr_parse(buf, BITMAP + payload, &c) == RVN_CGSR_OK);
    CHECK(rvn_cgsr_decode_rgba(&c, 0, &rgba, &w, &h) == RVN_CGSR_OK);
    CHECK(rgba != NULL && w == 2 && h == 2);
    for (size_t pixel = 0; pixel < 4; ++pixel)
      CHECK(rgba[pixel * 4 + 3] == cases[i].expected[pixel]);
    free(rgba);
  }
  rvn_cgsr_free(&c);
}

static void test_cgsr_fx_lut_determinism(const char *owner_dir)
{
  CHECK(rvn_cgsr_i3d_raster_trs_fx(NULL,NULL,0,0.0f,1.0f,1,NULL,NULL,NULL,NULL,NULL,0,0,0,0) != RVN_CGSR_OK);
  if (!owner_dir || !*owner_dir) return;
  struct rvn_vfs *vfs=calloc(1,sizeof *vfs); CHECK(vfs != NULL); rvn_vfs_init(vfs);
  CHECK(rvn_vfs_mount_dir(vfs,owner_dir) == RVN_VFS_OK);
  CHECK(rvn_vfs_mount_zip_under(vfs,owner_dir,"imagery.rvi") == RVN_VFS_OK);
  CHECK(rvn_vfs_mount_zip_under(vfs,owner_dir,"resources.rvr") == RVN_VFS_OK);
  uint8_t *raw=NULL; size_t len=0;
  CHECK(rvn_vfs_read(vfs,"Imagery/Magic/fireball.I3D",RVN_CGSR_MAX_BYTES,&raw,&len) == RVN_VFS_OK);
  struct rvn_cgsr c; rvn_cgsr_init(&c); CHECK(rvn_cgsr_parse(raw,len,&c) == RVN_CGSR_OK); free(raw);
  struct rvn_cgsr_i3d_tex_bank tb={0}; CHECK(rvn_cgsr_i3d_tex_bank_decode(&c,&tb) == RVN_CGSR_OK);
  struct rvn_i3d_fx_opts fx={.blend=RVN_I3D_BLEND_ADD,.billboard_camera=1};
  uint8_t *b1=calloc(192u*192u,4u), *b2=calloc(192u*192u,4u); CHECK(b1 != NULL && b2 != NULL);
  CHECK(rvn_cgsr_i3d_raster_trs_fx(&c,NULL,0,0.0f,1.0f,1,&fx,&tb,b1,NULL,NULL,192,192,96,140) == RVN_CGSR_OK);
  CHECK(rvn_cgsr_i3d_raster_trs_fx(&c,NULL,0,0.0f,1.0f,1,&fx,&tb,b2,NULL,NULL,192,192,96,140) == RVN_CGSR_OK);
  CHECK(memcmp(b1,b2,192u*192u*4u)==0);
  int nonzero=0; for(size_t i=0;i<192u*192u*4u;++i) if(b1[i]>0u) {nonzero=1;break;}
  CHECK(nonzero);
  free(b1); free(b2); rvn_cgsr_i3d_tex_bank_free(&tb); rvn_cgsr_free(&c); rvn_vfs_destroy(vfs); free(vfs);
}

static void test_script_addat_parsing(void)
{
  static const char script[] =
      "OBJECT Hero\n"
      "BEGIN\n"
      "  ALWAYS\n"
      "  BEGIN\n"
      "    ADDAT MUDOX MUDOY FIREFLASH\n"
      "    ADDAT 100 200 FIREFLASH\n"
      "  END\n"
      "END\n";
  struct rvn_script_bank bank;
  struct rvn_script_vm vm;
  rvn_script_bank_init(&bank);
  CHECK(rvn_script_bank_add_bytes(&bank, "addat.s", (const uint8_t *)script,
                                  sizeof script - 1u) == RVN_SCRIPT_OK);
  const struct rvn_script_trigger *trigger =
      rvn_script_bank_find_trigger(&bank, RVN_SCRIPT_TRIG_ALWAYS, "Hero", 0, NULL);
  CHECK(trigger != NULL);
  rvn_script_vm_init(&vm, &bank);
  CHECK(rvn_script_vm_start(&vm, trigger) == RVN_SCRIPT_OK);
  CHECK(rvn_script_vm_step(&vm, NULL) == RVN_SCRIPT_OK);
  CHECK(vm.event_count == 2);

  const struct rvn_script_event *ev = &vm.events[0];
  CHECK(ev->kind == RVN_SCRIPT_EV_ADD && ev->value < 0);
  CHECK(strcmp(ev->text, "FIREFLASH") == 0);
  ev = &vm.events[1];
  CHECK(ev->kind == RVN_SCRIPT_EV_ADD && ev->value == 1);
  CHECK(ev->x == 100 && ev->y == 200);
  CHECK(strcmp(ev->text, "FIREFLASH") == 0);

  rvn_script_vm_free(&vm);
  rvn_script_bank_free(&bank);
}

int main(int argc, char **argv)
{
  const char *owner_dir = argc > 1 ? argv[1] : NULL;
  test_mt_lighting_determinism(); test_audio_crossfade(); test_nav_astar();
  test_actor3d_interp_and_cache(owner_dir); test_cgsr_fx_lut_determinism(owner_dir);
  test_cgsr_alpha_5bit_and_8bit();
  test_mt_lighting_actor_spec_determinism();
  test_actor3d_ssaa_edges(owner_dir);
  test_enhanced_gfx_determinism(owner_dir);
  test_script_addat_parsing();
  puts("smoothness: gate ok");
  return EXIT_SUCCESS;
}
