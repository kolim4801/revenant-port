/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L

#include "fmt/cgsr.h"
#include "render/render.h"
#include "sim/coop.h"
#include "ui/ui.h"
#include "vfs/vfs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { \
  if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
    exit(EXIT_FAILURE); \
  } \
} while (0)

static char tmp_root[] = RVN_TEST_TMP_DIR "/ui-XXXXXX";
static const char *const fixture_names[] = {
  "font.def", "spaces.dat", "tall-space.dat", "caps.dat", "bang.dat"
};

static void fixture_path(char *path, size_t cap, const char *name)
{
  int n = snprintf(path, cap, "%s/%s", tmp_root, name);
  CHECK(n >= 0 && (size_t)n < cap);
}

static void cleanup(void)
{
  char path[sizeof tmp_root + 16];
  for (size_t i = 0; i < sizeof fixture_names / sizeof *fixture_names; ++i) {
    fixture_path(path, sizeof path, fixture_names[i]);
    unlink(path);
  }
  rmdir(tmp_root);
}

static void save_fixture(const char *name, const void *bytes, size_t len)
{
  char path[sizeof tmp_root + 16];
  fixture_path(path, sizeof path, name);
  FILE *fp = fopen(path, "wb");
  CHECK(fp);
  size_t written = fwrite(bytes, 1, len, fp);
  CHECK(fclose(fp) == 0 && written == len);
}

static void clear_frame(struct rvn_frame *fb)
{
  memset(fb->px, 0, (size_t)fb->w * fb->h * 4);
}

static void check_pixel(const struct rvn_frame *fb, unsigned x, unsigned y,
                        uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
  const uint8_t expected[] = {r, g, b, a};
  CHECK(x < fb->w && y < fb->h);
  CHECK(memcmp(fb->px + ((size_t)y * fb->w + x) * 4, expected, sizeof expected) == 0);
}

static void test_text_and_bars(const struct rvn_ui_font *font)
{
  uint32_t w, h;
  rvn_ui_measure_text(font, "A B", &w, &h);
  CHECK(w == 20 && h == 8);
  rvn_ui_measure_text(font, "A\nBC\n", &w, &h);
  CHECK(w == 13 && h == 24);

  struct rvn_ui_font offset_font = *font;
  offset_font.glyphs['A' - ' '].y_off = -2;
  offset_font.glyphs['B' - ' '].y_off = 3;
  rvn_ui_measure_text(&offset_font, "A\nB", &w, &h);
  CHECK(w == 6 && h == 21);

  struct rvn_frame fb = {0};
  CHECK(rvn_frame_alloc(&fb, 12, 10) == 0);
  uint64_t hash = 0;
  for (unsigned pass = 0; pass < 2; ++pass) {
    clear_frame(&fb);
    uint64_t blank = rvn_frame_hash(&fb);
    CHECK(rvn_ui_draw_text(&fb, font, -1, -1, 23, 45, 67, "A") == 0);
    CHECK(rvn_ui_draw_text(&fb, font, 11, 9, 91, 82, 73, "Z") == 0);
    check_pixel(&fb, 3, 0, 23, 45, 67, 255);
    check_pixel(&fb, 0, 0, 0, 0, 0, 0);
    check_pixel(&fb, 0, 1, 0, 0, 0, 0);
    check_pixel(&fb, 11, 9, 91, 82, 73, 255);
    uint64_t rendered = rvn_frame_hash(&fb);
    CHECK(rendered != blank && (!pass || rendered == hash));
    hash = rendered;
  }

  clear_frame(&fb);
  CHECK(rvn_ui_draw_rect(&fb, 1, 1, 2, 2, 200, 80, 20, 128) == 0);
  check_pixel(&fb, 1, 1, 200, 80, 20, 128);
  CHECK(rvn_ui_draw_rect(&fb, 1, 1, 2, 2, 20, 80, 200, 128) == 0);
  check_pixel(&fb, 1, 1, 80, 80, 140, 192);
  CHECK(rvn_ui_draw_rect(&fb, 0, 0, 1, 1, 255, 255, 255, 128) == 0);
  CHECK(rvn_ui_draw_rect(&fb, 0, 0, 1, 1, 255, 255, 255, 1) == 0);
  check_pixel(&fb, 0, 0, 255, 255, 255, 128);

  const int values[] = {0, 1, 500, 1000, 1100};
  const unsigned fills[] = {0, 1, 4, 8, 8};
  for (size_t i = 0; i < sizeof values / sizeof *values; ++i) {
    clear_frame(&fb);
    CHECK(rvn_ui_draw_bar(&fb, 1, 1, 10, 4, values[i], 1000, 200, 80, 20) == 0);
    check_pixel(&fb, 1, 2, 12, 12, 14, 255);
    check_pixel(&fb, 10, 2, 12, 12, 14, 255);
    for (unsigned x = 0; x < 8; ++x) {
      if (x < fills[i])
        check_pixel(&fb, x + 2, 2, 200, 80, 20, 255);
      else
        check_pixel(&fb, x + 2, 2, 44, 44, 48, 255);
    }
  }
  rvn_frame_free(&fb);
}

static void test_hud(const struct rvn_ui_font *font)
{
  struct rvn_frame fb = {0};
  CHECK(rvn_frame_alloc(&fb, 400, 240) == 0);
  struct rvn_ui_hud_state hud = {
    .hp = 75, .max_hp = 100, .stamina = 20, .max_stamina = 40,
    .mana = 0, .max_mana = 30, .level = 2, .x = -17, .y = 23, .z = 4,
    .actor_name = "Actor", .state_label = "Ready", .target_hp = 8, .target_max_hp = 16
  };
  uint64_t previous = 0;
  for (unsigned target = 0; target < 2; ++target) {
    clear_frame(&fb);
    uint64_t blank = rvn_frame_hash(&fb);
    hud.target_name = target ? "Target" : NULL;
    CHECK(rvn_ui_draw_hud(&fb, font, &hud) == 0);
    uint64_t hash = rvn_frame_hash(&fb);
    CHECK(hash != blank && (!target || hash != previous));
    unsigned bar_y = 9u + font->line_height + font->line_extra;
    if (target)
      check_pixel(&fb, 199, bar_y, 195, 54, 49, 255);
    else
      check_pixel(&fb, 199, bar_y, 0, 0, 0, 0);
    clear_frame(&fb);
    CHECK(rvn_ui_draw_hud(&fb, font, &hud) == 0 && rvn_frame_hash(&fb) == hash);
    previous = hash;
  }
  rvn_frame_free(&fb);
}

static void test_coop_hud(const struct rvn_ui_font *font)
{
  struct rvn_frame fb = {0};
  struct rvn_coop_world cw = {
    .on = 1, .owner = 0,
    .seats = {
      {.active = 1, .alive = 1, .connected = 1, .hp = 20, .max_hp = 25},
      {.active = 1, .alive = 1, .connected = 1, .hp = 25, .max_hp = 25},
      {.active = 1, .alive = 0, .connected = 1},
      {.active = 1, .alive = 1, .connected = 0}
    }
  };
  struct rvn_ui_font zero_height = *font;
  zero_height.line_height = 0;
  CHECK(rvn_frame_alloc(&fb, 640, 480) == 0);
  CHECK(rvn_ui_draw_coop_hud(NULL, font, &cw) == -1);
  CHECK(rvn_ui_draw_coop_hud(&fb, NULL, &cw) == -1);
  CHECK(rvn_ui_draw_coop_hud(&fb, &zero_height, &cw) == -1);
  CHECK(rvn_ui_draw_coop_hud(&fb, font, NULL) == -1);
  cw.on = 0;
  CHECK(rvn_ui_draw_coop_hud(&fb, font, &cw) == -1);
  cw.on = 1;

  clear_frame(&fb);
  CHECK(rvn_ui_draw_coop_hud(&fb, font, &cw) == 0);
  uint64_t hash = rvn_frame_hash(&fb);
  clear_frame(&fb);
  CHECK(rvn_ui_draw_coop_hud(&fb, font, &cw) == 0);
  CHECK(rvn_frame_hash(&fb) == hash);

  uint32_t top = fb.h - RVN_COOP_HUD_MARGIN;
  for (uint32_t y = 0; y < top; ++y)
    for (uint32_t x = 0; x < fb.w; ++x)
      check_pixel(&fb, x, y, 0, 0, 0, 0);

  const uint8_t zero[4] = {0};
  const uint32_t strip_width = fb.w / RVN_COOP_PLAYERS;
  for (uint32_t seat = 0; seat < RVN_COOP_PLAYERS; ++seat) {
    int drawn = 0;
    for (uint32_t y = top; y < fb.h && !drawn; ++y) {
      for (uint32_t x = seat * strip_width; x < (seat + 1) * strip_width; ++x) {
        const uint8_t *pixel = fb.px + ((size_t)y * fb.w + x) * 4u;
        if (memcmp(pixel, zero, sizeof zero) != 0) {
          drawn = 1;
          break;
        }
      }
    }
    CHECK(drawn);
  }
  rvn_frame_free(&fb);

  const uint32_t sizes[][2] = {{120, 20}, {40, 12}};
  for (size_t i = 0; i < sizeof sizes / sizeof *sizes; ++i) {
    CHECK(rvn_frame_alloc(&fb, sizes[i][0], sizes[i][1]) == 0);
    clear_frame(&fb);
    CHECK(rvn_ui_draw_coop_hud(&fb, font, &cw) == 0);
    rvn_frame_free(&fb);
  }
}

static void test_hud_long_names(const struct rvn_ui_font *font)
{
  struct rvn_frame actor_only = {0}, both = {0};
  CHECK(rvn_frame_alloc(&actor_only, 400, 300) == 0);
  CHECK(rvn_frame_alloc(&both, 400, 300) == 0);
  clear_frame(&actor_only);
  clear_frame(&both);
  struct rvn_ui_hud_state hud = {
    .actor_name = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
    .target_hp = 8, .target_max_hp = 16
  };
  CHECK(rvn_ui_draw_hud(&actor_only, font, &hud) == 0);
  hud.target_name = "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB";
  CHECK(rvn_ui_draw_hud(&both, font, &hud) == 0);

  unsigned target_text_pixels = 0;
  for (unsigned y = 0; y < 22; ++y) {
    size_t row = (size_t)y * both.w * 4;
    CHECK(memcmp(actor_only.px + row, both.px + row, 184 * 4) == 0);
    for (unsigned x = 184; x < both.w; ++x) {
      check_pixel(&actor_only, x, y, 0, 0, 0, 0);
      if (x >= 394)
        check_pixel(&both, x, y, 0, 0, 0, 0);
      else if (y < 16 && both.px[row + x * 4 + 3] == 255)
        ++target_text_pixels;
    }
  }
  CHECK(target_text_pixels > 0);
  check_pixel(&both, 199, 17, 195, 54, 49, 255);
  rvn_frame_free(&both);
  rvn_frame_free(&actor_only);
}

static void test_hud_short_frame(const struct rvn_ui_font *font)
{
  struct rvn_frame fb = {0};
  CHECK(rvn_frame_alloc(&fb, 200, 112) == 0);
  struct rvn_ui_hud_state hud = {
    .level = 2, .x = -17, .y = 23, .z = 4,
    .target_hp = 8, .target_max_hp = 16
  };
  clear_frame(&fb);
  CHECK(rvn_ui_draw_hud(&fb, font, &hud) == 0);
  uint64_t without_target = rvn_frame_hash(&fb);
  clear_frame(&fb);
  hud.target_name = "Target";
  CHECK(rvn_ui_draw_hud(&fb, font, &hud) == 0);
  CHECK(rvn_frame_hash(&fb) == without_target);
  rvn_frame_free(&fb);
}

static void put32(uint8_t *p, uint32_t value)
{
  for (unsigned i = 0; i < 4; ++i)
    p[i] = (uint8_t)(value >> (8 * i));
}

static void make_font(const char *name, unsigned first, unsigned first_width,
                      unsigned first_height)
{
  enum { HEADER = 20, BITMAP = 72, MAX_GLYPHS = 'Z' - ' ' + 1 };
  uint8_t data[HEADER + MAX_GLYPHS * (4 + BITMAP + 48)] = {0};
  unsigned count = 'Z' - first + 1;
  memcpy(data, "CGSR", 4);
  put32(data + 4, count);
  uint8_t *bitmaps = data + HEADER + 4 * count;
  uint32_t offset = 0;
  for (unsigned i = 0; i < count; ++i) {
    unsigned ch = first + i, w = i == 0 ? first_width : ch == 'A' ? 3 : 2;
    unsigned h = i == 0 ? first_height : ch == 'A' ? 5 : i == 1 ? 2 : 1;
    uint8_t *bm = bitmaps + offset;
    put32(data + HEADER + 4 * i, offset);
    put32(bm, w);
    put32(bm + 4, h);
    put32(bm + 16, RVN_BM_15BIT);
    put32(bm + 68, 2 * w * h);
    /* Leave the space entirely key-colored and give other glyphs a white pixel. */
    if (ch != ' ') {
      bm[BITMAP + 2] = 0xff;
      bm[BITMAP + 3] = 0x7f;
    }
    offset += BITMAP + 2 * w * h;
  }
  put32(data + 8, offset);
  put32(data + 12, offset);
  save_fixture(name, data, (size_t)(bitmaps - data) + offset);
}

static void test_cgsr(const struct rvn_vfs *vfs)
{
  struct rvn_ui_font font = {0};
  struct rvn_frame fb = {0};
  CHECK(rvn_frame_alloc(&fb, 8, 6) == 0);
  CHECK(rvn_ui_font_load_vfs(&font, vfs, "spaces.dat") == 0);
  CHECK(font.glyphs[0].rgba == NULL && font.space_advance == 2);
  CHECK(font.glyphs[1].h > 1);
  clear_frame(&fb);
  CHECK(rvn_ui_draw_text(&fb, &font, 0, 0, 250, 150, 50, " ") == 0);
  for (unsigned y = 0; y < fb.h; ++y)
    for (unsigned x = 0; x < fb.w; ++x)
      check_pixel(&fb, x, y, 0, 0, 0, 0);

  CHECK(rvn_ui_font_load_vfs(&font, vfs, "tall-space.dat") == 0);
  CHECK(font.glyphs[0].rgba == NULL && font.space_advance == 6);
  CHECK(font.glyphs[1].rgba != NULL && font.glyphs[1].h == 2);

  CHECK(rvn_ui_font_load_vfs(&font, vfs, "bang.dat") == 0);
  CHECK(font.glyphs[1].rgba != NULL && font.glyphs[1].h == 1);
  CHECK(font.glyphs[1].rgba[7] == 255);
  CHECK(font.glyphs[2].h > 1);
  CHECK(rvn_ui_font_load_vfs(&font, vfs, "caps.dat") == 0);
  CHECK(!font.glyphs[0].rgba && font.glyphs['!' - ' '].h == 2);
  CHECK(!font.glyphs['a' - ' '].rgba);
  CHECK(font.glyphs['.' - ' '].y_off == 4 && font.glyphs['-' - ' '].y_off == 2);
  CHECK(font.glyphs['"' - ' '].y_off == 0);
  uint32_t w, h;
  rvn_ui_measure_text(&font, "aA", &w, &h);
  CHECK(w == 7 && h == 5);

  memset(fb.px, 17, (size_t)fb.w * fb.h * 4);
  CHECK(rvn_ui_draw_text(&fb, &font, 0, 0, 250, 150, 50, "aA") == 0);
  CHECK(rvn_ui_draw_text(&fb, &font, 0, 0, 250, 150, 50, "-") == 0);
  check_pixel(&fb, 0, 0, 17, 17, 17, 17);
  check_pixel(&fb, 1, 0, 250, 150, 50, 255);
  check_pixel(&fb, 5, 0, 250, 150, 50, 255);
  check_pixel(&fb, 1, 1, 17, 17, 17, 17);
  check_pixel(&fb, 1, 2, 250, 150, 50, 255);
  rvn_frame_free(&fb);
  rvn_ui_font_free(&font);
}

static void test_font_def(void)
{
  const char *const input[] = {
    "BMFONT Hud NORMAL foo.dat SHADOW shade GLOW glow SELECT selected COLOR 12 34 255 LEXTRA 3\n"
    "BMFONT Menu NORMAL \"plain\"\n",
    "BMFONT Hud NORMAL foo\nBEGIN\nEND\n",
    "BMFONT Hud NORMAL \"../bad\"\n",
    "BMFONT Hud SHADOW shade\n",
    "BMFONT Hud NORMAL foo COLOR 256 0 0\n"
  };
  for (size_t i = 0; i < sizeof input / sizeof *input; ++i) {
    struct rvn_vfs vfs = {0};
    struct rvn_ui_font_def defs[2];
    uint32_t count = 99;
    save_fixture("font.def", input[i], strlen(input[i]));
    CHECK(rvn_vfs_mount_dir(&vfs, tmp_root) == RVN_VFS_OK);
    int rc = rvn_ui_parse_font_def(&vfs, "font.def", defs, 2, &count);
    rvn_vfs_destroy(&vfs);
    if (i) {
      CHECK(rc == -1 && count == 0);
      continue;
    }
    CHECK(rc == 0 && count == 2);
    CHECK(!strcmp(defs[0].name, "Hud") && !strcmp(defs[0].normal_dat, "foo.dat"));
    CHECK(defs[0].has_color && defs[0].r == 12 && defs[0].g == 34 && defs[0].b == 255);
    CHECK(defs[0].line_extra == 3);
    CHECK(!strcmp(defs[1].name, "Menu") && !strcmp(defs[1].normal_dat, "plain.dat"));
    CHECK(!defs[1].has_color && !defs[1].line_extra);
  }
}

static void test_font_def_capacity(void)
{
  enum { ENTRIES = 35 };
  char input[ENTRIES * 32];
  size_t len = 0;
  for (unsigned i = 0; i < ENTRIES; ++i) {
    int n = snprintf(input + len, sizeof input - len,
                     "BMFONT Font%02u NORMAL foo\n", i);
    CHECK(n > 0 && (size_t)n < sizeof input - len);
    len += (size_t)n;
  }
  save_fixture("font.def", input, len);
  struct rvn_vfs vfs = {0};
  CHECK(rvn_vfs_mount_dir(&vfs, tmp_root) == RVN_VFS_OK);
  struct rvn_ui_font_def defs[ENTRIES];
  uint32_t count;
  CHECK(rvn_ui_parse_font_def(&vfs, "font.def", defs, 4, &count) == 0);
  CHECK(count == 4 && !strcmp(defs[0].name, "Font00") &&
        !strcmp(defs[3].name, "Font03"));
  CHECK(rvn_ui_parse_font_def(&vfs, "font.def", defs, ENTRIES, &count) == 0);
  CHECK(count == ENTRIES && !strcmp(defs[ENTRIES - 1].name, "Font34"));
  rvn_vfs_destroy(&vfs);

  const char invalid[] = "BMFONT Invalid SHADOW foo\n";
  CHECK(sizeof invalid - 1 <= sizeof input - len);
  memcpy(input + len, invalid, sizeof invalid - 1);
  save_fixture("font.def", input, len + sizeof invalid - 1);
  CHECK(rvn_vfs_mount_dir(&vfs, tmp_root) == RVN_VFS_OK);
  CHECK(rvn_ui_parse_font_def(&vfs, "font.def", defs, 4, &count) == -1);
  CHECK(count == 0);
  rvn_vfs_destroy(&vfs);
}

static void test_owner(const char *root)
{
  struct rvn_vfs vfs = {0};
  struct rvn_ui_font font = {0};
  struct rvn_ui_font_def defs[RVN_UI_MAX_FONT_DEFS];
  uint32_t count;
  CHECK(rvn_vfs_mount_zip_under(&vfs, root, "resources.rvr") == RVN_VFS_OK);
  CHECK(rvn_ui_parse_font_def(&vfs, "font.def", defs, RVN_UI_MAX_FONT_DEFS, &count) == 0);
  CHECK(count == 5);
  const char *const fonts[] = {"sysfont.dat", "gamefont.dat", "medgold.dat"};
  for (size_t i = 0; i < sizeof fonts / sizeof *fonts; ++i) {
    CHECK(rvn_ui_font_load_vfs(&font, &vfs, fonts[i]) == 0);
    test_hud(&font);
    test_coop_hud(&font);
  }
  rvn_ui_font_free(&font);
  rvn_vfs_destroy(&vfs);
}

int main(void)
{
  CHECK(strcmp(rvn_ui_component(), "ui") == 0);
  struct rvn_ui_font font = {0};
  CHECK(rvn_ui_font_init_builtin(&font) == 0);
  test_text_and_bars(&font);
  test_hud(&font);
  test_coop_hud(&font);
  test_hud_long_names(&font);
  test_hud_short_frame(&font);
  rvn_ui_font_free(&font);

  CHECK(mkdir(RVN_TEST_TMP_DIR, 0700) == 0 || errno == EEXIST);
  CHECK(mkdtemp(tmp_root));
  CHECK(atexit(cleanup) == 0);
  make_font("spaces.dat", ' ', 2, 1);
  make_font("tall-space.dat", ' ', 6, 4);
  make_font("caps.dat", '!', 2, 2);
  make_font("bang.dat", '!', 2, 1);
  struct rvn_vfs vfs = {0};
  CHECK(rvn_vfs_mount_dir(&vfs, tmp_root) == RVN_VFS_OK);
  test_cgsr(&vfs);
  rvn_vfs_destroy(&vfs);
  test_font_def();
  test_font_def_capacity();

  const char *owner = getenv("RVN_OWNER_DIR");
  if (owner && *owner)
    test_owner(owner);
  return EXIT_SUCCESS;
}
