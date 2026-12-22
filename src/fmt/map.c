/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "fmt/map.h"
#include "core/core.h"

#include <stdlib.h>
#include <string.h>

#define V1_HEAD 8u

static uint16_t le16(const uint8_t *p)
{
  return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
  return (uint32_t)le16(p) | (uint32_t)le16(p + 2) << 16;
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

const char *rvn_map_strerror(enum rvn_map_err err)
{
  static const char *const messages[] = {
    "success", "invalid argument", "invalid MAP sector",
    "unsupported MAP version", "limit exceeded", "out of memory"
  };
  return (unsigned)err < sizeof messages / sizeof *messages
    ? messages[err] : "unknown MAP error";
}

void rvn_map_init(struct rvn_map_sector *s)
{
  if (s)
    *s = (struct rvn_map_sector){0};
}

void rvn_map_free(struct rvn_map_sector *s)
{
  if (!s)
    return;
  free(s->records);
  free(s->blob);
  rvn_map_init(s);
}

static uint8_t header_size(uint32_t version)
{
  switch (version) {
  case 1: return 10;
  case 10:
  case 12:
  case 13: return 12;
  case 14:
  case 15: return 16;
  default: return 0;
  }
}

static uint8_t stub_kind(uint8_t header)
{
  if (header == 10)
    return RVN_MAP_STUB_10B_V1;
  return header == 12 ? RVN_MAP_STUB_12B_V13 : RVN_MAP_STUB_16B;
}

static int v1_header_valid(const uint8_t *payload, size_t len, uint32_t count)
{
  if (len < 4 || !count || count > len / V1_HEAD)
    return 0;
  uint32_t t0 = le32(payload);
  return t0 != 0 && (t0 & 0xff00ffffu) == 0;
}

static enum rvn_map_err alloc_payload(struct rvn_map_sector *s)
{
  if (s->record_count) {
    s->records = malloc(s->record_count * sizeof *s->records);
    if (!s->records)
      return RVN_MAP_ERR_OOM;
  }
  if (s->blob_len) {
    s->blob = malloc(s->blob_len);
    if (!s->blob)
      return RVN_MAP_ERR_OOM;
  }
  return RVN_MAP_OK;
}

static enum rvn_map_err parse_v1(const uint8_t *p, size_t len,
                                 struct rvn_map_sector *s)
{
  if (!v1_header_valid(p, len, s->header_count))
    return RVN_MAP_ERR_FORMAT;
  s->v1_opaque = 1;
  s->blob_len = len;
  enum rvn_map_err err = alloc_payload(s);
  if (err != RVN_MAP_OK)
    return err;
  memcpy(s->blob, p, len);
  return RVN_MAP_OK;
}

/* The first pass validates and sizes allocations. The second copies records. */
static enum rvn_map_err walk(const uint8_t *p, size_t len,
                             struct rvn_map_sector *s)
{
  size_t head = s->header_size == 16 ? 12 : 10;
  size_t off = 0, blob_len = 0;
  uint32_t count = 0;
  uint64_t trailer_sum = 0;
  while (off < len) {
    if (count == RVN_MAP_MAX_RECORDS)
      return RVN_MAP_ERR_LIMIT;
    size_t left = len - off;
    if (left < 2)
      return RVN_MAP_ERR_FORMAT;
    struct rvn_map_record r = {.body_off = (uint32_t)blob_len};
    if (le16(p + off) == UINT16_MAX) {
      r.tag = UINT32_MAX;
      r.is_tombstone = 1;
      off += 2;
    } else {
      if (left < head)
        return RVN_MAP_ERR_FORMAT;
      r.tag = le32(p + off);
      r.seq = le16(p + off + 4);
      r.aux = le16(p + off + 6);
      r.raw_a = le16(p + off + 8);
      r.raw_b = head == 12 ? le16(p + off + 10) : 0;
      if (r.raw_a < r.raw_b)
        return RVN_MAP_ERR_FORMAT;
      r.body_len = (uint32_t)(r.raw_a - r.raw_b);
      r.has_trailer = r.raw_b != 0;
      size_t trailer_bytes = r.has_trailer ? 4 : 0;
      if (r.body_len + trailer_bytes > left - head)
        return RVN_MAP_ERR_FORMAT;
      off += head;
      if (s->records && r.body_len)
        memcpy(s->blob + blob_len, p + off, r.body_len);
      blob_len += r.body_len;
      off += r.body_len;
      if (r.has_trailer) {
        r.trailer = le32(p + off);
        trailer_sum += r.trailer;
        off += trailer_bytes;
      }
    }
    if (s->records)
      s->records[count] = r;
    ++count;
  }
  if (count < s->header_count || count - s->header_count != trailer_sum)
    return RVN_MAP_ERR_FORMAT;
  s->record_count = count;
  s->blob_len = blob_len;
  return RVN_MAP_OK;
}

enum rvn_map_err rvn_map_parse(const uint8_t *buf, size_t len,
                              struct rvn_map_sector *out)
{
  if (!buf || !out)
    return RVN_MAP_ERR_ARG;
  if (len > RVN_MAP_MAX_BYTES)
    return RVN_MAP_ERR_LIMIT;
  if (len < 10 || memcmp(buf, "MAP ", 4))
    return RVN_MAP_ERR_FORMAT;
  struct rvn_map_sector s = {.version = le32(buf + 4)};
  s.header_size = header_size(s.version);
  if (!s.header_size)
    return RVN_MAP_ERR_UNSUPPORTED;
  if (len < s.header_size)
    return RVN_MAP_ERR_FORMAT;
  if (s.header_size == 16)
    s.opaque_hdr = le32(buf + 8);
  s.header_count = s.version == 1 ? le16(buf + 8) :
    le32(buf + s.header_size - 4);
  size_t payload_len = len - s.header_size;
  if (!payload_len && s.header_count)
    return RVN_MAP_ERR_FORMAT;
  if (s.header_count > RVN_MAP_MAX_RECORDS)
    return RVN_MAP_ERR_LIMIT;

  const uint8_t *payload = buf + s.header_size;
  enum rvn_map_err err = RVN_MAP_OK;
  if (!payload_len) {
    s.stub_kind = stub_kind(s.header_size);
  } else if (s.version == 1) {
    err = parse_v1(payload, payload_len, &s);
  } else {
    err = walk(payload, payload_len, &s);
    if (err == RVN_MAP_OK)
      err = alloc_payload(&s);
    if (err == RVN_MAP_OK)
      err = walk(payload, payload_len, &s);
  }
  if (err != RVN_MAP_OK) {
    rvn_map_free(&s);
    return err;
  }
  rvn_map_free(out);
  *out = s;
  return RVN_MAP_OK;
}

static enum rvn_map_err measure(const struct rvn_map_sector *s, size_t *len)
{
  uint8_t header = header_size(s->version);
  if (!header)
    return RVN_MAP_ERR_UNSUPPORTED;
  if (s->record_count > RVN_MAP_MAX_RECORDS ||
      s->header_count > RVN_MAP_MAX_RECORDS ||
      s->blob_len > RVN_MAP_MAX_BYTES - header)
    return RVN_MAP_ERR_LIMIT;
  if (s->header_size != header || (header != 16 && s->opaque_hdr) ||
      (header == 10 && s->header_count > UINT16_MAX) || s->reserved ||
      s->v1_opaque > 1 || (s->blob_len && !s->blob) ||
      (s->record_count && !s->records))
    return RVN_MAP_ERR_FORMAT;
  *len = header + s->blob_len;
  if (s->stub_kind != RVN_MAP_STUB_NONE) {
    return s->stub_kind == stub_kind(header) && !s->header_count && !s->v1_opaque &&
      !s->record_count && !s->blob_len ? RVN_MAP_OK : RVN_MAP_ERR_FORMAT;
  }
  if (header == 10)
    return s->v1_opaque && !s->record_count &&
      v1_header_valid(s->blob, s->blob_len, s->header_count)
      ? RVN_MAP_OK : RVN_MAP_ERR_FORMAT;
  if (s->v1_opaque || !s->record_count)
    return RVN_MAP_ERR_FORMAT;

  size_t body_off = 0;
  uint64_t trailer_sum = 0;
  for (uint32_t i = 0; i < s->record_count; ++i) {
    const struct rvn_map_record *r = &s->records[i];
    if (r->body_off != body_off || r->body_len > s->blob_len - body_off ||
        r->is_tombstone > 1 || r->has_trailer != (r->raw_b != 0) ||
        (!r->has_trailer && r->trailer))
      return RVN_MAP_ERR_FORMAT;
    size_t head;
    if (r->is_tombstone) {
      if (r->tag != UINT32_MAX || r->seq || r->aux ||
          r->raw_a || r->raw_b || r->body_len)
        return RVN_MAP_ERR_FORMAT;
      head = 2;
    } else {
      if ((uint16_t)r->tag == UINT16_MAX ||
          (header != 16 && r->raw_b) || r->raw_a < r->raw_b ||
          r->body_len != (uint32_t)(r->raw_a - r->raw_b))
        return RVN_MAP_ERR_FORMAT;
      head = header == 16 ? 12 : 10;
    }
    body_off += r->body_len;
    trailer_sum += r->trailer;
    *len += head + (r->has_trailer ? 4u : 0u);
    if (*len > RVN_MAP_MAX_BYTES)
      return RVN_MAP_ERR_LIMIT;
  }
  if (body_off != s->blob_len || s->record_count < s->header_count ||
      s->record_count - s->header_count != trailer_sum)
    return RVN_MAP_ERR_FORMAT;
  return RVN_MAP_OK;
}

enum rvn_map_err rvn_map_write(const struct rvn_map_sector *s, uint8_t **out_buf,
                              size_t *out_len)
{
  if (!s || !out_buf || !out_len)
    return RVN_MAP_ERR_ARG;
  size_t len;
  enum rvn_map_err err = measure(s, &len);
  if (err != RVN_MAP_OK)
    return err;
  uint8_t *buf = malloc(len);
  if (!buf)
    return RVN_MAP_ERR_OOM;
  memcpy(buf, "MAP ", 4);
  put32(buf + 4, s->version);
  if (s->header_size == 16)
    put32(buf + 8, s->opaque_hdr);
  if (s->version == 1)
    put16(buf + 8, (uint16_t)s->header_count);
  else
    put32(buf + s->header_size - 4, s->header_count);

  uint8_t *p = buf + s->header_size;
  if (s->v1_opaque)
    memcpy(p, s->blob, s->blob_len);
  for (uint32_t i = 0; i < s->record_count; ++i) {
    const struct rvn_map_record *r = &s->records[i];
    if (r->is_tombstone) {
      put16(p, UINT16_MAX);
      p += 2;
      continue;
    }
    put32(p, r->tag);
    put16(p + 4, r->seq);
    put16(p + 6, r->aux);
    p += V1_HEAD;
    put16(p, r->raw_a);
    p += 2;
    if (s->header_size == 16) {
      put16(p, r->raw_b);
      p += 2;
    }
    if (r->body_len) {
      memcpy(p, s->blob + r->body_off, r->body_len);
      p += r->body_len;
    }
    if (r->has_trailer) {
      put32(p, r->trailer);
      p += 4;
    }
  }
  *out_buf = buf;
  *out_len = len;
  return RVN_MAP_OK;
}

uint64_t rvn_map_hash(const struct rvn_map_sector *s)
{
  if (!s || s->record_count > RVN_MAP_MAX_RECORDS ||
      s->blob_len > RVN_MAP_MAX_BYTES || (s->record_count && !s->records) ||
      (s->blob_len && !s->blob))
    return 0;
  struct rvn_hash h;
  rvn_hash_init(&h);
  rvn_hash_u32(&h, s->version);
  rvn_hash_u32(&h, s->opaque_hdr);
  rvn_hash_u32(&h, s->header_count);
  rvn_hash_bytes(&h, &s->header_size, 1);
  rvn_hash_bytes(&h, &s->stub_kind, 1);
  rvn_hash_bytes(&h, &s->v1_opaque, 1);
  rvn_hash_u32(&h, s->record_count);
  for (uint32_t i = 0; i < s->record_count; ++i) {
    const struct rvn_map_record *r = &s->records[i];
    rvn_hash_u32(&h, r->tag);
    rvn_hash_u16(&h, r->seq);
    rvn_hash_u16(&h, r->aux);
    rvn_hash_u16(&h, r->raw_a);
    rvn_hash_u16(&h, r->raw_b);
    rvn_hash_u32(&h, r->trailer);
    rvn_hash_u32(&h, r->body_off);
    rvn_hash_u32(&h, r->body_len);
    rvn_hash_bytes(&h, &r->is_tombstone, 1);
    rvn_hash_bytes(&h, &r->has_trailer, 1);
  }
  rvn_hash_u32(&h, (uint32_t)s->blob_len);
  rvn_hash_bytes(&h, s->blob, s->blob_len);
  return rvn_hash_digest(&h);
}

static int decimal(const char **p, int32_t *out)
{
  const char *s = *p;
  if (*s < '0' || *s > '9')
    return 0;
  int32_t n = 0;
  do {
    int digit = *s++ - '0';
    if (n > (INT32_MAX - digit) / 10)
      return 0;
    n = n * 10 + digit;
  } while (*s >= '0' && *s <= '9');
  *p = s;
  *out = n;
  return 1;
}

enum rvn_map_err rvn_map_parse_coord(const char *path, int32_t *out_level,
                                    int32_t *out_x, int32_t *out_y)
{
  if (!path || !out_level || !out_x || !out_y)
    return RVN_MAP_ERR_ARG;
  const char *p = path;
  for (const char *c = path; *c; ++c) {
    if (*c == '/' || *c == '\\')
      p = c + 1;
  }
  int32_t level, x, y;
  if (!decimal(&p, &level) || *p++ != '_' ||
      !decimal(&p, &x) || *p++ != '_' ||
      !decimal(&p, &y) || *p++ != '.' ||
      (*p != 'd' && *p != 'D'))
    return RVN_MAP_ERR_FORMAT;
  ++p;
  if (*p != 'a' && *p != 'A')
    return RVN_MAP_ERR_FORMAT;
  ++p;
  if ((*p != 't' && *p != 'T') || p[1])
    return RVN_MAP_ERR_FORMAT;
  *out_level = level;
  *out_x = x;
  *out_y = y;
  return RVN_MAP_OK;
}
