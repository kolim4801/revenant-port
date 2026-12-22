/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "fmt/cgsr.h"
#include "vfs/vfs.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define CHECK(cond) do { \
  if (!(cond)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; } \
} while (0)

enum { CGSR_HEADER = 20, BITMAP_HEADER = 72, STATE_HEADER = 84 };

static void put16(uint8_t *b, uint16_t v)
{
  b[0] = (uint8_t)v;
  b[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *b, uint32_t v)
{
  put16(b, (uint16_t)v);
  put16(b + 2, (uint16_t)(v >> 16));
}

static void header(uint8_t *b, uint16_t offsets, uint32_t hdr_size, uint32_t data_size)
{
  memcpy(b, "CGSR", 4);
  put16(b + 4, offsets);
  put32(b + 8, data_size);
  put32(b + 12, data_size);
  put32(b + 16, hdr_size);
}

static void bitmap(uint8_t *b, uint32_t w, uint32_t h, uint32_t flags, uint32_t size)
{
  put32(b, w);
  put32(b + 4, h);
  put32(b + 16, flags);
  put32(b + 68, size);
}

static int pixels_match(const struct rvn_cgsr *c, uint32_t w, uint32_t h,
                        const void *expected)
{
  uint8_t *rgba = NULL;
  uint32_t actual_w = 0, actual_h = 0;
  enum rvn_cgsr_err err = rvn_cgsr_decode_rgba(c, 0, &rgba, &actual_w, &actual_h);
  int ok = err == RVN_CGSR_OK && rgba && actual_w == w && actual_h == h &&
    memcmp(rgba, expected, (size_t)w * h * 4u) == 0;
  free(rgba);
  return ok;
}

static enum rvn_cgsr_err decode_result(const struct rvn_cgsr *c)
{
  uint8_t *rgba = NULL;
  uint32_t w = 0, h = 0;
  enum rvn_cgsr_err err = rvn_cgsr_decode_rgba(c, 0, &rgba, &w, &h);
  free(rgba);
  return err;
}

static int palettized(struct rvn_cgsr *c)
{
  enum { PALETTE_BYTES = 512, PAYLOAD = BITMAP_HEADER + 2 + PALETTE_BYTES };
  size_t len = CGSR_HEADER + 4 + PAYLOAD;
  uint8_t *buf = malloc(len);
  CHECK(buf);
  memset(buf, 0, len);
  header(buf, 1, 0, PAYLOAD);
  uint8_t *bm = buf + CGSR_HEADER + 4;
  bitmap(bm, 2, 1, RVN_BM_8BIT, 2);
  put32(bm + 60, PALETTE_BYTES);
  put32(bm + 64, BITMAP_HEADER + 2 - 64);
  bm[BITMAP_HEADER + 1] = 1;
  put16(bm + BITMAP_HEADER + 2, 0x001f);
  put16(bm + BITMAP_HEADER + 4, 0x7e21);
  enum rvn_cgsr_err first = rvn_cgsr_parse(buf, len, c);
  uint64_t digest = rvn_cgsr_hash(c);
  enum rvn_cgsr_err second = rvn_cgsr_parse(buf, len, c);
  uint64_t again = rvn_cgsr_hash(c);
  bm[BITMAP_HEADER + 4] ^= 1;
  enum rvn_cgsr_err changed = rvn_cgsr_parse(buf, len, c);
  uint64_t different = rvn_cgsr_hash(c);
  bm[BITMAP_HEADER + 4] ^= 1;
  enum rvn_cgsr_err restored = rvn_cgsr_parse(buf, len, c);
  free(buf);
  CHECK(first == RVN_CGSR_OK && second == RVN_CGSR_OK &&
        changed == RVN_CGSR_OK && restored == RVN_CGSR_OK);
  CHECK(digest && digest == again && digest != different && digest == rvn_cgsr_hash(c));
  CHECK(c->kind == RVN_CGSR_KIND_BITMAPS && c->n_offsets == 1 &&
        c->bitmaps[0].flags == RVN_BM_8BIT && c->bitmaps[0].pal_size == PALETTE_BYTES);
  const uint8_t expected[][4] = {{0, 0, 255, 0}, {255, 140, 8, 255}};
  CHECK(pixels_match(c, 2, 1, expected));
  return 0;
}

static int unchunked(struct rvn_cgsr *c)
{
  enum { STREAM_START = 2, E2_OFF = 6 };
  const uint8_t rle[] = {
    0xf0, 0xf1,                       /* Escape bytes */
    7, 0xf0, 0x81, 0xf0, 2, 19,      /* Literal, skip, repeat */
    0xf1, 2, 2, 0,                    /* Copy the raw repeat count and value */
    0xf1, 1, 10, 0, 0xf0, 0x00,      /* Copy the first literal, then EOL */
    23, 0xf0, 0x86, 0xf0, 0x00
  };
  uint8_t buf[CGSR_HEADER + 4 + BITMAP_HEADER + sizeof rle] = {0};
  header(buf, 1, 0, BITMAP_HEADER + sizeof rle);
  uint8_t *bm = buf + CGSR_HEADER + 4;
  bitmap(bm, 7, 2, 0x4001u, sizeof rle);
  memcpy(bm + BITMAP_HEADER, rle, sizeof rle);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);
  const uint8_t expected[14][4] = {
    {7, 7, 7, 255}, {0}, {19, 19, 19, 255}, {19, 19, 19, 255},
    {2, 2, 2, 255}, {19, 19, 19, 255}, {7, 7, 7, 255}, {23, 23, 23, 255}
  };
  CHECK(pixels_match(c, 7, 2, expected));

  const uint16_t invalid_distances[] = {0, E2_OFF + 1, 1};
  for (size_t i = 0; i < sizeof invalid_distances / sizeof invalid_distances[0]; ++i) {
    put16(bm + BITMAP_HEADER + STREAM_START + E2_OFF + 2, invalid_distances[i]);
    CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);
    CHECK(decode_result(c) == RVN_CGSR_ERR_FORMAT);
  }
  return 0;
}

static int chunked(struct rvn_cgsr *c)
{
  enum { W = 66, H = 2, SLACK = 3 };
  const uint8_t first_rows[] = {
    0, 0, 0, 0, 0xf0, 0xf1,
    9, 10, 0xf0, 0xbe, 0xf0, 0,
    20, 0xf1, 2, 7, 0, 0xf0, 0xbd, 0xf0, 0
  };
  const uint8_t empty_row[] = {0xf0, 0xc0, 0xf0, 0};
  uint8_t stream[sizeof first_rows + 62 * sizeof empty_row];
  memcpy(stream, first_rows, sizeof first_rows);
  for (size_t pos = sizeof first_rows; pos < sizeof stream; pos += sizeof empty_row)
    memcpy(stream + pos, empty_row, sizeof empty_row);

  enum { ENTRY = 16, TABLE_END = 20, DATA_SIZE = TABLE_END + sizeof stream };
  uint8_t buf[CGSR_HEADER + STATE_HEADER + 4 + BITMAP_HEADER + DATA_SIZE + SLACK] = {0};
  header(buf, 1, STATE_HEADER, BITMAP_HEADER + DATA_SIZE);
  put32(buf + CGSR_HEADER + 4, 1);
  put16(buf + CGSR_HEADER + 8 + 0x2c, W);
  put16(buf + CGSR_HEADER + 8 + 0x2e, H);
  uint8_t *bm = buf + CGSR_HEADER + STATE_HEADER + 4;
  bitmap(bm, W, H, 0xc001u, DATA_SIZE);
  uint8_t *data = bm + BITMAP_HEADER;
  put32(data, 5);
  put32(data + 4, 2);
  put32(data + 8, 1);
  put32(data + ENTRY, TABLE_END - ENTRY);
  memcpy(data + TABLE_END, stream, sizeof stream);
  memset(data + DATA_SIZE, 0xa5, SLACK);

  static const uint8_t expected[W * H][4] = {
    [64] = {9, 9, 9, 255}, [65] = {10, 10, 10, 255},
    [W + 64] = {20, 20, 20, 255}, [W + 65] = {9, 9, 9, 255}
  };
  for (unsigned corrupt = 0; corrupt <= 1; ++corrupt) {
    uint32_t raw_w = corrupt ? 0xaaaaaaaau : W;
    uint32_t raw_h = corrupt ? 0xaaaaaaaau : H;
    put32(bm, raw_w);
    put32(bm + 4, raw_h);
    CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);
    CHECK(c->tail_slack == SLACK && c->data_base + c->data_size == sizeof buf - SLACK);
    CHECK(c->state_count == 1 && c->states[0].width == W && c->states[0].height == H);
    CHECK(c->bitmaps[0].dim_corrupt == corrupt && c->bitmaps[0].raw_width == raw_w &&
          c->bitmaps[0].raw_height == raw_h);
    CHECK(pixels_match(c, W, H, expected));
  }

  /* Move the intact chunk back one byte into the last offset entry. */
  header(buf, 1, STATE_HEADER, BITMAP_HEADER + DATA_SIZE - 1);
  bitmap(bm, W, H, 0xc001u, DATA_SIZE - 1);
  put32(data + ENTRY, TABLE_END - ENTRY - 1);
  memcpy(data + TABLE_END - 1, stream, sizeof stream);
  CHECK(rvn_cgsr_parse(buf, sizeof buf - 1, c) == RVN_CGSR_OK);
  CHECK(decode_result(c) == RVN_CGSR_ERR_FORMAT);
  return 0;
}

static int truecolor(struct rvn_cgsr *c)
{
  uint8_t buf[CGSR_HEADER + 4 + BITMAP_HEADER + 16] = {0};
  uint8_t *bm = buf + CGSR_HEADER + 4, *data = bm + BITMAP_HEADER;
  for (unsigned stride = 2; stride <= 4; stride += 2) {
    for (unsigned alpha = 0; alpha <= 1; ++alpha) {
      unsigned size = stride * 2;
      unsigned payload = BITMAP_HEADER + size + 2 * alpha;
      header(buf, 1, 0, payload);
      bitmap(bm, 1, 2, RVN_BM_16BIT | (alpha ? RVN_BM_ALPHA : 0), size);
      put32(bm + 36, 2 * alpha);
      put32(bm + 40, BITMAP_HEADER + size - 40);
      memset(data, 0xff, 10);
      put16(data, 0x7c00);
      put16(data + stride, 0x03ff);
      data[size] = 0;
      data[size + 1] = 127;
      CHECK(rvn_cgsr_parse(buf, CGSR_HEADER + 4 + payload, c) == RVN_CGSR_OK);
      CHECK(c->bitmaps[0].alpha_size == 2 * alpha);
      const uint8_t expected[][4] = {{255, 0, 0, alpha ? 0 : 255},
                                    {0, 255, 255, alpha ? 127 : 255}};
      CHECK(pixels_match(c, 1, 2, expected));
    }
  }
  header(buf, 1, 0, BITMAP_HEADER + 5);
  bitmap(bm, 2, 1, RVN_BM_16BIT | RVN_BM_ALPHA, 4);
  put32(bm + 36, 1);
  put32(bm + 40, BITMAP_HEADER + 4 - 40);
  CHECK(rvn_cgsr_parse(buf, CGSR_HEADER + 4 + BITMAP_HEADER + 5, c) == RVN_CGSR_OK);
  CHECK(c->bitmaps[0].alpha_size == 1);
  CHECK(decode_result(c) == RVN_CGSR_ERR_FORMAT);

  header(buf, 1, 0, BITMAP_HEADER + 4);
  bitmap(bm, 2, 1, 0x10000u, 4);
  put32(bm + 36, 0);
  put16(data, 0xa37f);
  put16(data + 2, 0x0f10);
  CHECK(rvn_cgsr_parse(buf, CGSR_HEADER + 4 + BITMAP_HEADER + 4, c) == RVN_CGSR_OK);
  const uint8_t expected[][4] = {{51, 119, 255, 170}, {255, 17, 0, 0}};
  CHECK(pixels_match(c, 2, 1, expected));

  bitmap(bm, 2, 1, 0, 4);
  CHECK(rvn_cgsr_parse(buf, CGSR_HEADER + 4 + BITMAP_HEADER + 4, c) == RVN_CGSR_OK);
  CHECK(decode_result(c) == RVN_CGSR_ERR_UNSUPPORTED);

  const uint8_t odd_width[6][4] = {
    {255, 0, 0, 255}, {255, 0, 0, 255}, {255, 0, 0, 255},
    {0, 255, 255, 255}, {0, 255, 255, 255}, {0, 255, 255, 255}
  };
  for (unsigned size = 12; size <= 16; size += 2) {
    unsigned payload = BITMAP_HEADER + size;
    header(buf, 1, 0, payload);
    bitmap(bm, 3, 2, RVN_BM_16BIT, size);
    memset(data, 0xff, 16);
    for (unsigned x = 0; x < 3; ++x) {
      put16(data + 2 * x, 0x7c00);
      put16(data + size / 2 + 2 * x, 0x03ff);
    }
    CHECK(rvn_cgsr_parse(buf, CGSR_HEADER + 4 + payload, c) == RVN_CGSR_OK);
    if (size == 14)
      CHECK(decode_result(c) == RVN_CGSR_ERR_FORMAT);
    else
      CHECK(pixels_match(c, 3, 2, odd_width));
  }
  return 0;
}

static int i3d(struct rvn_cgsr *c)
{
  enum { TABLE_START = 52, PAYLOAD = TABLE_START + 5 * 4 };
  uint8_t buf[CGSR_HEADER + 8 + PAYLOAD] = {0};
  header(buf, 0, 8, PAYLOAD);
  uint8_t *data = buf + CGSR_HEADER + 8;
  put32(data, 1);
  put32(data + 4, 3);
  /* Each stored offset is relative to its own field. */
  for (unsigned i = 0; i < 5; ++i) {
    put32(data + 8 + i * 8, (TABLE_START + i * 4) - (8 + i * 8));
    put32(data + 12 + i * 8, 1);
  }
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);
  CHECK(c->n_offsets == 0 && c->kind == RVN_CGSR_KIND_MODEL3D &&
        c->i3d_flags == 1 && c->i3d_version == 3);
  for (unsigned i = 0; i < 5; ++i)
    CHECK(c->i3d_tables[i].off == TABLE_START + i * 4 && c->i3d_tables[i].count == 1);
  put32(data, 0);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);
  CHECK(c->n_offsets == 0 && c->kind == RVN_CGSR_KIND_EFFECT3D && c->i3d_flags == 0);

  enum { MIN_PAYLOAD = 48 };
  header(buf, 0, 8, MIN_PAYLOAD);
  put32(data, 1);
  for (unsigned i = 0; i < 5; ++i) {
    put32(data + 8 + i * 8, MIN_PAYLOAD - (8 + i * 8));
    put32(data + 12 + i * 8, 0);
  }
  CHECK(rvn_cgsr_parse(buf, CGSR_HEADER + 8 + MIN_PAYLOAD, c) == RVN_CGSR_OK);
  CHECK(c->kind == RVN_CGSR_KIND_MODEL3D);
  for (unsigned i = 0; i < 5; ++i)
    CHECK(c->i3d_tables[i].off == MIN_PAYLOAD && c->i3d_tables[i].count == 0);

  put32(data + 12 + 4 * 8, 3);
  CHECK(rvn_cgsr_parse(buf, CGSR_HEADER + 8 + MIN_PAYLOAD, c) == RVN_CGSR_OK);
  CHECK(c->kind == RVN_CGSR_KIND_MODEL3D);
  CHECK(c->i3d_tables[4].off == MIN_PAYLOAD && c->i3d_tables[4].count == 0);
  put32(data + 12 + 4 * 8, 0);

  const struct {
    unsigned table, off, count, payload_len;
  } invalid[] = {
    {0, 44, 1, MIN_PAYLOAD},           /* Inside the fixed header. */
    {3, MIN_PAYLOAD, 1, MIN_PAYLOAD},  /* Nonempty table at EOF. */
    {4, TABLE_START, 0, PAYLOAD}       /* Inside trailing slack. */
  };
  for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; ++i) {
    unsigned field = 8 + invalid[i].table * 8;
    put32(data + field, invalid[i].off - field);
    put32(data + field + 4, invalid[i].count);
    CHECK(rvn_cgsr_parse(buf, CGSR_HEADER + 8 + invalid[i].payload_len, c) == RVN_CGSR_OK);
    CHECK(c->kind == RVN_CGSR_KIND_EFFECT3D);
    for (unsigned t = 0; t < 5; ++t)
      CHECK(c->i3d_tables[t].off == 0 && c->i3d_tables[t].count == 0);
    put32(data + field, MIN_PAYLOAD - field);
    put32(data + field + 4, 0);
  }
  return 0;
}

static int thumbnails(struct rvn_tn *tn)
{
  const uint8_t empty[4] = {0};
  uint8_t rgba[RVN_TN_PIXELS][4] = {
    [1] = {8, 140, 255, 255}, [RVN_TN_PIXELS - 1] = {255, 0, 0, 255}
  };
  for (size_t i = 0; i < RVN_TN_PIXELS; ++i)
    rgba[i][3] = 255;
  CHECK(rvn_tn_parse(NULL, 0, tn) == RVN_CGSR_OK);
  CHECK(tn->is_empty && tn->w == 24 && tn->h == 16);
  for (size_t i = 0; i < RVN_TN_PIXELS; ++i) {
    CHECK(tn->raw555[i] == 0);
    CHECK(memcmp(tn->rgba + i * 4, empty, sizeof empty) == 0);
  }
  uint8_t *buf = malloc(RVN_TN_BYTES);
  CHECK(buf);
  memset(buf, 0, RVN_TN_BYTES);
  put16(buf + 2, 0x063f);
  put16(buf + RVN_TN_BYTES - 2, 0x7c00);
  enum rvn_cgsr_err valid = rvn_tn_parse(buf, RVN_TN_BYTES, tn);
  enum rvn_cgsr_err invalid = rvn_tn_parse(buf, RVN_TN_BYTES - 1, tn);
  enum rvn_cgsr_err no_out = rvn_tn_parse(buf, RVN_TN_BYTES, NULL);
  free(buf);
  CHECK(valid == RVN_CGSR_OK && invalid == RVN_CGSR_ERR_FORMAT && no_out == RVN_CGSR_ERR_ARG);
  CHECK(rvn_tn_parse(NULL, RVN_TN_BYTES, tn) == RVN_CGSR_ERR_ARG);
  CHECK(!tn->is_empty && tn->w == 24 && tn->h == 16 && tn->raw555[0] == 0 &&
        tn->raw555[1] == 0x063f && tn->raw555[RVN_TN_PIXELS - 1] == 0x7c00);
  CHECK(memcmp(tn->rgba, rgba, sizeof rgba) == 0);
  return 0;
}

static int hdrs(struct rvn_hdrs *h)
{
  enum { HDR_OFF = 96, HDR_SIZE = 2, THUMB_OFF = 102, THUMB_SIZE = 3 };
  uint8_t buf[THUMB_OFF + THUMB_SIZE] = {0};
  memcpy(buf, "HDRS", 4);
  put32(buf + 8, 1);
  put32(buf + 92, HDR_SIZE);
  buf[HDR_OFF] = 0xab;
  put32(buf + 98, THUMB_SIZE);
  buf[THUMB_OFF] = 0xcd;
  CHECK(rvn_hdrs_parse(NULL, 0, h) == RVN_CGSR_ERR_ARG);
  CHECK(rvn_hdrs_parse(buf, sizeof buf, NULL) == RVN_CGSR_ERR_ARG);
  for (uint32_t version = 1; version <= 2; ++version) {
    put32(buf + 4, version);
    memset(buf + 12, 0, 80);
    memcpy(buf + 12, "item.i2d", sizeof "item.i2d");
    size_t len = version == 1 ? HDR_OFF + HDR_SIZE : sizeof buf;
    CHECK(rvn_hdrs_parse(buf, len, h) == RVN_CGSR_OK);
    CHECK(h->version == version && h->count == 1 && strcmp(h->entries[0].path, "item.i2d") == 0);
    CHECK(h->entries[0].hdr_off == HDR_OFF && h->entries[0].hdr_size == HDR_SIZE);
    CHECK(h->entries[0].thumb_off == (version == 2 ? THUMB_OFF : 0) &&
          h->entries[0].thumb_size == (version == 2 ? THUMB_SIZE : 0));
    CHECK(rvn_hdrs_parse(buf, RVN_CGSR_MAX_BYTES + 1, h) == RVN_CGSR_ERR_LIMIT);
    for (size_t i = 0; i < len; ++i)
      CHECK(rvn_hdrs_parse(buf, i, h) == RVN_CGSR_ERR_FORMAT);
    memset(buf + 12, 'x', 80);
    CHECK(rvn_hdrs_parse(buf, len, h) == RVN_CGSR_ERR_FORMAT);
  }
  put32(buf + 8, RVN_HDRS_MAX_ENTRIES + 1);
  CHECK(rvn_hdrs_parse(buf, sizeof buf, h) == RVN_CGSR_ERR_LIMIT);
  return 0;
}

static int adversarial(struct rvn_cgsr *c)
{
  enum { RECORD = BITMAP_HEADER + 1, PAYLOAD = 2 * RECORD };
  uint8_t buf[CGSR_HEADER + 8 + PAYLOAD] = {0};
  header(buf, 2, 0, PAYLOAD);
  uint8_t *bm = buf + CGSR_HEADER + 8;
  put32(buf + CGSR_HEADER + 4, RECORD);
  bitmap(bm, 1, 1, RVN_BM_8BIT, 1);
  bitmap(bm + RECORD, 1, 1, RVN_BM_8BIT, 1);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);

  unsigned char saved[sizeof *c];
  memcpy(saved, c, sizeof saved);
  uint64_t digest = rvn_cgsr_hash(c);
  /* Bitmap 0 claims the first byte of bitmap 1. */
  put32(bm + 68, 2);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_ERR_FORMAT);
  CHECK(memcmp(saved, c, sizeof saved) == 0);
  put32(bm + 68, 1);
  CHECK(rvn_cgsr_parse(NULL, 0, c) == RVN_CGSR_ERR_ARG);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, NULL) == RVN_CGSR_ERR_ARG);
  for (size_t i = 0; i < sizeof buf; ++i)
    CHECK(rvn_cgsr_parse(buf, i, c) == RVN_CGSR_ERR_FORMAT);
  /* The final bitmap byte is present in the buffer beyond the declared payload. */
  header(buf, 2, 0, PAYLOAD - 1);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) != RVN_CGSR_OK);
  header(buf, 2, 0, PAYLOAD);
  buf[0] = 'X';
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_ERR_FORMAT);
  buf[0] = 'C';
  put32(buf + 12, PAYLOAD + 1);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_ERR_UNSUPPORTED);
  put32(buf + 12, PAYLOAD);
  put32(buf + CGSR_HEADER, RECORD);
  put32(buf + CGSR_HEADER + 4, 0);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_ERR_FORMAT);
  put32(buf + CGSR_HEADER, 0);
  put32(buf + CGSR_HEADER + 4, RECORD);
  put32(bm + RECORD + 60, 512);
  put32(bm + RECORD + 64, UINT32_MAX);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_ERR_FORMAT);
  CHECK(rvn_cgsr_parse(buf, RVN_CGSR_MAX_BYTES + 1, c) == RVN_CGSR_ERR_LIMIT);
  put16(buf + 4, RVN_CGSR_MAX_OFFSETS + 1);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_ERR_LIMIT);
  header(buf, 0, 8, 0);
  put32(buf + CGSR_HEADER + 4, RVN_CGSR_MAX_STATES + 1);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_ERR_LIMIT);
  CHECK(memcmp(saved, c, sizeof saved) == 0 && rvn_cgsr_hash(c) == digest);

  uint8_t marker, *rgba = &marker;
  uint32_t w = 21, h = 42;
  CHECK(rvn_cgsr_decode_rgba(NULL, 0, &rgba, &w, &h) == RVN_CGSR_ERR_ARG);
  CHECK(rvn_cgsr_decode_rgba(c, 0, NULL, &w, &h) == RVN_CGSR_ERR_ARG);
  CHECK(rvn_cgsr_decode_rgba(c, 0, &rgba, NULL, &h) == RVN_CGSR_ERR_ARG);
  CHECK(rvn_cgsr_decode_rgba(c, 0, &rgba, &w, NULL) == RVN_CGSR_ERR_ARG);
  CHECK(rvn_cgsr_decode_rgba(c, c->n_offsets, &rgba, &w, &h) == RVN_CGSR_ERR_ARG);
  CHECK(rgba == &marker && w == 21 && h == 42);

  const uint8_t bad_rows[][6] = {
    {0xf0, 0xf1, 7, 8, 0xf0, 0},    /* Two pixels on a one-pixel row. */
    {0xf0, 0xf1, 0xf0, 0},          /* EOL before the row reaches its width. */
    {0xf0, 0xf1, 7},                /* Missing EOL. */
    {0xf0, 0xf1, 7, 0xf0, 0, 8}     /* Literal after the final EOL. */
  };
  const unsigned sizes[] = {6, 4, 3, 6};
  bm = buf + CGSR_HEADER + 4;
  put32(buf + CGSR_HEADER, 0);
  header(buf, 1, 0, RECORD);
  memset(bm, 0, RECORD);
  bitmap(bm, 4096, 4096, 0, 1);
  CHECK(rvn_cgsr_parse(buf, CGSR_HEADER + 4 + RECORD, c) == RVN_CGSR_OK);
  CHECK(decode_result(c) == RVN_CGSR_ERR_UNSUPPORTED);
  bitmap(bm, 4096, 4096, RVN_BM_15BIT, 1);
  CHECK(rvn_cgsr_parse(buf, CGSR_HEADER + 4 + RECORD, c) == RVN_CGSR_OK);
  CHECK(decode_result(c) == RVN_CGSR_ERR_FORMAT);

  header(buf, 1, 0, BITMAP_HEADER + 2);
  bitmap(bm, 4096, 4096, 0x4001u, 2);
  bm[BITMAP_HEADER] = 0xf0;
  bm[BITMAP_HEADER + 1] = 0xf1;
  CHECK(rvn_cgsr_parse(buf, CGSR_HEADER + 4 + BITMAP_HEADER + 2, c) == RVN_CGSR_OK);
  CHECK(decode_result(c) == RVN_CGSR_ERR_FORMAT);

  for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; ++i) {
    unsigned payload = BITMAP_HEADER + sizes[i];
    header(buf, 1, 0, payload);
    memset(bm, 0, BITMAP_HEADER);
    bitmap(bm, 1, 1, RVN_BM_8BIT | RVN_BM_COMPRESSED, sizes[i]);
    memcpy(bm + BITMAP_HEADER, bad_rows[i], sizes[i]);
    CHECK(rvn_cgsr_parse(buf, CGSR_HEADER + 4 + payload, c) == RVN_CGSR_OK);
    CHECK(decode_result(c) == RVN_CGSR_ERR_FORMAT);
  }
  return 0;
}

static int walkmaps(struct rvn_cgsr *c)
{
  enum { STATE_BYTES = 76, TABLE_BYTES = 8 + 3 * STATE_BYTES,
         WALK_OFF = CGSR_HEADER + TABLE_BYTES, PACKED_BYTES = 8 };
  const uint8_t first[] = {1, 7, 64, 255};
  const uint8_t second[] = {10, 20, 30};
  /* Reserve four extra bytes for the over-padding case. */
  uint8_t buf[WALK_OFF + PACKED_BYTES + 4] = {0};
  const size_t len = WALK_OFF + PACKED_BYTES;
  header(buf, 0, TABLE_BYTES + PACKED_BYTES, 0);
  put32(buf + CGSR_HEADER + 4, 3);
  uint8_t *s0 = buf + CGSR_HEADER + 8;
  uint8_t *s2 = s0 + 2 * STATE_BYTES;
  put16(s0 + 0x3c, UINT16_MAX);
  put16(s0 + 0x3e, 2);
  put16(s0 + 0x40, 3);
  put16(s0 + 0x42, 2);
  put16(s0 + 0x44, 2);
  put16(s2 + 0x3e, 1);
  put16(s2 + 0x42, 3);
  put16(s2 + 0x44, 1);
  memcpy(buf + WALK_OFF, first, sizeof first);
  memcpy(buf + WALK_OFF + sizeof first, second, sizeof second);

  CHECK(rvn_cgsr_parse(buf, len, c) == RVN_CGSR_OK);
  CHECK(c->state_count == 3 && c->states && c->walkmap_state == RVN_CGSR_WALKMAP_VALID &&
        c->walkmap_off == WALK_OFF && c->walkmap_len == PACKED_BYTES);
  const struct rvn_cgsr_state *states = c->states;
  CHECK(states[0].walk_regx == -1 && states[0].walk_regy == 2 && states[0].walk_regz == 3 &&
        states[0].walk_w == 2 && states[0].walk_h == 2);
  CHECK(states[1].walk_regx == 0 && states[1].walk_regy == 0 && states[1].walk_regz == 0 &&
        states[1].walk_w == 0 && states[1].walk_h == 0);
  CHECK(states[2].walk_regx == 0 && states[2].walk_regy == 1 && states[2].walk_regz == 0 &&
        states[2].walk_w == 3 && states[2].walk_h == 1);

  const uint8_t *cells = NULL;
  uint16_t w = 0, h = 0;
  CHECK(rvn_cgsr_walkmap(c, 0, &cells, &w, &h) == RVN_CGSR_OK);
  CHECK(cells && w == 2 && h == 2 && memcmp(cells, first, sizeof first) == 0);
  CHECK(rvn_cgsr_walkmap(c, 1, &cells, &w, &h) == RVN_CGSR_OK);
  CHECK(cells == NULL && w == 0 && h == 0);
  CHECK(rvn_cgsr_walkmap(c, 2, &cells, &w, &h) == RVN_CGSR_OK);
  CHECK(cells && w == 3 && h == 1 && memcmp(cells, second, sizeof second) == 0);

  cells = first;
  w = 21;
  h = 42;
  CHECK(rvn_cgsr_walkmap(NULL, 0, &cells, &w, &h) == RVN_CGSR_ERR_ARG);
  CHECK(cells == first && w == 21 && h == 42);
  CHECK(rvn_cgsr_walkmap(c, 0, NULL, &w, &h) == RVN_CGSR_ERR_ARG);
  CHECK(cells == first && w == 21 && h == 42);
  CHECK(rvn_cgsr_walkmap(c, 0, &cells, NULL, &h) == RVN_CGSR_ERR_ARG);
  CHECK(cells == first && w == 21 && h == 42);
  CHECK(rvn_cgsr_walkmap(c, 0, &cells, &w, NULL) == RVN_CGSR_ERR_ARG);
  CHECK(cells == first && w == 21 && h == 42);
  CHECK(rvn_cgsr_walkmap(c, 3, &cells, &w, &h) == RVN_CGSR_ERR_ARG);
  CHECK(cells == first && w == 21 && h == 42);

  struct rvn_cgsr invalid = *c;
  invalid.states = NULL;
  CHECK(rvn_cgsr_walkmap(&invalid, 0, &cells, &w, &h) == RVN_CGSR_ERR_ARG);
  CHECK(cells == first && w == 21 && h == 42);

  struct rvn_cgsr_state extended_states[4] = {0};
  memcpy(extended_states, states, 3 * sizeof *states);
  invalid = *c;
  invalid.states = extended_states;
  uint64_t digest = rvn_cgsr_hash(c);
  invalid.state_count = 4;
  uint64_t extended_digest = rvn_cgsr_hash(&invalid);
  CHECK(extended_digest && extended_digest != digest);
  uint64_t full_digest = rvn_cgsr_full_hash(c);
  CHECK(full_digest != 0);
  invalid = *c;
  invalid.walkmap_state = RVN_CGSR_WALKMAP_NONE;
  CHECK(rvn_cgsr_full_hash(&invalid) != full_digest);
  CHECK(rvn_cgsr_hash(&invalid) == digest);
  CHECK(rvn_cgsr_walkmap(&invalid, 0, &cells, &w, &h) == RVN_CGSR_ERR_FORMAT);
  CHECK(cells == first && w == 21 && h == 42);
  invalid = *c;
  invalid.walkmap_len += 4;
  CHECK(rvn_cgsr_walkmap(&invalid, 0, &cells, &w, &h) == RVN_CGSR_ERR_FORMAT);
  CHECK(cells == first && w == 21 && h == 42);
  buf[WALK_OFF] ^= 1;
  CHECK(rvn_cgsr_parse(buf, len, c) == RVN_CGSR_OK);
  CHECK(rvn_cgsr_hash(c) != digest);
  buf[WALK_OFF] ^= 1;
  put16(s0 + 0x3c, 0);
  CHECK(rvn_cgsr_parse(buf, len, c) == RVN_CGSR_OK);
  CHECK(rvn_cgsr_hash(c) != digest);
  put16(s0 + 0x3c, UINT16_MAX);
  CHECK(rvn_cgsr_parse(buf, len, c) == RVN_CGSR_OK);
  CHECK(rvn_cgsr_hash(c) == digest);

  const struct {
    uint32_t walk_len;
    uint16_t width, height;
  } malformed[] = {
    {6, 3, 1},
    {12, 3, 1},
    {PACKED_BYTES, UINT16_MAX, 1},
    {PACKED_BYTES, 3, 2},
  };
  enum { EXTRA_HEADER = 8 + STATE_BYTES + 4, BITMAP_BYTES = BITMAP_HEADER + 2 };
  const uint8_t red[] = {255, 0, 0, 255};
  for (size_t i = 0; i < sizeof malformed / sizeof *malformed; ++i) {
    uint8_t bad[sizeof buf + 4 + BITMAP_BYTES] = {0};
    size_t hdr_end = WALK_OFF + malformed[i].walk_len;
    memcpy(bad, buf, hdr_end);
    header(bad, 1, TABLE_BYTES + malformed[i].walk_len, BITMAP_BYTES);
    uint8_t *bad_s2 = bad + CGSR_HEADER + 8 + 2 * STATE_BYTES;
    put16(bad_s2 + 0x42, malformed[i].width);
    put16(bad_s2 + 0x44, malformed[i].height);
    uint8_t *bm = bad + hdr_end + 4;
    bitmap(bm, 1, 1, RVN_BM_16BIT, 2);
    put16(bm + BITMAP_HEADER, 0x7c00);
    CHECK(rvn_cgsr_parse(bad, hdr_end + 4 + BITMAP_BYTES, c) == RVN_CGSR_OK);
    CHECK(c->state_count == 3 && c->states);
    CHECK(c->walkmap_state == RVN_CGSR_WALKMAP_INVALID);
    CHECK(pixels_match(c, 1, 1, red));
    CHECK(rvn_cgsr_walkmap(c, 0, &cells, &w, &h) == RVN_CGSR_ERR_FORMAT);
    CHECK(rvn_cgsr_walkmap(c, 1, &cells, &w, &h) == RVN_CGSR_ERR_FORMAT);
    CHECK(cells == first && w == 21 && h == 42);
  }

  put16(s0 + STATE_BYTES + 0x42, 3);
  CHECK(rvn_cgsr_parse(buf, len, c) == RVN_CGSR_OK);
  CHECK(c->state_count == 3 && c->walkmap_state == RVN_CGSR_WALKMAP_VALID &&
        c->walkmap_len == PACKED_BYTES);
  CHECK(rvn_cgsr_walkmap(c, 0, &cells, &w, &h) == RVN_CGSR_OK);
  CHECK(cells && w == 2 && h == 2 && memcmp(cells, first, sizeof first) == 0);
  CHECK(rvn_cgsr_walkmap(c, 1, &cells, &w, &h) == RVN_CGSR_OK);
  CHECK(cells == NULL && w == 0 && h == 0);
  CHECK(rvn_cgsr_walkmap(c, 2, &cells, &w, &h) == RVN_CGSR_OK);
  CHECK(cells && w == 3 && h == 1 && memcmp(cells, second, sizeof second) == 0);

  cells = first;
  w = 21;
  h = 42;
  uint8_t extra_hdr[CGSR_HEADER + EXTRA_HEADER + 4 + BITMAP_BYTES] = {0};
  header(extra_hdr, 1, EXTRA_HEADER, BITMAP_BYTES);
  put32(extra_hdr + CGSR_HEADER + 4, 1);
  put32(extra_hdr + CGSR_HEADER + EXTRA_HEADER - 4, 0x12345678u);
  uint8_t *bm = extra_hdr + CGSR_HEADER + EXTRA_HEADER + 4;
  bitmap(bm, 1, 1, RVN_BM_16BIT, 2);
  put16(bm + BITMAP_HEADER, 0x7c00);
  CHECK(rvn_cgsr_parse(extra_hdr, sizeof extra_hdr, c) == RVN_CGSR_OK);
  CHECK(c->walkmap_state == RVN_CGSR_WALKMAP_INVALID);
  CHECK(pixels_match(c, 1, 1, red));
  CHECK(rvn_cgsr_walkmap(c, 0, &cells, &w, &h) == RVN_CGSR_ERR_FORMAT);
  CHECK(cells == first && w == 21 && h == 42);
  CHECK(rvn_cgsr_hash(c) != 0);

  cells = first;
  w = 21;
  h = 42;
  enum { NO_WALK_TABLE = 8 + 2 * STATE_BYTES };
  uint8_t no_walk[CGSR_HEADER + NO_WALK_TABLE] = {0};
  header(no_walk, 0, NO_WALK_TABLE, 0);
  put32(no_walk + CGSR_HEADER + 4, 2);
  uint8_t *no_walk_s1 = no_walk + CGSR_HEADER + 8 + STATE_BYTES;
  put16(no_walk_s1 + 0x42, 2);
  put16(no_walk_s1 + 0x44, 2);
  CHECK(rvn_cgsr_parse(no_walk, sizeof no_walk, c) == RVN_CGSR_OK);
  CHECK(c->walkmap_len == 0 && c->walkmap_state == RVN_CGSR_WALKMAP_INVALID);
  CHECK(rvn_cgsr_walkmap(c, 0, &cells, &w, &h) == RVN_CGSR_ERR_FORMAT);
  CHECK(cells == first && w == 21 && h == 42);
  CHECK(rvn_cgsr_hash(c) != 0);

  uint8_t empty[WALK_OFF] = {0};
  header(empty, 0, TABLE_BYTES, 0);
  put32(empty + CGSR_HEADER + 4, 3);
  CHECK(rvn_cgsr_parse(empty, sizeof empty, c) == RVN_CGSR_OK);
  CHECK(c->walkmap_state == RVN_CGSR_WALKMAP_NONE && c->walkmap_len == 0);
  CHECK(rvn_cgsr_walkmap(c, 1, &cells, &w, &h) == RVN_CGSR_OK);
  CHECK(cells == NULL && w == 0 && h == 0);
  CHECK(rvn_cgsr_hash(c) == UINT64_C(0xcaa34cf1fd3458b8));
  uint64_t empty_full = rvn_cgsr_full_hash(c);
  CHECK(empty_full != 0);
  struct rvn_cgsr_state states_copy[3];
  CHECK(c->state_count == sizeof states_copy / sizeof *states_copy);
  memcpy(states_copy, c->states, sizeof states_copy);
  CHECK(states_copy[0].walk_w == 0 && states_copy[0].walk_h == 0);
  states_copy[0].walk_regx = 7;
  struct rvn_cgsr empty_copy = *c;
  empty_copy.states = states_copy;
  CHECK(rvn_cgsr_hash(&empty_copy) == UINT64_C(0xcaa34cf1fd3458b8));
  CHECK(rvn_cgsr_full_hash(&empty_copy) != empty_full);
  return 0;
}

static int state_slices(struct rvn_cgsr *c)
{
  const struct {
    const char *name, *base;
    uint32_t weight;
  } names[] = {
    {"100:walk", "walk", 100}, {"bowaim", "bowaim", 0}, {":bad", ":bad", 0},
    {"99999999999:walk", "99999999999:walk", 0}, {NULL, "", 0}
  };
  for (size_t i = 0; i < sizeof names / sizeof *names; ++i) {
    uint32_t weight = UINT32_MAX;
    CHECK(strcmp(rvn_cgsr_state_base_name(names[i].name, &weight), names[i].base) == 0);
    CHECK(weight == names[i].weight);
  }
  struct rvn_cgsr_state states[] = {{.name = "20:walk"}, {.name = "100:walk"}};
  const struct rvn_cgsr weighted = {.state_count = 2, .states = states};
  uint32_t idx;
  CHECK(rvn_cgsr_find_state(&weighted, "WALK", &idx) == 1 && idx == 1);

  uint8_t inventory[CGSR_HEADER + STATE_HEADER + 8 + 2 * BITMAP_HEADER] = {0};
  header(inventory, 2, STATE_HEADER, 2 * BITMAP_HEADER);
  put32(inventory + CGSR_HEADER + 4, 1);
  uint8_t *state = inventory + CGSR_HEADER + 8;
  put16(state + 0x2c, 28);
  put16(state + 0x2e, 12);
  put16(state + 0x30, 11);
  put16(state + 0x32, 5);
  uint8_t *offsets = inventory + CGSR_HEADER + STATE_HEADER;
  put32(offsets + 4, BITMAP_HEADER);
  bitmap(offsets + 8, 40, 40, RVN_BM_8BIT, 0);
  bitmap(offsets + 8 + BITMAP_HEADER, 28, 12, RVN_BM_8BIT, 0);
  CHECK(rvn_cgsr_parse(inventory, sizeof inventory, c) == RVN_CGSR_OK);
  int32_t rx, ry;
  CHECK(rvn_cgsr_i2d_resolve(c, 0, 0, 0, &idx, &rx, &ry) == RVN_CGSR_OK &&
        idx == 1 && rx == 11 && ry == 5);
  bitmap(offsets + 8 + BITMAP_HEADER, 26, 12, RVN_BM_8BIT, 0);
  CHECK(rvn_cgsr_parse(inventory, sizeof inventory, c) == RVN_CGSR_OK);
  CHECK(c->states[0].inv_bm_count == 1 &&
        rvn_cgsr_i2d_resolve(c, 0, 0, 0, &idx, NULL, NULL) == RVN_CGSR_OK && idx == 1);
  bitmap(offsets + 8, 40, 40, RVN_BM_8BIT | RVN_BM_REG_CENTER, 0);
  CHECK(rvn_cgsr_parse(inventory, sizeof inventory, c) == RVN_CGSR_OK && c->slice_state == RVN_CGSR_SLICES_INVALID);

  uint8_t anim_plus_base[CGSR_HEADER + STATE_HEADER + 16 + 4 * BITMAP_HEADER] = {0};
  memcpy(anim_plus_base, inventory, CGSR_HEADER + STATE_HEADER);
  header(anim_plus_base, 4, STATE_HEADER, 4 * BITMAP_HEADER);
  state = anim_plus_base + CGSR_HEADER + 8;
  put32(state + 0x24, 2);
  put16(state + 0x2a, 3);
  put16(state + 0x36, 9);
  put16(state + 0x38, (uint16_t)-51);
  offsets = anim_plus_base + CGSR_HEADER + STATE_HEADER;
  for (uint32_t i = 0; i < 4; ++i) {
    put32(offsets + 4u * i, i * BITMAP_HEADER);
    bitmap(offsets + 16 + i * BITMAP_HEADER, 28, 12, RVN_BM_8BIT, 0);
  }
  put32(offsets + 16 + 8, 2);
  put32(offsets + 16 + 12, (uint32_t)-3);
  CHECK(rvn_cgsr_parse(anim_plus_base, sizeof anim_plus_base, c) == RVN_CGSR_OK);
  CHECK(rvn_cgsr_i2d_resolve(c, 0, 0, 1, &idx, &rx, &ry) == RVN_CGSR_OK &&
        idx == 0 && rx == -7 && ry == 48);
  for (uint32_t frame = 0; frame < 6; ++frame) {
    CHECK(rvn_cgsr_i2d_resolve(c, 0, frame, 1, &idx, NULL, NULL) == RVN_CGSR_OK &&
          idx == frame % 3);
    CHECK(rvn_cgsr_i2d_resolve(c, 0, frame, 0, &idx, NULL, NULL) == RVN_CGSR_OK && idx == 3);
  }
  put16(state + 0x36, (uint16_t)-10);
  put16(state + 0x38, (uint16_t)-20);
  bitmap(offsets + 16 + BITMAP_HEADER, 8, 6, RVN_BM_8BIT | RVN_BM_REG_CENTER, 0);
  CHECK(rvn_cgsr_parse(anim_plus_base, sizeof anim_plus_base, c) == RVN_CGSR_OK);
  CHECK(rvn_cgsr_i2d_resolve(c, 0, 1, 1, &idx, &rx, &ry) == RVN_CGSR_OK &&
        idx == 1 && rx == 14 && ry == 23);
  c->states[0].world_bm_index = UINT16_MAX;
  CHECK(rvn_cgsr_i2d_resolve(c, 0, 1, 0, &idx, &rx, &ry) == RVN_CGSR_OK &&
        idx == 1 && rx == 14 && ry == 23);
  return 0;
}

static int inventory_partitions(struct rvn_cgsr *c)
{
  const struct {
    uint16_t states, bitmaps;
  } cases[] = {{1, 3}, {2, 5}, {3, 1}};
  for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
    uint8_t buf[CGSR_HEADER + 8 + 3 * 76 + 5 * (4 + BITMAP_HEADER)] = {0};
    uint32_t hdr_size = 8u + cases[i].states * 76u;
    uint32_t payload = cases[i].bitmaps * BITMAP_HEADER;
    header(buf, cases[i].bitmaps, hdr_size, payload);
    put32(buf + CGSR_HEADER + 4, cases[i].states);
    for (uint32_t st = 0; st < cases[i].states; ++st) {
      uint8_t *state = buf + CGSR_HEADER + 8 + st * 76;
      put16(state + 0x2c, 40);
      put16(state + 0x2e, 40);
    }
    uint8_t *offsets = buf + CGSR_HEADER + hdr_size;
    uint8_t *bitmaps = offsets + cases[i].bitmaps * 4u;
    for (uint32_t bm = 0; bm < cases[i].bitmaps; ++bm) {
      put32(offsets + bm * 4u, bm * BITMAP_HEADER);
      bitmap(bitmaps + bm * BITMAP_HEADER, 40, 40, RVN_BM_8BIT, 0);
    }
    CHECK(rvn_cgsr_parse(buf, (size_t)(bitmaps - buf) + payload, c) == RVN_CGSR_OK);
    uint32_t idx;
    if (cases[i].states == 1) {
      CHECK(c->slice_state == RVN_CGSR_SLICES_VALID);
      CHECK(c->states[0].inv_bm_start == 0 && c->states[0].inv_bm_count == 2 &&
            c->states[0].world_bm_index == 2);
      CHECK(rvn_cgsr_i2d_resolve(c, 0, 0, 0, &idx, NULL, NULL) == RVN_CGSR_OK && idx == 2);
    } else {
      CHECK(c->slice_state == RVN_CGSR_SLICES_INVALID);
      for (uint32_t st = 0; st < cases[i].states; ++st) {
        const struct rvn_cgsr_state *state = &c->states[st];
        CHECK(state->inv_bm_start == 0 && state->inv_bm_count == 0 &&
              state->anim_bm_start == 0 && state->anim_bm_count == 0 &&
              state->world_bm_index == UINT16_MAX);
        CHECK(rvn_cgsr_i2d_resolve(c, st, 0, 0, &idx, NULL, NULL) == RVN_CGSR_ERR_FORMAT);
      }
    }
  }
  return 0;
}

static int has_opaque_pixels(const uint8_t *rgba, size_t pixels)
{
  if (!rgba) return 0;
  int opaque = 0;
  for (size_t i = 0; i < pixels; ++i) {
    uint8_t alpha = rgba[i * 4 + 3];
    if (alpha != 0 && alpha != 255) return 0;
    opaque |= alpha == 255;
  }
  return opaque;
}

static int i3d_hierarchical_raster_test(struct rvn_cgsr *c)
{
  enum { VTAB = 60, VERTS = VTAB + 8, FACES = VERTS + 4 * 32,
         MAT = FACES + 12, TEX = MAT + 80, OBJECTS = TEX + 120,
         GROUPS = OBJECTS + 2 * 48, TRACKS = GROUPS + 16,
         KEYS = TRACKS + 24, PIXELS = KEYS + 32, PAYLOAD = PIXELS + 8,
         W = 32, H = 32, RGBA_BYTES = W * H * 4 };
  uint8_t buf[CGSR_HEADER + STATE_HEADER + PAYLOAD] = {0};
  header(buf, 0, STATE_HEADER, PAYLOAD);
  put32(buf + CGSR_HEADER + 4, 1);
  uint8_t *state = buf + CGSR_HEADER + 8;
  memcpy(state, "100:walk", sizeof "100:walk");
  put16(state + 0x2a, 6);
  put16(state + 0x2c, W);
  put16(state + 0x2e, H);
  put16(state + 0x30, 16);
  put16(state + 0x32, 24);
  uint8_t *data = buf + CGSR_HEADER + STATE_HEADER;
  put32(data, 1);
  put32(data + 4, 3);
  /* The vertex table has an eight-byte prefix; skeletal offsets point
     directly at vertices, faces, materials, textures and objects. */
  const uint32_t offsets[] = {VTAB, VTAB, FACES, MAT, TEX};
  const uint32_t counts[] = {4, 2, 1, 1, 2};
  for (unsigned i = 0; i < 5; ++i) {
    unsigned field = 8 + i * 8;
    put32(data + field, offsets[i] - field);
    put32(data + field + 4, counts[i]);
  }
  put32(data + 48, OBJECTS - 48);
  const float vertices[4][8] = {
    {-6, 0, 0, 0, 0, 1, 0, 0}, {6, 4, 0, 0, 0, 1, 1, 0},
    {-6, 0, 8, 0, 0, 1, 0, 1}, {6, 4, 8, 0, 0, 1, 1, 1}
  };
  for (unsigned i = 0; i < 4; ++i) {
    for (unsigned k = 0; k < 8; ++k) {
      uint32_t bits;
      memcpy(&bits, &vertices[i][k], sizeof bits);
      put32(data + VERTS + i * 32 + k * 4, bits);
    }
    put32(data + MAT + 4 + i * 4, UINT32_C(0x3f800000));
  }
  const uint16_t indices[] = {0, 1, 2, 1, 3, 2};
  for (unsigned i = 0; i < 6; ++i) put16(data + FACES + i * 2, indices[i]);
  put32(data + TEX + 8, 2);
  put32(data + TEX + 12, 2);
  put32(data + TEX + 84, 16);
  put32(data + TEX + 88, 0xf800);
  put32(data + TEX + 92, 0x07e0);
  put32(data + TEX + 96, 0x001f);
  put32(data + TEX + 108, PIXELS - (TEX + 112));
  for (unsigned i = 0; i < 4; ++i)
    put16(data + PIXELS + i * 2, (i & 1u) ? 0x07e0 : 0xf800);
  for (unsigned i = 0; i < 2; ++i) {
    unsigned ob = OBJECTS + i * 48, td = TRACKS + i * 12;
    put32(data + ob + 36, i ? 4 : 0);
    put32(data + ob + 40, GROUPS + i * 8 - (ob + 40));
    put32(data + ob + 44, td - (ob + 44));
    put32(data + td, i ? 0 : UINT32_MAX);
    put32(data + td + 4, 4);
    put32(data + td + 8, KEYS + i * 16 - (td + 8));
  }
  /* Root translates at frame five; child rotates about its inherited origin. */
  put32(data + KEYS, 1);
  put32(data + KEYS + 4, (5u << 8) | 0x04u);
  put32(data + KEYS + 8, (8u << 2) | 1u);
  put32(data + KEYS + 12, 2);
  put32(data + KEYS + 16, 1);
  put32(data + KEYS + 20, 2);
  put32(data + KEYS + 24, (5u << 8) | 0x04u);
  put32(data + KEYS + 28, (128u << 22) | 2u);
  put16(data + GROUPS + 8 + 6, 2); /* Child slot 1 uses texture 0. */
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK &&
        c->kind == RVN_CGSR_KIND_MODEL3D);
  struct rvn_cgsr_i3d_info info;
  CHECK(rvn_cgsr_i3d_inspect(c, &info) == RVN_CGSR_OK &&
        info.bone_count == 2 && info.texture_count == 1);
  uint8_t *images = malloc(3u * RGBA_BYTES);
  CHECK(images);
  int valid = 1;
  for (unsigned i = 0; i < 3; ++i) {
    uint8_t *rgba = images + i * RGBA_BYTES;
    if (rvn_cgsr_i3d_decode_rgba_facing_into(c, 0, i == 1 ? 5 : 0,
          i == 2 ? 2 : 4, rgba, RGBA_BYTES) != RVN_CGSR_OK) {
      valid = 0;
      break;
    }
    unsigned opaque = 0, colored = 0;
    for (unsigned p = 0; p < W * H; ++p) {
      unsigned alpha = rgba[p * 4 + 3];
      if (alpha != 0 && alpha != 255) valid = 0;
      opaque += alpha == 255;
      colored += alpha == 255 &&
        (rgba[p * 4] || rgba[p * 4 + 1] || rgba[p * 4 + 2]);
    }
    if (!opaque || !colored) valid = 0;
  }
  valid = valid && memcmp(images, images + RGBA_BYTES, RGBA_BYTES) != 0 &&
    memcmp(images, images + 2 * RGBA_BYTES, RGBA_BYTES) != 0;
  free(images);
  CHECK(valid);
  return 0;
}

static int zbuf_and_regz_test(struct rvn_cgsr *c)
{
  uint8_t states[CGSR_HEADER + STATE_HEADER + 12 + 3 * BITMAP_HEADER] = {0};
  header(states, 3, STATE_HEADER, 3 * BITMAP_HEADER);
  put32(states + CGSR_HEADER + 4, 1);
  uint8_t *s = states + CGSR_HEADER + 8;
  put32(s + 0x24, 1);
  put16(s + 0x2a, 2);
  put16(s + 0x2c, 3);
  put16(s + 0x2e, 2);
  put16(s + 0x34, (uint16_t)-1234);
  uint8_t *offsets = states + CGSR_HEADER + STATE_HEADER;
  for (unsigned i = 0; i < 3; ++i) {
    put32(offsets + i * 4, i * BITMAP_HEADER);
    bitmap(offsets + 12 + i * BITMAP_HEADER, 3, 2, RVN_BM_8BIT, 0);
  }
  const int16_t anim_z[] = {2345, -2345, 0};
  for (size_t i = 0; i < sizeof anim_z / sizeof *anim_z; ++i) {
    put16(s + 0x3a, (uint16_t)anim_z[i]);
    CHECK(rvn_cgsr_parse(states, sizeof states, c) == RVN_CGSR_OK);
    CHECK(c->states[0].regz == -1234 && c->states[0].anim_regz == anim_z[i]);
    uint32_t idx = UINT32_MAX;
    int32_t rz = INT32_MAX;
    CHECK(rvn_cgsr_i2d_resolve_z(c, 0, 0, 0, &idx, NULL, NULL, &rz) == RVN_CGSR_OK &&
          idx == 2 && rz == -1234);
    CHECK(rvn_cgsr_i2d_resolve_z(c, 0, 3, 1, &idx, NULL, NULL, &rz) == RVN_CGSR_OK &&
          idx == 1 && rz == (anim_z[i] ? anim_z[i] : -1234));
  }

  /* RLE16 changes the high byte, emits literals/repeats, and ends rows.
     The final pixel is untouched and must retain the empty-depth sentinel. */
  const uint8_t rle[] = {
    0xf0, 0xf1,
    0xf1, 0, 0x12, 0x34, 0xf0, 2, 0x56, 0xf0, 0,
    0xf1, 0, 0xab, 0xcd, 0xef, 0xf0, 0
  };
  const uint16_t expected[] = {0x1234, 0x1256, 0x1256, 0xabcd, 0xabef, 0x7f7f};
  enum { W = 3, H = 2, CHUNK_HEADER = 16, MAX_Z = CHUNK_HEADER + 4 + sizeof rle };
  uint8_t buf[CGSR_HEADER + 4 + BITMAP_HEADER + W * H + MAX_Z] = {0};
  uint8_t *bm = buf + CGSR_HEADER + 4;
  uint8_t *zdata = bm + BITMAP_HEADER + W * H;
  /* Tight raw rows, padded raw rows, unchunked RLE16, and ctype=4 chunks. */
  for (unsigned mode = 0; mode < 4; ++mode) {
    uint32_t flags = RVN_BM_8BIT | RVN_BM_ZBUF;
    size_t zsize;
    memset(zdata, 0xa5, MAX_Z);
    if (mode < 2) {
      size_t stride = mode ? 8 : 6;
      zsize = stride * H;
      for (unsigned y = 0; y < H; ++y)
        for (unsigned x = 0; x < W; ++x)
          put16(zdata + y * stride + x * 2, expected[y * W + x]);
    } else if (mode == 2) {
      flags |= RVN_BM_COMPRESSED;
      zsize = sizeof rle;
      memcpy(zdata, rle, sizeof rle);
    } else {
      flags |= RVN_BM_COMPRESSED | RVN_BM_CHUNKED;
      zsize = MAX_Z;
      put32(zdata, 5);
      put32(zdata + 4, 1);
      put32(zdata + 8, 1);
      put32(zdata + 12, CHUNK_HEADER - 12);
      put32(zdata + CHUNK_HEADER, 4); /* Chunk compression type: RLE16. */
      memcpy(zdata + CHUNK_HEADER + 4, rle, sizeof rle);
    }
    uint32_t payload = BITMAP_HEADER + W * H + (uint32_t)zsize;
    header(buf, 1, 0, payload);
    bitmap(bm, W, H, flags, W * H);
    put32(bm + 0x2c, (uint32_t)zsize);
    put32(bm + 0x30, BITMAP_HEADER + W * H - 0x30);
    CHECK(rvn_cgsr_parse(buf, CGSR_HEADER + 4 + payload, c) == RVN_CGSR_OK);
    uint16_t *zbuf = NULL;
    uint32_t w = 0, h = 0;
    enum rvn_cgsr_err err = rvn_cgsr_decode_zbuf(c, 0, &zbuf, &w, &h);
    int valid = err == RVN_CGSR_OK && zbuf && w == W && h == H &&
      memcmp(zbuf, expected, sizeof expected) == 0;
    free(zbuf);
    CHECK(valid);
    uint16_t into[W * H];
    CHECK(rvn_cgsr_decode_zbuf_into(c, 0, into, W * H) == RVN_CGSR_OK &&
          memcmp(into, expected, sizeof expected) == 0);
    CHECK(rvn_cgsr_decode_zbuf_into(c, 0, into, W * H - 1) == RVN_CGSR_ERR_ARG);
  }
  return 0;
}

static int keycolor_transparency_test(struct rvn_cgsr *c)
{
  uint8_t buf[CGSR_HEADER + 4 + BITMAP_HEADER + 32] = {0};
  header(buf, 1, 0, BITMAP_HEADER + 32);
  uint8_t *bm = buf + CGSR_HEADER + 4;
  bitmap(bm, 4, 4, RVN_BM_15BIT, 32);
  put32(bm + 24, 0x7c00u);
  for (unsigned i = 0; i < 16; ++i)
    put16(bm + BITMAP_HEADER + i * 2, i < 8 ? 0x7c00u : 0x03e0u);
  for (unsigned transparent = 0; transparent < 2; ++transparent) {
    put32(bm + 20, transparent ? 0x0100u : 0x0000u);
    CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);
    uint8_t *rgba = NULL;
    uint32_t w = 0, h = 0;
    CHECK(rvn_cgsr_decode_rgba(c, 0, &rgba, &w, &h) == RVN_CGSR_OK);
    int valid = rgba && w == 4 && h == 4;
    if (valid) {
      for (unsigned i = 0; i < 16; ++i)
        if (rgba[i * 4 + 3] != (transparent && i < 8 ? 0 : 255)) valid = 0;
    }
    free(rgba);
    CHECK(valid);
  }

  enum { PALETTE_BYTES = 512, PIXELS = 4 };
  uint8_t indexed[CGSR_HEADER + 4 + BITMAP_HEADER + PIXELS + PALETTE_BYTES] = {0};
  header(indexed, 1, 0, BITMAP_HEADER + PIXELS + PALETTE_BYTES);
  bm = indexed + CGSR_HEADER + 4;
  bitmap(bm, PIXELS, 1, RVN_BM_8BIT, PIXELS);
  put32(bm + 60, PALETTE_BYTES);
  put32(bm + 64, BITMAP_HEADER + PIXELS - 64);
  for (unsigned i = 0; i < PIXELS; ++i) bm[BITMAP_HEADER + i] = (uint8_t)i;
  uint8_t *pal = bm + BITMAP_HEADER + PIXELS;
  put16(pal, 0x001fu);      /* Index zero stays transparent regardless of keycolor. */
  put16(pal + 2, 0x8000u); /* Black keycolor at a nonzero index; ignore bit 15. */
  put16(pal + 4, 0x03e0u);
  put16(pal + 6, 0x7c00u);
  const uint16_t keys[] = {0, 0x7c00u};
  for (size_t k = 0; k < sizeof keys / sizeof *keys; ++k) {
    put32(bm + 24, keys[k]);
    for (unsigned transparent = 0; transparent < 2; ++transparent) {
      put32(bm + 20, transparent ? 0x0100u : 0);
      CHECK(rvn_cgsr_parse(indexed, sizeof indexed, c) == RVN_CGSR_OK);
      const uint8_t expected[][4] = {
        {0, 0, 255, 0}, {0, 0, 0, transparent && k == 0 ? 0 : 255},
        {0, 255, 0, 255}, {255, 0, 0, transparent && k == 1 ? 0 : 255}
      };
      CHECK(pixels_match(c, PIXELS, 1, expected));
    }
  }
  return 0;
}

static int i3d_raster_test(struct rvn_cgsr *c)
{
  enum { VTAB = 48, FACE = VTAB + 8 + 4 * 32, FACE_BYTES = 2 * 6,
         MAT = FACE + FACE_BYTES, PAYLOAD = MAT + 80 };
  uint8_t buf[CGSR_HEADER + STATE_HEADER + PAYLOAD] = {0};
  header(buf, 0, STATE_HEADER, PAYLOAD);
  put32(buf + CGSR_HEADER + 4, 1);
  uint8_t *state = buf + CGSR_HEADER + 8;
  memcpy(state, "100:walk", sizeof "100:walk");
  put16(state + 0x2a, 4);
  put16(state + 0x2c, 32);
  put16(state + 0x2e, 48);
  put16(state + 0x30, 16);
  put16(state + 0x32, 42);
  uint8_t *data = buf + CGSR_HEADER + STATE_HEADER;
  put32(data, 1);
  put32(data + 4, 3);
  const uint32_t offsets[] = {VTAB, VTAB, FACE, MAT, PAYLOAD};
  const uint32_t counts[] = {4, 2, 1, 0, 0};
  for (unsigned i = 0; i < 5; ++i) {
    unsigned field = 8 + i * 8;
    put32(data + field, offsets[i] - field);
    put32(data + field + 4, counts[i]);
  }
  const uint32_t one = UINT32_C(0x3f800000);
  uint8_t *verts = data + VTAB + 8;
  for (unsigned i = 0; i < 4; ++i) {
    put32(verts + i * 32, (i & 1u) ? one : 0);
    put32(verts + i * 32 + 4, (i & 2u) ? one : 0);
    put32(verts + i * 32 + 16, one);
  }
  for (unsigned i = 0; i < 3; ++i)
    put32(data + MAT + 4 + i * 4, one);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK &&
        c->kind == RVN_CGSR_KIND_MODEL3D && c->states[0].anim_frames == 4);
  struct rvn_cgsr_i3d_info info;
  CHECK(rvn_cgsr_i3d_inspect(c, &info) == RVN_CGSR_OK &&
        info.vertex_count == 4 && info.face_count == 2 && info.material_count == 1);
  uint32_t w, h;
  int32_t rx, ry;
  CHECK(rvn_cgsr_i3d_metrics(c, 0, &w, &h, &rx, &ry) == RVN_CGSR_OK &&
        w == 32 && h == 48 && rx == 16 && ry == 42);
  uint8_t *rgba = NULL;
  uint8_t repeat[32 * 48 * 4];
  CHECK(rvn_cgsr_i3d_decode_rgba(c, 0, 0, &rgba, &w, &h, &rx, &ry) == RVN_CGSR_OK);
  int valid = w == 32 && h == 48 && rx == 16 && ry == 42 &&
    has_opaque_pixels(rgba, 32 * 48) &&
    rvn_cgsr_i3d_decode_rgba_into(c, 0, 0, repeat, sizeof repeat) == RVN_CGSR_OK &&
    memcmp(rgba, repeat, sizeof repeat) == 0;
  free(rgba);
  CHECK(valid);
  CHECK(rvn_cgsr_i3d_decode_rgba_into(c, 0, 2, repeat, sizeof repeat) == RVN_CGSR_OK &&
        has_opaque_pixels(repeat, 32 * 48));
  CHECK(rvn_cgsr_i3d_decode_rgba_into(c, 0, 0, repeat, sizeof repeat - 1) == RVN_CGSR_ERR_ARG);

  put16(state + 0x2c, 5);
  put16(state + 0x2e, 5);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);
  uint8_t small[5 * 5 * 4];
  CHECK(rvn_cgsr_i3d_decode_rgba_into(c, 0, 2, small, sizeof small) == RVN_CGSR_OK);
  unsigned columns = 0, rows = 0;
  for (unsigned i = 0; i < 25; ++i) {
    if (small[i * 4 + 3] == 255) {
      columns |= 1u << (i % 5);
      rows |= 1u << (i / 5);
    }
  }
  CHECK((columns & (columns - 1)) && (rows & (rows - 1)));

  put32(data + 20, 3);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);
  CHECK(rvn_cgsr_i3d_inspect(c, &info) == RVN_CGSR_ERR_FORMAT);
  put32(data + 20, 2);

  put32(verts, UINT32_C(0x7fc00000));
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);
  CHECK(rvn_cgsr_i3d_inspect(c, &info) == RVN_CGSR_ERR_FORMAT);
  put32(verts, UINT32_C(0x47800000));
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);
  CHECK(rvn_cgsr_i3d_inspect(c, &info) == RVN_CGSR_ERR_FORMAT);
  put32(verts, 0);
  put32(data + 16, VTAB + 1 - 16);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);
  CHECK(rvn_cgsr_i3d_inspect(c, &info) == RVN_CGSR_ERR_FORMAT);

  for (unsigned i = 0; i < 5; ++i)
    put32(data + 8 + i * 8, VTAB + (i >= 3 ? FACE_BYTES : 0) - (8 + i * 8));
  put32(data + 12, 0);
  put32(data + 36, 3);
  put32(data + 44, 4);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);
  CHECK(rvn_cgsr_i3d_inspect(c, &info) == RVN_CGSR_OK &&
        info.vertex_count == 0 && info.face_count == 2 && info.material_count == 1 &&
        info.texture_count == 3 && info.bone_count == 4);
  put32(data + 20, 3);
  CHECK(rvn_cgsr_parse(buf, sizeof buf, c) == RVN_CGSR_OK);
  CHECK(rvn_cgsr_i3d_inspect(c, &info) == RVN_CGSR_ERR_FORMAT);
  return 0;
}

#ifdef O_PATH
struct corpus_counts {
  size_t tn_count, empty_tn, full_tn, imagery, quickload;
  size_t cgsr_count, i2d, i3d, dat, bm_count;
  size_t wm_files, forcwater_checked;
  size_t m3d_count, locke_checked, i2d_spot_checked;
  size_t z_checked, z_fail, keycolor_checked;
  unsigned keycolor_sprites;
  size_t legacy_i3d_count;
  size_t gvortex_checked;
  size_t flame_checked;
  size_t fx_spot_checked;
};

static int owner_i2d(const char *path, const struct rvn_cgsr *c, struct corpus_counts *counts)
{
  uint32_t idx;
  int32_t rx, ry;
  uint32_t states = c->state_count ? c->state_count : 1;
  for (uint32_t st = 0; st < states; ++st) {
    if (rvn_cgsr_i2d_resolve(c, st, 0, 0, &idx, &rx, &ry) != RVN_CGSR_OK ||
        idx >= c->n_offsets) {
      fprintf(stderr, "%s: state %u bitmap resolution failed\n", path, (unsigned)st);
      return 0;
    }
  }
  const struct {
    const char *path;
    uint32_t state, frame, index;
    int prefer_anim;
  } spots[] = {
    {"Imagery/Equip/alphagem.i2d", 0, 0, 1, 0},
    {"Imagery/Misc/potionred.i2d", 0, 0, 16, 0},
    {"Imagery/Misc/potionred.i2d", 1, 0, 18, 0},
    {"Imagery/KeepInt/rotatewall.i2d", 2, 0, 2, 1},
    {"Imagery/KeepInt/rotatewall.i2d", 2, 10, 12, 1},
    {"Imagery/Town/twnbrazier.i2d", 0, 0, 15, 0},
    {"Imagery/Town/twnbrazier.i2d", 0, 14, 14, 1},
    {"Imagery/Misc/copper.i2d", 0, 0, 1, 0}
  };
  int checked = 0;
  for (size_t i = 0; i < sizeof spots / sizeof *spots; ++i) {
    if (strcasecmp(path, spots[i].path) != 0) continue;
    if (rvn_cgsr_i2d_resolve(c, spots[i].state, spots[i].frame, spots[i].prefer_anim,
                              &idx, &rx, &ry) != RVN_CGSR_OK ||
        idx >= c->n_offsets || idx != spots[i].index)
      return 0;
    if (i == 0 && (c->bitmaps[idx].width != 28 || c->bitmaps[idx].height != 12 ||
                   rx != 11 || ry != 5))
      return 0;
    if (strcasecmp(path, "Imagery/Misc/copper.i2d") == 0 &&
        (c->bitmaps[idx].width != 20 || c->bitmaps[idx].height != 14))
      return 0;
    checked = 1;
  }
  if (checked) ++counts->i2d_spot_checked;
  return 1;
}

static int owner_legacy_i3d(const char *path, const struct rvn_cgsr *c, struct corpus_counts *counts)
{
  struct rvn_cgsr_i3d_info info = {0};
  const uint32_t obj_count = rvn_cgsr_i3d_object_count(c);
  if (!c->i3d_legacy_valid || rvn_cgsr_i3d_inspect(c, &info) != RVN_CGSR_OK || obj_count == 0u) {
    fprintf(stderr, "%s: legacy i3d inspect failed\n", path);
    return 0;
  }
  struct rvn_cgsr_i3d_tex_bank tb = {0};
  if (rvn_cgsr_i3d_tex_bank_decode(c, &tb) != RVN_CGSR_OK) {
    fprintf(stderr, "%s: legacy i3d tex decode failed\n", path);
    return 0;
  }
  struct rvn_cgsr_i3d_trs *bones = calloc(obj_count, sizeof *bones);
  uint8_t *rgba = calloc(128u * 128u, 4u);
  float *scratch = calloc(128u * 128u, sizeof *scratch);
  int ok = bones && rgba && scratch;
  uint32_t out_count = 0;
  if (ok && (rvn_cgsr_i3d_eval_trs(c, 0u, 0.0f, 0, bones, obj_count, &out_count) != RVN_CGSR_OK ||
             out_count != obj_count)) {
    fprintf(stderr, "%s: legacy i3d eval_trs failed\n", path);
    ok = 0;
  }
  if (ok) {
    const struct rvn_i3d_fx_opts fx = {
      .blend = rvn_cgsr_i3d_default_blend(c, &tb, 0u),
      .billboard_camera = 1
    };
    if (rvn_cgsr_i3d_raster_trs_fx(c, bones, out_count, 0.0f, 1.0f, 1, &fx, &tb,
                                   rgba, NULL, scratch, 128, 128, 64, 64) != RVN_CGSR_OK) {
      fprintf(stderr, "%s: legacy i3d raster_trs_fx failed\n", path);
      ok = 0;
    }
  }
  if (ok && strcasecmp(path, "Imagery/Magic/flame.i3d") == 0) {
    int valid_tb = (tb.count >= 1u && tb.w[0] == 128u && tb.h[0] == 128u &&
                    tb.has_alpha && tb.has_alpha[0] != 0 && tb.rgba[0] != NULL);
    int smooth_alpha = 0;
    if (valid_tb) {
      for (size_t p = 0; p < 128u * 128u; ++p) {
        uint8_t a = tb.rgba[0][p * 4u + 3u];
        if (a >= 1u && a <= 254u) {
          smooth_alpha = 1;
          break;
        }
      }
    }
    if (!valid_tb || !smooth_alpha)
      ok = 0;
    else
      ++counts->flame_checked;
  }
  free(scratch);
  free(rgba);
  free(bones);
  rvn_cgsr_i3d_tex_bank_free(&tb);
  if (ok)
    ++counts->legacy_i3d_count;
  return ok;
}

static int i3d_has_script_cmd(const struct rvn_cgsr *c, const char *cmd)
{
  const uint32_t sc_count = rvn_cgsr_i3d_script_count(c);
  for (uint32_t sc = 0; sc < sc_count; ++sc) {
    struct rvn_cgsr_i3d_script_event ev;
    if (rvn_cgsr_i3d_script_get(c, sc, &ev) && strcasecmp(ev.cmd, cmd) == 0)
      return 1;
  }
  return 0;
}

static int owner_model(const char *path, const struct rvn_cgsr *c, struct corpus_counts *counts)
{
  struct rvn_cgsr_i3d_info info;
  if (rvn_cgsr_i3d_inspect(c, &info) != RVN_CGSR_OK || !info.vertex_count)
    return 0;
  ++counts->m3d_count;

  if (strcasecmp(path, "Imagery/Magic/gvortex.I3D") == 0) {
    if (c->state_count < 1u || c->states[0].anim_frames != 240u)
      return 0;
    if (!i3d_has_script_cmd(c, "play") || !i3d_has_script_cmd(c, "blendcont"))
      return 0;
    uint32_t obj_count = rvn_cgsr_i3d_object_count(c);
    int found_billboard = 0, found_flare = 0;
    for (uint32_t o = 0; o < obj_count; ++o) {
      char obj_name[64];
      if (rvn_cgsr_i3d_object_name(c, o, obj_name, sizeof obj_name)) {
        uint32_t flags = rvn_cgsr_i3d_object_flags(c, o);
        if (obj_name[0] == '#' && (flags & RVN_I3D_OBJ_BILLBOARD)) found_billboard = 1;
        if (strcasecmp(obj_name, "#$flare04") == 0 &&
            (flags & (RVN_I3D_OBJ_BILLBOARD | RVN_I3D_OBJ_NOCHECKZ)) ==
            (RVN_I3D_OBJ_BILLBOARD | RVN_I3D_OBJ_NOCHECKZ))
          found_flare = 1;
      }
    }
    if (!found_billboard || !found_flare)
      return 0;

    struct rvn_cgsr_i3d_trs *bones0 = calloc(obj_count, sizeof *bones0);
    struct rvn_cgsr_i3d_trs *bones120 = calloc(obj_count, sizeof *bones120);
    struct rvn_cgsr_i3d_trs *bones239 = calloc(obj_count, sizeof *bones239);
    if (!bones0 || !bones120 || !bones239) {
      free(bones0); free(bones120); free(bones239);
      return 0;
    }
    uint32_t out0 = 0, out120 = 0, out239 = 0;
    if (rvn_cgsr_i3d_eval_trs(c, 0u, 0.0f, 0, bones0, obj_count, &out0) != RVN_CGSR_OK ||
        rvn_cgsr_i3d_eval_trs(c, 0u, 120.0f, 0, bones120, obj_count, &out120) != RVN_CGSR_OK ||
        rvn_cgsr_i3d_eval_trs(c, 0u, 239.0f, 0, bones239, obj_count, &out239) != RVN_CGSR_OK) {
      free(bones0); free(bones120); free(bones239);
      return 0;
    }
    float max_scale = 0.0f;
    for (uint32_t i = 0; i < out239; ++i) {
      for (unsigned k = 0; k < 3u; ++k) {
        if (bones239[i].s[k] > max_scale)
          max_scale = bones239[i].s[k];
      }
    }
    if (max_scale <= 30.0f) {
      free(bones0); free(bones120); free(bones239);
      return 0;
    }
    int deltas_exist = 0;
    for (uint32_t i = 0; i < out0 && i < out120 && i < out239; ++i) {
      for (unsigned k = 0; k < 3u; ++k) {
        float dt = bones0[i].t[k] - bones120[i].t[k];
        float ds = bones0[i].s[k] - bones239[i].s[k];
        if (dt * dt > 1.0f || ds * ds > 1.0f)
          deltas_exist = 1;
      }
    }
    if (!deltas_exist) {
      free(bones0); free(bones120); free(bones239);
      return 0;
    }

    int32_t min_x = 0, min_y = 0, max_x = 0, max_y = 0;
    if (rvn_cgsr_i3d_measure_trs(c, bones120, out120, 0.0f, 1.0f, 0u, 1,
                                 &min_x, &min_y, &max_x, &max_y) != RVN_CGSR_OK ||
        !(max_x > min_x && max_y > min_y)) {
      free(bones0); free(bones120); free(bones239);
      return 0;
    }

    struct rvn_cgsr_i3d_tex_bank tb = {0};
    if (rvn_cgsr_i3d_tex_bank_decode(c, &tb) != RVN_CGSR_OK) {
      rvn_cgsr_i3d_tex_bank_free(&tb);
      free(bones0); free(bones120); free(bones239);
      return 0;
    }
    uint8_t *rgba = calloc(128u * 128u, 4u);
    float *scratch = calloc(128u * 128u, sizeof *scratch);
    if (!rgba || !scratch) {
      rvn_cgsr_i3d_tex_bank_free(&tb);
      free(rgba); free(scratch);
      free(bones0); free(bones120); free(bones239);
      return 0;
    }
    const struct rvn_i3d_fx_opts fx = {
      .blend = RVN_I3D_BLEND_ADD,
      .billboard_camera = 1
    };
    if (rvn_cgsr_i3d_raster_trs_fx(c, bones120, out120, 0.0f, 1.0f, 1, &fx, &tb,
                                   rgba, NULL, scratch, 128, 128, 64, 64) != RVN_CGSR_OK) {
      rvn_cgsr_i3d_tex_bank_free(&tb);
      free(rgba); free(scratch);
      free(bones0); free(bones120); free(bones239);
      return 0;
    }
    int lit = 0, black_opaque = 0;
    for (size_t p = 0; p < 128u * 128u; ++p) {
      uint8_t r = rgba[p * 4u + 0u];
      uint8_t g = rgba[p * 4u + 1u];
      uint8_t b = rgba[p * 4u + 2u];
      uint8_t a = rgba[p * 4u + 3u];
      if ((r > 0u || g > 0u || b > 0u) && a > 0u) lit = 1;
      if (r == 0u && g == 0u && b == 0u && a == 255u) black_opaque = 1;
    }
    rvn_cgsr_i3d_tex_bank_free(&tb);
    free(rgba); free(scratch);
    free(bones0); free(bones120); free(bones239);
    if (!lit || black_opaque)
      return 0;
    ++counts->gvortex_checked;
  } else if (strcasecmp(path, "Imagery/Magic/maelstrom.I3D") == 0) {
    if (!i3d_has_script_cmd(c, "scrolltex"))
      return 0;
    uint32_t obj_count = rvn_cgsr_i3d_object_count(c);
    int found_hidden = 0;
    for (uint32_t o = 0; o < obj_count; ++o) {
      char obj_name[64];
      if (rvn_cgsr_i3d_object_name(c, o, obj_name, sizeof obj_name) &&
          obj_name[0] == '*' && (rvn_cgsr_i3d_object_flags(c, o) & RVN_I3D_OBJ_HIDDEN)) {
        found_hidden = 1;
        break;
      }
    }
    if (!found_hidden)
      return 0;
    ++counts->fx_spot_checked;
  } else if (strcasecmp(path, "Imagery/Magic/comet.I3D") == 0) {
    if (!i3d_has_script_cmd(c, "partsys"))
      return 0;
    ++counts->fx_spot_checked;
  } else if (strcasecmp(path, "Imagery/Magic/ylose.I3D") == 0) {
    if (!i3d_has_script_cmd(c, "fadeobj"))
      return 0;
    ++counts->fx_spot_checked;
  } else if (strcasecmp(path, "Imagery/Magic/fireball.i3d") == 0) {
    const uint32_t oc = rvn_cgsr_i3d_object_count(c);
    struct rvn_cgsr_i3d_trs *bones = oc ? calloc(oc, sizeof *bones) : NULL;
    struct rvn_cgsr_i3d_tex_bank tb = {0};
    uint8_t *rgba = calloc(128u * 128u, 4u);
    float *scratch = calloc(128u * 128u, sizeof *scratch);
    int ok_fb = (c->i3d_version == 1u && c->state_count >= 3u && bones && rgba && scratch &&
                 rvn_cgsr_i3d_tex_bank_decode(c, &tb) == RVN_CGSR_OK);
    int32_t mx0, my0, mx1, my1;
    if (ok_fb && rvn_cgsr_i3d_measure_trs(c, NULL, 0, 0.0f, 1.0f, 0u, 1,
                                           &mx0, &my0, &mx1, &my1) != RVN_CGSR_OK)
      ok_fb = 0;
    for (uint32_t s = 0; ok_fb && s < c->state_count; ++s) {
      uint32_t out_c = 0;
      if (rvn_cgsr_i3d_eval_trs(c, s, 0.0f, 0, bones, oc, &out_c) != RVN_CGSR_OK ||
          out_c != oc)
        ok_fb = 0;
    }
    if (ok_fb) {
      uint32_t out_c = 0;
      const struct rvn_i3d_fx_opts fx = {
        .blend = rvn_cgsr_i3d_default_blend(c, &tb, 2u),
        .billboard_camera = 1
      };
      if (rvn_cgsr_i3d_eval_trs(c, 2u, 0.0f, 1, bones, oc, &out_c) != RVN_CGSR_OK ||
          rvn_cgsr_i3d_raster_trs_fx(c, bones, out_c, 0.0f, 1.0f, 1, &fx, &tb,
                                     rgba, NULL, scratch, 128, 128, 64, 64) != RVN_CGSR_OK) {
        ok_fb = 0;
      } else {
        int any_px = 0;
        for (size_t p = 0; p < 128u * 128u; ++p) {
          if (rgba[p * 4u + 3u] > 0u) { any_px = 1; break; }
        }
        if (!any_px) ok_fb = 0;
      }
    }
    rvn_cgsr_i3d_tex_bank_free(&tb);
    free(scratch);
    free(rgba);
    free(bones);
    if (!ok_fb)
      return 0;
    ++counts->fx_spot_checked;
  }

  if (strcasecmp(path, "Imagery/Chars/locke.i3d") != 0) return 1;

  uint32_t walk_st, w, h;
  int32_t rx, ry;
  uint8_t *rgba = NULL;
  int ok = rvn_cgsr_find_state(c, "walk", &walk_st) == 1 &&
    c->states[walk_st].anim_frames == 44 &&
    rvn_cgsr_i3d_decode_rgba(c, walk_st, 0, &rgba, &w, &h, &rx, &ry) == RVN_CGSR_OK &&
    w == 57 && h == 111 && rx == 28 && ry == 97 && has_opaque_pixels(rgba, (size_t)w * h);
  free(rgba);
  if (ok) ++counts->locke_checked;
  return ok;
}

static int owner_cgsr(const char *path, const uint8_t *data, size_t len, size_t *type_count,
                      struct corpus_counts *counts)
{
  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  unsigned keycolor_sprite = strcasecmp(base, "TwnSw_stW.I2D") == 0 ? 1u :
    strcasecmp(base, "KInHellMouth.I2D") == 0 ? 2u : 0u;
  size_t keycolor_pixels = 0;
  struct rvn_cgsr c;
  rvn_cgsr_init(&c);
  enum rvn_cgsr_err err = rvn_cgsr_parse(data, len, &c);
  int ok = err == RVN_CGSR_OK;
  if (ok && type_count == &counts->i2d)
    ok = owner_i2d(path, &c, counts);
  if (ok && c.kind == RVN_CGSR_KIND_MODEL3D)
    ok = owner_model(path, &c, counts);
  if (ok && type_count == &counts->i3d && c.kind == RVN_CGSR_KIND_EFFECT3D)
    ok = owner_legacy_i3d(path, &c, counts);
  if (ok) {
    if (c.walkmap_len > 0) {
      ok = (c.walkmap_state == RVN_CGSR_WALKMAP_VALID && c.state_count > 0);
      if (ok) ++counts->wm_files;
    } else {
      ok = (c.walkmap_state == RVN_CGSR_WALKMAP_NONE);
    }
    if (!ok)
      fprintf(stderr, "%s: unexpected walkmap state=%d len=%u states=%u\n",
              path, (int)c.walkmap_state, (unsigned)c.walkmap_len, (unsigned)c.state_count);
  }
  for (uint32_t st = 0; ok && st < c.state_count; ++st) {
    const uint8_t *cells = NULL;
    uint16_t ww = 0, wh = 0;
    err = rvn_cgsr_walkmap(&c, st, &cells, &ww, &wh);
    ok = err == RVN_CGSR_OK && ((ww && wh) ? cells != NULL : cells == NULL);
    if (!ok)
      fprintf(stderr, "state %u: walkmap output check failed\n", (unsigned)st);
  }
  if (ok && strcasecmp(path, "Imagery/Forest/forcwater01.i2d") == 0) {
    const uint8_t *cells = NULL;
    uint16_t ww = 0, wh = 0;
    ok = c.state_count >= 1 && c.states[0].walk_w == 8 && c.states[0].walk_h == 8 &&
      c.states[0].walk_regx == 4 && c.states[0].walk_regy == 4 && c.states[0].walk_regz == 0 &&
      rvn_cgsr_walkmap(&c, 0, &cells, &ww, &wh) == RVN_CGSR_OK &&
      cells && ww == 8 && wh == 8 && cells[4u * 8u + 4u] == 64u;
    if (ok)
      ++counts->forcwater_checked;
    else
      fprintf(stderr, "forcwater01.i2d: state 0 walkmap check failed\n");
  }
  if (ok && *type_count % 256 == 0) {
    struct rvn_cgsr again;
    rvn_cgsr_init(&again);
    uint64_t digest = rvn_cgsr_hash(&c);
    uint64_t full_digest = rvn_cgsr_full_hash(&c);
    ok = rvn_cgsr_parse(data, len, &again) == RVN_CGSR_OK &&
      digest && rvn_cgsr_hash(&again) == digest &&
      full_digest && rvn_cgsr_full_hash(&again) == full_digest;
    rvn_cgsr_free(&again);
    if (!ok)
      fprintf(stderr, "CGSR sample reparse or hash check failed\n");
  }
  for (uint32_t i = 0; ok && i < c.n_offsets; ++i) {
    uint8_t *rgba = NULL;
    uint32_t w = 0, h = 0;
    err = rvn_cgsr_decode_rgba(&c, i, &rgba, &w, &h);
    ok = err == RVN_CGSR_OK && rgba && w && h &&
      w == c.bitmaps[i].width && h == c.bitmaps[i].height;
    if (ok && keycolor_sprite) {
      const struct rvn_cgsr_bitmap *b = &c.bitmaps[i];
      ok = (b->flags & RVN_BM_8BIT) && (b->drawmode & 0x0100u) &&
        b->pal_size >= 512u && (b->keycolor & 0x7fffu) == 0;
      size_t opaque_black = 0;
      for (size_t p = 0; ok && p < (size_t)w * h; ++p) {
        const uint8_t *pixel = rgba + p * 4;
        if (pixel[0] == 0 && pixel[1] == 0 && pixel[2] == 0) {
          ++keycolor_pixels;
          opaque_black += pixel[3] > 0;
        }
      }
      if (!ok || opaque_black) {
        fprintf(stderr, "%s: bitmap %u: invalid keycolor mask or %zu opaque black pixels\n",
                path, (unsigned)i, opaque_black);
        ok = 0;
      }
      if (ok) ++counts->keycolor_checked;
    }
    free(rgba);
    if (type_count == &counts->i2d &&
        (c.bitmaps[i].zbuf_size || (c.bitmaps[i].flags & RVN_BM_ZBUF))) {
      uint16_t *zbuf = NULL;
      uint32_t zw = 0, zh = 0;
      enum rvn_cgsr_err zerr = rvn_cgsr_decode_zbuf(&c, i, &zbuf, &zw, &zh);
      ++counts->z_checked;
      if (zerr != RVN_CGSR_OK || !zbuf ||
          zw != c.bitmaps[i].width || zh != c.bitmaps[i].height) {
        ++counts->z_fail;
        fprintf(stderr, "%s: bitmap %u: Z-buffer decode failed (%s)\n",
                path, (unsigned)i, rvn_cgsr_strerror(zerr));
      }
      free(zbuf);
    }
    if (!ok)
      fprintf(stderr, "bitmap %u: decode or output check failed (%s)\n",
              (unsigned)i, rvn_cgsr_strerror(err));
    else
      ++counts->bm_count;
  }
  if (ok && keycolor_sprite) {
    ok = keycolor_pixels > 0;
    if (ok) counts->keycolor_sprites |= keycolor_sprite;
  }
  rvn_cgsr_free(&c);
  if (ok) {
    ++*type_count;
    ++counts->cgsr_count;
  } else if (err != RVN_CGSR_OK) {
    fprintf(stderr, "CGSR: %s\n", rvn_cgsr_strerror(err));
  }
  return ok;
}

static int owner_file(const struct rvn_vfs *vfs, const char *path, struct rvn_tn *tn,
                      struct corpus_counts *counts)
{
  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  const char *ext = strrchr(base, '.');
  if (!ext)
    return 1;
  int thumb = strcasecmp(ext, ".tn") == 0;
  int imagery = strcasecmp(base, "imagery.dat") == 0;
  int quickload = strcasecmp(base, "quickload.dat") == 0;
  size_t *type_count = NULL;
  if (strcasecmp(ext, ".i2d") == 0)
    type_count = &counts->i2d;
  else if (strcasecmp(ext, ".i3d") == 0)
    type_count = &counts->i3d;
  else if (strcasecmp(ext, ".dat") == 0)
    type_count = &counts->dat;
  if (!thumb && !type_count)
    return 1;

  uint8_t *data = NULL;
  size_t len = 0;
  enum rvn_vfs_err err = rvn_vfs_read(vfs, path, RVN_VFS_HARD_MAX_READ, &data, &len);
  if (err != RVN_VFS_OK) {
    fprintf(stderr, "read: %s\n", rvn_vfs_strerror(err));
    return 0;
  }
  int ok = 1;
  if (thumb) {
    ok = rvn_tn_parse(data, len, tn) == RVN_CGSR_OK && tn->is_empty == (len == 0);
    if (ok) {
      ++counts->tn_count;
      counts->empty_tn += len == 0;
      counts->full_tn += len == RVN_TN_BYTES;
    }
  } else if (imagery || quickload) {
    struct rvn_hdrs h;
    rvn_hdrs_init(&h);
    ok = rvn_hdrs_parse(data, len, &h) == RVN_CGSR_OK &&
      h.version == (imagery ? 1u : 2u) && h.count == (imagery ? 2454u : 2900u);
    if (ok)
      ++*(imagery ? &counts->imagery : &counts->quickload);
    rvn_hdrs_free(&h);
  } else if (type_count != &counts->dat || (len >= 4 && memcmp(data, "CGSR", 4) == 0)) {
    ok = owner_cgsr(path, data, len, type_count, counts);
  }
  free(data);
  return ok;
}

static int owner_corpus(const char *root, struct rvn_tn *tn)
{
  const char *archives[] = {"imagery.rvi", "resources.rvr"};
  struct corpus_counts counts = {0};
  for (size_t i = 0; i < sizeof archives / sizeof *archives; ++i) {
    size_t path_size = strlen(root) + strlen(archives[i]) + 2;
    char *path = malloc(path_size);
    CHECK(path);
    snprintf(path, path_size, "%s/%s", root, archives[i]);
    struct rvn_vfs vfs;
    rvn_vfs_init(&vfs);
    enum rvn_vfs_err err = rvn_vfs_mount_zip(&vfs, path);
    free(path);

    struct rvn_vfs_entry_info *entries = NULL;
    size_t count = 0;
    if (err == RVN_VFS_OK)
      err = rvn_vfs_list(&vfs, "", &entries, &count);
    if (err != RVN_VFS_OK)
      fprintf(stderr, "%s: %s\n", archives[i], rvn_vfs_strerror(err));
    size_t errors = 0;
    for (size_t j = 0; j < count; ++j) {
      if (!owner_file(&vfs, entries[j].path, tn, &counts)) {
        fprintf(stderr, "%s: %s failed\n", archives[i], entries[j].path);
        ++errors;
      }
    }
    free(entries);
    rvn_vfs_destroy(&vfs);
    CHECK(err == RVN_VFS_OK && errors == 0);
  }
  fprintf(stderr, "owner corpus: %zu TN (%zu empty, %zu full), %zu CGSR "
          "(%zu i2d, %zu i3d, %zu dat), %zu bitmaps, %zu imagery and %zu quickload indexes\n",
          counts.tn_count, counts.empty_tn, counts.full_tn, counts.cgsr_count,
          counts.i2d, counts.i3d, counts.dat, counts.bm_count, counts.imagery, counts.quickload);
  CHECK(counts.tn_count == 2786 && counts.empty_tn == 2 && counts.full_tn == 2784);
  CHECK(counts.imagery == 1 && counts.quickload == 1);
  CHECK(counts.cgsr_count == 3364 && counts.i2d == 2655 &&
        counts.i3d == 622 && counts.dat == 87 && counts.bm_count == 7863);
  CHECK(counts.wm_files == 1769 && counts.forcwater_checked == 1);
  CHECK(counts.m3d_count == 578 && counts.locke_checked == 1 && counts.i2d_spot_checked == 5);
  CHECK(counts.legacy_i3d_count == 44 && counts.gvortex_checked == 1 &&
        counts.flame_checked == 1 && counts.fx_spot_checked == 4);
  fprintf(stderr, "owner parity: %zu Z-buffers, %zu failures, %zu keycolor bitmaps\n",
          counts.z_checked, counts.z_fail, counts.keycolor_checked);
  CHECK(counts.z_checked > 0 && counts.z_fail == 0);
  CHECK(counts.keycolor_sprites == 3 && counts.keycolor_checked >= 2);
  return 0;
}
#endif

int main(void)
{
  CHECK(rvn_cgsr_full_hash(NULL) == 0);
  struct rvn_tn *tn = malloc(sizeof *tn);
  CHECK(tn);
  struct rvn_cgsr c;
  struct rvn_hdrs h;
  rvn_cgsr_init(&c);
  rvn_hdrs_init(&h);
  int failed = palettized(&c) || unchunked(&c) || chunked(&c) || truecolor(&c) ||
    i3d(&c) || thumbnails(tn) || hdrs(&h) || adversarial(&c) || walkmaps(&c) ||
    state_slices(&c) || inventory_partitions(&c) || i3d_raster_test(&c) ||
    i3d_hierarchical_raster_test(&c) || keycolor_transparency_test(&c) || zbuf_and_regz_test(&c);
  rvn_hdrs_free(&h);
  rvn_cgsr_free(&c);
#ifdef O_PATH
  const char *owner = getenv("RVN_OWNER_DIR");
  if (!failed && owner && *owner)
    failed = owner_corpus(owner, tn);
#endif
  free(tn);
  return failed;
}
