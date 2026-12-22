/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_PERSIST_H
#define RVN_SIM_PERSIST_H
#include <stddef.h>
#include <stdint.h>
#include "core/core.h"
struct rvn_sav;
struct rvn_chr;
struct rvn_script_vm;
#define RVN_PERSIST_MAGIC 0x534E5652u
#define RVN_PERSIST_VERSION 1u
#define RVN_PERSIST_MAX_BYTES (16u * 1024u * 1024u)
#define RVN_PERSIST_MAX_ITEMS 128u
#define RVN_PERSIST_MAX_VARS 65536u
#define RVN_PERSIST_NAME_CAP 64u
enum rvn_persist_err {
    RVN_PERSIST_OK = 0,
    RVN_PERSIST_ERR_ARG,
    RVN_PERSIST_ERR_IO,
    RVN_PERSIST_ERR_FORMAT,
    RVN_PERSIST_ERR_CHECKSUM,
    RVN_PERSIST_ERR_LIMIT, RVN_PERSIST_ERR_OOM
};
struct rvn_persist_item {
    uint16_t class_id, type_id;
    uint32_t quantity;
    uint8_t equipped, slot;
    uint16_t reserved;
};
struct rvn_persist_var {
    char name[RVN_PERSIST_NAME_CAP];
    int32_t value;
};
/* Persistent simulation state, including inventory and script variables. */
struct rvn_persist_snapshot {
    uint32_t version;
    uint64_t rng_seed, sim_tick;
    char module_name[RVN_PERSIST_NAME_CAP];
    char hero_name[RVN_PERSIST_NAME_CAP];
    int32_t level_id, pos_x, pos_y, pos_z;
    uint8_t facing;
    int32_t hp, max_hp, mana, max_mana, stamina, max_stamina, xp, char_level, gold;
    int32_t stats[6], skills[11];
    uint32_t item_count;
    struct rvn_persist_item items[RVN_PERSIST_MAX_ITEMS];
    uint32_t var_count;
    struct rvn_persist_var *vars;
};
const char *rvn_persist_strerror(enum rvn_persist_err err);
void rvn_persist_snapshot_init(struct rvn_persist_snapshot *snap);
void rvn_persist_snapshot_free(struct rvn_persist_snapshot *snap);
enum rvn_persist_err rvn_persist_snapshot_set_var(struct rvn_persist_snapshot *snap, const char *name, int32_t value);
enum rvn_persist_err rvn_persist_snapshot_sync_from_vm(struct rvn_persist_snapshot *snap, const struct rvn_script_vm *vm);
enum rvn_persist_err rvn_persist_snapshot_sync_to_vm(const struct rvn_persist_snapshot *snap, struct rvn_script_vm *vm);
enum rvn_persist_err rvn_persist_snapshot_encode(const struct rvn_persist_snapshot *snap, uint8_t **out_buf, size_t *out_len);
enum rvn_persist_err rvn_persist_snapshot_decode(const uint8_t *buf, size_t len, struct rvn_persist_snapshot *out);
void rvn_persist_snapshot_hash(const struct rvn_persist_snapshot *snap, struct rvn_hash *h);
uint64_t rvn_persist_snapshot_digest(const struct rvn_persist_snapshot *snap);
enum rvn_persist_err rvn_persist_sav_load_file(const char *path, struct rvn_sav *out);
enum rvn_persist_err rvn_persist_sav_save_file(const char *path, const struct rvn_sav *sav);
enum rvn_persist_err rvn_persist_chr_load_file(const char *path, struct rvn_chr *out);
enum rvn_persist_err rvn_persist_chr_save_file(const char *path, const struct rvn_chr *chr);
enum rvn_persist_err rvn_persist_snapshot_load_file(const char *path, struct rvn_persist_snapshot *out);
enum rvn_persist_err rvn_persist_snapshot_save_file(const char *path, const struct rvn_persist_snapshot *snap);
#endif
