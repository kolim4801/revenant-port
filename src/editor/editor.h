/* SPDX-License-Identifier: GPL-3.0-or-later */
/* editor: Editable level document, selection/commands, validation, writing and isolated play tests (MASTER-PLAN §6). */
#ifndef RVN_EDITOR_H
#define RVN_EDITOR_H

/* Component identity — one per src/ module (family convention swat3-port L0-1). */
const char *rvn_editor_component(void);

#include <stddef.h>
#include <stdint.h>

#include "fmt/map.h"
#include "sim/catalog.h"
#include "sim/endless.h"
#include "sim/mp.h"
#include "sim/script.h"

struct rvn_vfs;
struct rvn_catalog;
struct rvn_world;
struct rvn_sim;

#define RVN_EDITOR_MAX_SECTORS 256u
#define RVN_EDITOR_MAX_HISTORY 256u
#define RVN_EDITOR_MAX_AREAS 256u
#define RVN_EDITOR_MAX_EXITS 512u
#define RVN_EDITOR_MAX_LOCATIONS 256u
#define RVN_EDITOR_MAX_SCRIPTS 32u
#define RVN_EDITOR_SCRIPT_NAME_CAP 64u
#define RVN_EDITOR_SCRIPT_MAX_BYTES 131072u

enum rvn_editor_err {
  RVN_EDITOR_OK = 0,
  RVN_EDITOR_ERR_ARG,
  RVN_EDITOR_ERR_IO,
  RVN_EDITOR_ERR_FORMAT,
  RVN_EDITOR_ERR_NOT_FOUND,
  RVN_EDITOR_ERR_READONLY,
  RVN_EDITOR_ERR_LIMIT,
  RVN_EDITOR_ERR_OOM,
  RVN_EDITOR_ERR_EMPTY_STACK
};

struct rvn_editor_sector {
  int32_t level, sx, sy;
  uint8_t dirty, read_only;
  struct rvn_map_sector map;
  uint32_t *local_ids; /* One stable ID per record, in map.records order. */
  uint32_t local_id_cap;
};

struct rvn_editor_entity {
  uint32_t sector_idx, record_idx, local_id;
  int32_t x, y, z;
  uint32_t flags, tag, type_id;
  uint8_t class_id, is_tombstone, has_trailer, editable;
  char name[256];
};

enum rvn_editor_op_kind {
  RVN_ED_OP_PLACE = 0,
  RVN_ED_OP_MOVE,
  RVN_ED_OP_FLAGS,
  RVN_ED_OP_DELETE
};

struct rvn_editor_tx {
  enum rvn_editor_op_kind kind;
  uint32_t sector_idx, record_idx, local_id;
  int32_t old_x, old_y, old_z, new_x, new_y, new_z;
  uint32_t old_flags, new_flags;
  struct rvn_map_record saved_rec;
  uint8_t *saved_body;
  uint32_t saved_body_len;
  uint8_t prev_stub_kind;
};

struct rvn_editor_script {
  char name[RVN_EDITOR_SCRIPT_NAME_CAP];
  char *text;
  uint32_t len;
};

struct rvn_editor_doc {
  struct rvn_editor_sector *sectors;
  uint32_t sector_count, sector_cap;
  uint32_t sel_sector, sel_record;
  uint8_t has_selection;
  uint32_t next_local_id;
  struct rvn_editor_tx undo[RVN_EDITOR_MAX_HISTORY], redo[RVN_EDITOR_MAX_HISTORY];
  uint32_t undo_count, redo_count;
  struct rvn_mp_module *module;
  struct rvn_catalog_area *areas;
  uint32_t area_count, area_cap;
  struct rvn_catalog_exit *exits;
  uint32_t exit_count, exit_cap;
  struct rvn_catalog_location *locations;
  uint32_t location_count, location_cap;
  struct rvn_editor_script *scripts;
  uint32_t script_count, script_cap;
};

const char *rvn_editor_strerror(enum rvn_editor_err err);
void rvn_editor_doc_init(struct rvn_editor_doc *doc);
void rvn_editor_doc_free(struct rvn_editor_doc *doc);
/* Populate an editor document from a tileset's templates in a validated Endless pool. */
enum rvn_editor_err rvn_endless_pool_export_editor_doc(
    const struct rvn_endless_template_pool *pool, enum rvn_endless_tileset ts,
    struct rvn_editor_doc *doc, const char *mod_name);
/* Validate a directory or .rvm Endless pack, reporting deterministic hashes. */
enum rvn_editor_err rvn_editor_validate_endless_pack(
    const char *pack_path, uint64_t *out_pool_hash, uint64_t *out_manifest_digest,
    char *diag, size_t diag_cap);
/* Build and validate a clean-room Endless.rvm archive with default definitions and templates. */
enum rvn_editor_err rvn_editor_build_endless_rvm(
    const char *out_rvm_path, uint64_t *out_pool_hash, uint64_t *out_manifest_digest,
    char *diag, size_t diag_cap);
enum rvn_editor_err rvn_editor_doc_new_sector(struct rvn_editor_doc *doc,
                                              int32_t level, int32_t sx,
                                              int32_t sy, uint32_t version,
                                              uint32_t *out_sector_idx);
enum rvn_editor_err rvn_editor_doc_load_sector_vfs(
    struct rvn_editor_doc *doc, const struct rvn_vfs *vfs, const char *path,
    uint32_t *out_sector_idx);
enum rvn_editor_err rvn_editor_select(struct rvn_editor_doc *doc,
                                      uint32_t sector_idx, uint32_t record_idx);
enum rvn_editor_err rvn_editor_get_entity(const struct rvn_editor_doc *doc,
                                          uint32_t sector_idx,
                                          uint32_t record_idx,
                                          struct rvn_editor_entity *out);
enum rvn_editor_err rvn_editor_place_entity(
    struct rvn_editor_doc *doc, uint32_t sector_idx, uint8_t class_id,
    uint32_t type_id, const char *name, uint32_t flags, int32_t x, int32_t y,
    int32_t z, uint32_t *out_record_idx);
enum rvn_editor_err rvn_editor_move_entity(struct rvn_editor_doc *doc,
                                           uint32_t sector_idx,
                                           uint32_t record_idx, int32_t new_x,
                                           int32_t new_y, int32_t new_z);
enum rvn_editor_err rvn_editor_set_flags(struct rvn_editor_doc *doc,
                                         uint32_t sector_idx,
                                         uint32_t record_idx, uint32_t new_flags);
enum rvn_editor_err rvn_editor_delete_entity(struct rvn_editor_doc *doc,
                                             uint32_t sector_idx,
                                             uint32_t record_idx);
enum rvn_editor_err rvn_editor_undo(struct rvn_editor_doc *doc);
enum rvn_editor_err rvn_editor_redo(struct rvn_editor_doc *doc);
enum rvn_editor_err rvn_editor_validate(const struct rvn_editor_doc *doc,
                                        const struct rvn_catalog *catalog_opt);
enum rvn_editor_err rvn_editor_save_dir(const struct rvn_editor_doc *doc,
                                        const char *out_dir);
enum rvn_editor_err rvn_editor_playtest_snapshot(
    const struct rvn_editor_doc *doc, const char *stage_dir, int32_t level,
    uint64_t seed, struct rvn_world *out_world, struct rvn_sim *out_sim);
enum rvn_editor_err rvn_editor_duplicate_entity(
    struct rvn_editor_doc *doc, uint32_t sector_idx, uint32_t record_idx,
    int32_t dx, int32_t dy, int32_t dz, uint32_t *out_record_idx);
enum rvn_editor_err rvn_editor_set_module(struct rvn_editor_doc *doc,
                                          const struct rvn_mp_module *mod);
enum rvn_editor_err rvn_editor_set_area(struct rvn_editor_doc *doc,
                                        const struct rvn_catalog_area *area);
enum rvn_editor_err rvn_editor_remove_area(struct rvn_editor_doc *doc, const char *name);
enum rvn_editor_err rvn_editor_set_exit(struct rvn_editor_doc *doc,
                                        const struct rvn_catalog_exit *ex);
enum rvn_editor_err rvn_editor_remove_exit(struct rvn_editor_doc *doc, const char *name);
enum rvn_editor_err rvn_editor_set_location(struct rvn_editor_doc *doc,
                                            const struct rvn_catalog_location *loc);
enum rvn_editor_err rvn_editor_remove_location(struct rvn_editor_doc *doc, const char *name);
enum rvn_editor_err rvn_editor_set_script(struct rvn_editor_doc *doc, const char *name,
                                          const char *text, size_t len);
enum rvn_editor_err rvn_editor_remove_script(struct rvn_editor_doc *doc, const char *name);
/* An initialized document is replaced only on success. */
enum rvn_editor_err rvn_editor_doc_load_vfs(struct rvn_editor_doc *doc,
                                            const struct rvn_vfs *vfs);
enum rvn_editor_err rvn_editor_package_rvm(const struct rvn_editor_doc *doc,
                                           const char *out_rvm_path);
/* Saves and mounts stage_dir. Initialize owned outputs before use. */
enum rvn_editor_err rvn_editor_playtest_full(
    const struct rvn_editor_doc *doc, const char *stage_dir, int32_t level,
    uint64_t seed, struct rvn_world *out_world, struct rvn_catalog *out_cat,
    struct rvn_script_bank *out_scripts, struct rvn_sim *out_sim);
uint64_t rvn_editor_doc_hash(const struct rvn_editor_doc *doc);
uint64_t rvn_editor_doc_content_hash(const struct rvn_editor_doc *doc);

#endif /* RVN_EDITOR_H */
