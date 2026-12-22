/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_CATALOG_H
#define RVN_SIM_CATALOG_H

#include <stddef.h>
#include <stdint.h>

#include "vfs/vfs.h"

#define RVN_CATALOG_MAX_TYPES 16384u
#define RVN_CATALOG_MAX_LOCATIONS 256u
#define RVN_CATALOG_MAX_AREAS 256u
#define RVN_CATALOG_MAX_EXITS 512u

enum rvn_catalog_err {
  RVN_CATALOG_OK = 0,
  RVN_CATALOG_ERR_ARG,
  RVN_CATALOG_ERR_IO,
  RVN_CATALOG_ERR_NOT_FOUND,
  RVN_CATALOG_ERR_FORMAT,
  RVN_CATALOG_ERR_LIMIT,
  RVN_CATALOG_ERR_OOM
};

struct rvn_catalog_type {
  uint32_t type_id;
  char class_name[32];
  char name[64];
  char imagery[128];
  uint32_t tile_flags;
  uint8_t is_floor_tile;
};

struct rvn_catalog_location {
  char name[64];
  int32_t x, y, z, level;
};

struct rvn_catalog_area {
  char name[64];
  char script[64];
  int32_t level;
  int32_t rect_x1, rect_y1, rect_x2, rect_y2;
  uint8_t has_rect, amb_light, amb_r, amb_g, amb_b;
  uint8_t night_amb_light, night_amb_r, night_amb_g, night_amb_b;
  char bg_effect[32];
};

struct rvn_catalog_exit {
  char name[64];
  int32_t x, y, z, level;
  uint32_t map_index;
  uint8_t ambient, amb_r, amb_g, amb_b;
};

struct rvn_catalog {
  uint32_t type_count, location_count, area_count;
  struct rvn_catalog_type *types;
  struct rvn_catalog_location *locations;
  struct rvn_catalog_area *areas;
  uint32_t exit_count;
  struct rvn_catalog_exit *exits;
};

/* Return a static description of the result. */
const char *rvn_catalog_strerror(enum rvn_catalog_err err);
/* Initialize an empty catalog. */
void rvn_catalog_init(struct rvn_catalog *c);
/* Release owned arrays and reset the catalog. */
void rvn_catalog_free(struct rvn_catalog *c);
/* Initialize out before first use. Success replaces it and failure preserves it.
 * Pass NULL for module_vfs to load only class definitions. */
enum rvn_catalog_err rvn_catalog_load_vfs(const struct rvn_vfs *imagery_vfs,
                                         const struct rvn_vfs *module_vfs,
                                         struct rvn_catalog *out);
/* Load optional module definitions (location.def, area.def, exit.def) without
 * requiring imagery class.def. Preserves out on failure. */
enum rvn_catalog_err rvn_catalog_load_module_vfs(const struct rvn_vfs *module_vfs,
                                                 struct rvn_catalog *out);
/* Load from archives or loose data using the same ownership contract. */
enum rvn_catalog_err rvn_catalog_load_dir(const char *data_dir,
                                         struct rvn_catalog *out);
/* Find a type by ID, or return NULL. */
const struct rvn_catalog_type *rvn_catalog_find_type(const struct rvn_catalog *c,
                                                     uint32_t type_id);
/* Find the first ASCII case-insensitive name match, or return NULL. */
const struct rvn_catalog_location *rvn_catalog_find_location(
    const struct rvn_catalog *c, const char *name);
/* Find the first containing rectangle, then the first level default, or NULL. */
const struct rvn_catalog_area *rvn_catalog_find_area(const struct rvn_catalog *c,
                                                     int32_t level, int32_t x, int32_t y);
/* Find the first ASCII case-insensitive name match, or return NULL. */
const struct rvn_catalog_exit *rvn_catalog_find_exit(
    const struct rvn_catalog *c, const char *name);
/* Hash catalog fields in order, or return zero for invalid input. */
uint64_t rvn_catalog_hash(const struct rvn_catalog *c);

#endif /* RVN_SIM_CATALOG_H */
