/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_FMT_MAP_H
#define RVN_FMT_MAP_H

#include <stddef.h>
#include <stdint.h>

#define RVN_MAP_MAX_BYTES (4u * 1024u * 1024u)
#define RVN_MAP_MAX_RECORDS 65536u

enum rvn_map_err {
  RVN_MAP_OK = 0,
  RVN_MAP_ERR_ARG,
  RVN_MAP_ERR_FORMAT,
  RVN_MAP_ERR_UNSUPPORTED,
  RVN_MAP_ERR_LIMIT,
  RVN_MAP_ERR_OOM
};

enum rvn_map_stub {
  RVN_MAP_STUB_NONE = 0,
  RVN_MAP_STUB_16B,
  RVN_MAP_STUB_12B_V13, /* Also the accepted empty v10 and v12 shape. */
  RVN_MAP_STUB_10B_V1
};

struct rvn_map_record {
  uint32_t tag;
  uint16_t seq;
  uint16_t aux;
  uint16_t raw_a;
  uint16_t raw_b;
  uint32_t trailer;
  uint32_t body_off;
  uint32_t body_len;
  uint8_t is_tombstone;
  uint8_t has_trailer;
  uint8_t _pad[2];
};

struct rvn_map_sector {
  uint32_t version;
  uint32_t opaque_hdr;
  uint32_t header_count;
  uint8_t header_size;
  uint8_t stub_kind;
  uint8_t v1_opaque;
  uint8_t reserved;
  uint32_t record_count;
  struct rvn_map_record *records;
  /* Packed record bodies in record order, or the complete opaque v1 payload. */
  uint8_t *blob;
  size_t blob_len;
};

const char *rvn_map_strerror(enum rvn_map_err err);
void rvn_map_init(struct rvn_map_sector *s);
void rvn_map_free(struct rvn_map_sector *s);
/* Initialize out before first use. Success replaces its owned data. */
enum rvn_map_err rvn_map_parse(const uint8_t *buf, size_t len,
                              struct rvn_map_sector *out);
/* On success, the caller owns the buffer and can release it with free(). */
enum rvn_map_err rvn_map_write(const struct rvn_map_sector *s, uint8_t **out_buf,
                              size_t *out_len);
uint64_t rvn_map_hash(const struct rvn_map_sector *s);
enum rvn_map_err rvn_map_parse_coord(const char *path, int32_t *out_level,
                                    int32_t *out_x, int32_t *out_y);

#endif /* RVN_FMT_MAP_H */
