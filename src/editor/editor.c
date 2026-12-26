/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include "editor/editor.h"
#include "core/core.h"
#include "fmt/def.h"
#include "sim/catalog.h"
#include "sim/sim.h"
#include "sim/world.h"
#include "vfs/vfs.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *rvn_editor_component(void) { return "editor"; }

const char *rvn_editor_strerror(enum rvn_editor_err err)
{
  switch (err) {
    case RVN_EDITOR_OK: return "ok";
    case RVN_EDITOR_ERR_ARG: return "invalid argument";
    case RVN_EDITOR_ERR_IO: return "I/O error";
    case RVN_EDITOR_ERR_FORMAT: return "invalid or unsupported format";
    case RVN_EDITOR_ERR_NOT_FOUND: return "not found";
    case RVN_EDITOR_ERR_READONLY: return "read-only";
    case RVN_EDITOR_ERR_LIMIT: return "limit exceeded";
    case RVN_EDITOR_ERR_OOM: return "out of memory";
    case RVN_EDITOR_ERR_EMPTY_STACK: return "empty history stack";
    default: return "unknown editor error";
  }
}

void rvn_editor_doc_init(struct rvn_editor_doc *doc)
{
  if (doc) {
    memset(doc, 0, sizeof(*doc));
    doc->next_local_id = 1;
  }
}

static void clear_history(struct rvn_editor_tx *stack, uint32_t *count)
{
  while (*count)
    free(stack[--*count].saved_body);
}

void rvn_editor_doc_free(struct rvn_editor_doc *doc)
{
  if (!doc)
    return;
  clear_history(doc->undo, &doc->undo_count);
  clear_history(doc->redo, &doc->redo_count);
  for (uint32_t i = 0; i < doc->sector_count; ++i) {
    rvn_map_free(&doc->sectors[i].map);
    free(doc->sectors[i].local_ids);
  }
  free(doc->sectors);
  free(doc->module);
  free(doc->areas);
  free(doc->exits);
  free(doc->locations);
  for (uint32_t i = 0; i < doc->script_count; ++i)
    free(doc->scripts[i].text);
  free(doc->scripts);
  rvn_editor_doc_init(doc);
}

static uint8_t empty_stub(const struct rvn_map_sector *map)
{
  return map->header_size == 12 ? RVN_MAP_STUB_12B_V13 : RVN_MAP_STUB_16B;
}

static enum rvn_editor_err reserve_sector(struct rvn_editor_doc *doc,
                                         const struct rvn_editor_sector *sec)
{
  for (uint32_t i = 0; i < doc->sector_count; ++i) {
    const struct rvn_editor_sector *other = &doc->sectors[i];
    if (other->level == sec->level && other->sx == sec->sx && other->sy == sec->sy)
      return RVN_EDITOR_ERR_ARG;
  }
  if (doc->sector_count >= RVN_EDITOR_MAX_SECTORS)
    return RVN_EDITOR_ERR_LIMIT;
  if (doc->sector_count == doc->sector_cap) {
    uint32_t cap = doc->sector_cap ? 2 * doc->sector_cap : 8;
    struct rvn_editor_sector *sectors = realloc(doc->sectors, cap * sizeof(*sectors));
    if (!sectors)
      return RVN_EDITOR_ERR_OOM;
    doc->sectors = sectors;
    doc->sector_cap = cap;
  }
  return RVN_EDITOR_OK;
}

static void append_sector(struct rvn_editor_doc *doc, struct rvn_editor_sector sec,
                          uint32_t *out)
{
  if (out)
    *out = doc->sector_count;
  doc->sectors[doc->sector_count++] = sec;
}

static enum rvn_editor_err vfs_editor_err(enum rvn_vfs_err err)
{
  switch (err) {
    case RVN_VFS_OK: return RVN_EDITOR_OK;
    case RVN_VFS_ERR_ARG: return RVN_EDITOR_ERR_ARG;
    case RVN_VFS_ERR_IO: return RVN_EDITOR_ERR_IO;
    case RVN_VFS_ERR_NOT_FOUND: return RVN_EDITOR_ERR_NOT_FOUND;
    case RVN_VFS_ERR_LIMIT: return RVN_EDITOR_ERR_LIMIT;
    case RVN_VFS_ERR_OOM: return RVN_EDITOR_ERR_OOM;
    default: return RVN_EDITOR_ERR_FORMAT;
  }
}

enum rvn_editor_err rvn_editor_doc_new_sector(struct rvn_editor_doc *doc,
                                             int32_t level, int32_t sx,
                                             int32_t sy, uint32_t version,
                                             uint32_t *out_sector_idx)
{
  if (!doc || level < 0 || sx < 0 || sy < 0 || version < 12u || version > 15u)
    return RVN_EDITOR_ERR_ARG;
  struct rvn_editor_sector sec = {.level = level, .sx = sx, .sy = sy, .dirty = 1};
  enum rvn_editor_err err = reserve_sector(doc, &sec);
  if (err != RVN_EDITOR_OK)
    return err;
  sec.map.version = version;
  sec.map.header_size = version < 14u ? 12 : 16;
  sec.map.stub_kind = empty_stub(&sec.map);
  append_sector(doc, sec, out_sector_idx);
  return RVN_EDITOR_OK;
}

enum rvn_editor_err rvn_editor_doc_load_sector_vfs(
    struct rvn_editor_doc *doc, const struct rvn_vfs *vfs, const char *path,
    uint32_t *out_sector_idx)
{
  if (!doc || !vfs || !path)
    return RVN_EDITOR_ERR_ARG;
  struct rvn_editor_sector sec = {0};
  if (rvn_map_parse_coord(path, &sec.level, &sec.sx, &sec.sy) != RVN_MAP_OK)
    return RVN_EDITOR_ERR_FORMAT;
  enum rvn_editor_err err = reserve_sector(doc, &sec);
  if (err != RVN_EDITOR_OK)
    return err;

  uint8_t *buf;
  size_t len;
  err = vfs_editor_err(rvn_vfs_read(vfs, path, RVN_MAP_MAX_BYTES, &buf, &len));
  if (err != RVN_EDITOR_OK)
    return err;
  enum rvn_map_err parsed = rvn_map_parse(buf, len, &sec.map);
  free(buf);
  if (parsed != RVN_MAP_OK) {
    if (parsed == RVN_MAP_ERR_LIMIT)
      return RVN_EDITOR_ERR_LIMIT;
    return parsed == RVN_MAP_ERR_OOM ? RVN_EDITOR_ERR_OOM : RVN_EDITOR_ERR_FORMAT;
  }
  sec.read_only = sec.map.version == 1u || sec.map.v1_opaque;
  sec.local_id_cap = sec.map.record_count;
  if (sec.local_id_cap) {
    if (sec.local_id_cap > UINT32_MAX - doc->next_local_id) {
      rvn_map_free(&sec.map);
      return RVN_EDITOR_ERR_LIMIT;
    }
    sec.local_ids = malloc(sec.local_id_cap * sizeof(*sec.local_ids));
    if (!sec.local_ids) {
      rvn_map_free(&sec.map);
      return RVN_EDITOR_ERR_OOM;
    }
    for (uint32_t i = 0; i < sec.map.record_count; ++i)
      sec.local_ids[i] = doc->next_local_id++;
  }
  append_sector(doc, sec, out_sector_idx);
  return RVN_EDITOR_OK;
}

static int has_record(const struct rvn_editor_doc *doc, uint32_t s, uint32_t r)
{
  return doc && s < doc->sector_count && r < doc->sectors[s].map.record_count;
}

enum rvn_editor_err rvn_editor_select(struct rvn_editor_doc *doc,
                                     uint32_t sector_idx, uint32_t record_idx)
{
  if (!has_record(doc, sector_idx, record_idx))
    return RVN_EDITOR_ERR_ARG;
  doc->sel_sector = sector_idx;
  doc->sel_record = record_idx;
  doc->has_selection = 1;
  return RVN_EDITOR_OK;
}

static uint32_t editor_read_le32(const uint8_t *p)
{
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
         (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void editor_write_le32(uint8_t *p, uint32_t value)
{
  for (unsigned i = 0; i < 4; ++i)
    p[i] = (uint8_t)(value >> (8u * i));
}

static uint32_t entity_name_offset(const struct rvn_map_record *rec)
{
  return (rec->tag & 0xffffu) == 4u ? 2u : 0u;
}

static int record_owned_by_trailer(const struct rvn_map_sector *map, uint32_t record_idx)
{
  uint64_t pending = 0;
  for (uint32_t i = 0; i < record_idx; ++i) {
    if (map->records[i].has_trailer)
      pending += map->records[i].trailer;
    else if (pending > 0)
      --pending;
  }
  return pending > 0;
}

static void decode_entity(const struct rvn_editor_sector *sec,
                          const struct rvn_map_record *rec,
                          struct rvn_editor_entity *out)
{
  out->is_tombstone = rec->is_tombstone;
  out->has_trailer = rec->has_trailer;
  if (rec->is_tombstone || sec->read_only)
    return;
  uint32_t off = entity_name_offset(rec);
  if (rec->body_len < off + 1u + 16u)
    return;
  const uint8_t *body = sec->map.blob + rec->body_off;
  uint32_t nlen = body[off];
  if (rec->body_len < off + 1u + nlen + 16u)
    return;
  for (uint32_t i = 0; i < nlen; ++i) {
    uint8_t c = body[off + 1u + i] ^ 0x80u;
    if (!c)
      return;
    out->name[i] = (char)c;
  }
  const uint8_t *fields = body + off + 1u + nlen;
  out->flags = editor_read_le32(fields);
  out->x = (int32_t)editor_read_le32(fields + 4);
  out->y = (int32_t)editor_read_le32(fields + 8);
  out->z = (int32_t)editor_read_le32(fields + 12);
  out->tag = rec->tag;
  out->class_id = (uint8_t)((rec->tag >> 16) & 0xffu);
  out->type_id = (uint32_t)rec->aux << 16 | (uint32_t)rec->seq;
  out->local_id = sec->local_ids[out->record_idx];
  out->editable = 1;
}

enum rvn_editor_err rvn_editor_get_entity(const struct rvn_editor_doc *doc,
                                         uint32_t sector_idx, uint32_t record_idx,
                                         struct rvn_editor_entity *out)
{
  if (!out || !has_record(doc, sector_idx, record_idx))
    return RVN_EDITOR_ERR_ARG;
  const struct rvn_editor_sector *sec = &doc->sectors[sector_idx];
  *out = (struct rvn_editor_entity){.sector_idx = sector_idx, .record_idx = record_idx};
  decode_entity(sec, &sec->map.records[record_idx], out);
  return RVN_EDITOR_OK;
}

static int entity_in_bounds(const struct rvn_editor_sector *sec, int32_t x, int32_t y)
{
  const int64_t size = RVN_WORLD_SECTOR_SIZE;
  return x >= ((int64_t)sec->sx - 1) * size && x <= ((int64_t)sec->sx + 2) * size &&
         y >= ((int64_t)sec->sy - 1) * size && y <= ((int64_t)sec->sy + 2) * size;
}

static uint32_t encode_entity_name(uint8_t *body, const char *name)
{
  if (!name || !name[0])
    return 0;
  size_t len = strlen(name);
  if (len > UINT8_MAX)
    return 0;
  for (size_t i = 0; i < len; ++i) {
    if ((uint8_t)name[i] == 0x80u)
      return 0;
    body[i + 1u] = (uint8_t)name[i] ^ 0x80u;
  }
  body[0] = (uint8_t)len;
  return (uint32_t)len + 1u;
}

static enum rvn_editor_err insert_record(struct rvn_editor_doc *doc,
                                        const struct rvn_editor_tx *tx)
{
  struct rvn_editor_sector *sec = &doc->sectors[tx->sector_idx];
  struct rvn_map_sector *map = &sec->map;
  uint32_t idx = tx->record_idx, count = map->record_count;
  size_t off = tx->saved_rec.body_off, len = tx->saved_body_len;
  struct rvn_map_record *records = realloc(map->records, (count + 1u) * sizeof(*records));
  if (!records)
    return RVN_EDITOR_ERR_OOM;
  map->records = records;
  if (count == sec->local_id_cap) {
    uint32_t *ids = realloc(sec->local_ids, (count + 1u) * sizeof(*ids));
    if (!ids)
      return RVN_EDITOR_ERR_OOM;
    sec->local_ids = ids;
    sec->local_id_cap = count + 1u;
  }
  if (len) {
    uint8_t *blob = realloc(map->blob, map->blob_len + len);
    if (!blob)
      return RVN_EDITOR_ERR_OOM;
    map->blob = blob;
    memmove(blob + off + len, blob + off, map->blob_len - off);
    memcpy(blob + off, tx->saved_body, len);
  }
  memmove(records + idx + 1u, records + idx, (count - idx) * sizeof(*records));
  memmove(sec->local_ids + idx + 1u, sec->local_ids + idx,
          (count - idx) * sizeof(*sec->local_ids));
  records[idx] = tx->saved_rec;
  sec->local_ids[idx] = tx->local_id;
  for (uint32_t i = idx + 1u; i <= count; ++i)
    records[i].body_off += tx->saved_body_len;
  map->blob_len += len;
  ++map->record_count;
  ++map->header_count;
  map->stub_kind = RVN_MAP_STUB_NONE;
  if (doc->has_selection && doc->sel_sector == tx->sector_idx && doc->sel_record >= idx)
    ++doc->sel_record;
  return RVN_EDITOR_OK;
}

static void remove_record(struct rvn_editor_doc *doc, const struct rvn_editor_tx *tx)
{
  struct rvn_editor_sector *sec = &doc->sectors[tx->sector_idx];
  struct rvn_map_sector *map = &sec->map;
  uint32_t idx = tx->record_idx, tail = map->record_count - idx - 1u;
  uint32_t off = map->records[idx].body_off, len = map->records[idx].body_len;
  if (len)
    memmove(map->blob + off, map->blob + off + len, map->blob_len - off - len);
  memmove(map->records + idx, map->records + idx + 1u, tail * sizeof(*map->records));
  memmove(sec->local_ids + idx, sec->local_ids + idx + 1u, tail * sizeof(*sec->local_ids));
  map->blob_len -= len;
  --map->record_count;
  --map->header_count;
  for (uint32_t i = idx; i < map->record_count; ++i)
    map->records[i].body_off -= len;
  map->stub_kind = map->record_count ? RVN_MAP_STUB_NONE : empty_stub(map);
  if (doc->has_selection && doc->sel_sector == tx->sector_idx) {
    if (doc->sel_record == idx)
      doc->has_selection = 0;
    else if (doc->sel_record > idx)
      --doc->sel_record;
  }
}

static void write_entity_fields(uint8_t *fields, int32_t x, int32_t y, int32_t z)
{
  editor_write_le32(fields, (uint32_t)x);
  editor_write_le32(fields + 4, (uint32_t)y);
  editor_write_le32(fields + 8, (uint32_t)z);
}

static enum rvn_editor_err apply_tx(struct rvn_editor_doc *doc,
                                   const struct rvn_editor_tx *tx, int forward)
{
  struct rvn_editor_sector *sec = &doc->sectors[tx->sector_idx];
  if (tx->kind == RVN_ED_OP_PLACE || tx->kind == RVN_ED_OP_DELETE) {
    if ((tx->kind == RVN_ED_OP_PLACE) == forward) {
      enum rvn_editor_err err = insert_record(doc, tx);
      if (err != RVN_EDITOR_OK)
        return err;
    } else {
      remove_record(doc, tx);
    }
  } else {
    const struct rvn_map_record *rec = &sec->map.records[tx->record_idx];
    uint8_t *name = sec->map.blob + rec->body_off + entity_name_offset(rec);
    uint8_t *fields = name + 1u + name[0];
    if (tx->kind == RVN_ED_OP_FLAGS)
      editor_write_le32(fields, forward ? tx->new_flags : tx->old_flags);
    else
      write_entity_fields(fields + 4, forward ? tx->new_x : tx->old_x,
                          forward ? tx->new_y : tx->old_y, forward ? tx->new_z : tx->old_z);
  }
  if (!forward)
    sec->map.stub_kind = tx->kind == RVN_ED_OP_DELETE ? RVN_MAP_STUB_NONE :
                         tx->prev_stub_kind & 0x7fu;
  sec->dirty = forward ? 1u : (tx->prev_stub_kind >> 7) & 1u;
  return RVN_EDITOR_OK;
}

static enum rvn_editor_err commit_tx(struct rvn_editor_doc *doc, struct rvn_editor_tx tx)
{
  const struct rvn_editor_sector *sec = &doc->sectors[tx.sector_idx];
  tx.prev_stub_kind = (sec->map.stub_kind & 0x7fu) | (sec->dirty ? 0x80u : 0u);
  enum rvn_editor_err err = apply_tx(doc, &tx, 1);
  if (err != RVN_EDITOR_OK) {
    free(tx.saved_body);
    return err;
  }
  clear_history(doc->redo, &doc->redo_count);
  if (doc->undo_count == RVN_EDITOR_MAX_HISTORY) {
    free(doc->undo[0].saved_body);
    --doc->undo_count;
    memmove(doc->undo, doc->undo + 1, doc->undo_count * sizeof(*doc->undo));
  }
  doc->undo[doc->undo_count++] = tx;
  return RVN_EDITOR_OK;
}

enum rvn_editor_err rvn_editor_place_entity(
    struct rvn_editor_doc *doc, uint32_t sector_idx, uint8_t class_id,
    uint32_t type_id, const char *name, uint32_t flags, int32_t x, int32_t y,
    int32_t z, uint32_t *out_record_idx)
{
  if (!doc || sector_idx >= doc->sector_count)
    return RVN_EDITOR_ERR_ARG;
  const struct rvn_editor_sector *sec = &doc->sectors[sector_idx];
  if (sec->read_only)
    return RVN_EDITOR_ERR_READONLY;
  uint8_t body[1u + UINT8_MAX + 16u] = {0};
  uint32_t fields = encode_entity_name(body, name);
  if (!fields || !entity_in_bounds(sec, x, y))
    return RVN_EDITOR_ERR_ARG;
  uint32_t len = fields + 16u;
  const struct rvn_map_sector *map = &sec->map;
  if (map->record_count >= RVN_MAP_MAX_RECORDS || map->header_count >= RVN_MAP_MAX_RECORDS ||
      map->blob_len > RVN_MAP_MAX_BYTES - len || doc->next_local_id == UINT32_MAX)
    return RVN_EDITOR_ERR_LIMIT;
  editor_write_le32(body + fields, flags);
  write_entity_fields(body + fields + 4u, x, y, z);
  struct rvn_editor_tx tx = {
    .kind = RVN_ED_OP_PLACE, .sector_idx = sector_idx, .record_idx = map->record_count,
    .local_id = doc->next_local_id, .saved_body_len = len,
    .saved_rec = {.tag = (uint32_t)class_id << 16, .seq = (uint16_t)(type_id & 0xffffu),
                  .aux = (uint16_t)(type_id >> 16), .raw_a = (uint16_t)len,
                  .body_off = (uint32_t)map->blob_len, .body_len = len}
  };
  tx.saved_body = malloc(len);
  if (!tx.saved_body)
    return RVN_EDITOR_ERR_OOM;
  memcpy(tx.saved_body, body, len);
  enum rvn_editor_err err = commit_tx(doc, tx);
  if (err == RVN_EDITOR_OK) {
    ++doc->next_local_id;
    if (out_record_idx)
      *out_record_idx = tx.record_idx;
  }
  return err;
}

enum rvn_editor_err rvn_editor_duplicate_entity(
    struct rvn_editor_doc *doc, uint32_t sector_idx, uint32_t record_idx,
    int32_t dx, int32_t dy, int32_t dz, uint32_t *out_record_idx)
{
  struct rvn_editor_entity ent;
  if (!doc || sector_idx >= doc->sector_count)
    return RVN_EDITOR_ERR_ARG;
  if (doc->sectors[sector_idx].read_only)
    return RVN_EDITOR_ERR_READONLY;
  enum rvn_editor_err err = rvn_editor_get_entity(doc, sector_idx, record_idx, &ent);
  if (err != RVN_EDITOR_OK)
    return err;
  if (!ent.editable)
    return RVN_EDITOR_ERR_READONLY;
  const struct rvn_editor_sector *sec = &doc->sectors[sector_idx];
  const struct rvn_map_record *rec = &sec->map.records[record_idx];
  if (rec->is_tombstone || rec->has_trailer ||
      record_owned_by_trailer(&sec->map, record_idx))
    return RVN_EDITOR_ERR_READONLY;
  int64_t x = (int64_t)ent.x + dx;
  int64_t y = (int64_t)ent.y + dy;
  int64_t z = (int64_t)ent.z + dz;
  if (x < INT32_MIN || x > INT32_MAX || y < INT32_MIN || y > INT32_MAX ||
      z < INT32_MIN || z > INT32_MAX)
    return RVN_EDITOR_ERR_ARG;
  if (!entity_in_bounds(sec, (int32_t)x, (int32_t)y))
    return RVN_EDITOR_ERR_ARG;
  if (sec->map.record_count >= RVN_MAP_MAX_RECORDS ||
      sec->map.header_count >= RVN_MAP_MAX_RECORDS ||
      rec->body_len > RVN_MAP_MAX_BYTES ||
      sec->map.blob_len > RVN_MAP_MAX_BYTES - rec->body_len ||
      doc->next_local_id == UINT32_MAX)
    return RVN_EDITOR_ERR_LIMIT;
  struct rvn_editor_tx tx = {
    .kind = RVN_ED_OP_PLACE, .sector_idx = sector_idx,
    .record_idx = sec->map.record_count, .local_id = doc->next_local_id,
    .saved_body_len = rec->body_len,
    .saved_rec = {.tag = rec->tag, .seq = rec->seq, .aux = rec->aux,
                  .raw_a = rec->raw_a, .raw_b = 0, .trailer = 0,
                  .body_off = (uint32_t)sec->map.blob_len, .body_len = rec->body_len}
  };
  tx.saved_body = malloc(rec->body_len);
  if (!tx.saved_body)
    return RVN_EDITOR_ERR_OOM;
  memcpy(tx.saved_body, sec->map.blob + rec->body_off, rec->body_len);
  uint32_t off = entity_name_offset(rec);
  write_entity_fields(tx.saved_body + off + 1u + tx.saved_body[off] + 4u,
                      (int32_t)x, (int32_t)y, (int32_t)z);
  err = commit_tx(doc, tx);
  if (err == RVN_EDITOR_OK) {
    ++doc->next_local_id;
    if (out_record_idx) *out_record_idx = tx.record_idx;
  }
  return err;
}

enum rvn_editor_err rvn_editor_move_entity(struct rvn_editor_doc *doc, uint32_t sector_idx,
                                           uint32_t record_idx, int32_t new_x,
                                           int32_t new_y, int32_t new_z)
{
  if (!doc || sector_idx >= doc->sector_count)
    return RVN_EDITOR_ERR_ARG;
  if (doc->sectors[sector_idx].read_only)
    return RVN_EDITOR_ERR_READONLY;
  struct rvn_editor_entity ent;
  enum rvn_editor_err err = rvn_editor_get_entity(doc, sector_idx, record_idx, &ent);
  if (err != RVN_EDITOR_OK)
    return err;
  if (!ent.editable)
    return RVN_EDITOR_ERR_READONLY;
  if (!entity_in_bounds(&doc->sectors[sector_idx], new_x, new_y))
    return RVN_EDITOR_ERR_ARG;
  return commit_tx(doc, (struct rvn_editor_tx){
    .kind = RVN_ED_OP_MOVE, .sector_idx = sector_idx, .record_idx = record_idx,
    .old_x = ent.x, .old_y = ent.y, .old_z = ent.z,
    .new_x = new_x, .new_y = new_y, .new_z = new_z
  });
}

enum rvn_editor_err rvn_editor_set_flags(struct rvn_editor_doc *doc, uint32_t sector_idx,
                                         uint32_t record_idx, uint32_t new_flags)
{
  if (!doc || sector_idx >= doc->sector_count)
    return RVN_EDITOR_ERR_ARG;
  if (doc->sectors[sector_idx].read_only)
    return RVN_EDITOR_ERR_READONLY;
  struct rvn_editor_entity ent;
  enum rvn_editor_err err = rvn_editor_get_entity(doc, sector_idx, record_idx, &ent);
  if (err != RVN_EDITOR_OK)
    return err;
  if (!ent.editable)
    return RVN_EDITOR_ERR_READONLY;
  return commit_tx(doc, (struct rvn_editor_tx){
    .kind = RVN_ED_OP_FLAGS, .sector_idx = sector_idx, .record_idx = record_idx,
    .old_flags = ent.flags, .new_flags = new_flags
  });
}

enum rvn_editor_err rvn_editor_delete_entity(struct rvn_editor_doc *doc, uint32_t sector_idx,
                                             uint32_t record_idx)
{
  struct rvn_editor_entity ent;
  if (!doc || sector_idx >= doc->sector_count)
    return RVN_EDITOR_ERR_ARG;
  if (doc->sectors[sector_idx].read_only)
    return RVN_EDITOR_ERR_READONLY;
  enum rvn_editor_err err = rvn_editor_get_entity(doc, sector_idx, record_idx, &ent);
  if (err != RVN_EDITOR_OK)
    return err;
  if (!ent.editable)
    return RVN_EDITOR_ERR_READONLY;
  const struct rvn_editor_sector *sec = &doc->sectors[sector_idx];
  const struct rvn_map_record *rec = &sec->map.records[record_idx];
  if (rec->is_tombstone || rec->has_trailer ||
      record_owned_by_trailer(&sec->map, record_idx) || sec->map.header_count == 0u ||
      (sec->map.header_count == 1u && sec->map.record_count > 1u))
    return RVN_EDITOR_ERR_READONLY;
  struct rvn_editor_tx tx = {
    .kind = RVN_ED_OP_DELETE, .sector_idx = sector_idx, .record_idx = record_idx,
    .local_id = sec->local_ids[record_idx], .saved_rec = *rec, .saved_body_len = rec->body_len
  };
  if (rec->body_len) {
    tx.saved_body = malloc(rec->body_len);
    if (!tx.saved_body)
      return RVN_EDITOR_ERR_OOM;
    memcpy(tx.saved_body, sec->map.blob + rec->body_off, rec->body_len);
  }
  return commit_tx(doc, tx);
}

static enum rvn_editor_err replay_tx(struct rvn_editor_doc *doc, int forward)
{
  if (!doc)
    return RVN_EDITOR_ERR_ARG;
  uint32_t *from_count = forward ? &doc->redo_count : &doc->undo_count;
  uint32_t *to_count = forward ? &doc->undo_count : &doc->redo_count;
  struct rvn_editor_tx *from = forward ? doc->redo : doc->undo;
  struct rvn_editor_tx *to = forward ? doc->undo : doc->redo;
  if (!*from_count)
    return RVN_EDITOR_ERR_EMPTY_STACK;
  struct rvn_editor_tx *tx = &from[*from_count - 1u];
  enum rvn_editor_err err = apply_tx(doc, tx, forward);
  if (err == RVN_EDITOR_OK) {
    to[(*to_count)++] = *tx;
    --*from_count;
  }
  return err;
}

enum rvn_editor_err rvn_editor_undo(struct rvn_editor_doc *doc)
{
  return replay_tx(doc, 0);
}

enum rvn_editor_err rvn_editor_redo(struct rvn_editor_doc *doc)
{
  return replay_tx(doc, 1);
}

static unsigned char fold_ascii(unsigned char c)
{
  return c >= 'A' && c <= 'Z' ? (unsigned char)(c + 'a' - 'A') : c;
}

static int prefix_equal(const char *text, const char *prefix)
{
  for (; *prefix; ++prefix, ++text)
    if (fold_ascii((unsigned char)*text) != fold_ascii((unsigned char)*prefix))
      return 0;
  return 1;
}

static int name_equal(const char *a, const char *b)
{
  while (*a && fold_ascii((unsigned char)*a) == fold_ascii((unsigned char)*b)) {
    ++a;
    ++b;
  }
  return *a == *b;
}

static int has_suffix(const char *name, const char *suffix)
{
  size_t len = strlen(name), suffix_len = strlen(suffix);
  return len >= suffix_len && name_equal(name + len - suffix_len, suffix);
}

static int valid_quoted(const char *s, size_t cap, int allow_empty, int description)
{
  const char *end = memchr(s, '\0', cap);
  if (!end || (!allow_empty && s == end))
    return 0;
  for (; s != end; ++s) {
    unsigned char c = (unsigned char)*s;
    if (description && (c == '\n' || c == '\r' || c == '\t'))
      continue;
    if (c < 0x20 || c == 0x7f || (!description && (c == '"' || c == '\\')))
      return 0;
  }
  return 1;
}

struct editor_flag {
  uint32_t bit;
  const char *keyword;
};

static const struct editor_flag module_flags[] = {
  {RVN_MP_MOD_SINGLEPLAYER, "GAMEMOD_SINGLEPLAYER"},
  {RVN_MP_MOD_MULTIPLAYER, "GAMEMOD_MULTIPLAYER"},
  {RVN_MP_MOD_DEATHMATCH, "GAMEMOD_DEATHMATCH"},
  {RVN_MP_MOD_MUD, "GAMEMOD_MUD"},
  {RVN_MP_MOD_ZIPFILE, "GAMEMOD_ZIPFILE"},
  {RVN_MP_MOD_ISDEMO, "GAMEMOD_ISDEMO"},
  {RVN_MP_MOD_SELFRUNNING, "GAMEMOD_SELFRUNNING"}
};
static const struct editor_flag session_flags[] = {
  {RVN_MP_SESOPT_EDITSTATS, "SESOPT_FLAGS_EDITSTATS"},
  {RVN_MP_SESOPT_EDITEQUIP, "SESOPT_FLAGS_EDITEQUIP"},
  {RVN_MP_SESOPT_LOOTCORPSES, "SESOPT_FLAGS_LOOTCORPSES"},
  {RVN_MP_SESOPT_NOMONSTERS, "SESOPT_FLAGS_NOMONSTERS"},
  {RVN_MP_SESOPT_PASSREQUIRED, "SESOPT_FLAGS_PASSREQUIRED"}
};

#define ARRAY_COUNT(a) (sizeof(a) / sizeof((a)[0]))

static int valid_flags(uint32_t bits, const struct editor_flag *flags, size_t count)
{
  for (size_t i = 0; i < count; ++i)
    bits &= ~flags[i].bit;
  return bits == 0;
}

static int valid_module(const struct rvn_mp_module *mod)
{
  const struct rvn_mp_opts *o = &mod->defaults;
  if (!valid_quoted(mod->dir_name, sizeof(mod->dir_name), 0, 0) ||
      !valid_quoted(mod->display_name, sizeof(mod->display_name), 1, 0) ||
      !valid_quoted(mod->desc, sizeof(mod->desc), 1, 1) ||
      !valid_quoted(o->game_name, sizeof(o->game_name), 1, 0) ||
      !valid_quoted(o->host_name, sizeof(o->host_name), 1, 0) ||
      !valid_flags(mod->flags, module_flags, ARRAY_COUNT(module_flags)) ||
      !valid_flags(o->session_flags, session_flags, ARRAY_COUNT(session_flags)) ||
      (unsigned)o->viewing > RVN_MP_VIEW_SELECTABLE ||
      (unsigned)o->pking > RVN_MP_PK_SELECTABLE ||
      (unsigned)o->access > RVN_MP_ACCESS_VALIDATE ||
      (unsigned)o->res_penalty > RVN_MP_RES_ALL ||
      o->exp_penalty_pct > 100u || o->admit_new > 1u || o->join_key_hash != 0 ||
      o->max_players < 1u || o->max_players > 256u ||
      mod->startpos_count > RVN_MP_MAX_STARTPOS)
    return 0;
  for (uint32_t i = 0; i < mod->startpos_count; ++i) {
    const struct rvn_mp_startpos *p = &mod->startpos[i];
    if (!valid_quoted(p->name, sizeof(p->name), 0, 0) || p->level < 0 ||
        p->point_count < 1u || p->point_count > RVN_MP_MAX_START_PTS)
      return 0;
  }
  return 1;
}

struct ed_wbuf { uint8_t *data; size_t len, cap; };

static int ed_wb_reserve(struct ed_wbuf *wb, size_t extra)
{
  if (extra > SIZE_MAX - wb->len)
    return 0;
  size_t need = wb->len + extra;
  if (need <= wb->cap)
    return 1;
  size_t cap = wb->cap && wb->cap <= SIZE_MAX / 2 ? wb->cap * 2 : 256;
  if (cap < need)
    cap = need;
  uint8_t *data = realloc(wb->data, cap);
  if (!data)
    return 0;
  wb->data = data;
  wb->cap = cap;
  return 1;
}

static int ed_wb_append(struct ed_wbuf *wb, const char *s, size_t len)
{
  if (!ed_wb_reserve(wb, len))
    return 0;
  memcpy(wb->data + wb->len, s, len);
  wb->len += len;
  return 1;
}

static int ed_wb_printf(struct ed_wbuf *wb, const char *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  int len = vsnprintf(NULL, 0, fmt, args);
  va_end(args);
  if (len < 0 || !ed_wb_reserve(wb, (size_t)len + 1))
    return 0;
  va_start(args, fmt);
  int written = vsnprintf((char *)wb->data + wb->len, (size_t)len + 1, fmt, args);
  va_end(args);
  if (written != len)
    return 0;
  wb->len += (size_t)len;
  return 1;
}

static int ed_wb_escape_quoted(struct ed_wbuf *wb, const char *s)
{
  if (!ed_wb_append(wb, "\"", 1))
    return 0;
  for (; *s; ++s) {
    const char *escape;
    switch (*s) {
      case '\\': escape = "\\\\"; break;
      case '"': escape = "\\\""; break;
      case '\n': escape = "\\n"; break;
      case '\r': escape = "\\r"; break;
      case '\t': escape = "\\t"; break;
      default: escape = NULL; break;
    }
    if (!ed_wb_append(wb, escape ? escape : s, escape ? 2 : 1))
      return 0;
  }
  return ed_wb_append(wb, "\"", 1);
}

static int serialize_flags(struct ed_wbuf *wb, const char *name, uint32_t bits,
                           const struct editor_flag *flags, size_t count)
{
  if (!bits)
    return 1;
  const char *separator = " ";
  if (!ed_wb_printf(wb, "%s", name))
    return 0;
  for (size_t i = 0; i < count; ++i) {
    if (bits & flags[i].bit) {
      if (!ed_wb_printf(wb, "%s%s", separator, flags[i].keyword))
        return 0;
      separator = " | ";
    }
  }
  return ed_wb_append(wb, "\n", 1);
}

static int serialize_module_def(const struct rvn_mp_module *m, struct ed_wbuf *wb)
{
  static const char *const viewing[] = {"NONE", "ALL", "SELECTABLE"};
  static const char *const pking[] = {"NONE", "ALL", "SELECTABLE"};
  static const char *const access[] = {"OPEN", "NEWPLAYER", "GUEST", "VALIDATE"};
  static const char *const respenalty[] = {"NONE", "ATPARTY", "ALL"};
  const struct rvn_mp_opts *o = &m->defaults;
  if (!ed_wb_append(wb, "MODULE ", 7) || !ed_wb_escape_quoted(wb, m->dir_name) ||
      !ed_wb_append(wb, "\nBEGIN\nNAME ", 12) ||
      !ed_wb_escape_quoted(wb, m->display_name) ||
      !ed_wb_append(wb, "\nDESC ", 6) || !ed_wb_escape_quoted(wb, m->desc) ||
      !ed_wb_append(wb, "\nGAMENAME ", 10) || !ed_wb_escape_quoted(wb, o->game_name) ||
      !ed_wb_append(wb, "\nHOSTNAME ", 10) || !ed_wb_escape_quoted(wb, o->host_name) ||
      !ed_wb_printf(wb, "\nUNIQUEID 0x%" PRIx32 "\nMINHOURS %" PRIu32
                    "\nMAXHOURS %" PRIu32 "\nMINLEVEL %" PRIu32 "\nMAXLEVEL %" PRIu32
                    "\nMAXPLAYERS %" PRIu32 "\nMAXONLINE %" PRIu32 "\n",
                    m->unique_id, m->min_hours, m->max_hours, o->min_level,
                    o->max_level, o->max_players, o->max_online) ||
      !serialize_flags(wb, "FLAGS", m->flags, module_flags, ARRAY_COUNT(module_flags)) ||
      !serialize_flags(wb, "SESSIONFLAGS", o->session_flags, session_flags,
                       ARRAY_COUNT(session_flags)) ||
      !ed_wb_printf(wb, "VIEWING SESOPT_VIEWING_%s\nPKING SESOPT_PKING_%s\n"
                    "ACCESS SESOPT_ACCESS_%s\nRESPENALTY SESOPT_RESPENALTY_%s"
                    " PENALTY %" PRIu32 "\nADMITNEW %u\nSTARTPOSIDX %" PRIu32 "\n",
                    viewing[o->viewing], pking[o->pking], access[o->access],
                    respenalty[o->res_penalty], o->exp_penalty_pct, (unsigned)o->admit_new,
                    o->startpos_idx))
    return 0;
  for (uint32_t i = 0; i < m->startpos_count; ++i) {
    const struct rvn_mp_startpos *p = &m->startpos[i];
    if (!ed_wb_append(wb, "STARTPOS ", 9) || !ed_wb_escape_quoted(wb, p->name) ||
        !ed_wb_printf(wb, " LEVEL %" PRId32 " POINTS", p->level))
      return 0;
    for (uint32_t j = 0; j < p->point_count; ++j) {
      const struct rvn_mp_point *pt = &p->points[j];
      if (!ed_wb_printf(wb, " (%" PRId32 ",%" PRId32 ",%" PRId32 ")", pt->x, pt->y, pt->z))
        return 0;
    }
    if (!ed_wb_append(wb, "\n", 1))
      return 0;
  }
  return ed_wb_append(wb, "END\n", 4);
}

static void clear_string_tail(char *s, size_t cap)
{
  char *end = memchr(s, '\0', cap);
  if (end)
    memset(end, 0, cap - (size_t)(end - s));
}

static void normalize_module(struct rvn_mp_module *m)
{
  clear_string_tail(m->dir_name, sizeof(m->dir_name));
  clear_string_tail(m->display_name, sizeof(m->display_name));
  clear_string_tail(m->desc, sizeof(m->desc));
  clear_string_tail(m->defaults.game_name, sizeof(m->defaults.game_name));
  clear_string_tail(m->defaults.host_name, sizeof(m->defaults.host_name));
  for (size_t i = 0; i < ARRAY_COUNT(m->startpos); ++i)
    clear_string_tail(m->startpos[i].name, sizeof(m->startpos[i].name));
}

static enum rvn_editor_err verify_module(const struct rvn_mp_module *mod)
{
  struct rvn_mp_module *modules = malloc(2 * sizeof *modules);
  if (!modules)
    return RVN_EDITOR_ERR_OOM;
  struct rvn_mp_module *clean = &modules[0], *roundtrip = &modules[1];
  *clean = *mod;
  normalize_module(clean);
  struct ed_wbuf wb = {0};
  enum rvn_editor_err err = RVN_EDITOR_ERR_OOM;
  if (serialize_module_def(clean, &wb)) {
    err = RVN_EDITOR_ERR_FORMAT;
    if (rvn_mp_module_parse_mem(wb.data, wb.len, roundtrip) == 0 &&
        rvn_mp_module_hash(roundtrip) == rvn_mp_module_hash(clean))
      err = RVN_EDITOR_OK;
  }
  free(wb.data);
  free(modules);
  return err;
}

enum rvn_editor_err rvn_editor_set_module(struct rvn_editor_doc *doc,
                                         const struct rvn_mp_module *mod)
{
  if (!doc || !mod || !valid_module(mod))
    return RVN_EDITOR_ERR_ARG;
  enum rvn_editor_err err = verify_module(mod);
  if (err != RVN_EDITOR_OK)
    return err;
  if (!doc->module) {
    doc->module = malloc(sizeof(*doc->module));
    if (!doc->module)
      return RVN_EDITOR_ERR_OOM;
  }
  *doc->module = *mod;
  normalize_module(doc->module);
  return RVN_EDITOR_OK;
}

/* Each named record starts with its inline name. */
static uint32_t find_named(const void *array, size_t size, uint32_t count,
                           const char *name)
{
  const char *entries = array;
  for (uint32_t i = 0; i < count; ++i) {
    if (name_equal(entries + i * size, name))
      return i;
  }
  return count;
}

static enum rvn_editor_err upsert_named(void **array, size_t size, uint32_t *count,
                                        uint32_t *cap, uint32_t max, const void *value)
{
  uint32_t i = find_named(*array, size, *count, value);
  if (i == *count) {
    if (i >= max)
      return RVN_EDITOR_ERR_LIMIT;
    if (i == *cap) {
      uint32_t new_cap = *cap ? *cap * 2u : 8u;
      if (new_cap > max)
        new_cap = max;
      void *grown = realloc(*array, new_cap * size);
      if (!grown)
        return RVN_EDITOR_ERR_OOM;
      *array = grown;
      *cap = new_cap;
    }
    ++*count;
  }
  memcpy((char *)*array + i * size, value, size);
  return RVN_EDITOR_OK;
}

static void remove_named_at(void *array, size_t size, uint32_t *count, uint32_t i)
{
  char *entry = (char *)array + i * size;
  --*count;
  if (i < *count)
    memmove(entry, entry + size, (*count - i) * size);
}

static enum rvn_editor_err remove_named(void *array, size_t size, uint32_t *count,
                                        const char *name)
{
  if (!name || !*name)
    return RVN_EDITOR_ERR_ARG;
  uint32_t i = find_named(array, size, *count, name);
  if (i == *count)
    return RVN_EDITOR_ERR_NOT_FOUND;
  remove_named_at(array, size, count, i);
  return RVN_EDITOR_OK;
}

static int valid_area(const struct rvn_catalog_area *area)
{
  return valid_quoted(area->name, sizeof(area->name), 0, 0) &&
         valid_quoted(area->script, sizeof(area->script), 1, 0) && area->level >= 0 &&
         (!area->has_rect || (area->rect_x1 <= area->rect_x2 &&
                              area->rect_y1 <= area->rect_y2));
}

static int valid_exit(const struct rvn_catalog_exit *ex)
{
  return valid_quoted(ex->name, sizeof(ex->name), 0, 0) && ex->level >= 0;
}

static int valid_location(const struct rvn_catalog_location *loc)
{
  return valid_quoted(loc->name, sizeof(loc->name), 0, 0) && loc->level >= 0;
}

static enum rvn_editor_err serialize_area_def(const struct rvn_editor_doc *doc,
                                              struct ed_wbuf *wb)
{
  for (uint32_t i = 0; i < doc->area_count; ++i) {
    const struct rvn_catalog_area *a = &doc->areas[i];
    if (!valid_area(a))
      return RVN_EDITOR_ERR_FORMAT;
    if (!ed_wb_append(wb, "AREA ", 5) || !ed_wb_escape_quoted(wb, a->name) ||
        !ed_wb_printf(wb, "\nBEGIN\nLEVEL %" PRId32 "\n", a->level))
      return RVN_EDITOR_ERR_OOM;
    if (a->has_rect &&
        !ed_wb_printf(wb, "RECT %" PRId32 ", %" PRId32 ", %" PRId32 ", %" PRId32 "\n",
                      a->rect_x1, a->rect_y1, a->rect_x2, a->rect_y2))
      return RVN_EDITOR_ERR_OOM;
    if (!ed_wb_printf(wb, "AMBLIGHT %u\nAMBCOLOR %u, %u, %u\n"
                      "NIGHTAMBLIGHT %u\nNIGHTAMBCOLOR %u, %u, %u\n",
                      (unsigned)a->amb_light, (unsigned)a->amb_r, (unsigned)a->amb_g,
                      (unsigned)a->amb_b, (unsigned)a->night_amb_light,
                      (unsigned)a->night_amb_r, (unsigned)a->night_amb_g,
                      (unsigned)a->night_amb_b))
      return RVN_EDITOR_ERR_OOM;
    if (a->script[0] &&
        (!ed_wb_append(wb, "SCRIPT ", 7) || !ed_wb_escape_quoted(wb, a->script) ||
         !ed_wb_append(wb, "\n", 1)))
      return RVN_EDITOR_ERR_OOM;
    if (!ed_wb_append(wb, "END\n", 4))
      return RVN_EDITOR_ERR_OOM;
  }
  return RVN_EDITOR_OK;
}

static enum rvn_editor_err serialize_exit_def(const struct rvn_editor_doc *doc,
                                              struct ed_wbuf *wb)
{
  for (uint32_t i = 0; i < doc->exit_count; ++i) {
    const struct rvn_catalog_exit *ex = &doc->exits[i];
    if (!valid_exit(ex))
      return RVN_EDITOR_ERR_FORMAT;
    if (!ed_wb_escape_quoted(wb, ex->name) ||
        !ed_wb_printf(wb, " (%" PRId32 ", %" PRId32 ", %" PRId32 ") LEVEL %" PRId32
                      " MAPINDEX %" PRIu32 " AMBIENT %u (%u, %u, %u)\n",
                      ex->x, ex->y, ex->z, ex->level, ex->map_index, (unsigned)ex->ambient,
                      (unsigned)ex->amb_r, (unsigned)ex->amb_g, (unsigned)ex->amb_b))
      return RVN_EDITOR_ERR_OOM;
  }
  return RVN_EDITOR_OK;
}

static enum rvn_editor_err serialize_location_def(const struct rvn_editor_doc *doc,
                                                  struct ed_wbuf *wb)
{
  for (uint32_t i = 0; i < doc->location_count; ++i) {
    const struct rvn_catalog_location *loc = &doc->locations[i];
    if (!valid_location(loc))
      return RVN_EDITOR_ERR_FORMAT;
    if (!ed_wb_escape_quoted(wb, loc->name) ||
        !ed_wb_printf(wb, " (%" PRId32 ", %" PRId32 ", %" PRId32 ") level %" PRId32 "\n",
                      loc->x, loc->y, loc->z, loc->level))
      return RVN_EDITOR_ERR_OOM;
  }
  return RVN_EDITOR_OK;
}

enum rvn_editor_err rvn_editor_set_area(struct rvn_editor_doc *doc,
                                       const struct rvn_catalog_area *area)
{
  if (!doc || !area || !valid_area(area))
    return RVN_EDITOR_ERR_ARG;
  struct rvn_catalog_area value = *area;
  clear_string_tail(value.name, sizeof(value.name));
  clear_string_tail(value.script, sizeof(value.script));
  value.has_rect = !!value.has_rect;
  if (!value.has_rect)
    value.rect_x1 = value.rect_y1 = value.rect_x2 = value.rect_y2 = 0;
  void *entries = doc->areas;
  enum rvn_editor_err err = upsert_named(&entries, sizeof(value), &doc->area_count,
                                        &doc->area_cap, RVN_EDITOR_MAX_AREAS, &value);
  doc->areas = entries;
  return err;
}

enum rvn_editor_err rvn_editor_remove_area(struct rvn_editor_doc *doc, const char *name)
{
  return doc ? remove_named(doc->areas, sizeof(*doc->areas), &doc->area_count, name) :
         RVN_EDITOR_ERR_ARG;
}

enum rvn_editor_err rvn_editor_set_exit(struct rvn_editor_doc *doc,
                                       const struct rvn_catalog_exit *ex)
{
  if (!doc || !ex || !valid_exit(ex))
    return RVN_EDITOR_ERR_ARG;
  struct rvn_catalog_exit value = *ex;
  clear_string_tail(value.name, sizeof(value.name));
  void *entries = doc->exits;
  enum rvn_editor_err err = upsert_named(&entries, sizeof(value), &doc->exit_count,
                                        &doc->exit_cap, RVN_EDITOR_MAX_EXITS, &value);
  doc->exits = entries;
  return err;
}

enum rvn_editor_err rvn_editor_remove_exit(struct rvn_editor_doc *doc, const char *name)
{
  return doc ? remove_named(doc->exits, sizeof(*doc->exits), &doc->exit_count, name) :
         RVN_EDITOR_ERR_ARG;
}

enum rvn_editor_err rvn_editor_set_location(struct rvn_editor_doc *doc,
                                           const struct rvn_catalog_location *loc)
{
  if (!doc || !loc || !valid_location(loc))
    return RVN_EDITOR_ERR_ARG;
  struct rvn_catalog_location value = *loc;
  clear_string_tail(value.name, sizeof(value.name));
  void *entries = doc->locations;
  enum rvn_editor_err err = upsert_named(&entries, sizeof(value), &doc->location_count,
                                        &doc->location_cap, RVN_EDITOR_MAX_LOCATIONS, &value);
  doc->locations = entries;
  return err;
}

enum rvn_editor_err rvn_editor_remove_location(struct rvn_editor_doc *doc, const char *name)
{
  return doc ? remove_named(doc->locations, sizeof(*doc->locations), &doc->location_count, name) :
         RVN_EDITOR_ERR_ARG;
}

static enum rvn_editor_err export_endless_template(
    struct rvn_editor_doc *doc, const struct rvn_endless_template *tpl,
    struct rvn_mp_point *spawn)
{
  int32_t sx = (int32_t)doc->sector_count;
  uint32_t sector;
  enum rvn_editor_err err = rvn_editor_doc_new_sector(doc, 0, sx, 0, 15, &sector);
  if (err != RVN_EDITOR_OK)
    return err;

  char wall_name[32], floor_name[32], doorway_name[32], spawn_name[32];
  snprintf(wall_name, sizeof(wall_name), "Wall %" PRIu32, tpl->id);
  snprintf(floor_name, sizeof(floor_name), "Floor %" PRIu32, tpl->id);
  snprintf(doorway_name, sizeof(doorway_name), "Doorway %" PRIu32, tpl->id);
  snprintf(spawn_name, sizeof(spawn_name), "Spawn %" PRIu32, tpl->id);
  /* The validated grid has open border cells only at doorways. */
  for (uint32_t y = 0; y < RVN_ETPL_H; ++y) {
    for (uint32_t x = 0; x < RVN_ETPL_W; ++x) {
      int32_t wx = sx * RVN_WORLD_SECTOR_SIZE +
                   (int32_t)((2u * x + 1u) * RVN_WORLD_SECTOR_SIZE / (2u * RVN_ETPL_W));
      int32_t wy = (int32_t)((2u * y + 1u) * RVN_WORLD_SECTOR_SIZE / (2u * RVN_ETPL_H));
      if (tpl->cells[y][x] == 0) {
        err = rvn_editor_place_entity(doc, sector, 1, tpl->id, wall_name, 1u,
                                      wx, wy, 64, NULL);
        if (err != RVN_EDITOR_OK)
          return err;
        continue;
      }
      bool is_border = x == 0 || x + 1u == RVN_ETPL_W || y == 0 || y + 1u == RVN_ETPL_H;
      err = rvn_editor_place_entity(doc, sector, 0, tpl->id,
                                    is_border ? doorway_name : floor_name,
                                    is_border ? 2u : 0u, wx, wy, 0, NULL);
      if (err != RVN_EDITOR_OK)
        return err;
      if (!is_border && spawn->y == 0) {
        *spawn = (struct rvn_mp_point){.x = wx, .y = wy};
        err = rvn_editor_place_entity(doc, sector, 2, tpl->id, spawn_name, 4u,
                                      wx, wy, 0, NULL);
        if (err != RVN_EDITOR_OK)
          return err;
      }
    }
  }
  return RVN_EDITOR_OK;
}

enum rvn_editor_err rvn_endless_pool_export_editor_doc(
    const struct rvn_endless_template_pool *pool, enum rvn_endless_tileset ts,
    struct rvn_editor_doc *doc, const char *mod_name)
{
  if (!pool || (unsigned)ts >= RVN_ETILE_COUNT || !doc || !mod_name || !*mod_name)
    return RVN_EDITOR_ERR_ARG;
  if (rvn_endless_pool_validate(pool, NULL, 0) != RVN_ENDLESS_OK)
    return RVN_EDITOR_ERR_FORMAT;

  size_t name_len = strlen(mod_name);
  if (name_len >= RVN_MP_MAX_NAME)
    return RVN_EDITOR_ERR_ARG;

  /* The document's inline history makes it too large for the stack. */
  struct rvn_editor_doc *next = malloc(sizeof(*next));
  struct rvn_mp_module *module = malloc(sizeof(*module));
  if (!next || !module) {
    free(next);
    free(module);
    return RVN_EDITOR_ERR_OOM;
  }
  rvn_editor_doc_init(next);

  enum rvn_editor_err err = RVN_EDITOR_OK;
  struct rvn_mp_point start = {0}, finish = {0};
  for (uint32_t i = 0; i < pool->count; ++i) {
    const struct rvn_endless_template *tpl = &pool->templates[i];
    if (tpl->tileset != (unsigned)ts)
      continue;
    struct rvn_mp_point spawn = {0};
    err = export_endless_template(next, tpl, &spawn);
    if (err != RVN_EDITOR_OK)
      goto done;
    if (!tpl->is_fallback && tpl->role == RVN_EROOM_ENTRANCE && start.y == 0)
      start = spawn;
    if (!tpl->is_fallback && tpl->role == RVN_EROOM_EXIT && finish.y == 0)
      finish = spawn;
  }

  rvn_mp_module_init(module);
  memcpy(module->dir_name, mod_name, name_len + 1u);
  memcpy(module->display_name, mod_name, name_len + 1u);
  module->flags = RVN_MP_MOD_SINGLEPLAYER | RVN_MP_MOD_MULTIPLAYER;
  module->startpos_count = 1;
  module->startpos[0] = (struct rvn_mp_startpos){
    .name = "Start", .point_count = 1, .points = {start},
  };
  const struct rvn_catalog_area area = {
    .name = "Endless Templates", .amb_light = 128,
    .amb_r = 200, .amb_g = 200, .amb_b = 200,
  };
  const struct rvn_catalog_location location = {
    .name = "Start", .x = start.x, .y = start.y,
  };
  const struct rvn_catalog_exit exit = {
    .name = "Exit", .x = finish.x, .y = finish.y,
    .ambient = 128, .amb_r = 200, .amb_g = 200, .amb_b = 200,
  };
  err = rvn_editor_set_module(next, module);
  if (err == RVN_EDITOR_OK)
    err = rvn_editor_set_area(next, &area);
  if (err == RVN_EDITOR_OK)
    err = rvn_editor_set_exit(next, &exit);
  if (err == RVN_EDITOR_OK)
    err = rvn_editor_set_location(next, &location);
  if (err == RVN_EDITOR_OK)
    err = rvn_editor_validate(next, NULL);

done:
  if (err == RVN_EDITOR_OK) {
    clear_history(next->undo, &next->undo_count);
    rvn_editor_doc_free(doc);
    *doc = *next;
  } else {
    rvn_editor_doc_free(next);
  }
  free(module);
  free(next);
  return err;
}

static int valid_script_name(const char *name)
{
  if (!name || !*name || *name == '.')
    return 0;
  size_t i = 0;
  for (; i < RVN_EDITOR_SCRIPT_NAME_CAP && name[i]; ++i) {
    unsigned char c = fold_ascii((unsigned char)name[i]);
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
          c == '.' || c == '_' || c == '-'))
      return 0;
  }
  return i < RVN_EDITOR_SCRIPT_NAME_CAP && !strstr(name, "..") && has_suffix(name, ".s");
}

static enum rvn_editor_err script_editor_err(enum rvn_script_err err)
{
  switch (err) {
    case RVN_SCRIPT_OK: return RVN_EDITOR_OK;
    case RVN_SCRIPT_ERR_NOMEM: return RVN_EDITOR_ERR_OOM;
    case RVN_SCRIPT_ERR_NOT_FOUND: return RVN_EDITOR_ERR_NOT_FOUND;
    default: return RVN_EDITOR_ERR_FORMAT;
  }
}

static enum rvn_editor_err validate_script(const char *name, const char *text, size_t len)
{
  if (!valid_script_name(name) || !text || !len || len > RVN_EDITOR_SCRIPT_MAX_BYTES ||
      memchr(text, '\0', len))
    return RVN_EDITOR_ERR_ARG;
  struct rvn_script_bank bank;
  rvn_script_bank_init(&bank);
  enum rvn_script_err err = rvn_script_bank_add_bytes(&bank, name, (const uint8_t *)text, len);
  rvn_script_bank_free(&bank);
  return script_editor_err(err);
}

enum rvn_editor_err rvn_editor_set_script(struct rvn_editor_doc *doc, const char *name,
                                         const char *text, size_t len)
{
  if (!doc)
    return RVN_EDITOR_ERR_ARG;
  enum rvn_editor_err err = validate_script(name, text, len);
  if (err != RVN_EDITOR_OK)
    return err;
  struct rvn_editor_script value = {.len = (uint32_t)len};
  uint32_t i = find_named(doc->scripts, sizeof(value), doc->script_count, name);
  char *old = i < doc->script_count ? doc->scripts[i].text : NULL;
  if (i == RVN_EDITOR_MAX_SCRIPTS)
    return RVN_EDITOR_ERR_LIMIT;
  memcpy(value.name, name, strlen(name) + 1u);
  value.text = malloc(len + 1u);
  if (!value.text)
    return RVN_EDITOR_ERR_OOM;
  memcpy(value.text, text, len);
  value.text[len] = '\0';
  void *entries = doc->scripts;
  err = upsert_named(&entries, sizeof(value), &doc->script_count, &doc->script_cap,
                     RVN_EDITOR_MAX_SCRIPTS, &value);
  doc->scripts = entries;
  free(err == RVN_EDITOR_OK ? old : value.text);
  return err;
}

enum rvn_editor_err rvn_editor_remove_script(struct rvn_editor_doc *doc, const char *name)
{
  if (!doc || !name || !*name)
    return RVN_EDITOR_ERR_ARG;
  uint32_t i = find_named(doc->scripts, sizeof(*doc->scripts), doc->script_count, name);
  if (i == doc->script_count)
    return RVN_EDITOR_ERR_NOT_FOUND;
  free(doc->scripts[i].text);
  remove_named_at(doc->scripts, sizeof(*doc->scripts), &doc->script_count, i);
  return RVN_EDITOR_OK;
}

static enum rvn_editor_err map_editor_err(enum rvn_map_err err)
{
  switch (err) {
    case RVN_MAP_OK: return RVN_EDITOR_OK;
    case RVN_MAP_ERR_ARG: return RVN_EDITOR_ERR_ARG;
    case RVN_MAP_ERR_LIMIT: return RVN_EDITOR_ERR_LIMIT;
    case RVN_MAP_ERR_OOM: return RVN_EDITOR_ERR_OOM;
    default: return RVN_EDITOR_ERR_FORMAT;
  }
}

static enum rvn_editor_err verify_map(const struct rvn_map_sector *map,
                                      const uint8_t *buf, size_t len)
{
  struct rvn_map_sector reparsed;
  rvn_map_init(&reparsed);
  enum rvn_map_err err = rvn_map_parse(buf, len, &reparsed);
  uint64_t hash = rvn_map_hash(&reparsed);
  rvn_map_free(&reparsed);
  if (err != RVN_MAP_OK)
    return map_editor_err(err);
  return hash == rvn_map_hash(map) ? RVN_EDITOR_OK : RVN_EDITOR_ERR_FORMAT;
}

static enum rvn_editor_err verify_def(
    const struct rvn_editor_doc *doc,
    enum rvn_editor_err (*serialize)(const struct rvn_editor_doc *, struct ed_wbuf *))
{
  struct ed_wbuf wb = {0};
  enum rvn_editor_err err = serialize(doc, &wb);
  if (err == RVN_EDITOR_OK && wb.len) {
    struct rvn_def def = {0};
    enum rvn_def_err parsed = rvn_def_parse(wb.data, wb.len, RVN_DEF_F_EOL_QUOTES, &def);
    rvn_def_free(&def);
    if (parsed != RVN_DEF_OK)
      err = parsed == RVN_DEF_ERR_OOM ? RVN_EDITOR_ERR_OOM : RVN_EDITOR_ERR_FORMAT;
  }
  free(wb.data);
  return err;
}

enum rvn_editor_err rvn_editor_validate(const struct rvn_editor_doc *doc,
                                        const struct rvn_catalog *catalog_opt)
{
  if (!doc)
    return RVN_EDITOR_ERR_ARG;
  for (uint32_t i = 0; i < doc->sector_count; ++i) {
    const struct rvn_editor_sector *sec = &doc->sectors[i];
    uint8_t *buf;
    size_t len;
    enum rvn_map_err written = rvn_map_write(&sec->map, &buf, &len);
    if (written != RVN_MAP_OK)
      return map_editor_err(written);
    enum rvn_editor_err err = verify_map(&sec->map, buf, len);
    free(buf);
    if (err != RVN_EDITOR_OK)
      return err;
    if (catalog_opt && !sec->read_only) {
      for (uint32_t r = 0; r < sec->map.record_count; ++r) {
        struct rvn_editor_entity ent;
        err = rvn_editor_get_entity(doc, i, r, &ent);
        if (err != RVN_EDITOR_OK)
          return err;
        if (ent.editable && !rvn_catalog_find_type(catalog_opt, ent.type_id))
          return RVN_EDITOR_ERR_NOT_FOUND;
      }
    }
  }
  if (doc->module) {
    if (!valid_module(doc->module))
      return RVN_EDITOR_ERR_FORMAT;
    enum rvn_editor_err err = verify_module(doc->module);
    if (err != RVN_EDITOR_OK)
      return err;
  }
  if (doc->area_count) {
    enum rvn_editor_err err = verify_def(doc, serialize_area_def);
    if (err != RVN_EDITOR_OK)
      return err;
  }
  if (doc->exit_count) {
    enum rvn_editor_err err = verify_def(doc, serialize_exit_def);
    if (err != RVN_EDITOR_OK)
      return err;
  }
  if (doc->location_count) {
    enum rvn_editor_err err = verify_def(doc, serialize_location_def);
    if (err != RVN_EDITOR_OK)
      return err;
  }
  for (uint32_t i = 0; i < doc->script_count; ++i) {
    const struct rvn_editor_script *s = &doc->scripts[i];
    enum rvn_editor_err err = validate_script(s->name, s->text, s->len);
    if (err != RVN_EDITOR_OK)
      return err;
  }
  return RVN_EDITOR_OK;
}

static int sync_fd(int fd)
{
  int rc;
  do {
    rc = fsync(fd);
  } while (rc < 0 && errno == EINTR);
  return rc;
}

static enum rvn_editor_err sync_parent_dir(const char *path)
{
  size_t len = strlen(path);
  if (len >= PATH_MAX)
    return RVN_EDITOR_ERR_LIMIT;
  char *parent = malloc(len + 1);
  if (!parent)
    return RVN_EDITOR_ERR_OOM;
  memcpy(parent, path, len + 1);
  while (len > 1 && parent[len - 1] == '/')
    parent[--len] = '\0';
  char *slash = strrchr(parent, '/');
  if (slash == parent)
    parent[1] = '\0';
  else if (slash)
    *slash = '\0';

  int fd = open(slash ? parent : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  free(parent);
  if (fd < 0)
    return RVN_EDITOR_ERR_IO;
  int ok = sync_fd(fd) == 0 || errno == EINVAL;
  if (close(fd) != 0)
    ok = 0;
  return ok ? RVN_EDITOR_OK : RVN_EDITOR_ERR_IO;
}

static enum rvn_editor_err ensure_editor_dir(const char *path)
{
  if (mkdir(path, 0777) == 0)
    return sync_parent_dir(path);
  struct stat st;
  if (errno == EEXIST && stat(path, &st) == 0 && S_ISDIR(st.st_mode))
    return RVN_EDITOR_OK;
  return RVN_EDITOR_ERR_IO;
}

static enum rvn_editor_err write_atomic_bytes(const char *path, const uint8_t *data,
                                               size_t len)
{
  size_t path_len = strlen(path);
  if (path_len > PATH_MAX - sizeof(".XXXXXX"))
    return RVN_EDITOR_ERR_LIMIT;
  char *tmp = malloc(path_len + sizeof(".XXXXXX"));
  if (!tmp)
    return RVN_EDITOR_ERR_OOM;
  memcpy(tmp, path, path_len);
  memcpy(tmp + path_len, ".XXXXXX", sizeof(".XXXXXX"));
  int fd = mkstemp(tmp);
  if (fd < 0) {
    enum rvn_editor_err err = errno == ENAMETOOLONG ? RVN_EDITOR_ERR_LIMIT : RVN_EDITOR_ERR_IO;
    free(tmp);
    return err;
  }

  int ok = 0;
  FILE *file = fdopen(fd, "wb");
  if (file) {
    ok = (!len || fwrite(data, 1, len, file) == len) &&
         fflush(file) == 0 && sync_fd(fileno(file)) == 0;
    if (fclose(file) != 0)
      ok = 0;
  } else {
    close(fd);
  }
  if (!ok || rename(tmp, path) != 0) {
    unlink(tmp);
    free(tmp);
    return RVN_EDITOR_ERR_IO;
  }
  free(tmp);
  return sync_parent_dir(path);
}

static enum rvn_editor_err save_backup_atomic(const char *target, const char *backup)
{
  FILE *file = fopen(target, "rb");
  if (!file)
    return errno == ENOENT ? RVN_EDITOR_OK : RVN_EDITOR_ERR_IO;

  struct stat st;
  uint8_t *data = NULL;
  size_t len = 0;
  enum rvn_editor_err err = RVN_EDITOR_ERR_IO;
  if (fstat(fileno(file), &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0) {
    if ((uintmax_t)st.st_size > SIZE_MAX) {
      err = RVN_EDITOR_ERR_LIMIT;
    } else {
      len = (size_t)st.st_size;
      data = malloc(len ? len : 1);
      if (!data)
        err = RVN_EDITOR_ERR_OOM;
      else if (fread(data, 1, len, file) == len && fgetc(file) == EOF && !ferror(file))
        err = RVN_EDITOR_OK;
    }
  }
  if (fclose(file) != 0 && err == RVN_EDITOR_OK)
    err = RVN_EDITOR_ERR_IO;
  if (err == RVN_EDITOR_OK)
    err = write_atomic_bytes(backup, data, len);
  free(data);
  return err;
}

static enum rvn_editor_err verify_saved_map(const char *path,
                                            const struct rvn_map_sector *map, size_t len)
{
  uint8_t *buf = malloc(len);
  if (!buf)
    return RVN_EDITOR_ERR_OOM;
  enum rvn_editor_err err = RVN_EDITOR_ERR_IO;
  FILE *file = fopen(path, "rb");
  if (file) {
    size_t read_len = fread(buf, 1, len, file);
    int extra = fgetc(file);
    int failed = ferror(file);
    if (fclose(file) == 0 && !failed)
      err = read_len == len && extra == EOF ? verify_map(map, buf, len) :
            RVN_EDITOR_ERR_FORMAT;
  }
  free(buf);
  return err;
}

static enum rvn_editor_err write_bytes_dir(const char *dir, const char *filename,
                                            const uint8_t *data, size_t len)
{
  char path[PATH_MAX];
  int n = snprintf(path, sizeof(path), "%s/%s", dir, filename);
  if (n < 0 || (size_t)n >= sizeof(path))
    return RVN_EDITOR_ERR_LIMIT;
  return write_atomic_bytes(path, data, len);
}

static enum rvn_editor_err write_def_file(
    const char *dir, const char *filename, const struct rvn_editor_doc *doc,
    enum rvn_editor_err (*serialize)(const struct rvn_editor_doc *, struct ed_wbuf *))
{
  struct ed_wbuf wb = {0};
  enum rvn_editor_err err = serialize(doc, &wb);
  if (err == RVN_EDITOR_OK)
    err = write_bytes_dir(dir, filename, wb.data, wb.len);
  free(wb.data);
  return err;
}

enum rvn_editor_err rvn_editor_save_dir(const struct rvn_editor_doc *doc, const char *out_dir)
{
  if (!doc || !out_dir || !*out_dir)
    return RVN_EDITOR_ERR_ARG;

  const char *const base_files[] = {"imagery.rvi", "resources.rvr"};
  for (size_t i = 0; i < ARRAY_COUNT(base_files); ++i) {
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s", out_dir, base_files[i]);
    if (n < 0 || (size_t)n >= sizeof(path))
      return RVN_EDITOR_ERR_LIMIT;
    struct stat st;
    if (stat(path, &st) == 0)
      return RVN_EDITOR_ERR_READONLY;
    if (errno != ENOENT)
      return RVN_EDITOR_ERR_IO;
  }
  enum rvn_editor_err err = rvn_editor_validate(doc, NULL);
  if (err != RVN_EDITOR_OK)
    return err;
  char map_dir[PATH_MAX];
  int n = snprintf(map_dir, sizeof(map_dir), "%s/Map", out_dir);
  if (n < 0 || (size_t)n >= sizeof(map_dir))
    return RVN_EDITOR_ERR_LIMIT;
  err = ensure_editor_dir(out_dir);
  if (err == RVN_EDITOR_OK)
    err = ensure_editor_dir(map_dir);
  if (err != RVN_EDITOR_OK)
    return err;
  for (uint32_t i = 0; i < doc->sector_count; ++i) {
    const struct rvn_editor_sector *sec = &doc->sectors[i];
    char target[PATH_MAX], backup[PATH_MAX];
    n = snprintf(target, sizeof(target), "%s/%ld_%ld_%ld.dat", map_dir,
                 (long)sec->level, (long)sec->sx, (long)sec->sy);
    if (n < 0 || (size_t)n >= sizeof(target))
      return RVN_EDITOR_ERR_LIMIT;
    n = snprintf(backup, sizeof(backup), "%s.bak", target);
    if (n < 0 || (size_t)n >= sizeof(backup))
      return RVN_EDITOR_ERR_LIMIT;

    uint8_t *buf;
    size_t len;
    enum rvn_map_err written = rvn_map_write(&sec->map, &buf, &len);
    if (written != RVN_MAP_OK)
      return map_editor_err(written);
    err = save_backup_atomic(target, backup);
    if (err == RVN_EDITOR_OK)
      err = write_atomic_bytes(target, buf, len);
    free(buf);
    if (err == RVN_EDITOR_OK)
      err = verify_saved_map(target, &sec->map, len);
    if (err != RVN_EDITOR_OK)
      return err;
  }
  if (doc->module) {
    struct ed_wbuf wb = {0};
    err = serialize_module_def(doc->module, &wb) ?
          write_bytes_dir(out_dir, "module.def", wb.data, wb.len) : RVN_EDITOR_ERR_OOM;
    free(wb.data);
  }
  if (err == RVN_EDITOR_OK && doc->area_count)
    err = write_def_file(out_dir, "area.def", doc, serialize_area_def);
  if (err == RVN_EDITOR_OK && doc->exit_count)
    err = write_def_file(out_dir, "exit.def", doc, serialize_exit_def);
  if (err == RVN_EDITOR_OK && doc->location_count)
    err = write_def_file(out_dir, "location.def", doc, serialize_location_def);
  for (uint32_t i = 0; err == RVN_EDITOR_OK && i < doc->script_count; ++i) {
    const struct rvn_editor_script *script = &doc->scripts[i];
    err = write_bytes_dir(out_dir, script->name, (const uint8_t *)script->text, script->len);
  }
  return err;
}

static enum rvn_editor_err catalog_editor_err(enum rvn_catalog_err err)
{
  switch (err) {
    case RVN_CATALOG_OK: return RVN_EDITOR_OK;
    case RVN_CATALOG_ERR_ARG: return RVN_EDITOR_ERR_ARG;
    case RVN_CATALOG_ERR_IO: return RVN_EDITOR_ERR_IO;
    case RVN_CATALOG_ERR_NOT_FOUND: return RVN_EDITOR_ERR_NOT_FOUND;
    case RVN_CATALOG_ERR_LIMIT: return RVN_EDITOR_ERR_LIMIT;
    case RVN_CATALOG_ERR_OOM: return RVN_EDITOR_ERR_OOM;
    default: return RVN_EDITOR_ERR_FORMAT;
  }
}

enum rvn_editor_err rvn_editor_doc_load_vfs(struct rvn_editor_doc *doc,
                                            const struct rvn_vfs *vfs)
{
  if (!doc || !vfs)
    return RVN_EDITOR_ERR_ARG;

  struct rvn_editor_doc *tmp = malloc(sizeof *tmp);
  if (!tmp)
    return RVN_EDITOR_ERR_OOM;
  rvn_editor_doc_init(tmp);
  struct rvn_vfs_entry_info info;
  enum rvn_vfs_err status = rvn_vfs_stat(vfs, "module.def", &info);
  enum rvn_editor_err err = RVN_EDITOR_OK;
  if (status == RVN_VFS_OK) {
    struct rvn_mp_module *mod = malloc(sizeof *mod);
    if (!mod) {
      err = RVN_EDITOR_ERR_OOM;
      goto fail;
    }
    err = rvn_mp_module_load_vfs(vfs, "module.def", mod) < 0 ?
          RVN_EDITOR_ERR_FORMAT : rvn_editor_set_module(tmp, mod);
    free(mod);
  } else if (status != RVN_VFS_ERR_NOT_FOUND) {
    err = vfs_editor_err(status);
  }
  if (err != RVN_EDITOR_OK)
    goto fail;

  struct rvn_vfs_entry_info *entries;
  size_t count;
  err = vfs_editor_err(rvn_vfs_list(vfs, "Map", &entries, &count));
  if (err != RVN_EDITOR_OK)
    goto fail;
  for (size_t i = 0; err == RVN_EDITOR_OK && i < count; ++i) {
    const char *path = entries[i].path;
    int32_t level, sx, sy;
    if (!prefix_equal(path, "Map/") || strchr(path + 4, '/') ||
        rvn_map_parse_coord(path, &level, &sx, &sy) != RVN_MAP_OK)
      continue;
    uint32_t idx;
    err = rvn_editor_doc_load_sector_vfs(tmp, vfs, path, &idx);
    if (err == RVN_EDITOR_OK)
      tmp->sectors[idx].dirty = 0;
  }
  free(entries);
  if (err != RVN_EDITOR_OK)
    goto fail;

  struct rvn_catalog mcat = {0};
  err = catalog_editor_err(rvn_catalog_load_module_vfs(vfs, &mcat));
  for (uint32_t i = 0; err == RVN_EDITOR_OK && i < mcat.location_count; ++i)
    err = rvn_editor_set_location(tmp, &mcat.locations[i]);
  for (uint32_t i = 0; err == RVN_EDITOR_OK && i < mcat.area_count; ++i)
    err = rvn_editor_set_area(tmp, &mcat.areas[i]);
  for (uint32_t i = 0; err == RVN_EDITOR_OK && i < mcat.exit_count; ++i)
    err = rvn_editor_set_exit(tmp, &mcat.exits[i]);
  rvn_catalog_free(&mcat);
  if (err != RVN_EDITOR_OK)
    goto fail;

  err = vfs_editor_err(rvn_vfs_list(vfs, "", &entries, &count));
  if (err != RVN_EDITOR_OK)
    goto fail;
  for (size_t i = 0; err == RVN_EDITOR_OK && i < count; ++i) {
    const char *path = entries[i].path;
    if (strchr(path, '/') || !has_suffix(path, ".s"))
      continue;
    uint8_t *buf;
    size_t len;
    err = vfs_editor_err(rvn_vfs_read(vfs, path, RVN_EDITOR_SCRIPT_MAX_BYTES, &buf, &len));
    if (err == RVN_EDITOR_OK) {
      err = rvn_editor_set_script(tmp, path, (const char *)buf, len);
      free(buf);
    }
  }
  free(entries);
  if (err != RVN_EDITOR_OK)
    goto fail;

  rvn_editor_doc_free(doc);
  *doc = *tmp;
  free(tmp);
  return RVN_EDITOR_OK;

fail:
  rvn_editor_doc_free(tmp);
  free(tmp);
  return err;
}

/* Root definitions take precedence over the same files in Endless/. */
static enum rvn_vfs_err find_endless_definition(const struct rvn_vfs *vfs,
                                                const char **path)
{
  struct rvn_vfs_entry_info info;
  const char *root_path = *path + sizeof("Endless/") - 1;
  enum rvn_vfs_err err = rvn_vfs_stat(vfs, root_path, &info);
  if (err == RVN_VFS_ERR_NOT_FOUND)
    err = rvn_vfs_stat(vfs, *path, &info);
  else
    *path = root_path;
  if (err == RVN_VFS_ERR_NOT_FOUND) {
    *path = NULL;
    return RVN_VFS_OK;
  }
  return err;
}

enum rvn_editor_err rvn_editor_validate_endless_pack(
    const char *pack_path, uint64_t *out_pool_hash, uint64_t *out_manifest_digest,
    char *diag, size_t diag_cap)
{
  if (out_pool_hash)
    *out_pool_hash = 0;
  if (out_manifest_digest)
    *out_manifest_digest = 0;
  if (diag && diag_cap)
    diag[0] = '\0';

  struct stat st;
  if (!pack_path || !*pack_path) {
    if (diag && diag_cap)
      snprintf(diag, diag_cap, "Missing Endless pack path");
    return RVN_EDITOR_ERR_ARG;
  }
  if (stat(pack_path, &st) != 0) {
    int stat_errno = errno;
    if (diag && diag_cap)
      snprintf(diag, diag_cap, "%s: %s", pack_path, strerror(stat_errno));
    return stat_errno == ENOENT ? RVN_EDITOR_ERR_NOT_FOUND : RVN_EDITOR_ERR_IO;
  }
  if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) {
    if (diag && diag_cap)
      snprintf(diag, diag_cap, "%s: expected a directory or archive", pack_path);
    return RVN_EDITOR_ERR_ARG;
  }

  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
  struct rvn_editor_doc *doc = NULL;
  struct rvn_endless_manifest *manifest = NULL;
  const char *component = pack_path;
  const char *detail = NULL;
  uint64_t pool_hash = 0;
  enum rvn_vfs_err status = S_ISDIR(st.st_mode) ? rvn_vfs_mount_dir(&vfs, pack_path)
                                              : rvn_vfs_mount_zip(&vfs, pack_path);
  enum rvn_editor_err err = vfs_editor_err(status);
  if (err != RVN_EDITOR_OK) {
    detail = rvn_vfs_strerror(status);
    goto done;
  }

  component = "Editor document (module.def, map sectors, or metadata)";
  doc = malloc(sizeof *doc);
  manifest = malloc(sizeof *manifest);
  if (doc)
    rvn_editor_doc_init(doc);
  if (!doc || !manifest) {
    err = RVN_EDITOR_ERR_OOM;
    goto done;
  }
  rvn_endless_manifest_init(manifest);
  err = rvn_editor_doc_load_vfs(doc, &vfs);
  if (err == RVN_EDITOR_OK)
    err = rvn_editor_validate(doc, NULL);
  if (err != RVN_EDITOR_OK) {
    if (err == RVN_EDITOR_ERR_ARG)
      err = RVN_EDITOR_ERR_FORMAT;
    goto done;
  }

  const char *loot_path = "Endless/endless.def";
  const char *templates_path = "Endless/templates.def";
  component = "endless.def";
  status = find_endless_definition(&vfs, &loot_path);
  if (status == RVN_VFS_OK) {
    component = "templates.def";
    status = find_endless_definition(&vfs, &templates_path);
  }
  if (status != RVN_VFS_OK) {
    err = vfs_editor_err(status);
    detail = rvn_vfs_strerror(status);
    goto done;
  }
  if (!loot_path && !templates_path && !doc->sector_count) {
    component = pack_path;
    detail = "pack has no endless definitions, templates, or map sectors";
    err = RVN_EDITOR_ERR_FORMAT;
    goto done;
  }

  enum rvn_endless_err endless_err;
  if (loot_path) {
    component = loot_path;
    struct rvn_endless_loot_db db;
    rvn_endless_loot_db_init(&db);
    endless_err = rvn_endless_loot_db_load_vfs(&db, &vfs, loot_path);
    if (endless_err == RVN_ENDLESS_OK &&
        ((!db.affix_count && !db.set_count && !db.unique_count &&
          !db.talisman_word_count) || !rvn_endless_loot_db_hash(&db)))
      endless_err = RVN_ENDLESS_ERR_FORMAT;
    rvn_endless_loot_db_free(&db);
    if (endless_err != RVN_ENDLESS_OK)
      goto invalid_content;
    endless_err = rvn_endless_manifest_add_vfs_file(manifest, RVN_EMAN_DEF_PACK,
                                                    &vfs, loot_path);
    if (endless_err != RVN_ENDLESS_OK)
      goto invalid_content;
  }
  if (templates_path) {
    component = templates_path;
    struct rvn_endless_template_pool pool;
    rvn_endless_pool_init(&pool);
    endless_err = rvn_endless_pool_load_vfs(&pool, &vfs, templates_path);
    if (endless_err == RVN_ENDLESS_OK)
      endless_err = rvn_endless_pool_validate(&pool, diag, diag_cap);
    /* The pool hash includes IDs in the order used by the stitcher. */
    if (endless_err == RVN_ENDLESS_OK) {
      pool_hash = rvn_endless_pool_hash(&pool);
      if (!pool_hash)
        endless_err = RVN_ENDLESS_ERR_FORMAT;
    }
    rvn_endless_pool_free(&pool);
    if (endless_err != RVN_ENDLESS_OK)
      goto invalid_content;
    endless_err = rvn_endless_manifest_add(manifest, RVN_EMAN_TEMPLATE_POOL,
                                           templates_path, pool_hash, 0);
    if (endless_err != RVN_ENDLESS_OK)
      goto invalid_content;
  }
  if (doc->module) {
    component = "module.def";
    endless_err = rvn_endless_manifest_add_vfs_file(manifest, RVN_EMAN_ENDLESS_RVM,
                                                    &vfs, component);
    if (endless_err != RVN_ENDLESS_OK)
      goto invalid_content;
  }
  component = "Editor document";
  uint64_t content_hash = rvn_editor_doc_content_hash(doc);
  if (!content_hash) {
    err = RVN_EDITOR_ERR_FORMAT;
    goto done;
  }
  endless_err = rvn_endless_manifest_add(manifest, RVN_EMAN_ENDLESS_RVM,
                                         "editor-document", content_hash, 0);
  if (endless_err != RVN_ENDLESS_OK)
    goto invalid_content;
  if (out_pool_hash)
    *out_pool_hash = pool_hash;
  if (out_manifest_digest)
    *out_manifest_digest = rvn_endless_manifest_digest(manifest);
  goto done;

invalid_content:
  err = endless_err == RVN_ENDLESS_ERR_OOM ? RVN_EDITOR_ERR_OOM
                                          : RVN_EDITOR_ERR_FORMAT;
  detail = rvn_endless_strerror(endless_err);
done:
  if (err != RVN_EDITOR_OK && diag && diag_cap && !diag[0])
    snprintf(diag, diag_cap, "%s: %s", component,
             detail ? detail : rvn_editor_strerror(err));
  rvn_editor_doc_free(doc);
  free(doc);
  free(manifest);
  rvn_vfs_destroy(&vfs);
  return err;
}

struct zip_entry_buf {
  char path[RVN_VFS_MAX_PATH + 1];
  uint8_t *data;
  size_t len;
  uint32_t crc;
};

static enum rvn_editor_err zip_entry_path(struct zip_entry_buf *entries, size_t i,
                                          const char *path)
{
  size_t len = strlen(path);
  if (!len || len > RVN_VFS_MAX_PATH || *path == '/' || strchr(path, '\\') != NULL ||
      strstr(path, ".."))
    return RVN_EDITOR_ERR_ARG;
  if (name_equal(path, "imagery.rvi") || name_equal(path, "resources.rvr") ||
      name_equal(path, "sound.rvs") || has_suffix(path, ".smk") ||
      has_suffix(path, ".mp3") || has_suffix(path, ".ogg") || has_suffix(path, ".wav"))
    return RVN_EDITOR_ERR_READONLY;
  for (size_t j = 0; j < i; ++j)
    if (name_equal(path, entries[j].path))
      return RVN_EDITOR_ERR_ARG;
  memcpy(entries[i].path, path, len + 1);
  return RVN_EDITOR_OK;
}

static int zip_entry_compare(const void *a, const void *b)
{
  const struct zip_entry_buf *ea = a, *eb = b;
  return strcmp(ea->path, eb->path);
}

static uint32_t editor_zip_crc(const uint8_t *data, size_t len)
{
  uint32_t crc = UINT32_MAX;
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (unsigned bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
  }
  return ~crc;
}

static void zip_put16(uint8_t *p, uint16_t value)
{
  p[0] = (uint8_t)value;
  p[1] = (uint8_t)(value >> 8);
}

static void zip_put32(uint8_t *p, uint32_t value)
{
  zip_put16(p, (uint16_t)value);
  zip_put16(p + 2, (uint16_t)(value >> 16));
}

static enum rvn_editor_err zip_write_stored(struct zip_entry_buf *entries,
                                            size_t count, struct ed_wbuf *wb)
{
  uint64_t local_size = 0, central_size = 0;
  if (!count || count > UINT16_MAX)
    return RVN_EDITOR_ERR_LIMIT;
  for (size_t i = 0; i < count; ++i) {
    const struct zip_entry_buf *e = &entries[i];
    size_t name_len = strlen(e->path);
    if (e->len > UINT32_MAX || name_len > UINT16_MAX)
      return RVN_EDITOR_ERR_LIMIT;
    local_size += 30u + (uint64_t)name_len + e->len;
    central_size += 46u + (uint64_t)name_len;
  }
  uint64_t total = local_size + central_size + 22u;
  if (total > UINT32_MAX || total > SIZE_MAX)
    return RVN_EDITOR_ERR_LIMIT;
  if (!ed_wb_reserve(wb, (size_t)total))
    return RVN_EDITOR_ERR_OOM;

  for (size_t i = 0; i < count; ++i) {
    struct zip_entry_buf *e = &entries[i];
    size_t name_len = strlen(e->path);
    uint8_t header[30] = {0};
    e->crc = editor_zip_crc(e->data, e->len);
    zip_put32(header, 0x04034b50u);
    zip_put16(header + 4, 20);
    zip_put32(header + 14, e->crc);
    zip_put32(header + 18, (uint32_t)e->len);
    zip_put32(header + 22, (uint32_t)e->len);
    zip_put16(header + 26, (uint16_t)name_len);
    if (!ed_wb_append(wb, (const char *)header, sizeof(header)) ||
        !ed_wb_append(wb, e->path, name_len) ||
        (e->len && !ed_wb_append(wb, (const char *)e->data, e->len)))
      return RVN_EDITOR_ERR_OOM;
  }
  uint32_t local_off = 0;
  for (size_t i = 0; i < count; ++i) {
    const struct zip_entry_buf *e = &entries[i];
    size_t name_len = strlen(e->path);
    uint8_t header[46] = {0};
    zip_put32(header, 0x02014b50u);
    zip_put16(header + 4, 20);
    zip_put16(header + 6, 20);
    zip_put32(header + 16, e->crc);
    zip_put32(header + 20, (uint32_t)e->len);
    zip_put32(header + 24, (uint32_t)e->len);
    zip_put16(header + 28, (uint16_t)name_len);
    zip_put32(header + 42, local_off);
    if (!ed_wb_append(wb, (const char *)header, sizeof(header)) ||
        !ed_wb_append(wb, e->path, name_len))
      return RVN_EDITOR_ERR_OOM;
    local_off += (uint32_t)(30u + name_len + e->len);
  }
  uint8_t end[22] = {0};
  zip_put32(end, 0x06054b50u);
  zip_put16(end + 8, (uint16_t)count);
  zip_put16(end + 10, (uint16_t)count);
  zip_put32(end + 12, (uint32_t)central_size);
  zip_put32(end + 16, (uint32_t)local_size);
  return ed_wb_append(wb, (const char *)end, sizeof(end)) ?
         RVN_EDITOR_OK : RVN_EDITOR_ERR_OOM;
}

struct extra_rvm_entry {
  const char *path;
  const uint8_t *data;
  size_t len;
};

static enum rvn_editor_err package_rvm_internal(
    const struct rvn_editor_doc *doc, const char *out_rvm_path,
    const struct extra_rvm_entry *extras, size_t extra_count)
{
  if (!doc || !out_rvm_path || !*out_rvm_path || !doc->module)
    return RVN_EDITOR_ERR_ARG;
  if (doc->sector_count > RVN_EDITOR_MAX_SECTORS ||
      doc->area_count > RVN_EDITOR_MAX_AREAS || doc->exit_count > RVN_EDITOR_MAX_EXITS ||
      doc->location_count > RVN_EDITOR_MAX_LOCATIONS ||
      doc->script_count > RVN_EDITOR_MAX_SCRIPTS)
    return RVN_EDITOR_ERR_LIMIT;
  enum rvn_editor_err err = rvn_editor_validate(doc, NULL);
  if (err != RVN_EDITOR_OK)
    return err;

  const struct {
    const char *path;
    uint32_t count;
    enum rvn_editor_err (*serialize)(const struct rvn_editor_doc *, struct ed_wbuf *);
  } defs[] = {
    {"area.def", doc->area_count, serialize_area_def},
    {"exit.def", doc->exit_count, serialize_exit_def},
    {"location.def", doc->location_count, serialize_location_def}
  };
  size_t count = 1u + doc->sector_count + doc->script_count;
  for (size_t j = 0; j < ARRAY_COUNT(defs); ++j)
    count += defs[j].count != 0;
  if (count > UINT16_MAX || extra_count > UINT16_MAX - count)
    return RVN_EDITOR_ERR_LIMIT;
  count += extra_count;
  struct zip_entry_buf *entries = calloc(count, sizeof(*entries));
  if (!entries)
    return RVN_EDITOR_ERR_OOM;

  struct ed_wbuf wb = {0};
  size_t i = 0;
  for (uint32_t j = 0; j < doc->sector_count; ++j, ++i) {
    const struct rvn_editor_sector *sec = &doc->sectors[j];
    char path[RVN_VFS_MAX_PATH + 1];
    int n = snprintf(path, sizeof(path), "Map/%ld_%ld_%ld.dat",
                     (long)sec->level, (long)sec->sx, (long)sec->sy);
    err = n < 0 || (size_t)n >= sizeof(path) ? RVN_EDITOR_ERR_ARG :
          zip_entry_path(entries, i, path);
    if (err != RVN_EDITOR_OK)
      goto done;
    err = map_editor_err(rvn_map_write(&sec->map, &entries[i].data, &entries[i].len));
    if (err != RVN_EDITOR_OK)
      goto done;
  }
  err = zip_entry_path(entries, i, "module.def");
  if (err != RVN_EDITOR_OK)
    goto done;
  struct ed_wbuf def = {0};
  int serialized = serialize_module_def(doc->module, &def);
  entries[i].data = def.data;
  entries[i++].len = def.len;
  if (!serialized) {
    err = RVN_EDITOR_ERR_OOM;
    goto done;
  }
  for (size_t j = 0; j < ARRAY_COUNT(defs); ++j) {
    if (!defs[j].count)
      continue;
    err = zip_entry_path(entries, i, defs[j].path);
    if (err != RVN_EDITOR_OK)
      goto done;
    def = (struct ed_wbuf){0};
    err = defs[j].serialize(doc, &def);
    entries[i].data = def.data;
    entries[i++].len = def.len;
    if (err != RVN_EDITOR_OK)
      goto done;
  }
  for (uint32_t j = 0; j < doc->script_count; ++j, ++i) {
    const struct rvn_editor_script *script = &doc->scripts[j];
    err = zip_entry_path(entries, i, script->name);
    if (err != RVN_EDITOR_OK)
      goto done;
    entries[i].data = malloc(script->len);
    if (!entries[i].data) {
      err = RVN_EDITOR_ERR_OOM;
      goto done;
    }
    memcpy(entries[i].data, script->text, script->len);
    entries[i].len = script->len;
  }

  for (size_t j = 0; j < extra_count; ++j, ++i) {
    err = zip_entry_path(entries, i, extras[j].path);
    if (err != RVN_EDITOR_OK)
      goto done;
    if (extras[j].len) {
      entries[i].data = malloc(extras[j].len);
      if (!entries[i].data) {
        err = RVN_EDITOR_ERR_OOM;
        goto done;
      }
      memcpy(entries[i].data, extras[j].data, extras[j].len);
    }
    entries[i].len = extras[j].len;
  }

  qsort(entries, count, sizeof(*entries), zip_entry_compare);
  err = zip_write_stored(entries, count, &wb);
  if (err == RVN_EDITOR_OK)
    err = write_atomic_bytes(out_rvm_path, wb.data, wb.len);
  if (err == RVN_EDITOR_OK) {
    struct rvn_vfs vfs;
    struct rvn_editor_doc *reopened = malloc(sizeof *reopened);
    if (!reopened) {
      err = RVN_EDITOR_ERR_OOM;
      goto done;
    }
    rvn_vfs_init(&vfs);
    rvn_editor_doc_init(reopened);
    err = vfs_editor_err(rvn_vfs_mount_zip(&vfs, out_rvm_path));
    if (err == RVN_EDITOR_OK)
      err = rvn_editor_doc_load_vfs(reopened, &vfs);
    if (err == RVN_EDITOR_OK) {
      uint64_t expected = rvn_editor_doc_content_hash(doc);
      if (!expected || rvn_editor_doc_content_hash(reopened) != expected)
        err = RVN_EDITOR_ERR_FORMAT;
    }
    rvn_editor_doc_free(reopened);
    free(reopened);
    rvn_vfs_destroy(&vfs);
  }

done:
  free(wb.data);
  for (size_t j = 0; j < count; ++j)
    free(entries[j].data);
  free(entries);
  return err;
}

enum rvn_editor_err rvn_editor_package_rvm(const struct rvn_editor_doc *doc,
                                           const char *out_rvm_path)
{
  return package_rvm_internal(doc, out_rvm_path, NULL, 0);
}

enum rvn_editor_err rvn_editor_build_endless_rvm(
    const char *out_rvm_path, uint64_t *out_pool_hash, uint64_t *out_manifest_digest,
    char *diag, size_t diag_cap)
{
  if (out_pool_hash)
    *out_pool_hash = 0;
  if (out_manifest_digest)
    *out_manifest_digest = 0;
  if (diag && diag_cap)
    diag[0] = '\0';
  if (!out_rvm_path || !*out_rvm_path) {
    if (diag && diag_cap)
      snprintf(diag, diag_cap, "Missing Endless archive output path");
    return RVN_EDITOR_ERR_ARG;
  }

  struct rvn_endless_template_pool *pool = malloc(sizeof *pool);
  struct rvn_editor_doc *doc = malloc(sizeof *doc);
  if (!pool || !doc) {
    free(doc);
    free(pool);
    if (diag && diag_cap)
      snprintf(diag, diag_cap, "Cannot allocate Endless template pool or editor document");
    return RVN_EDITOR_ERR_OOM;
  }
  rvn_endless_pool_init(pool);
  rvn_editor_doc_init(doc);

  enum rvn_editor_err err;
  enum rvn_endless_err pool_err = rvn_endless_pool_load_default(pool);
  if (pool_err != RVN_ENDLESS_OK) {
    err = pool_err == RVN_ENDLESS_ERR_OOM ? RVN_EDITOR_ERR_OOM : RVN_EDITOR_ERR_FORMAT;
    if (diag && diag_cap)
      snprintf(diag, diag_cap, "Load default Endless template pool: %s",
               rvn_endless_strerror(pool_err));
    goto done;
  }
  err = rvn_endless_pool_export_editor_doc(pool, RVN_ETILE_CAVE, doc, "Endless");
  if (err != RVN_EDITOR_OK) {
    if (diag && diag_cap)
      snprintf(diag, diag_cap, "Export Endless cave templates: %s", rvn_editor_strerror(err));
    goto done;
  }

  const char *loot = rvn_endless_default_loot_def();
  const char *templates = rvn_endless_default_templates_def();
  const struct extra_rvm_entry extras[] = {
    {"endless.def", (const uint8_t *)loot, strlen(loot)},
    {"templates.def", (const uint8_t *)templates, strlen(templates)},
  };
  err = package_rvm_internal(doc, out_rvm_path, extras, ARRAY_COUNT(extras));
  if (err != RVN_EDITOR_OK) {
    if (diag && diag_cap)
      snprintf(diag, diag_cap, "Package Endless archive %s: %s",
               out_rvm_path, rvn_editor_strerror(err));
    goto done;
  }

  uint64_t pool_hash, man_digest;
  err = rvn_editor_validate_endless_pack(out_rvm_path, &pool_hash, &man_digest, diag, diag_cap);
  if (err != RVN_EDITOR_OK)
    goto done;
  if (!pool_hash || !man_digest) {
    if (diag && diag_cap)
      snprintf(diag, diag_cap, "Endless archive has a zero pool hash or manifest digest");
    err = RVN_EDITOR_ERR_FORMAT;
    goto done;
  }
  if (out_pool_hash)
    *out_pool_hash = pool_hash;
  if (out_manifest_digest)
    *out_manifest_digest = man_digest;

done:
  rvn_editor_doc_free(doc);
  free(doc);
  rvn_endless_pool_free(pool);
  free(pool);
  return err;
}

enum rvn_editor_err rvn_editor_playtest_snapshot(
    const struct rvn_editor_doc *doc, const char *stage_dir, int32_t level,
    uint64_t seed, struct rvn_world *out_world, struct rvn_sim *out_sim)
{
  return rvn_editor_playtest_full(doc, stage_dir, level, seed, out_world,
                                  NULL, NULL, out_sim);
}

enum rvn_editor_err rvn_editor_playtest_full(
    const struct rvn_editor_doc *doc, const char *stage_dir, int32_t level,
    uint64_t seed, struct rvn_world *out_world, struct rvn_catalog *out_cat,
    struct rvn_script_bank *out_scripts, struct rvn_sim *out_sim)
{
  if (!doc || !stage_dir || !*stage_dir || level < 0 || !out_world || !out_sim)
    return RVN_EDITOR_ERR_ARG;
  enum rvn_editor_err err = rvn_editor_save_dir(doc, stage_dir);
  if (err != RVN_EDITOR_OK)
    return err;

  struct rvn_vfs vfs;
  struct rvn_world tmp_world;
  struct rvn_catalog tmp_cat = {0};
  struct rvn_script_bank tmp_scripts;
  rvn_vfs_init(&vfs);
  rvn_world_init(&tmp_world);
  rvn_script_bank_init(&tmp_scripts);

  err = vfs_editor_err(rvn_vfs_mount_dir(&vfs, stage_dir));
  if (err == RVN_EDITOR_OK) {
    switch (rvn_world_load_vfs(&vfs, level, &tmp_world)) {
      case RVN_WORLD_OK: break;
      case RVN_WORLD_ERR_ARG: err = RVN_EDITOR_ERR_ARG; break;
      case RVN_WORLD_ERR_NOT_FOUND: err = RVN_EDITOR_ERR_NOT_FOUND; break;
      case RVN_WORLD_ERR_FORMAT: err = RVN_EDITOR_ERR_FORMAT; break;
      case RVN_WORLD_ERR_LIMIT: err = RVN_EDITOR_ERR_LIMIT; break;
      case RVN_WORLD_ERR_OOM: err = RVN_EDITOR_ERR_OOM; break;
      default: err = RVN_EDITOR_ERR_IO; break;
    }
  }
  if (err == RVN_EDITOR_OK && out_cat)
    err = catalog_editor_err(rvn_catalog_load_module_vfs(&vfs, &tmp_cat));
  if (err == RVN_EDITOR_OK && out_scripts && doc->script_count)
    err = script_editor_err(rvn_script_bank_load_vfs_prefix(&tmp_scripts, &vfs, ""));
  rvn_vfs_destroy(&vfs);

  if (err != RVN_EDITOR_OK) {
    rvn_world_free(&tmp_world);
    rvn_catalog_free(&tmp_cat);
    rvn_script_bank_free(&tmp_scripts);
    return err;
  }
  rvn_world_free(out_world);
  *out_world = tmp_world;
  if (out_cat) {
    rvn_catalog_free(out_cat);
    *out_cat = tmp_cat;
  }
  if (out_scripts) {
    rvn_script_bank_free(out_scripts);
    *out_scripts = tmp_scripts;
  }
  rvn_sim_init(out_sim, seed);
  return RVN_EDITOR_OK;
}

static int sector_compare(const void *a, const void *b)
{
  const struct rvn_editor_sector *sa = *(const struct rvn_editor_sector *const *)a;
  const struct rvn_editor_sector *sb = *(const struct rvn_editor_sector *const *)b;
  if (sa->level != sb->level)
    return sa->level < sb->level ? -1 : 1;
  if (sa->sx != sb->sx)
    return sa->sx < sb->sx ? -1 : 1;
  return (sa->sy > sb->sy) - (sa->sy < sb->sy);
}

static int named_ptr_compare(const void *a, const void *b)
{
  /* Each record begins with its name array. */
  return strcmp(*(const void *const *)a, *(const void *const *)b);
}

static int hash_module(struct rvn_hash *hash, const struct rvn_mp_module *module)
{
  rvn_hash_u32(hash, module != NULL);
  if (module) {
    struct rvn_mp_module *clean = malloc(sizeof *clean);
    if (!clean)
      return 0;
    *clean = *module;
    normalize_module(clean);
    rvn_hash_u64(hash, rvn_mp_module_hash(clean));
    free(clean);
  }
  return 1;
}

static void hash_str(struct rvn_hash *hash, const char *s)
{
  rvn_hash_bytes(hash, s, strlen(s) + 1);
}

static void hash_script(struct rvn_hash *hash, const struct rvn_editor_script *s)
{
  hash_str(hash, s->name);
  rvn_hash_u32(hash, s->len);
  rvn_hash_bytes(hash, s->text, s->len);
}

static void hash_scripts(struct rvn_hash *hash, const struct rvn_editor_script *scripts,
                         uint32_t count)
{
  rvn_hash_u32(hash, count);
  for (uint32_t i = 0; i < count; ++i)
    hash_script(hash, &scripts[i]);
}

static int hash_sorted_metadata(struct rvn_hash *hash, const struct rvn_editor_doc *doc)
{
  _Static_assert(RVN_EDITOR_MAX_EXITS >= RVN_EDITOR_MAX_AREAS &&
                 RVN_EDITOR_MAX_EXITS >= RVN_EDITOR_MAX_LOCATIONS &&
                 RVN_EDITOR_MAX_EXITS >= RVN_EDITOR_MAX_SCRIPTS,
                 "metadata sort buffer must fit every section");
  const void **entries = malloc(RVN_EDITOR_MAX_EXITS * sizeof *entries);
  if (!entries)
    return 0;

  rvn_hash_u32(hash, doc->area_count);
  for (uint32_t i = 0; i < doc->area_count; ++i)
    entries[i] = &doc->areas[i];
  qsort(entries, doc->area_count, sizeof(*entries), named_ptr_compare);
  for (uint32_t i = 0; i < doc->area_count; ++i) {
    const struct rvn_catalog_area *a = entries[i];
    hash_str(hash, a->name);
    hash_str(hash, a->script);
    rvn_hash_u32(hash, (uint32_t)a->level);
    rvn_hash_u32(hash, (uint32_t)a->rect_x1);
    rvn_hash_u32(hash, (uint32_t)a->rect_y1);
    rvn_hash_u32(hash, (uint32_t)a->rect_x2);
    rvn_hash_u32(hash, (uint32_t)a->rect_y2);
    const uint8_t flags[] = {
      a->has_rect, a->amb_light, a->amb_r, a->amb_g, a->amb_b,
      a->night_amb_light, a->night_amb_r, a->night_amb_g, a->night_amb_b
    };
    rvn_hash_bytes(hash, flags, sizeof flags);
  }

  rvn_hash_u32(hash, doc->exit_count);
  for (uint32_t i = 0; i < doc->exit_count; ++i)
    entries[i] = &doc->exits[i];
  qsort(entries, doc->exit_count, sizeof(*entries), named_ptr_compare);
  for (uint32_t i = 0; i < doc->exit_count; ++i) {
    const struct rvn_catalog_exit *e = entries[i];
    hash_str(hash, e->name);
    rvn_hash_u32(hash, (uint32_t)e->x);
    rvn_hash_u32(hash, (uint32_t)e->y);
    rvn_hash_u32(hash, (uint32_t)e->z);
    rvn_hash_u32(hash, (uint32_t)e->level);
    rvn_hash_u32(hash, e->map_index);
    const uint8_t ambient[] = {e->ambient, e->amb_r, e->amb_g, e->amb_b};
    rvn_hash_bytes(hash, ambient, sizeof ambient);
  }

  rvn_hash_u32(hash, doc->location_count);
  for (uint32_t i = 0; i < doc->location_count; ++i)
    entries[i] = &doc->locations[i];
  qsort(entries, doc->location_count, sizeof(*entries), named_ptr_compare);
  for (uint32_t i = 0; i < doc->location_count; ++i) {
    const struct rvn_catalog_location *l = entries[i];
    hash_str(hash, l->name);
    rvn_hash_u32(hash, (uint32_t)l->x);
    rvn_hash_u32(hash, (uint32_t)l->y);
    rvn_hash_u32(hash, (uint32_t)l->z);
    rvn_hash_u32(hash, (uint32_t)l->level);
  }

  rvn_hash_u32(hash, doc->script_count);
  for (uint32_t i = 0; i < doc->script_count; ++i)
    entries[i] = &doc->scripts[i];
  qsort(entries, doc->script_count, sizeof(*entries), named_ptr_compare);
  for (uint32_t i = 0; i < doc->script_count; ++i)
    hash_script(hash, entries[i]);
  free(entries);
  return 1;
}

uint64_t rvn_editor_doc_hash(const struct rvn_editor_doc *doc)
{
  if (!doc)
    return 0;
  struct rvn_hash hash;
  rvn_hash_init(&hash);
  rvn_hash_u32(&hash, doc->sector_count);
  for (uint32_t i = 0; i < doc->sector_count; ++i) {
    const struct rvn_editor_sector *sec = &doc->sectors[i];
    rvn_hash_u32(&hash, (uint32_t)sec->level);
    rvn_hash_u32(&hash, (uint32_t)sec->sx);
    rvn_hash_u32(&hash, (uint32_t)sec->sy);
    rvn_hash_bytes(&hash, &sec->dirty, 1);
    rvn_hash_bytes(&hash, &sec->read_only, 1);
    rvn_hash_u64(&hash, rvn_map_hash(&sec->map));
    for (uint32_t r = 0; r < sec->map.record_count; ++r)
      rvn_hash_u32(&hash, sec->local_ids[r]);
  }
  if (!hash_module(&hash, doc->module))
    return 0;
  struct rvn_catalog catalog = {
    .areas = doc->areas, .area_count = doc->area_count,
    .exits = doc->exits, .exit_count = doc->exit_count,
    .locations = doc->locations, .location_count = doc->location_count
  };
  rvn_hash_u64(&hash, rvn_catalog_hash(&catalog));
  hash_scripts(&hash, doc->scripts, doc->script_count);
  return rvn_hash_digest(&hash);
}

uint64_t rvn_editor_doc_content_hash(const struct rvn_editor_doc *doc)
{
  if (!doc || doc->sector_count > RVN_EDITOR_MAX_SECTORS ||
      doc->area_count > RVN_EDITOR_MAX_AREAS || doc->exit_count > RVN_EDITOR_MAX_EXITS ||
      doc->location_count > RVN_EDITOR_MAX_LOCATIONS ||
      doc->script_count > RVN_EDITOR_MAX_SCRIPTS)
    return 0;
  const struct rvn_editor_sector **sectors = malloc(RVN_EDITOR_MAX_SECTORS * sizeof *sectors);
  if (!sectors)
    return 0;
  for (uint32_t i = 0; i < doc->sector_count; ++i)
    sectors[i] = &doc->sectors[i];
  qsort(sectors, doc->sector_count, sizeof(*sectors), sector_compare);

  struct rvn_hash hash;
  rvn_hash_init(&hash);
  rvn_hash_u32(&hash, doc->sector_count);
  for (uint32_t i = 0; i < doc->sector_count; ++i) {
    rvn_hash_u32(&hash, (uint32_t)sectors[i]->level);
    rvn_hash_u32(&hash, (uint32_t)sectors[i]->sx);
    rvn_hash_u32(&hash, (uint32_t)sectors[i]->sy);
    rvn_hash_u64(&hash, rvn_map_hash(&sectors[i]->map));
  }
  free(sectors);
  if (!hash_module(&hash, doc->module) || !hash_sorted_metadata(&hash, doc))
    return 0;
  return rvn_hash_digest(&hash);
}
