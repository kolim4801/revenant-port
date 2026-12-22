/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_COMBAT_H
#define RVN_SIM_COMBAT_H

#include <stddef.h>
#include <stdint.h>

#include "sim/nav.h"

struct rvn_vfs;
struct rvn_rng;
struct rvn_hash;

enum { RVN_COMBAT_MAX_Z_REACH = 48 };

enum {
    RVN_WM_HAND = 0x0001u,
    RVN_WM_KNIFE = 0x0002u,
    RVN_WM_SWORD = 0x0004u,
    RVN_WM_BLUDGEON = 0x0008u,
    RVN_WM_AXE = 0x0010u,
    RVN_WM_STAFF = 0x0020u,
    RVN_WM_BOW = 0x0040u,
    RVN_WM_CROSSBOW = 0x0080u,
    RVN_WM_TWOHAND = 0x001Eu,
    RVN_WM_ANY = 0xFFFFu
};

enum {
    RVN_CAI_STUN = 0x0001u,
    RVN_CAI_KNOCKDOWN = 0x0002u,
    RVN_CAI_DEATH = 0x0004u,
    RVN_CAI_FLYBACK = 0x0020u
};

struct rvn_combat_rules {
    int32_t health_per_level, health_regen_pct, health_regen_period;
    int32_t fatigue_wait, fatigue_regen, fatigue_per_level;
    int32_t mana_per_level, mana_regen_pct, mana_regen_period;
    int32_t tohit_center, tohit_range_char, tohit_range_plyr, tohit_block, tohit_face;
};

struct rvn_char_impact {
    char anim_name[32], loop_name[32];
    uint32_t flags;
    int32_t loop_ticks, min_damage, max_damage, snap_dist, snap_ticks;
};

struct rvn_char_attack {
    char anim_name[32], response_state[32], block_state[32], miss_state[32], death_state[32];
    uint32_t flags, weapon_mask;
    int32_t button, block_ticks, impact_tick, next_wait_ticks, chain_expire_ticks;
    int32_t select_min_dist, select_max_dist, hit_min_range, hit_max_range, hit_angle;
    int32_t damage_mod, stamina_cost, attack_skill, weapon_skill, weight_pct, swipe_start, swipe_end;
    uint8_t is_fatigue_attack;
    uint32_t first_impact, impact_count;
};

struct rvn_char_def {
    char name[48], class_name[32], groups[128], enemies[160];
    uint32_t flags;
    int32_t damage_mods[10];
    int32_t weapon_damage;
    int32_t block_chance, block_min_ticks, block_max_ticks;
    int32_t attack_freq_min, attack_freq_max;
    int32_t combat_range, max_attack_range;
    int32_t run_fatigue_rate, run_fatigue_max;
    int32_t health, fatigue, mana;
    uint8_t has_health, has_fatigue, has_mana;
    uint32_t first_attack, attack_count;
};

struct rvn_char_catalog {
    struct rvn_char_def *chars;
    uint32_t char_count;
    struct rvn_char_attack *attacks;
    uint32_t attack_count;
    struct rvn_char_impact *impacts;
    uint32_t impact_count;
};

enum rvn_combat_state {
    RVN_COMBAT_IDLE = 0,
    RVN_COMBAT_WINDUP,
    RVN_COMBAT_RECOVERY,
    RVN_COMBAT_BLOCK,
    RVN_COMBAT_IMPACT,
    RVN_COMBAT_DEAD
};

struct rvn_combatant {
    char name[48];
    int32_t char_idx;
    uint32_t world_entity;
    uint8_t is_player;
    uint16_t weapon_mask;
    int32_t level, x, y, z;
    enum rvn_facing facing;
    int32_t hp, max_hp, stamina, max_stamina, mana, max_mana;
    int32_t attack_mod, defense_mod, armor_prot, strength_mod;
    int32_t weapon_damage, weapon_damage_mod, weapon_poison, poison_resist, poison_ticks;
    enum rvn_combat_state state;
    uint32_t state_tick, state_duration, active_attack;
    uint8_t combo_step, hit_resolved;
    uint32_t regen_tick, stamina_wait_tick;
    uint32_t attacks_started, hits_landed, hits_blocked;
    char anim_state[32];
    uint32_t anim_frame;
};

void rvn_combat_rules_defaults(struct rvn_combat_rules *r);
int rvn_combat_rules_load_buf(const uint8_t *buf, size_t len,
                              struct rvn_combat_rules *out);
int rvn_combat_rules_load_vfs(const struct rvn_vfs *vfs, const char *path,
                              struct rvn_combat_rules *out);

void rvn_char_catalog_init(struct rvn_char_catalog *cat);
void rvn_char_catalog_free(struct rvn_char_catalog *cat);
int rvn_char_catalog_load_buf(const uint8_t *buf, size_t len,
                              struct rvn_char_catalog *out);
int rvn_char_catalog_load_vfs(const struct rvn_vfs *vfs, const char *path,
                              struct rvn_char_catalog *out);
int32_t rvn_char_catalog_index(const struct rvn_char_catalog *cat, const char *name);
const struct rvn_char_def *rvn_char_catalog_find(const struct rvn_char_catalog *cat,
                                                const char *name);
int rvn_char_is_hostile(const struct rvn_char_def *a, const struct rvn_char_def *b,
                        int allow_pvp);
uint64_t rvn_char_catalog_hash(const struct rvn_char_catalog *cat);

const char *rvn_combat_state_name(enum rvn_combat_state s);
void rvn_combatant_init(struct rvn_combatant *c, const struct rvn_combat_rules *rules,
                        const struct rvn_char_catalog *chars, const char *char_name,
                        int32_t level, int is_player);
int rvn_combat_can_move(const struct rvn_combatant *c);
int rvn_combat_start_attack(struct rvn_combatant *att,
                            const struct rvn_char_catalog *chars, uint8_t button,
                            int32_t dist_to_target);
int rvn_combat_start_block(struct rvn_combatant *c,
                           const struct rvn_char_catalog *chars, struct rvn_rng *rng);
void rvn_combat_step(struct rvn_combatant *actors, uint32_t count,
                     const struct rvn_combat_rules *rules,
                     const struct rvn_char_catalog *chars, struct rvn_rng *rng,
                     int allow_pvp);
void rvn_combat_hash(const struct rvn_combatant *actors, uint32_t count,
                     struct rvn_hash *hs);
uint64_t rvn_combat_digest(const struct rvn_combatant *actors, uint32_t count);

#endif
