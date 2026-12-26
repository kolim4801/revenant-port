/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/combat.h"

#include "core/core.h"
#include "fmt/def.h"
#include "vfs/vfs.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

static void copy_text(char *dst, size_t cap, const char *src)
{
    size_t n = 0;
    while (n + 1 < cap && src[n])
        ++n;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static unsigned char lower_ascii(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static int span_eq(const char *a, size_t an, const char *b, size_t bn)
{
    if (an != bn)
        return 0;
    for (size_t i = 0; i < an; ++i) {
        if (lower_ascii((unsigned char)a[i]) != lower_ascii((unsigned char)b[i]))
            return 0;
    }
    return 1;
}

static int eq_ci(const char *a, const char *b)
{
    return span_eq(a, strlen(a), b, strlen(b));
}

void rvn_combat_rules_defaults(struct rvn_combat_rules *r)
{
    if (r) {
        *r = (struct rvn_combat_rules){
            .health_per_level = 25, .health_regen_pct = 1, .health_regen_period = 6000,
            .fatigue_wait = 3, .fatigue_regen = 10, .fatigue_per_level = 75,
            .mana_per_level = 25, .mana_regen_pct = 1, .mana_regen_period = 6000,
            .tohit_center = 50, .tohit_range_char = 12, .tohit_range_plyr = 10,
            .tohit_block = 25, .tohit_face = 25,
            .poison_period = 6, .poison_damage = 100, .day_length = 80000,
            .twilight_len = 60, .twilight_steps = 8
        };
    }
}

void rvn_char_catalog_init(struct rvn_char_catalog *cat)
{
    if (cat)
        *cat = (struct rvn_char_catalog){0};
}

void rvn_char_catalog_free(struct rvn_char_catalog *cat)
{
    if (!cat)
        return;
    free(cat->chars);
    free(cat->attacks);
    free(cat->impacts);
    rvn_char_catalog_init(cat);
}

static const struct rvn_char_def *char_at(const struct rvn_char_catalog *cat,
                                         int32_t idx)
{
    return cat && cat->chars && idx >= 0 && (uint32_t)idx < cat->char_count
        ? &cat->chars[idx] : NULL;
}

int32_t rvn_char_catalog_index(const struct rvn_char_catalog *cat, const char *name)
{
    if (!cat || !cat->chars || !name)
        return -1;
    for (uint32_t i = 0; i < cat->char_count && i <= INT32_MAX; ++i) {
        if (eq_ci(cat->chars[i].name, name))
            return (int32_t)i;
    }
    return -1;
}

const struct rvn_char_def *rvn_char_catalog_find(const struct rvn_char_catalog *cat,
                                                 const char *name)
{
    return char_at(cat, rvn_char_catalog_index(cat, name));
}

/* catalog_list() and retail char.def GROUPS/ENEMIES are comma-delimited and contain
 * multi-word names ("Pale Ogrok", "Earth Golem"); trim spaces without splitting on them. */
static int list_sep(char c)
{
    return c == ',' || c == '\r' || c == '\n';
}

static const char *list_next(const char **cursor, size_t *len)
{
    const char *p = *cursor;
    while (list_sep(*p) || *p == ' ' || *p == '\t')
        ++p;
    const char *start = p;
    while (*p && !list_sep(*p))
        ++p;
    *cursor = p;
    while (p > start && (p[-1] == ' ' || p[-1] == '\t'))
        --p;
    *len = (size_t)(p - start);
    return start;
}

static int list_has(const char *list, const char *value, size_t len)
{
    size_t n;
    const char *p;
    while (p = list_next(&list, &n), n) {
        if (span_eq(p, n, value, len))
            return 1;
    }
    return 0;
}

int rvn_char_is_hostile(const struct rvn_char_def *a, const struct rvn_char_def *b,
                        int allow_pvp)
{
    if (!a || !b)
        return 0;
    const char *cursor = a->enemies;
    int skip_player = !allow_pvp && list_has(a->groups, "player", 6);
    size_t len;
    const char *enemy;
    while (enemy = list_next(&cursor, &len), len) {
        if (skip_player && span_eq(enemy, len, "player", 6))
            continue;
        if (list_has(b->groups, enemy, len) || span_eq(b->name, strlen(b->name), enemy, len))
            return 1;
    }
    return 0;
}

const char *rvn_combat_state_name(enum rvn_combat_state s)
{
    static const char *const names[] = {
        "idle", "windup", "recovery", "block", "impact", "dead"
    };
    return (unsigned)s < sizeof names / sizeof names[0] ? names[s] : "unknown";
}

static int32_t clamp_i32(int64_t value, int32_t low, int32_t high)
{
    if (value < low)
        return low;
    if (value > high)
        return high;
    return (int32_t)value;
}

void rvn_combatant_init(struct rvn_combatant *c, const struct rvn_combat_rules *rules,
                        const struct rvn_char_catalog *chars, const char *char_name,
                        int32_t level, int is_player)
{
    if (!c)
        return;
    char saved_name[sizeof c->name];
    copy_text(saved_name, sizeof saved_name, char_name ? char_name : "Actor");
    int32_t char_idx = rvn_char_catalog_index(chars, char_name);
    memset(c, 0, sizeof *c);
    c->last_attacker_idx = -1;
    c->poison_attacker_idx = -1;
    copy_text(c->name, sizeof c->name, saved_name);
    c->char_idx = char_idx;
    c->world_entity = UINT32_MAX;
    c->is_player = is_player != 0;
    c->weapon_mask = RVN_WM_HAND;
    c->level = level > 0 ? level : 1;
    c->facing = RVN_FACE_S;
    c->max_hp = clamp_i32((int64_t)c->level * (rules ? rules->health_per_level : 25),
                          1, INT32_MAX);
    c->max_stamina = clamp_i32((int64_t)c->level * (rules ? rules->fatigue_per_level : 75),
                               1, INT32_MAX);
    c->max_mana = clamp_i32((int64_t)c->level * (rules ? rules->mana_per_level : 25),
                            0, INT32_MAX);
    if (!is_player) {
        const struct rvn_char_def *def = char_at(chars, c->char_idx);
        if (def) {
            if (def->has_health && def->health > 0) {
                c->max_hp = clamp_i32((int64_t)def->health * c->level, 1, INT32_MAX);
                if (def->has_fatigue && def->fatigue > 0)
                    c->max_stamina = clamp_i32((int64_t)def->fatigue * c->level, 1, INT32_MAX);
                c->max_mana = (def->has_mana && def->mana >= 0) ? def->mana : 0;
            }
            if (def->has_weapon_type && def->weapon_type >= 0 && def->weapon_type <= 7)
                c->weapon_mask = (uint16_t)(1u << def->weapon_type);
            c->armor_prot = def->armor_val;
            c->defense_mod = def->defense_mod;
            c->attack_mod = def->attack_mod;
        }
    }
    c->hp = c->max_hp;
    c->stamina = c->max_stamina;
    c->mana = c->max_mana;
    c->active_attack = UINT32_MAX;
    strcpy(c->anim_state, "stand");
}

int rvn_combat_can_move(const struct rvn_combatant *c)
{
    return c && c->state == RVN_COMBAT_IDLE;
}

static const struct rvn_char_attack *attack_at(const struct rvn_char_catalog *cat,
                                               uint32_t idx)
{
    return cat && cat->attacks && idx < cat->attack_count ? &cat->attacks[idx] : NULL;
}

static uint32_t available_attacks(const struct rvn_char_catalog *chars,
                                  const struct rvn_char_def *def)
{
    if (!def || !attack_at(chars, def->first_attack))
        return 0;
    uint32_t available = chars->attack_count - def->first_attack;
    return def->attack_count < available ? def->attack_count : available;
}

static uint32_t attack_weight(const struct rvn_char_attack *atk)
{
    return atk->weight_pct > 0 ? (uint32_t)atk->weight_pct : 100u;
}

static uint64_t roll_attack_weight(struct rvn_rng *rng, uint64_t total)
{
    if (total <= UINT32_MAX)
        return rvn_rng_below(rng, (uint32_t)total);
    uint64_t limit = UINT64_MAX - UINT64_MAX % total;
    uint64_t roll;
    do {
        roll = rvn_rng_next(rng);
    } while (roll >= limit);
    return roll % total;
}

static int selectable_attack(const struct rvn_char_attack *atk)
{
    return !(atk->flags & (RVN_CA_MAGICATTACK | RVN_CA_DEATH |
                           RVN_CA_ACTION | RVN_CA_ATTACKSTUN | RVN_CA_ATTACKDOWN)) &&
           !eq_ci(atk->anim_name, "sunsetflipper");
}

static int normal_melee_attack(const struct rvn_char_attack *atk,
                               const struct rvn_combatant *att)
{
    return selectable_attack(atk) && !(atk->flags & RVN_CA_PLAYANIM) &&
           (atk->weapon_mask & att->weapon_mask) != 0u;
}

static int melee_attack_score(const struct rvn_char_attack *atk,
                              const struct rvn_combatant *att, int32_t button,
                              int32_t dist)
{
    if (!normal_melee_attack(atk, att))
        return -1;
    int chained = atk->chain_name[0] != '\0';
    if (chained && (att->combo_step <= 1u || !eq_ci(atk->chain_name, att->last_attack)))
        return -1;
    return 8 * chained + 4 * (atk->is_fatigue_attack == (att->stamina < 12)) +
           2 * (atk->button == button || atk->button == 0) +
           4 * (button >= 4 && (atk->flags & RVN_CA_SPECIAL)) +
           (dist >= atk->select_min_dist && dist <= atk->select_max_dist);
}

static int npc_opener_ok(const struct rvn_char_attack *atk,
                         const struct rvn_combatant *att, int32_t dist,
                         int allow_playanim, int check_stamina)
{
    if (!selectable_attack(atk) || atk->chain_name[0] ||
        (atk->select_max_dist > 0 &&
         (dist < atk->select_min_dist || dist > atk->select_max_dist)))
        return 0;
    if (atk->flags & RVN_CA_PLAYANIM)
        return allow_playanim && !att->last_was_playanim && atk->weight_pct > 0;
    if (!(atk->weapon_mask & att->weapon_mask))
        return 0;
    return !check_stamina ||
           (atk->is_fatigue_attack
            ? att->stamina <= (atk->stamina_cost > 0 ? atk->stamina_cost : 12)
            : att->stamina >= atk->stamina_cost);
}

static uint32_t pick_npc_melee(const struct rvn_char_catalog *chars,
                               const struct rvn_char_def *def, uint32_t count,
                               const struct rvn_combatant *att, int32_t dist,
                               int check_stamina, struct rvn_rng *rng)
{
    uint64_t total = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t idx = def->first_attack + i;
        const struct rvn_char_attack *atk = &chars->attacks[idx];
        if (!npc_opener_ok(atk, att, dist, 0, check_stamina))
            continue;
        if (!rng)
            return idx;
        total += attack_weight(atk);
    }
    if (!total)
        return UINT32_MAX;

    uint64_t roll = roll_attack_weight(rng, total);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t idx = def->first_attack + i;
        const struct rvn_char_attack *atk = &chars->attacks[idx];
        if (!npc_opener_ok(atk, att, dist, 0, check_stamina))
            continue;
        uint32_t weight = attack_weight(atk);
        if (roll < weight)
            return idx;
        roll -= weight;
    }
    return UINT32_MAX;
}

static void begin_attack(struct rvn_combatant *att, uint32_t idx,
                         const struct rvn_char_attack *atk)
{
    uint32_t total = 8;
    int32_t cost = 10;
    att->active_is_playanim = (atk && (atk->flags & RVN_CA_PLAYANIM) != 0u) ? 1u : 0u;
    att->last_was_playanim = att->active_is_playanim;
    if (atk) {
        uint32_t impact = atk->impact_tick > 0 ? (uint32_t)atk->impact_tick : 2u;
        total = atk->next_wait_ticks > 0 && (uint32_t)atk->next_wait_ticks > impact
            ? (uint32_t)atk->next_wait_ticks : impact + 3u;
        cost = atk->stamina_cost > 0 ? atk->stamina_cost : 0;
    }
    att->active_attack = idx;
    att->stamina = att->stamina > cost ? att->stamina - cost : 0;
    if (att->active_is_playanim)
        total = atk->next_wait_ticks > 0 ? (uint32_t)atk->next_wait_ticks : 14u;
    att->state = att->active_is_playanim ? RVN_COMBAT_RECOVERY : RVN_COMBAT_WINDUP;
    att->state_tick = 0;
    att->state_duration = total;
    att->hit_resolved = att->active_is_playanim;
    att->stamina_wait_tick = 0;
    att->anim_frame = 0;
    ++att->attacks_started;
    copy_text(att->anim_state, sizeof att->anim_state,
              atk && (att->active_is_playanim || atk->anim_name[0]) ? atk->anim_name : "attack");
    if (!att->active_is_playanim)
        copy_text(att->last_attack, sizeof att->last_attack, att->anim_state);
}

int rvn_combat_start_attack_rng(struct rvn_combatant *att,
                                const struct rvn_char_catalog *chars, uint8_t button,
                                int32_t dist_to_target, struct rvn_rng *rng)
{
    if (!att || att->paralyze_ticks > 0)
        return -1;
    uint8_t prior_combo_step = att->combo_step;
    if (att->state == RVN_COMBAT_IDLE)
        att->combo_step = 1;
    else if (att->state == RVN_COMBAT_RECOVERY && att->combo_step > 0 &&
             att->combo_step < 3)
        ++att->combo_step;
    else
        return -1;

    int32_t want_btn = (button >= 2 && button <= 6) ? button : att->combo_step;
    const struct rvn_char_def *def = char_at(chars, att->char_idx);
    uint32_t count = available_attacks(chars, def);
    if (!att->is_player && button == 0 && def && count > 0) {
        if (rng) {
            uint32_t roll = 1u + rvn_rng_below(rng, 50u);
            roll += 1u + rvn_rng_below(rng, 50u);
            for (uint64_t attempt = 0; attempt < 2ull * count; ++attempt) {
                uint32_t idx = def->first_attack + rvn_rng_below(rng, count);
                const struct rvn_char_attack *atk = &chars->attacks[idx];
                if (npc_opener_ok(atk, att, dist_to_target, 1, 1) && attack_weight(atk) >= roll) {
                    begin_attack(att, idx, atk);
                    return 0;
                }
            }
        }
        uint32_t idx = pick_npc_melee(chars, def, count, att, dist_to_target, 1, rng);
        if (idx == UINT32_MAX)
            idx = pick_npc_melee(chars, def, count, att, dist_to_target, 0, rng);
        if (idx != UINT32_MAX) {
            begin_attack(att, idx, &chars->attacks[idx]);
            return 0;
        }
        if (!att->last_was_playanim) {
            for (uint32_t i = 0; i < count; ++i) {
                idx = def->first_attack + i;
                const struct rvn_char_attack *atk = &chars->attacks[idx];
                if ((atk->flags & RVN_CA_PLAYANIM) &&
                    npc_opener_ok(atk, att, dist_to_target, 1, 0)) {
                    begin_attack(att, idx, atk);
                    return 0;
                }
            }
        }
        att->combo_step = prior_combo_step;
        return -1;
    }
    uint32_t best = UINT32_MAX;
    int best_score = -1;
    uint64_t total_weight = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t idx = def->first_attack + i;
        const struct rvn_char_attack *atk = &chars->attacks[idx];
        int score = melee_attack_score(atk, att, want_btn, dist_to_target);
        if (score > best_score) {
            best_score = score;
            best = idx;
            total_weight = 0;
        }
        if (rng && score >= 0 && score == best_score)
            total_weight += attack_weight(atk);
    }
    if (total_weight) {
        uint64_t roll = roll_attack_weight(rng, total_weight);
        uint32_t end = def->first_attack + count;
        for (uint32_t idx = best; idx < end; ++idx) {
            const struct rvn_char_attack *atk = &chars->attacks[idx];
            if (melee_attack_score(atk, att, want_btn, dist_to_target) != best_score)
                continue;
            uint32_t weight = attack_weight(atk);
            if (roll < weight) {
                best = idx;
                break;
            }
            roll -= weight;
        }
    }
    begin_attack(att, best, attack_at(chars, best));
    return 0;
}

int rvn_combat_start_attack(struct rvn_combatant *att,
                            const struct rvn_char_catalog *chars, uint8_t button,
                            int32_t dist_to_target)
{
    return rvn_combat_start_attack_rng(att, chars, button, dist_to_target, NULL);
}

int rvn_combat_start_named_attack(struct rvn_combatant *att,
                                  const struct rvn_char_catalog *chars,
                                  const char *anim_name)
{
    if (!att || att->paralyze_ticks > 0 || !anim_name || !*anim_name ||
        (att->state != RVN_COMBAT_IDLE && att->state != RVN_COMBAT_RECOVERY))
        return -1;

    const struct rvn_char_def *def = char_at(chars, att->char_idx);
    uint32_t count = available_attacks(chars, def);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t idx = def->first_attack + i;
        const struct rvn_char_attack *atk = &chars->attacks[idx];
        if (eq_ci(atk->anim_name, anim_name)) {
            att->combo_step = att->state == RVN_COMBAT_IDLE ? 1u :
                att->combo_step < 3u ? att->combo_step + 1u : 3u;
            begin_attack(att, idx, atk);
            return 0;
        }
    }
    return -1;
}

static int start_auto_combo(struct rvn_combatant *att, const struct rvn_char_catalog *chars)
{
    const struct rvn_char_attack *previous = attack_at(chars, att->active_attack);
    if (!previous || !(previous->flags & RVN_CA_AUTOCOMBO) || att->combo_step >= 8u)
        return 0;

    const struct rvn_char_def *def = char_at(chars, att->char_idx);
    uint32_t count = available_attacks(chars, def);
    uint32_t next = UINT32_MAX;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t idx = def->first_attack + i;
        const struct rvn_char_attack *atk = &chars->attacks[idx];
        if (!normal_melee_attack(atk, att))
            continue;
        if (atk->chain_name[0] && eq_ci(atk->chain_name, previous->anim_name)) {
            next = idx;
            break;
        }
        if (next == UINT32_MAX && !atk->chain_name[0] &&
            previous->button > 0 && previous->button < 3 &&
            atk->button == previous->button + 1)
            next = idx;
    }
    if (next == UINT32_MAX)
        return 0;
    ++att->combo_step;
    begin_attack(att, next, &chars->attacks[next]);
    return 1;
}

static int magic_attack_matches(const struct rvn_char_attack *atk,
                                const struct rvn_combatant *caster,
                                int32_t dist, int walk_mode)
{
    if (!(atk->flags & RVN_CA_MAGICATTACK) ||
        ((atk->flags & RVN_CA_WALKMODE) != 0u) != (walk_mode != 0) ||
        dist < atk->select_min_dist || dist > atk->select_max_dist)
        return 0;
    switch (atk->mastat_kind) {
    case 0:
    case RVN_MASTAT_NONE: return 1;
    case RVN_MASTAT_HEALTHLT: return caster->hp < atk->mastat_val;
    case RVN_MASTAT_HEALTHGT: return caster->hp > atk->mastat_val;
    case RVN_MASTAT_MANALT: return caster->mana < atk->mastat_val;
    case RVN_MASTAT_MANAGT: return caster->mana > atk->mastat_val;
    default: return 0;
    }
}

int rvn_combat_select_magic_attack(const struct rvn_combatant *caster,
                                  const struct rvn_char_catalog *chars,
                                  int32_t dist, int walk_mode, struct rvn_rng *rng,
                                  const struct rvn_char_attack **out_atk)
{
    if (!out_atk || !caster)
        return 0;
    const struct rvn_char_def *def = char_at(chars, caster->char_idx);
    uint32_t count = available_attacks(chars, def);
    uint64_t total_weight = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const struct rvn_char_attack *atk = &chars->attacks[def->first_attack + i];
        if (!magic_attack_matches(atk, caster, dist, walk_mode))
            continue;
        if (!rng) {
            *out_atk = atk;
            return 1;
        }
        total_weight += attack_weight(atk);
    }
    if (!total_weight)
        return 0;
    uint64_t roll = roll_attack_weight(rng, total_weight);
    for (uint32_t i = 0; i < count; ++i) {
        const struct rvn_char_attack *atk = &chars->attacks[def->first_attack + i];
        if (!magic_attack_matches(atk, caster, dist, walk_mode))
            continue;
        uint32_t weight = attack_weight(atk);
        if (roll < weight) {
            *out_atk = atk;
            return 1;
        }
        roll -= weight;
    }
    return 0;
}

int rvn_combat_start_block(struct rvn_combatant *c,
                           const struct rvn_char_catalog *chars, struct rvn_rng *rng)
{
    if (!c || c->paralyze_ticks > 0 || c->state != RVN_COMBAT_IDLE)
        return -1;
    const struct rvn_char_def *def = char_at(chars, c->char_idx);
    int64_t duration = def && def->block_min_ticks > 0 ? def->block_min_ticks : 10;
    if (def && rng && def->block_max_ticks > def->block_min_ticks) {
        uint64_t span = (int64_t)def->block_max_ticks - def->block_min_ticks + 1;
        uint32_t draw = rvn_rng_below(rng, span > UINT32_MAX ? UINT32_MAX : (uint32_t)span);
        duration = (int64_t)def->block_min_ticks + draw;
    }
    c->state = RVN_COMBAT_BLOCK;
    c->state_tick = 0;
    c->state_duration = (uint32_t)clamp_i32(duration, 1, INT32_MAX);
    c->combo_step = 0;
    strcpy(c->anim_state, "block");
    c->anim_frame = 0;
    return 0;
}

int rvn_combat_rules_load_vfs(const struct rvn_vfs *vfs, const char *path,
                              struct rvn_combat_rules *out)
{
    uint8_t *buf = NULL;
    size_t len = 0;
    if (!vfs || !path || !out ||
        rvn_vfs_read(vfs, path, RVN_VFS_HARD_MAX_READ, &buf, &len) != RVN_VFS_OK)
        return -1;
    int result = rvn_combat_rules_load_buf(buf, len, out);
    free(buf);
    return result;
}

int rvn_char_catalog_load_vfs(const struct rvn_vfs *vfs, const char *path,
                              struct rvn_char_catalog *out)
{
    uint8_t *buf = NULL;
    size_t len = 0;
    if (!vfs || !path || !out ||
        rvn_vfs_read(vfs, path, RVN_VFS_HARD_MAX_READ, &buf, &len) != RVN_VFS_OK)
        return -1;
    int result = rvn_char_catalog_load_buf(buf, len, out);
    free(buf);
    return result;
}

static void set_state(struct rvn_combatant *c, enum rvn_combat_state state,
                      uint32_t duration, const char *animation)
{
    c->state = state;
    c->state_tick = 0;
    c->state_duration = duration;
    c->combo_step = 0;
    c->anim_frame = 0;
    copy_text(c->anim_state, sizeof c->anim_state, animation);
}

static int32_t regenerate(int32_t value, int32_t max, int32_t rate, int divisor)
{
    if (value >= max || rate <= 0 || divisor <= 0)
        return value;
    int64_t gain = (int64_t)max * rate / divisor;
    return clamp_i32((int64_t)value + (gain > 0 ? gain : 1), INT32_MIN, max);
}

static uint32_t regen_period_ticks(int32_t configured_period)
{
    uint32_t period = configured_period > 0 ? (uint32_t)configured_period : 180u;
    if (configured_period >= 100)
        period /= 33u;
    return period > 0 ? period : 1u;
}

static void idle_step(struct rvn_combatant *c, const struct rvn_combat_rules *r)
{
    ++c->stamina_wait_tick;
    ++c->regen_tick;
    const uint32_t wait = r->fatigue_wait >= 0 ? (uint32_t)r->fatigue_wait : 0u;
    if (r->fatigue_regen > 0 && c->stamina_wait_tick >= wait)
        c->stamina = regenerate(c->stamina, c->max_stamina, r->fatigue_regen, 300);
    if (r->health_regen_pct > 0 && r->health_regen_period > 0 &&
        c->regen_tick % regen_period_ticks(r->health_regen_period) == 0)
        c->hp = regenerate(c->hp, c->max_hp, r->health_regen_pct, 100);
    if (r->mana_regen_pct > 0 && r->mana_regen_period > 0 &&
        c->regen_tick % regen_period_ticks(r->mana_regen_period) == 0)
        c->mana = regenerate(c->mana, c->max_mana, r->mana_regen_pct, 100);
}

static int in_strike_arc(int32_t fx, int32_t fy, int64_t dx, int64_t dy,
                         int64_t dist_sq, int32_t hit_angle)
{
    /* round(1024 * cos(k * pi / 256)^2) */
    static const uint16_t cos2_q10[129] = {
        1024, 1024, 1023, 1023, 1022, 1020, 1018, 1016, 1014, 1012, 1009, 1005,
        1002, 998, 994, 990, 985, 980, 975, 969, 964, 957, 951, 945,
        938, 931, 923, 916, 908, 900, 891, 883, 874, 865, 856, 846,
        837, 827, 817, 807, 796, 786, 775, 764, 753, 742, 731, 719,
        708, 696, 684, 673, 661, 649, 636, 624, 612, 600, 587, 575,
        562, 550, 537, 525, 512, 499, 487, 474, 462, 449, 437, 424,
        412, 400, 388, 375, 363, 351, 340, 328, 316, 305, 293, 282,
        271, 260, 249, 238, 228, 217, 207, 197, 187, 178, 168, 159,
        150, 141, 133, 124, 116, 108, 101, 93, 86, 79, 73, 67,
        60, 55, 49, 44, 39, 34, 30, 26, 22, 19, 15, 12,
        10, 8, 6, 4, 2, 1, 1, 0, 0,
    };
    if (dist_sq == 0)
        return 1;
    const int32_t arc = hit_angle > 0 ? (hit_angle > 256 ? 256 : hit_angle) : 128;
    if (arc >= 255)
        return 1;

    const int64_t dot = (int64_t)fx * dx + (int64_t)fy * dy;
    const int64_t f2 = (int64_t)fx * fx + (int64_t)fy * fy;
    const int wide = arc > 128;
    if (wide && dot >= 0)
        return 1;
    if (!wide && dot < 0)
        return 0;

    /* Facing units give f2 <= 2 and melee range bounds dist_sq by INT32_MAX^2.
     * Divide before multiplying by the Q10 weight to preserve full precision. */
    const int64_t base = dist_sq * f2;
    const int64_t weight = cos2_q10[wide ? 256 - arc : arc];
    const int64_t remainder = (base % 1024) * weight;
    const int64_t threshold = (base / 1024) * weight + remainder / 1024;
    if (wide)
        return dot * dot <= threshold;
    return dot * dot >= threshold + (remainder % 1024 != 0);
}

static uint32_t melee_target(const struct rvn_combatant *actors, uint32_t count,
                             uint32_t index, const struct rvn_char_catalog *chars,
                             const struct rvn_char_def *def,
                             const struct rvn_char_attack *atk, int allow_pvp)
{
    const struct rvn_combatant *att = &actors[index];
    int64_t min = atk && atk->hit_min_range > 0 ? atk->hit_min_range : 0;
    int64_t max = def && def->max_attack_range > 0 ? def->max_attack_range : 64;
    if (atk && atk->hit_max_range > 0)
        max = atk->hit_max_range;
    int64_t nearest = INT64_MAX;
    uint32_t best = UINT32_MAX;
    int32_t fx, fy;
    rvn_nav_facing_unit(att->facing, &fx, &fy);
    for (uint32_t j = 0; j < count; ++j) {
        const struct rvn_combatant *other = &actors[j];
        if (j == index || other->hp <= 0 || other->state == RVN_COMBAT_DEAD ||
            (other->boss_flags & RVN_CF_INVULNERABLE))
            continue;
        int64_t dz = (int64_t)other->z - att->z;
        if (dz < -RVN_COMBAT_MAX_Z_REACH || dz > RVN_COMBAT_MAX_Z_REACH)
            continue;
        int64_t dx = (int64_t)other->x - att->x;
        int64_t dy = (int64_t)other->y - att->y;
        if (dx < -max || dx > max || dy < -max || dy > max)
            continue;
        int64_t dist = dx * dx + dy * dy;
        if (dist < min * min || dist > max * max || dist >= nearest ||
            ((!atk || dist > 100) &&
             !in_strike_arc(fx, fy, dx, dy, dist, atk ? atk->hit_angle : 128)))
            continue;
        const struct rvn_char_def *other_def = char_at(chars, other->char_idx);
        if (att->is_player && other->is_player) {
            if (!allow_pvp || (allow_pvp == 2 && !(att->pvp_opt_in && other->pvp_opt_in)))
                continue;
        } else if (def && other_def ? !rvn_char_is_hostile(def, other_def, 0)
                                    : other->is_player == att->is_player) {
            continue;
        }
        best = j;
        nearest = dist;
    }
    return best;
}

static int64_t add_sat(int64_t a, int64_t b)
{
    if (b > 0 && a > INT64_MAX - b)
        return INT64_MAX;
    if (b < 0 && a < INT64_MIN - b)
        return INT64_MIN;
    return a + b;
}

static int64_t melee_damage(const struct rvn_combatant *att,
                            const struct rvn_combatant *target,
                            const struct rvn_char_def *att_def,
                            const struct rvn_char_def *target_def,
                            const struct rvn_char_attack *atk)
{
    int64_t weapon = att->weapon_damage > 0 ? att->weapon_damage :
                     (att_def && att_def->weapon_damage > 0 ? att_def->weapon_damage : 10);
    int64_t modifier = 100 + (int64_t)(atk ? atk->damage_mod : 10) +
                       (int64_t)att->weapon_damage_mod -
                       (target_def ? target_def->damage_mods[1] : 0);
    int64_t base = weapon * (modifier / 100) + weapon * (modifier % 100) / 100 -
                   target->armor_prot - (target->shield_ticks > 0 ? 15 : 0);
    int64_t strength = 100 + (int64_t)att->strength_mod;
    if (base <= 0 || strength <= 0)
        return 1;
    if (base > INT64_MAX / strength)
        return INT64_MAX;
    int64_t damage = base * strength / 100;
    return damage > 0 ? damage : 1;
}

static const struct rvn_char_impact *find_impact(const struct rvn_char_catalog *chars,
                                                const struct rvn_char_attack *atk,
                                                int64_t damage)
{
    if (!atk || !chars->impacts || atk->first_impact >= chars->impact_count)
        return NULL;
    uint32_t available = chars->impact_count - atk->first_impact;
    for (uint32_t i = 0; i < atk->impact_count && i < available; ++i) {
        const struct rvn_char_impact *imp = &chars->impacts[atk->first_impact + i];
        if (damage >= imp->min_damage && (imp->max_damage <= 0 || damage <= imp->max_damage))
            return imp;
    }
    return NULL;
}

static int64_t knockback_distance(int64_t dx, int64_t dy)
{
    const uint64_t squared = (uint64_t)(dx * dx + dy * dy);
    uint64_t remainder = squared;
    uint64_t root = 0;
    for (uint64_t bit = UINT64_C(1) << 62; bit; bit >>= 2) {
        if (remainder >= root + bit) {
            remainder -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
    }
    return (int64_t)(root + (remainder != 0));
}

static int abs_octant_diff(enum rvn_facing a, enum rvn_facing b)
{
    unsigned int diff = ((unsigned int)a - (unsigned int)b) & 7u;
    return (int)(diff > 4u ? 8u - diff : diff);
}

static void melee_hit(struct rvn_combatant *att, struct rvn_combatant *target,
                      const struct rvn_combat_rules *r, const struct rvn_char_catalog *chars,
                      const struct rvn_char_def *att_def, const struct rvn_char_attack *atk,
                      struct rvn_rng *rng)
{
    const struct rvn_char_def *def = char_at(chars, target->char_idx);
    int32_t fx, fy;
    rvn_nav_facing_unit(target->facing, &fx, &fy);
    int64_t dx = (int64_t)att->x - target->x;
    int64_t dy = (int64_t)att->y - target->y;
    /* A 96/256 strike arc has a 67.5-degree half-angle and a Q10 weight of 150. */
    int facing = in_strike_arc(fx, fy, dx, dy, dx * dx + dy * dy, 96);
    int blocking = target->paralyze_ticks == 0 && target->state == RVN_COMBAT_BLOCK;
    if (facing && target->state == RVN_COMBAT_IDLE && def && rng &&
        def->block_chance > 0 && rvn_rng_below(rng, 100) < (uint32_t)def->block_chance)
        blocking = rvn_combat_start_block(target, chars, rng) == 0;

    int64_t off_level = (int64_t)att->level *
                        (att->is_player ? r->tohit_range_plyr : r->tohit_range_char);
    int64_t def_level = (int64_t)target->level *
                        (target->is_player ? r->tohit_range_plyr : r->tohit_range_char);
    int64_t mods = (int64_t)r->tohit_center + att->attack_mod - target->defense_mod;
    if (atk)
        mods += (int64_t)atk->attack_skill + atk->weapon_skill;
    enum rvn_facing toward = rvn_nav_facing_from_delta(
        clamp_i32(dx, INT32_MIN, INT32_MAX), clamp_i32(dy, INT32_MIN, INT32_MAX));
    if (blocking) {
        mods -= abs_octant_diff(target->facing, toward) <= 2
                    ? r->tohit_block : r->tohit_block / 2;
    }
    if (!facing)
        mods += r->tohit_face;
    int32_t tohit = clamp_i32(add_sat(add_sat(off_level, -def_level), mods), 5, 95);
    uint32_t roll = rng ? rvn_rng_below(rng, 100) : 0;
    if (roll >= (uint32_t)tohit) {
        att->invis_ticks = 0u;
        if (blocking) {
            ++target->hits_blocked;
            if (atk && atk->block_state[0])
                copy_text(att->anim_state, sizeof att->anim_state, atk->block_state);
        }
        return;
    }
    int64_t damage = melee_damage(att, target, att_def, def, atk);
    if (target->boss_flags & RVN_CF_HALFDAMAGE_PHYS)
        damage /= 2;
    if (target->boss_flags & RVN_CF_ARMORED)
        damage /= 7;
    if (target->hp > 0 && (dx != 0 || dy != 0) &&
        abs_octant_diff(target->facing, toward) >= 3 &&
        abs_octant_diff(att->facing, target->facing) <= 1 &&
        (att->invis_ticks > 0 || att->stealth_bonus >= 10 ||
         (att->weapon_mask & RVN_WM_KNIFE) != 0u)) {
        if (att->invis_ticks > 0 || (att->weapon_mask & RVN_WM_KNIFE) != 0u)
            damage = add_sat(damage, damage);
        else
            damage = add_sat(damage, damage / 2);
    }
    att->invis_ticks = 0u;
    ++att->hits_landed;
    int32_t old_hp = target->hp;
    int32_t min_hp = (target->boss_flags & RVN_CF_NODIE) ? 1 : 0;
    target->last_hit_fatal = 0u;
    target->hp = target->hp - min_hp >= damage ? target->hp - (int32_t)damage : min_hp;
    int32_t dealt = old_hp - target->hp;
    if (target->hp == 0 && old_hp > 0 && att->is_player &&
        ((atk && (atk->flags & (RVN_CA_SPECIAL | RVN_CA_DEATH)) != 0u) ||
         (target->max_hp > 0 && dealt >= target->max_hp / 3)))
        target->last_hit_fatal = 1u;
    if (target->hp > 0 && att->weapon_poison > 0) {
        int64_t net = (int64_t)att->weapon_poison - (int64_t)target->poison_resist;
        if (net > 0) {
            int64_t ticks = net > INT64_MAX / 6 ? INT64_MAX : net * 6;
            target->poison_ticks = clamp_i32(add_sat(target->poison_ticks, ticks), 0, INT32_MAX);
        }
    }
    if (!target->hp) {
        set_state(target, RVN_COMBAT_DEAD, 0,
                  atk && atk->death_state[0] ? atk->death_state : "death");
        return;
    }
    if (target->boss_flags & RVN_CF_NO_STAGGER)
        return;
    const struct rvn_char_impact *imp = find_impact(chars, atk, damage);
    uint32_t dur = imp && imp->loop_ticks > 0 ? (uint32_t)imp->loop_ticks :
                   imp && (imp->flags & (RVN_CAI_STUN | RVN_CAI_KNOCKDOWN)) ? 24u : 6u;
    set_state(target, RVN_COMBAT_IMPACT, dur,
              imp && imp->anim_name[0] ? imp->anim_name : "impact");
    if (imp && (imp->snap_dist > 0 || (imp->flags & RVN_CAI_FLYBACK)) &&
        !(atk && (atk->flags & RVN_CA_NOPUSH))) {
        dx = -dx;
        dy = -dy;
        if (!dx && !dy) {
            rvn_nav_facing_unit(att->facing, &fx, &fy);
            dx = fx;
            dy = fy;
        }
        int32_t push = imp->snap_dist > 0 ? imp->snap_dist : 24;
        uint8_t ticks = imp->snap_ticks > 0 ? (uint8_t)clamp_i32(imp->snap_ticks, 1, 12) : 6u;
        int64_t scale = knockback_distance(dx, dy) * ticks;
        target->knockback_dx = (int16_t)clamp_i32(dx * push / scale, INT16_MIN, INT16_MAX);
        target->knockback_dy = (int16_t)clamp_i32(dy * push / scale, INT16_MIN, INT16_MAX);
        target->knockback_ticks = ticks;
    }
}

void rvn_combat_step(struct rvn_combatant *actors, uint32_t count,
                     const struct rvn_combat_rules *rules,
                     const struct rvn_char_catalog *chars, struct rvn_rng *rng,
                     int allow_pvp)
{
    if (!actors)
        return;
    for (uint32_t i = 0; i < count; ++i)
        actors[i].last_attacker_idx = -1;
    struct rvn_combat_rules defaults;
    if (!rules) {
        rvn_combat_rules_defaults(&defaults);
        rules = &defaults;
    }
    const int32_t poison_period = rules->poison_period > 0 ? rules->poison_period : 6;
    const int32_t poison_dmg_pct = rules->poison_damage;
    /* Apply queued pushes before resolving new hits, regardless of actor order. */
    for (uint32_t i = 0; i < count; ++i) {
        struct rvn_combatant *c = &actors[i];
        if (!c->knockback_ticks || c->hp <= 0 || c->state == RVN_COMBAT_DEAD)
            continue;
        c->x = clamp_i32((int64_t)c->x + c->knockback_dx, INT32_MIN, INT32_MAX);
        c->y = clamp_i32((int64_t)c->y + c->knockback_dy, INT32_MIN, INT32_MAX);
        if (--c->knockback_ticks == 0) {
            c->knockback_dx = 0;
            c->knockback_dy = 0;
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        struct rvn_combatant *c = &actors[i];
        int paralyzed = c->paralyze_ticks > 0;
        if (c->iced_ticks > 0)
            --c->iced_ticks;
        if (c->paralyze_ticks > 0)
            --c->paralyze_ticks;
        if (c->invis_ticks > 0)
            --c->invis_ticks;
        if (c->shield_ticks > 0)
            --c->shield_ticks;
        if (c->light_ticks > 0)
            --c->light_ticks;
        if (c->hp <= 0 && c->state != RVN_COMBAT_DEAD) {
            c->hp = 0;
            set_state(c, RVN_COMBAT_DEAD, c->state_duration, "death");
        }
        if (c->poison_ticks == 0 && c->hp > 0)
            c->poison_attacker_idx = -1;
        if (c->state == RVN_COMBAT_DEAD)
            continue;
        if (c->poison_ticks > 0) {
            --c->poison_ticks;
            if (poison_dmg_pct > 0 && (c->poison_ticks % poison_period) == 0 &&
                !(c->boss_flags & RVN_CF_INVULNERABLE)) {
                /* The default 100 deducts 1 HP per interval. */
                int32_t pdmg = poison_dmg_pct / 100;
                if (pdmg < 1) pdmg = 1;
                int32_t min_hp = (c->boss_flags & RVN_CF_NODIE) ? 1 : 0;
                int32_t next_hp = c->hp;
                if (next_hp > min_hp) {
                    next_hp -= pdmg;
                    if (next_hp < min_hp) next_hp = min_hp;
                }
                c->hp = next_hp;
                if (c->hp <= 0) {
                    c->hp = 0;
                    c->last_attacker_idx = c->poison_attacker_idx;
                    set_state(c, RVN_COMBAT_DEAD, c->state_duration, "death");
                    continue;
                }
            }
        }
        if (c->poison_ticks == 0 && c->hp > 0)
            c->poison_attacker_idx = -1;
        if (paralyzed) {
            c->hold_block = 0u;
            if (c->state == RVN_COMBAT_BLOCK)
                set_state(c, RVN_COMBAT_IDLE, 0, "stand");
            continue;
        }
        if (c->state == RVN_COMBAT_IDLE) {
            if (c->hold_block && c->stamina > 0 && rvn_combat_start_block(c, chars, rng) == 0)
                continue;
            idle_step(c, rules);
            continue;
        }
        ++c->state_tick;
        if (c->state == RVN_COMBAT_BLOCK && c->hold_block && c->stamina > 0) {
            ++c->regen_tick;
            if (c->regen_tick % 10u == 0u)
                --c->stamina;
            if (c->stamina > 0 && c->state_tick >= c->state_duration)
                c->state_tick = c->state_duration > 1u ? c->state_duration - 1u : 0u;
        }
        c->anim_frame = c->state_tick / 2u;
        if (c->state == RVN_COMBAT_WINDUP) {
            const struct rvn_char_attack *atk = attack_at(chars, c->active_attack);
            uint32_t tick = atk && atk->impact_tick > 0 ? (uint32_t)atk->impact_tick : 3u;
            if (!c->hit_resolved && c->state_tick >= tick) {
                c->hit_resolved = 1;
                const struct rvn_char_def *def = char_at(chars, c->char_idx);
                uint32_t target = melee_target(actors, count, i, chars, def, atk, allow_pvp);
                if (target != UINT32_MAX) {
                    int32_t prev_hp = actors[target].hp;
                    int32_t prev_poison = actors[target].poison_ticks;
                    melee_hit(c, &actors[target], rules, chars, def, atk, rng);
                    if (actors[target].poison_ticks > prev_poison)
                        actors[target].poison_attacker_idx = (int32_t)i;
                    if (actors[target].hp < prev_hp)
                        actors[target].last_attacker_idx = (int32_t)i;
                } else if (atk && !(atk->flags & RVN_CA_NOMISS) && atk->miss_state[0])
                    copy_text(c->anim_state, sizeof c->anim_state, atk->miss_state);
                c->invis_ticks = 0u;
                c->state_duration = c->state_duration > c->state_tick
                    ? c->state_duration - c->state_tick : 1u;
                c->state = RVN_COMBAT_RECOVERY;
                c->state_tick = 0;
            }
        } else if ((c->state == RVN_COMBAT_RECOVERY || c->state == RVN_COMBAT_BLOCK ||
                    c->state == RVN_COMBAT_IMPACT) && c->state_tick >= c->state_duration) {
            if (c->state == RVN_COMBAT_RECOVERY && !c->active_is_playanim &&
                !c->is_player && start_auto_combo(c, chars))
                continue;
            set_state(c, RVN_COMBAT_IDLE, 0, "stand");
            c->active_attack = UINT32_MAX;
            c->active_is_playanim = 0u;
            c->hit_resolved = 0;
        }
    }
}

int rvn_combat_rules_load_buf(const uint8_t *buf, size_t len,
                              struct rvn_combat_rules *out)
{
    if (!buf || !out)
        return -1;

    struct rvn_def d;
    rvn_def_init(&d);
    if (rvn_def_parse(buf, len, RVN_DEF_F_EOL_QUOTES | RVN_DEF_F_LINE_CONT, &d) != RVN_DEF_OK)
        return -1;

    struct rvn_combat_rules tmp;
    rvn_combat_rules_defaults(&tmp);
    const struct {
        const char *key;
        uint32_t count;
        int32_t *fields[3];
    } rules[] = {
        {"HEALTHDATA", 3, {&tmp.health_per_level, &tmp.health_regen_pct, &tmp.health_regen_period}},
        {"FATIGUEDATA", 3, {&tmp.fatigue_wait, &tmp.fatigue_regen, &tmp.fatigue_per_level}},
        {"MANADATA", 3, {&tmp.mana_per_level, &tmp.mana_regen_pct, &tmp.mana_regen_period}},
        {"POISONDATA", 2, {&tmp.poison_period, &tmp.poison_damage}},
        {"DAYLENGTH", 1, {&tmp.day_length}},
        {"TWILIGHT", 2, {&tmp.twilight_len, &tmp.twilight_steps}},
        {"TOHITCENTER", 1, {&tmp.tohit_center}},
        {"TOHITRANGECHAR", 1, {&tmp.tohit_range_char}},
        {"TOHITRANGEPLYR", 1, {&tmp.tohit_range_plyr}},
        {"TOHITBLOCK", 1, {&tmp.tohit_block}},
        {"TOHITFACE", 1, {&tmp.tohit_face}}
    };

    for (uint32_t n = d.nodes[0].first_child; n != UINT32_MAX; n = d.nodes[n].next_sibling) {
        const struct rvn_def_node *nd = &d.nodes[n];
        if (nd->kind != RVN_DEF_NODE_STMT || nd->tok_count < 2 ||
            d.tokens[nd->first_tok].kind != RVN_DEF_TOK_IDENT)
            continue;
        const char *key = rvn_def_tok_text(&d, nd->first_tok);
        for (size_t r = 0; r < sizeof rules / sizeof rules[0]; ++r) {
            if (nd->tok_count != 2 * rules[r].count || !eq_ci(key, rules[r].key))
                continue;
            int32_t values[3];
            uint32_t i = 0;
            for (; i < rules[r].count; ++i) {
                uint32_t tok = nd->first_tok + 1 + 2 * i;
                if (d.tokens[tok].kind != RVN_DEF_TOK_NUMBER ||
                    (i && strcmp(rvn_def_tok_text(&d, tok - 1), ",") != 0))
                    break;
                const char *value = rvn_def_tok_text(&d, tok);
                char *end;
                long parsed = strtol(value, &end, 10);
                if (end == value || *end || parsed < INT32_MIN || parsed > INT32_MAX)
                    break;
                values[i] = (int32_t)parsed;
            }
            if (i == rules[r].count)
                for (uint32_t j = 0; j < i; ++j)
                    *rules[r].fields[j] = values[j];
            break;
        }
    }

    rvn_def_free(&d);
    *out = tmp;
    return 0;
}

uint64_t rvn_char_catalog_hash(const struct rvn_char_catalog *cat)
{
    if (!cat)
        return 0;

    struct rvn_hash hs;
    rvn_hash_init(&hs);
    rvn_hash_u32(&hs, cat->char_count);
    rvn_hash_u32(&hs, cat->attack_count);
    rvn_hash_u32(&hs, cat->impact_count);
#define HASH_U32(field) rvn_hash_u32(&hs, (uint32_t)(entry->field))
#define HASH_TEXT(field) rvn_hash_bytes(&hs, entry->field, strlen(entry->field) + 1)
    for (uint32_t i = 0; i < cat->char_count; ++i) {
        const struct rvn_char_def *entry = &cat->chars[i];
        HASH_TEXT(name); HASH_TEXT(class_name); HASH_TEXT(groups); HASH_TEXT(enemies);
        HASH_U32(flags);
        for (size_t j = 0; j < sizeof entry->damage_mods / sizeof entry->damage_mods[0]; ++j)
            HASH_U32(damage_mods[j]);
        HASH_U32(weapon_damage); HASH_U32(block_chance);
        HASH_U32(block_min_ticks); HASH_U32(block_max_ticks);
        HASH_U32(attack_freq_min); HASH_U32(attack_freq_max);
        HASH_U32(combat_range); HASH_U32(max_attack_range);
        HASH_U32(run_fatigue_rate); HASH_U32(run_fatigue_max);
        HASH_U32(health); HASH_U32(fatigue); HASH_U32(mana);
        HASH_U32(has_health); HASH_U32(has_fatigue); HASH_U32(has_mana);
        HASH_U32(first_attack); HASH_U32(attack_count);
        HASH_U32(magic_freq_min); HASH_U32(magic_freq_max); HASH_U32(no_paralyze);
        HASH_U32(sight_min); HASH_U32(sight_max); HASH_U32(sight_range); HASH_U32(sight_angle);
        HASH_U32(hear_min); HASH_U32(hear_max); HASH_U32(hear_range);
        HASH_U32(combat_range_exit); HASH_U32(weapon_type); HASH_U32(has_weapon_type);
        HASH_U32(retreat_at_hp); HASH_U32(retreat_at_mana); HASH_U32(retreat_for_ticks);
        HASH_U32(bow_wait_ticks); HASH_U32(armor_val); HASH_U32(defense_mod);
        HASH_U32(attack_mod); HASH_U32(poison_chance);
        HASH_U32(walk_speed); HASH_U32(run_speed); HASH_U32(combat_walk_speed);
    }
    for (uint32_t i = 0; i < cat->attack_count; ++i) {
        const struct rvn_char_attack *entry = &cat->attacks[i];
        HASH_TEXT(anim_name); HASH_TEXT(response_state); HASH_TEXT(block_state);
        HASH_TEXT(miss_state); HASH_TEXT(death_state); HASH_TEXT(chain_name);
        HASH_U32(flags); HASH_U32(weapon_mask); HASH_U32(button);
        HASH_U32(block_ticks); HASH_U32(impact_tick);
        HASH_U32(next_wait_ticks); HASH_U32(chain_expire_ticks);
        HASH_U32(select_min_dist); HASH_U32(select_max_dist);
        HASH_U32(hit_min_range); HASH_U32(hit_max_range); HASH_U32(hit_angle);
        HASH_U32(damage_mod); HASH_U32(stamina_cost); HASH_U32(attack_skill);
        HASH_U32(weapon_skill); HASH_U32(weight_pct);
        HASH_U32(swipe_start); HASH_U32(swipe_end); HASH_U32(is_fatigue_attack);
        HASH_U32(first_impact); HASH_U32(impact_count);
        HASH_TEXT(spell_name); HASH_U32(mastat_kind); HASH_U32(mastat_val);
    }
    for (uint32_t i = 0; i < cat->impact_count; ++i) {
        const struct rvn_char_impact *entry = &cat->impacts[i];
        HASH_TEXT(anim_name); HASH_TEXT(loop_name);
        HASH_U32(flags); HASH_U32(loop_ticks); HASH_U32(min_damage);
        HASH_U32(max_damage); HASH_U32(snap_dist); HASH_U32(snap_ticks);
    }
#undef HASH_TEXT
#undef HASH_U32
    return rvn_hash_digest(&hs);
}

void rvn_combat_hash(const struct rvn_combatant *actors, uint32_t count,
                     struct rvn_hash *hs)
{
    rvn_hash_u32(hs, count);
    for (uint32_t i = 0; i < count; ++i) {
        const struct rvn_combatant *c = &actors[i];
#define HASH_U32(field) rvn_hash_u32(hs, (uint32_t)(c->field))
        rvn_hash_bytes(hs, c->name, strlen(c->name) + 1);
        HASH_U32(char_idx); HASH_U32(world_entity); HASH_U32(is_player); HASH_U32(weapon_mask);
        HASH_U32(level); HASH_U32(x); HASH_U32(y); HASH_U32(z); HASH_U32(facing);
        HASH_U32(hp); HASH_U32(max_hp); HASH_U32(stamina); HASH_U32(max_stamina);
        HASH_U32(mana); HASH_U32(max_mana); HASH_U32(attack_mod); HASH_U32(defense_mod);
        HASH_U32(armor_prot); HASH_U32(strength_mod);
        HASH_U32(weapon_damage); HASH_U32(weapon_damage_mod); HASH_U32(weapon_poison);
        HASH_U32(poison_resist); HASH_U32(poison_ticks);
        HASH_U32(state); HASH_U32(state_tick);
        HASH_U32(state_duration); HASH_U32(active_attack); HASH_U32(combo_step); HASH_U32(hit_resolved);
        HASH_U32(last_was_playanim); HASH_U32(active_is_playanim);
        HASH_U32(knockback_dx); HASH_U32(knockback_dy); HASH_U32(knockback_ticks);
        HASH_U32(regen_tick); HASH_U32(stamina_wait_tick); HASH_U32(attacks_started);
        HASH_U32(hits_landed); HASH_U32(hits_blocked);
        rvn_hash_bytes(hs, c->anim_state, strlen(c->anim_state) + 1);
        rvn_hash_bytes(hs, c->last_attack, strlen(c->last_attack) + 1);
        HASH_U32(anim_frame);
        HASH_U32(boss_flags); HASH_U32(iced_ticks); HASH_U32(paralyze_ticks); HASH_U32(boss_type); HASH_U32(boss_phase);
        HASH_U32(stealth_bonus); HASH_U32(invis_ticks); HASH_U32(shield_ticks);
        HASH_U32(light_ticks); HASH_U32(hold_block);
#undef HASH_U32
    }
}

uint64_t rvn_combat_digest(const struct rvn_combatant *actors, uint32_t count)
{
    struct rvn_hash hs;
    rvn_hash_init(&hs);
    rvn_combat_hash(actors, count, &hs);
    return rvn_hash_digest(&hs);
}

struct col_span {
    uint32_t first, count;
};

struct catalog_symbol {
    const char *name;
    uint32_t val;
};

struct catalog_expr {
    const struct rvn_def *def;
    const struct catalog_symbol *symbols;
    size_t symbol_count;
    uint32_t pos, end;
};

static char catalog_punct(const struct rvn_def *d, uint32_t tok)
{
    return d->tokens[tok].kind == RVN_DEF_TOK_PUNCT
        ? rvn_def_tok_text(d, tok)[0] : '\0';
}

static int catalog_eval(struct catalog_expr *e, unsigned min_prec,
                        unsigned depth, uint32_t *out);

static int catalog_atom(struct catalog_expr *e, unsigned depth, uint32_t *out)
{
    if (e->pos == e->end || depth == 64)
        return -1;

    uint32_t tok = e->pos++;
    char op = catalog_punct(e->def, tok);
    const char *text = rvn_def_tok_text(e->def, tok);
    if (op == '+' || op == '-' || op == '~') {
        if (catalog_atom(e, depth + 1, out) != 0)
            return -1;
        if (op == '-')
            *out = 0u - *out;
        else if (op == '~')
            *out = ~*out;
        return 0;
    }
    if (op == '(') {
        if (catalog_eval(e, 1, depth + 1, out) != 0 ||
            e->pos == e->end || catalog_punct(e->def, e->pos) != ')')
            return -1;
        ++e->pos;
        return 0;
    }
    if (e->def->tokens[tok].kind == RVN_DEF_TOK_IDENT) {
        static const struct catalog_symbol mastats[] = {
            {"MASTAT_NONE", RVN_MASTAT_NONE},
            {"MASTAT_HEALTHLT", RVN_MASTAT_HEALTHLT},
            {"MASTAT_HEALTHGT", RVN_MASTAT_HEALTHGT},
            {"MASTAT_MANALT", RVN_MASTAT_MANALT},
            {"MASTAT_MANAGT", RVN_MASTAT_MANAGT}
        };
        for (size_t i = e->symbol_count; i > 0; --i) {
            if (eq_ci(text, e->symbols[i - 1].name)) {
                *out = e->symbols[i - 1].val;
                return 0;
            }
        }
        for (size_t i = 0; i < sizeof mastats / sizeof mastats[0]; ++i) {
            if (eq_ci(text, mastats[i].name)) {
                *out = mastats[i].val;
                return 0;
            }
        }
        return -1;
    }
    if (e->def->tokens[tok].kind != RVN_DEF_TOK_NUMBER)
        return -1;
    int negative = *text == '-';
    if (negative || *text == '+')
        ++text;
    int base = text[0] == '0' && (text[1] == 'x' || text[1] == 'X') ? 16 : 10;
    char *end;
    unsigned long long value = strtoull(text, &end, base);
    if (end == text || *end || value > UINT32_MAX)
        return -1;
    *out = negative ? 0u - (uint32_t)value : (uint32_t)value;
    return 0;
}

static int catalog_eval(struct catalog_expr *e, unsigned min_prec,
                        unsigned depth, uint32_t *out)
{
    if (catalog_atom(e, depth, out) != 0)
        return -1;
    while (e->pos < e->end) {
        char op = catalog_punct(e->def, e->pos);
        unsigned prec = op == '|' ? 1 : op == '^' ? 2 : op == '&' ? 3 : 0;
        if (prec < min_prec)
            break;
        ++e->pos;
        uint32_t rhs;
        if (catalog_eval(e, prec + 1, depth, &rhs) != 0)
            return -1;
        if (op == '|')
            *out |= rhs;
        else if (op == '^')
            *out ^= rhs;
        else
            *out &= rhs;
    }
    return 0;
}

static int catalog_value(const struct catalog_expr *context, struct col_span col,
                         uint32_t *out)
{
    struct catalog_expr e = *context;
    e.pos = col.first;
    e.end = col.first + col.count;
    return catalog_eval(&e, 1, 0, out) == 0 && e.pos == e.end ? 0 : -1;
}

static int catalog_ints(const struct catalog_expr *e, const struct col_span *cols,
                        int32_t *const *fields, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (!fields[i] || !cols[i].count)
            continue;
        uint32_t val;
        if (catalog_value(e, cols[i], &val) != 0)
            return -1;
        *fields[i] = val <= INT32_MAX ? (int32_t)val : (int32_t)((int64_t)val - INT64_C(4294967296));
    }
    return 0;
}

static int catalog_text(const struct rvn_def *d, struct col_span col,
                        char *dst, size_t cap)
{
    if (!col.count)
        return 0;
    if (col.count != 1 || catalog_punct(d, col.first))
        return -1;
    copy_text(dst, cap, rvn_def_tok_text(d, col.first));
    return 0;
}

static int catalog_list(const struct rvn_def *d, struct col_span args, char *dst,
                        size_t cap)
{
    if (args.count <= 1)
        return catalog_text(d, args, dst, cap);

    size_t used = 0;
    for (uint32_t i = 0; i < args.count; ++i) {
        uint32_t tok = args.first + i;
        if (i % 2 == 0 ? d->tokens[tok].kind != RVN_DEF_TOK_IDENT
                       : catalog_punct(d, tok) != ',')
            return -1;
        copy_text(dst + used, cap - used, rvn_def_tok_text(d, tok));
        used += strlen(dst + used);
    }
    return args.count % 2 == 0 ? -1 : 0;
}

static size_t catalog_cols(const struct rvn_def *d, struct col_span args,
                           struct col_span *cols, size_t cap)
{
    size_t count = 0;
    uint32_t start = args.first;
    uint32_t end = args.first + args.count;
    for (uint32_t tok = start; tok < end; ++tok) {
        if (catalog_punct(d, tok) == ',') {
            cols[count++] = (struct col_span){start, tok - start};
            if (count == cap)
                return count;
            start = tok + 1;
        }
    }
    if (args.count)
        cols[count++] = (struct col_span){start, end - start};
    return count;
}

static void *catalog_grow(void *items, size_t *cap, size_t count, size_t item_size)
{
    if (count < *cap)
        return items;
    size_t limit = SIZE_MAX / item_size;
    if (count >= limit)
        return NULL;
    size_t next = *cap > limit / 2 ? limit : *cap ? *cap * 2 : 16;
    if (next > limit)
        next = limit;
    void *grown = realloc(items, next * item_size);
    if (grown)
        *cap = next;
    return grown;
}

static int catalog_property(const struct catalog_expr *e, struct rvn_char_def *c,
                            const char *kw, struct col_span args,
                            const struct col_span cols[24])
{
    if (eq_ci(kw, "CLASS"))
        return catalog_text(e->def, args, c->class_name, sizeof c->class_name);
    if (eq_ci(kw, "GROUPS"))
        return catalog_list(e->def, args, c->groups, sizeof c->groups);
    if (eq_ci(kw, "ENEMIES"))
        return catalog_list(e->def, args, c->enemies, sizeof c->enemies);
    if (eq_ci(kw, "FLAGS"))
        return args.count ? catalog_value(e, args, &c->flags) : 0;
    if (eq_ci(kw, "NOPARALYZE")) {
        c->no_paralyze = 1u;
        return 0;
    }
    if (eq_ci(kw, "COMBATRANGE")) {
        int32_t *fields[] = {&c->combat_range, &c->combat_range_exit};
        if (catalog_ints(e, cols, fields, 2) != 0)
            return -1;
        if (!cols[1].count)
            c->combat_range_exit = clamp_i32((int64_t)c->combat_range + 64, INT32_MIN, INT32_MAX);
        return 0;
    }
    if (eq_ci(kw, "WEAPONTYPE") && cols[0].count) {
        int32_t *fields[] = {&c->weapon_type};
        if (catalog_ints(e, cols, fields, 1) != 0)
            return -1;
        c->has_weapon_type = 1u;
        return 0;
    }

    const struct {
        const char *key;
        size_t count;
        int32_t *fields[10];
    } props[] = {
        {"DAMAGEMODS", 10, {&c->damage_mods[0], &c->damage_mods[1], &c->damage_mods[2],
                           &c->damage_mods[3], &c->damage_mods[4], &c->damage_mods[5],
                           &c->damage_mods[6], &c->damage_mods[7], &c->damage_mods[8],
                           &c->damage_mods[9]}},
        {"WEAPONDAMAGE", 1, {&c->weapon_damage}},
        {"BLOCK", 3, {&c->block_chance, &c->block_min_ticks, &c->block_max_ticks}},
        {"ATTACKFREQ", 2, {&c->attack_freq_min, &c->attack_freq_max}},
        {"MAGICFREQ", 2, {&c->magic_freq_min, &c->magic_freq_max}},
        {"MAXATTACKRANGE", 1, {&c->max_attack_range}},
        {"RUNFATIGUE", 2, {&c->run_fatigue_rate, &c->run_fatigue_max}},
        {"SIGHT", 4, {&c->sight_min, &c->sight_max, &c->sight_range, &c->sight_angle}},
        {"HEARING", 3, {&c->hear_min, &c->hear_max, &c->hear_range}},
        {"RETREATAT", 1, {&c->retreat_at_hp}},
        {"RETREATATMANA", 1, {&c->retreat_at_mana}},
        {"RETREATFOR", 1, {&c->retreat_for_ticks}},
        {"BOWWAIT", 1, {&c->bow_wait_ticks}},
        {"ARMOR", 1, {&c->armor_val}},
        {"DEFENSEMOD", 1, {&c->defense_mod}},
        {"ATTACKMOD", 1, {&c->attack_mod}},
        {"POISONCHANCE", 1, {&c->poison_chance}},
        {"WALKSPEED", 1, {&c->walk_speed}},
        {"RUNSPEED", 1, {&c->run_speed}},
        {"COMBATWALKSPEED", 1, {&c->combat_walk_speed}}
    };
    for (size_t i = 0; i < sizeof props / sizeof props[0]; ++i) {
        if (eq_ci(kw, props[i].key))
            return catalog_ints(e, cols, props[i].fields, props[i].count);
    }
    if (eq_ci(kw, "HEALTH") && cols[0].count) {
        int32_t *f[1] = {&c->health};
        if (catalog_ints(e, cols, f, 1) != 0)
            return -1;
        c->has_health = 1;
        return 0;
    }
    if (eq_ci(kw, "FATIGUE") && cols[0].count) {
        int32_t *f[1] = {&c->fatigue};
        if (catalog_ints(e, cols, f, 1) != 0)
            return -1;
        c->has_fatigue = 1;
        return 0;
    }
    if (eq_ci(kw, "MANA") && cols[0].count) {
        int32_t *f[1] = {&c->mana};
        if (catalog_ints(e, cols, f, 1) != 0)
            return -1;
        c->has_mana = 1;
        return 0;
    }
    return 0;
}

static int catalog_attack(const struct catalog_expr *e, const struct col_span cols[24],
                          struct rvn_char_attack *a)
{
    const struct rvn_def *d = e->def;
    int32_t *fields[24] = {
        [2] = &a->button, [7] = &a->block_ticks, &a->impact_tick, &a->next_wait_ticks,
        &a->chain_expire_ticks, &a->select_min_dist, &a->select_max_dist,
        &a->hit_min_range, &a->hit_max_range, &a->hit_angle, &a->damage_mod,
        &a->stamina_cost, &a->attack_skill, [20] = &a->weapon_skill,
        &a->weight_pct, &a->swipe_start, &a->swipe_end
    };
    if (catalog_text(d, cols[0], a->anim_name, sizeof a->anim_name) != 0 ||
        catalog_text(d, cols[3], a->response_state, sizeof a->response_state) != 0 ||
        catalog_text(d, cols[4], a->block_state, sizeof a->block_state) != 0 ||
        catalog_text(d, cols[5], a->miss_state, sizeof a->miss_state) != 0 ||
        catalog_text(d, cols[6], a->chain_name, sizeof a->chain_name) != 0 ||
        (cols[1].count && catalog_value(e, cols[1], &a->flags) != 0) ||
        (cols[19].count && catalog_value(e, cols[19], &a->weapon_mask) != 0))
        return -1;
    return catalog_ints(e, cols, fields, sizeof fields / sizeof fields[0]);
}

static int catalog_magic_attack(const struct catalog_expr *e, const struct col_span cols[24],
                                struct rvn_char_attack *a)
{
    int32_t kind = 0;
    int32_t *fields[12] = {
        [2] = &a->button, &a->weight_pct, &a->select_min_dist, &a->select_max_dist,
        [10] = &kind, &a->mastat_val
    };
    if (catalog_text(e->def, cols[0], a->anim_name, sizeof a->anim_name) != 0 ||
        catalog_text(e->def, cols[6], a->spell_name, sizeof a->spell_name) != 0 ||
        (cols[1].count && catalog_value(e, cols[1], &a->flags) != 0) ||
        catalog_ints(e, cols, fields, sizeof fields / sizeof fields[0]) != 0 ||
        kind < 0 || kind > UINT8_MAX)
        return -1;
    a->flags |= RVN_CA_MAGICATTACK;
    a->mastat_kind = (uint8_t)kind;
    return 0;
}

static int catalog_impact(const struct catalog_expr *e, const struct col_span cols[24],
                          struct rvn_char_impact *imp)
{
    int32_t *fields[8] = {
        [3] = &imp->loop_ticks, &imp->min_damage, &imp->max_damage,
        &imp->snap_dist, &imp->snap_ticks
    };
    if (catalog_text(e->def, cols[0], imp->anim_name, sizeof imp->anim_name) != 0 ||
        catalog_text(e->def, cols[2], imp->loop_name, sizeof imp->loop_name) != 0 ||
        (cols[1].count && catalog_value(e, cols[1], &imp->flags) != 0))
        return -1;
    return catalog_ints(e, cols, fields, sizeof fields / sizeof fields[0]);
}

int rvn_char_catalog_load_buf(const uint8_t *buf, size_t len,
                              struct rvn_char_catalog *out)
{
    if (!buf || !out)
        return -1;

    struct rvn_def d;
    rvn_def_init(&d);
    struct rvn_char_catalog tmp = {0};
    struct catalog_expr e = {.def = &d};
    struct catalog_symbol *symbols = NULL;
    size_t symbol_cap = 0, char_cap = 0, attack_cap = 0, impact_cap = 0;
    int result = -1;
    if (rvn_def_parse(buf, len, RVN_DEF_F_EOL_QUOTES | RVN_DEF_F_LINE_CONT, &d) != RVN_DEF_OK)
        goto done;

    for (uint32_t n = 1; n < d.node_count; ++n) {
        const struct rvn_def_node *nd = &d.nodes[n];
        uint32_t first = nd->first_tok;
        if (nd->tok_count < 3 || d.tokens[first].kind != RVN_DEF_TOK_DIRECTIVE)
            continue;
        uint32_t val;
        if (catalog_value(&e, (struct col_span){first + 2, nd->tok_count - 2}, &val) != 0)
            goto done;
        void *grown = catalog_grow(symbols, &symbol_cap, e.symbol_count, sizeof *symbols);
        if (!grown)
            goto done;
        symbols = grown;
        symbols[e.symbol_count++] = (struct catalog_symbol){rvn_def_tok_text(&d, first + 1), val};
        e.symbols = symbols;
    }

    for (uint32_t n = d.nodes[0].first_child; n != UINT32_MAX; n = d.nodes[n].next_sibling) {
        const struct rvn_def_node *nd = &d.nodes[n];
        if (nd->kind != RVN_DEF_NODE_BLOCK || nd->tok_count < 2 ||
            !eq_ci(rvn_def_tok_text(&d, nd->first_tok), "CHARACTER"))
            continue;

        void *grown = catalog_grow(tmp.chars, &char_cap, tmp.char_count, sizeof *tmp.chars);
        if (!grown)
            goto done;
        tmp.chars = grown;
        struct rvn_char_def *c = &tmp.chars[tmp.char_count++];
        *c = (struct rvn_char_def){
            .weapon_damage = 10, .combat_range = 128, .combat_range_exit = 192,
            .max_attack_range = 96, .run_fatigue_rate = 10, .run_fatigue_max = 100,
            .first_attack = tmp.attack_count,
            .sight_min = 50, .sight_max = 100, .sight_range = 640, .sight_angle = 64,
            .hear_min = 50, .hear_max = 100, .hear_range = 640, .bow_wait_ticks = 24
        };
        copy_text(c->name, sizeof c->name, rvn_def_tok_text(&d, nd->first_tok + 1));

        for (uint32_t p = nd->first_child; p != UINT32_MAX; p = d.nodes[p].next_sibling) {
            const struct rvn_def_node *prop = &d.nodes[p];
            uint32_t first = prop->first_tok;
            if (prop->kind != RVN_DEF_NODE_STMT || !prop->tok_count ||
                d.tokens[first].kind != RVN_DEF_TOK_IDENT)
                continue;
            const char *kw = rvn_def_tok_text(&d, first);
            struct col_span args = {first + 1, prop->tok_count - 1};
            struct col_span cols[24] = {0};
            catalog_cols(&d, args, cols, sizeof cols / sizeof cols[0]);

            int fatigue = eq_ci(kw, "FATIGUEATTACK");
            int magic = eq_ci(kw, "MAGICATTACK");
            if (fatigue || magic || eq_ci(kw, "ATTACK")) {
                grown = catalog_grow(tmp.attacks, &attack_cap, tmp.attack_count, sizeof *tmp.attacks);
                if (!grown)
                    goto done;
                tmp.attacks = grown;
                struct rvn_char_attack *a = &tmp.attacks[tmp.attack_count++];
                *a = (struct rvn_char_attack){
                    .weapon_mask = RVN_WM_HAND, .is_fatigue_attack = (uint8_t)fatigue,
                    .first_impact = tmp.impact_count
                };
                if ((magic ? catalog_magic_attack(&e, cols, a) : catalog_attack(&e, cols, a)) != 0)
                    goto done;
                ++c->attack_count;
            } else if (eq_ci(kw, "IMPACT")) {
                if (!c->attack_count)
                    goto done;
                grown = catalog_grow(tmp.impacts, &impact_cap, tmp.impact_count, sizeof *tmp.impacts);
                if (!grown)
                    goto done;
                tmp.impacts = grown;
                struct rvn_char_impact *imp = &tmp.impacts[tmp.impact_count++];
                *imp = (struct rvn_char_impact){0};
                if (catalog_impact(&e, cols, imp) != 0)
                    goto done;
                ++tmp.attacks[tmp.attack_count - 1].impact_count;
            } else if (catalog_property(&e, c, kw, args, cols) != 0) {
                goto done;
            }
        }
    }

    rvn_char_catalog_free(out);
    *out = tmp;
    result = 0;

done:
    if (result != 0)
        rvn_char_catalog_free(&tmp);
    free(symbols);
    rvn_def_free(&d);
    return result;
}
