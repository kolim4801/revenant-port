/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "fmt/fmt.h"
#include "vfs/vfs.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
  if (!(cond)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; } \
} while (0)

static void put32(uint8_t *b, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i)
    b[i] = (uint8_t)(v >> (8 * i));
}

static enum rvn_map_err write_result(const struct rvn_map_sector *s)
{
  uint8_t marker, *out = &marker;
  size_t len = 23;
  enum rvn_map_err err = rvn_map_write(s, &out, &len);
  if (err == RVN_MAP_OK)
    free(out);
  else if (out != &marker || len != 23)
    return (enum rvn_map_err)-1;
  return err;
}

static int round_trip(const uint8_t *bytes, size_t size, struct rvn_map_sector *s)
{
  uint8_t *written = NULL;
  size_t len = 0;
  enum rvn_map_err err = rvn_map_parse(bytes, size, s);
  if (err == RVN_MAP_OK)
    err = rvn_map_write(s, &written, &len);
  int ok = err == RVN_MAP_OK && len == size && !memcmp(bytes, written, size);
  if (!ok)
    fprintf(stderr, "MAP round-trip: %s (%zu bytes)\n", rvn_map_strerror(err), size);
  free(written);
  return ok;
}

static int synthetic(struct rvn_map_sector *s)
{
  uint8_t wide[] = {
    'M', 'A', 'P', ' ', 15, 0, 0, 0, 0x34, 0x12, 0xad, 0xde, 2, 0, 0, 0,
    1, 2, 3, 4, 5, 6, 7, 8, 4, 0, 2, 0, 0x71, 0x82, 2, 0, 0, 0,
    0xff, 0xff,
    2, 0, 4, 0, 3, 0, 2, 0, 1, 0, 0, 0, 0x93,
    0xff, 0xff
  };
  for (unsigned version = 14; version <= 15; ++version) {
    wide[4] = (uint8_t)version;
    CHECK(round_trip(wide, sizeof wide, s));
    CHECK(s->opaque_hdr == 0xdead1234u && s->header_count == 2 &&
          s->record_count == 4 && s->blob_len == 3);
    CHECK(s->records[0].tag == 0x04030201u && s->records[0].seq == 0x0605 &&
          s->records[0].aux == 0x0807 && s->records[0].raw_a == 4 &&
          s->records[0].raw_b == 2 && s->records[0].trailer == 2 &&
          s->records[0].has_trailer && s->records[0].body_len == 2);
    CHECK(s->records[1].is_tombstone && s->records[2].body_off == 2 &&
          !s->records[2].has_trailer && s->records[3].is_tombstone);
  }
  uint64_t digest = rvn_map_hash(s);
  CHECK(digest == UINT64_C(0x397f271a7279b1ff));
  s->records[0]._pad[0] = 0xff;
  s->records[0]._pad[1] = 0x55;
  CHECK(rvn_map_hash(s) == digest);
  s->blob[0] ^= 1;
  CHECK(rvn_map_hash(s) != digest);
  s->blob[0] ^= 1;
  s->records[0].trailer = 1;
  CHECK(write_result(s) == RVN_MAP_ERR_FORMAT);
  s->records[0].trailer = 2;
  s->records[2].body_off = UINT32_MAX;
  CHECK(write_result(s) == RVN_MAP_ERR_FORMAT);
  s->records[2].body_off = 2;
  s->records[2].body_len = UINT32_MAX;
  CHECK(write_result(s) == RVN_MAP_ERR_FORMAT);

  for (size_t i = 0; i < sizeof wide; ++i)
    CHECK(rvn_map_parse(wide, i, s) == RVN_MAP_ERR_FORMAT);
  CHECK(s->record_count == 4);
  wide[24] = 1;
  CHECK(rvn_map_parse(wide, sizeof wide, s) == RVN_MAP_ERR_FORMAT);
  wide[24] = 4;
  wide[30] = 0xff;
  wide[31] = 0xff;
  wide[32] = 0xff;
  wide[33] = 0xff;
  CHECK(rvn_map_parse(wide, sizeof wide, s) == RVN_MAP_ERR_FORMAT);
  wide[30] = 2;
  wide[31] = wide[32] = wide[33] = 0;
  wide[12] = 4;
  CHECK(rvn_map_parse(wide, sizeof wide, s) == RVN_MAP_ERR_FORMAT);
  wide[12] = 5;
  CHECK(rvn_map_parse(wide, sizeof wide, s) == RVN_MAP_ERR_FORMAT);
  wide[12] = 0;
  CHECK(rvn_map_parse(wide, sizeof wide, s) == RVN_MAP_ERR_FORMAT);
  CHECK(round_trip(wide, 16, s) && s->stub_kind == RVN_MAP_STUB_16B);
  s->stub_kind = RVN_MAP_STUB_NONE;
  CHECK(write_result(s) == RVN_MAP_ERR_FORMAT);
  for (unsigned version = 14; version <= 15; ++version) {
    wide[4] = (uint8_t)version;
    wide[12] = 1;
    CHECK(rvn_map_parse(wide, 16, s) == RVN_MAP_ERR_FORMAT);
    wide[12] = 0;
    wide[30] = 2;
    CHECK(rvn_map_parse(wide, sizeof wide, s) == RVN_MAP_ERR_FORMAT);
    wide[30] = 4;
    CHECK(round_trip(wide, sizeof wide, s) && s->stub_kind == RVN_MAP_STUB_NONE &&
          s->header_count == 0 && s->record_count == 4 &&
          s->records[0].trailer == 4);
    s->records[0].trailer = 2;
    CHECK(write_result(s) == RVN_MAP_ERR_FORMAT);
  }

  uint8_t narrow[] = {
    'M', 'A', 'P', ' ', 10, 0, 0, 0, 2, 0, 0, 0,
    0x34, 0x12, 0, 0, 3, 0, 4, 0, 2, 0, 0x56, 0x78, 0xff, 0xff
  };
  const uint8_t versions[] = {10, 12, 13};
  for (size_t i = 0; i < sizeof versions; ++i) {
    narrow[4] = versions[i];
    narrow[8] = 2;
    CHECK(round_trip(narrow, sizeof narrow, s));
    CHECK(s->header_size == 12 && s->records[0].raw_a == 2 &&
          !s->records[0].raw_b && s->records[1].is_tombstone);
    CHECK(rvn_map_parse(narrow, sizeof narrow - 2, s) == RVN_MAP_ERR_FORMAT);
    narrow[8] = 0;
    CHECK(round_trip(narrow, 12, s) && s->stub_kind == RVN_MAP_STUB_12B_V13);
  }
  narrow[4] = 12;
  narrow[8] = 1;
  narrow[12] = narrow[13] = 0xff;
  CHECK(round_trip(narrow, 14, s) && s->stub_kind == RVN_MAP_STUB_NONE &&
        s->record_count == 1 && s->records[0].is_tombstone);
  narrow[8] = 2;
  CHECK(rvn_map_parse(narrow, 14, s) == RVN_MAP_ERR_FORMAT);
  narrow[4] = 11;
  CHECK(rvn_map_parse(narrow, 14, s) == RVN_MAP_ERR_UNSUPPORTED);
  narrow[0] = 0;
  CHECK(rvn_map_parse(narrow, 14, s) == RVN_MAP_ERR_FORMAT);

  uint8_t legacy[] = {
    'M', 'A', 'P', ' ', 1, 0, 0, 0, 2, 0,
    0, 0, 9, 0, 0x67, 0, 9, 0, 0x11, 0x22, 0x33, 0x44,
    0xff, 0, 10, 0, 2, 1, 4, 3, 0x55, 0, 9, 0, 0x66
  };
  CHECK(round_trip(legacy, sizeof legacy, s));
  CHECK(s->v1_opaque == 1 && !s->record_count && s->blob_len == sizeof legacy - 10);
  s->v1_opaque = 0;
  CHECK(write_result(s) == RVN_MAP_ERR_FORMAT);
  s->v1_opaque = 1;
  s->record_count = 1;
  CHECK(write_result(s) == RVN_MAP_ERR_FORMAT);
  s->record_count = 0;
  legacy[8] = 4;
  CHECK(rvn_map_parse(legacy, sizeof legacy, s) == RVN_MAP_ERR_FORMAT);
  legacy[8] = 1;
  for (size_t len = 0; len < 18; ++len)
    CHECK(rvn_map_parse(legacy, len, s) == RVN_MAP_ERR_FORMAT);
  CHECK(round_trip(legacy, 18, s) && s->v1_opaque == 1 &&
        !s->record_count && s->blob_len == 8);
  legacy[12] = 0;
  CHECK(rvn_map_parse(legacy, 18, s) == RVN_MAP_ERR_FORMAT);
  legacy[12] = 9;
  legacy[10] = 0xff;
  CHECK(rvn_map_parse(legacy, 18, s) == RVN_MAP_ERR_FORMAT);
  legacy[8] = 0;
  CHECK(round_trip(legacy, 10, s) && s->stub_kind == RVN_MAP_STUB_10B_V1);
  s->stub_kind = RVN_MAP_STUB_NONE;
  CHECK(write_result(s) == RVN_MAP_ERR_FORMAT);
  CHECK(rvn_map_parse(legacy, RVN_MAP_MAX_BYTES + 1, s) == RVN_MAP_ERR_LIMIT);
  CHECK(rvn_map_parse(NULL, 0, s) == RVN_MAP_ERR_ARG);
  CHECK(write_result(NULL) == RVN_MAP_ERR_ARG);

  size_t len = 12 + (RVN_MAP_MAX_RECORDS + 1) * 2;
  uint8_t *many = malloc(len);
  CHECK(many);
  memcpy(many, narrow, 12);
  many[0] = 'M';
  put32(many + 4, 13);
  put32(many + 8, RVN_MAP_MAX_RECORDS);
  memset(many + 12, 0xff, len - 12);
  int max_ok = round_trip(many, len - 2, s);
  enum rvn_map_err too_many = rvn_map_parse(many, len, s);
  free(many);
  CHECK(max_ok && too_many == RVN_MAP_ERR_LIMIT);
  s->record_count = RVN_MAP_MAX_RECORDS + 1;
  CHECK(write_result(s) == RVN_MAP_ERR_LIMIT);
  return 0;
}

static int coordinates(void)
{
  int32_t l, x, y;
  CHECK(rvn_map_parse_coord("parent\\dir/00_2147483647_09.DaT", &l, &x, &y)
        == RVN_MAP_OK && l == 0 && x == INT32_MAX && y == 9);
  const char *bad[] = {"", "p/", "-1_2_3.dat", "1_+2_3.dat", " 1_2_3.dat",
    "1_2_3.dat ", "2147483648_2_3.dat", "1_2_3_4.dat", "1__3.dat",
    "1_2_3.dat.bak", "1_2_3.d", "1_2_3.", "1_2_3", "1_2", "1"};
  for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i) {
    CHECK(rvn_map_parse_coord(bad[i], &l, &x, &y) == RVN_MAP_ERR_FORMAT);
    CHECK(l == 0 && x == INT32_MAX && y == 9);
  }
  CHECK(rvn_map_parse_coord(NULL, &l, &x, &y) == RVN_MAP_ERR_ARG);
  return 0;
}

#ifdef O_PATH
static int owner_sector(const struct rvn_vfs *vfs, const char *path,
                        struct rvn_map_sector *s)
{
  int32_t l, x, y;
  uint8_t *data;
  size_t len;
  if (rvn_map_parse_coord(path, &l, &x, &y) != RVN_MAP_OK ||
      rvn_vfs_read(vfs, path, RVN_MAP_MAX_BYTES, &data, &len) != RVN_VFS_OK)
    return 0;
  int ok = round_trip(data, len, s);
  free(data);
  return ok;
}

static int owner_corpus(const char *root)
{
  const char *sources[] = {
    "Modules/Ahkuilon.rvm", "Modules/Deathmatch1.rvm", "Modules/Deathmatch2.rvm",
    "Modules/Deathmatch3.rvm", "Modules/Deathmatch4.rvm", "Modules/Deathmatch5.rvm",
    "Modules/Deathmatch6.rvm", "Modules/Demo", "Curmap"
  };
  for (size_t i = 0; i < sizeof sources / sizeof *sources; ++i) {
    char path[4096];
    int n = snprintf(path, sizeof path, "%s/%s", root, sources[i]);
    CHECK(n > 0 && (size_t)n < sizeof path);
    struct rvn_vfs vfs;
    rvn_vfs_init(&vfs);
    int zip = i < 7;
    enum rvn_vfs_err err = zip ? rvn_vfs_mount_zip(&vfs, path) :
      rvn_vfs_mount_dir(&vfs, path);
    struct rvn_vfs_entry_info *entries = NULL;
    size_t count = 0;
    if (err == RVN_VFS_OK)
      err = rvn_vfs_list(&vfs, i == 8 ? "" : "map", &entries, &count);
    struct rvn_map_sector s;
    rvn_map_init(&s);
    size_t sectors = 0, opaque = 0;
    for (size_t j = 0; j < count; ++j) {
      const char *file = entries[j].path, *ext = strrchr(file, '.');
      if (!ext || strlen(ext) != 4 || (ext[1] != 'd' && ext[1] != 'D') ||
          (ext[2] != 'a' && ext[2] != 'A') || (ext[3] != 't' && ext[3] != 'T'))
        continue;
      if (!owner_sector(&vfs, file, &s)) {
        fprintf(stderr, "%s: sector %s failed\n", sources[i], file);
        err = RVN_VFS_ERR_FORMAT;
        break;
      }
      ++sectors;
      opaque += s.v1_opaque;
    }
    rvn_map_free(&s);
    free(entries);
    rvn_vfs_destroy(&vfs);
    fprintf(stderr, "%s: %zu sectors, %zu opaque v1 (%s)\n",
            sources[i], sectors, opaque, rvn_vfs_strerror(err));
    CHECK(err == RVN_VFS_OK && sectors > 0);
    if (i == 0)
      CHECK(sectors == 4896 && opaque == 27);
    if (i == 7)
      CHECK(sectors == 314);
  }
  return 0;
}

#endif

int main(void)
{
  struct rvn_map_sector s;
  rvn_map_init(&s);
  int failed = synthetic(&s);
  rvn_map_free(&s);
  if (failed || coordinates())
    return 1;
#ifdef O_PATH
  const char *owner = getenv("RVN_OWNER_DIR");
  return owner && *owner ? owner_corpus(owner) : 0;
#else
  return 0;
#endif
}
