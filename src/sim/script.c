/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/script.h"
#include "fmt/def.h"
#include "fmt/save.h"
#include "vfs/vfs.h"
#include "core/core.h"
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
/* Retail Revenant.exe 0x420788/0x41f647/0x50d2b0 exterior axis, used by
 * master.s doors and town.s Portout -25 18; opposite CanSee's forward vector. */
static int32_t clamp_i32_d(double v) {
    v = rint(v);
    if (v <= (double)INT32_MIN) return INT32_MIN;
    if (v >= (double)INT32_MAX) return INT32_MAX;
    return (int32_t)v;
}
void rvn_script_polar_offset(uint8_t face_256, int32_t dist, int32_t angle_off,
                             int32_t *out_dx, int32_t *out_dy) {
    const double k = 6.28318530717958647692 / 256.0;
    const double ang = ((double)face_256 + (double)angle_off) * k;
    if (out_dx) *out_dx = clamp_i32_d((double)dist * sin(ang + 127.0 * k));
    if (out_dy) *out_dy = clamp_i32_d((double)dist * cos(ang));
}
static int fold_ascii(int c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }
static int eq_ci(const char *a, const char *b) {
    while (*a && fold_ascii(*a) == fold_ascii(*b)) { ++a; ++b; }
    return fold_ascii(*a) == fold_ascii(*b);
}
static int ends_with_ci(const char *s, const char *suffix) {
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && eq_ci(s + n - m, suffix);
}
static void copy_str(char *dst, size_t cap, const char *s) {
    size_t n = strlen(s);
    if (n >= cap) n = cap - 1;
    memcpy(dst, s, n); dst[n] = '\0';
}
static void strip_quotes(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= 2 && ((src[0] == 34 && src[n-1] == 34) || (src[0] == 39 && src[n-1] == 39))) { ++src; n -= 2; }
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n); dst[n] = 0;
}
static void hash_str(struct rvn_hash *h, const char *s) {
    size_t n = strlen(s);
    rvn_hash_u32(h, (uint32_t)n);
    rvn_hash_bytes(h, s, n);
}
static int parse_i32(const char *s, int32_t *out) {
    char *end;
    long long value = strtoll(s, &end, 10);
    if (end == s || *end) return 0;
    if (value < INT32_MIN || value > INT32_MAX) return -1;
    *out = (int32_t)value; return 1;
}
static int grow_buf(void **ptr, size_t *cap, size_t elem_size, size_t need) {
    if (need <= *cap) return 1;
    size_t max = SIZE_MAX / elem_size;
    if (need > max) return 0;
    size_t next = *cap <= max / 2 ? *cap * 2 : max;
    if (next < need) next = need;
    void *p = realloc(*ptr, next * elem_size);
    if (!p) return 0;
    *ptr = p; *cap = next;
    return 1;
}
static enum rvn_script_err parse_cube_bounds(const struct rvn_def *d, uint32_t blk, struct rvn_script_trigger *t) {
    const struct rvn_def_node *n = &d->nodes[blk];
    int32_t v[6], val;
    unsigned count = 0;
    for (uint32_t j = 1; j < n->tok_count; ++j) {
        const char *s = rvn_def_tok_text(d, n->first_tok + j);
        if (!strcmp(s, ",")) continue;
        int parsed = parse_i32(s, &val);
        if (!parsed && !count && !t->subject[0]) {
            if (strlen(s) >= sizeof t->subject) return RVN_SCRIPT_ERR_PARSE;
            copy_str(t->subject, sizeof t->subject, s);
            continue;
        }
        if (parsed != 1 || count == 6) return RVN_SCRIPT_ERR_PARSE;
        v[count++] = val;
    }
    if (count != 6) return RVN_SCRIPT_ERR_PARSE;
    int32_t *lo[] = {&t->min_x, &t->min_y, &t->min_z}, *hi[] = {&t->max_x, &t->max_y, &t->max_z};
    for (unsigned j = 0; j < 3; ++j) { *lo[j] = v[j] < v[j+3] ? v[j] : v[j+3]; *hi[j] = v[j] > v[j+3] ? v[j] : v[j+3]; }
    t->has_bounds = 1; return RVN_SCRIPT_OK;
}
static enum rvn_script_err index_block_triggers(struct rvn_script_bank *bank, uint32_t doc_idx, const struct rvn_def *d, uint32_t blk, const char *owner) {
    static const char *const names[] = {"CUBE", "DIALOG", "USE", "ACTIVATE", "ALWAYS"};
    for (uint32_t i = d->nodes[blk].first_child; i && i < d->node_count; i = d->nodes[i].next_sibling) {
        const struct rvn_def_node *n = &d->nodes[i];
        if (n->kind != RVN_DEF_NODE_BLOCK || !n->tok_count) continue;
        const char *key = rvn_def_tok_text(d, n->first_tok);
        if (eq_ci(key, "OBJECT") && n->tok_count >= 2) {
            const char *obj = rvn_def_tok_text(d, n->first_tok + 1);
            if (strlen(obj) >= RVN_SCRIPT_NAME_CAP) return RVN_SCRIPT_ERR_PARSE;
            enum rvn_script_err err = index_block_triggers(bank, doc_idx, d, i, obj);
            if (err) return err;
            continue;
        }
        if (eq_ci(key, "DATA")) {
            for (uint32_t c = n->first_child; c && c < d->node_count; c = d->nodes[c].next_sibling) {
                const struct rvn_def_node *s = &d->nodes[c];
                if (s->kind != RVN_DEF_NODE_STMT || !s->tok_count || !eq_ci(rvn_def_tok_text(d, s->first_tok), "NUMBER")) continue;
                if (s->tok_count < 3) return RVN_SCRIPT_ERR_PARSE;
                const char *raw = rvn_def_tok_text(d, s->first_tok + 1);
                size_t len = strlen(raw);
                if (len >= 2 && ((raw[0] == 34 && raw[len-1] == 34) || (raw[0] == 39 && raw[len-1] == 39))) len -= 2;
                if (!len || len >= RVN_SCRIPT_NAME_CAP) return RVN_SCRIPT_ERR_PARSE;
                struct rvn_script_data_init init = {0};
                char value[64];
                strip_quotes(init.name, sizeof init.name, raw);
                strip_quotes(value, sizeof value, rvn_def_tok_text(d, s->first_tok + 2));
                if (parse_i32(value, &init.value) != 1) return RVN_SCRIPT_ERR_PARSE;
                void *p = bank->data_inits;
                if (!grow_buf(&p, &bank->data_init_cap, sizeof init, bank->data_init_count + 1)) return RVN_SCRIPT_ERR_NOMEM;
                bank->data_inits = p; bank->data_inits[bank->data_init_count++] = init;
            }
            continue;
        }
        unsigned j = 0;
        while (j < sizeof names / sizeof *names && !eq_ci(key, names[j])) ++j;
        if (j == sizeof names / sizeof *names) continue;
        struct rvn_script_trigger t = {.kind = RVN_SCRIPT_TRIG_CUBE + j, .doc_index = doc_idx, .node_index = i};
        if (strlen(owner) >= sizeof t.owner) return RVN_SCRIPT_ERR_PARSE;
        copy_str(t.owner, sizeof t.owner, owner);
        if (j == 0) { enum rvn_script_err err = parse_cube_bounds(d, i, &t); if (err) return err; }
        else if (n->tok_count >= 2) {
            const char *subj = rvn_def_tok_text(d, n->first_tok + 1);
            if (strlen(subj) >= sizeof t.subject) return RVN_SCRIPT_ERR_PARSE;
            copy_str(t.subject, sizeof t.subject, subj);
        }
        void *p = bank->triggers;
        if (!grow_buf(&p, &bank->trigger_cap, sizeof t, bank->trigger_count + 1)) return RVN_SCRIPT_ERR_NOMEM;
        bank->triggers = p; bank->triggers[bank->trigger_count++] = t;
    }
    return RVN_SCRIPT_OK;
}
void rvn_script_bank_init(struct rvn_script_bank *bank) {
    if (bank) *bank = (struct rvn_script_bank){0};
}
void rvn_script_bank_free(struct rvn_script_bank *bank) {
    if (!bank) return;
    for (size_t i = 0; i < bank->doc_count; ++i) rvn_def_free(&bank->docs[i].def);
    free(bank->docs); free(bank->triggers); free(bank->data_inits); rvn_script_bank_init(bank);
}
enum rvn_script_err rvn_script_bank_add_bytes(struct rvn_script_bank *bank, const char *name, const uint8_t *buf, size_t len) {
    if (!bank || !name || !buf || !len || len > RVN_DEF_MAX_BYTES || bank->doc_count >= UINT32_MAX) return RVN_SCRIPT_ERR_ARG;
    struct rvn_script_doc doc;
    rvn_def_init(&doc.def);
    size_t old_count = bank->trigger_count, old_data_count = bank->data_init_count;
    enum rvn_script_err err = RVN_SCRIPT_ERR_PARSE;
    if (rvn_def_parse(buf, len, RVN_DEF_F_EOL_QUOTES | RVN_DEF_F_LINE_CONT, &doc.def) == RVN_DEF_OK && doc.def.node_count) {
        for (size_t ni = 0; ni < doc.def.node_count; ++ni) {
            const struct rvn_def_node *n = &doc.def.nodes[ni];
            if (n->kind == RVN_DEF_NODE_STMT && n->tok_count >= 2 &&
                eq_ci(rvn_def_tok_text(&doc.def, n->first_tok), "Choice") &&
                strlen(rvn_def_tok_text(&doc.def, n->first_tok + 1)) >= RVN_SCRIPT_NAME_CAP) {
                rvn_def_free(&doc.def);
                return RVN_SCRIPT_ERR_PARSE;
            }
        }
        void *p = bank->docs;
        err = RVN_SCRIPT_ERR_NOMEM;
        if (grow_buf(&p, &bank->doc_cap, sizeof doc, bank->doc_count + 1)) {
            bank->docs = p;
            err = index_block_triggers(bank, (uint32_t)bank->doc_count, &doc.def, 0, "");
            if (!err) { copy_str(doc.name, sizeof doc.name, name); bank->docs[bank->doc_count++] = doc; return RVN_SCRIPT_OK; }
        }
    }
    bank->trigger_count = old_count; bank->data_init_count = old_data_count; rvn_def_free(&doc.def); return err;
}

static int cmp_path_ptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

enum rvn_script_err rvn_script_bank_load_vfs_prefix(struct rvn_script_bank *bank, struct rvn_vfs *vfs, const char *prefix) {
    if (!bank || !vfs) return RVN_SCRIPT_ERR_ARG;
    const size_t old_docs = bank->doc_count;
    const size_t old_triggers = bank->trigger_count;
    const size_t old_data_count = bank->data_init_count;
    struct rvn_vfs_entry_info *entries = NULL;
    const char **paths = NULL;
    size_t count = 0, matched = 0;
    enum rvn_vfs_err status = rvn_vfs_list(vfs, prefix ? prefix : "", &entries, &count);
    enum rvn_script_err err = RVN_SCRIPT_ERR_NOT_FOUND;
    if (status != RVN_VFS_OK) goto vfs_error;
    if (!count) goto done;
    err = RVN_SCRIPT_ERR_NOMEM;
    if (count > SIZE_MAX / sizeof *paths || !(paths = malloc(count * sizeof *paths))) goto done;
    for (size_t i = 0; i < count; ++i)
        if (ends_with_ci(entries[i].path, ".s")) paths[matched++] = entries[i].path;
    err = RVN_SCRIPT_ERR_NOT_FOUND;
    if (!matched) goto done;
    qsort(paths, matched, sizeof *paths, cmp_path_ptr);
    for (size_t i = 0; i < matched; ++i) {
        uint8_t *buf = NULL;
        size_t len = 0;
        status = rvn_vfs_read(vfs, paths[i], RVN_DEF_MAX_BYTES, &buf, &len);
        if (status == RVN_VFS_OK) err = rvn_script_bank_add_bytes(bank, paths[i], buf, len);
        free(buf);
        if (status != RVN_VFS_OK) goto vfs_error;
        if (err != RVN_SCRIPT_OK) goto done;
    }
    goto done;
vfs_error:
    err = status == RVN_VFS_ERR_OOM ? RVN_SCRIPT_ERR_NOMEM :
          status == RVN_VFS_ERR_NOT_FOUND ? RVN_SCRIPT_ERR_NOT_FOUND : RVN_SCRIPT_ERR_PARSE;
done:
    if (err != RVN_SCRIPT_OK) {
        for (size_t i = old_docs; i < bank->doc_count; ++i)
            rvn_def_free(&bank->docs[i].def);
        bank->doc_count = old_docs;
        bank->trigger_count = old_triggers;
        bank->data_init_count = old_data_count;
    }
    free(paths);
    free(entries);
    return err;
}

int rvn_script_bank_find_doc(const struct rvn_script_bank *bank, const char *name_or_stem) {
    if (!bank || !name_or_stem) return -1;
    const char *sa = name_or_stem;
    for (const char *p = name_or_stem; *p; ++p) {
        if (*p == '/' || *p == '\\') sa = p + 1;
    }
    size_t la = strlen(sa);
    if (la >= 2 && sa[la - 2] == '.' && (sa[la - 1] == 's' || sa[la - 1] == 'S')) la -= 2;
    for (size_t i = 0; i < bank->doc_count; ++i) {
        const char *sb = bank->docs[i].name;
        for (const char *p = sb; *p; ++p) {
            if (*p == '/' || *p == '\\') sb = p + 1;
        }
        size_t lb = strlen(sb);
        if (lb >= 2 && sb[lb - 2] == '.' && (sb[lb - 1] == 's' || sb[lb - 1] == 'S')) lb -= 2;
        if (la != lb) continue;
        size_t k = 0;
        for (; k < la; ++k) {
            char ca = sa[k], cb = sb[k];
            if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
            if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
            if (ca != cb) break;
        }
        if (k == la) return (int)i;
    }
    return -1;
}

const struct rvn_script_trigger *rvn_script_bank_find_cube_doc(const struct rvn_script_bank *bank, int doc_index,
    const char *subject_opt, int32_t x, int32_t y, int32_t z, size_t start_index, size_t *out_index) {
    for (size_t i = start_index; bank && i < bank->trigger_count; ++i) {
        const struct rvn_script_trigger *t = &bank->triggers[i];
        if (doc_index >= 0 && t->doc_index != (uint32_t)doc_index) continue;
        if (t->kind != RVN_SCRIPT_TRIG_CUBE || !t->has_bounds ||
            (subject_opt && *subject_opt && *t->subject && !eq_ci(t->subject, subject_opt)) ||
            x < t->min_x || x > t->max_x || y < t->min_y || y > t->max_y || z < t->min_z || z > t->max_z) continue;
        if (out_index) *out_index = i;
        return t;
    }
    return NULL;
}

const struct rvn_script_trigger *rvn_script_bank_find_cube(const struct rvn_script_bank *bank, const char *subject_opt,
    int32_t x, int32_t y, int32_t z, size_t start_index, size_t *out_index) {
    return rvn_script_bank_find_cube_doc(bank, -1, subject_opt, x, y, z, start_index, out_index);
}

const struct rvn_script_trigger *rvn_script_bank_find_trigger_doc(const struct rvn_script_bank *bank, int doc_index,
    enum rvn_script_trigger_kind kind, const char *owner_or_subject, size_t start_index, size_t *out_index) {
    for (size_t i = start_index; bank && i < bank->trigger_count; ++i) {
        const struct rvn_script_trigger *t = &bank->triggers[i];
        if (doc_index >= 0 && t->doc_index != (uint32_t)doc_index) continue;
        if (t->kind != kind || (owner_or_subject && *owner_or_subject &&
            !eq_ci(t->owner, owner_or_subject) && !eq_ci(t->subject, owner_or_subject))) continue;
        if (out_index) *out_index = i;
        return t;
    }
    return NULL;
}

const struct rvn_script_trigger *rvn_script_bank_find_trigger(const struct rvn_script_bank *bank,
    enum rvn_script_trigger_kind kind, const char *owner_or_subject, size_t start_index, size_t *out_index) {
    return rvn_script_bank_find_trigger_doc(bank, -1, kind, owner_or_subject, start_index, out_index);
}

void rvn_script_bank_hash(const struct rvn_script_bank *bank, struct rvn_hash *h) {
    if (!bank || !h) return;
    rvn_hash_u64(h, bank->doc_count);
    for (size_t i = 0; i < bank->doc_count; ++i) {
        const struct rvn_def *d = &bank->docs[i].def;
        hash_str(h, bank->docs[i].name);
        rvn_hash_u64(h, d->node_count);
        for (size_t j = 0; j < d->node_count; ++j) {
            const struct rvn_def_node *nd = &d->nodes[j];
            rvn_hash_u32(h, (uint32_t)nd->kind);
            rvn_hash_u32(h, nd->first_child);
            rvn_hash_u32(h, nd->next_sibling);
            rvn_hash_u32(h, nd->tok_count);
            for (uint32_t k = 0; k < nd->tok_count; ++k)
                hash_str(h, rvn_def_tok_text(d, nd->first_tok + k));
        }
    }
    rvn_hash_u64(h, bank->trigger_count);
    for (size_t i = 0; i < bank->trigger_count; ++i) {
        const struct rvn_script_trigger *t = &bank->triggers[i];
        rvn_hash_u32(h, t->kind); rvn_hash_u32(h, t->doc_index); rvn_hash_u32(h, t->node_index);
        hash_str(h, t->owner); hash_str(h, t->subject);
        rvn_hash_u32(h, (uint32_t)t->min_x); rvn_hash_u32(h, (uint32_t)t->min_y); rvn_hash_u32(h, (uint32_t)t->min_z);
        rvn_hash_u32(h, (uint32_t)t->max_x); rvn_hash_u32(h, (uint32_t)t->max_y); rvn_hash_u32(h, (uint32_t)t->max_z);
        rvn_hash_u32(h, t->has_bounds);
    }
}
uint64_t rvn_script_bank_digest(const struct rvn_script_bank *bank) {
    struct rvn_hash h; rvn_hash_init(&h); rvn_script_bank_hash(bank, &h); return rvn_hash_digest(&h);
}
void rvn_script_vm_init(struct rvn_script_vm *vm, const struct rvn_script_bank *bank) {
    if (!vm) return;
    memset(vm, 0, sizeof(*vm));
    vm->bank = bank;
    vm->control_enabled = 1;
    vm->selected_choice = -1;
}
void rvn_script_vm_free(struct rvn_script_vm *vm) {
    if (!vm) return;
    free(vm->vars);
    memset(vm, 0, sizeof(*vm));
}
void rvn_script_vm_clear_events(struct rvn_script_vm *vm) {
    if (vm) { vm->event_count = 0; vm->dropped_events = 0; }
}
enum rvn_script_err rvn_script_vm_set_var(struct rvn_script_vm *vm, const char *name, int32_t value) {
    if (!vm || !name || !*name || strlen(name) >= RVN_SCRIPT_NAME_CAP) return RVN_SCRIPT_ERR_ARG;
    char key[RVN_SCRIPT_NAME_CAP] = {0};
    copy_str(key, sizeof(key), name);
    for (size_t i = 0; i < vm->var_count; ++i) {
        if (eq_ci(vm->vars[i].name, key)) { vm->vars[i].value = value; return RVN_SCRIPT_OK; }
    }
    void *p = vm->vars;
    if (!grow_buf(&p, &vm->var_cap, sizeof(*vm->vars), vm->var_count + 1))
        return RVN_SCRIPT_ERR_NOMEM;
    vm->vars = p;
    struct rvn_script_var *var = &vm->vars[vm->var_count++];
    memcpy(var->name, key, sizeof(key));
    var->value = value;
    return RVN_SCRIPT_OK;
}
int rvn_script_vm_get_var(const struct rvn_script_vm *vm, const char *name, int32_t *out_value) {
    if (!vm || !name || !*name || strlen(name) >= RVN_SCRIPT_NAME_CAP) return 0;
    for (size_t i = 0; i < vm->var_count; ++i) {
        if (!eq_ci(vm->vars[i].name, name)) continue;
        if (out_value) *out_value = vm->vars[i].value;
        return 1;
    }
    return 0;
}
enum rvn_script_err rvn_script_vm_apply_bank_defaults(struct rvn_script_vm *vm) {
    if (!vm || !vm->bank) return RVN_SCRIPT_ERR_ARG;
    for (size_t i = 0; i < vm->bank->data_init_count; ++i) {
        const struct rvn_script_data_init *d = &vm->bank->data_inits[i];
        if (!rvn_script_vm_get_var(vm, d->name, NULL)) {
            enum rvn_script_err err = rvn_script_vm_set_var(vm, d->name, d->value);
            if (err) return err;
        }
    }
    return RVN_SCRIPT_OK;
}
void rvn_script_vm_finish_buysell(struct rvn_script_vm *vm) {
    if (vm && vm->state == RVN_SCRIPT_VM_WAIT_BUYSELL) vm->state = RVN_SCRIPT_VM_RUNNING;
}
int rvn_script_vm_sync_vars(struct rvn_script_vm *dst, const struct rvn_script_vm *src) {
    if (!dst || !src) return -1;
    for (size_t i = 0; i < src->var_count; ++i) {
        if (rvn_script_vm_set_var(dst, src->vars[i].name, src->vars[i].value) != RVN_SCRIPT_OK)
            return -1;
    }
    return 0;
}
enum rvn_script_err rvn_script_vm_import_sav(struct rvn_script_vm *vm, const struct rvn_sav *sav) {
    if (!vm || !sav || sav->var_count > RVN_SAV_MAX_VARS || (sav->var_count && !sav->vars)) return RVN_SCRIPT_ERR_ARG;
    struct rvn_script_var *vars = sav->var_count ? calloc(sav->var_count, sizeof(*vars)) : NULL;
    if (sav->var_count && !vars) return RVN_SCRIPT_ERR_NOMEM;
    size_t out_count = 0;
    for (size_t i = 0; i < sav->var_count; ++i) {
        const char *end = memchr(sav->vars[i].name, '\0', sizeof sav->vars[i].name);
        size_t n = end ? (size_t)(end - sav->vars[i].name) : 0;
        if (n == 0 || n >= RVN_SCRIPT_NAME_CAP) {
            free(vars);
            return RVN_SCRIPT_ERR_ARG;
        }
        size_t prior = 0;
        while (prior < out_count && !eq_ci(vars[prior].name, sav->vars[i].name)) ++prior;
        if (prior < out_count) continue;
        memcpy(vars[out_count].name, sav->vars[i].name, n + 1);
        vars[out_count++].value = sav->vars[i].value;
    }
    free(vm->vars); vm->vars = vars; vm->var_count = out_count; vm->var_cap = sav->var_count;
    return RVN_SCRIPT_OK;
}
enum rvn_script_err rvn_script_vm_export_sav(const struct rvn_script_vm *vm, struct rvn_sav *sav) {
    if (!vm || !sav || sav->var_count > RVN_SAV_MAX_VARS || (sav->var_count && !sav->vars)) return RVN_SCRIPT_ERR_ARG;
    size_t count = sav->var_count;
    for (size_t j = 0; j < count; ++j) {
        const char *end = memchr(sav->vars[j].name, '\0', sizeof sav->vars[j].name);
        if (!end || end == sav->vars[j].name) return RVN_SCRIPT_ERR_ARG;
    }
    size_t add = 0;
    for (size_t i = 0; i < vm->var_count; ++i) {
        const char *name = vm->vars[i].name;
        size_t j = 0;
        while (j < count && !eq_ci(sav->vars[j].name, name)) ++j;
        if (j < count) continue;
        j = 0;
        while (j < i && !eq_ci(vm->vars[j].name, name)) ++j;
        if (j == i) ++add;
    }
    if (add > RVN_SAV_MAX_VARS || count > RVN_SAV_MAX_VARS - add)
        return RVN_SCRIPT_ERR_NOMEM;
    size_t cap = count + add;
    struct rvn_sav_var *vars = cap ? calloc(cap, sizeof(*vars)) : NULL;
    if (cap && !vars) return RVN_SCRIPT_ERR_NOMEM;
    if (count) memcpy(vars, sav->vars, count * sizeof(*vars));
    for (size_t i = 0; i < vm->var_count; ++i) {
        const struct rvn_script_var *var = &vm->vars[i];
        int matched = 0;
        for (size_t j = 0; j < count; ++j) {
            if (!eq_ci(vars[j].name, var->name)) continue;
            vars[j].value = var->value;
            matched = 1;
        }
        if (matched) continue;
        vars[count].name_len = (uint8_t)strlen(var->name);
        copy_str(vars[count].name, sizeof(vars[count].name), var->name);
        vars[count++].value = var->value;
    }
    free(sav->vars); sav->vars = vars; sav->var_count = (uint32_t)count;
    return RVN_SCRIPT_OK;
}
void rvn_script_vm_hash(const struct rvn_script_vm *vm, struct rvn_hash *h) {
    if (!vm || !h) return;
    rvn_hash_u32(h, vm->state); rvn_hash_u32(h, vm->last_err);
    rvn_hash_u32(h, vm->active_doc); rvn_hash_u32(h, vm->active_root);
    rvn_hash_u32(h, vm->wait_ticks); rvn_hash_u32(h, vm->fade_alpha);
    rvn_hash_u32(h, vm->fade_target); rvn_hash_u32(h, vm->control_enabled);
    rvn_hash_u32(h, vm->frame_depth);
    for (uint32_t i = 0; i < vm->frame_depth; ++i) {
        rvn_hash_u32(h, vm->frames[i].block_node);
        rvn_hash_u32(h, vm->frames[i].next_node);
        rvn_hash_u32(h, vm->frames[i].took_if);
    }
    rvn_hash_u32(h, vm->var_count);
    for (size_t i = 0; i < vm->var_count; ++i) {
        hash_str(h, vm->vars[i].name); rvn_hash_u32(h, vm->vars[i].value);
    }
    rvn_hash_u32(h, vm->choice_count);
    for (size_t i = 0; i < vm->choice_count; ++i) {
        hash_str(h, vm->choices[i].key); hash_str(h, vm->choices[i].cue);
    }
    rvn_hash_u32(h, vm->selected_choice); rvn_hash_u32(h, vm->event_count);
    rvn_hash_u32(h, vm->dropped_events);
    for (size_t i = 0; i < vm->event_count; ++i) {
        const struct rvn_script_event *ev = &vm->events[i];
        rvn_hash_u32(h, ev->kind); rvn_hash_u32(h, ev->flags); hash_str(h, ev->actor);
        hash_str(h, ev->key); hash_str(h, ev->text);
        rvn_hash_u32(h, ev->x); rvn_hash_u32(h, ev->y);
        rvn_hash_u32(h, ev->z); rvn_hash_u32(h, ev->value);
    }
    rvn_hash_u64(h, vm->ticks_executed); rvn_hash_u64(h, vm->ops_total);
}
uint64_t rvn_script_vm_digest(const struct rvn_script_vm *vm) {
    struct rvn_hash h;
    rvn_hash_init(&h);
    rvn_script_vm_hash(vm, &h);
    return rvn_hash_digest(&h);
}
static void push_event(struct rvn_script_vm *vm, const struct rvn_script_event *ev) {
    if (vm->event_count < RVN_SCRIPT_MAX_EVENTS) vm->events[vm->event_count++] = *ev;
    else ++vm->dropped_events;
}
static const char *find_active_owner(const struct rvn_script_vm *vm) {
    if (vm->bank) for (size_t i = 0; i < vm->bank->trigger_count; ++i)
        if (vm->bank->triggers[i].doc_index == vm->active_doc &&
            vm->bank->triggers[i].node_index == vm->active_root)
            return vm->bank->triggers[i].owner;
    return "";
}
static int match_label_node(const struct rvn_def *d, uint32_t node_idx, const char *label) {
    const struct rvn_def_node *node = &d->nodes[node_idx];
    if (node->kind != RVN_DEF_NODE_STMT || !node->tok_count) return 0;
    const char *first = rvn_def_tok_text(d, node->first_tok);
    return first && first[0] == ':' &&
           ((node->tok_count == 1 && eq_ci(first + 1, label)) ||
            (node->tok_count == 2 && !first[1] && eq_ci(rvn_def_tok_text(d, node->first_tok + 1), label)));
}
static int find_label_path(const struct rvn_def *d, uint32_t blk, const char *label,
                           struct rvn_script_frame *frames, uint32_t depth, uint32_t *out_depth) {
    if (depth >= RVN_SCRIPT_MAX_FRAMES || blk >= d->node_count) return 0;
    for (uint32_t c = d->nodes[blk].first_child; c && c < d->node_count; c = d->nodes[c].next_sibling) {
        frames[depth] = (struct rvn_script_frame){blk, d->nodes[c].next_sibling, 0};
        if (match_label_node(d, c, label)) { *out_depth = depth + 1; return 1; }
        if (d->nodes[c].kind == RVN_DEF_NODE_BLOCK) {
            frames[depth].took_if = d->nodes[c].tok_count > 0 &&
                eq_ci(rvn_def_tok_text(d, d->nodes[c].first_tok), "IF");
            if (find_label_path(d, c, label, frames, depth + 1, out_depth)) return 1;
        }
    }
    return 0;
}

static const char *resolve_actor(const struct rvn_script_vm *vm, const char *s) {
    const char *owner = eq_ci(s, "THIS") ? find_active_owner(vm) : "";
    return owner[0] ? owner : s;
}
static int32_t parse_val(const struct rvn_script_vm *vm, const char *s) {
    int32_t v = 0;
    if (parse_i32(s, &v) != 1) { v = 0; rvn_script_vm_get_var(vm, s, &v); }
    return v;
}
static int eval_value(const struct rvn_script_vm *vm, const struct rvn_def *d,
                      uint32_t first, uint32_t end, const struct rvn_script_query_ctx *ctx,
                      int32_t *out) {
    if (first >= end) return 0;
    const char *s = rvn_def_tok_text(d, first);
    *out = 0;
    if (first + 1 == end) { *out = parse_val(vm, s); return 1; }
    if (first + 2 >= end || strcmp(rvn_def_tok_text(d, first + 1), ".")) return 0;
    const char *actor = resolve_actor(vm, s), *method = rvn_def_tok_text(d, first + 2);
    const char *arg = first + 3 < end ? rvn_def_tok_text(d, first + 3) : "";
    char clean[RVN_SCRIPT_TEXT_CAP]; strip_quotes(clean, sizeof clean, arg);
    if (eq_ci(method, "GETITEMAMOUNT")) {
        if (ctx && ctx->get_item_amount) *out = ctx->get_item_amount(ctx->user, actor, clean);
        return 1;
    }
    if (eq_ci(method, "FACE")) {
        uint8_t face = 0;
        if (!ctx || !ctx->get_actor_face || !ctx->get_actor_face(ctx->user, actor, &face)) return 0;
        *out = face; return 1;
    }
    if (eq_ci(method, "POSITION") && first + 5 == end && !strcmp(arg, ".")) {
        int32_t x, y, z;
        if (!ctx || !ctx->get_actor_pos || !ctx->get_actor_pos(ctx->user, actor, &x, &y, &z)) return 0;
        const char *axis = rvn_def_tok_text(d, first + 4);
        if (eq_ci(axis, "X")) *out = x; else if (eq_ci(axis, "Y")) *out = y;
        else if (eq_ci(axis, "Z")) *out = z; else return 0;
        return 1;
    }
    if (eq_ci(method, "ISATRELATIVEPOSITION") || eq_ci(method, "ISATRELATIVEDISTANCE") ||
        eq_ci(method, "ISOUTSIDE") || eq_ci(method, "GETDISTANCE") || eq_ci(method, "GETDIST")) {
        int32_t ax, ay, az, bx, by, bz;
        if (!ctx || !ctx->get_actor_pos || first + 3 >= end ||
            !ctx->get_actor_pos(ctx->user, actor, &ax, &ay, &az) ||
            !ctx->get_actor_pos(ctx->user, resolve_actor(vm, clean), &bx, &by, &bz)) return 0;
        double dx = (double)ax - bx, dy = (double)ay - by;
        if (eq_ci(method, "GETDISTANCE") || eq_ci(method, "GETDIST")) {
            double dz = (double)az - bz, dist = sqrt(dx * dx + dy * dy + dz * dz);
            *out = dist >= INT32_MAX ? INT32_MAX : (int32_t)dist; return 1;
        }
        if (eq_ci(method, "ISATRELATIVEPOSITION")) {
            if (first + 5 >= end) return 0;
            dx -= parse_val(vm, rvn_def_tok_text(d, first + 4));
            dy -= parse_val(vm, rvn_def_tok_text(d, first + 5));
            *out = fabs(dx) <= 64 && fabs(dy) <= 64; return 1;
        }
        uint8_t face = 0;
        const char *facing = eq_ci(method, "ISOUTSIDE") ? actor : resolve_actor(vm, clean);
        if (!ctx->get_actor_face || !ctx->get_actor_face(ctx->user, facing, &face)) return 0;
        const double k = 6.2831853071795864769 / 256.0;
        if (eq_ci(method, "ISOUTSIDE")) {
            *out = -dx * sin((face + 127) * k) - dy * cos(face * k) >= 0; return 1;
        }
        if (first + 5 >= end) return 0;
        int32_t dist = parse_val(vm, rvn_def_tok_text(d, first + 4));
        int32_t off = parse_val(vm, rvn_def_tok_text(d, first + 5));
        int32_t offset_x, offset_y;
        rvn_script_polar_offset(face, dist, off, &offset_x, &offset_y);
        dx -= offset_x; dy -= offset_y;
        *out = fabs(dx) <= 64 && fabs(dy) <= 64; return 1;
    }
    if (ctx && ctx->get_actor_stat) {
        const char *prop = eq_ci(method, "STAT") ? clean : method;
        return ctx->get_actor_stat(ctx->user, actor, prop, out);
    }
    return 1;
}
static int eval_clause(const struct rvn_script_vm *vm, const struct rvn_def *d,
                       uint32_t first, uint32_t end, const struct rvn_script_query_ctx *ctx) {
    static const char *const ops[] = {"=", "==", "!=", "<>", "<", ">", "<=", ">="};
    for (uint32_t i = first + 1; i + 1 < end; ++i) {
        const char *op = rvn_def_tok_text(d, i);
        char pair[3] = {0}; uint32_t rhs_idx = i + 1;
        if (i + 3 == end && strlen(op) == 1) {
            const char *next = rvn_def_tok_text(d, i + 1);
            if (strlen(next) == 1) { pair[0] = op[0]; pair[1] = next[0]; op = pair; rhs_idx++; }
        }
        if (rhs_idx + 1 != end) continue;
        size_t cmp = 0; while (cmp < 8 && strcmp(op, ops[cmp])) ++cmp;
        if (cmp == 8) continue;
        if (i == first + 3 && !strcmp(rvn_def_tok_text(d, first + 1), ".") &&
            eq_ci(rvn_def_tok_text(d, first + 2), "LASTATTACK")) {
            char left[RVN_SCRIPT_TEXT_CAP] = {0}, right[RVN_SCRIPT_TEXT_CAP];
            if (cmp > 3 || !ctx || !ctx->get_actor_str ||
                !ctx->get_actor_str(ctx->user, resolve_actor(vm, rvn_def_tok_text(d, first)), "LASTATTACK", left, sizeof left)) return 0;
            left[sizeof left - 1] = 0;
            char stripped[RVN_SCRIPT_TEXT_CAP]; strip_quotes(stripped, sizeof stripped, left);
            strip_quotes(right, sizeof right, rvn_def_tok_text(d, rhs_idx));
            return cmp < 2 ? eq_ci(stripped, right) : !eq_ci(stripped, right);
        }
        int32_t lhs, rhs = parse_val(vm, rvn_def_tok_text(d, rhs_idx));
        if (!eval_value(vm, d, first, i, ctx, &lhs)) return 0;
        switch (cmp) {
            case 0: case 1: return lhs == rhs; case 2: case 3: return lhs != rhs;
            case 4: return lhs < rhs; case 5: return lhs > rhs;
            case 6: return lhs <= rhs; default: return lhs >= rhs;
        }
    }
    return 0;
}
static int eval_expr(const struct rvn_script_vm *vm, const struct rvn_def *d,
                     uint32_t first, uint32_t end, const struct rvn_script_query_ctx *ctx,
                     int rec_depth) {
    if (rec_depth > 16 || first >= end) return 0;
    while (first < end && !strcmp(rvn_def_tok_text(d, first), "(") &&
           !strcmp(rvn_def_tok_text(d, end - 1), ")")) {
        int depth = 0, wraps = 1;
        for (uint32_t i = first; i < end - 1; ++i) {
            const char *tok = rvn_def_tok_text(d, i);
            if (!strcmp(tok, "(")) ++depth;
            else if (!strcmp(tok, ")")) { if (--depth == 0) { wraps = 0; break; } }
        }
        if (!wraps) break;
        ++first; --end;
    }
    int group = 1, depth = 0, has_logic = 0;
    uint32_t seg = first;
    for (uint32_t i = first; i <= end; ++i) {
        const char *tok = i < end ? rvn_def_tok_text(d, i) : "OR";
        if (i < end) {
            if (!strcmp(tok, "(")) { ++depth; continue; }
            if (!strcmp(tok, ")")) { if (depth) --depth; continue; }
        }
        if (depth || (!eq_ci(tok, "AND") && !eq_ci(tok, "OR"))) continue;
        if (i < end) has_logic = 1;
        if (has_logic) {
            if (group) group = eval_expr(vm, d, seg, i, ctx, rec_depth + 1);
            if (eq_ci(tok, "OR")) { if (group) return 1; group = 1; }
            seg = i + 1;
        }
    }
    return has_logic ? 0 : eval_clause(vm, d, first, end, ctx);
}
static int eval_if(const struct rvn_script_vm *vm, const struct rvn_def *d,
                   const struct rvn_def_node *node, const struct rvn_script_query_ctx *ctx) {
    return eval_expr(vm, d, node->first_tok + 1, node->first_tok + node->tok_count, ctx, 0);
}
enum rvn_script_err rvn_script_vm_start(struct rvn_script_vm *vm, const struct rvn_script_trigger *trig) {
    if (!vm || !vm->bank || !trig || trig->doc_index >= vm->bank->doc_count) return RVN_SCRIPT_ERR_ARG;
    const struct rvn_def *def = &vm->bank->docs[trig->doc_index].def;
    if (trig->node_index >= def->node_count) return RVN_SCRIPT_ERR_ARG;
    vm->active_doc = trig->doc_index; vm->active_root = trig->node_index;
    vm->frames[0] = (struct rvn_script_frame){trig->node_index, def->nodes[trig->node_index].first_child, 0};
    vm->frame_depth = 1; vm->wait_ticks = 0; vm->choice_count = 0; vm->selected_choice = -1;
    vm->state = RVN_SCRIPT_VM_RUNNING;
    return vm->last_err = RVN_SCRIPT_OK;
}
enum rvn_script_err rvn_script_vm_choose(struct rvn_script_vm *vm, uint32_t choice_index) {
    if (!vm || !vm->bank) return RVN_SCRIPT_ERR_ARG;
    if (vm->state != RVN_SCRIPT_VM_WAIT_RESPONSE || choice_index >= vm->choice_count) return RVN_SCRIPT_ERR_STATE;
    char key[RVN_SCRIPT_NAME_CAP];
    copy_str(key, sizeof key, vm->choices[choice_index].key);
    struct rvn_script_frame frames[RVN_SCRIPT_MAX_FRAMES];
    uint32_t depth;
    if (!(vm->active_doc < vm->bank->doc_count && key[0] &&
          find_label_path(&vm->bank->docs[vm->active_doc].def, vm->active_root, key, frames, 0, &depth))) {
        vm->state = RVN_SCRIPT_VM_FAULT;
        return vm->last_err = RVN_SCRIPT_ERR_NOT_FOUND;
    }
    memset(vm->choices, 0, sizeof vm->choices); vm->choice_count = 0;
    vm->selected_choice = (int32_t)choice_index;
    memcpy(vm->frames, frames, depth * sizeof frames[0]); vm->frame_depth = depth;
    vm->state = RVN_SCRIPT_VM_RUNNING;
    return vm->last_err = RVN_SCRIPT_OK;
}

static int32_t parse_opt_eq_val(const struct rvn_script_vm *vm,
                                const struct rvn_def *d,
                                const struct rvn_def_node *n, uint32_t idx) {
    const char *tok = rvn_def_tok_text(d, n->first_tok + idx);
    if (idx + 1 < n->tok_count && eq_ci(tok, "="))
        tok = rvn_def_tok_text(d, n->first_tok + idx + 1);
    return parse_val(vm, tok);
}

static void join_toks(const struct rvn_def *d, const struct rvn_def_node *n,
                      uint32_t start, char *dst, size_t cap)
{
    if (!dst || !cap) return;
    size_t len = 0;
    dst[0] = '\0';
    for (uint32_t i = start; i < n->tok_count; ++i) {
        if (len > 0 && len + 1 < cap) dst[len++] = ' ';
        const char *tok = rvn_def_tok_text(d, n->first_tok + i);
        const size_t remaining = cap - 1 - len;
        size_t count = 0;
        while (count < remaining && tok[count] != '\0') ++count;
        memcpy(dst + len, tok, count);
        len += count;
        dst[len] = '\0';
    }
}

static uint32_t parse_int_list(const struct rvn_script_vm *vm,
                                const struct rvn_def *d,
                                const struct rvn_def_node *n,
                                uint32_t start_tok,
                                int32_t *out_vals,
                                uint32_t max_vals)
{
    if (!vm || !d || !n || !out_vals || !max_vals) return 0;
    uint32_t count = 0;
    for (uint32_t i = start_tok; i < n->tok_count && count < max_vals; ++i) {
        const char *tok = rvn_def_tok_text(d, n->first_tok + i);
        if (eq_ci(tok, ",")) continue;
        int32_t val = 0;
        if (parse_i32(tok, &val) == 1) {
            out_vals[count++] = val;
        } else if (rvn_script_vm_get_var(vm, tok, &val) == 1) {
            out_vals[count++] = val;
        } else {
            break;
        }
    }
    return count;
}

static void emit_actor_verb(struct rvn_script_vm *vm,
                            const struct rvn_def *d,
                            const struct rvn_def_node *n,
                            const char *actor,
                            uint32_t verb_off,
                            uint32_t arg_off,
                            uint8_t nowait)
{
    const char *verb = verb_off < n->tok_count ? rvn_def_tok_text(d, n->first_tok + verb_off) : "";
    const uint32_t argc = n->tok_count > arg_off ? n->tok_count - arg_off : 0;
    const char *a0 = argc ? rvn_def_tok_text(d, n->first_tok + arg_off) : "";

    struct rvn_script_event ev = {0};
    ev.nowait = nowait;
    copy_str(ev.actor, sizeof ev.actor, actor);

    if (eq_ci(verb, "SAY")) {
        ev.kind = RVN_SCRIPT_EV_SAY;
        if (argc >= 3 && eq_ci(a0, "ANIM")) {
            copy_str(ev.key, sizeof ev.key, rvn_def_tok_text(d, n->first_tok + arg_off + 1));
            copy_str(ev.text, sizeof ev.text, rvn_def_tok_text(d, n->first_tok + arg_off + 2));
        } else {
            copy_str(ev.text, sizeof ev.text, a0);
        }
    } else if (eq_ci(verb, "POS") || eq_ci(verb, "POSITION")) {
        ev.kind = RVN_SCRIPT_EV_POS;
        ev.value = -1;
        int32_t coords[4] = {0};
        uint32_t cnt = parse_int_list(vm, d, n, arg_off, coords, 4);
        if (cnt >= 1) ev.x = coords[0];
        if (cnt >= 2) ev.y = coords[1];
        if (cnt >= 3) ev.z = coords[2];
        if (cnt >= 4) ev.value = coords[3];
    } else if (eq_ci(verb, "GOTO")) {
        ev.kind = RVN_SCRIPT_EV_GOTO;
        int32_t coords[2] = {0};
        uint32_t cnt = parse_int_list(vm, d, n, arg_off, coords, 2);
        if (cnt >= 1) ev.x = coords[0];
        if (cnt >= 2) ev.y = coords[1];
    } else if (eq_ci(verb, "GOTORELATIVEPOSITION") || eq_ci(verb, "GOTORELATIVEDISTANCE") || eq_ci(verb, "GOTORELATIVEP")) {
        ev.kind = RVN_SCRIPT_EV_GOTO;
        ev.value = 1;
        if (eq_ci(verb, "GOTORELATIVEDISTANCE")) ev.flags |= RVN_SCRIPT_EVF_POLAR;
        copy_str(ev.key, sizeof ev.key, a0);
        int32_t coords[2] = {0};
        uint32_t cnt = parse_int_list(vm, d, n, arg_off + 1, coords, 2);
        if (cnt >= 1) ev.x = coords[0];
        if (cnt >= 2) ev.y = coords[1];
    } else if (eq_ci(verb, "PIVOT") || eq_ci(verb, "FACE")) {
        ev.kind = RVN_SCRIPT_EV_PIVOT;
        ev.value = argc ? parse_val(vm, a0) : 0;
    } else if (eq_ci(verb, "PIVOTOBJECT") || eq_ci(verb, "FACEOBJECT")) {
        ev.kind = RVN_SCRIPT_EV_PIVOT;
        copy_str(ev.key, sizeof ev.key, "OBJECT");
        copy_str(ev.text, sizeof ev.text, resolve_actor(vm, a0));
    } else if (eq_ci(verb, "TRY") || eq_ci(verb, "FORCE")) {
        ev.kind = RVN_SCRIPT_EV_TRY;
        copy_str(ev.key, sizeof ev.key, a0);
        ev.value = eq_ci(verb, "FORCE") ? 1 : 0;
    } else if (eq_ci(verb, "DELETE")) {
        ev.kind = RVN_SCRIPT_EV_DELETE;
    } else if (eq_ci(verb, "MOVE")) {
        ev.kind = RVN_SCRIPT_EV_MOVE;
        int32_t coords[3] = {0};
        uint32_t cnt = parse_int_list(vm, d, n, arg_off, coords, 3);
        if (cnt >= 1) ev.x = coords[0];
        if (cnt >= 2) ev.y = coords[1];
        if (cnt >= 3) ev.z = coords[2];
    } else if (eq_ci(verb, "COMBAT")) {
        ev.kind = RVN_SCRIPT_EV_COMBAT;
        ev.value = eq_ci(a0, "ON") ? 1 : 0;
    } else if (eq_ci(verb, "BEGINFIGHTING")) {
        ev.kind = RVN_SCRIPT_EV_FIGHT;
        copy_str(ev.text, sizeof ev.text, resolve_actor(vm, a0));
    } else if (eq_ci(verb, "ADDINV") || eq_ci(verb, "DELINV")) {
        ev.kind = RVN_SCRIPT_EV_INV;
        ev.value = eq_ci(verb, "ADDINV") ? 1 : -1;
        join_toks(d, n, arg_off, ev.text, sizeof ev.text);
    } else if (eq_ci(verb, "GIVEWEAPONS")) {
        ev.kind = RVN_SCRIPT_EV_INV;
        copy_str(ev.key, sizeof ev.key, "GIVEWEAPONS");
        copy_str(ev.text, sizeof ev.text, resolve_actor(vm, a0));
    } else if (eq_ci(verb, "STOP")) {
        ev.kind = RVN_SCRIPT_EV_STOP;
    } else if (eq_ci(verb, "STATE")) {
        ev.kind = RVN_SCRIPT_EV_STATE;
        copy_str(ev.text, sizeof ev.text, eq_ci(a0, "=") && argc > 1 ? rvn_def_tok_text(d, n->first_tok + arg_off + 1) : a0);
    } else if (eq_ci(verb, "STAT")) {
        ev.kind = RVN_SCRIPT_EV_STAT;
        copy_str(ev.key, sizeof ev.key, a0);
        ev.value = argc > 1 ? parse_opt_eq_val(vm, d, n, arg_off + 1) : 0;
    } else if (eq_ci(verb, "TOGGLE")) {
        ev.kind = RVN_SCRIPT_EV_TOGGLE;
        copy_str(ev.key, sizeof ev.key, a0);
        ev.value = argc > 1 ? parse_opt_eq_val(vm, d, n, arg_off + 1) : -1;
    } else if (eq_ci(verb, "PLAY")) {
        ev.kind = RVN_SCRIPT_EV_PLAY;
        copy_str(ev.key, sizeof ev.key, a0);
    } else if (eq_ci(verb, "ADD")) {
        ev.kind = RVN_SCRIPT_EV_ADD;
        copy_str(ev.text, sizeof ev.text, a0);
    } else if (eq_ci(verb, "FADECHARACTEROUT") || eq_ci(verb, "FADECHARACTERIN")) {
        ev.kind = RVN_SCRIPT_EV_FADE_CHAR;
        ev.value = eq_ci(verb, "FADECHARACTERIN") ? 1 : 0;
    } else {
        ev.kind = RVN_SCRIPT_EV_COMMAND;
        copy_str(ev.key, sizeof ev.key, verb);
        join_toks(d, n, arg_off, ev.text, sizeof ev.text);
    }
    push_event(vm, &ev);
}

static inline void exec_dotted_stmt(struct rvn_script_vm *vm,
                                    const struct rvn_def *d,
                                    const struct rvn_def_node *n,
                                    uint32_t base,
                                    uint8_t nowait)
{
    const char *raw_actor = rvn_def_tok_text(d, n->first_tok + base);
    const char *actor = resolve_actor(vm, raw_actor);
    emit_actor_verb(vm, d, n, actor, base + 2, base + 3, nowait);
}

static enum rvn_script_err exec_untargeted_stmt(struct rvn_script_vm *vm,
                                                 const struct rvn_def *d,
                                                 const struct rvn_def_node *n,
                                                 uint32_t base,
                                                 uint8_t nowait,
                                                 const struct rvn_script_query_ctx *ctx_opt)
{
    const char *k = rvn_def_tok_text(d, n->first_tok + base);
    uint32_t argc = n->tok_count > (base + 1) ? n->tok_count - (base + 1) : 0;
    const char *a0 = argc >= 1 ? rvn_def_tok_text(d, n->first_tok + base + 1) : "";

    if (argc >= 2 && eq_ci(k, "SETPROTOVARIABLE")) {
        uint32_t first = base + 2;
        if (first < n->tok_count && eq_ci(rvn_def_tok_text(d, n->first_tok + first), "=")) ++first;
        int32_t val = 0;
        eval_value(vm, d, n->first_tok + first, n->first_tok + n->tok_count, ctx_opt, &val);
        return rvn_script_vm_set_var(vm, a0, val);
    }
    if (argc >= 2 && eq_ci(k, "SET")) {
        return rvn_script_vm_set_var(vm, a0, parse_opt_eq_val(vm, d, n, base + 2));
    }
    if (argc >= 2 && eq_ci(k, "ADD")) {
        int32_t cur = 0;
        rvn_script_vm_get_var(vm, a0, &cur);
        int64_t delta = parse_opt_eq_val(vm, d, n, base + 2);
        int64_t sum = cur + delta;
        return rvn_script_vm_set_var(vm, a0, sum < INT32_MIN ? INT32_MIN : sum > INT32_MAX ? INT32_MAX : (int32_t)sum);
    }

    if (argc >= 1 && eq_ci(k, "WAIT")) {
        int32_t ticks = 0;
        if (eq_ci(a0, "BUYSELL")) {
            vm->state = RVN_SCRIPT_VM_WAIT_BUYSELL;
        } else if (eq_ci(a0, "RESPCTRLON")) {
            vm->state = RVN_SCRIPT_VM_WAIT_RESPONSE; vm->control_enabled = 1;
        } else if (eq_ci(a0, "RESPONSE")) {
            vm->state = RVN_SCRIPT_VM_WAIT_RESPONSE;
        } else if (eq_ci(a0, "SCREENFADE")) {
            if (!nowait && vm->fade_alpha != vm->fade_target) {
                vm->state = RVN_SCRIPT_VM_WAIT_FADE;
            }
        } else if (parse_i32(a0, &ticks) == 1 && ticks > 0) {
            if (!nowait) {
                vm->wait_ticks = ticks;
                vm->state = RVN_SCRIPT_VM_WAIT_TICKS;
            }
        }
        return RVN_SCRIPT_OK;
    }

    struct rvn_script_event ev = {0};
    ev.nowait = nowait;

    if (eq_ci(k, "FADESCREENOUT") || eq_ci(k, "FADESCREENIN")) {
        vm->fade_target = eq_ci(k, "FADESCREENOUT") ? 255 : 0;
        ev.kind = vm->fade_target ? RVN_SCRIPT_EV_FADE_OUT : RVN_SCRIPT_EV_FADE_IN;
        push_event(vm, &ev);
        return RVN_SCRIPT_OK;
    }
    if (argc >= 1 && eq_ci(k, "CONTROL")) {
        vm->control_enabled = eq_ci(a0, "ON") ? 1 : 0;
        ev.kind = RVN_SCRIPT_EV_CONTROL;
        ev.value = vm->control_enabled;
        push_event(vm, &ev);
        return RVN_SCRIPT_OK;
    }
    if (argc >= 1 && eq_ci(k, "Choice")) {
        if (strlen(a0) >= RVN_SCRIPT_NAME_CAP) {
            vm->state = RVN_SCRIPT_VM_FAULT;
            return vm->last_err = RVN_SCRIPT_ERR_ARG;
        }
        const char *cue = argc > 1 ? rvn_def_tok_text(d, n->first_tok + base + 2) : a0;
        if (vm->choice_count >= RVN_SCRIPT_MAX_CHOICES) {
            vm->state = RVN_SCRIPT_VM_FAULT;
            return vm->last_err = RVN_SCRIPT_ERR_STATE;
        }
        struct rvn_script_choice *ch = &vm->choices[vm->choice_count++];
        copy_str(ch->key, sizeof ch->key, a0);
        copy_str(ch->cue, sizeof ch->cue, cue);
        ev.kind = RVN_SCRIPT_EV_CHOICE;
        copy_str(ev.key, sizeof ev.key, a0);
        copy_str(ev.text, sizeof ev.text, cue);
        push_event(vm, &ev);
        return RVN_SCRIPT_OK;
    }
    if (argc >= 1 && eq_ci(k, "PLAYMOVIE")) {
        ev.kind = RVN_SCRIPT_EV_PLAYMOVIE;
        copy_str(ev.key, sizeof ev.key, a0);
        push_event(vm, &ev);
        return RVN_SCRIPT_OK;
    }
    if (eq_ci(k, "EXIT") || eq_ci(k, "RETURN")) {
        vm->frame_depth = 0;
        vm->state = RVN_SCRIPT_VM_DONE;
        return RVN_SCRIPT_OK;
    }
    if (k[0] == ':') {
        return RVN_SCRIPT_OK;
    }
    if (eq_ci(k, "JUMP")) {
        struct rvn_script_frame frames[RVN_SCRIPT_MAX_FRAMES] = {0};
        uint32_t depth = 0;
        if (find_label_path(d, vm->active_root, a0, frames, 0, &depth)) {
            memcpy(vm->frames, frames, depth * sizeof frames[0]);
            vm->frame_depth = depth;
            return RVN_SCRIPT_OK;
        }
        vm->state = RVN_SCRIPT_VM_FAULT;
        return vm->last_err = RVN_SCRIPT_ERR_NOT_FOUND;
    }
    if (eq_ci(k, "GOTO")) {
        int32_t pos[2] = {0};
        if (argc >= 2 && parse_int_list(vm, d, n, base + 1, pos, 2) == 2) {
            emit_actor_verb(vm, d, n, find_active_owner(vm), base, base + 1, nowait);
            return RVN_SCRIPT_OK;
        }
        struct rvn_script_frame frames[RVN_SCRIPT_MAX_FRAMES] = {0};
        uint32_t depth = 0;
        if (find_label_path(d, vm->active_root, a0, frames, 0, &depth)) {
            memcpy(vm->frames, frames, depth * sizeof frames[0]);
            vm->frame_depth = depth;
            return RVN_SCRIPT_OK;
        }
        vm->state = RVN_SCRIPT_VM_FAULT;
        return vm->last_err = RVN_SCRIPT_ERR_NOT_FOUND;
    }
    if (eq_ci(k, "SCROLLTO")) {
        ev.kind = RVN_SCRIPT_EV_SCROLLTO;
        int32_t pos[2] = {0};
        if (argc >= 2 && parse_int_list(vm, d, n, base + 1, pos, 2) == 2) {
            ev.x = pos[0];
            ev.y = pos[1];
            ev.value = 1;
        } else {
            copy_str(ev.actor, sizeof ev.actor, resolve_actor(vm, a0));
        }
        push_event(vm, &ev);
        return RVN_SCRIPT_OK;
    }
    if (eq_ci(k, "CENTERON")) {
        ev.kind = RVN_SCRIPT_EV_CENTERON;
        copy_str(ev.actor, sizeof ev.actor, resolve_actor(vm, a0));
        push_event(vm, &ev);
        return RVN_SCRIPT_OK;
    }
    if (eq_ci(k, "FADECHARACTEROUT") || eq_ci(k, "FADECHARACTERIN")) {
        ev.kind = RVN_SCRIPT_EV_FADE_CHAR;
        const char *target = argc >= 1 ? resolve_actor(vm, a0) : find_active_owner(vm);
        copy_str(ev.actor, sizeof ev.actor, target);
        ev.value = eq_ci(k, "FADECHARACTERIN") ? 1 : 0;
        push_event(vm, &ev);
        return RVN_SCRIPT_OK;
    }
    if (eq_ci(k, "ADDAT")) {
        ev.kind = RVN_SCRIPT_EV_ADD;
        ev.value = -1;
        const char *coord_toks[3];
        const char *effect = "";
        uint32_t tok_count = 0;
        for (uint32_t i = 0; i < argc; ++i) {
            const char *tok = rvn_def_tok_text(d, n->first_tok + base + 1 + i);
            if (eq_ci(tok, ",")) continue;
            if (tok_count < 3) coord_toks[tok_count] = tok;
            ++tok_count;
            effect = tok;
        }
        copy_str(ev.text, sizeof ev.text, effect);
        if (tok_count == 3 || tok_count == 4) {
            const uint32_t coord_count = tok_count - 1;
            int32_t coords[3] = {0};
            uint32_t i = 0;
            for (; i < coord_count; ++i) {
                if (parse_i32(coord_toks[i], &coords[i]) != 1 &&
                    rvn_script_vm_get_var(vm, coord_toks[i], &coords[i]) != 1)
                    break;
            }
            if (i == coord_count) {
                ev.x = coords[0];
                ev.y = coords[1];
                ev.z = coords[2];
                ev.value = 1;
                if (coord_count == 2) ev.flags |= RVN_SCRIPT_EVF_2D;
            }
        }
        push_event(vm, &ev);
        return RVN_SCRIPT_OK;
    }
    if (eq_ci(k, "MESSAGE")) {
        ev.kind = RVN_SCRIPT_EV_MESSAGE;
        join_toks(d, n, base + 1, ev.text, sizeof ev.text);
        push_event(vm, &ev);
        return RVN_SCRIPT_OK;
    }
    if (eq_ci(k, "SETCDVOLUME")) {
        return RVN_SCRIPT_OK;
    }

    emit_actor_verb(vm, d, n, find_active_owner(vm), base, base + 1, nowait);
    return RVN_SCRIPT_OK;
}

enum rvn_script_err rvn_script_vm_step(struct rvn_script_vm *vm,
                                      const struct rvn_script_query_ctx *ctx_opt)
{
    if (!vm || !vm->bank) return RVN_SCRIPT_ERR_ARG;
    if (vm->state == RVN_SCRIPT_VM_IDLE) return RVN_SCRIPT_OK;
    if (vm->state == RVN_SCRIPT_VM_FAULT) return vm->last_err;
    int delta = (int)vm->fade_target - (int)vm->fade_alpha;
    if (delta != 0) {
        int alpha = vm->fade_alpha + (delta > 16 ? 16 : delta < -16 ? -16 : delta);
        vm->fade_alpha = alpha < 0 ? 0 : alpha > 255 ? 255 : alpha;
    }
    if (vm->state == RVN_SCRIPT_VM_DONE) return RVN_SCRIPT_OK;
    if (vm->active_doc >= vm->bank->doc_count) {
        vm->state = RVN_SCRIPT_VM_FAULT;
        return vm->last_err = RVN_SCRIPT_ERR_ARG;
    }
    const struct rvn_def *d = &vm->bank->docs[vm->active_doc].def;
    uint32_t ops = 0;
    ++vm->ticks_executed;
    if (vm->state == RVN_SCRIPT_VM_WAIT_FADE) {
        if (vm->fade_alpha != vm->fade_target) return RVN_SCRIPT_OK;
        vm->state = RVN_SCRIPT_VM_RUNNING;
    } else if (vm->state == RVN_SCRIPT_VM_WAIT_TICKS) {
        if (vm->wait_ticks && --vm->wait_ticks) return RVN_SCRIPT_OK;
        vm->state = RVN_SCRIPT_VM_RUNNING;
    } else if (vm->state == RVN_SCRIPT_VM_WAIT_RESPONSE || vm->state == RVN_SCRIPT_VM_WAIT_BUYSELL) return RVN_SCRIPT_OK;

    while (vm->state == RVN_SCRIPT_VM_RUNNING) {
        if (!vm->frame_depth) {
            vm->state = RVN_SCRIPT_VM_DONE;
            vm->last_err = RVN_SCRIPT_OK;
            break;
        }
        struct rvn_script_frame *top = &vm->frames[vm->frame_depth - 1];
        uint32_t cur = top->next_node;
        if (!cur || cur >= d->node_count) { --vm->frame_depth; continue; }
        const struct rvn_def_node *n = &d->nodes[cur];
        if (n->kind == RVN_DEF_NODE_STMT && n->tok_count && vm->event_count >= RVN_SCRIPT_MAX_EVENTS) break;
        if (++ops > RVN_SCRIPT_MAX_OPS_PER_TICK) {
            vm->state = RVN_SCRIPT_VM_FAULT;
            return vm->last_err = RVN_SCRIPT_ERR_BUDGET;
        }
        ++vm->ops_total;
        top->next_node = n->next_sibling;
        if (n->kind == RVN_DEF_NODE_BLOCK && n->tok_count) {
            const char *key = rvn_def_tok_text(d, n->first_tok);
            int run = 0;
            if (eq_ci(key, "IF")) top->took_if = run = eval_if(vm, d, n, ctx_opt);
            else if (eq_ci(key, "ELSE")) { run = !top->took_if; top->took_if = 0; }
            else { top->took_if = 0; }
            if (run && n->first_child) {
                if (vm->frame_depth >= RVN_SCRIPT_MAX_FRAMES) {
                    vm->state = RVN_SCRIPT_VM_FAULT;
                    return vm->last_err = RVN_SCRIPT_ERR_STATE;
                }
                vm->frames[vm->frame_depth++] = (struct rvn_script_frame){
                    .block_node = cur,
                    .next_node = n->first_child,
                    .took_if = 0,
                };
            }
        } else if (n->kind == RVN_DEF_NODE_STMT && n->tok_count) {
            top->took_if = 0;
            uint32_t base = 0;
            uint8_t nowait = 0;
            while (base < n->tok_count && eq_ci(rvn_def_tok_text(d, n->first_tok + base), "NOWAIT")) {
                ++base;
                nowait = 1u;
            }
            if (n->tok_count >= base + 3 && !strcmp(rvn_def_tok_text(d, n->first_tok + base + 1), ".")) {
                exec_dotted_stmt(vm, d, n, base, nowait);
            } else if (base < n->tok_count) {
                enum rvn_script_err err = exec_untargeted_stmt(vm, d, n, base, nowait, ctx_opt);
                if (err != RVN_SCRIPT_OK) { vm->state = RVN_SCRIPT_VM_FAULT; return vm->last_err = err; }
            }
        }
    }
    return RVN_SCRIPT_OK;
}
