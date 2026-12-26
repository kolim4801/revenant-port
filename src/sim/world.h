/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_WORLD_H
#define RVN_SIM_WORLD_H

#include <stddef.h>
#include <stdint.h>

#include "vfs/vfs.h"

#define RVN_WORLD_MAX_SECTORS 4096u
#define RVN_WORLD_MAX_ENTITIES 65536u
#define RVN_WORLD_SECTOR_SIZE 1024

enum {
  RVN_OF_IMMOBILE = 0x00000001u,
  RVN_OF_AI = 0x00000020u,
  RVN_OF_INVISIBLE = 0x00000080u,
  RVN_OF_EDITOR = 0x00000100u,
  RVN_OF_PAUSE = 0x00200000u,
  RVN_OF_NOWALK = 0x00400000u,
  RVN_OF_PARALIZE = 0x00800000u,
  RVN_OF_ICED = 0x02000000u,
  RVN_OF_INVULNERABLE = 0x10000000u
};

enum rvn_world_err {
  RVN_WORLD_OK = 0,
  RVN_WORLD_ERR_ARG,
  RVN_WORLD_ERR_IO,
  RVN_WORLD_ERR_NOT_FOUND,
  RVN_WORLD_ERR_FORMAT,
  RVN_WORLD_ERR_LIMIT,
  RVN_WORLD_ERR_OOM
};

struct rvn_world_sector {
  int32_t sx, sy;
  uint32_t version, record_count, entity_start, entity_count;
  uint8_t is_opaque;
  uint8_t _pad[3];
};

struct rvn_world_entity {
  int32_t x, y, z;
  uint32_t flags, tag;
  uint32_t type_id;
  uint16_t sector_index;
  uint8_t class_id;
  uint8_t name_len;
  char name[256];
  uint8_t has_light, light_flags, light_r, light_g, light_b, light_intensity;
  uint16_t light_mult;
  uint16_t initial_state;
  uint8_t face;
  uint8_t has_face_state;
};

struct rvn_world {
  int32_t level, min_sx, max_sx, min_sy, max_sy;
  int32_t min_x, max_x, min_y, max_y, min_z, max_z;
  uint32_t sector_count, entity_count;
  struct rvn_world_sector *sectors;
  struct rvn_world_entity *entities;
};

/* Return a static description of the result. */
const char *rvn_world_strerror(enum rvn_world_err err);
/* Initialize an empty world. */
void rvn_world_init(struct rvn_world *w);
/* Release owned arrays and reset the world. */
void rvn_world_free(struct rvn_world *w);
/* Initialize out before first use; success replaces owned arrays and failure leaves out unchanged. */
enum rvn_world_err rvn_world_load_vfs(const struct rvn_vfs *vfs, int32_t level,
                                     struct rvn_world *out);
/* Load using the first available module or data directory, with the same ownership contract. */
enum rvn_world_err rvn_world_load_dir(const char *data_dir, int32_t level,
                                     struct rvn_world *out);
/* Stable legacy digest over sectors and entity geometry/flags/tag/name (excludes type_id). */
uint64_t rvn_world_hash(const struct rvn_world *w);
/* Full deterministic digest including entity type_id for catalog-bound world checks. */
uint64_t rvn_world_full_hash(const struct rvn_world *w);

#endif /* RVN_SIM_WORLD_H */
