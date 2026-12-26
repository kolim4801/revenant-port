/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/campaign.h"
#include "fmt/save.h"
#include "vfs/vfs.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void copy_str(char *dst, size_t cap, const char *s) {
    if (!cap) return;
    size_t n = 0;
    if (s) while (n + 1u < cap && s[n] != '\0') ++n;
    if (n) memcpy(dst, s, n);
    dst[n] = '\0';
}
static int eq_ci(const char *a, const char *b) {
    for (; *a && *b; ++a, ++b)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return *a == *b;
}
static const char *basename_of(const char *p) {
    const char *base = p;
    for (; *p; ++p) if (*p == '/' || *p == '\\') base = p + 1;
    return base;
}
static int has_script_doc(const struct rvn_script_bank *bank, const char *name) {
    if (!bank || !name || !*name) return 0;
    name = basename_of(name);
    for (size_t i = 0; i < bank->doc_count; ++i) {
        const struct rvn_script_doc *doc = &bank->docs[i];
        if (memchr(doc->name, '\0', RVN_SCRIPT_NAME_CAP) &&
            (eq_ci(doc->name, name) || eq_ci(basename_of(doc->name), name))) return 1;
    }
    return 0;
}
static void sync_active_cube(struct rvn_campaign *c) {
    size_t idx = 0;
    c->active_cube_valid = rvn_script_bank_find_cube(&c->scripts, NULL, c->hero.x, c->hero.y, c->hero.z, 0, &idx) != NULL;
    c->active_cube_index = (uint32_t)idx;
}
const char *rvn_campaign_strerror(enum rvn_campaign_err err) {
    static const char *const messages[] = {"success", "invalid argument", "I/O error",
        "invalid campaign data", "invalid campaign state", "campaign limit exceeded", "out of memory"};
    return (unsigned)err < sizeof messages / sizeof messages[0] ? messages[err] : "unknown campaign error";
}
void rvn_campaign_init(struct rvn_campaign *c, const char *module_name, uint64_t seed) {
    if (!c) return;
    memset(c, 0, sizeof *c);
    c->always_doc_index = -1;
    copy_str(c->module_name, sizeof c->module_name, module_name);
    rvn_catalog_init(&c->catalog); rvn_script_bank_init(&c->scripts); rvn_script_vm_init(&c->vm, &c->scripts);
    for (size_t i = 0; i < RVN_CAMPAIGN_MAX_ALWAYS; ++i)
        rvn_script_vm_init(&c->always_vms[i], &c->scripts);
    rvn_item_catalog_init(&c->items); rvn_inv_init(&c->inv, 0); rvn_combat_rules_defaults(&c->combat_rules);
    rvn_char_catalog_init(&c->chars); rvn_prog_rules_defaults(&c->prog_rules); rvn_spell_catalog_init(&c->spells);
    rvn_char_sheet_init(&c->sheet, &c->prog_rules, "Warrior", 1);
    rvn_combatant_init(&c->hero, &c->combat_rules, &c->chars, "Locke", 1, 1);
    rvn_char_sheet_apply_to_combatant(&c->sheet, &c->prog_rules, &c->combat_rules, &c->hero);
    rvn_rng_seed(&c->rng, seed);
}
void rvn_campaign_free(struct rvn_campaign *c) {
    if (!c) return;
    if (c->dialogs) {
        for (size_t i = 0; i < c->dialog_count; ++i)
            free(c->dialogs[i].text);
        free(c->dialogs);
    }
    free(c->paused_triggers);
    for (size_t i = 0; i < RVN_CAMPAIGN_MAX_ALWAYS; ++i)
        rvn_script_vm_free(&c->always_vms[i]);
    rvn_catalog_free(&c->catalog); rvn_script_vm_free(&c->vm); rvn_script_bank_free(&c->scripts);
    rvn_item_catalog_free(&c->items); rvn_char_catalog_free(&c->chars); rvn_spell_catalog_free(&c->spells);
    memset(c, 0, sizeof *c);
}

static enum rvn_campaign_err load_english_def(struct rvn_campaign *c, struct rvn_vfs *vfs) {
    if (!c || !vfs) return RVN_CAMPAIGN_OK;
    static const char *const cand[] = {"english.def", "English.def", "dialog/english.def", "language/english.def"};
    for (size_t ci = 0; ci < sizeof cand / sizeof cand[0]; ++ci) {
        struct rvn_vfs_entry_info st;
        enum rvn_vfs_err ve = rvn_vfs_stat(vfs, cand[ci], &st);
        if (ve == RVN_VFS_ERR_NOT_FOUND) continue;
        if (ve != RVN_VFS_OK) return RVN_CAMPAIGN_ERR_IO;
        uint8_t *buf = NULL;
        size_t len = 0;
        ve = rvn_vfs_read(vfs, cand[ci], 8u * 1024u * 1024u, &buf, &len);
        if (ve != RVN_VFS_OK) return ve == RVN_VFS_ERR_OOM ? RVN_CAMPAIGN_ERR_OOM : RVN_CAMPAIGN_ERR_IO;

        struct rvn_campaign_dialog *arr = c->dialogs;
        size_t count = c->dialog_count, cap = count;
        const char *p = (const char *)buf;
        const char *end = p + len;
        while (p < end) {
            const char *nl = memchr(p, '\n', (size_t)(end - p));
            const char *line_end = nl ? nl : end;
            while (p < line_end && (*p == ' ' || *p == '\t' || *p == '\r')) ++p;
            if (p < line_end && !(p[0] == '/' && p + 1 < line_end && p[1] == '/') &&
                *p != ';' && *p != '#') {
                const char *k0 = p;
                while (p < line_end && !isspace((unsigned char)*p)) ++p;
                size_t klen = (size_t)(p - k0);
                while (p < line_end && (*p == ' ' || *p == '\t')) ++p;
                if (klen > 0 && klen < sizeof arr[0].key && p < line_end && *p == '"') {
                    ++p;
                    const char *t0 = p;
                    while (p < line_end && *p != '"') {
                        if (*p == '\\' && p + 1 < line_end) p += 2;
                        else ++p;
                    }
                    size_t tlen = (size_t)(p - t0);
                    if (count >= cap) {
                        size_t ncap = cap ? cap * 2u : 256u;
                        struct rvn_campaign_dialog *narr = realloc(arr, ncap * sizeof *narr);
                        if (!narr) {
                            c->dialogs = arr;
                            c->dialog_count = count;
                            free(buf);
                            return RVN_CAMPAIGN_ERR_OOM;
                        }
                        arr = narr;
                        cap = ncap;
                    }
                    char *txt = malloc(tlen + 1u);
                    if (!txt) {
                        c->dialogs = arr;
                        c->dialog_count = count;
                        free(buf);
                        return RVN_CAMPAIGN_ERR_OOM;
                    }
                    size_t out_n = 0;
                    for (const char *s = t0; s < t0 + tlen; ++s) {
                        if (*s == '\\' && s + 1 < t0 + tlen) {
                            ++s;
                            if (*s == 'n') txt[out_n++] = '\n';
                            else if (*s == 't') txt[out_n++] = '\t';
                            else txt[out_n++] = *s;
                        } else {
                            txt[out_n++] = *s;
                        }
                    }
                    txt[out_n] = '\0';
                    memcpy(arr[count].key, k0, klen);
                    arr[count].key[klen] = '\0';
                    arr[count].text = txt;
                    ++count;
                }
            }
            p = nl ? nl + 1 : end;
        }
        c->dialogs = arr;
        c->dialog_count = count;
        free(buf);
        return RVN_CAMPAIGN_OK;
    }
    return RVN_CAMPAIGN_OK;
}

static enum rvn_campaign_err load_state_def(struct rvn_campaign *c, struct rvn_vfs *vfs) {
    if (!c || !vfs) return RVN_CAMPAIGN_OK;
    static const char *const cand[] = {"state.def", "State.def", "scripts/state.def"};
    for (size_t ci = 0; ci < sizeof cand / sizeof cand[0]; ++ci) {
        struct rvn_vfs_entry_info st;
        enum rvn_vfs_err ve = rvn_vfs_stat(vfs, cand[ci], &st);
        if (ve == RVN_VFS_ERR_NOT_FOUND) continue;
        if (ve != RVN_VFS_OK) return RVN_CAMPAIGN_ERR_IO;
        uint8_t *buf = NULL;
        size_t len = 0;
        ve = rvn_vfs_read(vfs, cand[ci], 1024u * 1024u, &buf, &len);
        if (ve != RVN_VFS_OK) return ve == RVN_VFS_ERR_OOM ? RVN_CAMPAIGN_ERR_OOM : RVN_CAMPAIGN_ERR_IO;
        const char *p = (const char *)buf;
        const char *end = p + len;
        while (p < end) {
            const char *nl = memchr(p, '\n', (size_t)(end - p));
            const char *line_end = nl ? nl : end;
            const char *cur = p;
            while (cur < line_end && isspace((unsigned char)*cur)) ++cur;
            if (cur < line_end && *cur != ';' && *cur != '#' &&
                !(cur[0] == '/' && cur + 1 < line_end && cur[1] == '/')) {
                const char *k0 = cur;
                while (cur < line_end && *cur != '=' && !isspace((unsigned char)*cur)) ++cur;
                size_t klen = (size_t)(cur - k0);
                while (cur < line_end && isspace((unsigned char)*cur)) ++cur;
                if (cur < line_end && *cur == '=') {
                    ++cur;
                    while (cur < line_end && isspace((unsigned char)*cur)) ++cur;
                    if (cur < line_end) {
                        const char *v0 = cur;
                        while (cur < line_end && !isspace((unsigned char)*cur) &&
                               !(cur[0] == '/' && cur + 1 < line_end && cur[1] == '/')) {
                            ++cur;
                        }
                        size_t vlen = (size_t)(cur - v0);
                        int clean = vlen > 0 && vlen < 32u;
                        for (const char *rem = cur; clean && rem < line_end; ++rem) {
                            if (rem[0] == '/' && rem + 1 < line_end && rem[1] == '/') break;
                            if (!isspace((unsigned char)*rem)) clean = 0;
                        }
                        if (clean && klen > 0 && klen < 256u) {
                            char vbuf[32];
                            memcpy(vbuf, v0, vlen);
                            vbuf[vlen] = '\0';
                            char *endptr = NULL;
                            long val = strtol(vbuf, &endptr, 0);
                            if (endptr == vbuf + vlen) {
                                char key[256];
                                memcpy(key, k0, klen);
                                key[klen] = '\0';
                                rvn_script_vm_set_var(&c->vm, key, (int32_t)val);
                            }
                        }
                    }
                }
            }
            p = nl ? nl + 1 : end;
        }
        free(buf);
        return RVN_CAMPAIGN_OK;
    }
    return RVN_CAMPAIGN_OK;
}

static enum rvn_campaign_err map_script_err(enum rvn_script_err e) {
    if (e == RVN_SCRIPT_ERR_NOMEM) return RVN_CAMPAIGN_ERR_OOM;
    if (e == RVN_SCRIPT_ERR_ARG) return RVN_CAMPAIGN_ERR_ARG;
    return RVN_CAMPAIGN_ERR_DATA;
}

enum rvn_campaign_err rvn_campaign_load_vfs(struct rvn_campaign *c, struct rvn_vfs *module_vfs,
                                            struct rvn_vfs *res_vfs_opt, struct rvn_vfs *imagery_vfs_opt,
                                            const char *sav_path_opt) {
    if (!c || !module_vfs) return RVN_CAMPAIGN_ERR_ARG;
    enum rvn_script_err se = rvn_script_bank_load_vfs_prefix(&c->scripts, module_vfs, "");
    if (se != RVN_SCRIPT_OK) return map_script_err(se);
    if (res_vfs_opt) {
        se = rvn_script_bank_load_vfs_prefix(&c->scripts, res_vfs_opt, "");
        if (se != RVN_SCRIPT_OK && se != RVN_SCRIPT_ERR_NOT_FOUND) return map_script_err(se);
        struct rvn_vfs_entry_info st;
        enum rvn_vfs_err ve = rvn_vfs_stat(res_vfs_opt, "rules.def", &st);
        if (ve == RVN_VFS_OK) {
            if (rvn_combat_rules_load_vfs(res_vfs_opt, "rules.def", &c->combat_rules) != 0 ||
                rvn_prog_rules_load_vfs(res_vfs_opt, "rules.def", &c->prog_rules) != 0) return RVN_CAMPAIGN_ERR_DATA;
        } else if (ve != RVN_VFS_ERR_NOT_FOUND) return RVN_CAMPAIGN_ERR_IO;
        ve = rvn_vfs_stat(res_vfs_opt, "char.def", &st);
        if (ve == RVN_VFS_OK) {
            if (rvn_char_catalog_load_vfs(res_vfs_opt, "char.def", &c->chars) != 0) return RVN_CAMPAIGN_ERR_DATA;
        } else if (ve != RVN_VFS_ERR_NOT_FOUND) return RVN_CAMPAIGN_ERR_IO;
        ve = rvn_vfs_stat(res_vfs_opt, "spell.def", &st);
        if (ve == RVN_VFS_OK) {
            if (rvn_spell_catalog_load_vfs(res_vfs_opt, "spell.def", &c->spells) != 0) return RVN_CAMPAIGN_ERR_DATA;
        } else if (ve != RVN_VFS_ERR_NOT_FOUND) return RVN_CAMPAIGN_ERR_IO;
    }
    if (c->scripts.trigger_count > 0) {
        free(c->paused_triggers);
        c->paused_triggers = calloc(c->scripts.trigger_count, sizeof *c->paused_triggers);
        if (!c->paused_triggers) return RVN_CAMPAIGN_ERR_OOM;
        c->paused_count = c->scripts.trigger_count;
    }
    se = rvn_script_vm_apply_bank_defaults(&c->vm);
    if (se != RVN_SCRIPT_OK) return map_script_err(se);
    if (c->dialog_count == 0) {
        enum rvn_campaign_err de = load_english_def(c, module_vfs);
        if (de != RVN_CAMPAIGN_OK) return de;
        if (c->dialog_count == 0 && res_vfs_opt) {
            de = load_english_def(c, res_vfs_opt);
            if (de != RVN_CAMPAIGN_OK) return de;
        }
    }
    {
        enum rvn_campaign_err se_def = load_state_def(c, module_vfs);
        if (se_def != RVN_CAMPAIGN_OK) return se_def;
    }
    if (imagery_vfs_opt) {
        enum rvn_catalog_err ce = rvn_catalog_load_vfs(imagery_vfs_opt, module_vfs, &c->catalog);
        if (ce != RVN_CATALOG_OK)
            return ce == RVN_CATALOG_ERR_OOM ? RVN_CAMPAIGN_ERR_OOM : RVN_CAMPAIGN_ERR_DATA;
        if (rvn_item_catalog_load_vfs(&c->items, imagery_vfs_opt) != 0) return RVN_CAMPAIGN_ERR_DATA;
    }
    if (sav_path_opt && *sav_path_opt) {
        uint8_t *buf = NULL;
        size_t len = 0;
        struct rvn_sav sav; rvn_sav_init(&sav);
        enum rvn_campaign_err err = RVN_CAMPAIGN_OK;
        enum rvn_vfs_err ve = rvn_vfs_read(module_vfs, sav_path_opt, RVN_SAVE_MAX_BYTES, &buf, &len);
        if (ve != RVN_VFS_OK) {
            err = ve == RVN_VFS_ERR_OOM ? RVN_CAMPAIGN_ERR_OOM : RVN_CAMPAIGN_ERR_IO;
        } else {
            enum rvn_save_err pe = rvn_sav_parse(buf, len, &sav);
            if (pe != RVN_SAVE_OK)
                err = pe == RVN_SAVE_ERR_OOM ? RVN_CAMPAIGN_ERR_OOM : RVN_CAMPAIGN_ERR_DATA;
            else if ((se = rvn_script_vm_import_sav(&c->vm, &sav)) != RVN_SCRIPT_OK)
                err = se == RVN_SCRIPT_ERR_NOMEM ? RVN_CAMPAIGN_ERR_OOM : RVN_CAMPAIGN_ERR_DATA;
            else if (!c->module_name[0] && memchr(sav.module_name, '\0', sizeof sav.module_name) &&
                     sav.module_name[0])
                copy_str(c->module_name, sizeof c->module_name, sav.module_name);
        }
        free(buf);
        rvn_sav_free(&sav);
        if (err != RVN_CAMPAIGN_OK) return err;
    }
    int32_t atk_lvl = 0;
    if (rvn_script_vm_get_var(&c->vm, "__rvn_attack_level", &atk_lvl) && atk_lvl > 0)
        c->attack_level = (uint32_t)atk_lvl;
    const char *hero_class = rvn_prog_find_class(&c->prog_rules, "Revenant") ? "Revenant" : (c->prog_rules.class_count ? c->prog_rules.classes[0].name : "Warrior");
    rvn_char_sheet_init(&c->sheet, &c->prog_rules, hero_class, 1);
    rvn_combatant_init(&c->hero, &c->combat_rules, &c->chars,
                       c->hero.name[0] ? c->hero.name : "Locke", 1, 1);
    rvn_char_sheet_apply_to_combatant(&c->sheet, &c->prog_rules, &c->combat_rules, &c->hero);
    if (c->catalog.location_count > 0) {
        c->hero.x = c->catalog.locations[0].x;
        c->hero.y = c->catalog.locations[0].y;
        c->hero.z = c->catalog.locations[0].z;
        c->level_id = c->catalog.locations[0].level;
    }
    sync_active_cube(c);
    return RVN_CAMPAIGN_OK;
}

static int q_get_item_amount(void *user, const char *actor, const char *item_name) {
    const struct rvn_campaign *c = user;
    (void)actor;
    if (!c || !item_name) return 0;
    const struct rvn_item_def *item = rvn_item_catalog_find_name(&c->items, item_name);
    if (!item) return 0;
    int64_t amount = 0;
    for (size_t i = 0; i < c->inv.bag_count; ++i)
        if (c->inv.bag[i].type_id == item->type_id) amount += c->inv.bag[i].count;
    for (size_t s = 0; s < sizeof c->inv.equipped_valid / sizeof c->inv.equipped_valid[0]; ++s)
        if (c->inv.equipped_valid[s] && c->inv.equipped[s].type_id == item->type_id)
            amount += c->inv.equipped[s].count;
    return amount > INT32_MAX ? INT32_MAX : (int32_t)amount;
}

static int is_hero_actor(const struct rvn_campaign *c, const char *actor) {
    return !actor || !*actor || eq_ci(actor, "Player") || eq_ci(actor, "Locke") ||
           (c->hero.name[0] && eq_ci(actor, c->hero.name));
}

static int q_get_actor_stat(void *user, const char *actor, const char *stat_name, int32_t *out_val) {
    const struct rvn_campaign *c = user;
    if (!c || !stat_name || !out_val) return 0;
    if (!is_hero_actor(c, actor)) {
        return rvn_script_vm_get_var(&c->vm, stat_name, out_val);
    }
    if (eq_ci(stat_name, "HEALTH") || eq_ci(stat_name, "HP")) *out_val = c->hero.hp;
    else if (eq_ci(stat_name, "MAXHEALTH") || eq_ci(stat_name, "MAXHP")) *out_val = c->hero.max_hp;
    else if (eq_ci(stat_name, "MANA")) *out_val = c->hero.mana;
    else if (eq_ci(stat_name, "MAXMANA")) *out_val = c->hero.max_mana;
    else if (eq_ci(stat_name, "STAMINA") || eq_ci(stat_name, "FATIGUE")) *out_val = c->hero.stamina;
    else if (eq_ci(stat_name, "LEVEL")) *out_val = c->sheet.level;
    else if (eq_ci(stat_name, "ATTACKLEVEL"))
        *out_val = c->attack_level <= (uint32_t)INT32_MAX ? (int32_t)c->attack_level : INT32_MAX;
    else if (eq_ci(stat_name, "XP")) *out_val = c->sheet.xp;
    else if (eq_ci(stat_name, "GOLD"))
        *out_val = c->inv.gold <= (uint32_t)INT32_MAX ? (int32_t)c->inv.gold : INT32_MAX;
    else if (eq_ci(stat_name, "STR") || eq_ci(stat_name, "STRENGTH")) *out_val = c->sheet.stats[0];
    else if (eq_ci(stat_name, "CON") || eq_ci(stat_name, "CONSTITUTION")) *out_val = c->sheet.stats[1];
    else if (eq_ci(stat_name, "AGL") || eq_ci(stat_name, "AGILITY")) *out_val = c->sheet.stats[2];
    else if (eq_ci(stat_name, "RFLX") || eq_ci(stat_name, "REFLEX")) *out_val = c->sheet.stats[3];
    else if (eq_ci(stat_name, "LUCK")) *out_val = c->sheet.stats[4];
    else if (eq_ci(stat_name, "MIND")) *out_val = c->sheet.stats[5];
    else return rvn_script_vm_get_var(&c->vm, stat_name, out_val);
    return 1;
}

static int q_get_actor_pos(void *user, const char *actor, int32_t *x, int32_t *y, int32_t *z) {
    const struct rvn_campaign *c = user;
    (void)actor;
    if (!c) return 0;
    if (x) *x = c->hero.x;
    if (y) *y = c->hero.y;
    if (z) *z = c->hero.z;
    return 1;
}

static int q_get_actor_str(void *user, const char *actor, const char *prop, char *buf, size_t cap) {
    const struct rvn_campaign *c = user;
    if (!c || !prop || !buf || !cap || !is_hero_actor(c, actor) || !eq_ci(prop, "LASTATTACK")) return 0;
    snprintf(buf, cap, "%s", c->hero.last_attack);
    return 1;
}

static int q_get_actor_face(void *user, const char *actor, uint8_t *out_face_256) {
    const struct rvn_campaign *c = user;
    if (!c || !out_face_256 || !is_hero_actor(c, actor)) return 0;
    *out_face_256 = (uint8_t)((((unsigned)c->hero.facing * 32u) - 32u) & 255u);
    return 1;
}

static struct rvn_script_query_ctx make_query_ctx(const struct rvn_campaign *c) {
    return (struct rvn_script_query_ctx){.user = (void *)c, .get_item_amount = q_get_item_amount,
        .get_actor_stat = q_get_actor_stat, .get_actor_pos = q_get_actor_pos,
        .get_actor_str = q_get_actor_str, .get_actor_face = q_get_actor_face};
}

enum rvn_campaign_err rvn_campaign_audit_content(const struct rvn_campaign *c, struct rvn_campaign_audit *out) {
    if (!c || !out) return RVN_CAMPAIGN_ERR_ARG;
    memset(out, 0, sizeof *out);
    out->script_doc_count = (uint32_t)c->scripts.doc_count;
    out->trigger_count = (uint32_t)c->scripts.trigger_count;
    for (size_t i = 0; i < c->scripts.trigger_count; ++i) {
        switch (c->scripts.triggers[i].kind) {
        case RVN_SCRIPT_TRIG_CUBE: ++out->cube_triggers; break;
        case RVN_SCRIPT_TRIG_DIALOG: ++out->dialog_triggers; break;
        case RVN_SCRIPT_TRIG_USE: ++out->use_triggers; break;
        case RVN_SCRIPT_TRIG_ACTIVATE: ++out->activate_triggers; break;
        case RVN_SCRIPT_TRIG_ALWAYS: ++out->always_triggers; break;
        default: break;
        }
    }
    out->sav_var_count = (uint32_t)c->vm.var_count;
    out->item_type_count = (uint32_t)c->items.count;
    out->location_count = c->catalog.location_count;
    out->area_count = c->catalog.area_count;
    out->exit_count = c->catalog.exit_count;
    for (size_t i = 0; i < c->catalog.area_count; ++i) {
        const struct rvn_catalog_area *a = &c->catalog.areas[i];
        if (a->script[0]) {
            if (memchr(a->script, '\0', sizeof a->script) && has_script_doc(&c->scripts, a->script))
                ++out->area_scripts_matched;
            else ++out->area_scripts_missing;
        }
    }
    out->missing_count = out->area_scripts_missing + (out->script_doc_count == 0 ? 1u : 0u);
    struct rvn_hash h;
    rvn_hash_init(&h);
    rvn_script_bank_hash(&c->scripts, &h);
    rvn_hash_u64(&h, rvn_catalog_hash(&c->catalog));
    rvn_item_catalog_hash(&c->items, &h);
    rvn_hash_u64(&h, rvn_char_catalog_hash(&c->chars));
    rvn_hash_u64(&h, rvn_spell_catalog_hash(&c->spells));
    out->content_digest = rvn_hash_digest(&h);
    return RVN_CAMPAIGN_OK;
}

static int32_t clamp_i32_add(int32_t base, int32_t delta) {
    int64_t sum = (int64_t)base + delta;
    if (sum < INT32_MIN) return INT32_MIN;
    if (sum > INT32_MAX) return INT32_MAX;
    return (int32_t)sum;
}

enum rvn_campaign_err rvn_campaign_trigger(struct rvn_campaign *c, enum rvn_script_trigger_kind kind,
                                          const char *owner_or_subject) {
    if (!c) return RVN_CAMPAIGN_ERR_ARG;
    const struct rvn_script_trigger *trig =
        rvn_script_bank_find_trigger(&c->scripts, kind, owner_or_subject, 0, NULL);
    if (!trig) return RVN_CAMPAIGN_ERR_DATA;
    if (rvn_script_vm_start(&c->vm, trig) != RVN_SCRIPT_OK) return RVN_CAMPAIGN_ERR_STATE;
    return RVN_CAMPAIGN_OK;
}

enum rvn_campaign_err rvn_campaign_choose(struct rvn_campaign *c, uint32_t choice_index) {
    if (!c) return RVN_CAMPAIGN_ERR_ARG;
    if (rvn_script_vm_choose(&c->vm, choice_index) != RVN_SCRIPT_OK) return RVN_CAMPAIGN_ERR_STATE;
    ++c->dialogue_choices;
    return RVN_CAMPAIGN_OK;
}

static void apply_vm_events(struct rvn_campaign *c) {
    for (uint32_t i = 0; i < c->vm.event_count && i < RVN_SCRIPT_MAX_EVENTS; ++i) {
        const struct rvn_script_event *ev = &c->vm.events[i];
        ++c->events_applied;
        if (ev->kind == RVN_SCRIPT_EV_POS) {
            if (is_hero_actor(c, ev->actor)) {
                c->hero.x = ev->x;
                c->hero.y = ev->y;
                c->hero.z = ev->z;
                ++c->teleports;
                sync_active_cube(c);
            }
        } else if (ev->kind == RVN_SCRIPT_EV_STAT && is_hero_actor(c, ev->actor)) {
            if (eq_ci(ev->key, "XP") && ev->value > 0) {
                if (rvn_char_sheet_add_xp(&c->sheet, ev->value) > 0)
                    rvn_char_sheet_apply_to_combatant(&c->sheet, &c->prog_rules,
                                                      &c->combat_rules, &c->hero);
            } else if (eq_ci(ev->key, "ATTACKLEVEL")) {
                c->attack_level = ev->value > 0 ? (uint32_t)ev->value : 0u;
                (void)rvn_script_vm_set_var(&c->vm, "__rvn_attack_level", ev->value > 0 ? ev->value : 0);
            } else if (eq_ci(ev->key, "GOLD")) {
                int64_t gold = (int64_t)c->inv.gold + ev->value;
                if (gold < 0) gold = 0;
                if (gold > INT32_MAX) gold = INT32_MAX;
                c->inv.gold = (uint32_t)gold;
            }
        }
    }
}

enum rvn_campaign_err rvn_campaign_step(struct rvn_campaign *c, int32_t move_dx,
                                       int32_t move_dy, int32_t move_dz) {
    if (!c) return RVN_CAMPAIGN_ERR_ARG;
    if (c->vm.control_enabled && rvn_combat_can_move(&c->hero)) {
        c->hero.x = clamp_i32_add(c->hero.x, move_dx);
        c->hero.y = clamp_i32_add(c->hero.y, move_dy);
        c->hero.z = clamp_i32_add(c->hero.z, move_dz);
    }
    size_t idx = 0;
    const struct rvn_script_trigger *cube =
        rvn_script_bank_find_cube(&c->scripts, NULL, c->hero.x, c->hero.y, c->hero.z, 0, &idx);
    if (!cube) {
        c->active_cube_valid = 0;
        c->active_cube_index = 0;
    } else if (!c->active_cube_valid || c->active_cube_index != (uint32_t)idx) {
        c->active_cube_valid = 1;
        c->active_cube_index = (uint32_t)idx;
        if (c->vm.state == RVN_SCRIPT_VM_IDLE || c->vm.state == RVN_SCRIPT_VM_DONE) {
            if (rvn_script_vm_start(&c->vm, cube) != RVN_SCRIPT_OK) return RVN_CAMPAIGN_ERR_STATE;
        }
    }
    rvn_script_vm_clear_events(&c->vm);
    if (c->vm.state == RVN_SCRIPT_VM_RUNNING || c->vm.state == RVN_SCRIPT_VM_WAIT_TICKS ||
        c->vm.state == RVN_SCRIPT_VM_WAIT_FADE) {
        struct rvn_script_query_ctx qctx = make_query_ctx(c);
        enum rvn_script_err err = rvn_script_vm_step(&c->vm, &qctx);
        if (err != RVN_SCRIPT_OK || c->vm.state == RVN_SCRIPT_VM_FAULT) return RVN_CAMPAIGN_ERR_STATE;
    }
    apply_vm_events(c);
    rvn_char_sheet_tick(&c->sheet, &c->hero);
    ++c->sim_tick;
    return RVN_CAMPAIGN_OK;
}

const char *rvn_campaign_dialog_text(const struct rvn_campaign *c, const char *cue) {
    if (!c || !cue || !*cue) return NULL;
    for (size_t i = 0; i < c->dialog_count; ++i) {
        if (eq_ci(c->dialogs[i].key, cue)) return c->dialogs[i].text;
    }
    return NULL;
}

int rvn_campaign_is_trigger_paused(const struct rvn_campaign *c, size_t trig_idx) {
    if (!c || !c->paused_triggers || trig_idx >= c->paused_count) return 0;
    return c->paused_triggers[trig_idx] != 0;
}

void rvn_campaign_set_trigger_paused(struct rvn_campaign *c, size_t trig_idx, int paused) {
    if (!c || !c->paused_triggers || trig_idx >= c->paused_count) return;
    c->paused_triggers[trig_idx] = paused ? 1u : 0u;
}

void rvn_campaign_sync_always_doc_filtered(struct rvn_campaign *c, int doc_index, int (*owner_ok)(void *user, const char *owner), void *owner_user) {
    if (!c) return;
    if (doc_index == c->always_doc_index) return;
    c->always_doc_index = doc_index;
    c->always_count = 0;
    for (size_t i = 0; i < RVN_CAMPAIGN_MAX_ALWAYS; ++i) {
        c->always_vms[i].state = RVN_SCRIPT_VM_IDLE;
        c->always_vms[i].frame_depth = 0;
        c->always_vms[i].wait_ticks = 0;
        rvn_script_vm_clear_events(&c->always_vms[i]);
    }
    int master_doc = rvn_script_bank_find_doc(&c->scripts, "master");
    int docs[2] = {doc_index, master_doc};
    for (size_t d = 0; d < 2; ++d) {
        if (d == 0 && (docs[0] < 0 || (size_t)docs[0] >= c->scripts.doc_count)) continue;
        if (d == 1 && (master_doc < 0 || master_doc == doc_index)) break;
        size_t pos = 0;
        while (c->always_count < RVN_CAMPAIGN_MAX_ALWAYS) {
            size_t found = 0;
            const struct rvn_script_trigger *trig = rvn_script_bank_find_trigger_doc(
                &c->scripts, docs[d], RVN_SCRIPT_TRIG_ALWAYS, NULL, pos, &found);
            if (!trig) break;
            int duplicate = 0;
            for (size_t i = 0; i < c->always_count; ++i)
                if (c->always_trig_idx[i] == found) { duplicate = 1; break; }
            if (duplicate || (owner_ok && !owner_ok(owner_user, trig->owner))) {
                pos = found + 1u;
                continue;
            }
            struct rvn_script_vm *vm = &c->always_vms[c->always_count];
            if (!vm->bank)
                rvn_script_vm_init(vm, &c->scripts);
            rvn_script_vm_sync_vars(vm, &c->vm);
            if (rvn_script_vm_start(vm, trig) == RVN_SCRIPT_OK) {
                c->always_trig_idx[c->always_count] = (uint32_t)found;
                ++c->always_count;
            }
            pos = found + 1u;
        }
    }
}

void rvn_campaign_sync_always_doc(struct rvn_campaign *c, int doc_index) {
    rvn_campaign_sync_always_doc_filtered(c, doc_index, NULL, NULL);
}

enum rvn_campaign_err rvn_campaign_step_always(struct rvn_campaign *c, const struct rvn_script_query_ctx *ctx_opt) {
    if (!c) return RVN_CAMPAIGN_ERR_ARG;
    for (uint32_t i = 0; i < c->always_count; ++i) {
        uint32_t tidx = c->always_trig_idx[i];
        struct rvn_script_vm *vm = &c->always_vms[i];
        rvn_script_vm_clear_events(vm);
        if (rvn_campaign_is_trigger_paused(c, tidx)) continue;
        if (rvn_script_vm_sync_vars(vm, &c->vm) != 0) return RVN_CAMPAIGN_ERR_OOM;
        if ((vm->state == RVN_SCRIPT_VM_IDLE || vm->state == RVN_SCRIPT_VM_DONE) &&
            tidx < c->scripts.trigger_count) {
            if (rvn_script_vm_start(vm, &c->scripts.triggers[tidx]) != RVN_SCRIPT_OK) {
                vm->state = RVN_SCRIPT_VM_DONE;
                rvn_campaign_set_trigger_paused(c, tidx, 1);
                continue;
            }
        }
        if (vm->state == RVN_SCRIPT_VM_RUNNING || vm->state == RVN_SCRIPT_VM_WAIT_TICKS ||
            vm->state == RVN_SCRIPT_VM_WAIT_FADE) {
            enum rvn_script_err se = rvn_script_vm_step(vm, ctx_opt);
            if (se != RVN_SCRIPT_OK || vm->state == RVN_SCRIPT_VM_FAULT) {
                vm->state = RVN_SCRIPT_VM_DONE;
                rvn_campaign_set_trigger_paused(c, tidx, 1);
                continue;
            }
            if (rvn_script_vm_sync_vars(&c->vm, vm) != 0) return RVN_CAMPAIGN_ERR_OOM;
        }
    }
    return RVN_CAMPAIGN_OK;
}

enum rvn_campaign_err rvn_campaign_record_checkpoint(struct rvn_campaign *c, const char *name) {
    if (!c || !name || !*name || strlen(name) >= RVN_CAMPAIGN_NAME_CAP) return RVN_CAMPAIGN_ERR_ARG;
    if (c->checkpoint_count >= RVN_CAMPAIGN_MAX_CHECKPOINTS) return RVN_CAMPAIGN_ERR_LIMIT;

    size_t i = c->checkpoint_count++;
    copy_str(c->checkpoints[i].name, sizeof c->checkpoints[i].name, name);
    c->checkpoints[i].tick = c->sim_tick;
    c->checkpoints[i].digest = rvn_campaign_digest(c);
    c->checkpoints[i].level_id = c->level_id;
    c->checkpoints[i].pos_x = c->hero.x;
    c->checkpoints[i].pos_y = c->hero.y;
    c->checkpoints[i].pos_z = c->hero.z;
    c->checkpoints[i].var_count = (uint32_t)c->vm.var_count;
    return RVN_CAMPAIGN_OK;
}

static const char *const hero_timer_vars[] = {
    "__rvn_hero_invis", "__rvn_hero_shield", "__rvn_hero_light",
    "__rvn_hero_paralyze", "__rvn_hero_iced"
};

enum rvn_campaign_err rvn_campaign_to_snapshot(const struct rvn_campaign *c,
                                               struct rvn_persist_snapshot *out) {
    if (!c || !out) return RVN_CAMPAIGN_ERR_ARG;
    if (c->inv.gold > (uint32_t)INT32_MAX || c->inv.bag_count > RVN_INV_CAP ||
        (unsigned)c->hero.facing >= 8u ||
        !memchr(c->module_name, '\0', sizeof c->module_name) ||
        !memchr(c->hero.name, '\0', sizeof c->hero.name)) return RVN_CAMPAIGN_ERR_STATE;

    struct rvn_persist_snapshot tmp;
    rvn_persist_snapshot_init(&tmp);
    tmp.rng_seed = c->rng.state;
    tmp.sim_tick = c->sim_tick;
    copy_str(tmp.module_name, sizeof tmp.module_name, c->module_name);
    copy_str(tmp.hero_name, sizeof tmp.hero_name, c->hero.name);
    tmp.level_id = c->level_id;
    tmp.pos_x = c->hero.x; tmp.pos_y = c->hero.y; tmp.pos_z = c->hero.z;
    tmp.facing = c->hero.facing;
    tmp.hp = c->hero.hp; tmp.max_hp = c->hero.max_hp;
    tmp.mana = c->hero.mana; tmp.max_mana = c->hero.max_mana;
    tmp.stamina = c->hero.stamina; tmp.max_stamina = c->hero.max_stamina;
    tmp.xp = c->sheet.xp; tmp.char_level = c->sheet.level;
    tmp.gold = (int32_t)c->inv.gold;
    for (size_t i = 0; i < sizeof tmp.stats / sizeof tmp.stats[0]; ++i)
        tmp.stats[i] = c->sheet.stats[i];
    for (size_t i = 0; i < sizeof tmp.skills / sizeof tmp.skills[0]; ++i)
        tmp.skills[i] = c->sheet.skills[i];

    for (size_t i = 0; i < c->inv.bag_count; ++i) {
        if (c->inv.bag[i].type_id > UINT16_MAX || tmp.item_count >= RVN_PERSIST_MAX_ITEMS)
            goto item_limit;
        tmp.items[tmp.item_count++] = (struct rvn_persist_item){
            .type_id = (uint16_t)c->inv.bag[i].type_id,
            .quantity = c->inv.bag[i].count};
    }
    for (size_t s = 0; s < sizeof c->inv.equipped_valid / sizeof c->inv.equipped_valid[0]; ++s) {
        if (!c->inv.equipped_valid[s]) continue;
        if (c->inv.equipped[s].type_id > UINT16_MAX || tmp.item_count >= RVN_PERSIST_MAX_ITEMS)
            goto item_limit;
        tmp.items[tmp.item_count++] = (struct rvn_persist_item){
            .type_id = (uint16_t)c->inv.equipped[s].type_id,
            .quantity = c->inv.equipped[s].count, .equipped = 1, .slot = (uint8_t)s};
    }

    enum rvn_persist_err err = rvn_persist_snapshot_sync_from_vm(&tmp, &c->vm);
    if (err != RVN_PERSIST_OK) {
        rvn_persist_snapshot_free(&tmp);
        if (err == RVN_PERSIST_ERR_OOM) return RVN_CAMPAIGN_ERR_OOM;
        if (err == RVN_PERSIST_ERR_LIMIT) return RVN_CAMPAIGN_ERR_LIMIT;
        return RVN_CAMPAIGN_ERR_DATA;
    }
    const uint16_t timers[] = {c->hero.invis_ticks, c->hero.shield_ticks,
        c->hero.light_ticks, c->hero.paralyze_ticks, c->hero.iced_ticks};
    for (size_t i = 0; i < sizeof timers / sizeof timers[0]; ++i) {
        if (!timers[i]) continue;
        err = rvn_persist_snapshot_set_var(&tmp, hero_timer_vars[i], (int32_t)timers[i]);
        if (err != RVN_PERSIST_OK) {
            rvn_persist_snapshot_free(&tmp);
            if (err == RVN_PERSIST_ERR_OOM) return RVN_CAMPAIGN_ERR_OOM;
            if (err == RVN_PERSIST_ERR_LIMIT) return RVN_CAMPAIGN_ERR_LIMIT;
            return RVN_CAMPAIGN_ERR_DATA;
        }
    }
    if (c->attack_level > 0u) {
        int32_t clamped = c->attack_level <= (uint32_t)INT32_MAX ? (int32_t)c->attack_level : INT32_MAX;
        err = rvn_persist_snapshot_set_var(&tmp, "__rvn_attack_level", clamped);
        if (err != RVN_PERSIST_OK) {
            rvn_persist_snapshot_free(&tmp);
            if (err == RVN_PERSIST_ERR_OOM) return RVN_CAMPAIGN_ERR_OOM;
            if (err == RVN_PERSIST_ERR_LIMIT) return RVN_CAMPAIGN_ERR_LIMIT;
            return RVN_CAMPAIGN_ERR_DATA;
        }
    }
    rvn_persist_snapshot_free(out);
    *out = tmp;
    return RVN_CAMPAIGN_OK;

item_limit:
    rvn_persist_snapshot_free(&tmp);
    return RVN_CAMPAIGN_ERR_LIMIT;
}

enum rvn_campaign_err rvn_campaign_from_snapshot(struct rvn_campaign *c,
                                                 const struct rvn_persist_snapshot *snap) {
    if (!c || !snap) return RVN_CAMPAIGN_ERR_ARG;
    if (snap->item_count > RVN_PERSIST_MAX_ITEMS || snap->gold < 0 || (unsigned)snap->facing >= 8u ||
        snap->max_hp < 0 || snap->max_mana < 0 || snap->max_stamina < 0 || snap->char_level < 0 ||
        !memchr(snap->module_name, '\0', sizeof snap->module_name) ||
        !memchr(snap->hero_name, '\0', sizeof snap->hero_name) ||
        strlen(snap->hero_name) >= sizeof c->hero.name) return RVN_CAMPAIGN_ERR_DATA;

    struct rvn_inventory next_inv;
    rvn_inv_init(&next_inv, (uint32_t)snap->gold);
    for (size_t i = 0; i < snap->item_count; ++i) {
        const struct rvn_persist_item *it = &snap->items[i];
        if (it->quantity == 0) return RVN_CAMPAIGN_ERR_DATA;
        struct rvn_item_stack stack = {.type_id = it->type_id, .count = it->quantity};
        if (it->equipped) {
            if (it->slot >= RVN_EQ_SLOTS || next_inv.equipped_valid[it->slot])
                return RVN_CAMPAIGN_ERR_DATA;
            next_inv.equipped_valid[it->slot] = 1;
            next_inv.equipped[it->slot] = stack;
        } else {
            if (next_inv.bag_count >= RVN_INV_CAP) return RVN_CAMPAIGN_ERR_LIMIT;
            next_inv.bag[next_inv.bag_count++] = stack;
        }
    }

    enum rvn_persist_err err = rvn_persist_snapshot_sync_to_vm(snap, &c->vm);
    if (err != RVN_PERSIST_OK) {
        if (err == RVN_PERSIST_ERR_OOM) return RVN_CAMPAIGN_ERR_OOM;
        if (err == RVN_PERSIST_ERR_LIMIT) return RVN_CAMPAIGN_ERR_LIMIT;
        return RVN_CAMPAIGN_ERR_DATA;
    }
    uint16_t timers[sizeof hero_timer_vars / sizeof hero_timer_vars[0]] = {0};
    size_t kept = 0;
    for (size_t i = 0; i < c->vm.var_count; ++i) {
        size_t j = 0;
        while (j < sizeof timers / sizeof timers[0] &&
               strcmp(c->vm.vars[i].name, hero_timer_vars[j]) != 0) ++j;
        if (j < sizeof timers / sizeof timers[0]) {
            int32_t value = c->vm.vars[i].value;
            timers[j] = value <= 0 ? 0u : value > UINT16_MAX ? UINT16_MAX : (uint16_t)value;
        } else {
            c->vm.vars[kept++] = c->vm.vars[i];
        }
    }
    c->vm.var_count = kept;
    c->attack_level = 0u;
    int32_t atk_lvl = 0;
    if (rvn_script_vm_get_var(&c->vm, "__rvn_attack_level", &atk_lvl) && atk_lvl > 0)
        c->attack_level = (uint32_t)atk_lvl;
    c->vm.state = RVN_SCRIPT_VM_IDLE; c->vm.last_err = RVN_SCRIPT_OK;
    c->vm.active_doc = 0; c->vm.active_root = 0; c->vm.wait_ticks = 0;
    c->vm.fade_alpha = 0; c->vm.fade_target = 0; c->vm.control_enabled = 1;
    c->vm.frame_depth = 0; c->vm.choice_count = 0; c->vm.selected_choice = -1;
    rvn_script_vm_clear_events(&c->vm);
    c->always_doc_index = -1;
    c->always_count = 0;
    if (c->paused_triggers && c->paused_count > 0)
        memset(c->paused_triggers, 0, c->paused_count * sizeof *c->paused_triggers);
    for (size_t i = 0; i < RVN_CAMPAIGN_MAX_ALWAYS; ++i) {
        c->always_vms[i].state = RVN_SCRIPT_VM_IDLE;
        c->always_vms[i].frame_depth = 0;
        c->always_vms[i].wait_ticks = 0;
        rvn_script_vm_clear_events(&c->always_vms[i]);
    }

    rvn_inv_clear_applied(&c->inv, &c->hero);
    c->inv = next_inv;
    rvn_inv_sync_equipment(&c->inv, &c->items, &c->hero);
    c->hero.invis_ticks = timers[0]; c->hero.shield_ticks = timers[1];
    c->hero.light_ticks = timers[2]; c->hero.paralyze_ticks = timers[3];
    c->hero.iced_ticks = timers[4]; c->hero.hold_block = 0u;
    c->rng.state = snap->rng_seed; c->sim_tick = snap->sim_tick;
    copy_str(c->module_name, sizeof c->module_name, snap->module_name);
    copy_str(c->hero.name, sizeof c->hero.name, snap->hero_name);
    c->level_id = snap->level_id;
    c->hero.x = snap->pos_x; c->hero.y = snap->pos_y; c->hero.z = snap->pos_z;
    c->hero.facing = (enum rvn_facing)snap->facing;
    c->hero.hp = snap->hp; c->hero.max_hp = snap->max_hp;
    c->hero.mana = snap->mana; c->hero.max_mana = snap->max_mana;
    c->hero.stamina = snap->stamina; c->hero.max_stamina = snap->max_stamina;
    c->sheet.xp = snap->xp; c->sheet.level = snap->char_level;
    c->sheet.spell_cooldown = 0;
    c->sheet.poison_ticks = 0;
    for (size_t i = 0; i < sizeof snap->stats / sizeof snap->stats[0]; ++i)
        c->sheet.stats[i] = snap->stats[i];
    for (size_t i = 0; i < sizeof snap->skills / sizeof snap->skills[0]; ++i)
        c->sheet.skills[i] = snap->skills[i];
    sync_active_cube(c);
    return RVN_CAMPAIGN_OK;
}

static void hash_str(struct rvn_hash *h, const char *s, size_t cap) {
    const char *end = memchr(s, '\0', cap);
    size_t len = end ? (size_t)(end - s) : cap;
    rvn_hash_u32(h, (uint32_t)len);
    rvn_hash_bytes(h, s, len);
}

void rvn_campaign_hash(const struct rvn_campaign *c, struct rvn_hash *h) {
    if (!c || !h) return;
    rvn_script_bank_hash(&c->scripts, h);
    hash_str(h, c->module_name, sizeof c->module_name);
    hash_str(h, c->hero.name, sizeof c->hero.name);
    rvn_hash_u64(h, c->rng.state); rvn_hash_u64(h, c->sim_tick);
    rvn_hash_u32(h, (uint32_t)c->level_id);
    rvn_hash_u32(h, (uint32_t)c->hero.x); rvn_hash_u32(h, (uint32_t)c->hero.y);
    rvn_hash_u32(h, (uint32_t)c->hero.z); rvn_hash_u32(h, (uint32_t)c->hero.facing);
    rvn_hash_u32(h, (uint32_t)c->hero.hp); rvn_hash_u32(h, (uint32_t)c->hero.max_hp);
    rvn_hash_u32(h, (uint32_t)c->hero.mana); rvn_hash_u32(h, (uint32_t)c->hero.max_mana);
    rvn_hash_u32(h, (uint32_t)c->hero.stamina); rvn_hash_u32(h, (uint32_t)c->hero.max_stamina);
    rvn_hash_u32(h, (uint32_t)c->sheet.level); rvn_hash_u32(h, (uint32_t)c->sheet.xp);
    for (size_t i = 0; i < RVN_STAT_COUNT; ++i) rvn_hash_u32(h, (uint32_t)c->sheet.stats[i]);
    for (size_t i = 0; i < RVN_SKILL_COUNT; ++i) rvn_hash_u32(h, (uint32_t)c->sheet.skills[i]);
    rvn_hash_u32(h, c->inv.gold);
    uint32_t bag = c->inv.bag_count <= RVN_INV_CAP ? (uint32_t)c->inv.bag_count : RVN_INV_CAP;
    rvn_hash_u32(h, bag);
    for (uint32_t i = 0; i < bag; ++i) {
        rvn_hash_u32(h, c->inv.bag[i].type_id); rvn_hash_u32(h, c->inv.bag[i].count);
    }
    for (size_t s = 0; s < RVN_EQ_SLOTS; ++s) {
        rvn_hash_u32(h, c->inv.equipped_valid[s] ? 1u : 0u);
        if (c->inv.equipped_valid[s]) {
            rvn_hash_u32(h, c->inv.equipped[s].type_id); rvn_hash_u32(h, c->inv.equipped[s].count);
        }
    }
    uint32_t vc = (c->vm.vars && c->vm.var_count <= RVN_PERSIST_MAX_VARS) ? (uint32_t)c->vm.var_count : 0u;
    rvn_hash_u32(h, vc);
    for (uint32_t i = 0; i < vc; ++i) {
        hash_str(h, c->vm.vars[i].name, sizeof c->vm.vars[i].name);
        rvn_hash_u32(h, (uint32_t)c->vm.vars[i].value);
    }
}

uint64_t rvn_campaign_digest(const struct rvn_campaign *c) {
    struct rvn_hash h;
    rvn_hash_init(&h);
    rvn_campaign_hash(c, &h);
    return rvn_hash_digest(&h);
}
