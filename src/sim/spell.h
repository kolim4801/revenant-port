/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_SPELL_H
#define RVN_SIM_SPELL_H

#include <stddef.h>
#include <stdint.h>

#include "sim/combat.h"

struct rvn_vfs;
struct rvn_rng;
struct rvn_hash;

enum {
    RVN_MAX_STAT_LEVEL = 30,
    RVN_STAT_COUNT = 6, /* STR, CON, AGL, RFLX, LUCK, MIND */
    RVN_SKILL_COUNT = 11, /* ATTACK, DEFENSE, INVOKE, HANDS, KNIFE, SWORDS,
                            BLUDGEONS, AXES, BOWS, STEALTH, LOCKPICK */
    RVN_MAX_CLASSES = 16,
    RVN_MAX_TOHIT_DMG = 16
};

enum rvn_damage_type {
    RVN_DT_NONE = -1,
    RVN_DT_MISC = 0,
    RVN_DT_HAND,
    RVN_DT_PUNCTURE,
    RVN_DT_CUT,
    RVN_DT_CHOP,
    RVN_DT_BLUDGEON,
    RVN_DT_MAGICAL,
    RVN_DT_BURN,
    RVN_DT_FREEZE,
    RVN_DT_POISON
};

enum rvn_spell_vfx_mode {
    RVN_SPELL_VFX_NORMAL = 0,
    RVN_SPELL_VFX_PROJECTILE = 1,
    RVN_SPELL_VFX_BEAM = 2,
    RVN_SPELL_VFX_CASTER = 3
};

struct rvn_spell_variant {
    char name[48], talismans[16], effect_name[48], pattern[24];
    char imagery[64], play_sfx[32];
    char attach_bone_a[24], attach_bone_b[24];
    int32_t spell_idx, variant_type, mana_cost, wait_ticks, min_dmg, max_dmg;
    int32_t req_skill, height, loop_ticks, radius, hits;
    int32_t wait_delay, range_dmg_radius, range_dmg_ticks;
    uint32_t duration_ticks;
    int16_t pos_x, pos_y, pos_z;
    uint8_t facing_req, hit_target, follow;
    uint8_t on_caster, attach, attach_multiple, multiple_targets;
};

struct rvn_spell_def {
    char name[48], icon_name[48], anim_name[32];
    char description[128], statline[64];
    int32_t damage_type, delay_ticks, poison_chance;
    uint32_t flags;
    uint8_t light_rgb[3], light_intensity, light_mult;
    uint32_t first_variant, variant_count;
};

struct rvn_spell_catalog {
    struct rvn_spell_def *spells;
    uint32_t spell_count;
    struct rvn_spell_variant *variants;
    uint32_t variant_count;
};

struct rvn_tohit_dmg_entry {
    int32_t min_margin, dmg_pct;
};

struct rvn_class_rules {
    char name[32];
    int32_t fatigue_mod, health_mod, mana_mod;
    int32_t stat_reqs[RVN_STAT_COUNT];
    int32_t skill_mods[RVN_SKILL_COUNT];
    uint32_t allowed_weapons;
};

struct rvn_prog_rules {
    struct rvn_tohit_dmg_entry tohit_dmg[RVN_MAX_TOHIT_DMG];
    uint32_t tohit_dmg_count;
    int32_t stat_table[RVN_STAT_COUNT][RVN_MAX_STAT_LEVEL + 1];
    uint8_t has_stat_table[RVN_STAT_COUNT];
    struct rvn_class_rules classes[RVN_MAX_CLASSES];
    uint32_t class_count;
};

struct rvn_char_sheet {
    char class_name[32];
    int32_t level, xp, next_level_xp, stat_points, skill_points;
    int32_t stats[RVN_STAT_COUNT];
    int32_t skills[RVN_SKILL_COUNT];
    uint32_t spell_cooldown;
    int32_t poison_ticks;
};

void rvn_spell_catalog_init(struct rvn_spell_catalog *cat);
void rvn_spell_catalog_free(struct rvn_spell_catalog *cat);
int rvn_spell_catalog_load_buf(const uint8_t *buf, size_t len,
                               struct rvn_spell_catalog *out);
int rvn_spell_catalog_load_vfs(const struct rvn_vfs *vfs, const char *path,
                               struct rvn_spell_catalog *out);
int32_t rvn_spell_find_variant_by_name(const struct rvn_spell_catalog *cat,
                                      const char *name);
int rvn_spell_is_summon_name(const char *spell_name, char *out_char_name, size_t cap);
int32_t rvn_spell_resolve_talismans(const struct rvn_spell_catalog *cat,
                                    const char *code, int32_t invoke_skill);
int rvn_spell_resolve_vfx(const struct rvn_spell_def *s_opt,
                          const struct rvn_spell_variant *v_opt,
                          const char *fallback_name_opt,
                          char *out_path, size_t cap,
                          enum rvn_spell_vfx_mode *out_mode);
uint64_t rvn_spell_catalog_hash(const struct rvn_spell_catalog *cat);

void rvn_prog_rules_defaults(struct rvn_prog_rules *pr);
int rvn_prog_rules_load_buf(const uint8_t *buf, size_t len,
                            struct rvn_prog_rules *out);
int rvn_prog_rules_load_vfs(const struct rvn_vfs *vfs, const char *path,
                            struct rvn_prog_rules *out);
const struct rvn_class_rules *rvn_prog_find_class(const struct rvn_prog_rules *pr,
                                                  const char *name);
int32_t rvn_prog_stat_mod(const struct rvn_prog_rules *pr, int stat_idx, int32_t stat_val);

void rvn_char_sheet_init(struct rvn_char_sheet *sheet, const struct rvn_prog_rules *pr,
                         const char *class_name, int32_t level);
void rvn_char_sheet_tick(struct rvn_char_sheet *sheet, struct rvn_combatant *c_opt);
void rvn_char_sheet_apply_to_combatant(const struct rvn_char_sheet *sheet,
                                      const struct rvn_prog_rules *pr,
                                      const struct rvn_combat_rules *cr,
                                      struct rvn_combatant *c);
int rvn_char_sheet_add_xp(struct rvn_char_sheet *sheet, int32_t xp_gain);
int rvn_char_sheet_spend_stat(struct rvn_char_sheet *sheet, int stat_idx, int32_t delta);
int rvn_char_sheet_spend_skill(struct rvn_char_sheet *sheet, int skill_idx, int32_t delta);
int rvn_spell_cast(struct rvn_combatant *caster, struct rvn_char_sheet *sheet,
                   struct rvn_combatant *target, struct rvn_char_sheet *target_sheet,
                   const struct rvn_spell_catalog *cat,
                   uint32_t variant_idx, const struct rvn_char_catalog *chars,
                   struct rvn_rng *rng, int32_t *out_damage);
void rvn_char_sheet_hash(const struct rvn_char_sheet *sheet, struct rvn_hash *hs);
uint64_t rvn_char_sheet_digest(const struct rvn_char_sheet *sheet);

#endif
