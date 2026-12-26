/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/world.h"

#include <stdlib.h>
#include <string.h>

#include "core/core.h"
#include "fmt/map.h"
#include "vfs/vfs.h"

struct sector_candidate {
  const char *path;
  int32_t sx, sy;
};

const char *rvn_world_strerror(enum rvn_world_err err) {
  switch (err) {
    case RVN_WORLD_OK: return "ok";
    case RVN_WORLD_ERR_ARG: return "invalid argument";
    case RVN_WORLD_ERR_IO: return "I/O error";
    case RVN_WORLD_ERR_NOT_FOUND: return "not found";
    case RVN_WORLD_ERR_FORMAT: return "invalid or unsupported format";
    case RVN_WORLD_ERR_LIMIT: return "limit exceeded";
    case RVN_WORLD_ERR_OOM: return "out of memory";
    default: return "unknown world error";
  }
}

void rvn_world_init(struct rvn_world *w) {
  if (w)
    *w = (struct rvn_world){0};
}

void rvn_world_free(struct rvn_world *w) {
  if (w) {
    free(w->sectors);
    free(w->entities);
    rvn_world_init(w);
  }
}

static enum rvn_world_err world_vfs_error(enum rvn_vfs_err err) {
  switch (err) {
    case RVN_VFS_OK: return RVN_WORLD_OK;
    case RVN_VFS_ERR_NOT_FOUND: return RVN_WORLD_ERR_NOT_FOUND;
    case RVN_VFS_ERR_FORMAT:
    case RVN_VFS_ERR_UNSUPPORTED:
    case RVN_VFS_ERR_AMBIGUOUS:
    case RVN_VFS_ERR_PATH: return RVN_WORLD_ERR_FORMAT;
    case RVN_VFS_ERR_LIMIT: return RVN_WORLD_ERR_LIMIT;
    case RVN_VFS_ERR_OOM: return RVN_WORLD_ERR_OOM;
    default: return RVN_WORLD_ERR_IO;
  }
}

static enum rvn_world_err world_map_error(enum rvn_map_err err) {
  switch (err) {
    case RVN_MAP_OK: return RVN_WORLD_OK;
    case RVN_MAP_ERR_LIMIT: return RVN_WORLD_ERR_LIMIT;
    case RVN_MAP_ERR_OOM: return RVN_WORLD_ERR_OOM;
    default: return RVN_WORLD_ERR_FORMAT;
  }
}

static int direct_map_child(const char *path) {
  return (path[0] == 'm' || path[0] == 'M') &&
         (path[1] == 'a' || path[1] == 'A') &&
         (path[2] == 'p' || path[2] == 'P') &&
         path[3] == '/' && strchr(path + 4, '/') == NULL;
}

static int compare_candidates(const void *a, const void *b) {
  const struct sector_candidate *left = a;
  const struct sector_candidate *right = b;
  if (left->sx != right->sx)
    return left->sx < right->sx ? -1 : 1;
  if (left->sy != right->sy)
    return left->sy < right->sy ? -1 : 1;
  return strcmp(left->path, right->path);
}

static uint32_t read_u32(const uint8_t *bytes) {
  return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
         ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static enum rvn_world_err append_entities(
    struct rvn_world *w, uint32_t *capacity, uint16_t si,
    const struct rvn_map_sector *map) {
  const struct rvn_world_sector *sector = &w->sectors[si];
  const int64_t lo_x = (int64_t)sector->sx * RVN_WORLD_SECTOR_SIZE - RVN_WORLD_SECTOR_SIZE;
  const int64_t hi_x = ((int64_t)sector->sx + 2) * RVN_WORLD_SECTOR_SIZE;
  const int64_t lo_y = (int64_t)sector->sy * RVN_WORLD_SECTOR_SIZE - RVN_WORLD_SECTOR_SIZE;
  const int64_t hi_y = ((int64_t)sector->sy + 2) * RVN_WORLD_SECTOR_SIZE;

  for (uint32_t ri = 0; ri < map->record_count; ++ri) {
    const struct rvn_map_record *rec = &map->records[ri];
    const uint32_t off = (rec->tag & 0xffffu) == 4u ? 2u : 0u;
    if (rec->is_tombstone || rec->body_len < off + 1u + 16u)
      continue;

    const uint8_t *body = map->blob + rec->body_off;
    const uint8_t nlen = body[off];
    if (rec->body_len < off + 1u + (uint32_t)nlen + 16u)
      continue;

    struct rvn_world_entity entity = {0};
    uint32_t k = 0;
    for (; k < nlen; ++k) {
      uint8_t c = (uint8_t)(body[off + 1u + k] ^ 0x80u);
      if (c == 0)
        break;
      ((unsigned char *)entity.name)[k] = c;
    }
    if (k != nlen)
      continue;

    const uint8_t *fields = body + off + 1u + nlen;
    entity.flags = read_u32(fields);
    entity.x = (int32_t)read_u32(fields + 4);
    entity.y = (int32_t)read_u32(fields + 8);
    entity.z = (int32_t)read_u32(fields + 12);
    const uint32_t tail_off = off + 1u + (uint32_t)nlen + 16u;
    uint32_t cur = tail_off;
    if (sector->version < 6u || (entity.flags & RVN_OF_IMMOBILE) == 0u)
      cur += 12u;
    const uint32_t state_size = sector->version >= 9u ? 2u : 1u;
    if (cur <= rec->body_len && state_size <= rec->body_len - cur) {
      entity.initial_state = body[cur];
      if (state_size == 2u)
        entity.initial_state |= (uint16_t)body[cur + 1u] << 8;
      cur += state_size;
      if (sector->version >= 6u && (entity.flags & 0x00080000u) != 0u)
        cur += state_size;
      if (sector->version < 5u)
        cur += 1u;
      if (sector->version >= 3u && cur + 15u <= rec->body_len) {
        entity.face = body[cur + 10u];
        entity.has_face_state = 1u;
      } else if (sector->version < 3u && cur + 12u <= rec->body_len) {
        entity.face = body[cur];
        entity.has_face_state = 1u;
      }
    }
    if (((rec->tag >> 16) & 0xffu) == 0x09u &&
        (entity.flags & 0x00000100u) != 0u &&
        rec->body_len >= tail_off + 42u) {
      const uint8_t *tail = body + tail_off;
      entity.has_light = 1u;
      entity.light_flags = tail[19];
      entity.light_r = tail[36];
      entity.light_g = tail[37];
      entity.light_b = tail[38];
      entity.light_intensity = tail[39];
      entity.light_mult = (uint16_t)((uint16_t)tail[40] | ((uint16_t)tail[41] << 8));
    }
    if (entity.x < lo_x || entity.x > hi_x ||
        entity.y < lo_y || entity.y > hi_y)
      continue;

    if (w->entity_count == RVN_WORLD_MAX_ENTITIES)
      return RVN_WORLD_ERR_LIMIT;
    if (w->entity_count == *capacity) {
      uint32_t next_capacity = *capacity ? *capacity * 2u : 256u;
      struct rvn_world_entity *entities =
          realloc(w->entities, next_capacity * sizeof *entities);
      if (!entities)
        return RVN_WORLD_ERR_OOM;
      w->entities = entities;
      *capacity = next_capacity;
    }

    entity.tag = rec->tag;
    entity.type_id = ((uint32_t)rec->aux << 16) | (uint32_t)rec->seq;
    entity.sector_index = si;
    entity.class_id = (uint8_t)((rec->tag >> 16) & 0xffu);
    entity.name_len = nlen;
    w->entities[w->entity_count++] = entity;
  }
  return RVN_WORLD_OK;
}

static enum rvn_world_err load_sector(const struct rvn_vfs *vfs,
                                      const struct sector_candidate *candidate,
                                      struct rvn_world *w, uint16_t si,
                                      uint32_t *capacity) {
  uint8_t *buf = NULL;
  size_t len = 0;
  enum rvn_vfs_err verr = rvn_vfs_read(vfs, candidate->path, RVN_MAP_MAX_BYTES,
                                      &buf, &len);
  if (verr != RVN_VFS_OK) {
    free(buf);
    return world_vfs_error(verr);
  }

  struct rvn_map_sector map;
  rvn_map_init(&map);
  enum rvn_map_err merr = rvn_map_parse(buf, len, &map);
  free(buf);

  enum rvn_world_err err = world_map_error(merr);
  if (err == RVN_WORLD_OK) {
    struct rvn_world_sector *sector = &w->sectors[si];
    sector->sx = candidate->sx;
    sector->sy = candidate->sy;
    sector->version = map.version;
    sector->record_count = map.record_count;
    sector->entity_start = w->entity_count;
    sector->is_opaque = map.v1_opaque ? 1u : 0u;
    if (!map.v1_opaque)
      err = append_entities(w, capacity, si, &map);
    sector->entity_count = w->entity_count - sector->entity_start;
  }
  rvn_map_free(&map);
  return err;
}

static void extend_bounds(int32_t value, int32_t *min, int32_t *max) {
  if (value < *min)
    *min = value;
  if (value > *max)
    *max = value;
}

static void compute_bounds(struct rvn_world *w) {
  w->min_sx = w->max_sx = w->sectors[0].sx;
  w->min_sy = w->max_sy = w->sectors[0].sy;
  for (uint32_t i = 1; i < w->sector_count; ++i) {
    extend_bounds(w->sectors[i].sx, &w->min_sx, &w->max_sx);
    extend_bounds(w->sectors[i].sy, &w->min_sy, &w->max_sy);
  }

  if (w->entity_count == 0)
    return;

  w->min_x = w->max_x = w->entities[0].x;
  w->min_y = w->max_y = w->entities[0].y;
  w->min_z = w->max_z = w->entities[0].z;
  for (uint32_t i = 1; i < w->entity_count; ++i) {
    extend_bounds(w->entities[i].x, &w->min_x, &w->max_x);
    extend_bounds(w->entities[i].y, &w->min_y, &w->max_y);
    extend_bounds(w->entities[i].z, &w->min_z, &w->max_z);
  }
}

enum rvn_world_err rvn_world_load_vfs(const struct rvn_vfs *vfs, int32_t level,
                                     struct rvn_world *out) {
  if (!vfs || !out || level < 0)
    return RVN_WORLD_ERR_ARG;

  struct rvn_world tmp;
  rvn_world_init(&tmp);
  tmp.level = level;

  struct rvn_vfs_entry_info *entries = NULL;
  size_t entry_count = 0;
  struct sector_candidate *cands = NULL;
  size_t cand_count = 0;
  uint32_t capacity = 0;
  enum rvn_world_err err =
      world_vfs_error(rvn_vfs_list(vfs, "Map", &entries, &entry_count));
  if (err != RVN_WORLD_OK)
    goto done;

  for (size_t i = 0; i < entry_count; ++i) {
    const char *path = entries[i].path;
    int32_t lv, sx, sy;
    if (!direct_map_child(path) ||
        rvn_map_parse_coord(path, &lv, &sx, &sy) != RVN_MAP_OK || lv != level)
      continue;

    if (cand_count == RVN_WORLD_MAX_SECTORS) {
      err = RVN_WORLD_ERR_LIMIT;
      goto done;
    }
    if (!cands) {
      size_t slots = entry_count < RVN_WORLD_MAX_SECTORS
                         ? entry_count : RVN_WORLD_MAX_SECTORS;
      cands = malloc(slots * sizeof *cands);
      if (!cands) {
        err = RVN_WORLD_ERR_OOM;
        goto done;
      }
    }
    cands[cand_count++] = (struct sector_candidate){path, sx, sy};
  }

  if (cand_count == 0) {
    err = RVN_WORLD_ERR_NOT_FOUND;
    goto done;
  }

  qsort(cands, cand_count, sizeof *cands, compare_candidates);
  for (size_t i = 1; i < cand_count; ++i) {
    if (cands[i - 1].sx == cands[i].sx && cands[i - 1].sy == cands[i].sy) {
      err = RVN_WORLD_ERR_FORMAT;
      goto done;
    }
  }

  tmp.sectors = calloc(cand_count, sizeof *tmp.sectors);
  if (!tmp.sectors) {
    err = RVN_WORLD_ERR_OOM;
    goto done;
  }
  tmp.sector_count = (uint32_t)cand_count;
  for (uint32_t si = 0; si < tmp.sector_count; ++si) {
    err = load_sector(vfs, &cands[si], &tmp, (uint16_t)si, &capacity);
    if (err != RVN_WORLD_OK)
      goto done;
  }
  compute_bounds(&tmp);

done:
  free(entries);
  free(cands);
  if (err == RVN_WORLD_OK) {
    rvn_world_free(out);
    *out = tmp;
  } else {
    rvn_world_free(&tmp);
  }
  return err;
}

enum rvn_world_err rvn_world_load_dir(const char *data_dir, int32_t level,
                                     struct rvn_world *out) {
  if (!data_dir || !data_dir[0] || !out || level < 0)
    return RVN_WORLD_ERR_ARG;

  struct rvn_vfs *vfs = malloc(sizeof *vfs);
  if (!vfs)
    return RVN_WORLD_ERR_OOM;
  rvn_vfs_init(vfs);

  enum rvn_vfs_err verr = rvn_vfs_mount_zip_under(vfs, data_dir, "Modules/Ahkuilon.rvm");
  if (verr == RVN_VFS_ERR_NOT_FOUND)
    verr = rvn_vfs_mount_dir_under(vfs, data_dir, "Modules/Demo");
  if (verr == RVN_VFS_ERR_NOT_FOUND)
    verr = rvn_vfs_mount_dir(vfs, data_dir);

  enum rvn_world_err err = verr == RVN_VFS_OK
                              ? rvn_world_load_vfs(vfs, level, out)
                              : world_vfs_error(verr);
  rvn_vfs_destroy(vfs);
  free(vfs);
  return err;
}

static uint64_t world_hash_impl(const struct rvn_world *w, int include_type_id) {
  if (!w || (w->sector_count && !w->sectors) ||
      (w->entity_count && !w->entities) ||
      w->sector_count > RVN_WORLD_MAX_SECTORS ||
      w->entity_count > RVN_WORLD_MAX_ENTITIES)
    return 0;

  struct rvn_hash hash;
  rvn_hash_init(&hash);
  if (include_type_id)
    rvn_hash_u32(&hash, 0x54595045u);
  rvn_hash_u32(&hash, (uint32_t)w->level);
  rvn_hash_u32(&hash, (uint32_t)w->min_sx);
  rvn_hash_u32(&hash, (uint32_t)w->max_sx);
  rvn_hash_u32(&hash, (uint32_t)w->min_sy);
  rvn_hash_u32(&hash, (uint32_t)w->max_sy);
  rvn_hash_u32(&hash, (uint32_t)w->min_x);
  rvn_hash_u32(&hash, (uint32_t)w->max_x);
  rvn_hash_u32(&hash, (uint32_t)w->min_y);
  rvn_hash_u32(&hash, (uint32_t)w->max_y);
  rvn_hash_u32(&hash, (uint32_t)w->min_z);
  rvn_hash_u32(&hash, (uint32_t)w->max_z);
  rvn_hash_u32(&hash, w->sector_count);
  rvn_hash_u32(&hash, w->entity_count);
  for (uint32_t i = 0; i < w->sector_count; ++i) {
    const struct rvn_world_sector *sector = &w->sectors[i];
    rvn_hash_u32(&hash, (uint32_t)sector->sx);
    rvn_hash_u32(&hash, (uint32_t)sector->sy);
    rvn_hash_u32(&hash, sector->version);
    rvn_hash_u32(&hash, sector->record_count);
    rvn_hash_u32(&hash, sector->entity_start);
    rvn_hash_u32(&hash, sector->entity_count);
    rvn_hash_bytes(&hash, &sector->is_opaque, 1);
  }
  for (uint32_t i = 0; i < w->entity_count; ++i) {
    const struct rvn_world_entity *entity = &w->entities[i];
    const size_t name_len = entity->name_len;
    if (entity->sector_index >= w->sector_count || name_len > sizeof entity->name)
      return 0;
    rvn_hash_u32(&hash, (uint32_t)entity->x);
    rvn_hash_u32(&hash, (uint32_t)entity->y);
    rvn_hash_u32(&hash, (uint32_t)entity->z);
    rvn_hash_u32(&hash, entity->flags);
    rvn_hash_u32(&hash, entity->tag);
    if (include_type_id)
      rvn_hash_u32(&hash, entity->type_id);
    rvn_hash_u16(&hash, entity->sector_index);
    rvn_hash_bytes(&hash, &entity->class_id, 1);
    rvn_hash_bytes(&hash, &entity->name_len, 1);
    rvn_hash_bytes(&hash, entity->name, name_len);
  }
  return rvn_hash_digest(&hash);
}

uint64_t rvn_world_hash(const struct rvn_world *w) {
  return world_hash_impl(w, 0);
}

uint64_t rvn_world_full_hash(const struct rvn_world *w) {
  return world_hash_impl(w, 1);
}
