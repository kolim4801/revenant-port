/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_WALKMAP_H
#define RVN_SIM_WALKMAP_H

#include <stddef.h>
#include <stdint.h>

#include "sim/catalog.h"
#include "sim/world.h"
#include "vfs/vfs.h"

#define RVN_WALK_CELL_SIZE 16
#define RVN_WALK_SECTOR_CELLS 64u
#define RVN_WALK_MAX_SECTORS 8192u
#define RVN_WALK_VOID INT16_MIN
#define RVN_WALK_BLOCKED INT16_MAX
#define RVN_WALK_DEFAULT_STEP_UP 24
#define RVN_WALK_DEFAULT_STEP_DOWN 64

enum rvn_walk_err {
  RVN_WALK_OK = 0,
  RVN_WALK_ERR_ARG,
  RVN_WALK_ERR_OOM,
  RVN_WALK_ERR_LIMIT,
  RVN_WALK_ERR_VFS,
  RVN_WALK_ERR_FORMAT,
  RVN_WALK_ERR_BLOCKED
};

struct rvn_walk_sector {
  int32_t sx, sy;
  int16_t *cells;
};

/* Single-layer surface heightfield: highest walkable surface or sticky blocker per 16x16 cell. */
struct rvn_walkmap {
  struct rvn_walk_sector *sectors;
  uint32_t sector_count, sector_cap;
  uint32_t stamped_entities, stamped_cells;
};

struct rvn_walker {
  int32_t x, y, z;
  int32_t step_up, step_down;
};

/* Return a static description of the result. */
const char *rvn_walk_strerror(enum rvn_walk_err err);
/* Initialize an empty walkmap. */
void rvn_walkmap_init(struct rvn_walkmap *wm);
/* Release owned sectors and reset the walkmap. */
void rvn_walkmap_free(struct rvn_walkmap *wm);
/* Stamp a row-major imagery grid. Allocation and sector-limit failures can leave partial stamps. */
enum rvn_walk_err rvn_walkmap_stamp_grid(struct rvn_walkmap *wm,
                                        int32_t ent_x, int32_t ent_y, int32_t ent_z,
                                        int16_t walk_regx, int16_t walk_regy, int16_t walk_regz,
                                        const uint8_t *cells, uint16_t w, uint16_t h);
/* Build from state-zero imagery, skipping entire placements whose Z is at or
 * beyond either int16_t limit. Success replaces the initialized output. */
enum rvn_walk_err rvn_walkmap_build_vfs(const struct rvn_world *world,
                                       const struct rvn_catalog *catalog,
                                       const struct rvn_vfs *imagery_vfs,
                                       struct rvn_walkmap *out);
/* Build from loose data and an optional imagery.rvi overlay. */
enum rvn_walk_err rvn_walkmap_build_dir(const char *data_dir,
                                       const struct rvn_world *world,
                                       const struct rvn_catalog *catalog,
                                       struct rvn_walkmap *out);
/* Sample a height or sentinel at world coordinates. */
int16_t rvn_walkmap_sample(const struct rvn_walkmap *wm, int32_t x, int32_t y);
/* Return the deterministic map digest, or zero for an invalid map. */
uint64_t rvn_walkmap_hash(const struct rvn_walkmap *wm);
/* Place a walker on a traversable cell, leaving it unchanged on failure. */
enum rvn_walk_err rvn_walker_spawn(struct rvn_walker *out, const struct rvn_walkmap *wm,
                                   int32_t x, int32_t y, int32_t step_up, int32_t step_down);
/* Spawn at (x, y) validating that sampled surface lies within [z - step_down, z + step_up]. */
enum rvn_walk_err rvn_walker_spawn_z(struct rvn_walker *out,
                                     const struct rvn_walkmap *wm,
                                     int32_t x, int32_t y, int32_t z,
                                     int32_t step_up, int32_t step_down);
/* Advance in bounded sub-steps, trying axis slides at obstacles. */
enum rvn_walk_err rvn_walker_step(struct rvn_walker *walker, const struct rvn_walkmap *wm,
                                  int32_t dx, int32_t dy);

#endif /* RVN_SIM_WALKMAP_H */
