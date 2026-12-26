/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_SCRIPT_H
#define RVN_SIM_SCRIPT_H

#include <stddef.h>
#include <stdint.h>

#include "core/core.h"
#include "fmt/def.h"

struct rvn_sav;
struct rvn_vfs;

/* Retail script relative-distance offset (exterior/reverse axis vs CanSee forward).
 * Matches door scripts where positive dist is outside and negative dist steps inside. */
void rvn_script_polar_offset(uint8_t face_256, int32_t dist, int32_t angle_off,
                             int32_t *out_dx, int32_t *out_dy);

#define RVN_SCRIPT_MAX_OPS_PER_TICK 256u
#define RVN_SCRIPT_FADE_TICKS 16u
#define RVN_SCRIPT_MAX_FRAMES 32u
#define RVN_SCRIPT_MAX_CHOICES 16u
#define RVN_SCRIPT_MAX_EVENTS 64u
#define RVN_SCRIPT_NAME_CAP 64u
#define RVN_SCRIPT_TEXT_CAP 128u

enum rvn_script_err {
    RVN_SCRIPT_OK = 0,
    RVN_SCRIPT_ERR_ARG,
    RVN_SCRIPT_ERR_PARSE,
    RVN_SCRIPT_ERR_NOMEM,
    RVN_SCRIPT_ERR_NOT_FOUND,
    RVN_SCRIPT_ERR_STATE,
    RVN_SCRIPT_ERR_BUDGET
};

enum rvn_script_trigger_kind {
    RVN_SCRIPT_TRIG_NONE = 0,
    RVN_SCRIPT_TRIG_CUBE,
    RVN_SCRIPT_TRIG_DIALOG,
    RVN_SCRIPT_TRIG_USE,
    RVN_SCRIPT_TRIG_ACTIVATE,
    RVN_SCRIPT_TRIG_ALWAYS
};

enum rvn_script_event_kind {
    RVN_SCRIPT_EV_NONE = 0,
    RVN_SCRIPT_EV_SAY,
    RVN_SCRIPT_EV_CHOICE,
    RVN_SCRIPT_EV_POS,
    RVN_SCRIPT_EV_STOP,
    RVN_SCRIPT_EV_STAT,
    RVN_SCRIPT_EV_TOGGLE,
    RVN_SCRIPT_EV_PLAY,
    RVN_SCRIPT_EV_PLAYMOVIE,
    RVN_SCRIPT_EV_FADE_OUT,
    RVN_SCRIPT_EV_FADE_IN,
    RVN_SCRIPT_EV_CONTROL,
    RVN_SCRIPT_EV_COMMAND,
    RVN_SCRIPT_EV_GOTO,
    RVN_SCRIPT_EV_SCROLLTO,
    RVN_SCRIPT_EV_CENTERON,
    RVN_SCRIPT_EV_PIVOT,
    RVN_SCRIPT_EV_TRY,
    RVN_SCRIPT_EV_DELETE,
    RVN_SCRIPT_EV_ADD,
    RVN_SCRIPT_EV_MOVE,
    RVN_SCRIPT_EV_COMBAT,
    RVN_SCRIPT_EV_FIGHT,
    RVN_SCRIPT_EV_INV,
    RVN_SCRIPT_EV_FADE_CHAR,
    RVN_SCRIPT_EV_STATE,
    RVN_SCRIPT_EV_MESSAGE
};

enum { RVN_SCRIPT_EVF_POLAR = 1u, RVN_SCRIPT_EVF_2D = 2u };

enum rvn_script_vm_state {
    RVN_SCRIPT_VM_IDLE = 0,
    RVN_SCRIPT_VM_RUNNING,
    RVN_SCRIPT_VM_WAIT_TICKS,
    RVN_SCRIPT_VM_WAIT_FADE,
    RVN_SCRIPT_VM_WAIT_RESPONSE,
    RVN_SCRIPT_VM_DONE,
    RVN_SCRIPT_VM_FAULT,
    RVN_SCRIPT_VM_WAIT_BUYSELL
};

struct rvn_script_trigger {
    enum rvn_script_trigger_kind kind;
    uint32_t doc_index;
    uint32_t node_index;
    char owner[RVN_SCRIPT_NAME_CAP];
    char subject[RVN_SCRIPT_NAME_CAP];
    int32_t min_x, min_y, min_z, max_x, max_y, max_z;
    int has_bounds;
};

struct rvn_script_doc {
    char name[RVN_SCRIPT_NAME_CAP];
    struct rvn_def def;
};

struct rvn_script_data_init { char name[RVN_SCRIPT_NAME_CAP]; int32_t value; };

/* Owns parsed .s documents and their trigger index. */
struct rvn_script_bank {
    struct rvn_script_doc *docs;
    size_t doc_count, doc_cap;
    struct rvn_script_trigger *triggers;
    size_t trigger_count, trigger_cap;
    struct rvn_script_data_init *data_inits;
    size_t data_init_count, data_init_cap;
};

struct rvn_script_var {
    char name[RVN_SCRIPT_NAME_CAP];
    int32_t value;
};

struct rvn_script_choice {
    char key[RVN_SCRIPT_NAME_CAP];
    char cue[RVN_SCRIPT_TEXT_CAP];
};

struct rvn_script_event {
    enum rvn_script_event_kind kind;
    char actor[RVN_SCRIPT_NAME_CAP];
    char key[RVN_SCRIPT_NAME_CAP];
    char text[RVN_SCRIPT_TEXT_CAP];
    int32_t x, y, z, value;
    uint8_t nowait, flags;
};

struct rvn_script_frame {
    uint32_t block_node, next_node;
    int took_if;
};

/* Queries simulation state during a VM tick. */
struct rvn_script_query_ctx {
    void *user;
    int (*get_item_amount)(void *user, const char *actor, const char *item_name);
    int (*get_actor_stat)(void *user, const char *actor, const char *stat_name,
                          int32_t *out_val);
    int (*get_actor_pos)(void *user, const char *actor, int32_t *x, int32_t *y, int32_t *z);
    int (*get_actor_str)(void *user, const char *actor, const char *prop, char *buf, size_t cap);
    int (*get_actor_face)(void *user, const char *actor, uint8_t *out_face_256);
};

/* Deterministic fixed-tick execution state with a borrowed script bank. */
struct rvn_script_vm {
    const struct rvn_script_bank *bank;
    enum rvn_script_vm_state state;
    enum rvn_script_err last_err;
    uint32_t active_doc, active_root, wait_ticks;
    uint8_t fade_alpha, fade_target;
    int control_enabled;
    struct rvn_script_frame frames[RVN_SCRIPT_MAX_FRAMES];
    uint32_t frame_depth;
    struct rvn_script_var *vars;
    size_t var_count, var_cap;
    struct rvn_script_choice choices[RVN_SCRIPT_MAX_CHOICES];
    uint32_t choice_count;
    int32_t selected_choice;
    struct rvn_script_event events[RVN_SCRIPT_MAX_EVENTS];
    uint32_t event_count, dropped_events;
    uint64_t ticks_executed, ops_total;
};

void rvn_script_bank_init(struct rvn_script_bank *bank);
void rvn_script_bank_free(struct rvn_script_bank *bank);
enum rvn_script_err rvn_script_bank_add_bytes(struct rvn_script_bank *bank,
                                             const char *name, const uint8_t *buf,
                                             size_t len);
enum rvn_script_err rvn_script_bank_load_vfs_prefix(struct rvn_script_bank *bank,
                                                   struct rvn_vfs *vfs, const char *prefix);
const struct rvn_script_trigger *rvn_script_bank_find_cube(
    const struct rvn_script_bank *bank, const char *subject_opt,
    int32_t x, int32_t y, int32_t z, size_t start_index, size_t *out_index);
const struct rvn_script_trigger *rvn_script_bank_find_trigger(
    const struct rvn_script_bank *bank, enum rvn_script_trigger_kind kind,
    const char *owner_or_subject, size_t start_index, size_t *out_index);
int rvn_script_bank_find_doc(const struct rvn_script_bank *bank, const char *name_or_stem);
const struct rvn_script_trigger *rvn_script_bank_find_cube_doc(
    const struct rvn_script_bank *bank, int doc_index, const char *subject_opt,
    int32_t x, int32_t y, int32_t z, size_t start_index, size_t *out_index);
const struct rvn_script_trigger *rvn_script_bank_find_trigger_doc(
    const struct rvn_script_bank *bank, int doc_index, enum rvn_script_trigger_kind kind,
    const char *owner_or_subject, size_t start_index, size_t *out_index);
int rvn_script_vm_sync_vars(struct rvn_script_vm *dst, const struct rvn_script_vm *src);
void rvn_script_bank_hash(const struct rvn_script_bank *bank, struct rvn_hash *h);
uint64_t rvn_script_bank_digest(const struct rvn_script_bank *bank);

void rvn_script_vm_init(struct rvn_script_vm *vm, const struct rvn_script_bank *bank);
enum rvn_script_err rvn_script_vm_apply_bank_defaults(struct rvn_script_vm *vm);
void rvn_script_vm_finish_buysell(struct rvn_script_vm *vm);
void rvn_script_vm_free(struct rvn_script_vm *vm);
void rvn_script_vm_clear_events(struct rvn_script_vm *vm);
enum rvn_script_err rvn_script_vm_set_var(struct rvn_script_vm *vm, const char *name,
                                         int32_t value);
int rvn_script_vm_get_var(const struct rvn_script_vm *vm, const char *name,
                          int32_t *out_value);
enum rvn_script_err rvn_script_vm_import_sav(struct rvn_script_vm *vm,
                                            const struct rvn_sav *sav);
enum rvn_script_err rvn_script_vm_export_sav(const struct rvn_script_vm *vm,
                                            struct rvn_sav *sav);
enum rvn_script_err rvn_script_vm_start(struct rvn_script_vm *vm,
                                       const struct rvn_script_trigger *trig);
enum rvn_script_err rvn_script_vm_step(struct rvn_script_vm *vm,
                                      const struct rvn_script_query_ctx *ctx_opt);
enum rvn_script_err rvn_script_vm_choose(struct rvn_script_vm *vm, uint32_t choice_index);
void rvn_script_vm_hash(const struct rvn_script_vm *vm, struct rvn_hash *h);
uint64_t rvn_script_vm_digest(const struct rvn_script_vm *vm);

#endif
