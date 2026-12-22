/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ui/ui.h"

#include "fmt/cgsr.h"
#include "fmt/def.h"
#include "render/render.h"
#include "sim/coop.h"
#include "vfs/vfs.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *rvn_ui_component(void)
{
  return "ui";
}

/* Five ink columns, plus a blank sixth column. Rows run from top to bottom. */
static const uint8_t builtin_rows[RVN_UI_CHAR_COUNT][8] = {
  ['!' - 32] = {4, 4, 4, 4, 4, 0, 4},
  ['#' - 32] = {10, 10, 31, 10, 31, 10, 10},
  ['%' - 32] = {25, 26, 2, 4, 8, 11, 19},
  ['(' - 32] = {2, 4, 8, 8, 8, 4, 2},
  [')' - 32] = {8, 4, 2, 2, 2, 4, 8},
  ['+' - 32] = {0, 4, 4, 31, 4, 4},
  [',' - 32] = {0, 0, 0, 0, 0, 4, 4, 8},
  ['-' - 32] = {0, 0, 0, 31},
  ['.' - 32] = {0, 0, 0, 0, 0, 0, 4},
  ['/' - 32] = {1, 1, 2, 4, 8, 16, 16},
  ['0' - 32] = {14, 17, 19, 21, 25, 17, 14},
  ['1' - 32] = {4, 12, 4, 4, 4, 4, 14},
  ['2' - 32] = {14, 17, 1, 2, 4, 8, 31},
  ['3' - 32] = {30, 1, 1, 14, 1, 1, 30},
  ['4' - 32] = {2, 6, 10, 18, 31, 2, 2},
  ['5' - 32] = {31, 16, 16, 30, 1, 1, 30},
  ['6' - 32] = {6, 8, 16, 30, 17, 17, 14},
  ['7' - 32] = {31, 1, 2, 4, 8, 8, 8},
  ['8' - 32] = {14, 17, 17, 14, 17, 17, 14},
  ['9' - 32] = {14, 17, 17, 15, 1, 2, 12},
  [':' - 32] = {0, 0, 4, 0, 0, 4},
  ['A' - 32] = {14, 17, 17, 31, 17, 17, 17},
  ['B' - 32] = {30, 17, 17, 30, 17, 17, 30},
  ['C' - 32] = {14, 17, 16, 16, 16, 17, 14},
  ['D' - 32] = {30, 17, 17, 17, 17, 17, 30},
  ['E' - 32] = {31, 16, 16, 30, 16, 16, 31},
  ['F' - 32] = {31, 16, 16, 30, 16, 16, 16},
  ['G' - 32] = {14, 17, 16, 23, 17, 17, 15},
  ['H' - 32] = {17, 17, 17, 31, 17, 17, 17},
  ['I' - 32] = {14, 4, 4, 4, 4, 4, 14},
  ['J' - 32] = {7, 2, 2, 2, 2, 18, 12},
  ['K' - 32] = {17, 18, 20, 24, 20, 18, 17},
  ['L' - 32] = {16, 16, 16, 16, 16, 16, 31},
  ['M' - 32] = {17, 27, 21, 21, 17, 17, 17},
  ['N' - 32] = {17, 25, 21, 19, 17, 17, 17},
  ['O' - 32] = {14, 17, 17, 17, 17, 17, 14},
  ['P' - 32] = {30, 17, 17, 30, 16, 16, 16},
  ['Q' - 32] = {14, 17, 17, 17, 21, 18, 13},
  ['R' - 32] = {30, 17, 17, 30, 20, 18, 17},
  ['S' - 32] = {15, 16, 16, 14, 1, 1, 30},
  ['T' - 32] = {31, 4, 4, 4, 4, 4, 4},
  ['U' - 32] = {17, 17, 17, 17, 17, 17, 14},
  ['V' - 32] = {17, 17, 17, 17, 17, 10, 4},
  ['W' - 32] = {17, 17, 17, 21, 21, 27, 17},
  ['X' - 32] = {17, 17, 10, 4, 10, 17, 17},
  ['Y' - 32] = {17, 17, 10, 4, 4, 4, 4},
  ['Z' - 32] = {31, 1, 2, 4, 8, 16, 31},
  ['[' - 32] = {14, 8, 8, 8, 8, 8, 14},
  [']' - 32] = {14, 2, 2, 2, 2, 2, 14},
  ['_' - 32] = {0, 0, 0, 0, 0, 0, 0, 31},
};

void rvn_ui_font_init(struct rvn_ui_font *f)
{
  if (f)
    *f = (struct rvn_ui_font){0};
}

void rvn_ui_font_free(struct rvn_ui_font *f)
{
  if (!f)
    return;
  for (uint32_t i = 0; i < RVN_UI_CHAR_COUNT; ++i)
    free(f->glyphs[i].rgba);
  rvn_ui_font_init(f);
}

int rvn_ui_font_init_builtin(struct rvn_ui_font *f)
{
  static const uint8_t box[8] = {31, 17, 17, 17, 17, 17, 31};
  static const uint8_t blank[8] = {0};
  if (!f)
    return -1;

  rvn_ui_font_free(f);
  for (unsigned ch = ' '; ch <= '~'; ++ch) {
    unsigned mapped = ch;
    if (ch >= 'a' && ch <= 'z')
      mapped = ch - 'a' + 'A';
    const uint8_t *rows = builtin_rows[mapped - RVN_UI_FIRST_CHAR];
    if (memcmp(rows, blank, sizeof(blank)) == 0 && ch != ' ')
      rows = box;
    uint8_t *rgba = malloc(6u * 8u * 4u);
    if (!rgba) {
      rvn_ui_font_free(f);
      return -1;
    }
    for (unsigned y = 0; y < 8; ++y)
      for (unsigned x = 0; x < 6; ++x)
        memset(rgba + (y * 6u + x) * 4u, ((rows[y] << x) & 16u) ? 255 : 0, 4);
    f->glyphs[ch - RVN_UI_FIRST_CHAR] = (struct rvn_ui_glyph){6, 8, 0, rgba};
  }
  f->space_advance = 6;
  f->line_height = 8;
  return 0;
}

static uint8_t luminance(const uint8_t *px)
{
  uint8_t max_rg = px[0] > px[1] ? px[0] : px[1];
  return max_rg > px[2] ? max_rg : px[2];
}

static void apply_font_key(const struct rvn_cgsr *c, const struct rvn_cgsr_bitmap *bm,
                           struct rvn_ui_glyph *glyph)
{
  if (!(bm->flags & (RVN_BM_15BIT | RVN_BM_16BIT)) ||
      (bm->flags & (RVN_BM_8BIT | RVN_BM_ARGB4444)) || bm->alpha_size)
    return;

  /* Match the decoder's row stride, including DWORD padding when present. */
  size_t stride = (size_t)glyph->w * 2u;
  size_t padded = (stride + 3u) & ~(size_t)3u;
  if (bm->data_size == (uint64_t)padded * glyph->h)
    stride = padded;
  const uint8_t *raw = c->raw + bm->data_off;
  for (size_t y = 0; y < glyph->h; ++y) {
    for (size_t x = 0; x < glyph->w; ++x) {
      const uint8_t *word = raw + y * stride + x * 2u;
      uint8_t *px = glyph->rgba + (y * glyph->w + x) * 4u;
      uint16_t value = (uint16_t)(word[0] | ((uint16_t)word[1] << 8));
      if (value == (uint16_t)bm->keycolor)
        px[3] = 0;
      else
        px[0] = px[1] = px[2] = luminance(px);
    }
  }
}

static int has_opaque_pixels(const struct rvn_ui_glyph *glyph)
{
  size_t pixels = (size_t)glyph->w * glyph->h;
  for (size_t i = 0; i < pixels; ++i)
    if (glyph->rgba[i * 4u + 3u])
      return 1;
  return 0;
}

static int load_font_glyph(const struct rvn_cgsr *c, uint32_t i, struct rvn_ui_glyph *glyph)
{
  const struct rvn_cgsr_bitmap *bm = &c->bitmaps[i];
  uint32_t w, h;
  if (!bm->width || !bm->height || bm->width > UINT16_MAX || bm->height > UINT16_MAX ||
      bm->regy < INT16_MIN || bm->regy > INT16_MAX ||
      rvn_cgsr_decode_rgba(c, i, &glyph->rgba, &w, &h) != RVN_CGSR_OK)
    return -1;
  glyph->w = (uint16_t)w;
  glyph->h = (uint16_t)h;
  glyph->y_off = (int16_t)bm->regy;
  apply_font_key(c, bm, glyph);
  return 0;
}

int rvn_ui_font_load_cgsr(struct rvn_ui_font *f, const struct rvn_cgsr *c)
{
  if (!f || !c || c->kind != RVN_CGSR_KIND_BITMAPS || !c->n_offsets ||
      !c->bitmaps || !c->raw || c->bitmaps[0].width > UINT16_MAX)
    return -1;

  struct rvn_ui_font tmp = {0};
  if (load_font_glyph(c, 0, &tmp.glyphs[0]))
    goto fail;
  const struct rvn_cgsr_bitmap *bm0 = &c->bitmaps[0];
  uint32_t first_ch = 33u;
  if (c->n_offsets > 1u && !has_opaque_pixels(&tmp.glyphs[0])) {
    first_ch = 32u;
    free(tmp.glyphs[0].rgba);
  } else {
    tmp.glyphs[1] = tmp.glyphs[0];
  }
  tmp.glyphs[0] = (struct rvn_ui_glyph){0};
  uint32_t start = first_ch - RVN_UI_FIRST_CHAR;
  uint32_t count = c->n_offsets;
  if (count > RVN_UI_CHAR_COUNT - start)
    count = RVN_UI_CHAR_COUNT - start;

  tmp.line_height = 1;
  tmp.space_advance = bm0->width ? (uint16_t)bm0->width : 1;
  int32_t min_y = 0;
  for (uint32_t i = 0; i < count; ++i) {
    struct rvn_ui_glyph *glyph = &tmp.glyphs[start + i];
    if (i && load_font_glyph(c, i, glyph))
      goto fail;
    if (glyph->h > tmp.line_height)
      tmp.line_height = glyph->h;
    if (glyph->y_off < min_y)
      min_y = glyph->y_off;
  }

  for (uint32_t i = 0; i < count; ++i) {
    struct rvn_ui_glyph *glyph = &tmp.glyphs[start + i];
    unsigned ch = first_ch + i;
    if (!glyph->rgba || glyph->y_off || glyph->h == tmp.line_height ||
        ch == '"' || ch == '\'' || ch == '`')
      continue;
    unsigned offset = tmp.line_height - glyph->h;
    if (ch == '-' || ch == '=' || ch == '+' || ch == '~')
      offset /= 2u;
    if (offset > INT16_MAX)
      goto fail;
    glyph->y_off = (int16_t)offset;
  }

  for (uint32_t i = 0; i < count; ++i) {
    struct rvn_ui_glyph *glyph = &tmp.glyphs[start + i];
    if (!glyph->rgba)
      continue;
    int32_t offset = glyph->y_off - min_y;
    int32_t bottom = offset + glyph->h;
    if (offset > INT16_MAX || bottom > UINT16_MAX)
      goto fail;
    glyph->y_off = (int16_t)offset;
    if (bottom > tmp.line_height)
      tmp.line_height = (uint16_t)bottom;
  }

  rvn_ui_font_free(f);
  *f = tmp;
  return 0;

fail:
  rvn_ui_font_free(&tmp);
  return -1;
}

int rvn_ui_font_load_vfs(struct rvn_ui_font *f, const struct rvn_vfs *vfs, const char *path)
{
  uint8_t *buf;
  size_t len;
  if (!f || !vfs || !path ||
      rvn_vfs_read(vfs, path, RVN_CGSR_MAX_BYTES, &buf, &len) != RVN_VFS_OK)
    return -1;

  struct rvn_cgsr c;
  rvn_cgsr_init(&c);
  enum rvn_cgsr_err err = rvn_cgsr_parse(buf, len, &c);
  free(buf);
  int result = err == RVN_CGSR_OK ? rvn_ui_font_load_cgsr(f, &c) : -1;
  rvn_cgsr_free(&c);
  return result;
}

static unsigned char fold_ascii(unsigned char c)
{
  return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static int equal_ci(const char *a, const char *b)
{
  while (*a && fold_ascii((unsigned char)*a) == fold_ascii((unsigned char)*b)) {
    ++a;
    ++b;
  }
  return fold_ascii((unsigned char)*a) == fold_ascii((unsigned char)*b);
}

static int is_name_token(const struct rvn_def_tok *tok)
{
  return tok->kind == RVN_DEF_TOK_IDENT || tok->kind == RVN_DEF_TOK_STRING;
}

static int parse_byte(const struct rvn_def *def, uint32_t i, uint8_t *out)
{
  if (def->tokens[i].kind != RVN_DEF_TOK_NUMBER)
    return -1;
  const char *text = rvn_def_tok_text(def, i);
  const char *digits = text + (*text == '+' || *text == '-');
  int base = digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X') ? 16 : 10;
  char *end;
  errno = 0;
  long value = strtol(text, &end, base);
  if (!errno && end != text && *end == '\0' && value >= 0 && value <= 255) {
    *out = (uint8_t)value;
    return 0;
  }
  return -1;
}

static int parse_dat_stem(const struct rvn_def *def, uint32_t *i, uint32_t end,
                          char *dst, size_t dst_cap)
{
  const struct rvn_def_tok *tok = &def->tokens[*i];
  if (!is_name_token(tok))
    return -1;
  const char *stem = rvn_def_tok_text(def, (*i)++);
  size_t len = tok->text_len;
  if (!len || strpbrk(stem, "/\\") || strstr(stem, ".."))
    return -1;

  const char *ext = "dat";
  size_t suffix_len = len >= 4 && equal_ci(stem + len - 4, ".dat") ? 0u : 4u;
  /* The DEF lexer splits an unquoted stem.dat into three tokens. */
  if (tok->kind == RVN_DEF_TOK_IDENT && end - *i >= 2 &&
      def->tokens[*i].col == tok->col + len &&
      def->tokens[*i + 1].col == def->tokens[*i].col + 1 &&
      strcmp(rvn_def_tok_text(def, *i), ".") == 0 &&
      def->tokens[*i + 1].kind == RVN_DEF_TOK_IDENT &&
      equal_ci(rvn_def_tok_text(def, *i + 1), "dat")) {
    ext = rvn_def_tok_text(def, *i + 1);
    suffix_len = 4;
    *i += 2;
  }
  if (len + suffix_len >= dst_cap)
    return -1;
  memcpy(dst, stem, len);
  if (suffix_len) {
    dst[len] = '.';
    memcpy(dst + len + 1, ext, 3);
  }
  dst[len + suffix_len] = '\0';
  return 0;
}

static int parse_font_stmt(const struct rvn_def *def, const struct rvn_def_node *node,
                           struct rvn_ui_font_def *font)
{
  if (node->tok_count < 4)
    return -1;
  uint32_t i = node->first_tok + 1;
  uint32_t end = node->first_tok + node->tok_count;
  const struct rvn_def_tok *name = &def->tokens[i];
  if (!is_name_token(name) || name->text_len >= sizeof font->name)
    return -1;
  memcpy(font->name, rvn_def_tok_text(def, i++), name->text_len + 1u);

  while (i < end) {
    if (def->tokens[i].kind != RVN_DEF_TOK_IDENT)
      return -1;
    const char *key = rvn_def_tok_text(def, i++);
    if (i == end)
      return -1;
    if (equal_ci(key, "NORMAL")) {
      if (parse_dat_stem(def, &i, end, font->normal_dat, sizeof font->normal_dat))
        return -1;
    } else if (equal_ci(key, "SHADOW") || equal_ci(key, "GLOW") ||
               equal_ci(key, "SELECT")) {
      char unused_dat[sizeof font->normal_dat];
      if (parse_dat_stem(def, &i, end, unused_dat, sizeof unused_dat))
        return -1;
    } else if (equal_ci(key, "COLOR")) {
      if (end - i < 3 || parse_byte(def, i, &font->r) ||
          parse_byte(def, i + 1, &font->g) || parse_byte(def, i + 2, &font->b))
        return -1;
      font->has_color = 1;
      i += 3;
    } else if (equal_ci(key, "LEXTRA")) {
      uint8_t extra;
      if (parse_byte(def, i++, &extra))
        return -1;
      font->line_extra = extra;
    } else {
      return -1;
    }
  }
  return font->normal_dat[0] ? 0 : -1;
}

int rvn_ui_parse_font_def(const struct rvn_vfs *vfs, const char *path,
                          struct rvn_ui_font_def *out_defs, uint32_t cap,
                          uint32_t *out_count)
{
  if (!vfs || !path || !out_count || (cap && !out_defs))
    return -1;
  *out_count = 0;

  uint8_t *buf;
  size_t len;
  if (rvn_vfs_read(vfs, path, RVN_DEF_MAX_BYTES, &buf, &len) != RVN_VFS_OK)
    return -1;
  struct rvn_def def = {0};
  enum rvn_def_err err = rvn_def_parse(buf, len, RVN_DEF_F_EOL_QUOTES, &def);
  free(buf);
  if (err != RVN_DEF_OK)
    return -1;

  struct rvn_ui_font_def *staged = cap ? calloc(cap, sizeof *staged) : NULL;
  if (cap && !staged) {
    rvn_def_free(&def);
    return -1;
  }
  uint32_t stored = 0;
  for (uint32_t i = def.nodes[0].first_child; i != UINT32_MAX;
       i = def.nodes[i].next_sibling) {
    const struct rvn_def_node *node = &def.nodes[i];
    uint32_t first = node->first_tok;
    if (!node->tok_count ||
        def.tokens[first].kind != RVN_DEF_TOK_IDENT ||
        !equal_ci(rvn_def_tok_text(&def, first), "BMFONT"))
      continue;
    struct rvn_ui_font_def parsed = {0};
    if (node->kind != RVN_DEF_NODE_STMT || parse_font_stmt(&def, node, &parsed)) {
      free(staged);
      rvn_def_free(&def);
      return -1;
    }
    if (stored < cap)
      staged[stored++] = parsed;
  }
  rvn_def_free(&def);

  if (stored)
    memcpy(out_defs, staged, stored * sizeof *staged);
  *out_count = stored;
  free(staged);
  return 0;
}

static int parse_dm_atom(const struct rvn_def *def, uint32_t idx, uint32_t *out)
{
  static const struct {
    const char *name;
    uint32_t mask;
  } modes[] = {
    {"DM_DEFAULT", 0},
    {"DM_TRANSPARENT", RVN_UI_DM_TRANSPARENT},
    {"DM_ALIAS", RVN_UI_DM_ALIAS},
    {"DM_ALPHA", RVN_UI_DM_ALPHA},
    {"DM_TRANSLUCENT", RVN_UI_DM_TRANSLUCENT},
    {"DM_CHANGECOLOR", RVN_UI_DM_CHANGECOLOR},
    {"DM_NODRAW", RVN_UI_DM_NODRAW},
    {"DM_ALPHALIGHTEN", RVN_UI_DM_ALPHALIGHTEN},
    {"DM_USEDEFAULT", RVN_UI_DM_USEDEFAULT}
  };
  const char *text = rvn_def_tok_text(def, idx);
  if (def->tokens[idx].kind == RVN_DEF_TOK_NUMBER) {
    int base = text[0] == '0' && fold_ascii((unsigned char)text[1]) == 'x' ? 16 : 10;
    char *end;
    errno = 0;
    unsigned long value = strtoul(text, &end, base);
    if (errno || end == text || *end || value > UINT32_MAX)
      return -1;
    if ((value & ~(unsigned long)RVN_UI_DM_SUPPORTED_MASK) != 0)
      return -1;
    *out = (uint32_t)value;
    return 0;
  }
  if (def->tokens[idx].kind == RVN_DEF_TOK_IDENT) {
    for (size_t i = 0; i < sizeof modes / sizeof modes[0]; ++i) {
      if (equal_ci(text, modes[i].name)) {
        *out = modes[i].mask;
        return 0;
      }
    }
  }
  return -1;
}

static int parse_font_spec_stmt(const struct rvn_def *def, const struct rvn_def_node *node,
                                struct rvn_ui_font_spec *spec, int is_winfont)
{
  if (node->tok_count < 2)
    return -1;
  uint32_t i = node->first_tok + 1;
  uint32_t end = node->first_tok + node->tok_count;
  const struct rvn_def_tok *name = &def->tokens[i];
  if (!is_name_token(name) || name->text_len >= sizeof spec->name)
    return -1;
  memcpy(spec->name, rvn_def_tok_text(def, i++), name->text_len + 1u);
  spec->is_winfont = is_winfont != 0;

  while (i < end) {
    if (def->tokens[i].kind != RVN_DEF_TOK_IDENT)
      return -1;
    const char *key = rvn_def_tok_text(def, i++);
    if (is_winfont && equal_ci(key, "BOLD")) {
      spec->bold = 1;
    } else if (is_winfont && (equal_ci(key, "ITALICS") || equal_ci(key, "ITALIC"))) {
      spec->italics = 1;
    } else if (is_winfont && equal_ci(key, "FONT")) {
      if (end - i < 2 || !is_name_token(&def->tokens[i]) ||
          def->tokens[i].text_len >= sizeof spec->win_face ||
          def->tokens[i + 1].kind != RVN_DEF_TOK_NUMBER)
        return -1;
      const char *size = rvn_def_tok_text(def, i + 1);
      const char *digits = size + (*size == '+' || *size == '-');
      int base = digits[0] == '0' && fold_ascii((unsigned char)digits[1]) == 'x' ? 16 : 10;
      char *tail;
      errno = 0;
      long value = strtol(size, &tail, base);
      if (errno || tail == size || *tail || value < 1 || value > 65535)
        return -1;
      memcpy(spec->win_face, rvn_def_tok_text(def, i), def->tokens[i].text_len + 1u);
      spec->win_size = (uint16_t)value;
      i += 2;
    } else if (!is_winfont && (equal_ci(key, "NORMAL") || equal_ci(key, "SHADOW") ||
                               equal_ci(key, "GLOW") || equal_ci(key, "SELECT"))) {
      char *dst = spec->normal_dat;
      if (equal_ci(key, "SHADOW"))
        dst = spec->shadow_dat;
      else if (equal_ci(key, "GLOW"))
        dst = spec->glow_dat;
      else if (equal_ci(key, "SELECT"))
        dst = spec->select_dat;
      if (i == end || parse_dat_stem(def, &i, end, dst, sizeof spec->normal_dat))
        return -1;
    } else if (!is_winfont && equal_ci(key, "DRAWMODE")) {
      uint32_t mask;
      if (i >= end || parse_dm_atom(def, i++, &mask) != 0)
        return -1;
      while (i < end && def->tokens[i].kind == RVN_DEF_TOK_PUNCT &&
             strcmp(rvn_def_tok_text(def, i), "|") == 0) {
        uint32_t term;
        ++i;
        if (i >= end || parse_dm_atom(def, i++, &term) != 0)
          return -1;
        mask |= term;
      }
      spec->draw_mode = mask;
      spec->has_draw_mode = 1;
    } else if (equal_ci(key, "COLOR") || equal_ci(key, "GCOLOR") || equal_ci(key, "SCOLOR")) {
      uint8_t r, g, b;
      if (end - i < 3 || parse_byte(def, i, &r) ||
          parse_byte(def, i + 1, &g) || parse_byte(def, i + 2, &b))
        return -1;
      i += 3;
      switch (fold_ascii((unsigned char)key[0])) {
      case 'g':
        spec->has_gcolor = 1;
        spec->gr = r; spec->gg = g; spec->gb = b;
        break;
      case 's':
        spec->has_scolor = 1;
        spec->sr = r; spec->sg = g; spec->sb = b;
        break;
      default:
        spec->has_color = 1;
        spec->r = r; spec->g = g; spec->b = b;
        break;
      }
    } else if (equal_ci(key, "LEXTRA") || equal_ci(key, "CEXTRA")) {
      uint8_t extra;
      if (i == end || parse_byte(def, i++, &extra))
        return -1;
      if (equal_ci(key, "LEXTRA"))
        spec->line_extra = extra;
      else
        spec->char_extra = extra;
    } else {
      return -1;
    }
  }
  return (is_winfont ? spec->win_face[0] && spec->win_size : spec->normal_dat[0]) ? 0 : -1;
}

int rvn_ui_parse_font_catalog(const struct rvn_vfs *vfs, const char *path,
                              struct rvn_ui_font_spec *out_specs, uint32_t cap,
                              uint32_t *out_count)
{
  if (!vfs || !path || !out_count || (cap && !out_specs))
    return -1;
  *out_count = 0;

  uint8_t *buf;
  size_t len;
  if (rvn_vfs_read(vfs, path, RVN_DEF_MAX_BYTES, &buf, &len) != RVN_VFS_OK)
    return -1;
  struct rvn_def def = {0};
  enum rvn_def_err err = rvn_def_parse(buf, len, RVN_DEF_F_EOL_QUOTES, &def);
  free(buf);
  if (err != RVN_DEF_OK)
    return -1;

  struct rvn_ui_font_spec *staged = cap ? calloc(cap, sizeof *staged) : NULL;
  if (cap && !staged) {
    rvn_def_free(&def);
    return -1;
  }
  uint32_t stored = 0;
  for (uint32_t i = def.nodes[0].first_child; i != UINT32_MAX;
       i = def.nodes[i].next_sibling) {
    const struct rvn_def_node *node = &def.nodes[i];
    if (!node->tok_count || def.tokens[node->first_tok].kind != RVN_DEF_TOK_IDENT)
      continue;
    const char *key = rvn_def_tok_text(&def, node->first_tok);
    int is_winfont = equal_ci(key, "WINFONT");
    if (!is_winfont && !equal_ci(key, "BMFONT"))
      continue;
    struct rvn_ui_font_spec parsed = {0};
    if (node->kind != RVN_DEF_NODE_STMT || parse_font_spec_stmt(&def, node, &parsed, is_winfont)) {
      free(staged);
      rvn_def_free(&def);
      return -1;
    }
    if (stored < cap)
      staged[stored++] = parsed;
  }
  rvn_def_free(&def);

  if (stored)
    memcpy(out_specs, staged, stored * sizeof *staged);
  *out_count = stored;
  free(staged);
  return 0;
}

static int contains_ci(const char *hay, const char *needle)
{
  do {
    const char *h = hay;
    const char *n = needle;
    while (*n && fold_ascii((unsigned char)*h) == fold_ascii((unsigned char)*n)) {
      ++h;
      ++n;
    }
    if (!*n)
      return 1;
  } while (*hay++);
  return 0;
}

static void set_glyph_white(uint8_t *rgba, uint32_t gw, uint32_t gh,
                            uint32_t x, uint32_t y)
{
  if (x < gw && y < gh)
    memset(rgba + ((size_t)y * gw + x) * 4u, 255, 4);
}

static const uint8_t winfont_extra_rows[RVN_UI_CHAR_COUNT][8] = {
  ['a' - RVN_UI_FIRST_CHAR] = {0, 0, 14, 1, 15, 17, 15, 0},
  ['b' - RVN_UI_FIRST_CHAR] = {16, 16, 30, 17, 17, 17, 30, 0},
  ['c' - RVN_UI_FIRST_CHAR] = {0, 0, 14, 17, 16, 17, 14, 0},
  ['d' - RVN_UI_FIRST_CHAR] = {1, 1, 15, 17, 17, 17, 15, 0},
  ['e' - RVN_UI_FIRST_CHAR] = {0, 0, 14, 17, 31, 16, 14, 0},
  ['f' - RVN_UI_FIRST_CHAR] = {6, 9, 8, 28, 8, 8, 8, 0},
  ['g' - RVN_UI_FIRST_CHAR] = {0, 0, 15, 17, 17, 15, 1, 14},
  ['h' - RVN_UI_FIRST_CHAR] = {16, 16, 30, 17, 17, 17, 17, 0},
  ['i' - RVN_UI_FIRST_CHAR] = {4, 0, 12, 4, 4, 4, 14, 0},
  ['j' - RVN_UI_FIRST_CHAR] = {2, 0, 6, 2, 2, 2, 18, 12},
  ['k' - RVN_UI_FIRST_CHAR] = {16, 16, 17, 18, 28, 18, 17, 0},
  ['l' - RVN_UI_FIRST_CHAR] = {12, 4, 4, 4, 4, 4, 14, 0},
  ['m' - RVN_UI_FIRST_CHAR] = {0, 0, 26, 21, 21, 21, 21, 0},
  ['n' - RVN_UI_FIRST_CHAR] = {0, 0, 30, 17, 17, 17, 17, 0},
  ['o' - RVN_UI_FIRST_CHAR] = {0, 0, 14, 17, 17, 17, 14, 0},
  ['p' - RVN_UI_FIRST_CHAR] = {0, 0, 30, 17, 17, 30, 16, 16},
  ['q' - RVN_UI_FIRST_CHAR] = {0, 0, 15, 17, 17, 15, 1, 1},
  ['r' - RVN_UI_FIRST_CHAR] = {0, 0, 22, 25, 16, 16, 16, 0},
  ['s' - RVN_UI_FIRST_CHAR] = {0, 0, 15, 16, 14, 1, 30, 0},
  ['t' - RVN_UI_FIRST_CHAR] = {0, 8, 28, 8, 8, 9, 6, 0},
  ['u' - RVN_UI_FIRST_CHAR] = {0, 0, 17, 17, 17, 19, 13, 0},
  ['v' - RVN_UI_FIRST_CHAR] = {0, 0, 17, 17, 17, 10, 4, 0},
  ['w' - RVN_UI_FIRST_CHAR] = {0, 0, 17, 17, 21, 21, 10, 0},
  ['x' - RVN_UI_FIRST_CHAR] = {0, 0, 17, 10, 4, 10, 17, 0},
  ['y' - RVN_UI_FIRST_CHAR] = {0, 0, 17, 17, 17, 15, 1, 14},
  ['z' - RVN_UI_FIRST_CHAR] = {0, 0, 31, 2, 4, 8, 31, 0},
  ['"' - RVN_UI_FIRST_CHAR] = {10, 10, 10, 0, 0, 0, 0, 0},
  ['$' - RVN_UI_FIRST_CHAR] = {4, 15, 20, 14, 5, 30, 4, 0},
  ['&' - RVN_UI_FIRST_CHAR] = {12, 18, 20, 8, 21, 18, 13, 0},
  ['\'' - RVN_UI_FIRST_CHAR] = {4, 4, 8, 0, 0, 0, 0, 0},
  ['*' - RVN_UI_FIRST_CHAR] = {0, 21, 14, 31, 14, 21, 0, 0},
  [';' - RVN_UI_FIRST_CHAR] = {0, 0, 4, 0, 0, 4, 4, 8},
  ['<' - RVN_UI_FIRST_CHAR] = {0, 2, 4, 8, 4, 2, 0, 0},
  ['=' - RVN_UI_FIRST_CHAR] = {0, 0, 31, 0, 31, 0, 0, 0},
  ['>' - RVN_UI_FIRST_CHAR] = {0, 8, 4, 2, 4, 8, 0, 0},
  ['?' - RVN_UI_FIRST_CHAR] = {14, 17, 1, 2, 4, 0, 4, 0},
  ['@' - RVN_UI_FIRST_CHAR] = {14, 17, 23, 21, 23, 16, 14, 0},
  ['\\' - RVN_UI_FIRST_CHAR] = {16, 16, 8, 4, 2, 1, 1, 0},
  ['^' - RVN_UI_FIRST_CHAR] = {4, 10, 17, 0, 0, 0, 0, 0},
  ['`' - RVN_UI_FIRST_CHAR] = {8, 4, 2, 0, 0, 0, 0, 0},
  ['{' - RVN_UI_FIRST_CHAR] = {6, 8, 8, 16, 8, 8, 6, 0},
  ['|' - RVN_UI_FIRST_CHAR] = {4, 4, 4, 4, 4, 4, 4, 0},
  ['}' - RVN_UI_FIRST_CHAR] = {12, 2, 2, 1, 2, 2, 12, 0},
  ['~' - RVN_UI_FIRST_CHAR] = {0, 0, 0, 9, 22, 0, 0, 0},
};

static int font_init_winfont(struct rvn_ui_font *f, const struct rvn_ui_font_spec *spec)
{
  static const uint8_t box[8] = {31, 17, 17, 17, 17, 17, 31};
  static const uint8_t blank[8] = {0};
  uint32_t gh = spec->win_size < 8u ? 8u : (spec->win_size > 48u ? 48u : spec->win_size);
  int is_serif = contains_ci(spec->win_face, "times") || contains_ci(spec->win_face, "serif");
  uint32_t bw = (gh * 5u + 4u) / 8u;
  if (bw < 5u)
    bw = 5u;
  uint32_t slant = spec->italics ? (gh - 1u) / 4u : 0u;
  uint32_t bold_add = spec->bold ? 1u : 0u;
  uint32_t serif_pad = is_serif ? 1u : 0u;
  uint32_t gw = bw + bold_add + slant + serif_pad + 1u;
  struct rvn_ui_font tmp = {0};

  for (unsigned ch = ' '; ch <= '~'; ++ch) {
    const uint8_t *rows = winfont_extra_rows[ch - RVN_UI_FIRST_CHAR];
    if (memcmp(rows, blank, sizeof(blank)) == 0)
      rows = builtin_rows[ch - RVN_UI_FIRST_CHAR];
    if (memcmp(rows, blank, sizeof(blank)) == 0 && ch != ' ')
      rows = box;
    uint8_t *rgba = calloc(gw * gh * 4u, 1);
    if (!rgba) {
      rvn_ui_font_free(&tmp);
      return -1;
    }
    for (uint32_t y = 0; y < gh; ++y) {
      uint32_t sy = (y * 8u) / gh;
      for (uint32_t x = 0; x < bw; ++x) {
        uint32_t sx = (x * 5u) / bw;
        int ink = ((rows[sy] << sx) & 16u) != 0;
        uint32_t dx = serif_pad + x + (spec->italics ? (gh - 1u - y) / 4u : 0u);
        if (!ink)
          continue;
        set_glyph_white(rgba, gw, gh, dx, y);
        if (spec->bold)
          set_glyph_white(rgba, gw, gh, dx + 1u, y);
        if (is_serif && (y == 0 || y == gh - 2u) && rows[sy] != 31u) {
          set_glyph_white(rgba, gw, gh, dx + 1u, y);
          if (dx > 0)
            set_glyph_white(rgba, gw, gh, dx - 1u, y);
        }
      }
    }
    tmp.glyphs[ch - RVN_UI_FIRST_CHAR] = (struct rvn_ui_glyph){(uint16_t)gw, (uint16_t)gh, 0, rgba};
  }
  tmp.line_height = (uint16_t)gh;
  tmp.space_advance = (uint16_t)(bw + bold_add + 1u);
  rvn_ui_font_free(f);
  *f = tmp;
  return 0;
}

int rvn_ui_font_load_spec(struct rvn_ui_font *f, const struct rvn_vfs *vfs,
                          const struct rvn_ui_font_spec *spec)
{
  return rvn_ui_font_load_spec_style(f, vfs, spec, RVN_UI_FONT_NORMAL);
}

int rvn_ui_font_load_spec_style(struct rvn_ui_font *f, const struct rvn_vfs *vfs,
                                const struct rvn_ui_font_spec *spec,
                                enum rvn_ui_font_style style)
{
  if (!f || !spec || (unsigned)style > RVN_UI_FONT_SELECT ||
      (spec->draw_mode & ~RVN_UI_DM_SUPPORTED_MASK))
    return -1;
  int result;
  if (spec->is_winfont) {
    result = font_init_winfont(f, spec);
  } else {
    const char *path = spec->normal_dat;
    switch (style) {
      case RVN_UI_FONT_NORMAL: break;
      case RVN_UI_FONT_SHADOW: path = spec->shadow_dat; break;
      case RVN_UI_FONT_GLOW: path = spec->glow_dat; break;
      case RVN_UI_FONT_SELECT: path = spec->select_dat; break;
    }
    result = rvn_ui_font_load_vfs(f, vfs, *path ? path : spec->normal_dat);
  }
  if (result)
    return result;
  f->line_extra = spec->line_extra;
  f->char_extra = spec->char_extra;
  f->draw_mode = spec->draw_mode;
  if (style == RVN_UI_FONT_GLOW && spec->has_gcolor) {
    f->def_r = spec->gr;
    f->def_g = spec->gg;
    f->def_b = spec->gb;
    f->has_tint = 1;
  } else if (style == RVN_UI_FONT_SELECT && spec->has_scolor) {
    f->def_r = spec->sr;
    f->def_g = spec->sg;
    f->def_b = spec->sb;
    f->has_tint = 1;
  } else if (spec->has_color) {
    f->def_r = spec->r;
    f->def_g = spec->g;
    f->def_b = spec->b;
    f->has_tint = 1;
  }
  return 0;
}

static const struct rvn_ui_glyph *resolve_glyph(const struct rvn_ui_font *f,
                                               unsigned char ch)
{
  if (ch <= RVN_UI_FIRST_CHAR || ch >= RVN_UI_FIRST_CHAR + RVN_UI_CHAR_COUNT)
    return NULL;
  const struct rvn_ui_glyph *glyph = &f->glyphs[ch - RVN_UI_FIRST_CHAR];
  if (!glyph->rgba && ch >= 'a' && ch <= 'z')
    glyph = &f->glyphs['A' + (ch - 'a') - RVN_UI_FIRST_CHAR];
  return glyph->rgba ? glyph : NULL;
}

static unsigned glyph_start(const struct rvn_ui_font *f, int64_t pen)
{
  return pen > 0 ? 1u + (unsigned)f->char_extra : 0u;
}

static unsigned glyph_advance(const struct rvn_ui_font *f,
                              const struct rvn_ui_glyph *glyph)
{
  return glyph ? glyph->w : f->space_advance;
}

static unsigned line_step(const struct rvn_ui_font *f)
{
  return (unsigned)f->line_height + f->line_extra;
}

void rvn_ui_measure_text(const struct rvn_ui_font *f, const char *text,
                         uint32_t *out_w, uint32_t *out_h)
{
  int64_t pen = 0, width = 0, top = 0, bottom = 0;
  if (f && text && *text) {
    int64_t baseline = 0;
    int32_t line_bottom = f->line_height;
    for (; *text; ++text) {
      if (*text == '\n') {
        if (baseline + line_bottom > bottom)
          bottom = baseline + line_bottom;
        pen = 0;
        if (baseline < UINT32_MAX)
          baseline += line_step(f);
        line_bottom = f->line_height;
      } else {
        const struct rvn_ui_glyph *glyph = resolve_glyph(f, (unsigned char)*text);
        if (glyph) {
          if (baseline + glyph->y_off < top)
            top = baseline + glyph->y_off;
          int32_t glyph_bottom = (int32_t)glyph->y_off + glyph->h;
          if (glyph_bottom > line_bottom)
            line_bottom = glyph_bottom;
        }
        if (pen < UINT32_MAX)
          pen += glyph_start(f, pen) + glyph_advance(f, glyph);
        if (pen > width)
          width = pen;
      }
    }
    if (baseline + line_bottom > bottom)
      bottom = baseline + line_bottom;
  }
  if (out_w)
    *out_w = width > UINT32_MAX ? UINT32_MAX : (uint32_t)width;
  if (out_h)
    *out_h = bottom - top > UINT32_MAX ? UINT32_MAX : (uint32_t)(bottom - top);
}

static int valid_frame(const struct rvn_frame *fb)
{
  return fb && fb->px && fb->w && fb->h &&
         fb->w <= RVN_SCENE_MAX_DIM && fb->h <= RVN_SCENE_MAX_DIM;
}

static void blend_pixel(uint8_t *dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
  unsigned inv = 255u - a;
  unsigned out_a = a + (dst[3] * inv + 127u) / 255u;
  if (!out_a) {
    memset(dst, 0, 4);
  } else if (dst[3] == 255u || a == 255u) {
    dst[0] = (uint8_t)((r * a + dst[0] * inv + 127u) / 255u);
    dst[1] = (uint8_t)((g * a + dst[1] * inv + 127u) / 255u);
    dst[2] = (uint8_t)((b * a + dst[2] * inv + 127u) / 255u);
    dst[3] = 255;
  } else {
    const uint8_t src[] = {r, g, b};
    unsigned den = out_a * 255u;
    for (unsigned ch = 0; ch < 3; ++ch) {
      unsigned num_c = (unsigned)src[ch] * a * 255u +
                       (unsigned)dst[ch] * dst[3] * inv;
      unsigned channel = (num_c + den / 2u) / den;
      /* Rounding the output alpha down can push the quotient above 255. */
      dst[ch] = (uint8_t)(channel > 255u ? 255u : channel);
    }
    dst[3] = (uint8_t)out_a;
  }
}

static void draw_rect(struct rvn_frame *fb, int64_t x, int64_t y, int32_t w, int32_t h,
                      uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
  int64_t right = x + w, bottom = y + h;
  if (right > fb->w)
    right = fb->w;
  if (bottom > fb->h)
    bottom = fb->h;
  if (x < 0)
    x = 0;
  if (y < 0)
    y = 0;
  if (x >= right || y >= bottom)
    return;

  for (int64_t row = y; row < bottom; ++row) {
    uint8_t *dst = fb->px + ((size_t)row * fb->w + (size_t)x) * 4u;
    for (int64_t col = x; col < right; ++col, dst += 4)
      blend_pixel(dst, r, g, b, a);
  }
}

int rvn_ui_draw_rect(struct rvn_frame *fb, int32_t x, int32_t y, int32_t w, int32_t h,
                     uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
  if (!valid_frame(fb))
    return -1;
  if (w > 0 && h > 0 && a)
    draw_rect(fb, x, y, w, h, r, g, b, a);
  return 0;
}

static void draw_glyph(struct rvn_frame *fb, const struct rvn_ui_glyph *glyph,
                       int64_t x, int64_t y, int32_t right, int32_t top, int32_t bottom,
                       uint8_t r, uint8_t g, uint8_t b, uint32_t draw_mode)
{
  if (draw_mode & RVN_UI_DM_NODRAW)
    return;
  y += glyph->y_off;
  if (x >= right || x + glyph->w <= 0 || y >= bottom || y + glyph->h <= top)
    return;
  for (unsigned row = 0; row < glyph->h; ++row) {
    int64_t dy = y + row;
    if (dy < top || dy >= bottom)
      continue;
    for (unsigned col = 0; col < glyph->w; ++col) {
      int64_t dx = x + col;
      if (dx < 0 || dx >= right)
        continue;
      const uint8_t *src = glyph->rgba + ((size_t)row * glyph->w + col) * 4u;
      if (!src[3])
        continue;
      uint8_t a = src[3];
      if (draw_mode & RVN_UI_DM_TRANSLUCENT)
        a = (uint8_t)((src[3] + 1u) >> 1);
      unsigned lum = luminance(src);
      uint8_t *dst = fb->px + ((size_t)dy * fb->w + (size_t)dx) * 4u;
      uint8_t cr = (uint8_t)(r * lum / 255u);
      uint8_t cg = (uint8_t)(g * lum / 255u);
      uint8_t cb = (uint8_t)(b * lum / 255u);
      if (draw_mode & RVN_UI_DM_ALPHALIGHTEN) {
        uint8_t tmp[4];
        memcpy(tmp, dst, 4);
        blend_pixel(tmp, cr, cg, cb, a);
        for (unsigned c = 0; c < 3; ++c) {
          if (tmp[c] > dst[c])
            dst[c] = tmp[c];
        }
        if (tmp[3] > dst[3])
          dst[3] = tmp[3];
      } else {
        blend_pixel(dst, cr, cg, cb, a);
      }
    }
  }
}

static void apply_font_tint(const struct rvn_ui_font *f,
                            uint8_t *r, uint8_t *g, uint8_t *b)
{
  if (!f->has_tint)
    return;
  *r = (uint8_t)(((unsigned)*r * f->def_r + 127u) / 255u);
  *g = (uint8_t)(((unsigned)*g * f->def_g + 127u) / 255u);
  *b = (uint8_t)(((unsigned)*b * f->def_b + 127u) / 255u);
}

static void draw_text_clipped(struct rvn_frame *fb, const struct rvn_ui_font *f,
                              int32_t x, int32_t y, int32_t right, int32_t row_height,
                              uint8_t r, uint8_t g, uint8_t b, const char *text)
{
  apply_font_tint(f, &r, &g, &b);
  if (right > (int32_t)fb->w)
    right = (int32_t)fb->w;
  int32_t top = row_height ? y : 0;
  int32_t bottom = (int32_t)fb->h;
  if (row_height && y + row_height < bottom)
    bottom = y + row_height;
  int64_t pen = 0, baseline = y;
  for (; *text && baseline + INT16_MIN < bottom; ++text) {
    if (*text == '\n') {
      if (row_height)
        break;
      pen = 0;
      baseline += line_step(f);
    } else if (x + pen < right) {
      const struct rvn_ui_glyph *glyph = resolve_glyph(f, (unsigned char)*text);
      pen += glyph_start(f, pen);
      if (glyph)
        draw_glyph(fb, glyph, x + pen, baseline, right, top, bottom, r, g, b,
                   f->draw_mode);
      pen += glyph_advance(f, glyph);
    }
  }
}

int rvn_ui_draw_text(struct rvn_frame *fb, const struct rvn_ui_font *f,
                     int32_t x, int32_t y, uint8_t r, uint8_t g, uint8_t b,
                     const char *text)
{
  if (!valid_frame(fb) || !f || !f->line_height || !text)
    return -1;
  draw_text_clipped(fb, f, x, y, (int32_t)fb->w, 0, r, g, b, text);
  return 0;
}

static unsigned char map_text_byte(unsigned char ch)
{
  switch (ch) {
    case 0x91: case 0x92: return '\'';
    case 0x93: case 0x94: return '"';
    case 0x96: case 0x97: return '-';
    case 0xA0: case '\t': case '\r': return ' ';
    default: return ch >= 0x80 ? '?' : ch;
  }
}

int rvn_ui_draw_text_wrapped(struct rvn_frame *fb, const struct rvn_ui_font *f,
                             int32_t x, int32_t y, uint32_t max_w,
                             uint8_t r, uint8_t g, uint8_t b, const char *text,
                             uint32_t *out_h)
{
  if (out_h)
    *out_h = 0;
  if (!valid_frame(fb) || !f || !f->line_height || !max_w || !text)
    return -1;
  apply_font_tint(f, &r, &g, &b);

  int64_t right = (int64_t)x + max_w;
  int32_t clip_right = right < fb->w ? (int32_t)right : (int32_t)fb->w;
  int64_t baseline = y;
  size_t lines = 0;
  const char *p = text;
  while (*p) {
    if (*p != '\n') {
      const char *end = p, *q = p;
      int64_t pen = 0;
      for (; *q && *q != '\n'; ++q) {
        const struct rvn_ui_glyph *glyph = resolve_glyph(f, map_text_byte((unsigned char)*q));
        pen += glyph_start(f, pen) + glyph_advance(f, glyph);
        if (pen > max_w)
          break;
        if (!q[1] || q[1] == '\n' ||
            (!strchr(" \t\r", *q) && strchr(" \t\r", q[1])))
          end = q + 1;
      }
      if (end == p)
        end = q == p ? p + 1 : q;

      pen = 0;
      for (; p < end; ++p) {
        const struct rvn_ui_glyph *glyph = resolve_glyph(f, map_text_byte((unsigned char)*p));
        pen += glyph_start(f, pen);
        if (glyph)
          draw_glyph(fb, glyph, x + pen, baseline, clip_right, 0, (int32_t)fb->h,
                     r, g, b, f->draw_mode);
        pen += glyph_advance(f, glyph);
      }
      p += strspn(p, " \t\r");
    }
    if (*p == '\n')
      ++p;
    ++lines;
    baseline += line_step(f);
  }
  if (out_h) {
    uint64_t total_h = lines ? (uint64_t)(lines - 1u) * line_step(f) + f->line_height : 0u;
    *out_h = total_h > UINT32_MAX ? UINT32_MAX : (uint32_t)total_h;
  }
  return 0;
}

int rvn_ui_draw_bar(struct rvn_frame *fb, int32_t x, int32_t y, int32_t w, int32_t h,
                    int32_t cur, int32_t max, uint8_t fill_r, uint8_t fill_g,
                    uint8_t fill_b)
{
  if (w < 3 || h < 3 || rvn_ui_draw_rect(fb, x, y, w, h, 12, 12, 14, 255))
    return -1;

  int32_t inner_w = w - 2, inner_h = h - 2;
  int64_t inner_x = (int64_t)x + 1, inner_y = (int64_t)y + 1;
  draw_rect(fb, inner_x, inner_y, inner_w, inner_h, 44, 44, 48, 255);
  if (max > 0 && cur > 0) {
    int32_t fill_w = cur >= max ? inner_w : (int32_t)((int64_t)inner_w * cur / max);
    draw_rect(fb, inner_x, inner_y, fill_w ? fill_w : 1, inner_h,
              fill_r, fill_g, fill_b, 255);
  }
  return 0;
}

int rvn_ui_draw_coop_hud(struct rvn_frame *fb, const struct rvn_ui_font *f,
                         const struct rvn_coop_world *cw)
{
  if (!valid_frame(fb) || !f || !f->line_height || !cw || !cw->on)
    return -1;

  static const uint8_t colors[][3] = {
    {195, 54, 49}, {64, 164, 64}, {57, 110, 211}
  };
  const int32_t h = (int32_t)fb->h;
  const int32_t strip_h = h < RVN_COOP_HUD_MARGIN ? h : RVN_COOP_HUD_MARGIN;
  const int32_t top = h - strip_h;
  const int32_t bar_h = strip_h < 24 ? strip_h / 4 : 6;
  for (unsigned s = 0; s < RVN_COOP_PLAYERS; ++s) {
    const struct rvn_coop_seat *seat = &cw->seats[s];
    if (!seat->active)
      continue;

    const int32_t left = (int32_t)((uint64_t)fb->w * s / RVN_COOP_PLAYERS);
    const int32_t right = (int32_t)((uint64_t)fb->w * (s + 1) / RVN_COOP_PLAYERS);
    const int32_t width = right - left;
    if (!width)
      continue;

    const int32_t pad = width >= 7 ? 2 : 0;
    const int32_t bar_w = width - 2 * pad;
    const int draw_bars = bar_w >= 3 && bar_h >= 3;
    const int32_t bars_top = draw_bars ? h - 3 * bar_h : h;
    char header[16];
    snprintf(header, sizeof header, "P%u%s%s%s", s + 1,
             s == cw->owner ? "*" : "", seat->alive ? "" : " DEAD",
             seat->connected ? "" : " DISC");
    draw_rect(fb, left, top, width, strip_h, 16, 16, 20, 192);
    draw_text_clipped(fb, f, left + pad, top, right, bars_top - top,
                      255, 255, 255, header);

    if (draw_bars) {
      const int32_t cur[] = {seat->hp, seat->stamina, seat->mana};
      const int32_t max[] = {seat->max_hp, seat->max_stamina, seat->max_mana};
      for (int32_t i = 0; i < 3; ++i)
        rvn_ui_draw_bar(fb, left + pad, bars_top + i * bar_h, bar_w, bar_h,
                        cur[i], max[i], colors[i][0], colors[i][1], colors[i][2]);
    }
  }
  return 0;
}

int rvn_ui_draw_hud(struct rvn_frame *fb, const struct rvn_ui_font *f,
                    const struct rvn_ui_hud_state *hud)
{
  if (!valid_frame(fb) || !f || !f->line_height || !hud)
    return -1;

  static const struct {
    const char *label;
    uint8_t r, g, b;
  } styles[] = {
    {"HP", 195, 54, 49},
    {"STM", 64, 164, 64},
    {"MANA", 57, 110, 211},
  };
  const int32_t cur[] = {hud->hp, hud->stamina, hud->mana};
  const int32_t max[] = {hud->max_hp, hud->max_stamina, hud->max_mana};

  const int32_t pad = 6, bar_h = 6, panel_w = 172;
  const int32_t step = (int32_t)line_step(f) + 2;
  const int32_t panel_h = 2 * pad + 2 * step + 3 * (step + bar_h);
  int32_t y = 2 * pad;
  char label[80];
  rvn_ui_draw_rect(fb, pad, pad, panel_w, panel_h, 16, 16, 20, 192);
  draw_text_clipped(fb, f, 2 * pad, y, panel_w, step, 255, 255, 255,
                    hud->actor_name ? hud->actor_name : "");
  y += step;
  draw_text_clipped(fb, f, 2 * pad, y, panel_w, step, 210, 210, 210,
                    hud->state_label ? hud->state_label : "");
  y += step;
  for (size_t i = 0; i < sizeof styles / sizeof *styles; ++i) {
    snprintf(label, sizeof label, "%s %" PRId32 "/%" PRId32,
             styles[i].label, cur[i], max[i]);
    draw_text_clipped(fb, f, 2 * pad, y, panel_w, step, 255, 255, 255, label);
    y += step;
    rvn_ui_draw_bar(fb, 2 * pad, y, 160, bar_h, cur[i], max[i],
                    styles[i].r, styles[i].g, styles[i].b);
    y += bar_h;
  }

  snprintf(label, sizeof label, "LVL %" PRId32 " (%" PRId32 ",%" PRId32 ",%" PRId32 ")",
           hud->level, hud->x, hud->y, hud->z);
  int64_t bottom_y = (int64_t)fb->h - pad - f->line_height;
  if (bottom_y < 0)
    bottom_y = 0;
  if (bottom_y > INT32_MAX)
    bottom_y = INT32_MAX;
  rvn_ui_draw_text(fb, f, pad, (int32_t)bottom_y, 255, 255, 255, label);

  if (hud->target_name && *hud->target_name && hud->target_max_hp > 0) {
    int32_t screen_w = (int32_t)fb->w;
    int32_t left = 2 * pad + panel_w, right = screen_w - pad;
    int32_t target_y = pad;
    if (right - left < 64) {
      left = pad;
      target_y = pad + panel_h + pad;
      if (target_y + step + bar_h + pad > bottom_y)
        return 0;
    }
    int32_t available = right - left;
    if (available <= 0)
      return 0;

    uint32_t name_w;
    rvn_ui_measure_text(f, hud->target_name, &name_w, NULL);
    int32_t bar_w = available < 160 ? available : 160;
    int32_t bar_x = (screen_w - bar_w) / 2;
    int32_t name_x = (screen_w - (name_w > (uint32_t)available ? available : (int32_t)name_w)) / 2;
    if (bar_x < left)
      bar_x = left;
    if (name_x < left)
      name_x = left;
    draw_text_clipped(fb, f, name_x, target_y, right, step, 255, 255, 255,
                      hud->target_name);
    if (bar_w >= 3)
      rvn_ui_draw_bar(fb, bar_x, target_y + step, bar_w, bar_h,
                      hud->target_hp, hud->target_max_hp, 195, 54, 49);
  }
  return 0;
}
