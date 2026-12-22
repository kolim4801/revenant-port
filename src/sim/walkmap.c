/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/walkmap.h"

#include <stdlib.h>
#include <string.h>

#include "core/core.h"
#include "fmt/cgsr.h"

#define SECTOR_AREA (RVN_WALK_SECTOR_CELLS * RVN_WALK_SECTOR_CELLS)
#define RVN_WALK_MAX_STAMP_CELLS ((uint64_t)RVN_WALK_MAX_SECTORS * SECTOR_AREA * 2u)
#define RVN_WALK_CACHE_BUDGET_BYTES (16u * 1024u * 1024u)
#define RVN_WALK_CACHE_MAX_ENTRIES 4096u
#define RVN_WALK_MAX_ASSET_MISSES 8192u
#define RVN_WALK_MAX_ASSET_BYTES ((uint64_t)256u * 1024u * 1024u)

const char *rvn_walk_strerror(enum rvn_walk_err err) {
  switch (err) {
    case RVN_WALK_OK: return "ok";
    case RVN_WALK_ERR_ARG: return "invalid argument";
    case RVN_WALK_ERR_OOM: return "out of memory";
    case RVN_WALK_ERR_LIMIT: return "limit exceeded";
    case RVN_WALK_ERR_VFS: return "VFS error";
    case RVN_WALK_ERR_FORMAT: return "invalid or unsupported format";
    case RVN_WALK_ERR_BLOCKED: return "blocked";
    default: return "unknown walkmap error";
  }
}

void rvn_walkmap_init(struct rvn_walkmap *wm) {
  if (wm)
    *wm = (struct rvn_walkmap){0};
}

void rvn_walkmap_free(struct rvn_walkmap *wm) {
  if (wm) {
    for (uint32_t i = 0; i < wm->sector_count; ++i)
      free(wm->sectors[i].cells);
    free(wm->sectors);
    rvn_walkmap_init(wm);
  }
}

static int64_t floor_div_i64(int64_t a, int64_t d) {
  return a / d - (a % d < 0);
}

static int fits_i32(int64_t value) {
  return value >= INT32_MIN && value <= INT32_MAX;
}

static int valid_map(const struct rvn_walkmap *wm) {
  return wm && wm->sector_count <= RVN_WALK_MAX_SECTORS &&
         (!wm->sector_count || wm->sectors);
}

static int sector_before(const struct rvn_walk_sector *sector, int32_t sx, int32_t sy) {
  return sector->sx < sx || (sector->sx == sx && sector->sy < sy);
}

/* Return the matching index or the insertion position. */
static uint32_t sector_index(const struct rvn_walkmap *wm, int32_t sx, int32_t sy) {
  uint32_t lo = 0, hi = wm->sector_count;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2u;
    if (sector_before(&wm->sectors[mid], sx, sy))
      lo = mid + 1u;
    else
      hi = mid;
  }
  return lo;
}

static int sector_matches(const struct rvn_walkmap *wm, uint32_t i,
                          int32_t sx, int32_t sy) {
  return i < wm->sector_count && wm->sectors[i].sx == sx && wm->sectors[i].sy == sy;
}

static enum rvn_walk_err ensure_sector(struct rvn_walkmap *wm, int32_t sx, int32_t sy,
                                       int16_t **out) {
  uint32_t i = sector_index(wm, sx, sy);
  if (sector_matches(wm, i, sx, sy)) {
    *out = wm->sectors[i].cells;
    return *out ? RVN_WALK_OK : RVN_WALK_ERR_ARG;
  }
  if (wm->sector_count == RVN_WALK_MAX_SECTORS)
    return RVN_WALK_ERR_LIMIT;

  if (wm->sector_count == wm->sector_cap) {
    uint32_t cap = wm->sector_cap ? wm->sector_cap * 2u : 8u;
    if (cap > RVN_WALK_MAX_SECTORS)
      cap = RVN_WALK_MAX_SECTORS;
    struct rvn_walk_sector *sectors = realloc(wm->sectors, cap * sizeof *sectors);
    if (!sectors)
      return RVN_WALK_ERR_OOM;
    wm->sectors = sectors;
    wm->sector_cap = cap;
  }

  int16_t *cells = malloc(SECTOR_AREA * sizeof *cells);
  if (!cells)
    return RVN_WALK_ERR_OOM;
  for (size_t k = 0; k < SECTOR_AREA; ++k)
    cells[k] = RVN_WALK_VOID;

  memmove(&wm->sectors[i + 1u], &wm->sectors[i],
          (wm->sector_count - i) * sizeof *wm->sectors);
  wm->sectors[i] = (struct rvn_walk_sector){sx, sy, cells};
  ++wm->sector_count;
  *out = cells;
  return RVN_WALK_OK;
}

static size_t cell_index(int64_t x, int64_t y, int64_t sx, int64_t sy) {
  size_t local_x = (size_t)(x - sx * RVN_WALK_SECTOR_CELLS);
  size_t local_y = (size_t)(y - sy * RVN_WALK_SECTOR_CELLS);
  return local_y * RVN_WALK_SECTOR_CELLS + local_x;
}

static int16_t stamp_height(int64_t base_z, uint8_t value) {
  return value == UINT8_MAX ? RVN_WALK_BLOCKED : (int16_t)(base_z + value);
}

enum rvn_walk_err rvn_walkmap_stamp_grid(struct rvn_walkmap *wm,
                                        int32_t ent_x, int32_t ent_y, int32_t ent_z,
                                        int16_t walk_regx, int16_t walk_regy, int16_t walk_regz,
                                        const uint8_t *cells, uint16_t w, uint16_t h) {
  if (!wm || (!cells && (w || h)))
    return RVN_WALK_ERR_ARG;
  if ((uint64_t)w * h > RVN_WALK_MAX_STAMP_CELLS)
    return RVN_WALK_ERR_LIMIT;
  if (wm->sector_count > RVN_WALK_MAX_SECTORS)
    return RVN_WALK_ERR_LIMIT;
  if (!w || !h)
    return RVN_WALK_OK;
  if ((wm->sector_cap && !wm->sectors) || wm->sector_count > wm->sector_cap)
    return RVN_WALK_ERR_ARG;

  int64_t x0 = floor_div_i64(ent_x, RVN_WALK_CELL_SIZE) - walk_regx;
  int64_t y0 = floor_div_i64(ent_y, RVN_WALK_CELL_SIZE) - walk_regy;
  if (!fits_i32(floor_div_i64(x0, RVN_WALK_SECTOR_CELLS)) ||
      !fits_i32(floor_div_i64(x0 + w - 1, RVN_WALK_SECTOR_CELLS)) ||
      !fits_i32(floor_div_i64(y0, RVN_WALK_SECTOR_CELLS)) ||
      !fits_i32(floor_div_i64(y0 + h - 1, RVN_WALK_SECTOR_CELLS)))
    return RVN_WALK_ERR_LIMIT;

  int64_t base_z = (int64_t)ent_z + walk_regz;
  for (size_t i = 0; i < (size_t)w * h; ++i) {
    uint8_t value = cells[i];
    if (value > 0 && value < UINT8_MAX &&
        (base_z + value <= INT16_MIN || base_z + value >= INT16_MAX))
      return RVN_WALK_ERR_LIMIT;
  }

  for (uint32_t cy = 0; cy < h; ++cy) {
    int64_t y = y0 + cy;
    int32_t sy = (int32_t)floor_div_i64(y, RVN_WALK_SECTOR_CELLS);
    int32_t prev_sx = 0;
    int16_t *sector_cells = NULL;
    for (uint32_t cx = 0; cx < w; ++cx) {
      uint8_t value = cells[(size_t)cy * w + cx];
      if (!value)
        continue;
      int64_t x = x0 + cx;
      int32_t sx = (int32_t)floor_div_i64(x, RVN_WALK_SECTOR_CELLS);
      if (!sector_cells || sx != prev_sx) {
        enum rvn_walk_err err = ensure_sector(wm, sx, sy, &sector_cells);
        if (err != RVN_WALK_OK)
          return err;
        prev_sx = sx;
      }
      int16_t *dst = &sector_cells[cell_index(x, y, sx, sy)];
      int16_t height = stamp_height(base_z, value);
      if (height > *dst)
        *dst = height;
      ++wm->stamped_cells;
    }
  }
  ++wm->stamped_entities;
  return RVN_WALK_OK;
}

static enum rvn_walk_err walk_vfs_error(enum rvn_vfs_err err) {
  switch (err) {
    case RVN_VFS_ERR_OOM: return RVN_WALK_ERR_OOM;
    case RVN_VFS_ERR_LIMIT: return RVN_WALK_ERR_LIMIT;
    case RVN_VFS_ERR_FORMAT: return RVN_WALK_ERR_FORMAT;
    default: return RVN_WALK_ERR_VFS;
  }
}

struct cache_entry {
  uint32_t type_id;
  uint8_t has_walkmap;
  int16_t regx, regy, regz;
  uint16_t w, h;
  uint8_t *cells;
  uint64_t last_use;
};

static enum rvn_walk_err load_walkmap(struct cache_entry *entry,
                                      const struct rvn_catalog *catalog,
                                      const struct rvn_vfs *vfs,
                                      uint64_t *asset_bytes) {
  uint64_t rem = RVN_WALK_MAX_ASSET_BYTES - *asset_bytes;
  if (!rem)
    return RVN_WALK_ERR_LIMIT;
  const struct rvn_catalog_type *type = rvn_catalog_find_type(catalog, entry->type_id);
  if (!type)
    return RVN_WALK_OK;

  uint8_t *buf;
  size_t len;
  size_t read_limit = rem < RVN_CGSR_MAX_BYTES ? (size_t)rem : (size_t)RVN_CGSR_MAX_BYTES;
  enum rvn_vfs_err verr = rvn_vfs_read(vfs, type->imagery, read_limit, &buf, &len);
  if (verr == RVN_VFS_ERR_NOT_FOUND)
    return RVN_WALK_OK;
  if (verr != RVN_VFS_OK)
    return walk_vfs_error(verr);
  *asset_bytes += len;

  struct rvn_cgsr asset = {0};
  const uint8_t *cells = NULL;
  enum rvn_cgsr_err err = rvn_cgsr_parse(buf, len, &asset);
  if (err == RVN_CGSR_OK && asset.state_count)
    err = rvn_cgsr_walkmap(&asset, 0, &cells, &entry->w, &entry->h);
  if (err == RVN_CGSR_OK && cells) {
    size_t cell_bytes = (size_t)entry->w * entry->h;
    entry->cells = malloc(cell_bytes);
    if (entry->cells) {
      memcpy(entry->cells, cells, cell_bytes);
      entry->has_walkmap = 1;
      entry->regx = asset.states[0].walk_regx;
      entry->regy = asset.states[0].walk_regy;
      entry->regz = asset.states[0].walk_regz;
    } else {
      err = RVN_CGSR_ERR_OOM;
    }
  }
  rvn_cgsr_free(&asset);
  free(buf);
  if (err == RVN_CGSR_OK)
    return RVN_WALK_OK;
  return err == RVN_CGSR_ERR_OOM ? RVN_WALK_ERR_OOM : RVN_WALK_ERR_FORMAT;
}

enum rvn_walk_err rvn_walkmap_build_vfs(const struct rvn_world *world,
                                       const struct rvn_catalog *catalog,
                                       const struct rvn_vfs *imagery_vfs,
                                       struct rvn_walkmap *out) {
  if (!world || !catalog || !imagery_vfs || !out || (world->entity_count && !world->entities))
    return RVN_WALK_ERR_ARG;
  if (world->entity_count > RVN_WORLD_MAX_ENTITIES)
    return RVN_WALK_ERR_LIMIT;

  uint32_t cap = world->entity_count < RVN_WALK_CACHE_MAX_ENTRIES ?
                 world->entity_count : RVN_WALK_CACHE_MAX_ENTRIES;
  struct cache_entry *cache = cap ? malloc(cap * sizeof *cache) : NULL;
  if (cap && !cache)
    return RVN_WALK_ERR_OOM;
  uint32_t count = 0;
  size_t used_bytes = 0;

  struct rvn_walkmap tmp;
  rvn_walkmap_init(&tmp);
  enum rvn_walk_err err = RVN_WALK_OK;
  uint64_t stamp_work = 0;
  uint32_t asset_misses = 0;
  uint64_t asset_bytes = 0;
  for (uint32_t i = 0; i < world->entity_count; ++i) {
    const struct rvn_world_entity *ent = &world->entities[i];
    /* Keep entries sorted by type ID for lookup, independently of recency. */
    uint32_t slot = 0;
    uint32_t end = count;
    while (slot < end) {
      uint32_t mid = slot + (end - slot) / 2u;
      if (cache[mid].type_id < ent->type_id)
        slot = mid + 1u;
      else
        end = mid;
    }
    struct cache_entry loaded = {.type_id = ent->type_id};
    struct cache_entry *entry =
        slot < count && cache[slot].type_id == ent->type_id ? &cache[slot] : &loaded;
    if (entry == &loaded) {
      if (asset_misses >= RVN_WALK_MAX_ASSET_MISSES) {
        err = RVN_WALK_ERR_LIMIT;
        break;
      }
      ++asset_misses;
      err = load_walkmap(entry, catalog, imagery_vfs, &asset_bytes);
      if (err != RVN_WALK_OK)
        break;
    }

    entry->last_use = (uint64_t)i + 1;
    if (entry->has_walkmap && ent->z > INT16_MIN && ent->z < INT16_MAX) {
      uint64_t grid_cells = (uint64_t)entry->w * entry->h;
      if (grid_cells > RVN_WALK_MAX_STAMP_CELLS - stamp_work) {
        free(loaded.cells);
        err = RVN_WALK_ERR_LIMIT;
        break;
      }
      stamp_work += grid_cells;
      err = rvn_walkmap_stamp_grid(&tmp, ent->x, ent->y, ent->z,
                                  entry->regx, entry->regy, entry->regz,
                                  entry->cells, entry->w, entry->h);
    }

    if (entry == &loaded) {
      size_t cell_bytes = (size_t)loaded.w * loaded.h;
      if (err == RVN_WALK_OK && cell_bytes <= RVN_WALK_CACHE_BUDGET_BYTES) {
        while (count == cap || used_bytes + cell_bytes > RVN_WALK_CACHE_BUDGET_BYTES) {
          uint32_t victim = count;
          for (uint32_t k = 0; k < count; ++k) {
            if ((count == cap || cache[k].cells) &&
                (victim == count || cache[k].last_use < cache[victim].last_use))
              victim = k;
          }
          if (victim == count)
            break;
          if (cache[victim].cells) {
            used_bytes -= (size_t)cache[victim].w * cache[victim].h;
            free(cache[victim].cells);
          }
          --count;
          memmove(&cache[victim], &cache[victim + 1u], (count - victim) * sizeof *cache);
          if (victim < slot)
            --slot;
        }
        if (count < cap) {
          memmove(&cache[slot + 1u], &cache[slot], (count - slot) * sizeof *cache);
          cache[slot] = loaded;
          ++count;
          used_bytes += cell_bytes;
          loaded.cells = NULL;
        }
      }
      free(loaded.cells);
    }
    if (err != RVN_WALK_OK)
      break;
  }

  for (uint32_t i = 0; i < count; ++i)
    free(cache[i].cells);
  free(cache);
  if (err == RVN_WALK_OK) {
    rvn_walkmap_free(out);
    *out = tmp;
  } else {
    rvn_walkmap_free(&tmp);
  }
  return err;
}

enum rvn_walk_err rvn_walkmap_build_dir(const char *data_dir,
                                       const struct rvn_world *world,
                                       const struct rvn_catalog *catalog,
                                       struct rvn_walkmap *out) {
  if (!data_dir || !*data_dir || !world || !catalog || !out)
    return RVN_WALK_ERR_ARG;

  struct rvn_vfs *vfs = malloc(sizeof *vfs);
  if (!vfs)
    return RVN_WALK_ERR_OOM;
  rvn_vfs_init(vfs);
  enum rvn_vfs_err verr = rvn_vfs_mount_dir(vfs, data_dir);
  enum rvn_walk_err err;
  if (verr == RVN_VFS_OK) {
    verr = rvn_vfs_mount_zip_under(vfs, data_dir, "imagery.rvi");
    if (verr == RVN_VFS_ERR_NOT_FOUND)
      verr = RVN_VFS_OK;
  }
  if (verr == RVN_VFS_OK)
    err = rvn_walkmap_build_vfs(world, catalog, vfs, out);
  else
    err = walk_vfs_error(verr);
  rvn_vfs_destroy(vfs);
  free(vfs);
  return err;
}

int16_t rvn_walkmap_sample(const struct rvn_walkmap *wm, int32_t x, int32_t y) {
  if (!valid_map(wm))
    return RVN_WALK_VOID;

  int64_t cx = floor_div_i64(x, RVN_WALK_CELL_SIZE);
  int64_t cy = floor_div_i64(y, RVN_WALK_CELL_SIZE);
  int64_t sx = floor_div_i64(cx, RVN_WALK_SECTOR_CELLS);
  int64_t sy = floor_div_i64(cy, RVN_WALK_SECTOR_CELLS);
  if (!fits_i32(sx) || !fits_i32(sy))
    return RVN_WALK_VOID;

  uint32_t i = sector_index(wm, (int32_t)sx, (int32_t)sy);
  if (!sector_matches(wm, i, (int32_t)sx, (int32_t)sy) || !wm->sectors[i].cells)
    return RVN_WALK_VOID;
  return wm->sectors[i].cells[cell_index(cx, cy, sx, sy)];
}

uint64_t rvn_walkmap_hash(const struct rvn_walkmap *wm) {
  if (!valid_map(wm))
    return 0;

  struct rvn_hash hash;
  rvn_hash_init(&hash);
  rvn_hash_u32(&hash, wm->sector_count);
  rvn_hash_u32(&hash, wm->stamped_entities);
  rvn_hash_u32(&hash, wm->stamped_cells);
  for (uint32_t i = 0; i < wm->sector_count; ++i) {
    const struct rvn_walk_sector *sector = &wm->sectors[i];
    if (!sector->cells || (i && !sector_before(sector - 1, sector->sx, sector->sy)))
      return 0;
    rvn_hash_u32(&hash, (uint32_t)sector->sx);
    rvn_hash_u32(&hash, (uint32_t)sector->sy);
    for (size_t k = 0; k < SECTOR_AREA; ++k)
      rvn_hash_u16(&hash, (uint16_t)sector->cells[k]);
  }
  return rvn_hash_digest(&hash);
}

enum rvn_walk_err rvn_walker_spawn(struct rvn_walker *out, const struct rvn_walkmap *wm,
                                  int32_t x, int32_t y, int32_t step_up, int32_t step_down) {
  if (!out || !valid_map(wm) || step_up < 0 || step_down < 0)
    return RVN_WALK_ERR_ARG;
  int16_t z = rvn_walkmap_sample(wm, x, y);
  if (z == RVN_WALK_VOID || z == RVN_WALK_BLOCKED)
    return RVN_WALK_ERR_BLOCKED;
  *out = (struct rvn_walker){x, y, z, step_up, step_down};
  return RVN_WALK_OK;
}

enum rvn_walk_err rvn_walker_spawn_z(struct rvn_walker *out,
                                     const struct rvn_walkmap *wm,
                                     int32_t x, int32_t y, int32_t z,
                                     int32_t step_up, int32_t step_down) {
  if (!out || !valid_map(wm) || step_up < 0 || step_down < 0)
    return RVN_WALK_ERR_ARG;
  int16_t ground = rvn_walkmap_sample(wm, x, y);
  if (ground == RVN_WALK_VOID || ground == RVN_WALK_BLOCKED)
    return RVN_WALK_ERR_BLOCKED;
  if ((int64_t)ground - (int64_t)z > (int64_t)step_up ||
      (int64_t)z - (int64_t)ground > (int64_t)step_down)
    return RVN_WALK_ERR_BLOCKED;
  *out = (struct rvn_walker){.x = x, .y = y, .z = ground,
                             .step_up = step_up, .step_down = step_down};
  return RVN_WALK_OK;
}

static int step_height_ok(int64_t from_z, int64_t to_z, const struct rvn_walker *w) {
  return to_z - from_z <= (int64_t)w->step_up && from_z - to_z <= (int64_t)w->step_down;
}

static int sample_walkable(const struct rvn_walkmap *wm, int32_t x, int32_t y,
                           int16_t *out_z) {
  int16_t z = rvn_walkmap_sample(wm, x, y);
  if (z == RVN_WALK_VOID || z == RVN_WALK_BLOCKED)
    return 0;
  *out_z = z;
  return 1;
}

static int can_step(const struct rvn_walker *cur, const struct rvn_walkmap *wm,
                    int32_t x, int32_t y, int16_t *out_z) {
  int16_t z;
  if (!sample_walkable(wm, x, y, &z) || !step_height_ok(cur->z, z, cur))
    return 0;
  *out_z = z;
  return 1;
}

enum rvn_walk_err rvn_walker_step(struct rvn_walker *walker, const struct rvn_walkmap *wm,
                                 int32_t dx, int32_t dy) {
  if (!walker || !wm || walker->step_up < 0 || walker->step_down < 0)
    return RVN_WALK_ERR_ARG;
  if (!dx && !dy)
    return RVN_WALK_OK;
  if (!fits_i32((int64_t)walker->x + dx) || !fits_i32((int64_t)walker->y + dy))
    return RVN_WALK_ERR_LIMIT;

  int64_t adx = dx < 0 ? -(int64_t)dx : dx;
  int64_t ady = dy < 0 ? -(int64_t)dy : dy;
  int64_t dist = adx > ady ? adx : ady;
  int64_t steps = (dist + 7) / 8;
  int64_t prev_tx = walker->x, prev_ty = walker->y;
  struct rvn_walker cur = *walker;
  for (int64_t s = 1; s <= steps; ++s) {
    int64_t tx = walker->x + (int64_t)dx * s / steps;
    int64_t ty = walker->y + (int64_t)dy * s / steps;
    /* Each axis advances monotonically within the checked endpoints. */
    int32_t nx = (int32_t)(cur.x + (tx - prev_tx));
    int32_t ny = (int32_t)(cur.y + (ty - prev_ty));
    int16_t z = cur.z, x_z = cur.z, y_z = cur.z;
    int64_t cx0 = floor_div_i64(cur.x, RVN_WALK_CELL_SIZE);
    int64_t cx1 = floor_div_i64(nx, RVN_WALK_CELL_SIZE);
    int64_t cy0 = floor_div_i64(cur.y, RVN_WALK_CELL_SIZE);
    int64_t cy1 = floor_div_i64(ny, RVN_WALK_CELL_SIZE);
    if (cx0 != cx1 && cy0 != cy1) {
      int64_t rx = nx > cur.x ? cx1 * RVN_WALK_CELL_SIZE - cur.x :
                               cur.x - cx0 * RVN_WALK_CELL_SIZE;
      int64_t ry = ny > cur.y ? cy1 * RVN_WALK_CELL_SIZE - cur.y :
                               cur.y - cy0 * RVN_WALK_CELL_SIZE;
      int64_t sx_abs = nx > cur.x ? (int64_t)nx - cur.x : (int64_t)cur.x - nx;
      int64_t sy_abs = ny > cur.y ? (int64_t)ny - cur.y : (int64_t)cur.y - ny;
      /* Compare the boundary crossing fractions without rounding. */
      int64_t lhs = rx * sy_abs;
      int64_t rhs = ry * sx_abs;
      if (lhs < rhs) {
        int x_ok = can_step(&cur, wm, nx, cur.y, &x_z);
        if (!(x_ok && sample_walkable(wm, nx, ny, &z) && step_height_ok(x_z, z, &cur))) {
          if (x_ok) {
            ny = cur.y;
            z = x_z;
          } else if (can_step(&cur, wm, cur.x, ny, &y_z)) {
            nx = cur.x;
            z = y_z;
          } else {
            break;
          }
        }
      } else if (lhs > rhs) {
        int y_ok = can_step(&cur, wm, cur.x, ny, &y_z);
        if (!(y_ok && sample_walkable(wm, nx, ny, &z) && step_height_ok(y_z, z, &cur))) {
          if (y_ok) {
            nx = cur.x;
            z = y_z;
          } else if (can_step(&cur, wm, nx, cur.y, &x_z)) {
            ny = cur.y;
            z = x_z;
          } else {
            break;
          }
        }
      } else {
        int x_ok = can_step(&cur, wm, nx, cur.y, &x_z);
        int y_ok = can_step(&cur, wm, cur.x, ny, &y_z);
        if (!(x_ok && y_ok && can_step(&cur, wm, nx, ny, &z) &&
              step_height_ok(x_z, z, &cur) && step_height_ok(y_z, z, &cur))) {
          if (x_ok) {
            ny = cur.y;
            z = x_z;
          } else if (y_ok) {
            nx = cur.x;
            z = y_z;
          } else {
            break;
          }
        }
      }
    } else if (!can_step(&cur, wm, nx, ny, &z)) {
      if (nx != cur.x && can_step(&cur, wm, nx, cur.y, &x_z)) {
        ny = cur.y;
        z = x_z;
      } else if (ny != cur.y && can_step(&cur, wm, cur.x, ny, &y_z)) {
        nx = cur.x;
        z = y_z;
      } else {
        break;
      }
    }
    cur.x = nx;
    cur.y = ny;
    cur.z = z;
    prev_tx = tx;
    prev_ty = ty;
  }
  *walker = cur;
  return RVN_WALK_OK;
}
