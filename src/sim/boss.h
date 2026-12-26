/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_BOSS_H
#define RVN_SIM_BOSS_H

#include "sim/catalog.h"
#include "sim/combat.h"
#include "sim/world.h"

enum {
    RVN_BOSS_MAX_ACTIVE = 8,
    RVN_BOSS_MAX_EVENTS = 32,
    RVN_BOSS_BAEZ_AUDIENCE = 11,
    RVN_BOSS_SOL_SUMMONS = 3
};

enum rvn_boss_type {
    RVN_BOSS_NONE = 0,
    RVN_BOSS_BAEZ = 1,
    RVN_BOSS_SOLIFUGE = 2,
    RVN_BOSS_JHAGA = 3,
    RVN_BOSS_YHAGORO = 4
};

enum rvn_boss_ev_kind {
    RVN_BOSS_EV_VFX = 1,
    RVN_BOSS_EV_CAST_SPELL,
    RVN_BOSS_EV_SPAWN_SUMMON,
    RVN_BOSS_EV_KILL_SUMMON,
    RVN_BOSS_EV_PROP_STATE,
    RVN_BOSS_EV_PROP_HIDE,
    RVN_BOSS_EV_AUDIENCE_ANIM,
    RVN_BOSS_EV_PLAYER_ANIM,
    RVN_BOSS_EV_PLAYER_KNOCKBACK
};

struct rvn_boss_event {
    enum rvn_boss_ev_kind kind;
    uint32_t boss_idx;
    int32_t target_idx;
    int32_t entity_idx;
    int32_t x, y, z;
    int32_t look_x, look_y;
    int32_t value;
    uint32_t ticks;
    uint8_t flags;
    uint8_t summon_slot;
    char name[48];
    char path[96];
};

struct rvn_boss_pt { int32_t x, y, z; };

struct rvn_boss_state {
    uint8_t active, type, phase, state;
    uint32_t combatant_idx, entity_idx;
    int32_t base_z;
    int32_t prev_hp, prev_player_hp;
    uint8_t stun_mask;
    uint8_t finisher_phase, summons_spawned, summons_woken;
    uint32_t stun_ticks, roar_ticks, ground_timer, ceiling_timer, slam_stun_ticks;
    uint32_t transition_ticks, finisher_tick, finisher_dur, timer, hop_tick;
    uint32_t aura_ticks, audience_ticks;
    uint8_t hop, has_waypoints, wake_pending, death_handled;
    int32_t table_entity_idx, ringwall_entity_idx;
    struct rvn_boss_pt table_pos, table_ramp, table_jump, table_drop;
    int32_t audience_idx[RVN_BOSS_BAEZ_AUDIENCE];
    uint32_t audience_count;
    int32_t summon_idx[RVN_BOSS_SOL_SUMMONS];
    struct rvn_boss_pt waypoints[5]; /* NW, SW, NE, SE, center */
};

struct rvn_boss_system {
    struct rvn_boss_state bosses[RVN_BOSS_MAX_ACTIVE];
    uint32_t boss_count;
    struct rvn_boss_event events[RVN_BOSS_MAX_EVENTS];
    uint32_t event_count;
};

uint8_t rvn_boss_classify_name(const char *name);
void rvn_boss_system_init(struct rvn_boss_system *sys);
void rvn_boss_system_clear_events(struct rvn_boss_system *sys);
void rvn_boss_system_init_world(struct rvn_boss_system *sys,
                               struct rvn_combatant *combatants, uint32_t combatant_count,
                               const struct rvn_world *world, const struct rvn_catalog *catalog);
void rvn_boss_system_register_summon(struct rvn_boss_system *sys, uint32_t boss_slot_idx,
                                    uint32_t summon_slot_idx, int32_t combatant_idx);
int rvn_boss_notify_ice_hit(struct rvn_boss_system *sys, struct rvn_combatant *combatants,
                           uint32_t combatant_count, uint32_t combatant_idx);
int rvn_boss_try_baez_finisher(struct rvn_boss_system *sys, struct rvn_combatant *player,
                             struct rvn_combatant *combatants, uint32_t combatant_count);
void rvn_boss_system_step(struct rvn_boss_system *sys, struct rvn_combatant *combatants,
                         uint32_t combatant_count, const uint8_t *passive_mask,
                         const uint8_t *deleted_mask, const uint8_t *invisible_mask,
                         struct rvn_rng *rng);
uint64_t rvn_boss_system_digest(const struct rvn_boss_system *sys);

#endif
