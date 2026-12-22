/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _XOPEN_SOURCE 700

#include "core/core.h"
#include "editor/editor.h"
#include "sim/coop.h"
#include "sim/endless.h"
#include "sim/walkmap.h"
#include "vfs/vfs.h"

#include <errno.h>
#include <ftw.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef RVN_TEST_TMP_DIR
#define RVN_TEST_TMP_DIR "."
#endif

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(EXIT_FAILURE); \
} } while (0)

static const uint64_t seed = UINT64_C(0x81127f29ad);
static char temp_root[] = RVN_TEST_TMP_DIR "/endless-dungeon-XXXXXX";

static int remove_entry(const char *path, const struct stat *st, int type,
                        struct FTW *info)
{
    (void)st;
    (void)type;
    (void)info;
    return remove(path);
}

static void cleanup(void)
{
    if (nftw(temp_root, remove_entry, 16, FTW_DEPTH | FTW_PHYS) != 0) {
        perror(temp_root);
        _Exit(EXIT_FAILURE);
    }
}

static void *allocate(size_t size)
{
    void *p = calloc(1, size);
    CHECK(p != NULL);
    return p;
}

static char *temp_path(const char *name)
{
    size_t cap = sizeof temp_root + strlen(name) + 1;
    char *path = allocate(cap);
    int n = snprintf(path, cap, "%s/%s", temp_root, name);
    CHECK(n >= 0 && (size_t)n < cap);
    return path;
}

static void copy_file(const char *source, const char *destination)
{
    FILE *in = fopen(source, "rb");
    CHECK(in != NULL);
    FILE *out = fopen(destination, "wb");
    CHECK(out != NULL);
    unsigned char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) != 0)
        CHECK(fwrite(buf, 1, n, out) == n);
    CHECK(!ferror(in));
    CHECK(fclose(in) == 0);
    CHECK(fclose(out) == 0);
}

static void init_session(struct rvn_endless_session *s, uint64_t id,
                         enum rvn_endless_tier tier, uint64_t char_id)
{
    rvn_endless_session_init(s, id, seed, tier, 0, 0);
    s->active_seat_mask = 1;
    s->seat_char_ids[0] = char_id;
}

static void check_persisted_at(const char *root,
                               const struct rvn_endless_session *s,
                               const struct rvn_endless_char *ch)
{
    struct rvn_endless_session *loaded = allocate(sizeof *loaded);
    struct rvn_endless_char *loaded_ch = allocate(sizeof *loaded_ch);
    CHECK(rvn_endless_session_load(root, s->session_id, &s->manifest,
                                  loaded, NULL, 0) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_session_digest(loaded) == rvn_endless_session_digest(s));
    CHECK(rvn_endless_char_load(root, ch->char_id, loaded_ch) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_char_digest(loaded_ch) == rvn_endless_char_digest(ch));
    free(loaded_ch);
    free(loaded);
}

static void check_tier_table(void)
{
    static const struct rvn_endless_tier_scaling expected[] = {
        {100, 100, 100, 0, 30}, {160, 140, 125, 25, 60}, {250, 200, 150, 50, 99}
    };
    for (unsigned i = RVN_ENDLESS_TIER_NORMAL; i <= RVN_ENDLESS_TIER_HELL; ++i) {
        struct rvn_endless_tier_scaling actual;
        rvn_endless_tier_scaling((enum rvn_endless_tier)i, &actual);
        CHECK(actual.monster_hp_pct == expected[i].monster_hp_pct);
        CHECK(actual.monster_dmg_pct == expected[i].monster_dmg_pct);
        CHECK(actual.aggression_pct == expected[i].aggression_pct);
        CHECK(actual.res_penalty_pct == expected[i].res_penalty_pct);
        CHECK(actual.max_ilvl == expected[i].max_ilvl);
    }
}

static void check_ascension(void)
{
    struct rvn_endless_session *s = allocate(sizeof *s);
    struct rvn_endless_char *party = allocate(3 * sizeof *party);
    struct rvn_endless_char *active = &party[0], *absent = &party[2];
    rvn_endless_char_create(active, 1, "Active", RVN_ARCH_LOCKE, 0);
    rvn_endless_char_create(&party[1], 2, "Partner", RVN_ARCH_NAVARRO, 0);
    rvn_endless_char_create(absent, 3, "Absent", RVN_ARCH_BAYNE, 0);
    init_session(s, 1, RVN_ENDLESS_TIER_NORMAL, active->char_id);
    s->active_seat_mask = 3;
    s->players_n = 2;
    s->seat_char_ids[1] = party[1].char_id;
    s->seat_char_ids[2] = absent->char_id;

    CHECK(rvn_endless_admit_party(s, party, 3) == RVN_ENDLESS_OK);
    absent->is_hardcore = 1;
    CHECK(rvn_endless_admit_party(s, party, 3) == RVN_ENDLESS_ERR_MODE_MISMATCH);
    s->is_hardcore = 1;
    absent->hc_dead = 1;
    CHECK(rvn_endless_admit_seat(s, absent) == RVN_ENDLESS_ERR_HC_DEAD);
    absent->hc_dead = absent->is_hardcore = s->is_hardcore = 0;

    for (size_t i = 0; i < 3; ++i)
        CHECK(rvn_endless_char_save(temp_root, &party[i]) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_session_create(temp_root, s) == RVN_ENDLESS_OK);

    uint32_t first_tokens = active->respec_tokens, second_tokens = party[1].respec_tokens;
    uint64_t absent_before = rvn_endless_char_digest(absent);
    uint64_t session_before = rvn_endless_session_digest(s);
    uint64_t active_before = rvn_endless_char_digest(active);
    uint64_t seq = s->world_claim_seq;
    party[1].respec_tokens = UINT32_MAX;
    CHECK(rvn_endless_unlock_next_tier(temp_root, s, party, 3) == RVN_ENDLESS_ERR_LIMIT);
    CHECK(rvn_endless_session_digest(s) == session_before);
    CHECK(rvn_endless_char_digest(active) == active_before);
    CHECK(party[1].respec_tokens == UINT32_MAX);
    check_persisted_at(temp_root, s, active);
    party[1].respec_tokens = second_tokens;

    CHECK(rvn_endless_unlock_next_tier(temp_root, s, party, 3) == RVN_ENDLESS_OK);
    CHECK(s->ascension_tier == RVN_ENDLESS_TIER_NORMAL);
    CHECK(s->world_claim_seq == seq + 1);
    CHECK(active->unlocked_tier == RVN_ENDLESS_TIER_NIGHTMARE);
    CHECK(party[1].unlocked_tier == RVN_ENDLESS_TIER_NIGHTMARE);
    CHECK(active->respec_tokens == first_tokens + 1);
    CHECK(party[1].respec_tokens == second_tokens + 1);
    CHECK(absent->unlocked_tier == RVN_ENDLESS_TIER_NORMAL);
    CHECK(rvn_endless_char_digest(absent) == absent_before);
    for (size_t i = 0; i < 3; ++i)
        check_persisted_at(temp_root, s, &party[i]);

    init_session(s, 2, RVN_ENDLESS_TIER_NIGHTMARE, active->char_id);
    CHECK(rvn_endless_admit_party(s, party, 2) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_admit_party(s, party, 3) == RVN_ENDLESS_ERR_TIER_LOCKED);
    CHECK(rvn_endless_session_create(temp_root, s) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_unlock_next_tier(temp_root, s, active, 1) == RVN_ENDLESS_OK);
    CHECK(active->unlocked_tier == RVN_ENDLESS_TIER_HELL);
    CHECK(active->respec_tokens == first_tokens + 2);
    check_persisted_at(temp_root, s, active);

    init_session(s, 3, RVN_ENDLESS_TIER_NORMAL, absent->char_id);
    uint32_t absent_tokens = absent->respec_tokens;
    CHECK(rvn_endless_session_create(temp_root, s) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_unlock_next_tier(temp_root, s, absent, 1) == RVN_ENDLESS_OK);
    CHECK(absent->unlocked_tier == RVN_ENDLESS_TIER_NIGHTMARE);
    CHECK(absent->respec_tokens == absent_tokens + 1);
    check_persisted_at(temp_root, s, absent);

    init_session(s, 4, RVN_ENDLESS_TIER_NIGHTMARE, absent->char_id);
    CHECK(rvn_endless_admit_seat(s, absent) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_session_create(temp_root, s) == RVN_ENDLESS_OK);
    init_session(s, 5, RVN_ENDLESS_TIER_HELL, active->char_id);
    CHECK(rvn_endless_admit_seat(s, absent) == RVN_ENDLESS_ERR_TIER_LOCKED);
    CHECK(rvn_endless_admit_seat(s, active) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_session_create(temp_root, s) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_unlock_next_tier(temp_root, s, active, 1) == RVN_ENDLESS_OK);
    CHECK(active->respec_tokens == first_tokens + 2 && s->world_claim_seq == 0);

    free(party);
    free(s);
}

static void check_reroll_and_surges(void)
{
    static const char *const names[] = {
        "forest", "ruins", "cave", "dungeon", "labyrinth", "keep", "tower",
        "arakna", "Deathmatch1", "Deathmatch2", "Deathmatch3", "Deathmatch4",
        "Deathmatch5", "Deathmatch6"
    };
    const unsigned area_count = sizeof names / sizeof names[0];
    const uint32_t period_ticks = 90;
    struct rvn_endless_session *s = allocate(sizeof *s);
    struct rvn_endless_session *next = allocate(sizeof *next);
    struct rvn_endless_session *repeat = allocate(sizeof *repeat);
    struct rvn_endless_char *party = allocate(4 * sizeof *party);
    init_session(s, 10, RVN_ENDLESS_TIER_NORMAL, 10);
    s->players_n = 3;
    s->active_seat_mask = 7;
    for (size_t i = 0; i < 4; ++i) {
        rvn_endless_char_create(&party[i], 10 + i, "Surge", RVN_ARCH_LOCKE, 0);
        s->seat_char_ids[i] = party[i].char_id;
        party[i].level = 10u * (uint32_t)(i + 1);
    }
    party[2].hc_dead = 1;

    CHECK(area_count == RVN_ENDLESS_SURGE_AREA_COUNT);
    unsigned seen = 0, first = 0;
    for (unsigned period = 0; period < area_count + 2; ++period) {
        const char *name = NULL;
        s->sim_tick = (uint64_t)period * period_ticks;
        CHECK(rvn_endless_compute_surge(s, period_ticks, party, 4, &name) == RVN_ENDLESS_OK);
        unsigned area = s->surge_area_idx;
        int32_t bonus = s->surge_bonus_lvl;
        CHECK(area < area_count && name && strcmp(name, names[area]) == 0);
        CHECK(bonus >= 22 && bonus <= 25);
        if (period == 0) first = area;
        CHECK(area == (first + period) % area_count);
        seen |= 1u << area;
        s->sim_tick += period_ticks - 1;
        CHECK(rvn_endless_compute_surge(s, period_ticks, party, 4, NULL) == RVN_ENDLESS_OK);
        CHECK(s->surge_area_idx == area && s->surge_bonus_lvl == bonus);
    }
    CHECK(seen == (1u << area_count) - 1u);
    CHECK(rvn_endless_surge_area_name(area_count) == NULL);

    s->current_floor = s->active_floor_depth = 8;
    s->world_claim_seq = 5;
    s->waystone_mods = RVN_WAYSTONE_HASTE;
    s->uber_portal_open = 1;
    uint64_t before = rvn_endless_session_digest(s);
    CHECK(rvn_endless_reroll_world_seed(NULL, s, 11, next) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_reroll_world_seed(NULL, s, 11, repeat) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_session_digest(next) == rvn_endless_session_digest(repeat));
    struct rvn_rng rng;
    rvn_rng_seed(&rng, s->world_seed);
    CHECK(next->world_seed == rvn_rng_next(&rng) && next->world_seed != s->world_seed);
    CHECK(next->session_id == 11 && next->seed_rerolls == 1);
    CHECK(next->sim_tick == 0 && next->world_claim_seq == 0 && next->current_floor == 0);
    CHECK(next->active_floor_depth == 0 && next->waystone_mods == 0);
    CHECK(next->surge_area_idx == 0 && next->surge_bonus_lvl == 0);
    CHECK(next->uber_portal_open == 0 && next->uber_bosses_cleared == 0);
    CHECK(rvn_endless_session_digest(s) == before);
    s->is_ranked = 1;
    CHECK(rvn_endless_reroll_world_seed(NULL, s, 11, next) == RVN_ENDLESS_ERR_RANKED_FORBIDDEN);
    free(party);
    free(repeat);
    free(next);
    free(s);
}

static void check_elites_and_teleport(void)
{
    for (int unique = 0; unique <= 1; ++unique) {
        uint32_t seen = 0;
        for (uint64_t id = 0; id < 128; ++id) {
            uint32_t mods = rvn_endless_roll_elite_pack(seed, id, unique);
            CHECK(mods == rvn_endless_roll_elite_pack(seed, id, unique));
            CHECK((mods & ~UINT32_C(0x7f)) == 0);
            unsigned count = 0;
            for (uint32_t bits = mods; bits; bits &= bits - 1)
                ++count;
            CHECK(count >= 1u + (unsigned)unique && count <= 2u + (unsigned)unique);
            seen |= mods;
        }
        CHECK(seen == UINT32_C(0x7f));
    }

    struct rvn_walkmap *wm = allocate(sizeof *wm);
    struct rvn_coop_world *cw = allocate(sizeof *cw);
    const uint8_t cells[] = {1, UINT8_MAX};
    const int32_t inside = RVN_WALK_CELL_SIZE / 2;
    const int32_t blocked = inside + RVN_WALK_CELL_SIZE, outside = inside + 1024;
    rvn_walkmap_init(wm);
    CHECK(rvn_walkmap_stamp_grid(wm, 0, 0, 0, 0, 0, 0, cells, 2, 1) == RVN_WALK_OK);
    CHECK(rvn_walkmap_stamp_grid(wm, outside, 0, 0, 0, 0, 0, cells, 1, 1) == RVN_WALK_OK);
    cw->on = 1;
    cw->vw = 640;
    cw->vh = 480;
    cw->actor_bx = 16;
    cw->actor_by = 24;
    cw->cam_x = cw->cam_y = inside;
    CHECK(rvn_coop_world_in_view(cw, cw->cam_x, cw->cam_y, inside, inside, 1));
    CHECK(rvn_coop_world_in_view(cw, cw->cam_x, cw->cam_y, blocked, inside, 1));
    CHECK(!rvn_coop_world_in_view(cw, cw->cam_x, cw->cam_y, outside, inside, 1));
    CHECK(rvn_walkmap_sample(wm, blocked, inside) == RVN_WALK_BLOCKED);
    int32_t x = -1, y = -1;
    CHECK(rvn_endless_resolve_teleport(wm, cw, 1, inside, inside, &x, &y));
    CHECK(x == inside && y == inside);
    CHECK(!rvn_endless_resolve_teleport(wm, cw, 1, blocked, inside, &x, &y));
    CHECK(!rvn_endless_resolve_teleport(wm, cw, 1, outside, inside, &x, &y));
    CHECK(x == inside && y == inside);
    CHECK(rvn_endless_resolve_teleport(wm, NULL, 1, outside, inside, &x, &y));
    CHECK(x == outside && y == inside);
    rvn_walkmap_free(wm);
    free(wm);
    free(cw);
}

static void check_cave_package(const struct rvn_endless_template_pool *pool,
                               unsigned expected_sectors)
{
    struct rvn_editor_doc *doc = allocate(sizeof *doc);
    struct rvn_vfs *vfs = allocate(sizeof *vfs);
    char *rvm_path = temp_path("cave.rvm");
    rvn_editor_doc_init(doc);
    rvn_vfs_init(vfs);
    CHECK(rvn_endless_pool_export_editor_doc(pool, RVN_ETILE_CAVE, doc,
                                             "EndlessCave") == RVN_EDITOR_OK);
    CHECK(doc->sector_count == expected_sectors);
    CHECK(rvn_editor_validate(doc, NULL) == RVN_EDITOR_OK);
    CHECK(rvn_editor_package_rvm(doc, rvm_path) == RVN_EDITOR_OK);
    CHECK(rvn_vfs_mount_zip(vfs, rvm_path) == RVN_VFS_OK);
    struct rvn_editor_doc *reloaded = allocate(sizeof *reloaded);
    rvn_editor_doc_init(reloaded);

    static const char *const definitions[] = {
        "module.def", "area.def", "exit.def", "location.def"
    };
    struct rvn_vfs_entry_info info;
    for (size_t i = 0; i < sizeof definitions / sizeof definitions[0]; ++i) {
        CHECK(rvn_vfs_stat(vfs, definitions[i], &info) == RVN_VFS_OK);
        CHECK(info.is_zip && info.size > 0);
    }
    uint32_t template_idx = 0;
    for (uint32_t i = 0; i < doc->sector_count; ++i) {
        int32_t sx = (int32_t)i;
        char path[64];
        int n = snprintf(path, sizeof path, "Map/0_%" PRId32 "_0.dat", sx);
        CHECK(n > 0 && (size_t)n < sizeof path);
        CHECK(rvn_vfs_stat(vfs, path, &info) == RVN_VFS_OK);
        CHECK(info.is_zip && info.size > 0);

        while (template_idx < pool->count && pool->templates[template_idx].tileset != RVN_ETILE_CAVE)
            ++template_idx;
        CHECK(template_idx < pool->count);
        const struct rvn_endless_template *tpl = &pool->templates[template_idx++];

        uint32_t reloaded_idx;
        CHECK(rvn_editor_doc_load_sector_vfs(reloaded, vfs, path, &reloaded_idx) == RVN_EDITOR_OK);
        uint32_t records = reloaded->sectors[reloaded_idx].map.record_count;
        CHECK(records == RVN_ETPL_W * RVN_ETPL_H + 1u);

        const int32_t cell_w = RVN_WORLD_SECTOR_SIZE / RVN_ETPL_W;
        const int32_t cell_h = RVN_WORLD_SECTOR_SIZE / RVN_ETPL_H;
        uint8_t cells[RVN_ETPL_H][RVN_ETPL_W];
        memset(cells, UINT8_MAX, sizeof cells);
        uint32_t spawn_x = 0, spawn_y = 0;
        for (uint32_t r = 0; r < records; ++r) {
            struct rvn_editor_entity ent;
            CHECK(rvn_editor_get_entity(reloaded, reloaded_idx, r, &ent) == RVN_EDITOR_OK);
            CHECK(ent.editable && ent.type_id == tpl->id);
            int64_t local_x = ent.x - (int64_t)sx * RVN_WORLD_SECTOR_SIZE;
            CHECK(local_x >= 0 && local_x < RVN_WORLD_SECTOR_SIZE);
            CHECK(ent.y >= 0 && ent.y < RVN_WORLD_SECTOR_SIZE);
            CHECK(local_x % cell_w == cell_w / 2 && ent.y % cell_h == cell_h / 2);
            uint32_t x = (uint32_t)(local_x / cell_w);
            uint32_t y = (uint32_t)(ent.y / cell_h);
            bool is_border = x == 0 || x + 1u == RVN_ETPL_W || y == 0 || y + 1u == RVN_ETPL_H;
            if (ent.class_id == 2) {
                CHECK(ent.flags == 4u && ent.z == 0 && !is_border && spawn_y == 0);
                spawn_x = x;
                spawn_y = y;
                continue;
            }
            CHECK(cells[y][x] == UINT8_MAX);
            if (ent.class_id == 1) {
                CHECK(ent.flags == 1u && ent.z == 64);
                cells[y][x] = 0;
            } else {
                CHECK(ent.class_id == 0 && ent.flags == (is_border ? 2u : 0u) && ent.z == 0);
                cells[y][x] = 1;
            }
        }
        CHECK(memcmp(cells, tpl->cells, sizeof cells) == 0);
        CHECK(spawn_y != 0 && cells[spawn_y][spawn_x] == 1);
    }
    rvn_editor_doc_free(reloaded);
    free(reloaded);
    rvn_vfs_destroy(vfs);
    rvn_editor_doc_free(doc);
    free(rvm_path);
    free(vfs);
    free(doc);
}

static void check_depth_scaling(uint32_t mods)
{
    static const uint32_t depths[] = {1, 100, 1000000, UINT32_MAX};
    struct rvn_endless_depth_stats stats[sizeof depths / sizeof depths[0]];
    for (size_t i = 0; i < sizeof depths / sizeof depths[0]; ++i) {
        rvn_endless_depth_scale(RVN_ENDLESS_TIER_NORMAL, depths[i],
                                RVN_WAYSTONE_NONE, &stats[i]);
        CHECK(stats[i].monster_level > 0 && stats[i].monster_level <= 250000);
        CHECK(stats[i].monster_hp_pct > 0 && stats[i].monster_hp_pct <= 5000000);
        CHECK(stats[i].monster_dmg_pct > 0 && stats[i].monster_dmg_pct <= 100000);
        CHECK(stats[i].magic_find_pct >= 0 && stats[i].magic_find_pct <= 2500);
        CHECK(stats[i].talisman_tier_bonus >= 0 && stats[i].talisman_tier_bonus <= 3);
    }
    for (size_t i = 1; i < 3; ++i) {
        CHECK(stats[i].monster_level > stats[i - 1].monster_level);
        CHECK(stats[i].monster_hp_pct > stats[i - 1].monster_hp_pct);
        CHECK(stats[i].monster_dmg_pct > stats[i - 1].monster_dmg_pct);
        CHECK(stats[i].magic_find_pct > stats[i - 1].magic_find_pct);
    }
    CHECK(stats[2].monster_level == 250000 && stats[3].monster_level == stats[2].monster_level);
    CHECK(stats[2].monster_hp_pct == 5000000 && stats[3].monster_hp_pct == stats[2].monster_hp_pct);
    CHECK(stats[2].monster_dmg_pct == 100000 && stats[3].monster_dmg_pct == stats[2].monster_dmg_pct);
    CHECK(stats[2].magic_find_pct == 2500 && stats[3].magic_find_pct == stats[2].magic_find_pct);
    CHECK(stats[0].talisman_tier_bonus == 0 && stats[1].talisman_tier_bonus == 3);
    CHECK(stats[2].talisman_tier_bonus == 3 && stats[3].talisman_tier_bonus == 3);

    struct rvn_endless_depth_stats modified;
    rvn_endless_depth_scale(RVN_ENDLESS_TIER_NORMAL, 1, mods, &modified);
    CHECK(modified.monster_hp_pct > stats[0].monster_hp_pct);
    CHECK(modified.monster_dmg_pct > stats[0].monster_dmg_pct);
    CHECK(modified.magic_find_pct > stats[0].magic_find_pct);
    CHECK(modified.talisman_tier_bonus > stats[0].talisman_tier_bonus);
    CHECK(modified.elite_pack_bonus > stats[0].elite_pack_bonus);
    CHECK(modified.cursed_lighting == 1);
}

static void check_floor_entry(const struct rvn_endless_template_pool *pool,
                              struct rvn_endless_template_pool *damaged,
                              struct rvn_endless_floor *floor, uint32_t mods)
{
    char *root = temp_path("floor-entry");
    CHECK(mkdir(root, 0700) == 0);
    struct rvn_endless_session *s = allocate(sizeof *s);
    struct rvn_endless_char *ch = allocate(sizeof *ch);
    rvn_endless_char_create(ch, 20, "Waystone Bearer", RVN_ARCH_LOCKE, 0);
    CHECK(rvn_endless_make_waystone(1, mods, &ch->bag[0]) == RVN_ENDLESS_OK);
    ch->bag_count = 1;
    init_session(s, 20, RVN_ENDLESS_TIER_NORMAL, ch->char_id);
    CHECK(rvn_endless_char_save(root, ch) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_session_create(root, s) == RVN_ENDLESS_OK);

    struct rvn_endless_template *fallback = NULL;
    for (uint32_t i = 0; i < damaged->count; ++i) {
        struct rvn_endless_template *tpl = &damaged->templates[i];
        if (tpl->tileset == RVN_ETILE_LABYRINTH && tpl->is_fallback) {
            fallback = tpl;
            break;
        }
    }
    CHECK(fallback != NULL);
    memset(fallback->cells, 0, sizeof fallback->cells);
    /* Keep the entrance open while blocking the second row of seat spawns. */
    memset(&fallback->cells[4][4], 1, 4);
    CHECK(rvn_endless_pool_validate(damaged, NULL, 0) == RVN_ENDLESS_OK);

    struct rvn_rng rng;
    rvn_rng_seed(&rng, seed);
    uint64_t session_before = rvn_endless_session_digest(s);
    uint64_t char_before = rvn_endless_char_digest(ch);
    uint64_t rng_before = rng.state;
    uint32_t depth_before = s->active_floor_depth;
    CHECK(rvn_endless_enter_floor(root, s, ch, 0, damaged, RVN_ETILE_LABYRINTH,
                                  &rng, 8, floor, NULL, 0) == RVN_ENDLESS_ERR_STITCH_FAILED);
    CHECK(rvn_endless_session_digest(s) == session_before);
    CHECK(rvn_endless_char_digest(ch) == char_before);
    CHECK(rng.state == rng_before);
    check_persisted_at(root, s, ch);

    CHECK(rvn_endless_enter_floor(root, s, ch, 0, pool, RVN_ETILE_LABYRINTH,
                                  &rng, 0, floor, NULL, 0) == RVN_ENDLESS_OK);
    CHECK(ch->bag_count == 0);
    CHECK(s->active_floor_depth == depth_before + 1);
    CHECK(s->active_floor_depth == floor->floor_depth && s->waystone_mods == mods);
    check_persisted_at(root, s, ch);
    free(ch);
    free(s);
    free(root);
}

static void check_pool_editor_and_stitcher(uint64_t *out_pool_digest,
                                          uint64_t *out_floor_digest)
{
    struct rvn_endless_template_pool pool, copy;
    rvn_endless_pool_init(&pool);
    rvn_endless_pool_init(&copy);
    CHECK(rvn_endless_pool_load_default(&pool) == RVN_ENDLESS_OK);
    CHECK(pool.count == 42 && RVN_ETILE_COUNT == 7);
    CHECK(rvn_endless_pool_validate(&pool, NULL, 0) == RVN_ENDLESS_OK);
    unsigned counts[RVN_ETILE_COUNT] = {0};
    for (uint32_t i = 0; i < pool.count; ++i)
        ++counts[pool.templates[i].tileset];
    for (size_t i = 0; i < RVN_ETILE_COUNT; ++i)
        CHECK(counts[i] == 6);

    *out_pool_digest = rvn_endless_pool_hash(&pool);
    const char *definition = rvn_endless_default_templates_def();
    CHECK(rvn_endless_pool_load_buf(&copy, (const uint8_t *)definition,
                                    strlen(definition)) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_pool_hash(&copy) == *out_pool_digest);
    struct rvn_endless_template first = copy.templates[0];
    copy.templates[0] = copy.templates[1];
    copy.templates[1] = first;
    CHECK(rvn_endless_pool_hash(&copy) != *out_pool_digest);

    check_cave_package(&pool, counts[RVN_ETILE_CAVE]);
    const uint32_t mods = RVN_WAYSTONE_CURSED_LIGHT | RVN_WAYSTONE_HASTE |
                          RVN_WAYSTONE_EXTRA_ELITES | RVN_WAYSTONE_FORTIFIED;
    check_depth_scaling(mods);

    struct rvn_endless_floor *floor = allocate(sizeof *floor);
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    for (unsigned ts = RVN_ETILE_CAVE; ts <= RVN_ETILE_ARAKNA; ++ts) {
        CHECK(rvn_endless_stitch_floor(&pool, (enum rvn_endless_tileset)ts,
            RVN_ENDLESS_TIER_NORMAL, seed, 1, mods, 0, floor, NULL, 0) == RVN_ENDLESS_OK);
        CHECK(floor->gen_elapsed_us < 500000 && !floor->used_fallback && floor->route_len > 0);
        uint64_t digest = rvn_endless_floor_digest(floor);
        CHECK(rvn_endless_stitch_floor(&pool, (enum rvn_endless_tileset)ts,
            RVN_ENDLESS_TIER_NORMAL, seed, 1, mods, 0, floor, NULL, 0) == RVN_ENDLESS_OK);
        CHECK(floor->gen_elapsed_us < 500000 && !floor->used_fallback && floor->route_len > 0);
        CHECK(rvn_endless_floor_digest(floor) == digest);
        rvn_hash_u64(&hash, digest);
    }
    CHECK(rvn_endless_stitch_floor(&pool, RVN_ETILE_LABYRINTH, RVN_ENDLESS_TIER_NORMAL,
        seed, 1, mods, 8, floor, NULL, 0) == RVN_ENDLESS_OK);
    CHECK(floor->used_fallback == 1 && floor->attempt_used == 8 && floor->attempt_failures == 8);
    CHECK(floor->gen_elapsed_us < 500000 && floor->route_len > 0);
    rvn_hash_u64(&hash, rvn_endless_floor_digest(floor));
    *out_floor_digest = rvn_hash_digest(&hash);

    check_floor_entry(&pool, &copy, floor, mods);
    free(floor);
    rvn_endless_pool_free(&copy);
    rvn_endless_pool_free(&pool);
}

static void check_uber_circuit(uint64_t *out_uber_digest)
{
    struct rvn_endless_session *s = allocate(sizeof *s);
    struct rvn_endless_char *ch = allocate(sizeof *ch);
    struct rvn_endless_uber_circuit *circuit = allocate(sizeof *circuit);
    struct rvn_endless_uber_circuit *damaged = allocate(sizeof *damaged);
    rvn_endless_char_create(ch, 21, "Relic Bearer", RVN_ARCH_LOCKE, 0);
    for (uint8_t i = 0; i < RVN_ENDLESS_UBER_ARENAS; ++i) {
        CHECK(rvn_endless_make_relic_key(i, &ch->bag[i]) == RVN_ENDLESS_OK);
        CHECK(rvn_endless_make_relic_key(i, &ch->bag[RVN_ENDLESS_UBER_ARENAS + i])
              == RVN_ENDLESS_OK);
    }
    ch->bag_count = 2 * RVN_ENDLESS_UBER_ARENAS;
    init_session(s, 21, RVN_ENDLESS_TIER_NORMAL, ch->char_id);
    CHECK(rvn_endless_char_save(temp_root, ch) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_session_create(temp_root, s) == RVN_ENDLESS_OK);

    char name[sizeof "endless/endless_session/0000000000000000.eses"];
    int n = snprintf(name, sizeof name, "endless/endless_session/%016" PRIx64 ".eses",
                     s->session_id);
    CHECK(n > 0 && (size_t)n < sizeof name);
    char *live_path = temp_path(name);
    char *backup_path = temp_path("before-uber.eses");
    copy_file(live_path, backup_path);

    uint32_t route_len = 0;
    rvn_endless_uber_default_circuit(circuit, seed);
    CHECK(rvn_endless_uber_validate_circuit(circuit, &route_len, NULL, 0) == RVN_ENDLESS_OK);
    CHECK(route_len > 0);
    *damaged = *circuit;
    damaged->cells[damaged->reward_tile.gy][damaged->reward_tile.gx] = 0;

    struct rvn_rng rng;
    rvn_rng_seed(&rng, seed);
    uint64_t session_before = rvn_endless_session_digest(s);
    uint64_t char_before = rvn_endless_char_digest(ch);
    uint64_t seq_before = s->world_claim_seq;
    uint64_t rng_before = rng.state;
    CHECK(rvn_endless_uber_activate(temp_root, s, ch, &rng, damaged,
                                    NULL, 0) == RVN_ENDLESS_ERR_UBER_INVALID);
    CHECK(rvn_endless_session_digest(s) == session_before);
    CHECK(rvn_endless_char_digest(ch) == char_before);
    CHECK(s->world_claim_seq == seq_before && rng.state == rng_before);
    check_persisted_at(temp_root, s, ch);

    CHECK(rvn_endless_uber_activate(temp_root, s, ch, &rng, circuit,
                                    NULL, 0) == RVN_ENDLESS_OK);
    CHECK(ch->bag_count == RVN_ENDLESS_UBER_ARENAS && s->uber_portal_open == 1);
    CHECK(s->world_claim_seq == seq_before + 1);
    check_persisted_at(temp_root, s, ch);

    session_before = rvn_endless_session_digest(s);
    char_before = rvn_endless_char_digest(ch);
    seq_before = s->world_claim_seq;
    uint64_t char_seq_before = ch->char_claim_seq;
    CHECK(rvn_endless_uber_claim_reward(temp_root, s, ch, 1) == RVN_ENDLESS_ERR_RECIPE);
    CHECK(rvn_endless_uber_record_boss(temp_root, s, 1) == RVN_ENDLESS_ERR_RECIPE);
    CHECK(rvn_endless_session_digest(s) == session_before);
    CHECK(rvn_endless_char_digest(ch) == char_before);
    CHECK(s->world_claim_seq == seq_before && ch->char_claim_seq == char_seq_before);
    check_persisted_at(temp_root, s, ch);

    for (uint8_t i = 0; i < RVN_ENDLESS_UBER_ARENAS; ++i) {
        CHECK(rvn_endless_uber_record_boss(temp_root, s, i) == RVN_ENDLESS_OK);
        CHECK(s->uber_portal_open == 1 && s->uber_bosses_cleared == i + 1);
        check_persisted_at(temp_root, s, ch);
    }
    CHECK(rvn_endless_uber_claim_reward(temp_root, s, ch, 1) == RVN_ENDLESS_OK);
    CHECK(s->uber_portal_open == 0 && s->uber_bosses_cleared == RVN_ENDLESS_UBER_ARENAS);
    CHECK(ch->bag_count == RVN_ENDLESS_UBER_ARENAS + 1);
    const struct rvn_endless_item *reward = &ch->bag[RVN_ENDLESS_UBER_ARENAS];
    CHECK(strcmp(reward->name, "Soulstone Charm") == 0);
    CHECK(reward->base_type_id == RVN_ENDLESS_SOULSTONE_BASE_ID);
    CHECK(reward->rarity == RVN_RARITY_UNIQUE && reward->unique_id != 0);
    CHECK((reward->flags & RVN_ENDLESS_ITEM_SOULSTONE_AURA) != 0);
    CHECK(reward->affix_count == 2);
    CHECK(reward->affixes[0].kind == RVN_AFFIX_ALL_SKILLS);
    CHECK(reward->affixes[1].kind == RVN_AFFIX_ALL_RESIST);
    check_persisted_at(temp_root, s, ch);

    CHECK(rvn_endless_uber_activate(temp_root, s, ch, &rng, circuit,
                                    NULL, 0) == RVN_ENDLESS_OK);
    CHECK(s->uber_portal_open == 1 && s->uber_bosses_cleared == 0);
    CHECK(ch->bag_count == 1 && ch->bag[0].base_type_id == RVN_ENDLESS_SOULSTONE_BASE_ID);
    check_persisted_at(temp_root, s, ch);
    for (uint8_t i = 0; i < RVN_ENDLESS_UBER_ARENAS; ++i)
        CHECK(rvn_endless_uber_record_boss(temp_root, s, i) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_uber_claim_reward(temp_root, s, ch, 1) == RVN_ENDLESS_OK);
    CHECK(s->uber_portal_open == 0 && s->uber_bosses_cleared == RVN_ENDLESS_UBER_ARENAS);
    CHECK(ch->bag_count == 2);
    CHECK(ch->bag[0].base_type_id == RVN_ENDLESS_SOULSTONE_BASE_ID);
    CHECK(ch->bag[1].base_type_id == RVN_ENDLESS_SOULSTONE_BASE_ID);
    check_persisted_at(temp_root, s, ch);

    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_bytes(&hash, circuit->cells, sizeof circuit->cells);
    rvn_hash_u32(&hash, route_len);
    rvn_hash_u64(&hash, rvn_endless_session_digest(s));
    rvn_hash_u64(&hash, rvn_endless_char_digest(ch));
    *out_uber_digest = rvn_hash_digest(&hash);

    struct rvn_endless_session *loaded = allocate(sizeof *loaded);
    copy_file(backup_path, live_path);
    CHECK(rvn_endless_session_load(temp_root, s->session_id, &s->manifest,
                                  loaded, NULL, 0) == RVN_ENDLESS_ERR_WORLD_ROLLBACK);
    free(loaded);
    free(backup_path);
    free(live_path);
    free(damaged);
    free(circuit);
    free(ch);
    free(s);
}

int main(void)
{
    CHECK(mkdir(RVN_TEST_TMP_DIR, 0700) == 0 || errno == EEXIST);
    CHECK(mkdtemp(temp_root) != NULL);

    uint64_t floor_digest, uber_digest, pool_digest;
    check_tier_table();
    check_ascension();
    check_reroll_and_surges();
    check_elites_and_teleport();
    check_pool_editor_and_stitcher(&pool_digest, &floor_digest);
    check_uber_circuit(&uber_digest);
    cleanup();
    printf("ENDLESS_DUNGEON_DIGEST floor=%016" PRIx64 " uber=%016" PRIx64 " pool=%016" PRIx64 "\n",
           floor_digest, uber_digest, pool_digest);
    return EXIT_SUCCESS;
}
