/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_CAMPAIGN_H
#define RVN_SIM_CAMPAIGN_H

#include <stddef.h>
#include <stdint.h>

#include "core/core.h"
#include "fmt/save.h"
#include "sim/catalog.h"
#include "sim/combat.h"
#include "sim/item.h"
#include "sim/persist.h"
#include "sim/script.h"
#include "sim/spell.h"

#define RVN_CAMPAIGN_MAX_CHECKPOINTS 64u
#define RVN_CAMPAIGN_NAME_CAP 64u
#define RVN_CAMPAIGN_MAX_ALWAYS 64u

enum rvn_campaign_err {
    RVN_CAMPAIGN_OK = 0,
    RVN_CAMPAIGN_ERR_ARG,
    RVN_CAMPAIGN_ERR_IO,
    RVN_CAMPAIGN_ERR_DATA,
    RVN_CAMPAIGN_ERR_STATE,
    RVN_CAMPAIGN_ERR_LIMIT,
    RVN_CAMPAIGN_ERR_OOM
};

struct rvn_campaign_checkpoint {
    char name[RVN_CAMPAIGN_NAME_CAP];
    uint64_t tick, digest;
    int32_t level_id, pos_x, pos_y, pos_z;
    uint32_t var_count;
};

struct rvn_campaign_audit {
    uint32_t script_doc_count, trigger_count, cube_triggers, dialog_triggers,
        use_triggers, activate_triggers, always_triggers;
    uint32_t sav_var_count, item_type_count, location_count, area_count, exit_count;
    uint32_t area_scripts_matched, area_scripts_missing, missing_count;
    uint64_t content_digest;
};

struct rvn_campaign_dialog {
    char key[32];
    char *text;
};

/* Owns single-player campaign state across VFS data, simulation, scripts, and checkpoints. */
struct rvn_campaign {
    char module_name[RVN_CAMPAIGN_NAME_CAP];
    struct rvn_catalog catalog;
    struct rvn_script_bank scripts;
    struct rvn_script_vm vm;
    struct rvn_item_catalog items;
    struct rvn_inventory inv;
    struct rvn_combat_rules combat_rules;
    struct rvn_char_catalog chars;
    struct rvn_prog_rules prog_rules;
    struct rvn_spell_catalog spells;
    struct rvn_char_sheet sheet;
    struct rvn_combatant hero;
    struct rvn_rng rng;
    int32_t level_id;
    uint32_t attack_level;
    uint64_t sim_tick;
    int active_cube_valid;
    uint32_t active_cube_index;
    uint32_t checkpoint_count;
    struct rvn_campaign_checkpoint checkpoints[RVN_CAMPAIGN_MAX_CHECKPOINTS];
    uint32_t events_applied, teleports, dialogue_choices;
    struct rvn_campaign_dialog *dialogs;
    size_t dialog_count;
    uint8_t *paused_triggers;
    size_t paused_count;
    struct rvn_script_vm always_vms[RVN_CAMPAIGN_MAX_ALWAYS];
    uint32_t always_trig_idx[RVN_CAMPAIGN_MAX_ALWAYS];
    uint32_t always_count;
    int always_doc_index;
    struct rvn_sav retail_sav_template;
    uint8_t has_retail_sav_template;
    struct rvn_chr retail_chr_template;
    uint8_t has_retail_chr_template;
    uint8_t retail_items_source; /* 0 = none, 1 = SAV, 2 = CHR */
};

const char *rvn_campaign_strerror(enum rvn_campaign_err err);
void rvn_campaign_init(struct rvn_campaign *c, const char *module_name, uint64_t seed);
void rvn_campaign_free(struct rvn_campaign *c);
enum rvn_campaign_err rvn_campaign_capture_sav_template(struct rvn_campaign *c,
                                                        const struct rvn_sav *sav);
enum rvn_campaign_err rvn_campaign_import_sav(struct rvn_campaign *c, const struct rvn_sav *sav);
enum rvn_campaign_err rvn_campaign_export_sav(const struct rvn_campaign *c, struct rvn_sav *out);
enum rvn_campaign_err rvn_campaign_import_chr(struct rvn_campaign *c, const struct rvn_chr *chr);
enum rvn_campaign_err rvn_campaign_export_chr(const struct rvn_campaign *c, struct rvn_chr *out);
enum rvn_campaign_err rvn_campaign_load_vfs(struct rvn_campaign *c, struct rvn_vfs *module_vfs,
                                           struct rvn_vfs *res_vfs_opt, struct rvn_vfs *imagery_vfs_opt,
                                           const char *sav_path_opt);
enum rvn_campaign_err rvn_campaign_audit_content(const struct rvn_campaign *c,
                                                struct rvn_campaign_audit *out);
enum rvn_campaign_err rvn_campaign_trigger(struct rvn_campaign *c, enum rvn_script_trigger_kind kind,
                                          const char *owner_or_subject);
enum rvn_campaign_err rvn_campaign_choose(struct rvn_campaign *c, uint32_t choice_index);
enum rvn_campaign_err rvn_campaign_step(struct rvn_campaign *c, int32_t move_dx, int32_t move_dy,
                                       int32_t move_dz);
const char *rvn_campaign_dialog_text(const struct rvn_campaign *c, const char *cue);
int rvn_campaign_is_trigger_paused(const struct rvn_campaign *c, size_t trig_idx);
void rvn_campaign_set_trigger_paused(struct rvn_campaign *c, size_t trig_idx, int paused);
void rvn_campaign_sync_always_doc(struct rvn_campaign *c, int doc_index);
void rvn_campaign_sync_always_doc_filtered(struct rvn_campaign *c, int doc_index, int (*owner_ok)(void *user, const char *owner), void *owner_user);
enum rvn_campaign_err rvn_campaign_step_always(struct rvn_campaign *c, const struct rvn_script_query_ctx *ctx_opt);
enum rvn_campaign_err rvn_campaign_record_checkpoint(struct rvn_campaign *c, const char *name);
enum rvn_campaign_err rvn_campaign_to_snapshot(const struct rvn_campaign *c,
                                              struct rvn_persist_snapshot *out);
enum rvn_campaign_err rvn_campaign_from_snapshot(struct rvn_campaign *c,
                                                const struct rvn_persist_snapshot *snap);
void rvn_campaign_hash(const struct rvn_campaign *c, struct rvn_hash *h);
uint64_t rvn_campaign_digest(const struct rvn_campaign *c);

#endif
