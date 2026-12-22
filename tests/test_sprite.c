/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L

#include "fmt/cgsr.h"
#include "render/render.h"
#include "render/sprite.h"
#include "sim/catalog.h"
#include "sim/world.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { \
  if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
    exit(EXIT_FAILURE); \
  } \
} while (0)

static char root[] = RVN_TEST_TMP_DIR "/sprite-XXXXXX";
static char fixture_dir[sizeof root + sizeof "/art"];
static char second_root[sizeof root + sizeof "/art2"];
static char second_fixture_dir[sizeof root + sizeof "/art2/art"];
static char swap_a[sizeof root + sizeof "/swap_a"];
static char swap_b[sizeof root + sizeof "/swap_b"];
static char flaky_dir[sizeof root + sizeof "/flaky"];
static const char *const fixtures[] = {
  "sp_a.i2d", "sp_b.i2d", "sp_c.i2d", "oversize.i2d", "corrupt.i2d", "effect.i3d",
  "bad_rle.i2d", "reload.i2d", "inv_anim.i2d", "actor.i3d", "sp#lit.i2d"
};

static void fixture_path(char *path, size_t size, const char *dir, const char *name)
{
  int n = snprintf(path, size, "%s/%s", dir, name);
  CHECK(n >= 0 && (size_t)n < size);
}

static void cleanup(void)
{
  char path[sizeof second_fixture_dir + sizeof "/oversize.i2d"];
  for (size_t i = 0; i < sizeof fixtures / sizeof fixtures[0]; ++i) {
    fixture_path(path, sizeof path, fixture_dir, fixtures[i]);
    unlink(path);
  }
  if (second_fixture_dir[0]) {
    fixture_path(path, sizeof path, second_fixture_dir, fixtures[0]);
    unlink(path);
    fixture_path(path, sizeof path, second_fixture_dir, "reload.i2d");
    unlink(path);
    rmdir(second_fixture_dir);
  }
  if (second_root[0])
    rmdir(second_root);
  if (swap_b[0]) {
    fixture_path(path, sizeof path, swap_b, "swap.i2d");
    unlink(path);
    rmdir(swap_b);
  }
  if (swap_a[0])
    rmdir(swap_a);
  if (flaky_dir[0]) {
    fixture_path(path, sizeof path, flaky_dir, "flaky.i2d");
    unlink(path);
    fixture_path(path, sizeof path, flaky_dir, "healthy.i2d");
    unlink(path);
    rmdir(flaky_dir);
  }
  rmdir(fixture_dir);
  rmdir(root);
}

static void save_fixture(const char *dir, const char *name, const void *data, size_t size)
{
  char path[sizeof second_fixture_dir + sizeof "/oversize.i2d"];
  fixture_path(path, sizeof path, dir, name);
  FILE *f = fopen(path, "wb");
  CHECK(f);
  size_t written = fwrite(data, 1, size, f);
  int closed = fclose(f);
  CHECK(written == size && closed == 0);
}

static void put16(uint8_t *p, uint16_t value)
{
  p[0] = (uint8_t)value;
  p[1] = (uint8_t)(value >> 8);
}

static void put32(uint8_t *p, uint32_t value)
{
  put16(p, (uint16_t)value);
  put16(p + 2, (uint16_t)(value >> 16));
}

static void cgsr_header(uint8_t *p, uint16_t offsets, uint32_t extra,
                        uint32_t payload)
{
  memcpy(p, "CGSR", 4);
  put16(p + 4, offsets);
  put32(p + 8, payload);
  put32(p + 12, payload);
  put32(p + 16, extra);
}

static void bitmap_fixture(const char *dir, const char *name, unsigned w, unsigned h,
                           uint32_t flags, uint16_t color, int with_state)
{
  enum { HEADER = 20, STATE_TABLE = 84, BITMAP = 72 };
  uint8_t data[HEADER + STATE_TABLE + 4 + BITMAP + 8 * 8 * 2] = {0};
  unsigned extra = with_state ? STATE_TABLE : 0;
  unsigned pixel_bytes = w * h * 2;
  unsigned payload = BITMAP + pixel_bytes;
  CHECK(HEADER + extra + 4 + payload <= sizeof data);
  cgsr_header(data, 1, extra, payload);
  if (with_state) {
    uint8_t *state = data + HEADER + 8;
    put32(data + HEADER + 4, 1);
    put16(state + 0x2c, (uint16_t)w);
    put16(state + 0x2e, (uint16_t)h);
    put16(state + 0x30, 2);
    put16(state + 0x32, 3);
  }
  uint8_t *bm = data + HEADER + extra + 4;
  put32(bm, w);
  put32(bm + 4, h);
  put32(bm + 8, 7);
  put32(bm + 12, 9);
  put32(bm + 16, flags);
  put32(bm + 68, pixel_bytes);
  for (unsigned i = 0; i < w * h; ++i)
    put16(bm + BITMAP + i * 2, color);
  save_fixture(dir, name, data, (size_t)(bm - data) + payload);
}

static void make_selector_fixtures(void)
{
  enum { HEADER = 20, STATE_TABLE = 84, BITMAP = 72,
         IMAGE_BYTES = 4 * BITMAP + 2 * (6 * 6 + 2 * 2 + 2 * 2 + 4 * 3) };
  uint8_t images[HEADER + STATE_TABLE + 16 + IMAGE_BYTES] = {0};
  cgsr_header(images, 4, STATE_TABLE, IMAGE_BYTES);
  put32(images + HEADER + 4, 1);
  uint8_t *state = images + HEADER + 8;
  memcpy(state, "still", sizeof "still");
  put32(state + 0x24, 2);
  put16(state + 0x2a, 2);
  put16(state + 0x2c, 4);
  put16(state + 0x2e, 3);
  put16(state + 0x36, (uint16_t)-2);
  put16(state + 0x38, (uint16_t)-3);

  const uint32_t widths[] = {6, 2, 2, 4};
  const uint32_t heights[] = {6, 2, 2, 3};
  const uint16_t colors[] = {0x7fff, 0x7c00, 0x03e0, 0x001f};
  uint8_t *offsets = images + HEADER + STATE_TABLE;
  uint8_t *bitmaps = offsets + 16;
  uint32_t offset = 0;
  for (unsigned i = 0; i < 4; ++i) {
    uint8_t *bitmap = bitmaps + offset;
    uint32_t pixels = widths[i] * heights[i];
    put32(offsets + 4 * i, offset);
    put32(bitmap, widths[i]);
    put32(bitmap + 4, heights[i]);
    put32(bitmap + 16, RVN_BM_15BIT);
    put32(bitmap + 68, 2 * pixels);
    for (uint32_t j = 0; j < pixels; ++j)
      put16(bitmap + BITMAP + 2 * j, colors[i]);
    offset += BITMAP + 2 * pixels;
  }
  save_fixture(fixture_dir, "inv_anim.i2d", images, sizeof images);

  enum { VERTICES = 48, FACES = VERTICES + 8 + 4 * 32,
         MATERIAL = FACES + 2 * 6, MODEL_BYTES = MATERIAL + 80 };
  uint8_t model[HEADER + STATE_TABLE + MODEL_BYTES] = {0};
  cgsr_header(model, 0, STATE_TABLE, MODEL_BYTES);
  put32(model + HEADER + 4, 1);
  state = model + HEADER + 8;
  memcpy(state, "100:walk", sizeof "100:walk");
  put16(state + 0x2a, 4);
  put16(state + 0x2c, 16);
  put16(state + 0x2e, 24);
  put16(state + 0x30, 8);
  put16(state + 0x32, 20);
  uint8_t *data = model + HEADER + STATE_TABLE;
  put32(data, 1);
  put32(data + 4, 3);
  const uint32_t tables[] = {VERTICES, VERTICES, FACES, MATERIAL, MODEL_BYTES};
  const uint32_t counts[] = {4, 2, 1, 0, 0};
  for (unsigned i = 0; i < 5; ++i) {
    unsigned field = 8 + i * 8;
    put32(data + field, tables[i] - field);
    put32(data + field + 4, counts[i]);
  }
  const uint32_t one = UINT32_C(0x3f800000);
  for (unsigned i = 0; i < 4; ++i) {
    uint8_t *vertex = data + VERTICES + 8 + i * 32;
    put32(vertex, (i & 1u) ? one : 0);
    put32(vertex + 4, (i & 2u) ? one : 0);
    put32(vertex + 16, one);
  }
  const uint16_t indices[] = {0, 1, 2, 1, 3, 2};
  for (unsigned i = 0; i < 6; ++i)
    put16(data + FACES + i * 2, indices[i]);
  for (unsigned i = 0; i < 3; ++i)
    put32(data + MATERIAL + 4 + i * 4, one);
  save_fixture(fixture_dir, "actor.i3d", model, sizeof model);
  bitmap_fixture(fixture_dir, "sp#lit.i2d", 4, 4, RVN_BM_15BIT, 0x7c00, 0);
}

static void make_fixtures(void)
{
  bitmap_fixture(fixture_dir, fixtures[0], 4, 4, RVN_BM_15BIT, 0x7c00, 1);
  bitmap_fixture(fixture_dir, fixtures[1], 4, 4,
                 RVN_BM_ARGB4444 | RVN_BM_REG_CENTER, 0x803f, 0);
  bitmap_fixture(fixture_dir, fixtures[2], 4, 4, RVN_BM_15BIT, 0x03e0, 0);
  bitmap_fixture(fixture_dir, fixtures[3], 8, 8, RVN_BM_15BIT, 0x001f, 0);
  save_fixture(fixture_dir, fixtures[4], "CGSR", 4);

  enum { HEADER = 20, EXTRA = 8, PAYLOAD = 72 };
  uint8_t effect[HEADER + EXTRA + PAYLOAD] = {0};
  cgsr_header(effect, 0, EXTRA, PAYLOAD);
  put32(effect + HEADER + EXTRA + 4, 3);
  save_fixture(fixture_dir, fixtures[5], effect, sizeof effect);

  enum { BITMAP = 72, RLE_BYTES = 14 };
  uint8_t bad_rle[HEADER + 4 + BITMAP + RLE_BYTES] = {0};
  cgsr_header(bad_rle, 1, 0, BITMAP + RLE_BYTES);
  uint8_t *bm = bad_rle + HEADER + 4;
  put32(bm, 4);
  put32(bm + 4, 4);
  put32(bm + 16, RVN_BM_8BIT | RVN_BM_COMPRESSED);
  put32(bm + 68, RLE_BYTES);
  /* Escape bytes followed by an end-of-line before any pixels. */
  memcpy(bm + BITMAP, (const uint8_t[]){0xfe, 0xff, 0xfe, 0x00}, 4);
  struct rvn_cgsr parsed;
  rvn_cgsr_init(&parsed);
  uint8_t *rgba;
  uint32_t w, h;
  CHECK(rvn_cgsr_parse(bad_rle, sizeof bad_rle, &parsed) == RVN_CGSR_OK);
  CHECK(rvn_cgsr_validate_rgba(&parsed, 0) == RVN_CGSR_ERR_FORMAT);
  CHECK(rvn_cgsr_decode_rgba(&parsed, 0, &rgba, &w, &h) == RVN_CGSR_ERR_FORMAT);
  rvn_cgsr_free(&parsed);
  save_fixture(fixture_dir, fixtures[6], bad_rle, sizeof bad_rle);
}

static int same_sprite(struct rvn_sprite a, struct rvn_sprite b)
{
  return a.w == b.w && a.h == b.h && a.regx == b.regx &&
         a.regy == b.regy && a.rgba == b.rgba;
}

static int has_visible_pixel(struct rvn_sprite sprite)
{
  if (!sprite.rgba)
    return 0;
  for (size_t i = 0; i < (size_t)sprite.w * sprite.h; ++i) {
    if (sprite.rgba[4 * i + 3])
      return 1;
  }
  return 0;
}

static void test_selectors(void)
{
  enum { BUDGET = 4096 };
  struct rvn_vfs *vfs = malloc(sizeof *vfs);
  struct rvn_sprite_cache *cache = rvn_sprite_cache_create(BUDGET);
  CHECK(vfs && cache);
  rvn_vfs_init(vfs);
  CHECK(rvn_vfs_mount_dir(vfs, fixture_dir) == RVN_VFS_OK);
  rvn_sprite_cache_begin_frame(cache);

  char base[RVN_SPRITE_PATH_MAX];
  CHECK(rvn_sprite_vfs_base_path(vfs, "sp_a.i2d", base) == 0 &&
        strcmp(base, "sp_a.i2d") == 0);
  CHECK(rvn_sprite_vfs_base_path(vfs, "sp_a.i2d#0:0", base) == 0 &&
        strcmp(base, "sp_a.i2d") == 0);
  CHECK(rvn_sprite_vfs_base_path(vfs, "sp#lit.i2d", base) == 0 &&
        strcmp(base, "sp#lit.i2d") == 0);

  struct rvn_sprite sp, s0, s1;
  struct rvn_sprite_bound bound;
  const char *const malformed[] = {"#0", "sp_a.i2d#"};
  for (size_t i = 0; i < sizeof malformed / sizeof malformed[0]; ++i) {
    CHECK(rvn_sprite_vfs_base_path(vfs, malformed[i], base) == -1);
    CHECK(rvn_sprite_cache_get(cache, vfs, malformed[i], &sp) == RVN_SPRITE_ERR_FORMAT);
    CHECK(rvn_sprite_bound_probe(vfs, malformed[i], BUDGET, &bound) == RVN_SPRITE_OK &&
          bound.state == 2);
  }

  CHECK(rvn_sprite_cache_get(cache, vfs, "inv_anim.i2d", &sp) == RVN_SPRITE_OK);
  CHECK(sp.w == 4 && sp.h == 3 && sp.rgba &&
        memcmp(sp.rgba, (const uint8_t[]){0, 0, 255, 255}, 4) == 0);
  CHECK(rvn_sprite_cache_get(cache, vfs, "inv_anim.i2d#still:0", &s0) == RVN_SPRITE_OK);
  CHECK(s0.w == 2 && s0.h == 2 && s0.regx == 2 && s0.regy == 3 && s0.rgba &&
        memcmp(s0.rgba, (const uint8_t[]){255, 0, 0, 255}, 4) == 0);
  CHECK(rvn_sprite_cache_get(cache, vfs, "inv_anim.i2d#still:1", &s1) == RVN_SPRITE_OK);
  CHECK(s1.w == 2 && s1.h == 2 && s1.regx == 2 && s1.regy == 3 && s1.rgba &&
        memcmp(s1.rgba, (const uint8_t[]){0, 255, 0, 255}, 4) == 0);
  CHECK(s0.rgba != s1.rgba);
  CHECK(rvn_sprite_cache_get(cache, vfs, "inv_anim.i2d#still:0", &sp) == RVN_SPRITE_OK &&
        same_sprite(sp, s0));
  CHECK(rvn_sprite_cache_get(cache, vfs, "inv_anim.i2d#still:1", &sp) == RVN_SPRITE_OK &&
        same_sprite(sp, s1));

  const char *const frames[] = {"actor.i3d#walk:0", "actor.i3d#walk:2"};
  for (size_t i = 0; i < sizeof frames / sizeof frames[0]; ++i) {
    CHECK(rvn_sprite_probe_vfs(vfs, frames[i], &sp) == RVN_SPRITE_OK);
    CHECK(sp.w == 16 && sp.h == 24 && sp.regx == 8 && sp.regy == 20 && !sp.rgba);
    CHECK(rvn_sprite_bound_probe(vfs, frames[i], BUDGET, &bound) == RVN_SPRITE_OK);
    CHECK(bound.state == 1 && bound.w == 16 && bound.h == 24 &&
          bound.regx == 8 && bound.regy == 20);
    CHECK(rvn_sprite_cache_get(cache, vfs, frames[i], &sp) == RVN_SPRITE_OK);
    CHECK(sp.w == 16 && sp.h == 24 && sp.regx == 8 && sp.regy == 20 &&
          has_visible_pixel(sp));
  }

  /* Release pinned frame entries before loading the stand fallback under the 4096-byte budget. */
  rvn_sprite_cache_begin_frame(cache);
  CHECK(rvn_sprite_cache_get(cache, vfs, "inv_anim.i2d#nonexistent:0", &sp) ==
        RVN_SPRITE_ERR_FORMAT);
  CHECK(rvn_sprite_cache_get(cache, vfs, "actor.i3d#stand:0", &sp) == RVN_SPRITE_OK);
  CHECK(has_visible_pixel(sp));

  rvn_sprite_cache_destroy(cache);
  rvn_vfs_destroy(vfs);
  free(vfs);
}

static void test_cache(void)
{
  static const uint8_t red[] = {255, 0, 0, 255};
  static const uint8_t blue[] = {0, 51, 255, 136};
  static const uint8_t green[] = {0, 255, 0, 255};
  static const uint8_t cyan[] = {0, 255, 255, 255};
  static const struct {
    const char *path;
    enum rvn_sprite_err err;
  } negatives[] = {
    {"art/missing.i2d", RVN_SPRITE_ERR_VFS},
    {"art/corrupt.i2d", RVN_SPRITE_ERR_FORMAT},
    {"art/effect.i3d", RVN_SPRITE_ERR_UNSUPPORTED}
  };
  enum { BYTES = 4 * 4 * 4, BUDGET = 2 * BYTES };
  struct rvn_sprite_cache_stats before, after;
  struct rvn_sprite a, b, c, out;
  struct rvn_vfs *vfs = malloc(sizeof *vfs);
  CHECK(vfs);
  rvn_vfs_init(vfs);
  CHECK(rvn_vfs_mount_dir(vfs, root) == RVN_VFS_OK);
  CHECK(rvn_sprite_probe_vfs(vfs, "art/sp_a.i2d", &out) == RVN_SPRITE_OK);
  CHECK(out.w == 4 && out.h == 4 && out.regx == 2 && out.regy == 3 && out.rgba == NULL);
  CHECK(rvn_sprite_probe_vfs(vfs, "art/effect.i3d", &out) == RVN_SPRITE_ERR_UNSUPPORTED);
  CHECK(rvn_sprite_probe_vfs(vfs, "art/bad_rle.i2d", &out) == RVN_SPRITE_ERR_FORMAT);
  struct rvn_sprite_bound bound;
  CHECK(rvn_sprite_bound_probe(vfs, "art/sp_a.i2d", 0, &bound) == RVN_SPRITE_ERR_ARG);
  CHECK(rvn_sprite_bound_probe(vfs, "art/sp_a.i2d", BUDGET, &bound) == RVN_SPRITE_OK);
  CHECK(bound.state == 1 && bound.w == 4 && bound.h == 4 && bound.regx == 2 && bound.regy == 3);
  static const char *const fallback_paths[] = {
    "art/bad_rle.i2d", "art/oversize.i2d", "art/effect.i3d", "art/missing.i2d", "", NULL
  };
  for (size_t i = 0; i < sizeof fallback_paths / sizeof fallback_paths[0]; ++i) {
    CHECK(rvn_sprite_bound_probe(vfs, fallback_paths[i], BUDGET, &bound) == RVN_SPRITE_OK);
    CHECK(bound.state == 2);
  }
  char long_path[RVN_SPRITE_PATH_MAX + 8];
  memset(long_path, 'a', sizeof long_path - 1);
  long_path[sizeof long_path - 1] = '\0';
  CHECK(rvn_sprite_probe_vfs(vfs, long_path, &out) == RVN_SPRITE_ERR_ARG);
  CHECK(rvn_sprite_bound_probe(vfs, long_path, BUDGET, &bound) == RVN_SPRITE_OK &&
        bound.state == 2);
  CHECK(!rvn_sprite_cache_create(0));
  CHECK(!rvn_sprite_cache_create(RVN_SPRITE_MAX_BUDGET_BYTES + 1u));
  CHECK(strcmp(rvn_sprite_strerror(RVN_SPRITE_OK), "success") == 0);
  CHECK(strcmp(rvn_sprite_strerror((enum rvn_sprite_err)-1), "unknown sprite error") == 0);
  for (int err = RVN_SPRITE_ERR_ARG; err <= RVN_SPRITE_ERR_BUDGET; ++err)
    CHECK(strcmp(rvn_sprite_strerror((enum rvn_sprite_err)err), "unknown sprite error") != 0);

  struct rvn_sprite_cache *cache = rvn_sprite_cache_create(BUDGET);
  CHECK(cache);
  CHECK(rvn_sprite_cache_stats(NULL, &after) == -1);
  CHECK(rvn_sprite_cache_stats(cache, NULL) == -1);
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.budget_bytes == BUDGET && after.used_bytes == 0 && after.entries == 0 &&
        after.neg_entries == 0 && after.hits == 0 && after.misses == 0 && after.evictions == 0);

  rvn_sprite_cache_begin_frame(cache);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_a.i2d", &a) == RVN_SPRITE_OK);
  CHECK(a.w == 4 && a.h == 4 && a.regx == 2 && a.regy == 3);
  CHECK(a.rgba && memcmp(a.rgba, red, sizeof red) == 0);
  CHECK(rvn_sprite_cache_get(cache, vfs, "ART\\SP_A.I2D", &out) == RVN_SPRITE_OK);
  CHECK(same_sprite(a, out));
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.hits == 1 && after.misses == 1 && after.used_bytes == BYTES);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_b.i2d", &b) == RVN_SPRITE_OK);
  CHECK(b.w == 4 && b.h == 4 && b.regx == 2 && b.regy == 2);
  CHECK(b.rgba && memcmp(b.rgba, blue, sizeof blue) == 0);

  for (size_t i = 0; i < sizeof negatives / sizeof negatives[0]; ++i) {
    out = a;
    CHECK(rvn_sprite_cache_get(cache, vfs, negatives[i].path, &out) == negatives[i].err);
    CHECK(same_sprite(out, a));
    CHECK(rvn_sprite_cache_stats(cache, &before) == 0);
    CHECK(before.neg_entries == i + 1);
    CHECK(rvn_sprite_cache_get(cache, vfs, negatives[i].path, &out) == negatives[i].err);
    CHECK(same_sprite(out, a));
    CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
    CHECK(after.hits == before.hits + 1 && after.misses == before.misses);
  }

  CHECK(rvn_sprite_cache_stats(cache, &before) == 0);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_c.i2d", &out) == RVN_SPRITE_ERR_BUDGET);
  CHECK(same_sprite(out, a));
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.used_bytes == BUDGET && after.evictions == before.evictions &&
        after.entries == before.entries + 1 && after.neg_entries == before.neg_entries + 1);
  before = after;
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_c.i2d", &out) == RVN_SPRITE_ERR_BUDGET);
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.hits == before.hits + 1 && after.misses == before.misses);
  CHECK(memcmp(a.rgba + BYTES - 4, red, sizeof red) == 0);
  CHECK(memcmp(b.rgba + BYTES - 4, blue, sizeof blue) == 0);

  rvn_sprite_cache_begin_frame(cache);
  /* With both entries unpinned, an oversized sprite must still leave both resident. */
  CHECK(rvn_sprite_cache_stats(cache, &before) == 0);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/oversize.i2d", &out) == RVN_SPRITE_ERR_BUDGET);
  CHECK(out.rgba == a.rgba && same_sprite(out, a));
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.used_bytes == BUDGET && after.evictions == before.evictions &&
        after.entries == before.entries + 1 && after.neg_entries == before.neg_entries + 1);
  before = after;
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/oversize.i2d", &out) ==
        RVN_SPRITE_ERR_BUDGET);
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.hits == before.hits + 1 && after.misses == before.misses);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_c.i2d", &c) == RVN_SPRITE_OK);
  CHECK(c.w == 4 && c.h == 4 && c.regx == 7 && c.regy == 9);
  CHECK(c.rgba && memcmp(c.rgba, green, sizeof green) == 0);
  CHECK(rvn_sprite_cache_stats(cache, &before) == 0);
  CHECK(before.evictions == after.evictions + 1 && before.entries + 1 == after.entries &&
        before.neg_entries + 1 == after.neg_entries &&
        before.used_bytes == BUDGET && before.used_bytes <= before.budget_bytes);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_c.i2d", &out) == RVN_SPRITE_OK);
  CHECK(same_sprite(out, c));
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.hits == before.hits + 1 && after.misses == before.misses);
  before = after;
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_b.i2d", &out) == RVN_SPRITE_OK);
  CHECK(same_sprite(out, b));
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.hits == before.hits + 1 && after.misses == before.misses);
  before = after;
  out = c;
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_a.i2d", &out) == RVN_SPRITE_ERR_BUDGET);
  CHECK(same_sprite(out, c));
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.hits == before.hits && after.misses == before.misses + 1 && after.evictions == before.evictions);
  rvn_sprite_cache_destroy(cache);

  cache = rvn_sprite_cache_create(BUDGET);
  CHECK(cache);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_a.i2d", &a) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_b.i2d", &b) == RVN_SPRITE_OK);
  rvn_sprite_cache_begin_frame(cache);
  CHECK(rvn_sprite_cache_stats(cache, &before) == 0);
  CHECK(before.used_bytes == BUDGET);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/bad_rle.i2d", &out) == RVN_SPRITE_ERR_FORMAT);
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.evictions == before.evictions);
  before = after;
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_a.i2d", &out) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_b.i2d", &out) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.misses == before.misses && after.hits == before.hits + 2);
  rvn_sprite_cache_destroy(cache);

  cache = rvn_sprite_cache_create(BUDGET);
  CHECK(cache);

  rvn_sprite_cache_begin_frame(cache);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_a.i2d", &a) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_b.i2d", &b) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_c.i2d", &out) == RVN_SPRITE_ERR_BUDGET);

  /* The stationary view pins the same sprites again. */
  rvn_sprite_cache_begin_frame(cache);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_a.i2d", &a) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_b.i2d", &b) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_stats(cache, &before) == 0);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_c.i2d", &out) == RVN_SPRITE_ERR_BUDGET);
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.hits == before.hits + 1 && after.misses == before.misses);

  /* The camera moved away, so sp_a is now unpinned. */
  rvn_sprite_cache_begin_frame(cache);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_c.i2d", &c) == RVN_SPRITE_OK);
  rvn_sprite_cache_destroy(cache);

  struct rvn_sprite_cache *trim_cache = rvn_sprite_cache_create(BUDGET);
  CHECK(trim_cache);
  rvn_sprite_cache_begin_frame(trim_cache);
  CHECK(rvn_sprite_cache_get(trim_cache, vfs, "art/sp_a.i2d", &out) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_get(trim_cache, vfs, "art/sp_b.i2d", &out) == RVN_SPRITE_OK);
  rvn_sprite_cache_begin_frame(trim_cache);
  CHECK(rvn_sprite_cache_get(trim_cache, vfs, "art/sp_a.i2d", &out) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_stats(trim_cache, &before) == 0);
  CHECK(rvn_sprite_cache_peek(trim_cache, vfs, "art/sp_a.i2d", &out) == 1);
  CHECK(out.w == 4 && out.h == 4);
  CHECK(rvn_sprite_cache_peek(trim_cache, vfs, "art/sp_c.i2d", NULL) == 0);
  CHECK(rvn_sprite_cache_stats(trim_cache, &after) == 0);
  CHECK(after.hits == before.hits && after.misses == before.misses);
  CHECK(rvn_sprite_cache_trim(trim_cache, 0) == BYTES);
  CHECK(rvn_sprite_cache_peek(trim_cache, vfs, "art/sp_a.i2d", NULL) == 1);
  CHECK(rvn_sprite_cache_peek(trim_cache, vfs, "art/sp_b.i2d", NULL) == 0);
  CHECK(rvn_sprite_cache_get(trim_cache, vfs, "art/sp_b.i2d", &out) == RVN_SPRITE_OK);
  rvn_sprite_cache_begin_frame(trim_cache);
  /* Both entries are unpinned and peeking at the oldest preserves eviction order. */
  CHECK(rvn_sprite_cache_peek(trim_cache, vfs, "art/sp_a.i2d", NULL) == 1);
  CHECK(rvn_sprite_cache_trim(trim_cache, BYTES) == BYTES);
  CHECK(rvn_sprite_cache_peek(trim_cache, vfs, "art/sp_a.i2d", NULL) == 0);
  CHECK(rvn_sprite_cache_trim(trim_cache, 0) == 0);
  rvn_sprite_cache_destroy(trim_cache);

  cache = rvn_sprite_cache_create(4 * BYTES);
  CHECK(cache);
  rvn_sprite_cache_begin_frame(cache);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_a.i2d", &out) == RVN_SPRITE_OK);
  rvn_sprite_cache_begin_frame(cache);
  for (uint32_t i = 0; i < RVN_SPRITE_MAX_NEG_ENTRIES + 16u; ++i) {
    char pad[32];
    int pn = snprintf(pad, sizeof pad, "art/pad_%u.i2d", i);
    CHECK(pn > 0 && (size_t)pn < sizeof pad);
    CHECK(rvn_sprite_cache_get(cache, vfs, pad, &out) == RVN_SPRITE_ERR_VFS);
  }
  CHECK(rvn_sprite_cache_stats(cache, &before) == 0);
  CHECK(before.neg_entries == RVN_SPRITE_MAX_NEG_ENTRIES);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_a.i2d", &out) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.misses == before.misses && after.hits == before.hits + 1);
  /* The hit above re-pinned sp_a.i2d (64 B) for the current frame, leaving 192 B
   * unpinned, so 256 B art/oversize.i2d cannot fit and caches SPRITE_NEG_BUDGET. */
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/oversize.i2d", &out) == RVN_SPRITE_ERR_BUDGET);
  CHECK(rvn_sprite_cache_stats(cache, &before) == 0);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/oversize.i2d", &out) == RVN_SPRITE_ERR_BUDGET);
  CHECK(rvn_sprite_cache_stats(cache, &after) == 0);
  CHECK(after.hits == before.hits + 1 && after.misses == before.misses);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_b.i2d", &out) == RVN_SPRITE_OK);
  /* On the next frame sp_a and sp_b are unpinned, so 256 B art/oversize.i2d fits. */
  rvn_sprite_cache_begin_frame(cache);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/oversize.i2d", &out) == RVN_SPRITE_OK &&
        out.w == 8 && out.h == 8);
  rvn_sprite_cache_destroy(cache);

  fixture_path(second_root, sizeof second_root, root, "art2");
  CHECK(mkdir(second_root, 0700) == 0);
  fixture_path(second_fixture_dir, sizeof second_fixture_dir, second_root, "art");
  CHECK(mkdir(second_fixture_dir, 0700) == 0);
  bitmap_fixture(second_fixture_dir, fixtures[0], 4, 4, RVN_BM_15BIT, 0x03ff, 1);
  struct rvn_vfs *vfs2 = malloc(sizeof *vfs2);
  CHECK(vfs2);
  rvn_vfs_init(vfs2);
  CHECK(rvn_vfs_mount_dir(vfs2, second_root) == RVN_VFS_OK);
  cache = rvn_sprite_cache_create(4 * BYTES);
  CHECK(cache);
  rvn_sprite_cache_begin_frame(cache);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_a.i2d", &out) == RVN_SPRITE_OK);
  CHECK(out.rgba && memcmp(out.rgba, red, sizeof red) == 0);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_b.i2d", &b) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_get(cache, vfs2, "art/sp_a.i2d", &out) == RVN_SPRITE_OK);
  CHECK(out.rgba && memcmp(out.rgba, cyan, sizeof cyan) == 0);
  CHECK(rvn_sprite_cache_get(cache, vfs2, "art/sp_b.i2d", &out) == RVN_SPRITE_ERR_VFS);
  CHECK(rvn_sprite_cache_get(cache, vfs, "art/sp_b.i2d", &out) == RVN_SPRITE_OK);
  CHECK(same_sprite(out, b));
  rvn_sprite_cache_destroy(cache);
  rvn_vfs_destroy(vfs2);
  free(vfs2);
  rvn_vfs_destroy(vfs);
  free(vfs);
}

static const uint8_t *pixel(const struct rvn_frame *fb, unsigned x, unsigned y)
{
  return fb->px + ((size_t)y * fb->w + x) * 4;
}

static void test_render(void)
{
  enum { W = 32, H = 24, SX = W / 2, SY = H / 2, BYTES = W * H * 4 };
  static const uint8_t red[] = {255, 0, 0, 255};
  static const uint8_t blue[] = {0, 0, 255, 255};
  struct rvn_frame fb, background;
  struct rvn_scene scene;
  uint8_t rgba[8 * 8 * 4], near_rgba[4 * 4 * 4];

  CHECK(rvn_frame_alloc(&fb, W, H) == 0);
  CHECK(rvn_frame_alloc(&background, W, H) == 0);
  CHECK(rvn_scene_init(&scene, W, H, RVN_SCENE_PATTERN_WORLD) == 0);
  CHECK(rvn_scene_compose(&scene, &background) == 0);

  const uint8_t blend[] = {211, 95, 167, 0, 211, 95, 167, 128,
                           211, 95, 167, 255};
  struct rvn_world_sprite sprite = {.w = 3, .h = 1, .rgba = blend};
  scene.world.sprites = &sprite;
  scene.world.sprite_count = 1;
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  CHECK(memcmp(pixel(&fb, SX, SY), pixel(&background, SX, SY), 4) == 0);
  const uint8_t *dst = pixel(&background, SX + 1, SY);
  uint8_t mixed[4] = {0, 0, 0, 255};
  for (unsigned c = 0; c < 3; ++c)
    mixed[c] = (uint8_t)((blend[4 + c] * 128u + dst[c] * 127u + 127u) / 255u);
  CHECK(memcmp(pixel(&fb, SX + 1, SY), mixed, 4) == 0);
  CHECK(memcmp(pixel(&fb, SX + 2, SY), blend + 8, 4) == 0);

  for (size_t i = 0; i < sizeof rgba; i += 4)
    memcpy(rgba + i, red, 4);
  memcpy(rgba + 15 * 4, blue, 4);
  sprite = (struct rvn_world_sprite){.w = 4, .h = 4, .regx = 1, .regy = 2,
                                     .rgba = rgba};
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  CHECK(memcmp(pixel(&fb, SX - 1, SY - 2), red, 4) == 0);
  CHECK(memcmp(pixel(&fb, SX + 2, SY + 1), blue, 4) == 0);

  memcpy(rgba + 15 * 4, red, 4);
  sprite.regx = sprite.regy = 0;
  static const struct {
    int shift;
    unsigned side;
  } zoom[] = {{0, 4}, {1, 2}, {2, 1}};
  for (size_t i = 0; i < sizeof zoom / sizeof zoom[0]; ++i) {
    scene.world.zoom_shift = zoom[i].shift;
    CHECK(rvn_scene_compose(&scene, &fb) == 0);
    for (unsigned y = 0; y < H; ++y) {
      for (unsigned x = 0; x < W; ++x) {
        const uint8_t *expected = x >= SX && x < SX + zoom[i].side &&
                                  y >= SY && y < SY + zoom[i].side
                                  ? red : pixel(&background, x, y);
        CHECK(memcmp(pixel(&fb, x, y), expected, 4) == 0);
      }
    }
  }
  scene.world.zoom_shift = -1;
  CHECK(rvn_scene_compose(&scene, &fb) == -1);
  scene.world.zoom_shift = 9;
  CHECK(rvn_scene_compose(&scene, &fb) == -1);
  scene.world.zoom_shift = 0;

  /* Use guard bytes on both sides of the framebuffer and verify every pixel. */
  enum { GUARD = 64 };
  uint8_t guarded_bytes[BYTES + 2 * GUARD];
  struct rvn_frame guarded = {W, H, guarded_bytes + GUARD};
  static const struct {
    int x, y, z;
    unsigned x0, y0, x1, y1;
  } clip[] = {
    {-SX - 2, 0, (-SX - 2) / 2, 0, SY, 2, SY + 4},
    {0, 0, SY + 2, SX, 0, SX + 4, 2},
    {W - SX - 2, 0, (W - SX - 2) / 2, W - 2, SY, W, SY + 4},
    {0, 0, SY - H + 2, SX, H - 2, SX + 4, H},
    {-SX - 4, 0, 0, 0, 0, 0, 0}
  };
  for (size_t i = 0; i < sizeof clip / sizeof clip[0]; ++i) {
    sprite.x = clip[i].x;
    sprite.y = clip[i].y;
    sprite.z = clip[i].z;
    memset(guarded_bytes, 0xa5, sizeof guarded_bytes);
    CHECK(rvn_scene_compose(&scene, &guarded) == 0);
    for (size_t j = 0; j < GUARD; ++j) {
      CHECK(guarded_bytes[j] == 0xa5);
      CHECK(guarded_bytes[GUARD + BYTES + j] == 0xa5);
    }
    for (unsigned y = 0; y < H; ++y) {
      for (unsigned x = 0; x < W; ++x) {
        const uint8_t *expected = x >= clip[i].x0 && x < clip[i].x1 &&
                                  y >= clip[i].y0 && y < clip[i].y1
                                  ? red : pixel(&background, x, y);
        CHECK(memcmp(pixel(&guarded, x, y), expected, 4) == 0);
      }
    }
  }

  for (size_t i = 0; i < sizeof near_rgba; i += 4)
    memcpy(near_rgba + i, blue, 4);
  struct rvn_world_sprite unsorted[] = {
    {.x = 0, .y = 10, .z = 1, .w = 4, .h = 4, .rgba = near_rgba},
    {.x = 10, .y = 0, .w = 4, .h = 4, .rgba = rgba},
    {.x = 0, .y = 10, .w = 4, .h = 4, .rgba = rgba},
    {.x = 4, .y = 4, .w = 4, .h = 4, .rgba = near_rgba},
    {.w = 8, .h = 8, .rgba = rgba}
  };
  struct rvn_world_sprite prepared[sizeof unsorted / sizeof unsorted[0]];
  memcpy(prepared, unsorted, sizeof prepared);
  scene.world.sprite_count = sizeof prepared / sizeof prepared[0];
  CHECK(rvn_world_sprites_prepare(prepared, scene.world.sprite_count) == 0);
  CHECK(prepared[0].x == 0 && prepared[0].y == 0);
  CHECK(prepared[1].x == 4 && prepared[1].y == 4);
  CHECK(prepared[2].x == 10 && prepared[2].y == 0 && prepared[2].z == 0);
  CHECK(prepared[3].x == 0 && prepared[3].y == 10 && prepared[3].z == 0);
  CHECK(prepared[4].x == 0 && prepared[4].y == 10 && prepared[4].z == 1);
  scene.world.sprites = unsorted;
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  scene.world.sprites = prepared;
  CHECK(rvn_scene_compose(&scene, &background) == 0);
  CHECK(memcmp(fb.px, background.px, BYTES) == 0);
  CHECK(memcmp(pixel(&fb, SX, SY + 3), red, 4) == 0);
  CHECK(memcmp(pixel(&fb, SX, SY + 4), blue, 4) == 0);

  const struct rvn_world_sector_box sector = {0};
  const struct rvn_world_marker marker = {.x = 2, .y = 2, .class_id = 0x0c};
  const uint8_t sector_fill[] = {34, 48, 64, 255};
  const uint8_t cyan[] = {0, 255, 255, 255};
  scene.world.sectors = &sector;
  scene.world.sector_count = 1;
  scene.world.sprite_count = 0;
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  CHECK(memcmp(pixel(&fb, SX, SY + 2), sector_fill, 4) == 0);
  sprite = (struct rvn_world_sprite){.w = 4, .h = 4, .rgba = rgba};
  scene.world.sprites = &sprite;
  scene.world.sprite_count = 1;
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  CHECK(memcmp(pixel(&fb, SX, SY + 2), red, 4) == 0);
  scene.world.markers = &marker;
  scene.world.marker_count = 1;
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  CHECK(memcmp(pixel(&fb, SX, SY + 2), cyan, 4) == 0);
  CHECK(memcmp(pixel(&fb, SX + 2, SY + 2), red, 4) == 0);

  sprite.regx = 1;
  sprite.regy = 2;
  const struct rvn_world_marker mixed_markers[2] = {
      {.x = 2, .y = 2, .class_id = 0x0c},
      {.x = -2, .y = -2, .class_id = 0x0c},
  };
  scene.world.markers = mixed_markers;
  scene.world.marker_count = 2;
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  CHECK(memcmp(pixel(&fb, SX, SY - 2), red, 4) == 0);
  CHECK(memcmp(pixel(&fb, SX, SY + 1), cyan, 4) == 0);

  struct rvn_world_marker sorted_markers[2];
  memcpy(sorted_markers, mixed_markers, sizeof(sorted_markers));
  CHECK(rvn_world_view_prepare(NULL, NULL, sorted_markers, 2) == 0);
  scene.world.markers = sorted_markers;
  CHECK(rvn_scene_compose(&scene, &background) == 0);
  CHECK(memcmp(fb.px, background.px, BYTES) == 0);

  struct rvn_world_marker tie_marks[2] = {
    {.x = 1, .y = -1, .z = 0, .class_id = 0x0c},
    {.x = -1, .y = 1, .z = 0, .class_id = 0x0c}
  };
  CHECK(rvn_world_view_prepare(NULL, NULL, tie_marks, 2) == 0);
  CHECK(tie_marks[0].x == 1 && tie_marks[1].x == -1);
  const struct rvn_world_sprite tie_sp_hi = {
    .x = 1, .y = -1, .z = 0, .w = 4, .h = 4, .regx = 3, .regy = 1, .rgba = rgba
  };
  scene.world.sprites = &tie_sp_hi;
  scene.world.sprite_count = 1;
  scene.world.markers = &tie_marks[1];
  scene.world.marker_count = 1;
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  CHECK(memcmp(pixel(&fb, SX - 1, SY), cyan, 4) == 0);
  const struct rvn_world_sprite tie_sp_lo = {
    .x = -1, .y = 1, .z = 0, .w = 4, .h = 4, .regx = 0, .regy = 1, .rgba = rgba
  };
  scene.world.sprites = &tie_sp_lo;
  scene.world.sprite_count = 1;
  scene.world.markers = &tie_marks[0];
  scene.world.marker_count = 1;
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  CHECK(memcmp(pixel(&fb, SX + 1, SY), cyan, 4) == 0);
  scene.world.sprites = &sprite;
  scene.world.sprite_count = 1;

  sprite.regx = sprite.regy = 0;
  scene.world.markers = &marker;
  scene.world.marker_count = 1;

  scene.world.sprite_count = RVN_SCENE_MAX_WORLD_SPRITES + 1;
  CHECK(rvn_world_sprites_prepare(&sprite, scene.world.sprite_count) == -1);
  CHECK(rvn_scene_compose(&scene, &fb) != 0);
  scene.world.sprite_count = 1;
  sprite.rgba = NULL;
  CHECK(rvn_world_sprites_prepare(&sprite, 1) == -1);
  CHECK(rvn_scene_compose(&scene, &fb) != 0);
  sprite.rgba = rgba;
  sprite.w = 0;
  CHECK(rvn_world_sprites_prepare(&sprite, 1) == -1);
  CHECK(rvn_scene_compose(&scene, &fb) != 0);

  CHECK(rvn_scene_init(&scene, W, H, RVN_SCENE_PATTERN_TEST) == 0);
  scene.frame = 0x5a;
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  CHECK(rvn_scene_compose(&scene, &background) == 0);
  CHECK(memcmp(fb.px, background.px, BYTES) == 0);
  rvn_frame_free(&background);
  rvn_frame_free(&fb);
}

static void test_assembly(void)
{
  enum { W = 640, H = 480, SPRITE_BYTES = 4 * 4 * 4, BUDGET = SPRITE_BYTES * 2 };
  struct rvn_vfs *vfs = malloc(sizeof *vfs);
  CHECK(vfs);
  rvn_vfs_init(vfs);
  CHECK(rvn_vfs_mount_dir(vfs, root) == RVN_VFS_OK);

  const char *a = "art/sp_a.i2d", *b = "art/sp_b.i2d", *bad = "art/bad_rle.i2d";
  const char *c = "art/sp_c.i2d";
  struct rvn_sprite_bound bound_a, bound_b, bound_c, bound_bad;
  CHECK(rvn_sprite_bound_probe(vfs, a, BUDGET, &bound_a) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, b, BUDGET, &bound_b) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, c, BUDGET, &bound_c) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, bad, BUDGET, &bound_bad) == RVN_SPRITE_OK);
  CHECK(bound_a.state == 1 && bound_b.state == 1 && bound_c.state == 1 && bound_bad.state == 2);

  struct rvn_world_view view = { .cam_x = 0, .cam_y = 0, .zoom_shift = 0 };
  CHECK(rvn_world_sprite_overlaps_view(&view, W, H, 161, -160, 0,
                                      bound_a.w, bound_a.h, bound_a.regx, bound_a.regy) == 1);
  CHECK(rvn_world_marker_overlaps_view(&view, W, H, 161, -160, 0) == 0);
  CHECK(rvn_world_sprite_overlaps_view(&view, W, H, 0, 0, 239,
                                      bound_c.w, bound_c.h, bound_c.regx, bound_c.regy) == 0);
  CHECK(rvn_world_marker_overlaps_view(&view, W, H, 0, 0, 239) == 1);

  struct rvn_sprite_cache *cache = rvn_sprite_cache_create(BUDGET);
  CHECK(cache);
  const struct rvn_sprite_placement edges[] = {
    { .x = 161, .y = -160, .imagery = a, .bound = &bound_a },
    { .z = 239, .imagery = c, .bound = &bound_c }
  };
  struct rvn_world_sprite sprites[4];
  struct rvn_world_marker markers[4];
  uint32_t sp_count, mk_count;
  struct rvn_sprite_cache_stats stats;
  CHECK(rvn_sprite_assemble_frame(cache, vfs, &view, W, H, edges, 2,
                                  sprites, 2, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(sp_count == 1 && mk_count == 0);
  CHECK(sprites[0].x == 161 && sprites[0].y == -160);
  const uint32_t edge_sprite_count = sp_count;
  CHECK(rvn_sprite_cache_stats(cache, &stats) == 0);
  CHECK(stats.misses == 1);
  CHECK(rvn_sprite_assemble_frame(cache, vfs, &view, W, H, edges, 2,
                                  NULL, 0, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(sp_count == 0 && mk_count == 1 && markers[0].z == 239);

  struct rvn_frame fb;
  struct rvn_scene scene;
  CHECK(rvn_scene_init(&scene, W, H, RVN_SCENE_PATTERN_WORLD) == 0);
  CHECK(rvn_frame_alloc(&fb, W, H) == 0);
  scene.world = view;
  scene.world.sprites = sprites;
  scene.world.sprite_count = edge_sprite_count;
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  static const uint8_t red[] = { 255, 0, 0, 255 };
  CHECK(memcmp(pixel(&fb, 639, 237), red, 4) == 0);
  CHECK(memcmp(pixel(&fb, 639, 240), red, 4) == 0);
  CHECK(memcmp(pixel(&fb, 638, 237), red, 4) != 0);
  rvn_frame_free(&fb);

  const struct rvn_sprite_placement invalid[] = {
    { .imagery = bad, .bound = &bound_bad },
    { .x = -161, .y = 161, .imagery = bad, .bound = &bound_bad }
  };
  CHECK(rvn_sprite_assemble_frame(cache, vfs, &view, W, H, invalid, 2,
                                  sprites, 2, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(sp_count == 0 && mk_count == 1);
  CHECK(markers[0].x == 0 && markers[0].y == 0);

  const struct rvn_sprite_placement visible[] = {
    { .imagery = a, .bound = &bound_a },
    { .imagery = b, .bound = &bound_b }
  };
  rvn_sprite_cache_destroy(cache);
  cache = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(cache);
  CHECK(rvn_sprite_assemble_frame(cache, vfs, &view, W, H, visible, 2,
                                  sprites, 2, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(sp_count == 1 && mk_count == 1);
  CHECK(rvn_sprite_assemble_frame(cache, vfs, &view, W, H, visible, 1,
                                  NULL, 0, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(sp_count == 0 && mk_count == 1);

  const int zoom_shifts[] = { 2, 8 };
  for (size_t i = 0; i < sizeof zoom_shifts / sizeof zoom_shifts[0]; ++i) {
    view.zoom_shift = zoom_shifts[i];
    CHECK(rvn_sprite_assemble_frame(cache, vfs, &view, W, H, visible, 1,
                                    sprites, 2, &sp_count, markers, 2, &mk_count) == 0);
    CHECK(sp_count == 1 && mk_count == 0);
  }

  struct rvn_sprite_bound lazy_far = {0}, lazy_near = {0};
  const struct rvn_sprite_placement lazy[] = {
    { .x = 50000, .y = 0, .imagery = a, .bound = &lazy_far },
    { .x = 161, .y = -160, .imagery = a, .bound = &lazy_near }
  };
  view.zoom_shift = 0;
  CHECK(rvn_sprite_assemble_frame(cache, vfs, &view, W, H, lazy, 2,
                                  sprites, 2, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(lazy_far.state == 0 && lazy_near.state == 1);
  CHECK(sp_count == 1 && mk_count == 0);

  struct rvn_sprite_cache *cold = rvn_sprite_cache_create(BUDGET);
  CHECK(cold);
  struct rvn_sprite_bound lazy_cold = {0};
  const struct rvn_sprite_placement cold_item = {
    .x = 161, .y = -160, .imagery = a, .bound = &lazy_cold
  };
  view.zoom_shift = 0;
  CHECK(rvn_sprite_assemble_frame(cold, vfs, &view, W, H, &cold_item, 1,
                                  sprites, 2, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(lazy_cold.state == 1 && sp_count == 1 && mk_count == 0);
  CHECK(rvn_sprite_cache_stats(cold, &stats) == 0);
  CHECK(stats.misses == 1 && stats.hits == 1);
  rvn_sprite_cache_destroy(cold);
  struct rvn_sprite_cache *capped = rvn_sprite_cache_create(BUDGET);
  CHECK(capped);
  struct rvn_sprite_bound lazy_capped = {0};
  const struct rvn_sprite_placement cap_item = { .imagery = a, .bound = &lazy_capped };
  CHECK(rvn_sprite_assemble_frame(capped, vfs, &view, W, H, &cap_item, 1,
                                  NULL, 0, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(lazy_capped.state == 1 && sp_count == 0 && mk_count == 1);
  CHECK(rvn_sprite_cache_stats(capped, &stats) == 0 && stats.misses == 0 && stats.used_bytes == 0);
  rvn_sprite_cache_destroy(capped);

  struct rvn_sprite_bound b_null = {0}, b_empty = {0};
  const struct rvn_sprite_placement null_or_empty[] = {
    { .imagery = NULL, .bound = &b_null },
    { .imagery = "", .bound = &b_empty }
  };
  CHECK(rvn_sprite_assemble_frame(cache, vfs, &view, W, H, null_or_empty, 2,
                                  sprites, 2, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(sp_count == 0 && mk_count == 2);

  struct rvn_sprite_cache *fair = rvn_sprite_cache_create(BUDGET);
  CHECK(fair);
  char missing_paths[70][32];
  struct rvn_sprite_bound missing_bounds[70] = {{0}};
  struct rvn_sprite_bound lazy_starve = {0};
  struct rvn_sprite_placement flood[71];
  struct rvn_world_marker fair_markers[71];
  for (size_t i = 0; i < 70; ++i) {
    snprintf(missing_paths[i], sizeof missing_paths[i], "missing_%02zu.i2d", i);
    flood[i] = (struct rvn_sprite_placement){
      .imagery = missing_paths[i], .bound = &missing_bounds[i]
    };
  }
  flood[70] = (struct rvn_sprite_placement){
    .x = 161, .y = -160, .imagery = a, .bound = &lazy_starve
  };
  CHECK(rvn_sprite_assemble_frame(fair, vfs, &view, W, H, flood, 71,
                                  sprites, 2, &sp_count, fair_markers, 71, &mk_count) == 0);
  CHECK(lazy_starve.state == 1 && sp_count == 1 && missing_bounds[63].state == 0 && mk_count == 70);
  CHECK(rvn_sprite_assemble_frame(fair, vfs, &view, W, H, flood, 71,
                                  sprites, 2, &sp_count, fair_markers, 71, &mk_count) == 0);
  CHECK(missing_bounds[69].state == 2 && sp_count == 1 && mk_count == 70);
  rvn_sprite_cache_destroy(fair);

  struct rvn_sprite_cache *tight = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(tight);
  struct rvn_sprite_bound bound_over = {0}, bound_fit = {0};
  CHECK(rvn_sprite_bound_probe(vfs, "art/oversize.i2d", RVN_SPRITE_DEFAULT_BUDGET_BYTES,
                               &bound_over) == RVN_SPRITE_OK && bound_over.state == 1);
  CHECK(rvn_sprite_bound_probe(vfs, a, SPRITE_BYTES, &bound_fit) == RVN_SPRITE_OK &&
        bound_fit.state == 1);
  const struct rvn_sprite_placement blocked_first[2] = {
    { .imagery = "art/oversize.i2d", .bound = &bound_over },
    { .imagery = a, .bound = &bound_fit }
  };
  CHECK(rvn_sprite_assemble_frame(tight, vfs, &view, W, H, blocked_first, 2,
                                  sprites, 1, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(sp_count == 1 && mk_count == 1);
  rvn_sprite_cache_destroy(tight);

  struct rvn_sprite_cache *shared_cap = rvn_sprite_cache_create(BUDGET);
  CHECK(shared_cap);
  struct rvn_sprite_bound bound_sa = {0}, bound_sb = {0};
  const struct rvn_sprite_placement shared_items[3] = {
    { .x = 1, .imagery = a, .bound = &bound_sa },
    { .x = 2, .imagery = a, .bound = &bound_sa },
    { .x = 3, .imagery = b, .bound = &bound_sb }
  };
  CHECK(rvn_sprite_assemble_frame(shared_cap, vfs, &view, W, H, shared_items, 3,
                                  sprites, 2, &sp_count, markers, 3, &mk_count) == 0);
  CHECK(sp_count == 2 && sprites[0].x == 1 && sprites[1].x == 2 && mk_count == 1);
  CHECK(bound_sa.state == 1 && bound_sb.state == 1);
  CHECK(rvn_sprite_cache_peek(shared_cap, vfs, a, NULL) == 1 &&
        rvn_sprite_cache_peek(shared_cap, vfs, b, NULL) == 0);
  CHECK(rvn_sprite_cache_stats(shared_cap, &stats) == 0 &&
        stats.entries == 1 && stats.misses == 1);
  rvn_sprite_cache_destroy(shared_cap);

  struct rvn_sprite_cache *shared_cap_distinct = rvn_sprite_cache_create(BUDGET);
  CHECK(shared_cap_distinct);
  struct rvn_sprite_bound bound_sa0 = {0}, bound_sa1 = {0}, bound_sb2 = {0};
  const struct rvn_sprite_placement shared_distinct_items[3] = {
    { .x = 1, .imagery = a, .bound = &bound_sa0 },
    { .x = 2, .imagery = a, .bound = &bound_sa1 },
    { .x = 3, .imagery = b, .bound = &bound_sb2 }
  };
  CHECK(rvn_sprite_assemble_frame(shared_cap_distinct, vfs, &view, W, H, shared_distinct_items, 3,
                                  sprites, 2, &sp_count, markers, 3, &mk_count) == 0);
  CHECK(sp_count == 2 && sprites[0].x == 1 && sprites[1].x == 2 && mk_count == 1);
  CHECK(bound_sa0.state == 1 && bound_sa1.state == 1 && bound_sb2.state == 1);
  CHECK(rvn_sprite_cache_peek(shared_cap_distinct, vfs, a, NULL) == 1 &&
        rvn_sprite_cache_peek(shared_cap_distinct, vfs, b, NULL) == 0);
  CHECK(rvn_sprite_cache_stats(shared_cap_distinct, &stats) == 0 &&
        stats.entries == 1 && stats.misses == 1);
  rvn_sprite_cache_destroy(shared_cap_distinct);

  struct rvn_sprite_cache *cache_async = rvn_sprite_cache_create(BUDGET);
  CHECK(cache_async);
  struct rvn_sprite_bound bound_a0 = {0}, bound_a1 = {0};
  const struct rvn_sprite_placement async_items[2] = {
    { .imagery = b, .bound = &bound_a0 },
    { .x = 161, .y = -160, .imagery = a, .bound = &bound_a1 }
  };
  struct rvn_sprite_prefetch_req reqs[4];
  uint32_t req_count = 0;
  CHECK(rvn_sprite_cache_prepare_frame(cache_async, vfs, &view, W, H,
                                       async_items, 2, 2) == 0);
  CHECK(rvn_sprite_assemble_resident(cache_async, vfs, &view, W, H, async_items, 2,
                                     sprites, 2, &sp_count, markers, 2, &mk_count,
                                     reqs, 4, &req_count) == 0);
  CHECK(sp_count == 0 && mk_count == 1 && req_count == 2);
  CHECK(reqs[0].want_pixels == 0 && reqs[1].want_pixels == 0);
  CHECK(reqs[0].pixel_bytes == 0 && reqs[1].pixel_bytes == 0);
  CHECK(rvn_sprite_cache_stats(cache_async, &stats) == 0 && stats.misses == 0);

  for (uint32_t r = 0; r < req_count; ++r) {
    struct rvn_sprite_decoded dec;
    rvn_sprite_decode_vfs(vfs, reqs[r].path, BUDGET, reqs[r].want_pixels, &dec);
    CHECK(rvn_sprite_cache_adopt(cache_async, vfs, reqs[r].path, reqs[r].bound, &dec) == 0);
    CHECK(dec.sprite.rgba == NULL);
  }
  CHECK(bound_a0.state == 1 && bound_a1.state == 1);
  CHECK(rvn_sprite_cache_stats(cache_async, &stats) == 0 && stats.used_bytes == 0);

  CHECK(rvn_sprite_cache_prepare_frame(cache_async, vfs, &view, W, H,
                                       async_items, 2, 2) == 0);
  CHECK(rvn_sprite_assemble_resident(cache_async, vfs, &view, W, H, async_items, 2,
                                     sprites, 2, &sp_count, markers, 2, &mk_count,
                                     reqs, 4, &req_count) == 0);
  CHECK(req_count == 2 && reqs[0].want_pixels == 1 && reqs[1].want_pixels == 1);
  CHECK(reqs[0].pixel_bytes == SPRITE_BYTES && reqs[1].pixel_bytes == SPRITE_BYTES);
  for (uint32_t r = 0; r < req_count; ++r) {
    struct rvn_sprite_decoded dec;
    rvn_sprite_decode_vfs(vfs, reqs[r].path, BUDGET, reqs[r].want_pixels, &dec);
    CHECK(rvn_sprite_cache_adopt(cache_async, vfs, reqs[r].path, reqs[r].bound, &dec) == 0);
    CHECK(dec.sprite.rgba == NULL);
  }

  CHECK(rvn_sprite_cache_prepare_frame(cache_async, vfs, &view, W, H,
                                       async_items, 2, 2) == 0);
  CHECK(rvn_sprite_assemble_resident(cache_async, vfs, &view, W, H, async_items, 2,
                                     sprites, 2, &sp_count, markers, 2, &mk_count,
                                     reqs, 4, &req_count) == 0);
  CHECK(sp_count == 2 && mk_count == 0 && req_count == 0);

  struct rvn_sprite_bound bound_bad_async = {0};
  struct rvn_sprite_decoded dec_bad;
  rvn_sprite_decode_vfs(vfs, bad, BUDGET, 1, &dec_bad);
  CHECK(rvn_sprite_cache_adopt(cache_async, vfs, bad, &bound_bad_async, &dec_bad) == 0);
  CHECK(bound_bad_async.state == 2 && dec_bad.sprite.rgba == NULL);
  rvn_sprite_cache_destroy(cache_async);

  struct rvn_sprite_cache *tight_async = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(tight_async);
  struct rvn_sprite_bound bound_ta = {0}, bound_tb = {0};
  CHECK(rvn_sprite_bound_probe(vfs, a, SPRITE_BYTES, &bound_ta) == RVN_SPRITE_OK &&
        bound_ta.state == 1);
  CHECK(rvn_sprite_bound_probe(vfs, b, SPRITE_BYTES, &bound_tb) == RVN_SPRITE_OK &&
        bound_tb.state == 1);
  const struct rvn_sprite_placement tight_items[] = {
    { .imagery = a, .bound = &bound_ta },
    { .imagery = b, .bound = &bound_tb }
  };
  for (size_t i = 0; i < sizeof tight_items / sizeof tight_items[0]; ++i) {
    struct rvn_sprite_decoded dec;
    CHECK(rvn_sprite_cache_prepare_frame(tight_async, vfs, &view, W, H,
                                         &tight_items[i], 1, 2) == 0);
    rvn_sprite_decode_vfs(vfs, tight_items[i].imagery, SPRITE_BYTES, 1, &dec);
    CHECK(rvn_sprite_cache_adopt(tight_async, vfs, tight_items[i].imagery,
                                 tight_items[i].bound, &dec) == 0);
    CHECK(rvn_sprite_assemble_resident(tight_async, vfs, &view, W, H, &tight_items[i], 1,
                                       sprites, 2, &sp_count, markers, 2, &mk_count,
                                       reqs, 4, &req_count) == 0);
    CHECK(sp_count == 1 && mk_count == 0 && req_count == 0);
  }
  rvn_sprite_cache_destroy(tight_async);

  struct rvn_sprite_cache *stationary_async = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(stationary_async);
  const struct rvn_sprite_placement stationary_items[2] = {
    { .imagery = a, .bound = &bound_ta },
    { .imagery = b, .bound = &bound_tb }
  };
  struct rvn_sprite_decoded dec_ta, dec_tb;
  CHECK(rvn_sprite_cache_prepare_frame(stationary_async, vfs, &view, W, H,
                                       stationary_items, 2, 2) == 0);
  rvn_sprite_decode_vfs(vfs, a, SPRITE_BYTES, 1, &dec_ta);
  CHECK(rvn_sprite_cache_adopt(stationary_async, vfs, a, &bound_ta, &dec_ta) == 0);
  CHECK(rvn_sprite_assemble_resident(stationary_async, vfs, &view, W, H,
                                    stationary_items, 2, sprites, 2, &sp_count,
                                    markers, 2, &mk_count, reqs, 4, &req_count) == 0);
  CHECK(sp_count == 1 && mk_count == 1 && req_count == 0);

  CHECK(rvn_sprite_cache_prepare_frame(stationary_async, vfs, &view, W, H,
                                       stationary_items, 2, 2) == 0);
  rvn_sprite_decode_vfs(vfs, b, SPRITE_BYTES, 1, &dec_tb);
  CHECK(rvn_sprite_cache_adopt(stationary_async, vfs, b, &bound_tb, &dec_tb) == 0);
  CHECK(dec_tb.sprite.rgba == NULL);
  CHECK(rvn_sprite_assemble_resident(stationary_async, vfs, &view, W, H,
                                    stationary_items, 2, sprites, 2, &sp_count,
                                    markers, 2, &mk_count, reqs, 4, &req_count) == 0);
  CHECK(sp_count == 1 && mk_count == 1 && req_count == 0);
  rvn_sprite_cache_destroy(stationary_async);

  struct rvn_sprite rev_out = {0}, peek_out = {0};
  struct rvn_sprite_cache *rev_async = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(rev_async);
  struct rvn_sprite_bound rev_ba = {0}, rev_bb = {0};
  CHECK(rvn_sprite_bound_probe(vfs, a, SPRITE_BYTES, &rev_ba) == RVN_SPRITE_OK &&
        rev_ba.state == 1);
  CHECK(rvn_sprite_bound_probe(vfs, b, SPRITE_BYTES, &rev_bb) == RVN_SPRITE_OK &&
        rev_bb.state == 1);
  rvn_sprite_cache_begin_frame(rev_async);
  CHECK(rvn_sprite_cache_get(rev_async, vfs, b, &rev_out) == RVN_SPRITE_OK);
  const struct rvn_sprite_placement rev_items[2] = {
    { .x = 1, .imagery = a, .bound = &rev_ba },
    { .x = 2, .imagery = b, .bound = &rev_bb }
  };
  CHECK(rvn_sprite_cache_prepare_frame(rev_async, vfs, &view, W, H,
                                       rev_items, 2, 2) == 0);
  CHECK(rvn_sprite_assemble_resident(rev_async, vfs, &view, W, H, rev_items, 2,
                                    sprites, 2, &sp_count, markers, 2, &mk_count,
                                    reqs, 4, &req_count) == 0);
  CHECK(sp_count == 1 && sprites[0].x == 2 && mk_count == 1 &&
        req_count == 1 && reqs[0].want_pixels == 1 && strcmp(reqs[0].path, a) == 0);

  struct rvn_sprite_decoded dec_ra;
  CHECK(rvn_sprite_cache_prepare_frame(rev_async, vfs, &view, W, H,
                                       rev_items, 2, 2) == 0);
  rvn_sprite_decode_vfs(vfs, a, SPRITE_BYTES, 1, &dec_ra);
  CHECK(rvn_sprite_cache_adopt(rev_async, vfs, a, &rev_ba, &dec_ra) == 0);
  CHECK(rvn_sprite_assemble_resident(rev_async, vfs, &view, W, H, rev_items, 2,
                                    sprites, 2, &sp_count, markers, 2, &mk_count,
                                    reqs, 4, &req_count) == 0);
  CHECK(dec_ra.sprite.rgba == NULL);
  CHECK(sp_count == 1 && sprites[0].x == 1 && mk_count == 1 && req_count == 0);
  rvn_sprite_cache_destroy(rev_async);

  struct rvn_sprite_cache *rev_sync = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(rev_sync);
  rvn_sprite_cache_begin_frame(rev_sync);
  CHECK(rvn_sprite_cache_get(rev_sync, vfs, b, &rev_out) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_assemble_frame(rev_sync, vfs, &view, W, H, rev_items, 2,
                                  sprites, 2, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(sp_count == 1 && sprites[0].x == 1 && mk_count == 1);
  CHECK(rvn_sprite_cache_peek(rev_sync, vfs, a, NULL) == 1 &&
        rvn_sprite_cache_peek(rev_sync, vfs, b, NULL) == 0);
  rvn_sprite_cache_destroy(rev_sync);

  struct rvn_sprite_cache *adopt_res = rvn_sprite_cache_create(BUDGET);
  CHECK(adopt_res);
  rvn_sprite_cache_begin_frame(adopt_res);
  CHECK(rvn_sprite_cache_get(adopt_res, vfs, a, &rev_out) == RVN_SPRITE_OK);
  struct rvn_sprite_bound bound_res = {0};
  struct rvn_sprite_decoded dec_diff_b = {
    .path = "art/sp_a.i2d",
    .err = RVN_SPRITE_OK,
    .vfs = vfs,
    .vfs_mounts = vfs->mount_count,
    .sprite = { .w = 8, .h = 8, .regx = 0, .regy = 0 }
  };
  CHECK(rvn_sprite_cache_adopt(adopt_res, vfs, a, &bound_res, &dec_diff_b) == 0);
  CHECK(bound_res.state == 1 && bound_res.w == rev_out.w && bound_res.h == rev_out.h &&
        bound_res.regx == rev_out.regx && bound_res.regy == rev_out.regy);

  uint8_t *diff_px = calloc(1, 256);
  CHECK(diff_px);
  struct rvn_sprite_decoded dec_diff_p = {
    .path = "art/sp_a.i2d",
    .err = RVN_SPRITE_OK,
    .want_pixels = 1,
    .vfs = vfs,
    .vfs_mounts = vfs->mount_count,
    .sprite = { .w = 8, .h = 8, .regx = 0, .regy = 0, .rgba = diff_px },
    .bytes = 256
  };
  CHECK(rvn_sprite_cache_adopt(adopt_res, vfs, a, &bound_res, &dec_diff_p) == 0);
  CHECK(dec_diff_p.sprite.rgba == NULL && dec_diff_p.bytes == 0);
  CHECK(bound_res.state == 1 && bound_res.w == rev_out.w && bound_res.h == rev_out.h &&
        bound_res.regx == rev_out.regx && bound_res.regy == rev_out.regy);
  CHECK(rvn_sprite_cache_peek(adopt_res, vfs, a, &peek_out) == 1 &&
        peek_out.w == rev_out.w && peek_out.h == rev_out.h);
  rvn_sprite_cache_destroy(adopt_res);

  struct rvn_sprite_cache *cap_order_async = rvn_sprite_cache_create(BUDGET);
  CHECK(cap_order_async);
  const struct rvn_sprite_placement cap_items[3] = {
    { .x = 1, .imagery = a, .bound = &bound_ta },
    { .x = 2, .imagery = b, .bound = &bound_tb },
    { .x = 3, .imagery = c, .bound = &bound_c }
  };
  struct rvn_sprite_decoded dec_cap_b, dec_cap_a;
  CHECK(rvn_sprite_cache_prepare_frame(cap_order_async, vfs, &view, W, H,
                                       cap_items, 3, 1) == 0);
  rvn_sprite_decode_vfs(vfs, b, BUDGET, 1, &dec_cap_b);
  CHECK(rvn_sprite_cache_adopt(cap_order_async, vfs, b, &bound_tb, &dec_cap_b) == 0);
  CHECK(rvn_sprite_assemble_resident(cap_order_async, vfs, &view, W, H,
                                     cap_items, 3, sprites, 1, &sp_count,
                                     markers, 2, &mk_count, reqs, 4, &req_count) == 0);
  CHECK(sp_count == 1 && sprites[0].x == 2 && mk_count == 2);
  CHECK(req_count == 1 && reqs[0].want_pixels == 1 && strcmp(reqs[0].path, a) == 0);

  CHECK(rvn_sprite_cache_prepare_frame(cap_order_async, vfs, &view, W, H,
                                       cap_items, 3, 1) == 0);
  rvn_sprite_decode_vfs(vfs, a, BUDGET, 1, &dec_cap_a);
  CHECK(rvn_sprite_cache_adopt(cap_order_async, vfs, a, &bound_ta, &dec_cap_a) == 0);
  CHECK(rvn_sprite_assemble_resident(cap_order_async, vfs, &view, W, H,
                                     cap_items, 3, sprites, 1, &sp_count,
                                     markers, 2, &mk_count, reqs, 4, &req_count) == 0);
  CHECK(sp_count == 1 && sprites[0].x == 1 && mk_count == 2 && req_count == 0);
  rvn_sprite_cache_destroy(cap_order_async);

  bitmap_fixture(fixture_dir, "reload.i2d", 4, 4, RVN_BM_15BIT, 0x7c00, 1);
  struct rvn_vfs *reload_vfs = malloc(sizeof *reload_vfs);
  CHECK(reload_vfs);
  rvn_vfs_init(reload_vfs);
  CHECK(rvn_vfs_mount_dir(reload_vfs, root) == RVN_VFS_OK);
  struct rvn_sprite_bound bound_reload = {0};
  CHECK(rvn_sprite_bound_probe(reload_vfs, "art/reload.i2d", BUDGET,
                               &bound_reload) == RVN_SPRITE_OK);
  CHECK(bound_reload.state == 1 && bound_reload.w == 4 && bound_reload.h == 4 &&
        bound_reload.regx == 2 && bound_reload.regy == 3);
  struct rvn_sprite_bound bound_reload_async = bound_reload;
  struct rvn_sprite_bound bound_stale = bound_reload_async;
  struct rvn_sprite_decoded stale_dec;
  rvn_sprite_decode_vfs(reload_vfs, "art/reload.i2d", RVN_SPRITE_DEFAULT_BUDGET_BYTES, 1,
                        &stale_dec);
  CHECK(stale_dec.err == RVN_SPRITE_OK && stale_dec.sprite.rgba != NULL);
  bitmap_fixture(second_fixture_dir, "reload.i2d", 8, 8, RVN_BM_15BIT, 0x001f, 0);
  CHECK(rvn_vfs_mount_dir(reload_vfs, second_root) == RVN_VFS_OK);
  struct rvn_sprite_cache *reload_cache =
      rvn_sprite_cache_create(RVN_SPRITE_DEFAULT_BUDGET_BYTES);
  CHECK(reload_cache);
  struct rvn_sprite_placement reload_item = {
    .x = 163, .y = -162, .imagery = "art/reload.i2d", .bound = &bound_reload
  };
  CHECK(rvn_sprite_assemble_frame(reload_cache, reload_vfs, &view, W, H, &reload_item, 1,
                                   sprites, 1, &sp_count, markers, 1, &mk_count) == 0);
  CHECK(sp_count == 1 && mk_count == 0);
  CHECK(bound_reload.state == 1 && bound_reload.w == 8 && bound_reload.h == 8 &&
        bound_reload.regx == 7 && bound_reload.regy == 9 &&
        bound_reload.vfs_mounts == reload_vfs->mount_count);
  rvn_sprite_cache_destroy(reload_cache);

  struct rvn_sprite_cache *reload_async_cache =
      rvn_sprite_cache_create(RVN_SPRITE_DEFAULT_BUDGET_BYTES);
  CHECK(reload_async_cache);
  CHECK(rvn_sprite_cache_adopt(reload_async_cache, reload_vfs, "art/reload.i2d",
                               &bound_stale, &stale_dec) == 0);
  CHECK(stale_dec.sprite.rgba == NULL && bound_stale.state == 0);
  CHECK(rvn_sprite_cache_stats(reload_async_cache, &stats) == 0 &&
        stats.used_bytes == 0 && stats.entries == 0);
  struct rvn_sprite_placement async_reload_item = {
    .x = 163, .y = -162, .imagery = "art/reload.i2d", .bound = &bound_reload_async
  };
  CHECK(rvn_sprite_cache_prepare_frame(reload_async_cache, reload_vfs, &view, W, H,
                                       &async_reload_item, 1, 1) == 0);
  CHECK(rvn_sprite_assemble_resident(reload_async_cache, reload_vfs, &view, W, H,
                                     &async_reload_item, 1, sprites, 1, &sp_count,
                                     markers, 1, &mk_count, reqs, 4, &req_count) == 0);
  CHECK(sp_count == 0 && mk_count == 0 && req_count == 1 && reqs[0].want_pixels == 0);
  struct rvn_sprite_decoded dec_ra1, dec_ra2;
  rvn_sprite_decode_vfs(reload_vfs, reqs[0].path, RVN_SPRITE_DEFAULT_BUDGET_BYTES,
                        reqs[0].want_pixels, &dec_ra1);
  CHECK(rvn_sprite_cache_adopt(reload_async_cache, reload_vfs, reqs[0].path,
                               reqs[0].bound, &dec_ra1) == 0);
  CHECK(bound_reload_async.state == 1 && bound_reload_async.w == 8 &&
        bound_reload_async.vfs_mounts == reload_vfs->mount_count);
  CHECK(rvn_sprite_cache_prepare_frame(reload_async_cache, reload_vfs, &view, W, H,
                                       &async_reload_item, 1, 1) == 0);
  CHECK(rvn_sprite_assemble_resident(reload_async_cache, reload_vfs, &view, W, H,
                                     &async_reload_item, 1, sprites, 1, &sp_count,
                                     markers, 1, &mk_count, reqs, 4, &req_count) == 0);
  CHECK(req_count == 1 && reqs[0].want_pixels == 1);
  rvn_sprite_decode_vfs(reload_vfs, reqs[0].path, RVN_SPRITE_DEFAULT_BUDGET_BYTES,
                        reqs[0].want_pixels, &dec_ra2);
  CHECK(rvn_sprite_cache_adopt(reload_async_cache, reload_vfs, reqs[0].path,
                               reqs[0].bound, &dec_ra2) == 0);
  CHECK(rvn_sprite_cache_prepare_frame(reload_async_cache, reload_vfs, &view, W, H,
                                       &async_reload_item, 1, 1) == 0);
  CHECK(rvn_sprite_assemble_resident(reload_async_cache, reload_vfs, &view, W, H,
                                     &async_reload_item, 1, sprites, 1, &sp_count,
                                     markers, 1, &mk_count, reqs, 4, &req_count) == 0);
  CHECK(sp_count == 1 && mk_count == 0 && req_count == 0);
  rvn_sprite_cache_destroy(reload_async_cache);

  struct rvn_sprite_cache *small_reload = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(small_reload);
  struct rvn_sprite_bound bound_perm = {
    .state = 1, .w = 4, .h = 4, .regx = 2, .regy = 3,
    .vfs = reload_vfs, .vfs_mounts = reload_vfs->mount_count,
    .path = "art/reload.i2d"
  };
  struct rvn_sprite_placement perm_item = {
    .imagery = "art/reload.i2d", .bound = &bound_perm
  };
  CHECK(rvn_sprite_assemble_frame(small_reload, reload_vfs, &view, W, H, &perm_item, 1,
                                  sprites, 1, &sp_count, markers, 1, &mk_count) == 0);
  CHECK(bound_perm.state == 2 && sp_count == 0 && mk_count == 1);
  perm_item.z = 239;
  CHECK(rvn_sprite_assemble_frame(small_reload, reload_vfs, &view, W, H, &perm_item, 1,
                                  sprites, 1, &sp_count, markers, 1, &mk_count) == 0);
  CHECK(sp_count == 0 && mk_count == 1);
  rvn_sprite_cache_destroy(small_reload);

  struct rvn_sprite_cache *over_off = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(over_off);
  struct rvn_sprite_bound bound_over_off = {0};
  CHECK(rvn_sprite_bound_probe(vfs, "art/oversize.i2d", RVN_SPRITE_DEFAULT_BUDGET_BYTES,
                               &bound_over_off) == RVN_SPRITE_OK && bound_over_off.state == 1);
  CHECK(rvn_world_sprite_overlaps_view(&view, W, H, 0, 0, 239, bound_over_off.w,
                                       bound_over_off.h, bound_over_off.regx,
                                       bound_over_off.regy) == 0);
  CHECK(rvn_world_marker_overlaps_view(&view, W, H, 0, 0, 239) == 1);
  const struct rvn_sprite_placement over_off_item = {
    .z = 239, .imagery = "art/oversize.i2d", .bound = &bound_over_off
  };
  CHECK(rvn_sprite_assemble_frame(over_off, vfs, &view, W, H, &over_off_item, 1,
                                  sprites, 1, &sp_count, markers, 1, &mk_count) == 0);
  CHECK(bound_over_off.state == 2 && sp_count == 0 && mk_count == 1);
  rvn_sprite_cache_destroy(over_off);

  struct rvn_sprite_cache *nc = rvn_sprite_cache_create(BUDGET);
  CHECK(nc);
  rvn_sprite_cache_begin_frame(nc);
  struct rvn_sprite_bound bound_nc = {0};
  struct rvn_sprite_cache_stats nc_st;
  struct rvn_sprite_decoded dec_nc_fail = {
    .path = "art/sp_a.i2d",
    .err = RVN_SPRITE_ERR_FORMAT, .vfs = vfs, .vfs_mounts = vfs->mount_count
  };
  CHECK(rvn_sprite_cache_adopt(nc, vfs, a, &bound_nc, &dec_nc_fail) == 0);
  CHECK(bound_nc.state == 2);
  CHECK(rvn_sprite_cache_stats(nc, &nc_st) == 0 && nc_st.neg_entries == 1);

  struct rvn_sprite_decoded dec_nc_ok;
  rvn_sprite_decode_vfs(vfs, a, BUDGET, 0, &dec_nc_ok);
  CHECK(rvn_sprite_cache_adopt(nc, vfs, a, &bound_nc, &dec_nc_ok) == 0);
  CHECK(bound_nc.state == 1);
  CHECK(rvn_sprite_cache_stats(nc, &nc_st) == 0 && nc_st.neg_entries == 0);

  rvn_sprite_cache_begin_frame(nc);
  const struct rvn_sprite_placement nc_item = { .z = 239, .imagery = a, .bound = &bound_nc };
  CHECK(rvn_sprite_cache_prepare_frame(nc, vfs, &view, W, H, &nc_item, 1, 1) == 0);
  CHECK(rvn_sprite_assemble_resident(nc, vfs, &view, W, H, &nc_item, 1,
                                     sprites, 1, &sp_count, markers, 1, &mk_count,
                                     reqs, 4, &req_count) == 0);
  CHECK(req_count == 1 && reqs[0].want_pixels == 1);
  rvn_sprite_cache_destroy(nc);

  fixture_path(swap_a, sizeof swap_a, root, "swap_a");
  CHECK(mkdir(swap_a, 0700) == 0);
  fixture_path(swap_b, sizeof swap_b, root, "swap_b");
  CHECK(mkdir(swap_b, 0700) == 0);
  bitmap_fixture(swap_b, "swap.i2d", 4, 4, RVN_BM_15BIT, 0x03e0, 1);

  struct rvn_vfs *vfs_a = calloc(1, sizeof *vfs_a);
  struct rvn_vfs *vfs_b = calloc(1, sizeof *vfs_b);
  CHECK(vfs_a && vfs_b);
  rvn_vfs_init(vfs_a);
  rvn_vfs_init(vfs_b);
  CHECK(rvn_vfs_mount_dir(vfs_a, swap_a) == RVN_VFS_OK);
  CHECK(rvn_vfs_mount_dir(vfs_b, swap_b) == RVN_VFS_OK);
  CHECK(vfs_a->mount_count == 1 && vfs_b->mount_count == 1);

  struct rvn_sprite_cache *swap_cache = rvn_sprite_cache_create(BUDGET);
  CHECK(swap_cache);
  struct rvn_sprite_bound bound_swap = {0};
  const struct rvn_sprite_placement swap_item = {
    .z = 239, .imagery = "swap.i2d", .bound = &bound_swap
  };
  CHECK(rvn_sprite_assemble_frame(swap_cache, vfs_a, &view, W, H, &swap_item, 1,
                                  sprites, 1, &sp_count, markers, 1, &mk_count) == 0);
  CHECK(sp_count == 0 && mk_count == 1 && bound_swap.state == 2 &&
        bound_swap.vfs == vfs_a && bound_swap.vfs_mounts == 1);
  CHECK(rvn_sprite_assemble_frame(swap_cache, vfs_b, &view, W, H, &swap_item, 1,
                                  sprites, 1, &sp_count, markers, 1, &mk_count) == 0);
  CHECK(sp_count == 1 && mk_count == 0 && bound_swap.state == 1 &&
        bound_swap.vfs == vfs_b && bound_swap.vfs_mounts == 1);

  struct rvn_sprite_decoded dec_swap;
  rvn_sprite_decode_vfs(vfs_b, "swap.i2d", BUDGET, 1, &dec_swap);
  CHECK(dec_swap.err == RVN_SPRITE_OK && dec_swap.vfs == vfs_b);
  CHECK(rvn_sprite_cache_adopt(swap_cache, vfs_a, "swap.i2d", &bound_swap, &dec_swap) == 0);
  CHECK(dec_swap.sprite.rgba == NULL && bound_swap.state == 0 &&
        rvn_sprite_cache_peek(swap_cache, vfs_a, "swap.i2d", NULL) == 0);
  rvn_sprite_cache_destroy(swap_cache);
  rvn_vfs_destroy(vfs_a);
  free(vfs_a);
  rvn_vfs_destroy(vfs_b);
  free(vfs_b);

  struct rvn_sprite_cache *prep_unprobed = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(prep_unprobed);
  rvn_sprite_cache_begin_frame(prep_unprobed);
  CHECK(rvn_sprite_cache_get(prep_unprobed, vfs, a, &rev_out) == RVN_SPRITE_OK);
  struct rvn_sprite_bound b_unprobed = {0}, b_pu_b = {0};
  CHECK(rvn_sprite_bound_probe(vfs, b, SPRITE_BYTES, &b_pu_b) == RVN_SPRITE_OK &&
        b_pu_b.state == 1);
  const struct rvn_sprite_placement pu_items[2] = {
    { .x = 1, .imagery = a, .bound = &b_unprobed },
    { .x = 2, .imagery = b, .bound = &b_pu_b }
  };
  CHECK(rvn_sprite_cache_prepare_frame(prep_unprobed, vfs, &view, W, H, pu_items, 2, 2) == 0);
  struct rvn_sprite_decoded dec_pu_b;
  rvn_sprite_decode_vfs(vfs, b, SPRITE_BYTES, 1, &dec_pu_b);
  CHECK(rvn_sprite_cache_adopt(prep_unprobed, vfs, b, &b_pu_b, &dec_pu_b) == 0);
  CHECK(rvn_sprite_assemble_resident(prep_unprobed, vfs, &view, W, H, pu_items, 2,
                                     sprites, 2, &sp_count, markers, 2, &mk_count,
                                     reqs, 4, &req_count) == 0);
  CHECK(b_unprobed.state == 1 && rvn_sprite_cache_peek(prep_unprobed, vfs, a, NULL) == 1 &&
        rvn_sprite_cache_peek(prep_unprobed, vfs, b, NULL) == 0 &&
        sp_count == 1 && sprites[0].x == 1 && mk_count == 1);
  rvn_sprite_cache_destroy(prep_unprobed);

  struct rvn_sprite_cache *edge_starve = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(edge_starve);
  struct rvn_sprite_bound bound_edge = {0}, bound_m1 = {0}, bound_m2 = {0};
  CHECK(rvn_sprite_bound_probe(vfs, a, SPRITE_BYTES, &bound_edge) == RVN_SPRITE_OK &&
        bound_edge.state == 1);
  CHECK(rvn_sprite_bound_probe(vfs, b, SPRITE_BYTES, &bound_m1) == RVN_SPRITE_OK &&
        bound_m1.state == 1);
  CHECK(rvn_sprite_bound_probe(vfs, c, SPRITE_BYTES, &bound_m2) == RVN_SPRITE_OK &&
        bound_m2.state == 1);
  rvn_sprite_cache_begin_frame(edge_starve);
  CHECK(rvn_sprite_cache_get(edge_starve, vfs, c, &rev_out) == RVN_SPRITE_OK);
  const struct rvn_sprite_placement edge_items[3] = {
    { .x = 161, .y = -160, .imagery = a, .bound = &bound_edge },
    { .x = 1, .imagery = b, .bound = &bound_m1 },
    { .x = 2, .imagery = c, .bound = &bound_m2 }
  };
  CHECK(rvn_sprite_assemble_frame(edge_starve, vfs, &view, W, H, edge_items, 3,
                                  sprites, 3, &sp_count, markers, 3, &mk_count) == 0);
  CHECK(sp_count == 1 && sprites[0].x == 161 && sprites[0].y == -160 && mk_count == 2);
  CHECK(rvn_sprite_cache_peek(edge_starve, vfs, a, NULL) == 1 &&
        rvn_sprite_cache_peek(edge_starve, vfs, b, NULL) == 0 &&
        rvn_sprite_cache_peek(edge_starve, vfs, c, NULL) == 0);
  struct rvn_sprite_cache_stats edge_st1 = {0}, edge_st2 = {0};
  CHECK(rvn_sprite_cache_stats(edge_starve, &edge_st1) == 0);
  CHECK(rvn_sprite_assemble_frame(edge_starve, vfs, &view, W, H, edge_items, 3,
                                  sprites, 3, &sp_count, markers, 3, &mk_count) == 0);
  CHECK(sp_count == 1 && sprites[0].x == 161 && mk_count == 2);
  CHECK(rvn_sprite_cache_stats(edge_starve, &edge_st2) == 0 &&
        edge_st2.evictions == edge_st1.evictions);
  rvn_sprite_cache_destroy(edge_starve);

  struct rvn_sprite_bound bound_grow = {0}, bound_grow2 = {0};
  CHECK(rvn_sprite_bound_probe(vfs, "art/oversize.i2d", SPRITE_BYTES, &bound_grow) == RVN_SPRITE_OK &&
        bound_grow.state == 2 && bound_grow.fail_budget >= SPRITE_BYTES);
  CHECK(rvn_sprite_bound_probe(vfs, "art/oversize.i2d", RVN_SPRITE_DEFAULT_BUDGET_BYTES,
                               &bound_grow2) == RVN_SPRITE_OK && bound_grow2.state == 1);
  struct rvn_sprite_cache *small_grow = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(small_grow);
  const struct rvn_sprite_placement grow_item2 = {
    .z = 0, .imagery = "art/oversize.i2d", .bound = &bound_grow2
  };
  CHECK(rvn_sprite_assemble_frame(small_grow, vfs, &view, W, H, &grow_item2, 1,
                                  sprites, 1, &sp_count, markers, 1, &mk_count) == 0);
  CHECK(sp_count == 0 && mk_count == 1 && bound_grow2.state == 2 &&
        bound_grow2.fail_budget >= SPRITE_BYTES);
  struct rvn_sprite_cache *big_grow = rvn_sprite_cache_create(RVN_SPRITE_DEFAULT_BUDGET_BYTES);
  CHECK(big_grow);
  const struct rvn_sprite_placement grow_item1 = {
    .z = 0, .imagery = "art/oversize.i2d", .bound = &bound_grow
  };
  CHECK(rvn_sprite_assemble_frame(big_grow, vfs, &view, W, H, &grow_item1, 1,
                                  sprites, 1, &sp_count, markers, 1, &mk_count) == 0);
  CHECK(sp_count == 1 && mk_count == 0 && bound_grow.state == 1 && bound_grow.fail_budget == 0);
  CHECK(rvn_sprite_assemble_frame(big_grow, vfs, &view, W, H, &grow_item2, 1,
                                  sprites, 1, &sp_count, markers, 1, &mk_count) == 0);
  CHECK(sp_count == 1 && mk_count == 0 && bound_grow2.state == 1 && bound_grow2.fail_budget == 0);
  rvn_sprite_cache_destroy(small_grow);
  rvn_sprite_cache_destroy(big_grow);
  struct rvn_sprite_cache *adopt_small_b =
      rvn_sprite_cache_create(RVN_SPRITE_DEFAULT_BUDGET_BYTES);
  CHECK(adopt_small_b);
  struct rvn_sprite_decoded dec_small_b;
  rvn_sprite_decode_vfs(vfs, "art/oversize.i2d", SPRITE_BYTES, 1, &dec_small_b);
  CHECK(dec_small_b.err == RVN_SPRITE_ERR_BUDGET && dec_small_b.budget_bytes == SPRITE_BYTES);
  struct rvn_sprite_bound bound_small_b = {0};
  CHECK(rvn_sprite_cache_adopt(adopt_small_b, vfs, "art/oversize.i2d",
                               &bound_small_b, &dec_small_b) == 0);
  CHECK(bound_small_b.state == 0);
  CHECK(rvn_sprite_cache_stats(adopt_small_b, &stats) == 0 && stats.neg_entries == 0);
  rvn_sprite_cache_begin_frame(adopt_small_b);
  CHECK(rvn_sprite_cache_get(adopt_small_b, vfs, "art/oversize.i2d", &rev_out) == RVN_SPRITE_OK &&
        rev_out.w == 8 && rev_out.h == 8);
  rvn_sprite_cache_destroy(adopt_small_b);

  CHECK(snprintf(flaky_dir, sizeof flaky_dir, "%s/flaky", root) < (int)sizeof flaky_dir);
  CHECK(mkdir(flaky_dir, 0700) == 0);
  bitmap_fixture(flaky_dir, "flaky.i2d", 4, 4, RVN_BM_15BIT, 0x7c00, 1);
  bitmap_fixture(flaky_dir, "healthy.i2d", 4, 4, RVN_BM_15BIT, 0x03e0, 0);
  struct rvn_vfs *flaky_vfs = calloc(1, sizeof *flaky_vfs);
  CHECK(flaky_vfs);
  rvn_vfs_init(flaky_vfs);
  CHECK(rvn_vfs_mount_dir(flaky_vfs, flaky_dir) == RVN_VFS_OK);
  struct rvn_sprite_bound bound_flaky = {0}, bound_healthy = {0};
  CHECK(rvn_sprite_bound_probe(flaky_vfs, "flaky.i2d", SPRITE_BYTES, &bound_flaky) == RVN_SPRITE_OK &&
        bound_flaky.state == 1);
  CHECK(rvn_sprite_bound_probe(flaky_vfs, "healthy.i2d", SPRITE_BYTES, &bound_healthy) == RVN_SPRITE_OK &&
        bound_healthy.state == 1);
  char flaky_path[sizeof flaky_dir + sizeof "/flaky.i2d"];
  fixture_path(flaky_path, sizeof flaky_path, flaky_dir, "flaky.i2d");
  FILE *flaky_f = fopen(flaky_path, "ab");
  CHECK(flaky_f);
  CHECK(fputc(0, flaky_f) == 0);
  CHECK(fclose(flaky_f) == 0);
  struct rvn_sprite_cache *flaky_cache = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(flaky_cache);
  const struct rvn_sprite_placement flaky_items[2] = {
    { .x = 161, .y = -160, .imagery = "flaky.i2d", .bound = &bound_flaky },
    { .x = 1, .imagery = "healthy.i2d", .bound = &bound_healthy }
  };
  CHECK(rvn_sprite_assemble_frame(flaky_cache, flaky_vfs, &view, W, H, flaky_items, 2,
                                  sprites, 2, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(sp_count == 1 && sprites[0].x == 1 && mk_count == 0 && bound_flaky.state == 2);
  CHECK(rvn_sprite_cache_peek(flaky_cache, flaky_vfs, "healthy.i2d", NULL) == 1 &&
        rvn_sprite_cache_peek(flaky_cache, flaky_vfs, "flaky.i2d", NULL) == 0);
  CHECK(rvn_sprite_cache_stats(flaky_cache, &stats) == 0);
  const uint64_t misses_after_0 = stats.misses;
  CHECK(rvn_sprite_assemble_frame(flaky_cache, flaky_vfs, &view, W, H, flaky_items, 2,
                                  sprites, 2, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(sp_count == 1);
  CHECK(rvn_sprite_cache_stats(flaky_cache, &stats) == 0 &&
        stats.misses == misses_after_0 && stats.evictions == 0);
  rvn_sprite_cache_destroy(flaky_cache);

  struct rvn_sprite_bound bound_flaky_res = {
    .state = 1, .w = 4, .h = 4, .vfs = flaky_vfs, .vfs_mounts = flaky_vfs->mount_count,
    .path = "flaky.i2d"
  };
  const struct rvn_sprite_placement stale_items[2] = {
    { .x = 161, .y = -160, .imagery = "flaky.i2d", .bound = &bound_flaky_res },
    { .x = 1, .imagery = "healthy.i2d", .bound = &bound_healthy }
  };
  struct rvn_sprite_decoded flaky_dec;
  rvn_sprite_decode_vfs(flaky_vfs, "flaky.i2d", SPRITE_BYTES, 1, &flaky_dec);
  CHECK(flaky_dec.err == RVN_SPRITE_ERR_VFS && flaky_dec.transient == 0);
  struct rvn_sprite_cache *flaky_stale = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(flaky_stale);
  CHECK(rvn_sprite_cache_get(flaky_stale, flaky_vfs, "healthy.i2d", &rev_out) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_prepare_frame(flaky_stale, flaky_vfs, &view, W, H,
                                       stale_items, 2, 2) == 0);
  CHECK(rvn_sprite_cache_adopt(flaky_stale, flaky_vfs, "flaky.i2d",
                               &bound_flaky_res, &flaky_dec) == 0);
  CHECK(bound_flaky_res.state == 2);
  for (int frame = 0; frame < 2; ++frame) {
    CHECK(rvn_sprite_cache_prepare_frame(flaky_stale, flaky_vfs, &view, W, H,
                                         stale_items, 2, 2) == 0);
    CHECK(rvn_sprite_assemble_resident(flaky_stale, flaky_vfs, &view, W, H,
                                       stale_items, 2, sprites, 2, &sp_count,
                                       markers, 2, &mk_count, reqs, 4, &req_count) == 0);
    CHECK(sp_count == 1 && sprites[0].x == 1 && req_count == 0);
    CHECK(rvn_sprite_cache_stats(flaky_stale, &stats) == 0 && stats.evictions == 0);
  }
  bitmap_fixture(flaky_dir, "flaky.i2d", 4, 4, RVN_BM_15BIT, 0x7c00, 1);
  CHECK(rvn_vfs_mount_dir(flaky_vfs, flaky_dir) == RVN_VFS_OK);
  CHECK(rvn_sprite_bound_probe(flaky_vfs, "flaky.i2d", SPRITE_BYTES, &bound_flaky) == RVN_SPRITE_OK &&
        bound_flaky.state == 1);
  rvn_sprite_cache_begin_frame(flaky_stale);
  CHECK(rvn_sprite_cache_get(flaky_stale, flaky_vfs, "flaky.i2d", &rev_out) == RVN_SPRITE_OK);
  rvn_sprite_cache_destroy(flaky_stale);
  rvn_vfs_destroy(flaky_vfs);
  free(flaky_vfs);

  struct rvn_sprite_bound bound_async_a = {0}, bound_async_b = {0};
  CHECK(rvn_sprite_bound_probe(vfs, a, SPRITE_BYTES, &bound_async_a) == RVN_SPRITE_OK &&
        bound_async_a.state == 1);
  CHECK(rvn_sprite_bound_probe(vfs, b, SPRITE_BYTES, &bound_async_b) == RVN_SPRITE_OK &&
        bound_async_b.state == 1);
  const struct rvn_sprite_placement transient_items[2] = {
    { .x = 161, .y = -160, .imagery = a, .bound = &bound_async_a },
    { .x = 1, .imagery = b, .bound = &bound_async_b }
  };
  struct rvn_sprite_cache *flaky_async = rvn_sprite_cache_create(SPRITE_BYTES);
  CHECK(flaky_async);
  CHECK(rvn_sprite_cache_get(flaky_async, vfs, b, &rev_out) == RVN_SPRITE_OK);
  int have_oom_dec = 0;
  for (int frame = 0; frame < 4; ++frame) {
    CHECK(rvn_sprite_cache_prepare_frame(flaky_async, vfs, &view, W, H,
                                         transient_items, 2, 2) == 0);
    int adopted_this_frame = 0;
    if (have_oom_dec) {
      struct rvn_sprite_decoded oom_dec = {
        .path = "art/sp_a.i2d",
        .err = RVN_SPRITE_ERR_OOM, .transient = 1, .want_pixels = 1,
        .vfs = vfs, .vfs_mounts = vfs->mount_count, .budget_bytes = SPRITE_BYTES
      };
      CHECK(rvn_sprite_cache_adopt(flaky_async, vfs, a, &bound_async_a, &oom_dec) == 0);
      have_oom_dec = 0;
      adopted_this_frame = 1;
    }
    CHECK(rvn_sprite_assemble_resident(flaky_async, vfs, &view, W, H,
                                       transient_items, 2, sprites, 2, &sp_count,
                                       markers, 2, &mk_count, reqs, 4, &req_count) == 0);
    CHECK(sp_count == 1 && sprites[0].x == 1 && mk_count == 0);
    CHECK(rvn_sprite_cache_peek(flaky_async, vfs, b, NULL) == 1 &&
          rvn_sprite_cache_peek(flaky_async, vfs, a, NULL) == 0);
    CHECK(rvn_sprite_cache_stats(flaky_async, &stats) == 0 && stats.evictions == 0);
    if (adopted_this_frame) {
      CHECK(req_count == 0);
    } else {
      CHECK(req_count == 1 && reqs[0].want_pixels == 1 && strcmp(reqs[0].path, a) == 0);
      have_oom_dec = 1;
    }
  }
  rvn_sprite_cache_destroy(flaky_async);

  struct rvn_sprite_cache *draw_cap_cache = rvn_sprite_cache_create(BUDGET);
  CHECK(draw_cap_cache);
  struct rvn_sprite_bound bound_dc_a = {0}, bound_dc_b = {0};
  CHECK(rvn_sprite_bound_probe(vfs, a, BUDGET, &bound_dc_a) == RVN_SPRITE_OK &&
        bound_dc_a.state == 1);
  CHECK(rvn_sprite_bound_probe(vfs, b, BUDGET, &bound_dc_b) == RVN_SPRITE_OK &&
        bound_dc_b.state == 1);
  CHECK(rvn_sprite_cache_get(draw_cap_cache, vfs, b, &rev_out) == RVN_SPRITE_OK);
  const struct rvn_sprite_placement dc_items[2] = {
    { .imagery = a, .bound = &bound_dc_a },
    { .imagery = b, .bound = &bound_dc_b }
  };
  CHECK(rvn_sprite_cache_prepare_frame(draw_cap_cache, vfs, &view, W, H, dc_items, 2, 1) == 0);
  CHECK(rvn_sprite_cache_trim(draw_cap_cache, 0) == 0);
  CHECK(rvn_sprite_cache_get(draw_cap_cache, vfs, b, &rev_out) == RVN_SPRITE_OK);
  const struct rvn_sprite_placement dc_dup_items[3] = {
    { .imagery = a, .bound = &bound_dc_a },
    { .imagery = a, .bound = &bound_dc_a },
    { .imagery = b, .bound = &bound_dc_b }
  };
  CHECK(rvn_sprite_cache_prepare_frame(draw_cap_cache, vfs, &view, W, H, dc_dup_items, 3, 2) == 0);
  CHECK(rvn_sprite_cache_trim(draw_cap_cache, 0) == 0);
  rvn_sprite_cache_destroy(draw_cap_cache);

  CHECK(rvn_sprite_cache_repin_frame(NULL, vfs, &view, W, H, NULL, 0, 0) == -1);
  struct rvn_sprite_cache *repin_cache = rvn_sprite_cache_create(256);
  CHECK(repin_cache);
  struct rvn_sprite_bound bound_rp_a = {0}, bound_rp_over = {0}, bound_rp_b = {0};
  CHECK(rvn_sprite_bound_probe(vfs, a, 256, &bound_rp_a) == RVN_SPRITE_OK &&
        bound_rp_a.state == 1);
  CHECK(rvn_sprite_bound_probe(vfs, "art/oversize.i2d", 256, &bound_rp_over) == RVN_SPRITE_OK &&
        bound_rp_over.state == 1);
  CHECK(rvn_sprite_bound_probe(vfs, b, 256, &bound_rp_b) == RVN_SPRITE_OK &&
        bound_rp_b.state == 1);
  CHECK(rvn_sprite_cache_get(repin_cache, vfs, b, &rev_out) == RVN_SPRITE_OK);
  const struct rvn_sprite_placement rp_items[3] = {
    { .imagery = a, .bound = &bound_rp_a },
    { .z = 0, .imagery = "art/oversize.i2d", .bound = &bound_rp_over },
    { .imagery = b, .bound = &bound_rp_b }
  };
  CHECK(rvn_sprite_cache_prepare_frame(repin_cache, vfs, &view, W, H, rp_items, 3, 4) == 0);
  struct rvn_sprite_decoded rp_defer = {
    .path = "art/sp_a.i2d",
    .err = RVN_SPRITE_ERR_OOM, .transient = 1, .want_pixels = 1,
    .vfs = vfs, .vfs_mounts = vfs->mount_count, .budget_bytes = 256
  };
  CHECK(rvn_sprite_cache_adopt(repin_cache, vfs, a, &bound_rp_a, &rp_defer) == 0);
  CHECK(rvn_sprite_assemble_resident(repin_cache, vfs, &view, W, H, rp_items, 3,
                                     sprites, 4, &sp_count, markers, 4, &mk_count,
                                     reqs, 4, &req_count) == 0);
  CHECK(sp_count == 1 && req_count == 1 && reqs[0].bound == &bound_rp_over &&
        reqs[0].want_pixels == 1 && reqs[0].pixel_bytes == 256);
  CHECK(rvn_sprite_cache_trim(repin_cache, 0) == SPRITE_BYTES);
  CHECK(rvn_sprite_cache_repin_frame(repin_cache, vfs, &view, W, H, rp_items, 3, 4) == 0);
  CHECK(rvn_sprite_cache_trim(repin_cache, 0) == 0);
  CHECK(rvn_sprite_cache_get(repin_cache, vfs, a, &rev_out) == RVN_SPRITE_ERR_OOM);
  rvn_sprite_cache_destroy(repin_cache);

  struct rvn_sprite_cache *dup_req_cache = rvn_sprite_cache_create(SPRITE_BYTES * 3);
  CHECK(dup_req_cache);
  struct rvn_sprite_bound bound_dq_a = {0}, bound_dq_c = {0}, bound_dq_b = {0};
  CHECK(rvn_sprite_bound_probe(vfs, a, SPRITE_BYTES * 3, &bound_dq_a) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, c, SPRITE_BYTES * 3, &bound_dq_c) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, b, SPRITE_BYTES * 3, &bound_dq_b) == RVN_SPRITE_OK);
  struct rvn_sprite_bound bound_dq_a_big = {
    .state = 1, .w = 4, .h = 8, .vfs = vfs, .vfs_mounts = vfs->mount_count,
    .path = "art/sp_a.i2d"
  };
  CHECK(rvn_sprite_cache_get(dup_req_cache, vfs, b, &rev_out) == RVN_SPRITE_OK);
  const struct rvn_sprite_placement dq_items[4] = {
    { .imagery = a, .bound = &bound_dq_a },
    { .imagery = c, .bound = &bound_dq_c },
    { .imagery = a, .bound = &bound_dq_a_big },
    { .imagery = b, .bound = &bound_dq_b }
  };
  for (int step = 0; step < 3; ++step) {
    CHECK(rvn_sprite_cache_prepare_frame(dup_req_cache, vfs, &view, W, H, dq_items, 4, 4) == 0);
    CHECK(rvn_sprite_assemble_resident(dup_req_cache, vfs, &view, W, H, dq_items, 4,
                                       sprites, 4, &sp_count, markers, 4, &mk_count,
                                       reqs, 1, &req_count) == 0);
    CHECK(sp_count == 1 && req_count == 1 && reqs[0].want_pixels == 1);
    if (step == 0 || step == 2) {
      CHECK(strcmp(reqs[0].path, a) == 0 && reqs[0].pixel_bytes == SPRITE_BYTES &&
            reqs[0].bound == (step == 0 ? &bound_dq_a : &bound_dq_a_big));
    } else {
      CHECK(strcmp(reqs[0].path, c) == 0 && reqs[0].pixel_bytes == SPRITE_BYTES);
    }
  }
  rvn_sprite_cache_destroy(dup_req_cache);

  struct rvn_sprite_cache *get_pin_cache = rvn_sprite_cache_create(BUDGET);
  CHECK(get_pin_cache);
  CHECK(rvn_sprite_cache_prepare_frame(get_pin_cache, vfs, &view, W, H, NULL, 0, 0) == 0);
  CHECK(rvn_sprite_cache_get(get_pin_cache, vfs, b, &rev_out) == RVN_SPRITE_OK);
  CHECK(rev_out.rgba != NULL);
  const uint8_t get_pin_px0 = rev_out.rgba[0];
  const struct rvn_sprite_placement gp_items[1] = {
    { .imagery = a, .bound = &bound_dc_a }
  };
  CHECK(rvn_sprite_cache_repin_frame(get_pin_cache, vfs, &view, W, H, gp_items, 1, 1) == 0);
  CHECK(rvn_sprite_cache_trim(get_pin_cache, 0) == SPRITE_BYTES);
  CHECK(rvn_sprite_cache_peek(get_pin_cache, vfs, b, NULL) == 1 &&
        rev_out.rgba[0] == get_pin_px0);
  rvn_sprite_cache_begin_frame(get_pin_cache);
  CHECK(rvn_sprite_cache_trim(get_pin_cache, 0) == 0);
  rvn_sprite_cache_destroy(get_pin_cache);

  struct rvn_sprite_cache *reuse_cache = rvn_sprite_cache_create(256);
  CHECK(reuse_cache);
  struct rvn_sprite_bound bound_reuse = {0};
  CHECK(rvn_sprite_bound_probe(vfs, bad, 256, &bound_reuse) == RVN_SPRITE_OK &&
        bound_reuse.state == 2);
  struct rvn_sprite_placement reuse_item = {
    .z = 0, .imagery = a, .bound = &bound_reuse
  };
  CHECK(rvn_sprite_assemble_frame(reuse_cache, vfs, &view, W, H, &reuse_item, 1,
                                  sprites, 2, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(sp_count == 1 && mk_count == 0 && sprites[0].w == 4 && sprites[0].h == 4 &&
        bound_reuse.state == 1 && bound_reuse.w == 4 && bound_reuse.h == 4);
  reuse_item.imagery = "art/oversize.i2d";
  CHECK(rvn_sprite_assemble_frame(reuse_cache, vfs, &view, W, H, &reuse_item, 1,
                                  sprites, 2, &sp_count, markers, 2, &mk_count) == 0);
  CHECK(sp_count == 1 && mk_count == 0 && sprites[0].w == 8 && sprites[0].h == 8 &&
        bound_reuse.state == 1 && bound_reuse.w == 8 && bound_reuse.h == 8);
  reuse_item.imagery = "ART\\OVERSIZE.I2D";
  CHECK(rvn_sprite_cache_prepare_frame(reuse_cache, vfs, &view, W, H, &reuse_item, 1, 2) == 0);
  CHECK(rvn_sprite_assemble_resident(reuse_cache, vfs, &view, W, H, &reuse_item, 1,
                                     sprites, 2, &sp_count, markers, 2, &mk_count,
                                     reqs, 4, &req_count) == 0);
  CHECK(sp_count == 1 && mk_count == 0 && req_count == 0);
  reuse_item.imagery = b;
  CHECK(rvn_sprite_cache_prepare_frame(reuse_cache, vfs, &view, W, H, &reuse_item, 1, 2) == 0);
  CHECK(rvn_sprite_assemble_resident(reuse_cache, vfs, &view, W, H, &reuse_item, 1,
                                     sprites, 2, &sp_count, markers, 2, &mk_count,
                                     reqs, 4, &req_count) == 0);
  CHECK(bound_reuse.state == 0 && sp_count == 0 && req_count == 1 &&
        reqs[0].want_pixels == 0 && strcmp(reqs[0].path, b) == 0);
  rvn_sprite_cache_destroy(reuse_cache);

  struct rvn_sprite_cache *mismatch_cache = rvn_sprite_cache_create(BUDGET);
  CHECK(mismatch_cache);
  rvn_sprite_cache_begin_frame(mismatch_cache);
  struct rvn_sprite_bound bound_mm = {0};
  struct rvn_sprite_decoded dec_mm_ok;
  rvn_sprite_decode_vfs(vfs, a, BUDGET, 1, &dec_mm_ok);
  CHECK(rvn_sprite_cache_adopt(mismatch_cache, vfs, b, &bound_mm, &dec_mm_ok) == -1);
  CHECK(dec_mm_ok.sprite.rgba == NULL && dec_mm_ok.bytes == 0 && bound_mm.state == 0);
  CHECK(rvn_sprite_cache_peek(mismatch_cache, vfs, b, NULL) == 0);
  CHECK(rvn_sprite_cache_stats(mismatch_cache, &stats) == 0 && stats.entries == 0);
  struct rvn_sprite_decoded dec_mm_bad;
  rvn_sprite_decode_vfs(vfs, bad, BUDGET, 1, &dec_mm_bad);
  CHECK(rvn_sprite_cache_adopt(mismatch_cache, vfs, b, &bound_mm, &dec_mm_bad) == -1);
  CHECK(bound_mm.state == 0);
  CHECK(rvn_sprite_cache_stats(mismatch_cache, &stats) == 0 && stats.neg_entries == 0);
  struct rvn_sprite_decoded dec_mm_empty = {
    .err = RVN_SPRITE_ERR_FORMAT, .vfs = vfs, .vfs_mounts = vfs->mount_count
  };
  CHECK(rvn_sprite_cache_adopt(mismatch_cache, vfs, b, &bound_mm, &dec_mm_empty) == -1);
  CHECK(bound_mm.state == 0);
  CHECK(rvn_sprite_cache_stats(mismatch_cache, &stats) == 0 && stats.neg_entries == 0);
  rvn_sprite_decode_vfs(vfs, a, BUDGET, 1, &dec_mm_ok);
  CHECK(rvn_sprite_cache_adopt(mismatch_cache, vfs, "ART\\SP_A.I2D", &bound_mm, &dec_mm_ok) == 0);
  CHECK(dec_mm_ok.sprite.rgba == NULL && bound_mm.state == 1 &&
        rvn_sprite_cache_peek(mismatch_cache, vfs, a, NULL) == 1);
  rvn_sprite_cache_destroy(mismatch_cache);

  struct rvn_sprite_cache *off_cutoff = rvn_sprite_cache_create(BUDGET);
  CHECK(off_cutoff);
  struct rvn_sprite_bound off_bounds[256] = {{0}};
  struct rvn_sprite_bound off_ba = {0}, off_bb = {0};
  struct rvn_sprite_placement off_items[259];
  for (size_t i = 0; i < 256; ++i)
    off_items[i] = (struct rvn_sprite_placement){
      .x = 50000, .y = 0, .imagery = c, .bound = &off_bounds[i]
    };
  off_items[256] = (struct rvn_sprite_placement){ .x = 0, .imagery = a, .bound = &off_ba };
  off_items[257] = (struct rvn_sprite_placement){ .x = 1, .imagery = a, .bound = &off_ba };
  off_items[258] = (struct rvn_sprite_placement){ .x = 2, .imagery = b, .bound = &off_bb };
  CHECK(rvn_sprite_assemble_frame(off_cutoff, vfs, &view, W, H, off_items, 259,
                                  sprites, 2, &sp_count, markers, 4, &mk_count) == 0);
  CHECK(sp_count == 2 && mk_count == 1 && off_ba.state == 1 && off_bb.state == 1 &&
        rvn_sprite_cache_peek(off_cutoff, vfs, a, NULL) == 1 &&
        rvn_sprite_cache_peek(off_cutoff, vfs, b, NULL) == 0);
  CHECK(rvn_sprite_assemble_frame(off_cutoff, vfs, &view, W, H, off_items, 259,
                                  sprites, 4, &sp_count, markers, 4, &mk_count) == 0);
  CHECK(sp_count == 3 && mk_count == 0 &&
        rvn_sprite_cache_peek(off_cutoff, vfs, b, NULL) == 1);
  rvn_sprite_cache_destroy(off_cutoff);

  /* Test B, Case 1: Adopting a can evict big after a reserves 64 bytes. */
  const char *big = "art/oversize.i2d";
  struct rvn_sprite_bound bound_c1_a = {0}, bound_c1_big = {0}, bound_c1_b = {0};
  CHECK(rvn_sprite_bound_probe(vfs, a, 256, &bound_c1_a) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, big, 256, &bound_c1_big) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, b, 256, &bound_c1_b) == RVN_SPRITE_OK);
  const struct rvn_sprite_placement c1_items[3] = {
    { .imagery = a, .bound = &bound_c1_a },
    { .imagery = big, .bound = &bound_c1_big },
    { .imagery = b, .bound = &bound_c1_b }
  };
  struct rvn_sprite_cache *c1 = rvn_sprite_cache_create(256);
  CHECK(c1);
  CHECK(rvn_sprite_cache_get(c1, vfs, big, &rev_out) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_prepare_frame(c1, vfs, &view, W, H, c1_items, 3, 2) == 0);
  struct rvn_sprite_decoded dec_c1_a;
  rvn_sprite_decode_vfs(vfs, a, 256, 1, &dec_c1_a);
  CHECK(rvn_sprite_cache_adopt(c1, vfs, a, &bound_c1_a, &dec_c1_a) == 0);
  CHECK(rvn_sprite_cache_peek(c1, vfs, big, NULL) == 0);
  struct rvn_sprite_decoded dec_c1_b;
  rvn_sprite_decode_vfs(vfs, b, 256, 1, &dec_c1_b);
  CHECK(rvn_sprite_cache_adopt(c1, vfs, b, &bound_c1_b, &dec_c1_b) == 0);
  CHECK(rvn_sprite_assemble_resident(c1, vfs, &view, W, H, c1_items, 3,
                                     sprites, 2, &sp_count, markers, 2, &mk_count,
                                     reqs, 4, &req_count) == 0);
  CHECK(sp_count == 2);
  rvn_sprite_cache_destroy(c1);

  /* Test B, Case 2: Evicting unpinned big makes room for completed reservations. */
  struct rvn_sprite_cache *c2 = rvn_sprite_cache_create(256);
  CHECK(c2);
  struct rvn_sprite_bound bound_c2_c = {0}, bound_c2_big = {0};
  struct rvn_sprite_bound bound_c2_a = {0}, bound_c2_b = {0};
  CHECK(rvn_sprite_bound_probe(vfs, c, 256, &bound_c2_c) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, big, 256, &bound_c2_big) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, a, 256, &bound_c2_a) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, b, 256, &bound_c2_b) == RVN_SPRITE_OK);
  const struct rvn_sprite_placement c2_items[4] = {
    { .imagery = c, .bound = &bound_c2_c },
    { .imagery = big, .bound = &bound_c2_big },
    { .imagery = a, .bound = &bound_c2_a },
    { .imagery = b, .bound = &bound_c2_b }
  };
  CHECK(rvn_sprite_cache_get(c2, vfs, big, &rev_out) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_prepare_frame(c2, vfs, &view, W, H, c2_items, 4, 3) == 0);
  CHECK(rvn_sprite_cache_stats(c2, &stats) == 0);
  uint64_t ev_before = stats.evictions;
  struct rvn_sprite_decoded dec_c2_a;
  rvn_sprite_decode_vfs(vfs, a, 256, 1, &dec_c2_a);
  CHECK(rvn_sprite_cache_adopt(c2, vfs, a, &bound_c2_a, &dec_c2_a) == 0);
  CHECK(rvn_sprite_cache_stats(c2, &stats) == 0 && stats.evictions > ev_before);
  CHECK(rvn_sprite_cache_peek(c2, vfs, big, NULL) == 0 &&
        rvn_sprite_cache_peek(c2, vfs, a, NULL) == 1);
  struct rvn_sprite_decoded dec_c2_b;
  rvn_sprite_decode_vfs(vfs, b, 256, 1, &dec_c2_b);
  CHECK(rvn_sprite_cache_adopt(c2, vfs, b, &bound_c2_b, &dec_c2_b) == 0);
  CHECK(rvn_sprite_cache_peek(c2, vfs, b, NULL) == 1);
  CHECK(rvn_sprite_assemble_resident(c2, vfs, &view, W, H, c2_items, 4,
                                     sprites, 3, &sp_count, markers, 4, &mk_count,
                                     reqs, 4, &req_count) == 0);
  CHECK(sp_count == 2);
  rvn_sprite_cache_destroy(c2);

  /* Test B, Case 3: A sprite_cap exclusion preserves the unpinned resident. */
  struct rvn_sprite_cache *c3 = rvn_sprite_cache_create(256);
  CHECK(c3);
  struct rvn_sprite_bound bound_c3_a = {0}, bound_c3_c = {0};
  struct rvn_sprite_bound bound_c3_big = {0}, bound_c3_b = {0};
  CHECK(rvn_sprite_bound_probe(vfs, a, 256, &bound_c3_a) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, c, 256, &bound_c3_c) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, big, 256, &bound_c3_big) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, b, 256, &bound_c3_b) == RVN_SPRITE_OK);
  const struct rvn_sprite_placement c3_items[4] = {
    { .imagery = a, .bound = &bound_c3_a },
    { .imagery = c, .bound = &bound_c3_c },
    { .imagery = big, .bound = &bound_c3_big },
    { .imagery = b, .bound = &bound_c3_b }
  };
  CHECK(rvn_sprite_cache_get(c3, vfs, big, &rev_out) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_prepare_frame(c3, vfs, &view, W, H, c3_items, 4, 2) == 0);
  CHECK(rvn_sprite_cache_stats(c3, &stats) == 0);
  const uint64_t ev_before_c3 = stats.evictions;
  struct rvn_sprite_decoded dec_c3_b;
  rvn_sprite_decode_vfs(vfs, b, 256, 1, &dec_c3_b);
  CHECK(rvn_sprite_cache_adopt(c3, vfs, b, &bound_c3_b, &dec_c3_b) == 0);
  CHECK(rvn_sprite_cache_stats(c3, &stats) == 0 && stats.evictions == ev_before_c3);
  CHECK(rvn_sprite_cache_peek(c3, vfs, big, NULL) == 1 &&
        rvn_sprite_cache_peek(c3, vfs, b, NULL) == 0);
  CHECK(rvn_sprite_assemble_resident(c3, vfs, &view, W, H, c3_items, 4,
                                     sprites, 2, &sp_count, markers, 4, &mk_count,
                                     reqs, 4, &req_count) == 0);
  CHECK(sp_count == 1 && sprites[0].w == 8 && sprites[0].h == 8);
  rvn_sprite_cache_destroy(c3);

  /* Test B, Case 4: A budget exclusion preserves reservations and residency. */
  struct rvn_sprite_cache *c4 = rvn_sprite_cache_create(256);
  CHECK(c4);
  struct rvn_sprite_bound bound_c4_big = {0}, bound_c4_a = {0}, bound_c4_b = {0};
  CHECK(rvn_sprite_bound_probe(vfs, big, 256, &bound_c4_big) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, a, 256, &bound_c4_a) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_bound_probe(vfs, b, 256, &bound_c4_b) == RVN_SPRITE_OK);
  const struct rvn_sprite_placement c4_items[3] = {
    { .imagery = big, .bound = &bound_c4_big },
    { .imagery = a, .bound = &bound_c4_a },
    { .imagery = b, .bound = &bound_c4_b }
  };
  CHECK(rvn_sprite_cache_get(c4, vfs, a, &rev_out) == RVN_SPRITE_OK);
  CHECK(rvn_sprite_cache_prepare_frame(c4, vfs, &view, W, H, c4_items, 3, 3) == 0);
  CHECK(rvn_sprite_cache_stats(c4, &stats) == 0);
  const uint64_t ev_before_c4 = stats.evictions;
  struct rvn_sprite_decoded dec_c4_b;
  rvn_sprite_decode_vfs(vfs, b, 256, 1, &dec_c4_b);
  CHECK(rvn_sprite_cache_adopt(c4, vfs, b, &bound_c4_b, &dec_c4_b) == 0);
  CHECK(rvn_sprite_cache_stats(c4, &stats) == 0 && stats.evictions == ev_before_c4);
  CHECK(rvn_sprite_cache_peek(c4, vfs, a, NULL) == 1 &&
        rvn_sprite_cache_peek(c4, vfs, b, NULL) == 0);
  CHECK(rvn_sprite_assemble_resident(c4, vfs, &view, W, H, c4_items, 3,
                                     sprites, 3, &sp_count, markers, 4, &mk_count,
                                     reqs, 4, &req_count) == 0);
  CHECK(sp_count == 1);
  rvn_sprite_cache_destroy(c4);

  uint8_t *short_rgba = malloc(16);
  CHECK(short_rgba);
  struct rvn_sprite_decoded bad_dec = {
    .path = "art/sp_a.i2d",
    .err = RVN_SPRITE_OK, .want_pixels = 1,
    .vfs = vfs, .vfs_mounts = vfs->mount_count,
    .sprite = { .w = 4, .h = 4, .regx = 2, .regy = 3, .rgba = short_rgba },
    .bytes = 16
  };
  CHECK(rvn_sprite_cache_adopt(cache, vfs, a, NULL, &bad_dec) == -1);
  CHECK(bad_dec.sprite.rgba == NULL && bad_dec.bytes == 0);
  rvn_vfs_destroy(reload_vfs);
  free(reload_vfs);

  rvn_sprite_cache_destroy(cache);
  rvn_vfs_destroy(vfs);
  free(vfs);
}

static void test_owner(const char *owner)
{
  enum { W = 640, H = 480, BYTES = W * H * 4 };
  struct rvn_catalog catalog;
  struct rvn_world world;
  struct rvn_scene scene;
  struct rvn_frame fb, other;
  struct rvn_sprite_cache_stats stats;

  rvn_catalog_init(&catalog);
  rvn_world_init(&world);
  CHECK(rvn_catalog_load_dir(owner, &catalog) == RVN_CATALOG_OK);
  const struct rvn_catalog_location *loc = rvn_catalog_find_location(&catalog, "Town");
  CHECK(loc && loc->level == 0);
  CHECK(rvn_world_load_dir(owner, 0, &world) == RVN_WORLD_OK);

  struct rvn_vfs *vfs = malloc(sizeof *vfs);
  CHECK(vfs);
  rvn_vfs_init(vfs);
  CHECK(rvn_vfs_mount_zip_under(vfs, owner, "imagery.rvi") == RVN_VFS_OK);
  struct rvn_sprite_cache *cache = rvn_sprite_cache_create(RVN_SPRITE_DEFAULT_BUDGET_BYTES);
  CHECK(cache);

  const struct rvn_catalog_type *player = NULL;
  for (uint32_t i = 0; i < catalog.type_count; ++i) {
    if (strcasecmp(catalog.types[i].class_name, "PLAYER") == 0) {
      player = &catalog.types[i];
      break;
    }
  }
  CHECK(player && player->imagery[0]);
  char walk_path[RVN_SPRITE_PATH_MAX];
  int n = snprintf(walk_path, sizeof walk_path, "%s#walk:0", player->imagery);
  CHECK(n >= 0 && (size_t)n < sizeof walk_path);
  struct rvn_sprite sp;
  rvn_sprite_cache_begin_frame(cache);
  CHECK(rvn_sprite_cache_get(cache, vfs, player->imagery, &sp) == RVN_SPRITE_OK &&
        sp.w > 0 && sp.h > 0);
  CHECK(rvn_sprite_cache_get(cache, vfs, walk_path, &sp) == RVN_SPRITE_OK &&
        sp.w > 0 && sp.h > 0);
  CHECK(rvn_sprite_cache_get(cache, vfs, "Imagery/Equip/alphagem.i2d", &sp) == RVN_SPRITE_OK &&
        sp.w == 28 && sp.h == 12);
  CHECK(rvn_sprite_cache_get(cache, vfs, "Imagery/Town/twnbrazier.i2d#0:0", &sp) == RVN_SPRITE_OK &&
        sp.w == 28 && sp.h == 120);

  struct rvn_world_sector_box *sectors = calloc(world.sector_count, sizeof *sectors);
  struct rvn_world_sprite *sprites = malloc(RVN_SCENE_MAX_WORLD_SPRITES * sizeof *sprites);
  struct rvn_sprite_bound *bounds = calloc(catalog.type_count, sizeof *bounds);
  struct rvn_sprite_placement *placements =
      world.entity_count ? calloc(world.entity_count, sizeof *placements) : NULL;
  struct rvn_world_marker *markers = malloc(RVN_SCENE_MAX_WORLD_MARKERS * sizeof *markers);
  CHECK(world.sector_count > 0 && sectors && sprites);
  CHECK(bounds && (world.entity_count == 0 || placements) && markers);
  CHECK(rvn_scene_init(&scene, W, H, RVN_SCENE_PATTERN_WORLD) == 0);
  struct rvn_world_view *view = &scene.world;
  view->cam_x = loc->x;
  view->cam_y = loc->y;
  view->sector_count = world.sector_count;
  view->sectors = sectors;
  for (uint32_t i = 0; i < world.sector_count; ++i) {
    sectors[i].sx = world.sectors[i].sx;
    sectors[i].sy = world.sectors[i].sy;
    sectors[i].is_opaque = world.sectors[i].is_opaque;
  }
  CHECK(rvn_world_view_prepare(sectors, &view->sector_count, NULL, 0) == 0);
  CHECK(rvn_frame_alloc(&fb, W, H) == 0);
  CHECK(rvn_frame_alloc(&other, W, H) == 0);
  CHECK(rvn_scene_compose(&scene, &other) == 0);

  for (uint32_t i = 0; i < world.entity_count; ++i) {
    const struct rvn_world_entity *ent = &world.entities[i];
    const struct rvn_catalog_type *t = rvn_catalog_find_type(&catalog, ent->type_id);
    struct rvn_sprite_bound *bound = t ? &bounds[t - catalog.types] : NULL;
    placements[i] = (struct rvn_sprite_placement){
      .x = ent->x, .y = ent->y, .z = ent->z, .class_id = ent->class_id,
      .imagery = t ? t->imagery : NULL, .bound = bound
    };
  }
  CHECK(rvn_sprite_assemble_frame(cache, vfs, view, W, H, placements, world.entity_count,
                                  sprites, RVN_SCENE_MAX_WORLD_SPRITES, &view->sprite_count,
                                  markers, RVN_SCENE_MAX_WORLD_MARKERS, &view->marker_count) == 0);
  CHECK(view->sprite_count > 0);
  CHECK(rvn_world_view_prepare(NULL, NULL, markers, view->marker_count) == 0);
  CHECK(rvn_world_sprites_prepare(sprites, view->sprite_count) == 0);
  view->sprites = sprites;
  view->markers = markers;
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  CHECK(memcmp(fb.px, other.px, BYTES) != 0);
  CHECK(rvn_scene_compose(&scene, &other) == 0);
  CHECK(memcmp(fb.px, other.px, BYTES) == 0);
  CHECK(rvn_sprite_cache_stats(cache, &stats) == 0);
  CHECK(stats.used_bytes <= RVN_SPRITE_DEFAULT_BUDGET_BYTES);

  view->zoom_shift = 3;
  CHECK(rvn_sprite_assemble_frame(cache, vfs, view, W, H, placements, world.entity_count,
                                  sprites, RVN_SCENE_MAX_WORLD_SPRITES, &view->sprite_count,
                                  markers, RVN_SCENE_MAX_WORLD_MARKERS, &view->marker_count) == 0);
  CHECK(view->sprite_count > 0);
  CHECK(rvn_world_view_prepare(NULL, NULL, markers, view->marker_count) == 0);
  CHECK(rvn_world_sprites_prepare(sprites, view->sprite_count) == 0);
  CHECK(rvn_scene_compose(&scene, &fb) == 0);
  CHECK(rvn_sprite_cache_stats(cache, &stats) == 0);
  CHECK(stats.used_bytes <= RVN_SPRITE_DEFAULT_BUDGET_BYTES);

  rvn_frame_free(&other);
  rvn_frame_free(&fb);
  free(bounds);
  free(placements);
  free(markers);
  free(sprites);
  free(sectors);
  rvn_sprite_cache_destroy(cache);
  rvn_vfs_destroy(vfs);
  free(vfs);
  rvn_world_free(&world);
  rvn_catalog_free(&catalog);
}

int main(void)
{
  CHECK(mkdir(RVN_TEST_TMP_DIR, 0700) == 0 || errno == EEXIST);
  CHECK(mkdtemp(root));
  CHECK(atexit(cleanup) == 0);
  int n = snprintf(fixture_dir, sizeof fixture_dir, "%s/art", root);
  CHECK(n >= 0 && (size_t)n < sizeof fixture_dir);
  CHECK(mkdir(fixture_dir, 0700) == 0);
  make_fixtures();
  make_selector_fixtures();
  test_selectors();
  test_cache();
  test_render();
  test_assembly();
  const char *owner = getenv("RVN_OWNER_DIR");
  if (owner && *owner)
    test_owner(owner);
  cleanup();
  return 0;
}
