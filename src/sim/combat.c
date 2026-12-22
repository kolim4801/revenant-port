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
            .tohit_block = 25, .tohit_face = 25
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

static int list_sep(char c)
{
    return c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static const char *list_next(const char **cursor, size_t *len)
{
    const char *p = *cursor;
    while (list_sep(*p))
        ++p;
    const char *start = p;
    while (*p && !list_sep(*p))
        ++p;
    *cursor = p;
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
        if (list_has(b->groups, enemy, len))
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
    memset(c, 0, sizeof *c);
    copy_text(c->name, sizeof c->name, char_name ? char_name : "Actor");
    c->char_idx = rvn_char_catalog_index(chars, char_name);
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
        if (def && def->has_health && def->health > 0) {
            c->max_hp = clamp_i32((int64_t)def->health * c->level, 1, INT32_MAX);
            if (def->has_fatigue && def->fatigue > 0)
                c->max_stamina = clamp_i32((int64_t)def->fatigue * c->level, 1, INT32_MAX);
            c->max_mana = (def->has_mana && def->mana >= 0) ? def->mana : 0;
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

int rvn_combat_start_attack(struct rvn_combatant *att,
                            const struct rvn_char_catalog *chars, uint8_t button,
                            int32_t dist_to_target)
{
    if (!att)
        return -1;
    if (att->state == RVN_COMBAT_IDLE)
        att->combo_step = 1;
    else if (att->state == RVN_COMBAT_RECOVERY && att->combo_step > 0 &&
             att->combo_step < 3)
        ++att->combo_step;
    else
        return -1;

    int32_t want_btn = button == 2 || button == 3 ? button : att->combo_step;
    const struct rvn_char_def *def = char_at(chars, att->char_idx);
    uint32_t best = UINT32_MAX;
    int best_score = -1;
    if (def && chars->attacks && def->first_attack < chars->attack_count) {
        uint32_t available = chars->attack_count - def->first_attack;
        for (uint32_t i = 0; i < def->attack_count && i < available; ++i) {
            uint32_t idx = def->first_attack + i;
            const struct rvn_char_attack *atk = &chars->attacks[idx];
            if (!(atk->weapon_mask & att->weapon_mask))
                continue;
            int score = 4 * (atk->is_fatigue_attack == (att->stamina < 12)) +
                        2 * (atk->button == want_btn || atk->button == 0) +
                        (dist_to_target >= atk->select_min_dist &&
                         dist_to_target <= atk->select_max_dist);
            if (score > best_score) {
                best_score = score;
                best = idx;
            }
        }
    }
    const struct rvn_char_attack *atk = attack_at(chars, best);
    uint32_t total = 8;
    int32_t cost = 10;
    if (atk) {
        uint32_t impact = atk->impact_tick > 0 ? (uint32_t)atk->impact_tick : 2u;
        total = atk->next_wait_ticks > 0 && (uint32_t)atk->next_wait_ticks > impact
            ? (uint32_t)atk->next_wait_ticks : impact + 3u;
        cost = atk->stamina_cost > 0 ? atk->stamina_cost : 0;
    }
    att->active_attack = best;
    att->stamina = att->stamina > cost ? att->stamina - cost : 0;
    att->state = RVN_COMBAT_WINDUP;
    att->state_tick = 0;
    att->state_duration = total;
    att->hit_resolved = 0;
    att->stamina_wait_tick = 0;
    att->anim_frame = 0;
    ++att->attacks_started;
    copy_text(att->anim_state, sizeof att->anim_state,
              atk && atk->anim_name[0] ? atk->anim_name : "attack");
    return 0;
}

int rvn_combat_start_block(struct rvn_combatant *c,
                           const struct rvn_char_catalog *chars, struct rvn_rng *rng)
{
    if (!c || c->state != RVN_COMBAT_IDLE)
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
        if (j == index || other->hp <= 0 || other->state == RVN_COMBAT_DEAD)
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
            !in_strike_arc(fx, fy, dx, dy, dist, atk ? atk->hit_angle : 128))
            continue;
        const struct rvn_char_def *other_def = char_at(chars, other->char_idx);
        if (def && other_def ? !rvn_char_is_hostile(def, other_def, allow_pvp)
                             : other->is_player == att->is_player && !allow_pvp)
            continue;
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
                   target->armor_prot;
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

static void melee_hit(struct rvn_combatant *att, struct rvn_combatant *target,
                      const struct rvn_combat_rules *r, const struct rvn_char_catalog *chars,
                      const struct rvn_char_def *att_def, const struct rvn_char_attack *atk,
                      struct rvn_rng *rng)
{
    const struct rvn_char_def *def = char_at(chars, target->char_idx);
    int32_t fx, fy;
    rvn_nav_facing_unit(target->facing, &fx, &fy);
    int facing = fx * ((int64_t)att->x - target->x) +
                 fy * ((int64_t)att->y - target->y) >= 0;
    int blocking = target->state == RVN_COMBAT_BLOCK;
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
    if (blocking)
        mods -= r->tohit_block;
    if (!facing)
        mods += r->tohit_face;
    int32_t tohit = clamp_i32(add_sat(add_sat(off_level, -def_level), mods), 5, 95);
    uint32_t roll = rng ? rvn_rng_below(rng, 100) : 0;
    if (roll >= (uint32_t)tohit) {
        if (blocking)
            ++target->hits_blocked;
        return;
    }
    int64_t damage = melee_damage(att, target, att_def, def, atk);
    ++att->hits_landed;
    target->hp = target->hp > damage ? target->hp - (int32_t)damage : 0;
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
    const struct rvn_char_impact *imp = find_impact(chars, atk, damage);
    set_state(target, RVN_COMBAT_IMPACT, imp && imp->loop_ticks > 0 ? (uint32_t)imp->loop_ticks : 6u,
              imp && imp->anim_name[0] ? imp->anim_name : "impact");
}

void rvn_combat_step(struct rvn_combatant *actors, uint32_t count,
                     const struct rvn_combat_rules *rules,
                     const struct rvn_char_catalog *chars, struct rvn_rng *rng,
                     int allow_pvp)
{
    if (!actors)
        return;
    struct rvn_combat_rules defaults;
    if (!rules) {
        rvn_combat_rules_defaults(&defaults);
        rules = &defaults;
    }
    for (uint32_t i = 0; i < count; ++i) {
        struct rvn_combatant *c = &actors[i];
        if (c->hp <= 0 && c->state != RVN_COMBAT_DEAD) {
            c->hp = 0;
            set_state(c, RVN_COMBAT_DEAD, c->state_duration, "death");
        }
        if (c->state == RVN_COMBAT_DEAD)
            continue;
        if (c->poison_ticks > 0) {
            --c->poison_ticks;
            if ((c->poison_ticks % 6) == 0) {
                --c->hp;
                if (c->hp <= 0) {
                    c->hp = 0;
                    set_state(c, RVN_COMBAT_DEAD, c->state_duration, "death");
                    continue;
                }
            }
        }
        if (c->state == RVN_COMBAT_IDLE) {
            idle_step(c, rules);
            continue;
        }
        ++c->state_tick;
        c->anim_frame = c->state_tick / 2u;
        if (c->state == RVN_COMBAT_WINDUP) {
            const struct rvn_char_attack *atk = attack_at(chars, c->active_attack);
            uint32_t tick = atk && atk->impact_tick > 0 ? (uint32_t)atk->impact_tick : 3u;
            if (!c->hit_resolved && c->state_tick >= tick) {
                c->hit_resolved = 1;
                const struct rvn_char_def *def = char_at(chars, c->char_idx);
                uint32_t target = melee_target(actors, count, i, chars, def, atk, allow_pvp);
                if (target != UINT32_MAX)
                    melee_hit(c, &actors[target], rules, chars, def, atk, rng);
                c->state_duration = c->state_duration > c->state_tick
                    ? c->state_duration - c->state_tick : 1u;
                c->state = RVN_COMBAT_RECOVERY;
                c->state_tick = 0;
            }
        } else if ((c->state == RVN_COMBAT_RECOVERY || c->state == RVN_COMBAT_BLOCK ||
                    c->state == RVN_COMBAT_IMPACT) && c->state_tick >= c->state_duration) {
            set_state(c, RVN_COMBAT_IDLE, 0, "stand");
            c->active_attack = UINT32_MAX;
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
    }
    for (uint32_t i = 0; i < cat->attack_count; ++i) {
        const struct rvn_char_attack *entry = &cat->attacks[i];
        HASH_TEXT(anim_name); HASH_TEXT(response_state); HASH_TEXT(block_state);
        HASH_TEXT(miss_state); HASH_TEXT(death_state);
        HASH_U32(flags); HASH_U32(weapon_mask); HASH_U32(button);
        HASH_U32(block_ticks); HASH_U32(impact_tick);
        HASH_U32(next_wait_ticks); HASH_U32(chain_expire_ticks);
        HASH_U32(select_min_dist); HASH_U32(select_max_dist);
        HASH_U32(hit_min_range); HASH_U32(hit_max_range); HASH_U32(hit_angle);
        HASH_U32(damage_mod); HASH_U32(stamina_cost); HASH_U32(attack_skill);
        HASH_U32(weapon_skill); HASH_U32(weight_pct);
        HASH_U32(swipe_start); HASH_U32(swipe_end); HASH_U32(is_fatigue_attack);
        HASH_U32(first_impact); HASH_U32(impact_count);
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
        HASH_U32(regen_tick); HASH_U32(stamina_wait_tick); HASH_U32(attacks_started);
        HASH_U32(hits_landed); HASH_U32(hits_blocked);
        rvn_hash_bytes(hs, c->anim_state, strlen(c->anim_state) + 1);
        HASH_U32(anim_frame);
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
        for (size_t i = e->symbol_count; i > 0; --i) {
            if (eq_ci(text, e->symbols[i - 1].name)) {
                *out = e->symbols[i - 1].val;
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
        {"COMBATRANGE", 1, {&c->combat_range}},
        {"MAXATTACKRANGE", 1, {&c->max_attack_range}},
        {"RUNFATIGUE", 2, {&c->run_fatigue_rate, &c->run_fatigue_max}}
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
        catalog_text(d, cols[6], a->death_state, sizeof a->death_state) != 0 ||
        (cols[1].count && catalog_value(e, cols[1], &a->flags) != 0) ||
        (cols[19].count && catalog_value(e, cols[19], &a->weapon_mask) != 0))
        return -1;
    return catalog_ints(e, cols, fields, sizeof fields / sizeof fields[0]);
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
            .weapon_damage = 10, .combat_range = 128, .max_attack_range = 96,
            .run_fatigue_rate = 10, .run_fatigue_max = 100, .first_attack = tmp.attack_count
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
            if (fatigue || eq_ci(kw, "ATTACK")) {
                grown = catalog_grow(tmp.attacks, &attack_cap, tmp.attack_count, sizeof *tmp.attacks);
                if (!grown)
                    goto done;
                tmp.attacks = grown;
                struct rvn_char_attack *a = &tmp.attacks[tmp.attack_count++];
                *a = (struct rvn_char_attack){
                    .weapon_mask = RVN_WM_HAND, .is_fatigue_attack = (uint8_t)fatigue,
                    .first_impact = tmp.impact_count
                };
                if (catalog_attack(&e, cols, a) != 0)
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
