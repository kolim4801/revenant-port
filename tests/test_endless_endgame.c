/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700

#include "core/core.h"
#include "editor/editor.h"
#include "input/input.h"
#include "sim/coop.h"
#include "sim/endless.h"
#include "sim/walkmap.h"
#include "ui/screen.h"

#include <errno.h>
#include <ftw.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef RVN_TEST_TMP_DIR
#define RVN_TEST_TMP_DIR "."
#endif

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(EXIT_FAILURE); \
} } while (0)
#define OK RVN_ENDLESS_OK
#define E(name) RVN_ENDLESS_ERR_##name

static const uint64_t seed = UINT64_C(0x81127f29ad);
static char temp_root[] = RVN_TEST_TMP_DIR "/endless-endgame-XXXXXX";

static int remove_entry(const char *path, const struct stat *st, int type,
                        struct FTW *info)
{
    (void)st;
    (void)type;
    (void)info;
    return remove(path);
}

static void *allocate(size_t size)
{
    void *p = calloc(1, size);
    CHECK(p != NULL);
    return p;
}

static char *join_path(const char *root, const char *name)
{
    size_t cap = strlen(root) + strlen(name) + 2;
    char *path = allocate(cap);
    int n = snprintf(path, cap, "%s/%s", root, name);
    CHECK(n >= 0 && (size_t)n < cap);
    return path;
}

struct file_bytes {
    uint8_t *data;
    size_t size;
};

static struct file_bytes read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    CHECK(fseek(f, 0, SEEK_END) == 0);
    long size = ftell(f);
    CHECK(size > 0);
    rewind(f);
    struct file_bytes bytes = {allocate((size_t)size), (size_t)size};
    CHECK(fread(bytes.data, 1, bytes.size, f) == bytes.size);
    CHECK(fclose(f) == 0);
    return bytes;
}

static void write_file(const char *path, const void *data, size_t size)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    CHECK(fwrite(data, 1, size, f) == size);
    CHECK(fclose(f) == 0);
}

static void write_text(const char *path, const char *text)
{
    write_file(path, text, strlen(text));
}

static void check_absent(const char *root, const char *name)
{
    char *path = join_path(root, name);
    struct stat st;
    CHECK(lstat(path, &st) == -1 && errno == ENOENT);
    free(path);
}

static void init_session(struct rvn_endless_session *s, uint64_t id,
                         const struct rvn_endless_char *ch, uint8_t count)
{
    rvn_endless_session_init(s, id, seed, RVN_ENDLESS_TIER_NORMAL, ch->is_hardcore, 0);
    s->active_seat_mask = (uint8_t)((1u << count) - 1u);
    s->players_n = count;
    for (uint8_t i = 0; i < count; ++i)
        s->seat_char_ids[i] = ch[i].char_id;
}

static void check_mastery(struct rvn_endless_char *ch, struct rvn_hash *hash)
{
    static const enum rvn_endless_archetype archetypes[] = {
        RVN_ARCH_LOCKE, RVN_ARCH_NAVARRO, RVN_ARCH_MORGANNA, RVN_ARCH_BAYNE
    };
    for (size_t a = 0; a < sizeof archetypes / sizeof archetypes[0]; ++a) {
        rvn_endless_char_create(ch, 10, "Mastery", archetypes[a], 0);
        unsigned paths = 0;
        for (uint8_t i = 0; i < RVN_ENDLESS_MAX_MASTERY; ++i) {
            const struct rvn_endless_mastery_node_info *node =
                rvn_endless_mastery_node_meta(archetypes[a], i);
            CHECK(node && node->slot == i && node->name && *node->name);
            CHECK(node->path <= RVN_EMASTERY_SUMMONER);
            CHECK(node->max_rank > 0 && node->max_rank <= RVN_ENDLESS_MASTERY_MAX_RANK);
            paths |= 1u << node->path;
        }
        CHECK(paths == (1u << (RVN_EMASTERY_SUMMONER + 1)) - 1u);
        CHECK(rvn_endless_mastery_points_available(ch) == 0);
        CHECK(rvn_endless_mastery_allocate(ch, 0, 1) == E(COST));
        CHECK(rvn_endless_grant_xp(ch, rvn_endless_xp_for_level(8), NULL) == OK);
        CHECK(rvn_endless_mastery_points_available(ch) == ch->level - 1);
        CHECK(rvn_endless_mastery_allocate(ch, 0, 2) == OK);
        CHECK(rvn_endless_mastery_allocate(ch, 1, 1) == OK);
        for (uint8_t slot = 3; slot <= 12; slot += 3)
            CHECK(rvn_endless_mastery_allocate(ch, slot, 1) == OK);
        CHECK(rvn_endless_mastery_points_available(ch) == 0);
        CHECK(rvn_endless_mastery_allocate(ch, 2, 1) == E(COST));
        CHECK(rvn_endless_grant_xp(ch, UINT64_MAX, NULL) == OK);
        const uint8_t cap = rvn_endless_mastery_node_meta(archetypes[a], 15)->max_rank;
        CHECK(rvn_endless_mastery_allocate(ch, 15, cap + 1) == E(LIMIT));
        CHECK(rvn_endless_mastery_allocate(ch, 15, cap) == OK);
        CHECK(rvn_endless_mastery_allocate(ch, 15, 1) == E(LIMIT));
        CHECK(ch->mastery_ranks[15] == cap);
        CHECK(rvn_endless_mastery_points_available(ch) == ch->level - 1 - 7 - cap);

        const uint8_t path = rvn_endless_mastery_node_meta(archetypes[a], 15)->path;
        const int duelist = 3 + (path == RVN_EMASTERY_DUELIST ? cap : 0);
        const int bruiser = 1 + (path == RVN_EMASTERY_BRUISER ? cap : 0);
        const int spellsword = 1 + (path == RVN_EMASTERY_SPELLSWORD ? cap : 0);
        const int caster = 1 + (path == RVN_EMASTERY_CHAIN_CASTER ? cap : 0);
        const int summoner = 1 + (path == RVN_EMASTERY_SUMMONER ? cap : 0);
        for (unsigned repeat = 0; repeat < 2; ++repeat) {
            struct rvn_endless_mastery_bonus b = {.active_paths_mask = UINT32_MAX};
            rvn_endless_mastery_bonuses(ch, &b);
            CHECK(b.active_paths_mask == paths);
            CHECK(b.melee_finisher_pct == 2 * duelist && b.bleed_pct == duelist);
            CHECK(b.block_counter_pct == 2 * bruiser && b.armor_pct == bruiser);
            CHECK(b.combo_weave_pct == 2 * spellsword);
            CHECK(b.spell_chain_pct == 2 * caster && b.all_resist_pct == caster);
            CHECK(b.summon_power_pct == 2 * summoner);
            rvn_hash_u64(hash, rvn_endless_char_digest(ch));
        }
    }
}

static uint64_t check_progression(void)
{
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    struct rvn_endless_char *ch = allocate(sizeof *ch);
    struct rvn_endless_char *loaded = allocate(sizeof *loaded);
    struct rvn_endless_session *s = allocate(sizeof *s);
    struct rvn_endless_session *saved = allocate(sizeof *saved);
    rvn_endless_char_create(ch, 10, "Progression", RVN_ARCH_LOCKE, 0);

    CHECK(RVN_ENDLESS_MAX_LEVEL == 99);
    CHECK(rvn_endless_xp_for_level(1) == 0);
    uint64_t previous = 0, step = 0;
    for (uint32_t level = 2; level <= RVN_ENDLESS_MAX_LEVEL; ++level) {
        const uint64_t n = level - 1u;
        uint64_t threshold = rvn_endless_xp_for_level(level);
        CHECK(threshold > previous);
        if (level <= 30)
            CHECK(threshold == 1000u * n * (n + 1) * (2 * n + 1) / 6);
        else
            CHECK(threshold - previous == step + step * 14 / 100 + 250000);
        step = threshold - previous;
        uint64_t applied;
        CHECK(rvn_endless_grant_xp(ch, step - 1, &applied) == OK);
        CHECK(applied == step - 1 && ch->level == level - 1 && ch->xp == threshold - 1);
        CHECK(rvn_endless_grant_xp(ch, 1, &applied) == OK);
        CHECK(applied == 1 && ch->level == level && ch->xp == threshold);
        previous = threshold;
        rvn_hash_u64(&hash, threshold);
    }
    rvn_endless_char_create(ch, 10, "Saturation", RVN_ARCH_LOCKE, 0);
    CHECK(rvn_endless_grant_xp(ch, 1, NULL) == OK);
    uint64_t applied;
    CHECK(rvn_endless_grant_xp(ch, UINT64_MAX, &applied) == OK);
    CHECK(ch->level == RVN_ENDLESS_MAX_LEVEL && ch->xp == previous && applied == previous - 1);
    CHECK(rvn_endless_grant_xp(ch, UINT64_MAX, &applied) == OK);
    CHECK(ch->level == RVN_ENDLESS_MAX_LEVEL && ch->xp == previous && applied == 0);

    check_mastery(ch, &hash);
    int32_t skills[11];
    for (size_t i = 0; i < sizeof skills / sizeof skills[0]; ++i)
        skills[i] = 100 + (int32_t)i;
    memcpy(ch->skills, skills, sizeof skills);
    init_session(s, 10, ch, 1);
    CHECK(rvn_endless_char_save(temp_root, ch) == OK);
    CHECK(rvn_endless_session_create(temp_root, s) == OK);
    uint64_t seq = s->world_claim_seq;
    uint64_t before = rvn_endless_char_digest(ch);
    CHECK(rvn_endless_respec(temp_root, s, ch) == E(COST));
    CHECK(s->world_claim_seq == seq && rvn_endless_char_digest(ch) == before);
    ch->respec_tokens = 1;
    CHECK(rvn_endless_char_save(temp_root, ch) == OK);
    CHECK(rvn_endless_respec(temp_root, s, ch) == OK);
    CHECK(ch->respec_tokens == 0 && s->world_claim_seq == seq + 1);
    CHECK(memcmp(ch->skills, skills, sizeof skills) == 0);
    for (size_t i = 0; i < sizeof ch->mastery_ranks; ++i)
        CHECK(ch->mastery_ranks[i] == 0);
    CHECK(rvn_endless_mastery_points_available(ch) == ch->level - 1);
    CHECK(rvn_endless_char_load(temp_root, ch->char_id, loaded) == OK);
    CHECK(rvn_endless_char_digest(loaded) == rvn_endless_char_digest(ch));
    CHECK(rvn_endless_session_load(temp_root, s->session_id, &s->manifest, saved, NULL, 0) == OK);
    CHECK(rvn_endless_session_digest(saved) == rvn_endless_session_digest(s));
    rvn_hash_u64(&hash, rvn_endless_char_digest(loaded));
    rvn_hash_u64(&hash, saved->world_claim_seq);
    free(saved);
    free(s);
    free(loaded);
    free(ch);
    return rvn_hash_digest(&hash);
}

static void check_hardcore(struct rvn_hash *hash)
{
    struct rvn_endless_char *party = allocate(3 * sizeof *party);
    struct rvn_endless_char *loaded = allocate(sizeof *loaded);
    struct rvn_endless_char *victim = &party[0], *recipients = &party[1];
    struct rvn_endless_session *s = allocate(sizeof *s);
    struct rvn_endless_session *saved = allocate(sizeof *saved);
    rvn_endless_char_create(victim, 20, "Scout", RVN_ARCH_LOCKE, 0);
    rvn_endless_char_create(&recipients[0], 21, "Guard", RVN_ARCH_NAVARRO, 0);
    rvn_endless_char_create(&recipients[1], 22, "Mage", RVN_ARCH_MORGANNA, 1);

    CHECK(rvn_endless_hc_kill(temp_root, NULL, victim, recipients, 2, 1, 30, "cave")
          == E(MODE_MISMATCH));
    victim->is_hardcore = 1;
    CHECK(rvn_endless_hc_kill(temp_root, NULL, victim, recipients, 2, 1, 30, "cave")
          == E(MODE_MISMATCH));
    recipients[0].is_hardcore = 1;
    recipients[1].hc_dead = 1;
    CHECK(rvn_endless_hc_kill(temp_root, NULL, victim, recipients, 2, 1, 30, "cave")
          == E(HC_DEAD));
    recipients[1].hc_dead = 0;

    victim->bag_count = 2;
    CHECK(rvn_endless_make_relic_key(0, &victim->bag[0]) == OK);
    CHECK(rvn_endless_make_relic_key(1, &victim->bag[1]) == OK);
    victim->eq_valid[0] = 1;
    CHECK(rvn_endless_make_relic_key(2, &victim->eq[0]) == OK);
    const uint64_t loot[] = {rvn_endless_item_digest(&victim->bag[0]),
                             rvn_endless_item_digest(&victim->bag[1])};
    const uint64_t equipped = rvn_endless_item_digest(&victim->eq[0]);

    for (size_t i = 0; i < RVN_ENDLESS_CHAR_BAG_CAP; ++i) {
        recipients[0].bag[i] = victim->eq[0];
        recipients[1].bag[i] = victim->eq[0];
    }
    recipients[0].bag_count = RVN_ENDLESS_CHAR_BAG_CAP - 1;
    recipients[1].bag_count = RVN_ENDLESS_CHAR_BAG_CAP;
    for (size_t i = 0; i < 3; ++i)
        CHECK(rvn_endless_char_save(temp_root, &party[i]) == OK);
    init_session(s, 20, party, 3);
    CHECK(rvn_endless_session_create(temp_root, s) == OK);
    const uint64_t seq = s->world_claim_seq;
    uint64_t before[3];
    for (size_t i = 0; i < 3; ++i)
        before[i] = rvn_endless_char_digest(&party[i]);
    CHECK(rvn_endless_hc_kill(temp_root, s, victim, recipients, 2, 1, 30, "cave")
          == E(NO_SPACE));
    CHECK(s->active_seat_mask == 7 && s->world_claim_seq == seq);
    for (size_t i = 0; i < 3; ++i) {
        CHECK(rvn_endless_char_digest(&party[i]) == before[i]);
        CHECK(rvn_endless_char_load(temp_root, party[i].char_id, loaded) == OK);
        CHECK(rvn_endless_char_digest(loaded) == before[i]);
    }

    char *victim_path = join_path(temp_root, "endless/endless_chr/0000000000000014.echr");
    struct file_bytes checkpoint = read_file(victim_path);
    --recipients[1].bag_count;
    CHECK(rvn_endless_char_save(temp_root, &recipients[1]) == OK);
    CHECK(rvn_endless_hc_kill(temp_root, s, victim, recipients, 2, 1, 30, "cave") == OK);
    CHECK(victim->hc_dead == 1 && victim->bag_count == 0);
    CHECK(victim->eq_valid[0] && rvn_endless_item_digest(&victim->eq[0]) == equipped);
    CHECK(s->active_seat_mask == 6 && s->players_n == 2 && s->world_claim_seq == seq + 1);
    for (size_t i = 0; i < 2; ++i) {
        CHECK(!recipients[i].hc_dead && recipients[i].bag_count == RVN_ENDLESS_CHAR_BAG_CAP);
        for (size_t j = 0; j + 1 < RVN_ENDLESS_CHAR_BAG_CAP; ++j)
            CHECK(rvn_endless_item_digest(&recipients[i].bag[j]) == equipped);
        CHECK(rvn_endless_item_digest(&recipients[i].bag[RVN_ENDLESS_CHAR_BAG_CAP - 1]) == loot[i]);
    }
    for (size_t i = 0; i < 3; ++i) {
        CHECK(rvn_endless_char_load(temp_root, party[i].char_id, loaded) == OK);
        CHECK(rvn_endless_char_digest(loaded) == rvn_endless_char_digest(&party[i]));
        rvn_hash_u64(hash, rvn_endless_char_digest(loaded));
    }
    CHECK(rvn_endless_session_load(temp_root, s->session_id, &s->manifest, saved, NULL, 0) == OK);
    CHECK(rvn_endless_session_digest(saved) == rvn_endless_session_digest(s));
    struct rvn_endless_fallen_entry *fallen = NULL;
    size_t count = 0;
    CHECK(rvn_endless_fallen_load(temp_root, &fallen, &count) == OK);
    CHECK(count == 1 && fallen[0].char_id == victim->char_id && fallen[0].death_tick == 30);
    CHECK(strcmp(fallen[0].name, victim->name) == 0 && strcmp(fallen[0].cause, "cave") == 0);
    CHECK(fallen[0].level == victim->level && fallen[0].xp == victim->xp);
    free(fallen);

    write_file(victim_path, checkpoint.data, checkpoint.size);
    CHECK(rvn_endless_char_load(temp_root, victim->char_id, loaded) == E(HC_DEAD));
    free(checkpoint.data);
    free(victim_path);

    rvn_endless_char_create(victim, 23, "Solo", RVN_ARCH_BAYNE, 1);
    CHECK(rvn_endless_char_save(temp_root, victim) == OK);
    init_session(s, 23, victim, 1);
    CHECK(rvn_endless_session_create(temp_root, s) == OK);
    CHECK(rvn_endless_hc_kill(temp_root, s, victim, NULL, 0, 0, 31, "solo") == OK);
    CHECK(rvn_endless_session_load(temp_root, s->session_id, &s->manifest, saved, NULL, 0)
          == E(HC_DEAD));
    free(saved);
    free(s);
    free(loaded);
    free(party);
}

static uint64_t check_players_and_hardcore(void)
{
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    struct rvn_endless_players_scaling scaling;
    int32_t last_no_drop = 100;
    for (uint8_t n = 0; n <= 9; ++n) {
        uint8_t solo = n == 0 ? 1 : (n == 9 ? 8 : n);
        CHECK(rvn_endless_effective_players(1, n) == solo);
        for (uint8_t seats = 2; seats <= 4; ++seats)
            CHECK(rvn_endless_effective_players(seats, n) == seats);
        CHECK(rvn_endless_effective_players(5, n) == 4);
        uint32_t cmd = rvn_endless_encode_players_cmd(n);
        uint8_t decoded = 0;
        if (n == 0 || n == 9) {
            CHECK(cmd == 0);
            CHECK(!rvn_endless_decode_players_cmd(rvn_endless_encode_players_cmd(1) - 1 + n, NULL));
            CHECK(rvn_endless_players_scaling(n, &scaling) == E(ARG));
            continue;
        }
        CHECK(cmd && rvn_endless_decode_players_cmd(cmd, &decoded) && decoded == n);
        CHECK(!rvn_endless_decode_players_cmd(cmd ^ UINT32_C(0x01000000), NULL));
        CHECK(rvn_endless_players_scaling(n, &scaling) == OK);
        CHECK(scaling.effective_players == n);
        CHECK(scaling.monster_hp_pct == 100 + 50 * (n - 1));
        CHECK(scaling.xp_pct == scaling.monster_hp_pct);
        CHECK(scaling.no_drop_pct >= 0 && scaling.no_drop_pct < last_no_drop);
        last_no_drop = scaling.no_drop_pct;
        rvn_hash_u64(&hash, cmd);
        rvn_hash_u64(&hash, (uint64_t)scaling.xp_pct);
        rvn_hash_u64(&hash, (uint64_t)scaling.no_drop_pct);
    }
    CHECK(last_no_drop == 0);
    check_hardcore(&hash);
    return rvn_hash_digest(&hash);
}

static void check_bucket_change(struct rvn_hash *hash,
                                const struct rvn_endless_ranked_config *cfg,
                                uint64_t starting_state, uint64_t baseline)
{
    uint64_t bucket = rvn_endless_ranked_bucket_key(cfg, starting_state);
    CHECK(bucket != 0 && bucket != baseline);
    rvn_hash_u64(hash, bucket);
}

static void check_ranked_objectives(const char *root,
                                    struct rvn_endless_ranked_config *cfg,
                                    struct rvn_endless_ranked_slot *slot,
                                    struct rvn_endless_ranked_ledger *ledger,
                                    const struct rvn_endless_manifest *base,
                                    struct rvn_hash *hash)
{
    uint32_t inputs[8] = {0};
    struct rvn_endless_ranked_trace trace = {.inputs = inputs};
    struct rvn_endless_ranked_entry entries[6];
    cfg->entry_policy = RVN_EPOLICY_FRESH_SSF;
    cfg->preset_id[0] = '\0';
    cfg->is_hardcore = 1;
    cfg->seat_count = cfg->players_n = 4;
    cfg->players_max = 8;
    cfg->target_floor = 2;

    for (unsigned obj = RVN_COBJ_CAMPAIGN_CLEAR; obj <= RVN_COBJ_ABYSSAL_RACE; ++obj) {
        cfg->objective_type = (enum rvn_endless_challenge_obj)obj;
        cfg->run_id = 20 + obj;
        CHECK(rvn_endless_ranked_init_manifest(cfg, base) == OK);
        CHECK(rvn_endless_ranked_start(root, cfg, slot) == OK);
        trace.tick_count = 1;
        trace.all_hc_dead = 1;
        trace.objective_met = 0;
        trace.cleared_floors = 0;
        CHECK(rvn_endless_ranked_verify_and_rank(root, cfg, &trace, &entries[0]) == OK);
        CHECK(entries[0].status == RVN_RANKED_FAILED);

        slot->status = RVN_RANKED_FAILED;
        slot->has_fallen = 1;
        slot->fallen_count = slot->seat_count;
        for (uint32_t i = 0; i < slot->seat_count; ++i) {
            struct rvn_endless_char *seat = &slot->seats[i];
            struct rvn_endless_fallen_entry *fallen = &slot->fallen[i];
            seat->hc_dead = 1;
            fallen->char_id = seat->char_id;
            fallen->death_tick = trace.tick_count;
            fallen->xp = seat->xp;
            fallen->level = seat->level;
            fallen->archetype = seat->archetype;
            fallen->ascension_tier = slot->session.ascension_tier;
            strcpy(fallen->name, seat->name);
            CHECK(snprintf(fallen->cause, sizeof fallen->cause, "lockout-seat-%u",
                           (unsigned)i) > 0);
        }
        CHECK(rvn_endless_ranked_finish(root, slot) == OK);
        CHECK(rvn_endless_ranked_read_ledger(root, cfg->run_id, ledger) == OK);
        CHECK(ledger->in_progress == 0 && ledger->disqualified == 0 &&
              ledger->status == RVN_RANKED_FAILED);
        char name[64];
        int n = snprintf(name, sizeof name, "endless/ranked/%" PRIu64 "/slot.bin",
                         cfg->run_id);
        CHECK(n > 0 && (size_t)n < sizeof name);
        char *path = join_path(root, name);
        struct file_bytes saved = read_file(path);
        for (uint32_t i = 0; i < slot->fallen_count; ++i) {
            const char *cause = slot->fallen[i].cause;
            size_t len = strlen(cause) + 1;
            CHECK(saved.size >= len);
            size_t pos = 0;
            while (pos <= saved.size - len && memcmp(saved.data + pos, cause, len) != 0)
                ++pos;
            CHECK(pos <= saved.size - len);
        }
        free(saved.data);
        free(path);

        trace.all_hc_dead = 0;
        trace.objective_met = 1;
        trace.cleared_floors = cfg->target_floor;
        trace.tick_count = 6;
        CHECK(rvn_endless_ranked_verify_and_rank(NULL, cfg, &trace, &entries[1]) == OK);
        trace.tick_count = 3;
        CHECK(rvn_endless_ranked_verify_and_rank(NULL, cfg, &trace, &entries[2]) == OK);
        rvn_endless_ranked_sort_leaderboard(entries, 3);
        CHECK(entries[0].status == RVN_RANKED_COMPLETED && entries[0].terminal_tick == 3);
        CHECK(entries[1].status == RVN_RANKED_COMPLETED && entries[1].terminal_tick == 6);
        CHECK(entries[2].status == RVN_RANKED_FAILED && entries[2].terminal_tick == 1);
        for (size_t i = 0; i < 3; ++i)
            rvn_hash_u64(hash, entries[i].replay_digest);
    }

    cfg->objective_type = RVN_COBJ_ABYSSAL_TIMED;
    cfg->run_id = 30;
    cfg->tick_limit = 8;
    cfg->seat_count = cfg->players_n = 1;
    cfg->allow_midrun_players_change = 0;
    CHECK(rvn_endless_ranked_init_manifest(cfg, base) == OK);
    trace.tick_count = 1;
    trace.cleared_floors = 0;
    trace.objective_met = 0;
    trace.all_hc_dead = 1;
    inputs[0] = rvn_endless_encode_players_cmd(2);
    CHECK(rvn_endless_ranked_verify_and_rank(NULL, cfg, &trace, &entries[0])
          == E(DISQUALIFIED));
    inputs[0] = 0;
    CHECK(rvn_endless_ranked_verify_and_rank(NULL, cfg, &trace, &entries[0]) == OK);
    CHECK(entries[0].status == RVN_RANKED_SCORED_LOCKOUT &&
          entries[0].cleared_floors == 0 && entries[0].milestone_tick == 0);

    trace.tick_count = 5;
    trace.cleared_floors = 1;
    trace.combined_party_xp = 100;
    trace.milestone_tick = 1;
    CHECK(rvn_endless_ranked_verify_and_rank(NULL, cfg, &trace, &entries[1]) == OK);
    trace.cleared_floors = 2;
    trace.combined_party_xp = 50;
    CHECK(rvn_endless_ranked_verify_and_rank(NULL, cfg, &trace, &entries[2]) == OK);
    trace.combined_party_xp = 75;
    trace.milestone_tick = 4;
    CHECK(rvn_endless_ranked_verify_and_rank(NULL, cfg, &trace, &entries[3]) == OK);
    trace.milestone_tick = 3;
    CHECK(rvn_endless_ranked_verify_and_rank(NULL, cfg, &trace, &entries[4]) == OK);
    trace.tick_count = 6;
    CHECK(rvn_endless_ranked_verify_and_rank(NULL, cfg, &trace, &entries[5]) == OK);
    CHECK(entries[4].replay_digest != entries[5].replay_digest);
    uint64_t low_digest = entries[4].replay_digest;
    uint64_t high_digest = entries[5].replay_digest;
    if (low_digest > high_digest) {
        low_digest = entries[5].replay_digest;
        high_digest = entries[4].replay_digest;
    }
    rvn_endless_ranked_sort_leaderboard(entries, 6);
    CHECK(entries[0].replay_digest == low_digest && entries[1].replay_digest == high_digest);
    CHECK(entries[2].cleared_floors == 2 && entries[2].combined_party_xp == 75 &&
          entries[2].milestone_tick == 4);
    CHECK(entries[3].cleared_floors == 2 && entries[3].combined_party_xp == 50);
    CHECK(entries[4].cleared_floors == 1 && entries[4].combined_party_xp == 100);
    CHECK(entries[5].cleared_floors == 0);
    for (size_t i = 0; i < 6; ++i) {
        CHECK(entries[i].status == RVN_RANKED_SCORED_LOCKOUT);
        rvn_hash_u64(hash, entries[i].replay_digest);
    }
    entries[1] = entries[0];
    entries[0].entry_seq = 2;
    entries[1].entry_seq = 1;
    rvn_endless_ranked_sort_leaderboard(entries, 2);
    CHECK(entries[0].entry_seq == 1 && entries[1].entry_seq == 2);
}

static uint64_t check_ranked(void)
{
    struct rvn_endless_ranked_config *cfg = allocate(sizeof *cfg);
    struct rvn_endless_ranked_config *variant = allocate(sizeof *variant);
    struct rvn_endless_ranked_slot *slot = allocate(sizeof *slot);
    struct rvn_endless_ranked_slot *out = allocate(sizeof *out);
    struct rvn_endless_ranked_ledger *ledger = allocate(sizeof *ledger);
    struct rvn_endless_manifest *base = allocate(sizeof *base);
    char *ranked_root = join_path(temp_root, "ranked_root");
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    CHECK(mkdir(ranked_root, 0700) == 0);
    rvn_endless_manifest_init(base);
    CHECK(rvn_endless_manifest_add(base, RVN_EMAN_BASE_MANIFEST, "base", seed, 0) == OK);

    cfg->run_id = 10;
    cfg->challenge_seed = seed;
    cfg->seat_count = cfg->players_n = 1;
    cfg->seat_archetypes[0] = RVN_ARCH_LOCKE;
    cfg->players_max = 8;
    cfg->scaling_tier_max = RVN_ENDLESS_TIER_HELL;
    cfg->entry_policy = RVN_EPOLICY_OPEN_IMPORT;
    CHECK(rvn_endless_ranked_init_manifest(cfg, base) == E(RANKED_FORBIDDEN));
    CHECK(rvn_endless_ranked_start(ranked_root, cfg, slot) == E(RANKED_FORBIDDEN));
    cfg->entry_policy = RVN_EPOLICY_FRESH_SSF;
    cfg->allow_shared_stash = 1;
    CHECK(rvn_endless_ranked_init_manifest(cfg, base) == E(RANKED_FORBIDDEN));
    CHECK(rvn_endless_ranked_start(ranked_root, cfg, slot) == E(RANKED_FORBIDDEN));
    cfg->allow_shared_stash = 0;
    CHECK(rvn_endless_ranked_init_manifest(cfg, base) == OK);
    CHECK(rvn_endless_ranked_start(ranked_root, cfg, slot) == OK);
    *variant = *cfg;
    variant->run_id = 11;
    CHECK(rvn_endless_ranked_start(ranked_root, variant, out) == OK);
    uint64_t starting_state = rvn_endless_ranked_starting_state_hash(slot);
    CHECK(starting_state != 0 && rvn_endless_ranked_starting_state_hash(out) == starting_state);
    uint64_t bucket = rvn_endless_ranked_bucket_key(cfg, starting_state);
    CHECK(bucket != 0 && rvn_endless_ranked_bucket_key(variant, starting_state) == bucket);
    rvn_hash_u64(&hash, starting_state);
    rvn_hash_u64(&hash, bucket);

    variant->starting_tier = RVN_ENDLESS_TIER_NIGHTMARE;
    check_bucket_change(&hash, variant, starting_state, bucket);
    variant->starting_tier = cfg->starting_tier;
    variant->waystone_mods = RVN_WAYSTONE_HASTE;
    check_bucket_change(&hash, variant, starting_state, bucket);
    variant->waystone_mods = cfg->waystone_mods;
    variant->players_min = 1;
    check_bucket_change(&hash, variant, starting_state, bucket);
    variant->players_min = cfg->players_min;
    variant->players_max = 4;
    check_bucket_change(&hash, variant, starting_state, bucket);
    variant->players_max = cfg->players_max;
    variant->allow_midrun_players_change = 1;
    check_bucket_change(&hash, variant, starting_state, bucket);

    cfg->run_id = 1;
    cfg->entry_policy = RVN_EPOLICY_PRESET_ID;
    strcpy(cfg->preset_id, "locke");
    strcpy(cfg->preset.preset_id, cfg->preset_id);
    cfg->preset.seat_count = 1;
    rvn_endless_char_create(&cfg->preset.seats[0], 101, "Locke", RVN_ARCH_LOCKE, 0);
    CHECK(rvn_endless_ranked_init_manifest(cfg, base) == OK);
    check_bucket_change(&hash, cfg, starting_state, bucket);
    *variant = *cfg;
    strcpy(variant->preset_id, "locke-alt");
    strcpy(variant->preset.preset_id, variant->preset_id);
    CHECK(rvn_endless_ranked_init_manifest(variant, base) == OK);
    check_bucket_change(&hash, variant, starting_state,
                        rvn_endless_ranked_bucket_key(cfg, starting_state));
    CHECK(rvn_endless_ranked_start(ranked_root, cfg, slot) == OK);
    check_absent(ranked_root, "endless/endless_chr");
    check_absent(ranked_root, "endless/endless_stash_sc.estash");
    check_absent(ranked_root, "endless/endless_stash_hc.estash");

    CHECK(rvn_endless_grant_xp(&slot->seats[0], 100, NULL) == OK);
    uint64_t gained_xp = slot->seats[0].xp;
    CHECK(gained_xp > 0);
    CHECK(rvn_endless_ranked_checkpoint(ranked_root, slot) == OK);
    char *slot_path = join_path(ranked_root, "endless/ranked/1/slot.bin");
    struct file_bytes before_save_exit = read_file(slot_path);
    CHECK(rvn_endless_ranked_save_exit(ranked_root, slot) == OK);
    cfg->preset.seats[0].gold += 10;
    CHECK(rvn_endless_ranked_resume(ranked_root, cfg, out) == E(MANIFEST_MISMATCH));
    cfg->preset.seats[0].gold -= 10;
    CHECK(rvn_endless_ranked_resume(ranked_root, cfg, slot) == OK);
    CHECK(slot->seats[0].xp == gained_xp);
    CHECK(rvn_endless_ranked_read_ledger(ranked_root, cfg->run_id, ledger) == OK);
    CHECK(ledger->in_progress == 1);
    rvn_hash_u64(&hash, slot->seats[0].xp);
    CHECK(rvn_endless_ranked_save_exit(ranked_root, slot) == OK);
    write_file(slot_path, before_save_exit.data, before_save_exit.size);
    free(before_save_exit.data);
    free(slot_path);
    CHECK(rvn_endless_ranked_resume(ranked_root, cfg, out) == E(DISQUALIFIED));
    CHECK(out->session.is_ranked == 0 && out->status == RVN_RANKED_DISQUALIFIED);
    CHECK(rvn_endless_ranked_read_ledger(ranked_root, cfg->run_id, ledger) == OK);
    CHECK(ledger->disqualified == 1 && ledger->in_progress == 0);

    cfg->run_id = 2;
    CHECK(rvn_endless_ranked_start(ranked_root, cfg, slot) == OK);
    CHECK(rvn_endless_ranked_read_ledger(ranked_root, cfg->run_id, ledger) == OK);
    CHECK(ledger->in_progress == 1);
    CHECK(rvn_endless_ranked_resume(ranked_root, cfg, out) == E(DISQUALIFIED));
    CHECK(out->session.is_ranked == 0 && out->status == RVN_RANKED_DISQUALIFIED);
    const struct rvn_endless_ranked_trace trace = {0};
    struct rvn_endless_ranked_entry entry;
    CHECK(rvn_endless_ranked_verify_and_rank(ranked_root, cfg, &trace, &entry)
          == E(DISQUALIFIED));

    cfg->run_id = 3;
    CHECK(rvn_endless_ranked_start(ranked_root, cfg, slot) == OK);
    slot_path = join_path(ranked_root, "endless/ranked/3/slot.bin");
    struct file_bytes damaged = read_file(slot_path);
    damaged.data[damaged.size - 1] ^= 1u;
    write_file(slot_path, damaged.data, damaged.size);
    free(damaged.data);
    free(slot_path);
    enum rvn_endless_err err = rvn_endless_ranked_resume(ranked_root, cfg, out);
    CHECK(err == E(CHECKSUM) || err == E(FORMAT));
    CHECK(rvn_endless_ranked_read_ledger(ranked_root, cfg->run_id, ledger) == OK);
    CHECK(ledger->in_progress == 0 && ledger->disqualified == 1);

    cfg->run_id = 4;
    CHECK(rvn_endless_ranked_start(ranked_root, cfg, slot) == OK);
    slot_path = join_path(ranked_root, "endless/ranked/4/slot.bin");
    CHECK(unlink(slot_path) == 0);
    free(slot_path);
    CHECK(rvn_endless_ranked_resume(ranked_root, cfg, out) == E(IO));
    CHECK(rvn_endless_ranked_read_ledger(ranked_root, cfg->run_id, ledger) == OK);
    CHECK(ledger->in_progress == 0 && ledger->disqualified == 1);

    check_ranked_objectives(ranked_root, cfg, slot, ledger, base, &hash);
    free(ranked_root);
    free(base);
    free(ledger);
    free(out);
    free(slot);
    free(variant);
    free(cfg);
    return rvn_hash_digest(&hash);
}

static uint64_t check_pack_and_leash(void)
{
    struct rvn_endless_template_pool *pool = allocate(sizeof *pool);
    struct rvn_editor_doc *doc = allocate(sizeof *doc);
    struct rvn_screen_mgr *scr = allocate(sizeof *scr);
    struct rvn_coop_world *cw = allocate(sizeof *cw);
    struct rvn_endless_floor *floor = allocate(sizeof *floor);
    struct rvn_endless_uber_circuit *circuit = allocate(sizeof *circuit);
    char diag[512];
    uint64_t pool_hash, man_digest, dir_pool_hash, dir_man_digest;

    rvn_editor_doc_init(doc);
    CHECK(rvn_endless_pool_load_default(pool) == OK);
    CHECK(rvn_endless_pool_export_editor_doc(pool, RVN_ETILE_CAVE, doc, "EndlessCave")
          == RVN_EDITOR_OK);
    char *rvm_path = join_path(temp_root, "cave.rvm");
    CHECK(rvn_editor_package_rvm(doc, rvm_path) == RVN_EDITOR_OK);
    CHECK(rvn_editor_validate_endless_pack(rvm_path, &pool_hash, &man_digest,
                                           diag, sizeof diag) == RVN_EDITOR_OK);
    CHECK(man_digest != 0);

    char *dir_pack = join_path(temp_root, "endless-pack");
    CHECK(rvn_editor_save_dir(doc, dir_pack) == RVN_EDITOR_OK);
    char *endless_dir = join_path(dir_pack, "Endless");
    CHECK(mkdir(endless_dir, 0700) == 0);
    char *loot_path = join_path(endless_dir, "endless.def");
    char *templates_path = join_path(endless_dir, "templates.def");
    write_text(loot_path, rvn_endless_default_loot_def());
    write_text(templates_path, rvn_endless_default_templates_def());
    CHECK(rvn_editor_validate_endless_pack(dir_pack, &dir_pool_hash, &dir_man_digest,
                                           diag, sizeof diag) == RVN_EDITOR_OK);
    CHECK(dir_pool_hash != 0 && dir_man_digest != 0);

    write_text(templates_path, "bad template");
    diag[0] = '\0';
    CHECK(rvn_editor_validate_endless_pack(dir_pack, NULL, NULL, diag, sizeof diag)
          != RVN_EDITOR_OK && diag[0] != '\0');
    write_text(templates_path, rvn_endless_default_templates_def());
    write_text(loot_path, "bad endless");
    diag[0] = '\0';
    CHECK(rvn_editor_validate_endless_pack(dir_pack, NULL, NULL, diag, sizeof diag)
          != RVN_EDITOR_OK && diag[0] != '\0');

    char *empty_pack = join_path(temp_root, "empty-pack");
    diag[0] = '\0';
    CHECK(rvn_editor_validate_endless_pack(empty_pack, NULL, NULL, diag, sizeof diag)
          != RVN_EDITOR_OK && diag[0] != '\0');
    CHECK(mkdir(empty_pack, 0700) == 0);
    diag[0] = '\0';
    CHECK(rvn_editor_validate_endless_pack(empty_pack, NULL, NULL, diag, sizeof diag)
          != RVN_EDITOR_OK && diag[0] != '\0');

    static const enum rvn_screen_id screens[] = {
        RVN_SCREEN_ENDLESS_SETUP, RVN_SCREEN_ENDLESS_ALTAR, RVN_SCREEN_ENDLESS_STASH,
        RVN_SCREEN_ENDLESS_MASTERY, RVN_SCREEN_ENDLESS_CHALLENGE, RVN_SCREEN_ENDLESS_FALLEN
    };
    struct rvn_screen_item *items = allocate(RVN_SCREEN_MAX_ITEMS * sizeof *items);
    uint64_t tick = 0;
    rvn_input_init();
    CHECK(rvn_input_device_attach(1, RVN_DEV_TOUCH) == 0);
    rvn_screen_init(scr, 640, 480);
    scr->endless_players_idx = 3;
    const enum rvn_screen_id parent = rvn_screen_current(scr);
    const uint32_t parent_depth = scr->depth;
    for (size_t i = 0; i < sizeof screens / sizeof screens[0]; ++i) {
        CHECK(rvn_screen_push(scr, screens[i]) == 0);
        CHECK(rvn_screen_current(scr) == screens[i]);
        CHECK(rvn_screen_is_gameplay_ctx(scr) == 0 && rvn_input_context() == RVN_CTX_MENU);
        uint32_t count = rvn_screen_items(scr, items, RVN_SCREEN_MAX_ITEMS);
        CHECK(count >= 2 && count <= RVN_SCREEN_MAX_ITEMS);
        for (uint32_t j = 0; j < count; ++j) {
            const struct rvn_screen_rect r = items[j].rect;
            CHECK(items[j].enabled && items[j].label[0]);
            CHECK(r.x >= 0 && r.y >= 0 && r.w > 0 && r.h > 0);
            CHECK(r.w <= 640 - r.x && r.h <= 480 - r.y);
        }
        if (screens[i] == RVN_SCREEN_ENDLESS_SETUP) {
            CHECK(count > 3 && strcmp(items[3].label, "/players 4") == 0);
        }

        const struct rvn_screen_rect first = items[0].rect;
        const struct rvn_screen_rect last = items[count - 1].rect;
        struct rvn_in_event touch = {
            .kind = RVN_DEV_TOUCH, .id = 1, .code = 1, .value = 1,
            .x = (first.x + first.w / 2) * 32768 / 640,
            .y = (first.y + first.h / 2) * 32768 / 480
        };
        struct rvn_cmd cmd;
        rvn_input_event(&touch);
        rvn_input_begin_tick(tick++);
        CHECK(rvn_input_take(0, &cmd) == 1 && cmd.action == RVN_ACT_MENU_CONFIRM
              && cmd.edge == RVN_EDGE_PRESS);
        CHECK(rvn_screen_handle_pointer(scr, touch.x, touch.y, RVN_DEV_TOUCH, 1) == 1);
        CHECK(rvn_input_take(0, &cmd) == 0);

        const uint64_t pressed_digest = rvn_screen_digest(scr);
        touch.x = (last.x + last.w / 2) * 32768 / 640;
        touch.y = (last.y + last.h / 2) * 32768 / 480;
        touch.flags = RVN_IEV_MOTION;
        rvn_input_event(&touch);
        touch.flags = 0;
        rvn_input_event(&touch);
        rvn_input_begin_tick(tick++);
        CHECK(rvn_input_take(0, &cmd) == 0);
        CHECK(rvn_screen_digest(scr) == pressed_digest);

        touch.value = 0;
        rvn_input_event(&touch);
        rvn_input_begin_tick(tick++);
        CHECK(rvn_input_take(0, &cmd) == 1 && cmd.action == RVN_ACT_MENU_CONFIRM
              && cmd.edge == RVN_EDGE_RELEASE);
        CHECK(rvn_input_take(0, &cmd) == 0);
        CHECK(rvn_screen_pop(scr) == 0);
        CHECK(rvn_screen_current(scr) == parent && scr->depth == parent_depth);
    }
    rvn_input_shutdown();

    CHECK(rvn_endless_stitch_floor(pool, RVN_ETILE_CAVE, RVN_ENDLESS_TIER_HELL,
                                  seed, 5, RVN_WAYSTONE_HASTE | RVN_WAYSTONE_FORTIFIED,
                                  0, floor, diag, sizeof diag) == OK);
    CHECK(floor->gen_elapsed_us < 500000);

    cw->on = 1;
    cw->vw = 640;
    cw->vh = 480;
    cw->actor_bx = 16;
    cw->actor_by = 24;
    cw->cam_x = floor->entrance.gx * RVN_WALK_CELL_SIZE + RVN_WALK_CELL_SIZE / 2;
    cw->cam_y = floor->entrance.gy * RVN_WALK_CELL_SIZE + RVN_WALK_CELL_SIZE / 2;
    for (unsigned i = 0; i < 4; ++i) {
        const struct rvn_endless_pt spawn = floor->seat_spawns[i];
        const int32_t x = spawn.gx * RVN_WALK_CELL_SIZE + RVN_WALK_CELL_SIZE / 2;
        const int32_t y = spawn.gy * RVN_WALK_CELL_SIZE + RVN_WALK_CELL_SIZE / 2;
        CHECK(rvn_coop_world_in_view(cw, cw->cam_x, cw->cam_y, x, y, 0));
    }

    uint32_t route_len = 0;
    rvn_endless_uber_default_circuit(circuit, seed);
    CHECK(rvn_endless_uber_validate_circuit(circuit, &route_len, diag, sizeof diag) == OK
          && route_len > 0);

    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_u64(&hash, man_digest);
    rvn_hash_u64(&hash, dir_pool_hash);
    rvn_hash_u64(&hash, dir_man_digest);
    rvn_hash_u64(&hash, rvn_endless_floor_digest(floor));
    rvn_hash_u32(&hash, route_len);
    rvn_hash_u64(&hash, rvn_screen_digest(scr));

    free(items);
    free(empty_pack);
    free(templates_path);
    free(loot_path);
    free(endless_dir);
    free(dir_pack);
    free(rvm_path);
    free(circuit);
    free(floor);
    free(cw);
    free(scr);
    rvn_editor_doc_free(doc);
    free(doc);
    rvn_endless_pool_free(pool);
    free(pool);
    return rvn_hash_digest(&hash);
}

int main(void)
{
    CHECK(mkdir(RVN_TEST_TMP_DIR, 0700) == 0 || errno == EEXIST);
    CHECK(mkdtemp(temp_root) != NULL);

    const uint64_t xp_digest = check_progression();
    const uint64_t players_digest = check_players_and_hardcore();
    const uint64_t ranked_digest = check_ranked();
    const uint64_t pack_digest = check_pack_and_leash();

    CHECK(nftw(temp_root, remove_entry, 16, FTW_DEPTH | FTW_PHYS) == 0);
    printf("ENDLESS_ENDGAME_DIGEST xp=%016" PRIx64 " players=%016" PRIx64
           " ranked=%016" PRIx64 " pack=%016" PRIx64 "\n",
           xp_digest, players_digest, ranked_digest, pack_digest);
    return 0;
}
