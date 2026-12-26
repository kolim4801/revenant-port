/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/campaign.h"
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
    rvn_sav_init(&c->retail_sav_template);
    rvn_chr_init(&c->retail_chr_template);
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
    rvn_sav_free(&c->retail_sav_template);
    rvn_chr_free(&c->retail_chr_template);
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
            else {
                err = rvn_campaign_capture_sav_template(c, &sav);
                if (!c->module_name[0] && memchr(sav.module_name, '\0', sizeof sav.module_name))
                    copy_str(c->module_name, sizeof c->module_name, sav.module_name);
            }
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

static int32_t next_level_xp(int32_t level) {
    int64_t sum = (int64_t)level * (level + 1LL) / 2;
    return sum > INT32_MAX / 1000 ? INT32_MAX : (int32_t)(sum * 1000);
}

static enum rvn_campaign_err save_error(enum rvn_save_err err) {
    if (err == RVN_SAVE_ERR_OOM) return RVN_CAMPAIGN_ERR_OOM;
    if (err == RVN_SAVE_ERR_LIMIT) return RVN_CAMPAIGN_ERR_LIMIT;
    return RVN_CAMPAIGN_ERR_DATA;
}

enum rvn_campaign_err rvn_campaign_capture_sav_template(struct rvn_campaign *c,
                                                        const struct rvn_sav *sav) {
    if (!c || !sav) return RVN_CAMPAIGN_ERR_ARG;
    enum rvn_save_err err = rvn_sav_clone(sav, &c->retail_sav_template);
    if (err != RVN_SAVE_OK) return save_error(err);
    c->has_retail_sav_template = 1;
    c->retail_items_source = 0;
    return RVN_CAMPAIGN_OK;
}

static uint32_t retail_u32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

enum {
    RETAIL_ITEM_BASE = 62,
    RETAIL_ITEM_STAT = 8,
    RETAIL_ITEM_WITH_AMOUNT = RETAIL_ITEM_BASE + RETAIL_ITEM_STAT
};
static const uint8_t retail_item_sig[] = {0xc0, 0x04, 0x40, 0x00};
static const uint8_t retail_amount_tag[] = {'A' ^ 0x80, 'M' ^ 0x80, 'T' ^ 0x80, 0x80};
static const uint8_t retail_eqsl_tag[] = {'E' ^ 0x80, 'Q' ^ 0x80, 'S' ^ 0x80, 'L' ^ 0x80};

static size_t retail_item_len(const uint8_t *item, size_t avail) {
    static const uint8_t ff4[] = {0xff, 0xff, 0xff, 0xff};
    static const uint8_t zeros[12] = {0};
    if (avail < RETAIL_ITEM_BASE) return 0;
    if (memcmp(item + 12, retail_item_sig, sizeof retail_item_sig)) return 0;
    if (memcmp(item + 45, ff4, sizeof ff4)) return 0;
    if (memcmp(item + 16, zeros, sizeof zeros) || memcmp(item + 59, zeros, 2)) return 0;
    unsigned int cls = (unsigned int)item[0] | (unsigned int)item[1] << 8;
    if (cls < 1u || cls > 32u) return 0;
    size_t len = RETAIL_ITEM_BASE + (size_t)item[61] * RETAIL_ITEM_STAT;
    if (len > avail) return 0;
    for (size_t i = 0; i < item[61]; ++i) {
        const uint8_t *tag = item + RETAIL_ITEM_BASE + i * RETAIL_ITEM_STAT + 4u;
        int padded = 0;
        for (size_t j = 0; j < 4u; ++j) {
            unsigned int ch = tag[j] ^ 0x80u;
            if (ch == 0u) {
                if (j == 0u) return 0;
                padded = 1;
            } else if (padded || !((ch >= 'A' && ch <= 'Z') ||
                                   (ch >= '0' && ch <= '9'))) {
                return 0;
            }
        }
    }
    return len;
}

static size_t retail_stat_offset(const uint8_t *item, size_t len, const uint8_t tag[4]) {
    for (size_t off = len; off > RETAIL_ITEM_BASE;) {
        off -= RETAIL_ITEM_STAT;
        if (!memcmp(item + off + 4, tag, 4))
            return off;
    }
    return 0;
}

static int retail_item_is_gold(const uint8_t *item) {
    return item[0] == 8 && item[1] == 0;
}

static size_t item_scan_start(const uint8_t *tail, size_t sub_off, size_t sub_end) {
    if (sub_off <= sub_end && !retail_item_len(tail + sub_off, sub_end - sub_off) &&
        sub_end - sub_off >= 2u && tail[sub_off] == 1u && tail[sub_off + 1u] > 0u &&
        2u + tail[sub_off + 1u] <= sub_end - sub_off)
        return sub_off + 2u + tail[sub_off + 1u];
    return sub_off;
}

static void retail_write_u32(uint8_t *p, uint32_t value) {
    for (size_t i = 0; i < 4; ++i) {
        p[i] = (uint8_t)value;
        value >>= 8;
    }
}

static void retail_write_amount(uint8_t *entry, uint32_t count) {
    retail_write_u32(entry, count);
    memcpy(entry + 4, retail_amount_tag, sizeof retail_amount_tag);
}

static void retail_build_item(uint8_t *item, uint8_t cls, uint32_t type, uint32_t count) {
    memset(item, 0, RETAIL_ITEM_BASE);
    item[0] = cls;
    retail_write_u32(item + 2, type);
    memcpy(item + 12, retail_item_sig, sizeof retail_item_sig);
    memset(item + 45, 0xff, 4);
    item[58] = 1;
    item[61] = 1;
    retail_write_amount(item + RETAIL_ITEM_BASE, count);
}

static uint8_t retail_item_class_id(const struct rvn_item_catalog *items, uint32_t type_id) {
    const struct rvn_item_def *def = rvn_item_catalog_find_type(items, type_id);
    if (!def) return 1;
    switch (def->item_class) {
    case RVN_ITEM_WEAPON: return 1;
    case RVN_ITEM_ARMOR: return 2;
    case RVN_ITEM_TALISMAN: return 3;
    case RVN_ITEM_FOOD: return 4;
    case RVN_ITEM_CONTAINER: return 5;
    case RVN_ITEM_LIGHTSOURCE: return 6;
    case RVN_ITEM_TOOL: return 7;
    case RVN_ITEM_MONEY: return 8;
    case RVN_ITEM_KEY: return 16;
    case RVN_ITEM_AMMO: return 17;
    case RVN_ITEM_SCROLL: return 18;
    case RVN_ITEM_RANGEDWEAPON: return 19;
    case RVN_ITEM_POTION: return 21;
    case RVN_ITEM_INVCONTAINER: return 22;
    default: return 1;
    }
}

static enum rvn_campaign_err import_item_record(const struct rvn_campaign *c, const uint8_t *item,
                                                 size_t len, struct rvn_inventory *inv) {
    size_t amount = retail_stat_offset(item, len, retail_amount_tag);
    uint32_t count = amount ? retail_u32(item + amount) : 1u;
    uint32_t type = retail_u32(item + 2);
    if (retail_item_is_gold(item)) {
        inv->gold = count > UINT32_MAX - inv->gold ? UINT32_MAX : inv->gold + count;
    } else {
        if (count > INT32_MAX || !count) count = 1;
        const struct rvn_item_def *it = rvn_item_catalog_find_type(&c->items, type);
        if (it) {
            size_t slot_off = retail_stat_offset(item, len, retail_eqsl_tag);
            uint32_t slot = slot_off ? retail_u32(item + slot_off) : 0;
            if (slot >= 1 && slot <= RVN_EQ_SLOTS && it->eq_slot == (int32_t)(slot - 1) &&
                count == 1u && !inv->equipped_valid[slot - 1]) {
                inv->equipped[slot - 1] = (struct rvn_item_stack){ .type_id = type, .count = count };
                inv->equipped_valid[slot - 1] = 1;
            } else if (rvn_inv_add(inv, &c->items, type, count) != 0)
                return RVN_CAMPAIGN_ERR_LIMIT;
        }
    }
    return RVN_CAMPAIGN_OK;
}

enum { RETAIL_RECORD_CAP = 512, RETAIL_TREE_DEPTH = 64 };
struct retail_record { size_t off, len, count_off, subtree_end; int has_children; };
struct retail_region {
    struct retail_record records[RETAIL_RECORD_CAP];
    size_t count, start, end;
    int framed;
};

static int parse_item_tree(const uint8_t *tail, size_t end, size_t *cur,
                           struct retail_region *region, unsigned depth) {
    if (depth >= RETAIL_TREE_DEPTH || *cur > end || end - *cur < 4u) return 0;
    size_t count_off = *cur;
    uint32_t count = retail_u32(tail + *cur);
    *cur += 4u;
    if (count > 256u) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (*cur > end || end - *cur < 2u || tail[*cur] || tail[*cur + 1u] ||
            region->count == RETAIL_RECORD_CAP) return 0;
        *cur += 2u;
        size_t len = retail_item_len(tail + *cur, end - *cur);
        if (!len) return 0;
        size_t index = region->count++;
        region->records[index] = (struct retail_record){ .off = *cur, .len = len, .count_off = count_off };
        *cur += len;
        if (*cur < end && !(end - *cur >= 2u && !tail[*cur] && !tail[*cur + 1u] &&
                             retail_item_len(tail + *cur + 2u, end - *cur - 2u))) {
            region->records[index].has_children = 1;
            if (!parse_item_tree(tail, end, cur, region, depth + 1u)) return 0;
        }
        region->records[index].subtree_end = *cur;
    }
    return 1;
}

static int has_item_signature(const uint8_t *tail, size_t from, size_t to) {
    static const uint8_t ff4[4] = {0xff, 0xff, 0xff, 0xff};
    static const uint8_t zeros[12] = {0};
    for (size_t p = from; to - p >= RETAIL_ITEM_BASE; ++p) {
        unsigned cls = (unsigned)tail[p] | (unsigned)tail[p + 1u] << 8;
        if (cls >= 1u && cls <= 32u &&
            !memcmp(tail + p + 12u, retail_item_sig, sizeof retail_item_sig) &&
            !memcmp(tail + p + 45u, ff4, sizeof ff4) &&
            !memcmp(tail + p + 16u, zeros, sizeof zeros) &&
            !memcmp(tail + p + 59u, zeros, 2u)) return 1;
    }
    return 0;
}

static int find_item_region(const uint8_t *tail, size_t start, size_t end,
                             struct retail_region *region) {
    memset(region, 0, sizeof *region);
    region->start = end;
    region->end = end;
    size_t cur = start;
    while (cur < end && region->count < RETAIL_RECORD_CAP) {
        size_t len = retail_item_len(tail + cur, end - cur);
        if (!len) break;
        region->records[region->count++] = (struct retail_record){ .off = cur, .len = len, .subtree_end = cur + len };
        cur += len;
    }
    if (region->count && !has_item_signature(tail, cur, end)) {
        region->start = start; region->end = cur; region->framed = 0; return 0;
    }
    if (end - start >= 4u) {
        for (size_t p = start; p <= end - 4u; ++p) {
            region->count = 0;
            cur = p;
            if (parse_item_tree(tail, end, &cur, region, 0) && cur == end && region->count) {
                if (has_item_signature(tail, start, p)) { region->count = 0; return -1; }
                region->start = p;
                region->framed = 1;
                return 0;
            }
        }
    }
    region->count = 0;
    if (has_item_signature(tail, start, end)) return -1;
    return 0;
}

static enum rvn_campaign_err parse_items(const struct rvn_campaign *c, const uint8_t *tail, size_t pos, size_t end, struct rvn_inventory *out) {
    struct rvn_inventory next_inv;
    rvn_inv_init(&next_inv, 0);
    if (pos > end) return RVN_CAMPAIGN_ERR_DATA;
    size_t scan_start = item_scan_start(tail, pos, end);
    struct retail_region region;
    if (find_item_region(tail, scan_start, end, &region) != 0) return RVN_CAMPAIGN_ERR_DATA;
    for (size_t i = 0; i < region.count; ++i) {
        const struct retail_record *record = &region.records[i];
        enum rvn_campaign_err err = import_item_record(c, tail + record->off, record->len, &next_inv);
        if (err != RVN_CAMPAIGN_OK) return err;
    }
    *out = next_inv;
    return RVN_CAMPAIGN_OK;
}

static enum rvn_campaign_err import_items(struct rvn_campaign *c, const uint8_t *tail, size_t pos, size_t end) {
    struct rvn_inventory next_inv;
    enum rvn_campaign_err err = parse_items(c, tail, pos, end, &next_inv);
    if (err != RVN_CAMPAIGN_OK) return err;
    rvn_inv_clear_applied(&c->inv, &c->hero);
    c->inv = next_inv;
    rvn_inv_sync_equipment(&c->inv, &c->items, &c->hero);
    return RVN_CAMPAIGN_OK;
}

static enum rvn_campaign_err sync_export_items(const struct rvn_campaign *c,
                                                struct rvn_sav *sav, struct rvn_chr *chr) {
    struct { struct rvn_item_stack stack; int8_t eq_slot; } desired[RVN_EQ_SLOTS + RVN_INV_CAP];
    size_t desired_count = 0;
    for (size_t i = 0; i < RVN_EQ_SLOTS; ++i)
        if (c->inv.equipped_valid[i] && c->inv.equipped[i].count)
            { desired[desired_count].stack = c->inv.equipped[i]; desired[desired_count++].eq_slot = (int8_t)i; }
    if (c->inv.bag_count > RVN_INV_CAP) return RVN_CAMPAIGN_ERR_DATA;
    for (size_t i = 0; i < c->inv.bag_count; ++i)
        if (c->inv.bag[i].count)
            { desired[desired_count].stack = c->inv.bag[i]; desired[desired_count++].eq_slot = -1; }
    uint32_t remaining_gold = c->inv.gold;
    /* SAV import clears the CHR template; CHR import replaces the SAV inventory. */
    int use_other = (!sav && c->retail_items_source == 1 && c->has_retail_sav_template) ||
                             (sav && c->retail_items_source == 2 && c->has_retail_chr_template);

    const uint8_t *tail;
    size_t sub_off, sub_end, body_size;
    if (sav) {
        struct rvn_sav_player_info p;
        if (!rvn_sav_inspect_player(sav, &p)) return RVN_CAMPAIGN_ERR_DATA;
        size_t prefix_size = 20u + p.name_len;
        size_t tail_start = p.tail_off + 12u + prefix_size;
        tail = sav->tail + tail_start;
        sub_off = p.items_off - tail_start;
        sub_end = p.body_size - prefix_size;
        body_size = p.body_size;
    } else {
        if (chr->tail_len < 37u || rvn_chr_stat_count(chr) != chr->tail[36])
            return remaining_gold || desired_count ? RVN_CAMPAIGN_ERR_DATA : RVN_CAMPAIGN_OK;
        tail = chr->tail;
        sub_off = 37u + 8u * tail[36];
        sub_end = chr->tail_len;
        body_size = chr->body_size;
        if (sub_off > sub_end || sub_end != body_size - (20u + chr->name_len))
            return RVN_CAMPAIGN_ERR_DATA;
    }

    /* Each desired stack can add one record; Money can require three. */
    uint8_t rebuilt[2u * UINT16_MAX + (UINT16_MAX / RETAIL_ITEM_BASE) * RETAIL_ITEM_STAT +
                    (RVN_EQ_SLOTS + RVN_INV_CAP) * (RETAIL_ITEM_WITH_AMOUNT + RETAIL_ITEM_STAT) + 3u * RETAIL_ITEM_WITH_AMOUNT + 2u * (RVN_EQ_SLOTS + RVN_INV_CAP + 3u) + 4u];
    size_t scan_start = item_scan_start(tail, sub_off, sub_end);
    struct retail_region region;
    if (find_item_region(tail, scan_start, sub_end, &region) != 0) return RVN_CAMPAIGN_ERR_DATA;
    size_t used = region.start - sub_off;
    memcpy(rebuilt, tail + sub_off, used);
    const uint8_t *src_tail = tail;
    size_t src_end = sub_end;
    struct retail_region src_region = region;
    if (use_other) {
        const uint8_t *other_tail;
        size_t other_off, other_end;
        int have_other = 0;
        if (!sav) {
            const struct rvn_sav *other = &c->retail_sav_template;
            struct rvn_sav_player_info p;
            if (rvn_sav_inspect_player(other, &p)) {
                size_t prefix_size = 20u + p.name_len;
                size_t tail_start = p.tail_off + 12u + prefix_size;
                other_tail = other->tail + tail_start;
                other_off = p.items_off - tail_start;
                other_end = p.body_size - prefix_size;
                have_other = 1;
            }
        } else {
            const struct rvn_chr *other = &c->retail_chr_template;
            if (other->tail_len < 37u || rvn_chr_stat_count(other) != other->tail[36])
                return RVN_CAMPAIGN_ERR_DATA;
            other_tail = other->tail;
            other_off = 37u + 8u * other_tail[36];
            other_end = other->tail_len;
            if (other_off > other_end) return RVN_CAMPAIGN_ERR_DATA;
            have_other = 1;
        }
        if (have_other) {
            struct retail_region other_region;
            size_t other_start = item_scan_start(other_tail, other_off, other_end);
            if (find_item_region(other_tail, other_start, other_end, &other_region) != 0)
                return RVN_CAMPAIGN_ERR_DATA;
            src_tail = other_tail;
            src_end = other_end;
            src_region = other_region;
        }
    }
    int wrap_flat = !src_region.framed && src_region.count > 0 && region.start > scan_start;
    int emit_framed = src_region.framed || wrap_flat || (src_region.count == 0 && (remaining_gold || desired_count));
    int copied_dst_suffix = 0;
    if (emit_framed && region.end < sub_end) {
        memcpy(rebuilt + used, tail + region.end, sub_end - region.end);
        used += sub_end - region.end;
        copied_dst_suffix = 1;
    }
    size_t root_off = src_region.framed ? used : SIZE_MAX;
    if (wrap_flat) {
        root_off = used;
        retail_write_u32(rebuilt + used, 0u);
        used += 4u;
    }
    size_t count_map[RETAIL_RECORD_CAP];
    for (size_t i = 0; i < src_region.count; ++i) count_map[i] = SIZE_MAX;
    size_t exact_off[RVN_EQ_SLOTS + RVN_INV_CAP];
    for (size_t i = 0; i < desired_count; ++i) exact_off[i] = SIZE_MAX;
    uint32_t tmpl_gold = 0;
    int has_gold_rec = 0;
    for (size_t r = 0; r < src_region.count; ++r) {
        size_t item_off = src_region.records[r].off;
        const uint8_t *item = src_tail + item_off;
        size_t len = src_region.records[r].len;
        uint32_t type = retail_u32(item + 2);
        if (retail_item_is_gold(item)) {
            size_t amount_off = retail_stat_offset(item, len, retail_amount_tag);
            uint32_t amount = amount_off ? retail_u32(item + amount_off) : 1u;
            tmpl_gold = amount > UINT32_MAX - tmpl_gold ? UINT32_MAX : tmpl_gold + amount;
            has_gold_rec = 1;
            continue;
        }
        if (!rvn_item_catalog_find_type(&c->items, type)) continue;
        size_t slot_off = retail_stat_offset(item, len, retail_eqsl_tag);
        uint32_t eqsl_val = slot_off ? retail_u32(item + slot_off) : 0u;
        int8_t tmpl_slot = eqsl_val >= 1u && eqsl_val <= RVN_EQ_SLOTS ?
            (int8_t)(eqsl_val - 1u) : -1;
        for (size_t i = 0; i < desired_count; ++i) {
            if (exact_off[i] == SIZE_MAX && desired[i].stack.type_id == type &&
                desired[i].eq_slot == tmpl_slot) {
                exact_off[i] = item_off;
                break;
            }
        }
    }
    int preserve_gold = has_gold_rec && tmpl_gold == remaining_gold;
    if (preserve_gold) remaining_gold = 0;
    size_t kept_records = 0;
    size_t pos = src_region.start;
    for (size_t r = 0; r < src_region.count; ++r) {
        const struct retail_record *record = &src_region.records[r];
        size_t item_off = record->off;
        const uint8_t *item = src_tail + item_off;
        size_t len = record->len;
        size_t prefix = src_region.framed ? item_off - 2u : item_off;
        for (size_t j = 0; j < src_region.count; ++j)
            if (src_region.framed && count_map[j] == SIZE_MAX && src_region.records[j].count_off >= pos &&
                src_region.records[j].count_off + 4u <= prefix)
                count_map[j] = used + src_region.records[j].count_off - pos;
        memcpy(rebuilt + used, src_tail + pos, prefix - pos);
        used += prefix - pos;
        pos = item_off + len;

        uint32_t count = 0;
        int8_t eq_slot = -1;
        int is_gold = retail_item_is_gold(item);
        uint32_t type = retail_u32(item + 2);
        if (is_gold && !preserve_gold) {
            count = remaining_gold > (uint32_t)INT32_MAX ? (uint32_t)INT32_MAX : remaining_gold;
            remaining_gold -= count;
            if (!count) goto omit_record;
        } else if (!is_gold && rvn_item_catalog_find_type(&c->items, type)) {
            for (int pass = 0; pass < 2 && !count; ++pass) {
                for (size_t i = 0; i < desired_count; ++i) {
                    if (!desired[i].stack.count ||
                        (pass == 0 && exact_off[i] != item_off) ||
                        (pass == 1 && (exact_off[i] != SIZE_MAX ||
                                       desired[i].stack.type_id != type))) continue;
                    count = desired[i].stack.count;
                    eq_slot = desired[i].eq_slot;
                    desired[i].stack.count = 0;
                    break;
                }
            }
            if (!count) goto omit_record;
        }

        ++kept_records;
        if (src_region.framed || wrap_flat) { rebuilt[used++] = 0; rebuilt[used++] = 0; }
        uint8_t *out = rebuilt + used;
        memcpy(out, item, len);
        used += len;
        if (!count) continue;
        size_t amount = retail_stat_offset(item, len, retail_amount_tag);
        if (amount) {
            retail_write_u32(out + amount, count);
        } else if (is_gold || count > 1) {
            if (out[61] == UINT8_MAX) return RVN_CAMPAIGN_ERR_LIMIT;
            ++out[61];
            retail_write_amount(out + len, count);
            used += RETAIL_ITEM_STAT;
        }
        if (!is_gold) {
            size_t slot_off = retail_stat_offset(item, len, retail_eqsl_tag);
            if (slot_off) retail_write_u32(out + slot_off, eq_slot >= 0 ? (uint32_t)eq_slot + 1u : 0u);
            else if (eq_slot >= 0) {
                if (out[61] == UINT8_MAX) return RVN_CAMPAIGN_ERR_LIMIT;
                ++out[61];
                retail_write_u32(rebuilt + used, (uint32_t)eq_slot + 1u);
                memcpy(rebuilt + used + 4, retail_eqsl_tag, sizeof retail_eqsl_tag);
                used += RETAIL_ITEM_STAT;
            }
        }
        continue;
    omit_record:
        if (src_region.framed) {
            if (count_map[r] == SIZE_MAX) return RVN_CAMPAIGN_ERR_DATA;
            uint32_t n = retail_u32(rebuilt + count_map[r]);
            uint32_t child_count = 0;
            if (record->has_children) {
                size_t child_count_off = item_off + len;
                child_count = retail_u32(src_tail + child_count_off);
                pos = child_count_off + 4u;
                for (size_t d = r + 1u; d < src_region.count; ++d)
                    if (src_region.records[d].count_off == child_count_off)
                        count_map[d] = count_map[r];
            }
            if (n < 1u || n - 1u > 256u || child_count > 256u - (n - 1u))
                return RVN_CAMPAIGN_ERR_LIMIT;
            retail_write_u32(rebuilt + count_map[r], (n - 1u) + child_count);
        }
    }
    memcpy(rebuilt + used, src_tail + pos, src_region.end - pos);
    used += src_region.end - pos;
    size_t appended = 0;
    if (src_region.start == src_end && (remaining_gold || desired_count)) {
        root_off = used;
        retail_write_u32(rebuilt + used, 0);
        used += 4u;
    }

    while (remaining_gold > 0) {

        uint32_t chunk = remaining_gold > (uint32_t)INT32_MAX ? (uint32_t)INT32_MAX : remaining_gold;
        remaining_gold -= chunk;
        if (root_off != SIZE_MAX) { rebuilt[used++] = 0; rebuilt[used++] = 0; }
        ++appended;
        retail_build_item(rebuilt + used, 8, 0, chunk);
        used += RETAIL_ITEM_WITH_AMOUNT;
    }
    for (size_t i = 0; i < desired_count; ++i) {
        if (!desired[i].stack.count) continue;
        if (root_off != SIZE_MAX) { rebuilt[used++] = 0; rebuilt[used++] = 0; }
        ++appended;
        retail_build_item(rebuilt + used, retail_item_class_id(&c->items, desired[i].stack.type_id),
                          desired[i].stack.type_id, desired[i].stack.count);
        used += RETAIL_ITEM_WITH_AMOUNT;
        if (desired[i].eq_slot >= 0) {
            rebuilt[used - RETAIL_ITEM_WITH_AMOUNT + 61]++;
            retail_write_u32(rebuilt + used, (uint32_t)desired[i].eq_slot + 1u);
            memcpy(rebuilt + used + 4, retail_eqsl_tag, sizeof retail_eqsl_tag);
            used += RETAIL_ITEM_STAT;
        }
    }

    if (!copied_dst_suffix) {
        memcpy(rebuilt + used, tail + region.end, sub_end - region.end);
        used += sub_end - region.end;
    }

    if (kept_records + appended > RETAIL_RECORD_CAP) return RVN_CAMPAIGN_ERR_LIMIT;
    if (wrap_flat) {
        if (kept_records + appended > 256u) return RVN_CAMPAIGN_ERR_LIMIT;
        retail_write_u32(rebuilt + root_off, (uint32_t)(kept_records + appended));
    } else if (root_off != SIZE_MAX && appended) {
        uint32_t root_count = retail_u32(rebuilt + root_off);
        if (root_count > 256u || appended > 256u - root_count)
            return RVN_CAMPAIGN_ERR_LIMIT;
        retail_write_u32(rebuilt + root_off, root_count + (uint32_t)appended);
    }
    if (root_off != SIZE_MAX && kept_records == 0 && appended == 0 &&
        used == root_off + 4u)
        used = root_off;
    size_t old_len = sub_end - sub_off;
    if (used == old_len && !memcmp(rebuilt, tail + sub_off, old_len))
        return RVN_CAMPAIGN_OK;
    if (used > UINT16_MAX - (body_size - old_len))
        return RVN_CAMPAIGN_ERR_LIMIT;
    int replaced = sav ? rvn_sav_player_set_tail_bytes(sav, sub_off, old_len, rebuilt, used) :
                         rvn_chr_set_tail_bytes(chr, sub_off, old_len, rebuilt, used);
    return replaced ? RVN_CAMPAIGN_OK : RVN_CAMPAIGN_ERR_DATA;
}

static const char *const stat_tags[RVN_STAT_COUNT] = {"STRN","CONS","AGIL","RFLX","MIND","LUCK"};
static const char *const skill_tags[RVN_SKILL_COUNT] = {
    "ATK","DEF","INV","HAN","KNF","SWR","BLD","AXE","BOW","SLT","LPK"
};

static int read_stat(const struct rvn_sav *sav, const struct rvn_chr *chr,
                     const char *tag, int32_t *value) {
    return sav ? rvn_sav_player_find_stat(sav, tag, value) : rvn_chr_find_stat(chr, tag, value);
}

static enum rvn_campaign_err import_player(struct rvn_campaign *c, const struct rvn_sav_player_info *p,
                          const struct rvn_sav *sav, const struct rvn_chr *chr, int items_ready) {
    enum rvn_campaign_err err = RVN_CAMPAIGN_OK;
    if (!items_ready && sav) err = import_items(c, sav->tail, p->items_off, p->tail_off + 12u + p->body_size);
    else if (!items_ready && chr && chr->tail_len >= 37u && rvn_chr_stat_count(chr) == chr->tail[36])
        err = import_items(c, chr->tail, 37u + 8u * chr->tail[36], chr->tail_len);
    if (err != RVN_CAMPAIGN_OK) return err;
    c->hero.x = p->x; c->hero.y = p->y; c->hero.z = p->z;
    c->level_id = p->level_id;
    c->hero.facing = (enum rvn_facing)(((p->face + 16u) / 32u) & 7u);
    if (p->name[0]) copy_str(c->hero.name, sizeof c->hero.name, p->name);
    const char *arch = NULL;
    switch (p->hdr_u16[2]) {
    case 0x0081u: arch = "Bayne"; break;
    case 0x0082u: arch = "Morganna"; break;
    case 0x0083u: arch = "Locke"; break;
    case 0x0084u: arch = "Navarro"; break;
    default: break;
    }
    int32_t ci = arch ? rvn_char_catalog_index(&c->chars, arch) : -1;
    if (ci < 0 && p->name[0]) ci = rvn_char_catalog_index(&c->chars, p->name);
    if (ci >= 0) c->hero.char_idx = ci;
    rvn_char_sheet_init(&c->sheet, &c->prog_rules, "Warrior", 1);
    int32_t v;
    for (size_t i = 0; i < RVN_STAT_COUNT; ++i)
        if (read_stat(sav, chr, stat_tags[i], &v) && v >= 1 && v <= 100) c->sheet.stats[i] = v;
    for (size_t i = 0; i < RVN_SKILL_COUNT; ++i)
        if (read_stat(sav, chr, skill_tags[i], &v) && v >= 0) c->sheet.skills[i] = v;
    if (read_stat(sav, chr, "LEV", &v) && v >= 1 && v <= 99) {
        c->sheet.level = v;
        c->sheet.next_level_xp = next_level_xp(v);
    }
    if (read_stat(sav, chr, "EXP", &v) && v >= 0) c->sheet.xp = v;
    if (read_stat(sav, chr, "NEXP", &v) && v > 0) c->sheet.next_level_xp = v;
    rvn_char_sheet_apply_to_combatant(&c->sheet, &c->prog_rules, &c->combat_rules, &c->hero);
    const struct { const char *tag; int32_t *current, *max; } pools[] = {
        {"HLT", &c->hero.hp, &c->hero.max_hp}, {"MAN", &c->hero.mana, &c->hero.max_mana},
        {"FAT", &c->hero.stamina, &c->hero.max_stamina}
    };
    for (size_t i = 0; i < sizeof pools / sizeof pools[0]; ++i) {
        if (!read_stat(sav, chr, pools[i].tag, &v) || v < 0) continue;
        *pools[i].current = v;
        if (*pools[i].max < v) *pools[i].max = v;
    }
    if (c->hero.hp > 0) {
        c->hero.state = RVN_COMBAT_IDLE;
        c->hero.state_tick = 0; c->hero.state_duration = 0;
        c->hero.combo_step = 0; c->hero.anim_frame = 0;
        copy_str(c->hero.anim_state, sizeof c->hero.anim_state, "stand");
        c->hero.poison_ticks = 0; c->hero.poison_attacker_idx = -1;
        c->hero.last_attacker_idx = -1; c->hero.paralyze_ticks = 0;
        c->hero.iced_ticks = 0; c->hero.knockback_ticks = 0;
        c->hero.knockback_dx = 0; c->hero.knockback_dy = 0;
        c->hero.last_hit_fatal = 0;
    } else {
        c->hero.state = RVN_COMBAT_DEAD;
        c->hero.state_tick = 0; c->hero.state_duration = 0;
        copy_str(c->hero.anim_state, sizeof c->hero.anim_state, "death");
    }
    sync_active_cube(c);
    return RVN_CAMPAIGN_OK;
}

static int import_attack(struct rvn_script_vm *vm, const struct rvn_sav *sav,
                         const struct rvn_chr *chr, int has_player, uint32_t *attack) {
    int32_t value, prior = 0;
    int present = rvn_script_vm_get_var(vm, "__rvn_attack_level", &prior);
    if (read_stat(sav, chr, "ATKL", &value) && value >= 0) {
        if ((value > 0 || present) &&
            rvn_script_vm_set_var(vm, "__rvn_attack_level", value) != RVN_SCRIPT_OK) return 0;
        *attack = (uint32_t)value;
    } else if (sav && (has_player || present)) {
        *attack = prior > 0 ? (uint32_t)prior : 0;
    }
    return 1;
}

static int sav_has_player_header(const struct rvn_sav *s) {
    size_t limit = s->tail_len < 512u ? s->tail_len : 512u;
    for (size_t off = 0; off + 13u <= s->tail_len && off <= limit; ++off) {
        if (s->tail[off] == 0x0eu &&
            s->tail[off + 1u] == 0x00u && s->tail[off + 2u] == 0x0bu &&
            s->tail[off + 3u] == 0x00u && s->tail[off + 6u] == 0x00u &&
            s->tail[off + 7u] == 0x00u && s->tail[off + 12u] == 0x04u) return 1;
    }
    return 0;
}

enum rvn_campaign_err rvn_campaign_import_sav(struct rvn_campaign *c, const struct rvn_sav *sav) {
    if (!c || !sav) return RVN_CAMPAIGN_ERR_ARG;
    if (!memchr(sav->module_name, 0, sizeof sav->module_name) ||
        (sav->module_name[0] && c->module_name[0] && !eq_ci(sav->module_name, c->module_name)))
        return RVN_CAMPAIGN_ERR_DATA;
    struct rvn_sav tmp;
    rvn_sav_init(&tmp);
    enum rvn_save_err err = rvn_sav_clone(sav, &tmp);
    if (err != RVN_SAVE_OK) return save_error(err);
    struct rvn_sav_player_info p;
    int has_player = rvn_sav_inspect_player(&tmp, &p);
    if (!has_player && sav_has_player_header(&tmp)) {
        rvn_sav_free(&tmp);
        return RVN_CAMPAIGN_ERR_DATA;
    }
    struct rvn_script_vm vars = {0};
    enum rvn_script_err se = rvn_script_vm_import_sav(&vars, &tmp);
    uint32_t attack_level = c->attack_level;
    if (se != RVN_SCRIPT_OK || !import_attack(&vars, &tmp, NULL, has_player, &attack_level)) {
        free(vars.vars);
        rvn_sav_free(&tmp);
        return se == RVN_SCRIPT_OK || se == RVN_SCRIPT_ERR_NOMEM ?
            RVN_CAMPAIGN_ERR_OOM : RVN_CAMPAIGN_ERR_DATA;
    }
    enum rvn_campaign_err player_err = has_player ?
        import_player(c, &p, &tmp, NULL, 0) : RVN_CAMPAIGN_OK;
    if (player_err != RVN_CAMPAIGN_OK) {
        free(vars.vars);
        rvn_sav_free(&tmp);
        return player_err;
    }
    c->attack_level = attack_level;
    if (has_player) {
        c->retail_items_source = 1;
        rvn_chr_free(&c->retail_chr_template);
        c->has_retail_chr_template = 0;
        const struct rvn_script_bank *bank = c->vm.bank;
        rvn_script_vm_free(&c->vm);
        rvn_script_vm_init(&c->vm, bank);
        c->always_doc_index = -1;
        c->always_count = 0;
        if (c->paused_triggers && c->paused_count > 0)
            memset(c->paused_triggers, 0, c->paused_count * sizeof *c->paused_triggers);
        for (size_t i = 0; i < RVN_CAMPAIGN_MAX_ALWAYS; ++i) {
            rvn_script_vm_free(&c->always_vms[i]);
            rvn_script_vm_init(&c->always_vms[i], &c->scripts);
        }
    } else {
        free(c->vm.vars);
    }
    c->vm.vars = vars.vars; c->vm.var_count = vars.var_count; c->vm.var_cap = vars.var_cap;
    if (!c->module_name[0]) copy_str(c->module_name, sizeof c->module_name, tmp.module_name);
    struct rvn_sav_player_info existing_p;
    if (!has_player && c->has_retail_sav_template &&
        rvn_sav_inspect_player(&c->retail_sav_template, &existing_p)) {
        rvn_sav_free(&tmp);
    } else {
        rvn_sav_free(&c->retail_sav_template);
        c->retail_sav_template = tmp;
        c->has_retail_sav_template = 1;
    }
    return RVN_CAMPAIGN_OK;
}

enum rvn_campaign_err rvn_campaign_import_chr(struct rvn_campaign *c, const struct rvn_chr *chr) {
    if (!c || !chr) return RVN_CAMPAIGN_ERR_ARG;
    struct rvn_sav_player_info p = {.x = chr->x, .y = chr->y, .z = chr->z};
    p.hdr_u16[2] = chr->hdr_u16[2];
    if (!rvn_chr_get_level_face(chr, &p.face, &p.level_id)) return RVN_CAMPAIGN_ERR_DATA;
    copy_str(p.name, sizeof p.name, chr->name);
    struct rvn_chr tmp;
    rvn_chr_init(&tmp);
    enum rvn_save_err err = rvn_chr_clone(chr, &tmp);
    if (err != RVN_SAVE_OK) return save_error(err);
    if (tmp.tail_len < 37u || rvn_chr_stat_count(&tmp) != tmp.tail[36]) {
        rvn_chr_free(&tmp);
        return RVN_CAMPAIGN_ERR_DATA;
    }
    struct rvn_inventory next_inv = c->inv;
    enum rvn_campaign_err player_err = RVN_CAMPAIGN_OK;
    int has_items = tmp.tail_len >= 37u && rvn_chr_stat_count(&tmp) == tmp.tail[36];
    if (has_items)
        player_err = parse_items(c, tmp.tail, 37u + 8u * tmp.tail[36], tmp.tail_len, &next_inv);
    if (player_err != RVN_CAMPAIGN_OK) {
        rvn_chr_free(&tmp);
        return player_err;
    }
    uint32_t next_attack = c->attack_level;
    if (!import_attack(&c->vm, NULL, &tmp, 1, &next_attack)) {
        rvn_chr_free(&tmp);
        return RVN_CAMPAIGN_ERR_OOM;
    }
    c->attack_level = next_attack;
    rvn_chr_free(&c->retail_chr_template);
    c->retail_chr_template = tmp;
    if (has_items) {
        rvn_inv_clear_applied(&c->inv, &c->hero);
        c->inv = next_inv;
        rvn_inv_sync_equipment(&c->inv, &c->items, &c->hero);
    }
    (void)import_player(c, &p, NULL, &c->retail_chr_template, 1);
    c->has_retail_chr_template = 1;
    c->retail_items_source = 2;
    return RVN_CAMPAIGN_OK;
}

static int write_stat(struct rvn_sav *sav, struct rvn_chr *chr, const char *tag, int32_t value) {
    if (sav ? rvn_sav_player_set_stat(sav, tag, value) : rvn_chr_set_stat(chr, tag, value))
        return 1;
    struct rvn_sav_player_info player;
    uint8_t count;
    if (sav) {
        if (!rvn_sav_inspect_player(sav, &player)) return 0;
        count = player.stat_count;
    } else {
        if (!chr || !chr->tail || chr->tail_len < 37u ||
            rvn_chr_stat_count(chr) != chr->tail[36]) return 0;
        count = chr->tail[36];
    }
    if (count == UINT8_MAX) return 0;
    uint8_t entry[8];
    retail_write_u32(entry, (uint32_t)value);
    size_t tag_len = strlen(tag);
    for (size_t i = 0; i < 4u; ++i)
        entry[4u + i] = (uint8_t)((i < tag_len ? (uint8_t)tag[i] : 0u) ^ 0x80u);
    size_t off = 37u + 8u * count;
    int replaced = sav ? rvn_sav_player_set_tail_bytes(sav, off, 0, entry, sizeof entry) :
                         rvn_chr_set_tail_bytes(chr, off, 0, entry, sizeof entry);
    if (!replaced) return 0;
    if (sav) sav->tail[player.stat_table_off] = (uint8_t)(count + 1u);
    else chr->tail[36] = (uint8_t)(count + 1u);
    return 1;
}

static uint16_t hero_archetype_id(const struct rvn_campaign *c) {
    const char *names[2] = { NULL, c->hero.name };
    if (c->hero.char_idx >= 0 && (uint32_t)c->hero.char_idx < c->chars.char_count)
        names[0] = c->chars.chars[c->hero.char_idx].name;
    for (size_t i = 0; i < 2; ++i) {
        if (!names[i]) continue;
        if (strcmp(names[i], "Bayne") == 0) return 0x0081u;
        if (strcmp(names[i], "Morganna") == 0) return 0x0082u;
        if (strcmp(names[i], "Locke") == 0) return 0x0083u;
        if (strcmp(names[i], "Navarro") == 0) return 0x0084u;
    }
    return 0;
}

static int export_stats(const struct rvn_campaign *c, struct rvn_sav *sav, struct rvn_chr *chr) {
    if (!write_stat(sav, chr, "HLT", c->hero.hp) ||
        !write_stat(sav, chr, "FAT", c->hero.stamina) ||
        !write_stat(sav, chr, "MAN", c->hero.mana) ||
        !write_stat(sav, chr, "LEV", c->sheet.level) ||
        !write_stat(sav, chr, "EXP", c->sheet.xp) ||
        !write_stat(sav, chr, "NEXP", c->sheet.next_level_xp) ||
        !write_stat(sav, chr, "ATKL", c->attack_level > INT32_MAX ? INT32_MAX : (int32_t)c->attack_level))
        return 0;
    for (size_t i = 0; i < RVN_STAT_COUNT; ++i)
        if (!write_stat(sav, chr, stat_tags[i], c->sheet.stats[i])) return 0;
    for (size_t i = 0; i < RVN_SKILL_COUNT; ++i)
        if (!write_stat(sav, chr, skill_tags[i], c->sheet.skills[i])) return 0;
    return 1;
}

enum rvn_campaign_err rvn_campaign_export_sav(const struct rvn_campaign *c, struct rvn_sav *out) {
    if (!c || !out) return RVN_CAMPAIGN_ERR_ARG;
    const char *hero_name = c->hero.name[0] ? c->hero.name : "Locke";
    struct rvn_sav tmp;
    rvn_sav_init(&tmp);
    uint16_t face = (uint16_t)(((unsigned)c->hero.facing * 32u) & 255u);
    enum rvn_save_err err;
    if (c->has_retail_sav_template) {
        err = rvn_sav_clone(&c->retail_sav_template, &tmp);
        if (err == RVN_SAVE_OK && !tmp.module_name[0] && c->module_name[0])
            copy_str(tmp.module_name, sizeof tmp.module_name, c->module_name);
    } else {
        tmp.version = RVN_SAVE_VERSION;
        copy_str(tmp.module_name, sizeof tmp.module_name, c->module_name);
        err = rvn_sav_build_default_player_tail(&tmp, hero_name, c->level_id,
                                                c->hero.x, c->hero.y, c->hero.z, face);
    }
    if (err != RVN_SAVE_OK) {
        rvn_sav_free(&tmp);
        return save_error(err);
    }
    struct rvn_sav_player_info player;
    if (c->has_retail_sav_template && !rvn_sav_inspect_player(&tmp, &player) && tmp.tail_len > 0) {
        struct rvn_sav player_tail;
        rvn_sav_init(&player_tail);
        err = rvn_sav_build_default_player_tail(&player_tail, hero_name, c->level_id,
                                               c->hero.x, c->hero.y, c->hero.z, face);
        if (err != RVN_SAVE_OK) {
            rvn_sav_free(&player_tail);
            rvn_sav_free(&tmp);
            return save_error(err);
        }
        if (tmp.tail_len > RVN_SAVE_MAX_BYTES ||
            player_tail.tail_len > RVN_SAVE_MAX_BYTES - tmp.tail_len) {
            rvn_sav_free(&player_tail);
            rvn_sav_free(&tmp);
            return RVN_CAMPAIGN_ERR_LIMIT;
        }
        size_t total = player_tail.tail_len + tmp.tail_len;
        uint8_t *tail = malloc(total);
        if (!tail) {
            rvn_sav_free(&player_tail);
            rvn_sav_free(&tmp);
            return RVN_CAMPAIGN_ERR_OOM;
        }
        memcpy(tail, player_tail.tail, player_tail.tail_len);
        memcpy(tail + player_tail.tail_len, tmp.tail, tmp.tail_len);
        free(tmp.tail);
        tmp.tail = tail;
        tmp.tail_len = total;
        rvn_sav_free(&player_tail);
    }
    if (!rvn_sav_inspect_player(&tmp, &player) && tmp.tail_len == 0) {
        err = rvn_sav_build_default_player_tail(&tmp, hero_name, c->level_id,
                                                c->hero.x, c->hero.y, c->hero.z, face);
        if (err != RVN_SAVE_OK) {
            rvn_sav_free(&tmp);
            return save_error(err);
        }
    }
    enum rvn_script_err se = rvn_script_vm_export_sav(&c->vm, &tmp);
    if (se != RVN_SCRIPT_OK) {
        rvn_sav_free(&tmp);
        return se == RVN_SCRIPT_ERR_NOMEM ? RVN_CAMPAIGN_ERR_OOM : RVN_CAMPAIGN_ERR_DATA;
    }
    if (rvn_sav_inspect_player(&tmp, &player)) {
        uint16_t arch_id = hero_archetype_id(c);
        if (arch_id && !rvn_sav_player_set_archetype(&tmp, arch_id)) {
            rvn_sav_free(&tmp);
            return RVN_CAMPAIGN_ERR_DATA;
        }
        if (!rvn_sav_player_set_name(&tmp, hero_name) ||
            !rvn_sav_player_set_pose(&tmp, c->level_id, c->hero.x, c->hero.y, c->hero.z, face)) {
            rvn_sav_free(&tmp);
            return RVN_CAMPAIGN_ERR_DATA;
        }
        if (!export_stats(c, &tmp, NULL)) {
            rvn_sav_free(&tmp);
            return RVN_CAMPAIGN_ERR_DATA;
        }
        enum rvn_campaign_err items_err = sync_export_items(c, &tmp, NULL);
        if (items_err != RVN_CAMPAIGN_OK) {
            rvn_sav_free(&tmp);
            return items_err;
        }
    }
    rvn_sav_free(out);
    *out = tmp;
    return RVN_CAMPAIGN_OK;
}

enum rvn_campaign_err rvn_campaign_export_chr(const struct rvn_campaign *c, struct rvn_chr *out) {
    if (!c || !out) return RVN_CAMPAIGN_ERR_ARG;
    const char *hero_name = c->hero.name[0] ? c->hero.name : "Locke";
    struct rvn_chr tmp;
    rvn_chr_init(&tmp);
    uint16_t arch_id = hero_archetype_id(c);
    enum rvn_save_err err = c->has_retail_chr_template ?
        rvn_chr_clone(&c->retail_chr_template, &tmp) : rvn_chr_build_default(&tmp, hero_name, arch_id ? arch_id : 0x83u);
    if (err != RVN_SAVE_OK) return save_error(err);
    if (arch_id) tmp.hdr_u16[2] = arch_id;
    uint16_t face = (uint16_t)(((unsigned)c->hero.facing * 32u) & 255u);
    if (!rvn_chr_set_name(&tmp, hero_name) ||
        !rvn_chr_set_pose(&tmp, c->level_id, c->hero.x, c->hero.y, c->hero.z, face)) {
        rvn_chr_free(&tmp);
        return RVN_CAMPAIGN_ERR_DATA;
    }
    if (!export_stats(c, NULL, &tmp)) {
        rvn_chr_free(&tmp);
        return RVN_CAMPAIGN_ERR_DATA;
    }
    enum rvn_campaign_err items_err = sync_export_items(c, NULL, &tmp);
    if (items_err != RVN_CAMPAIGN_OK) {
        rvn_chr_free(&tmp);
        return items_err;
    }
    rvn_chr_free(out);
    *out = tmp;
    return RVN_CAMPAIGN_OK;
}

static int32_t resource_value(int32_t value, int32_t max) {
    return value < 0 ? 0 : max > 0 && value > max ? max : value;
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
                if (ev->value >= 0) c->level_id = ev->value;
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
            } else if (eq_ci(ev->key, "HEALTH") || eq_ci(ev->key, "HP")) {
                c->hero.hp = resource_value(ev->value, c->hero.max_hp);
                if (c->hero.hp > 0 && c->hero.state == RVN_COMBAT_DEAD) {
                    c->hero.state = RVN_COMBAT_IDLE;
                    c->hero.state_tick = 0; c->hero.state_duration = 0;
                    copy_str(c->hero.anim_state, sizeof c->hero.anim_state, "stand");
                } else if (c->hero.hp == 0) {
                    c->hero.state = RVN_COMBAT_DEAD;
                    c->hero.state_tick = 0; c->hero.state_duration = 0;
                    copy_str(c->hero.anim_state, sizeof c->hero.anim_state, "death");
                }
            } else if (eq_ci(ev->key, "MANA")) {
                c->hero.mana = resource_value(ev->value, c->hero.max_mana);
            } else if (eq_ci(ev->key, "STAMINA") || eq_ci(ev->key, "FATIGUE")) {
                c->hero.stamina = resource_value(ev->value, c->hero.max_stamina);
            } else if (eq_ci(ev->key, "LEVEL")) {
                c->sheet.level = ev->value < 1 ? 1 : ev->value > 99 ? 99 : ev->value;
                c->sheet.next_level_xp = next_level_xp(c->sheet.level);
                rvn_char_sheet_apply_to_combatant(&c->sheet, &c->prog_rules, &c->combat_rules, &c->hero);
            }
        } else if (ev->kind == RVN_SCRIPT_EV_INV && is_hero_actor(c, ev->actor) &&
                   !eq_ci(ev->key, "GIVEWEAPONS")) {
            const char trim[] = " \t\r\n\"'";
            char clean[sizeof ev->text];
            copy_str(clean, sizeof clean, ev->text + strspn(ev->text, trim));
            size_t n = strlen(clean);
            while (n && strchr(trim, clean[n - 1])) clean[--n] = '\0';
            const struct rvn_item_def *item = rvn_item_catalog_find_name(&c->items, clean);
            if (item) {
                if (ev->value < 0) rvn_inv_remove(&c->inv, item->type_id, 1);
                else rvn_inv_add(&c->inv, &c->items, item->type_id, 1);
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
    "__rvn_hero_paralyze", "__rvn_hero_iced", "__rvn_stat_points", "__rvn_skill_points",
    "__rvn_sheet_poison", "__rvn_hero_poison"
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
    const int32_t timers[] = {c->hero.invis_ticks, c->hero.shield_ticks,
        c->hero.light_ticks, c->hero.paralyze_ticks, c->hero.iced_ticks,
        c->sheet.stat_points, c->sheet.skill_points, c->sheet.poison_ticks, c->hero.poison_ticks};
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
    if (c->sheet.next_level_xp > 0 &&
        c->sheet.next_level_xp != next_level_xp(c->sheet.level)) {
        err = rvn_persist_snapshot_set_var(&tmp, "__rvn_next_level_xp", c->sheet.next_level_xp);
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
    int32_t timers[sizeof hero_timer_vars / sizeof hero_timer_vars[0]] = {0};
    int32_t saved_next_level_xp = 0;
    size_t kept = 0;
    for (size_t i = 0; i < c->vm.var_count; ++i) {
        size_t j = 0;
        while (j < sizeof timers / sizeof timers[0] &&
               strcmp(c->vm.vars[i].name, hero_timer_vars[j]) != 0) ++j;
        if (j < sizeof timers / sizeof timers[0]) {
            int32_t value = c->vm.vars[i].value;
            timers[j] = j < 5 ? resource_value(value, UINT16_MAX) : (value < 0 ? 0 : value);
        } else if (strcmp(c->vm.vars[i].name, "__rvn_next_level_xp") == 0) {
            saved_next_level_xp = c->vm.vars[i].value;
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
    c->sheet.stat_points = timers[5]; c->sheet.skill_points = timers[6];
    c->sheet.poison_ticks = timers[7]; c->hero.poison_ticks = timers[8];
    c->hero.poison_attacker_idx = -1; c->hero.last_attacker_idx = -1;
    c->hero.level = c->sheet.level > 0 ? c->sheet.level : 1;
    if (saved_next_level_xp > 0) c->sheet.next_level_xp = saved_next_level_xp;
    else if (c->sheet.level >= 1) c->sheet.next_level_xp = next_level_xp(c->sheet.level);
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
