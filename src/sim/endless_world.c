/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/endless.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sim/coop.h"
#include "sim/walkmap.h"

#define E(name) RVN_ENDLESS_ERR_##name

void rvn_endless_tier_scaling(enum rvn_endless_tier tier,
                             struct rvn_endless_tier_scaling *out)
{
    static const struct rvn_endless_tier_scaling table[] = {
        {100, 100, 100, 0, 30},
        {160, 140, 125, 25, 60},
        {250, 200, 150, 50, 99}
    };
    if (out) *out = table[(unsigned)tier <= RVN_ENDLESS_TIER_HELL ? tier : 0];
}

static int active_character(const struct rvn_endless_session *s, uint64_t id)
{
    for (size_t i = 0; i < RVN_ENDLESS_MAX_SEATS; ++i)
        if ((s->active_seat_mask & (1u << i)) && s->seat_char_ids[i] == id)
            return 1;
    return 0;
}

enum rvn_endless_err rvn_endless_admit_seat(const struct rvn_endless_session *s,
                                          const struct rvn_endless_char *ch)
{
    if (!s || !ch || s->ascension_tier > RVN_ENDLESS_TIER_HELL ||
        s->is_hardcore > 1 || s->is_ranked > 1) return E(ARG);
    if (ch->is_hardcore != s->is_hardcore) return E(MODE_MISMATCH);
    if (ch->hc_dead) return E(HC_DEAD);
    if (s->is_ranked) {
        if (s->active_seat_mask && !active_character(s, ch->char_id))
            return E(RANKED_FORBIDDEN);
    } else if (ch->unlocked_tier < s->ascension_tier) {
        return E(TIER_LOCKED);
    }
    return RVN_ENDLESS_OK;
}

enum rvn_endless_err rvn_endless_admit_party(const struct rvn_endless_session *s,
    const struct rvn_endless_char *chars, size_t count)
{
    if (!s || !chars || !count) return E(ARG);
    if (count > RVN_ENDLESS_MAX_SEATS) return E(LIMIT);
    for (size_t i = 0; i < count; ++i) {
        enum rvn_endless_err err = rvn_endless_admit_seat(s, &chars[i]);
        if (err) return err;
        for (size_t j = 0; j < i; ++j)
            if (chars[i].char_id == chars[j].char_id) return E(ARG);
    }
    return RVN_ENDLESS_OK;
}

static int published(enum rvn_endless_err err)
{
    return err == RVN_ENDLESS_OK || err == E(COMMITTED_RECOVERY);
}

static enum rvn_endless_err commit_claim(const char *root,
    struct rvn_endless_session *next, struct rvn_endless_char *chars, size_t count)
{
    if (root && !next->is_ranked)
        return rvn_endless_session_commit_claim(root, next, chars, count);
    if (next->world_claim_seq == UINT64_MAX) return E(LIMIT);
    for (size_t i = 0; i < count; ++i)
        if (chars[i].char_claim_seq == UINT64_MAX) return E(LIMIT);
    ++next->world_claim_seq;
    for (size_t i = 0; i < count; ++i) ++chars[i].char_claim_seq;
    return RVN_ENDLESS_OK;
}

static enum rvn_endless_err select_living(const struct rvn_endless_session *s,
    const struct rvn_endless_char *chars, size_t count, size_t *indices, size_t *used)
{
    *used = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!active_character(s, chars[i].char_id) || chars[i].hc_dead) continue;
        enum rvn_endless_err err = rvn_endless_admit_seat(s, &chars[i]);
        if (err) return err;
        for (size_t j = 0; j < *used; ++j)
            if (chars[i].char_id == chars[indices[j]].char_id) return E(ARG);
        indices[(*used)++] = i;
    }
    return RVN_ENDLESS_OK;
}

enum rvn_endless_err rvn_endless_unlock_next_tier(const char *save_root,
    struct rvn_endless_session *s, struct rvn_endless_char *active_chars, size_t count)
{
    if (!save_root || !*save_root || !s || (!active_chars && count) ||
        s->ascension_tier > RVN_ENDLESS_TIER_HELL || s->is_ranked > 1)
        return E(ARG);
    if (s->is_ranked) return E(RANKED_FORBIDDEN);
    if (count > RVN_ENDLESS_MAX_SEATS) return E(LIMIT);
    if (s->ascension_tier == RVN_ENDLESS_TIER_HELL) return RVN_ENDLESS_OK;

    size_t indices[RVN_ENDLESS_MAX_SEATS], used;
    enum rvn_endless_err err = select_living(s, active_chars, count, indices, &used);
    if (err) return err;
    uint8_t tier = (uint8_t)(s->ascension_tier + 1u);
    size_t changed = 0;
    for (size_t i = 0; i < used; ++i) {
        const struct rvn_endless_char *ch = &active_chars[indices[i]];
        if (ch->unlocked_tier >= tier) continue;
        if (ch->respec_tokens == UINT32_MAX) return E(LIMIT);
        indices[changed++] = indices[i];
    }
    if (!changed) return RVN_ENDLESS_OK;

    struct rvn_endless_char *next = malloc(changed * sizeof *next);
    if (!next) return E(OOM);
    for (size_t i = 0; i < changed; ++i) {
        next[i] = active_chars[indices[i]];
        next[i].unlocked_tier = tier;
        ++next[i].respec_tokens;
    }
    /* s->ascension_tier stays pinned to this session's difficulty while characters unlock tier. */
    err = rvn_endless_session_commit_claim(save_root, s, next, changed);
    if (published(err))
        for (size_t i = 0; i < changed; ++i) active_chars[indices[i]] = next[i];
    free(next);
    return err;
}

enum rvn_endless_err rvn_endless_reroll_world_seed(const char *save_root_opt,
    const struct rvn_endless_session *cur, uint64_t new_session_id,
    struct rvn_endless_session *out_new)
{
    if (!cur || !out_new || new_session_id == cur->session_id || cur->is_ranked > 1)
        return E(ARG);
    if (cur->is_ranked) return E(RANKED_FORBIDDEN);
    if (cur->seed_rerolls == UINT32_MAX) return E(LIMIT);

    struct rvn_endless_session *next = malloc(sizeof *next);
    if (!next) return E(OOM);
    *next = *cur;
    struct rvn_rng rng;
    rvn_rng_seed(&rng, cur->world_seed);
    next->world_seed = rvn_rng_next(&rng);
    ++next->seed_rerolls;
    next->session_id = new_session_id;
    next->world_claim_seq = next->sim_tick = 0;
    next->current_floor = next->active_floor_depth = next->waystone_mods = 0;
    next->surge_area_idx = 0;
    next->surge_bonus_lvl = 0;
    next->uber_portal_open = next->uber_bosses_cleared = 0;
    enum rvn_endless_err err = save_root_opt
        ? rvn_endless_session_create(save_root_opt, next) : RVN_ENDLESS_OK;
    if (published(err)) *out_new = *next;
    free(next);
    return err;
}

const char *rvn_endless_surge_area_name(uint32_t area_idx)
{
    static const char *const names[RVN_ENDLESS_SURGE_AREA_COUNT] = {
        "forest", "ruins", "cave", "dungeon", "labyrinth", "keep", "tower",
        "arakna", "Deathmatch1", "Deathmatch2", "Deathmatch3", "Deathmatch4",
        "Deathmatch5", "Deathmatch6"
    };
    return area_idx < RVN_ENDLESS_SURGE_AREA_COUNT ? names[area_idx] : NULL;
}

enum rvn_endless_err rvn_endless_compute_surge(struct rvn_endless_session *s,
    uint32_t period_ticks, const struct rvn_endless_char *chars, size_t count,
    const char **out_area_name)
{
    if (!s || !period_ticks || !chars || !count) return E(ARG);
    if (count > RVN_ENDLESS_MAX_SEATS) return E(LIMIT);
    uint32_t highest = 0;
    int living = 0;
    for (size_t i = 0; i < count; ++i) {
        if (chars[i].hc_dead ||
            (s->active_seat_mask && !active_character(s, chars[i].char_id))) continue;
        if (highest < chars[i].level) highest = chars[i].level;
        living = 1;
    }
    if (!living) return E(HC_DEAD);

    uint64_t period = s->sim_tick / period_ticks;
    struct rvn_rng rng;
    rvn_rng_seed(&rng, s->world_seed);
    uint32_t start = rvn_rng_below(&rng, RVN_ENDLESS_SURGE_AREA_COUNT);
    rvn_rng_seed(&rng, rvn_rng_next(&rng) ^ period);
    uint32_t bonus = 2u + rvn_rng_below(&rng, 4);
    if (highest > (uint32_t)INT32_MAX - bonus) return E(LIMIT);
    s->surge_area_idx = (start + period % RVN_ENDLESS_SURGE_AREA_COUNT)
        % RVN_ENDLESS_SURGE_AREA_COUNT;
    s->surge_bonus_lvl = (int32_t)(highest + bonus);
    if (out_area_name) *out_area_name = rvn_endless_surge_area_name(s->surge_area_idx);
    return RVN_ENDLESS_OK;
}

uint32_t rvn_endless_roll_elite_pack(uint64_t world_seed, uint64_t encounter_id,
                                    int is_unique)
{
    struct rvn_rng rng;
    rvn_rng_seed(&rng, encounter_id);
    rvn_rng_seed(&rng, world_seed ^ rvn_rng_next(&rng));
    uint32_t pool = 0x7fu, mods = 0;
    uint32_t count = (is_unique ? 2u : 1u) + rvn_rng_below(&rng, 2);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t rank = rvn_rng_below(&rng, 7u - i);
        for (uint32_t bit = 1; bit <= RVN_ENDLESS_ELITE_TELEPORTING; bit <<= 1) {
            if (!(pool & bit)) continue;
            if (rank != 0) {
                --rank;
                continue;
            }
            pool &= ~bit;
            mods |= bit;
            break;
        }
    }
    return mods;
}

int rvn_endless_resolve_teleport(const struct rvn_walkmap *wm,
    const struct rvn_coop_world *cw, int32_t cur_z, int32_t cand_x, int32_t cand_y,
    int32_t *out_x, int32_t *out_y)
{
    struct rvn_walker landing;
    if (!out_x || !out_y ||
        rvn_walker_spawn_z(&landing, wm, cand_x, cand_y, cur_z,
                           RVN_WALK_DEFAULT_STEP_UP, RVN_WALK_DEFAULT_STEP_DOWN))
        return 0;
    if (cw && cw->on &&
        !rvn_coop_world_in_view(cw, cw->cam_x, cw->cam_y, cand_x, cand_y, landing.z))
        return 0;
    *out_x = cand_x;
    *out_y = cand_y;
    return 1;
}

enum rvn_endless_err rvn_endless_make_relic_key(uint8_t key_idx,
                                               struct rvn_endless_item *out)
{
    if (!out || key_idx >= RVN_ENDLESS_UBER_ARENAS) return E(ARG);
    *out = (struct rvn_endless_item){
        .base_type_id = RVN_ENDLESS_KEY_BASE_ID + key_idx,
        .base_class = RVN_EBASE_KEY, .rarity = RVN_RARITY_NORMAL, .ilvl = 1
    };
    snprintf(out->name, sizeof out->name, "Relic Key %u", (unsigned)key_idx + 1u);
    return RVN_ENDLESS_OK;
}

enum rvn_endless_err rvn_endless_make_soulstone_charm(struct rvn_endless_item *out)
{
    if (!out) return E(ARG);
    *out = (struct rvn_endless_item){
        .base_type_id = RVN_ENDLESS_SOULSTONE_BASE_ID,
        .base_class = RVN_EBASE_CHARM, .rarity = RVN_RARITY_UNIQUE, .ilvl = 99,
        .flags = RVN_ENDLESS_ITEM_SOULSTONE_AURA, .unique_id = 1, .affix_count = 2,
        .affixes = {
            {.kind = RVN_AFFIX_ALL_SKILLS, .value = 1},
            {.kind = RVN_AFFIX_ALL_RESIST, .value = 10}
        },
        .name = "Soulstone Charm"
    };
    return RVN_ENDLESS_OK;
}

#define UBER_W RVN_ENDLESS_UBER_GRID_W
#define UBER_H RVN_ENDLESS_UBER_GRID_H
#define UBER_CELLS (UBER_W * UBER_H)

static void carve_uber_rect(struct rvn_endless_uber_circuit *circuit,
                            size_t x, size_t y, size_t w, size_t h)
{
    for (size_t row = y; row < y + h; ++row)
        memset(&circuit->cells[row][x], 1, w);
}

void rvn_endless_uber_default_circuit(struct rvn_endless_uber_circuit *out,
                                      uint64_t seed)
{
    (void)seed;
    if (!out) return;
    memset(out, 0, sizeof *out);
    carve_uber_rect(out, 4, 5, 12, 12);
    carve_uber_rect(out, 30, 5, 12, 12);
    carve_uber_rect(out, 30, 31, 12, 12);
    carve_uber_rect(out, 16, 9, 14, 4);
    carve_uber_rect(out, 34, 17, 4, 14);

    out->entrance = (struct rvn_endless_uber_pt){6, 10};
    out->triggers[0] = (struct rvn_endless_uber_pt){8, 10};
    out->boss_arenas[0] = (struct rvn_endless_uber_pt){10, 10};
    out->boss_spawns[0] = (struct rvn_endless_uber_pt){12, 10};
    out->transitions[0] = (struct rvn_endless_uber_pt){23, 10};
    out->triggers[1] = (struct rvn_endless_uber_pt){31, 10};
    out->boss_arenas[1] = (struct rvn_endless_uber_pt){35, 10};
    out->boss_spawns[1] = (struct rvn_endless_uber_pt){35, 13};
    out->transitions[1] = (struct rvn_endless_uber_pt){35, 24};
    out->triggers[2] = (struct rvn_endless_uber_pt){35, 32};
    out->boss_arenas[2] = (struct rvn_endless_uber_pt){35, 36};
    out->boss_spawns[2] = (struct rvn_endless_uber_pt){35, 38};
    out->reward_tile = (struct rvn_endless_uber_pt){37, 39};
    out->return_portal = (struct rvn_endless_uber_pt){39, 40};
    out->viewport_w = 640;
    out->viewport_h = 480;
}

static const int32_t uber_dirs[][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};

static int uber_walkable(const struct rvn_endless_uber_circuit *circuit,
                         int32_t gx, int32_t gy)
{
    return (uint32_t)gx < UBER_W && (uint32_t)gy < UBER_H &&
           circuit->cells[gy][gx] == 1;
}

static int32_t uber_tile_center(int32_t grid_coord)
{
    return grid_coord * RVN_WALK_CELL_SIZE + RVN_WALK_CELL_SIZE / 2;
}

static int tile_has_leash_clearance(const struct rvn_endless_uber_circuit *circuit,
                                   const struct rvn_coop_world *cw,
                                   int32_t gx, int32_t gy)
{
    if (!uber_walkable(circuit, gx, gy)) return 0;
    const int32_t cam_x = uber_tile_center(gx);
    const int32_t cam_y = uber_tile_center(gy);
    uint8_t queue[9] = {4};
    uint8_t seen[9] = {[4] = 1};
    size_t tail = 1;

    for (size_t head = 0; head < tail; ++head) {
        for (size_t d = 0; d < sizeof uber_dirs / sizeof uber_dirs[0]; ++d) {
            int32_t x = queue[head] % 3 + uber_dirs[d][0];
            int32_t y = queue[head] / 3 + uber_dirs[d][1];
            if ((uint32_t)x >= 3 || (uint32_t)y >= 3) continue;
            int32_t pos = y * 3 + x;
            int32_t tx = gx + x - 1, ty = gy + y - 1;
            if (seen[pos] || !uber_walkable(circuit, tx, ty) ||
                !rvn_coop_world_in_view(cw, cam_x, cam_y,
                                        uber_tile_center(tx), uber_tile_center(ty), 0))
                continue;
            seen[pos] = 1;
            queue[tail++] = (uint8_t)pos;
            if (tail == RVN_ENDLESS_MAX_SEATS) return 1;
        }
    }
    return 0;
}

struct uber_validation {
    struct rvn_walkmap walkmap;
    struct rvn_coop_world coop;
    uint8_t clearance[UBER_CELLS];
    uint16_t distance[UBER_CELLS];
    uint16_t queue[UBER_CELLS];
};

static uint32_t uber_tile_index(struct rvn_endless_uber_pt pt)
{
    return (uint32_t)pt.gy * UBER_W + (uint32_t)pt.gx;
}

static int uber_route_segment(struct uber_validation *v, uint32_t start,
                              uint32_t goal, uint32_t *steps)
{
    if (!v->clearance[start] || !v->clearance[goal]) return 0;
    memset(v->distance, 0, sizeof v->distance);
    v->queue[0] = (uint16_t)start;
    v->distance[start] = 1;
    size_t tail = 1;
    for (size_t head = 0; head < tail; ++head) {
        uint32_t pos = v->queue[head];
        if (pos == goal) {
            *steps += v->distance[pos] - 1u;
            return 1;
        }
        for (size_t d = 0; d < sizeof uber_dirs / sizeof uber_dirs[0]; ++d) {
            int32_t x = (int32_t)(pos % UBER_W) + uber_dirs[d][0];
            int32_t y = (int32_t)(pos / UBER_W) + uber_dirs[d][1];
            if ((uint32_t)x >= UBER_W || (uint32_t)y >= UBER_H) continue;
            uint32_t next = (uint32_t)y * UBER_W + (uint32_t)x;
            if (!v->clearance[next] || v->distance[next]) continue;
            v->distance[next] = v->distance[pos] + 1u;
            v->queue[tail++] = (uint16_t)next;
        }
    }
    return 0;
}

enum rvn_endless_err rvn_endless_uber_validate_circuit(
    const struct rvn_endless_uber_circuit *circuit, uint32_t *out_route_len,
    char *diag, size_t diag_cap)
{
    if (!circuit) {
        if (diag && diag_cap) snprintf(diag, diag_cap, "Missing Uber circuit");
        return E(ARG);
    }

    const char *failure = "Uber viewport must be at least 320 by 240";
    struct uber_validation *v = NULL;
    uint32_t steps = 0;
    if (circuit->viewport_w < 320 || circuit->viewport_h < 240) goto done;

    const struct rvn_endless_uber_pt route[] = {
        circuit->entrance,
        circuit->triggers[0], circuit->boss_arenas[0], circuit->boss_spawns[0],
        circuit->transitions[0],
        circuit->triggers[1], circuit->boss_arenas[1], circuit->boss_spawns[1],
        circuit->transitions[1],
        circuit->triggers[2], circuit->boss_arenas[2], circuit->boss_spawns[2],
        circuit->reward_tile, circuit->return_portal
    };
    const size_t route_count = sizeof route / sizeof route[0];
    failure = "Uber waypoint is out of bounds or blocked";
    for (size_t i = 0; i < route_count; ++i)
        if (!uber_walkable(circuit, route[i].gx, route[i].gy)) goto done;

    failure = "Could not allocate Uber route validation state";
    v = malloc(sizeof *v);
    if (!v) goto done;
    rvn_walkmap_init(&v->walkmap);

    for (size_t y = 0; y < UBER_H; ++y)
        for (size_t x = 0; x < UBER_W; ++x)
            v->clearance[y * UBER_W + x] = circuit->cells[y][x] == 1;
    failure = "Could not stamp the Uber walkmap";
    if (rvn_walkmap_stamp_grid(&v->walkmap, 0, 0, -1, 0, 0, 0,
                               v->clearance, UBER_W, UBER_H) != RVN_WALK_OK)
        goto done;

    failure = "Uber entrance cannot spawn four seats inside the shared viewport";
    const int32_t spawn_x = uber_tile_center(circuit->entrance.gx);
    const int32_t spawn_y = uber_tile_center(circuit->entrance.gy);
    if (rvn_coop_world_begin(&v->coop, &v->walkmap, 0, spawn_x, spawn_y, 0,
                             (1u << RVN_ENDLESS_MAX_SEATS) - 1u,
                             circuit->viewport_w, circuit->viewport_h, 16, 24))
        goto done;
    for (size_t i = 0; i < RVN_ENDLESS_MAX_SEATS; ++i) {
        const struct rvn_walker *walker = &v->coop.seats[i].nav.walker;
        if (!rvn_coop_world_in_view(&v->coop, v->coop.cam_x, v->coop.cam_y,
                                    walker->x, walker->y, walker->z))
            goto done;
    }

    for (int32_t y = 0; y < (int32_t)UBER_H; ++y)
        for (int32_t x = 0; x < (int32_t)UBER_W; ++x)
            v->clearance[(uint32_t)y * UBER_W + (uint32_t)x] =
                tile_has_leash_clearance(circuit, &v->coop, x, y);

    failure = "Uber route has no connected path with four-seat leash clearance";
    for (size_t i = 1; i < route_count; ++i)
        if (!uber_route_segment(v, uber_tile_index(route[i - 1]),
                                uber_tile_index(route[i]), &steps))
            goto done;
    failure = NULL;

done:
    if (v) rvn_walkmap_free(&v->walkmap);
    free(v);
    if (diag && diag_cap) snprintf(diag, diag_cap, "%s", failure ? failure : "");
    if (failure) return E(UBER_INVALID);
    if (out_route_len) *out_route_len = steps;
    return RVN_ENDLESS_OK;
}

enum rvn_endless_err rvn_endless_uber_activate(const char *save_root_opt,
    struct rvn_endless_session *s, struct rvn_endless_char *activator,
    struct rvn_rng *rng, const struct rvn_endless_uber_circuit *circuit,
    char *diag, size_t diag_cap)
{
    (void)rng;
    if (!s || !activator || !circuit ||
        (!s->is_ranked && (!save_root_opt || !*save_root_opt)) ||
        activator->bag_count > RVN_ENDLESS_CHAR_BAG_CAP)
        return E(ARG);
    enum rvn_endless_err err = rvn_endless_admit_seat(s, activator);
    if (err) return err;
    if (!s->is_ranked && !active_character(s, activator->char_id)) return E(ARG);
    if (s->uber_portal_open) return E(RECIPE);

    /* Scan backward to collect removal indices in descending order. */
    size_t indices[RVN_ENDLESS_UBER_ARENAS], used = 0;
    unsigned keys = 0;
    for (size_t i = activator->bag_count; i > 0 && used < RVN_ENDLESS_UBER_ARENAS; --i) {
        uint32_t id = activator->bag[i - 1].base_type_id;
        if (id < RVN_ENDLESS_KEY_BASE_ID ||
            id >= RVN_ENDLESS_KEY_BASE_ID + RVN_ENDLESS_UBER_ARENAS)
            continue;
        unsigned bit = 1u << (id - RVN_ENDLESS_KEY_BASE_ID);
        if (keys & bit) continue;
        keys |= bit;
        indices[used++] = i - 1;
    }
    if (used != RVN_ENDLESS_UBER_ARENAS) return E(COST);
    err = rvn_endless_uber_validate_circuit(circuit, NULL, diag, diag_cap);
    if (err) return err;

    struct rvn_endless_session *next_s = malloc(sizeof *next_s);
    struct rvn_endless_char *next_ch = malloc(sizeof *next_ch);
    err = E(OOM);
    if (next_s && next_ch) {
        *next_s = *s;
        *next_ch = *activator;
        for (size_t i = 0; i < used; ++i) {
            size_t pos = indices[i];
            --next_ch->bag_count;
            if (pos < next_ch->bag_count)
                memmove(&next_ch->bag[pos], &next_ch->bag[pos + 1],
                        (next_ch->bag_count - pos) * sizeof next_ch->bag[0]);
            memset(&next_ch->bag[next_ch->bag_count], 0, sizeof next_ch->bag[0]);
        }
        next_s->uber_portal_open = 1;
        next_s->uber_bosses_cleared = 0;
        err = commit_claim(save_root_opt, next_s, next_ch, 1);
        if (published(err)) {
            *s = *next_s;
            *activator = *next_ch;
        }
    }
    free(next_ch);
    free(next_s);
    return err;
}

enum rvn_endless_err rvn_endless_uber_record_boss(const char *save_root_opt,
    struct rvn_endless_session *s, uint8_t boss_idx)
{
    if (!s || (!s->is_ranked && (!save_root_opt || !*save_root_opt)) ||
        s->ascension_tier > RVN_ENDLESS_TIER_HELL ||
        s->is_hardcore > 1 || s->is_ranked > 1)
        return E(ARG);
    if (s->uber_portal_open != 1 || boss_idx >= RVN_ENDLESS_UBER_ARENAS ||
        boss_idx != s->uber_bosses_cleared)
        return E(RECIPE);

    struct rvn_endless_session *next_s = malloc(sizeof *next_s);
    if (!next_s) return E(OOM);
    *next_s = *s;
    ++next_s->uber_bosses_cleared;
    enum rvn_endless_err err = commit_claim(save_root_opt, next_s, NULL, 0);
    if (published(err)) *s = *next_s;
    free(next_s);
    return err;
}

enum rvn_endless_err rvn_endless_uber_claim_reward(const char *save_root_opt,
    struct rvn_endless_session *s, struct rvn_endless_char *chars, size_t count)
{
    if (!s || !chars || !count || count > RVN_ENDLESS_MAX_SEATS ||
        (!s->is_ranked && (!save_root_opt || !*save_root_opt)))
        return E(ARG);
    if (s->uber_portal_open != 1 || s->uber_bosses_cleared != RVN_ENDLESS_UBER_ARENAS)
        return E(RECIPE);

    size_t indices[RVN_ENDLESS_MAX_SEATS], used;
    enum rvn_endless_err err = select_living(s, chars, count, indices, &used);
    if (err) return err;
    if (!used) return E(HC_DEAD);
    for (size_t i = 0; i < used; ++i)
        if (chars[indices[i]].bag_count >= RVN_ENDLESS_CHAR_BAG_CAP)
            return E(NO_SPACE);

    struct rvn_endless_session *next_s = malloc(sizeof *next_s);
    struct rvn_endless_char *next_chars = malloc(used * sizeof *next_chars);
    err = E(OOM);
    if (next_s && next_chars) {
        *next_s = *s;
        for (size_t i = 0; i < used; ++i) {
            next_chars[i] = chars[indices[i]];
            rvn_endless_make_soulstone_charm(&next_chars[i].bag[next_chars[i].bag_count]);
            ++next_chars[i].bag_count;
        }
        next_s->uber_bosses_cleared = RVN_ENDLESS_UBER_ARENAS;
        next_s->uber_portal_open = 0;
        err = commit_claim(save_root_opt, next_s, next_chars, used);
        if (published(err)) {
            *s = *next_s;
            for (size_t i = 0; i < used; ++i) chars[indices[i]] = next_chars[i];
        }
    }
    free(next_chars);
    free(next_s);
    return err;
}
