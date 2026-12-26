/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/combat.h"
#include "core/core.h"
#include "vfs/vfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static const uint8_t rules_text[] =
    "HEALTHDATA 30, 2, 3000\nFATIGUEDATA 2, 15, 80\nMANADATA 20, 1, 6000\n"
    "POISONDATA 4, 100\nDAYLENGTH 60000\nTWILIGHT 30, 6\n"
    "TOHITCENTER 55\nTOHITBLOCK 20\nTOHITFACE 15\n";

#define ATTACK_TAIL "2, 2, 6, 0, 0, 64, 0, 48, 32, 10, 12, 0, WM_HAND, 0, 100, 0, 0\n"
static const uint8_t chars_text[] =
    "#define F_HIT 0x10\n#define WM_HAND 0x0001\n"
    "CHARACTER \"Hero\"\nBEGIN\nGROUPS \"player\"\nENEMIES \"player,beast\"\nWEAPONDAMAGE 18\n"
    "ATTACK \"jab\", F_HIT, 1, \"\", \"\", \"\", \"\", \\\n" ATTACK_TAIL
    "ATTACK \"cross\", F_HIT, 2, \"\", \"\", \"\", \"\", " ATTACK_TAIL
    "ATTACK \"hook\", F_HIT, 3, \"\", \"\", \"\", \"\", " ATTACK_TAIL
    "IMPACT \"imp\", 0, \"\", 4, 0, 1000, 0, 0\nEND\n"
    "CHARACTER \"Brute\"\nBEGIN\nGROUPS \"beast\"\nENEMIES \"player\"\n"
    "BLOCK 30, 6, 8\nWEAPONDAMAGE 12\nEND\n";
#undef ATTACK_TAIL

static void owner_corpus(const char *root)
{
    struct rvn_vfs vfs;
    struct rvn_combat_rules rules;
    struct rvn_char_catalog cat = {0}, copy = {0};
    const char *archives[] = {"imagery.rvi", "resources.rvr"};
    rvn_vfs_init(&vfs);
    for (size_t i = 0; i < sizeof archives / sizeof archives[0]; ++i) {
        size_t size = strlen(root) + strlen(archives[i]) + 2;
        char *path = malloc(size);
        CHECK(path);
        snprintf(path, size, "%s/%s", root, archives[i]);
        CHECK(rvn_vfs_mount_zip(&vfs, path) == RVN_VFS_OK);
        free(path);
    }
    CHECK(rvn_combat_rules_load_vfs(&vfs, "rules.def", &rules) == 0);
    CHECK(rvn_char_catalog_load_vfs(&vfs, "char.def", &cat) == 0);
    CHECK(cat.char_count >= 50 && cat.attack_count >= 800 && cat.impact_count >= 600);
    CHECK(rvn_char_catalog_load_vfs(&vfs, "char.def", &copy) == 0);
    CHECK(rvn_char_catalog_hash(&cat) == rvn_char_catalog_hash(&copy));
    rvn_char_catalog_free(&copy);
    rvn_vfs_destroy(&vfs);

    const struct rvn_char_def *a = NULL, *b = NULL;
    for (uint32_t i = 0; i < cat.char_count && !b; ++i) {
        if (!cat.chars[i].attack_count)
            continue;
        for (uint32_t j = 0; j < cat.char_count; ++j)
            if (i != j && rvn_char_is_hostile(&cat.chars[i], &cat.chars[j], 0) &&
                (!cat.chars[j].has_health || cat.chars[j].health <= 300)) {
                a = &cat.chars[i];
                b = &cat.chars[j];
                break;
            }
    }
    CHECK(a && b);
    int32_t fx, fy;
    rvn_nav_facing_unit(RVN_FACE_S, &fx, &fy);
    uint64_t digests[2];
    for (size_t run = 0; run < 2; ++run) {
        struct rvn_combatant actors[2];
        struct rvn_rng rng;
        rvn_rng_seed(&rng, 1);
        rvn_combatant_init(&actors[0], &rules, &cat, a->name, 1, 0);
        rvn_combatant_init(&actors[1], &rules, &cat, b->name, 1, 0);
        actors[0].strength_mod = 40;
        actors[1].x = fx * 16;
        actors[1].y = fy * 16;
        actors[1].facing = RVN_FACE_N;
        for (unsigned tick = 0; tick < 10000 && actors[1].state != RVN_COMBAT_DEAD; ++tick) {
            if (actors[0].state == RVN_COMBAT_IDLE)
                CHECK(rvn_combat_start_attack(&actors[0], &cat, 1, 16) == 0);
            rvn_combat_step(actors, 2, &rules, &cat, &rng, 0);
        }
        CHECK(actors[1].state == RVN_COMBAT_DEAD && actors[1].hp == 0);
        digests[run] = rvn_combat_digest(actors, 2);
    }
    CHECK(digests[0] == digests[1]);
    rvn_char_catalog_free(&cat);
}

int main(int argc, char **argv)
{
    struct rvn_combat_rules rules;
    rvn_combat_rules_defaults(&rules);
    CHECK(rules.health_per_level == 25 && rules.fatigue_per_level == 75);
    rvn_combat_rules_defaults(NULL);
    CHECK(rvn_combat_rules_load_buf(NULL, 0, &rules) != 0);
    CHECK(rvn_combat_rules_load_buf(rules_text, sizeof rules_text - 1, NULL) != 0);
    CHECK(rvn_combat_rules_load_buf((const uint8_t *)"END", 3, &rules) != 0);
    CHECK(rvn_combat_rules_load_buf(rules_text, sizeof rules_text - 1, &rules) == 0);
    CHECK(rules.health_per_level == 30 && rules.health_regen_pct == 2 &&
          rules.health_regen_period == 3000 && rules.fatigue_wait == 2 &&
          rules.fatigue_regen == 15 && rules.fatigue_per_level == 80);
    CHECK(rules.mana_per_level == 20 && rules.mana_regen_pct == 1 &&
          rules.mana_regen_period == 6000 && rules.tohit_center == 55 &&
          rules.tohit_block == 20 && rules.tohit_face == 15);
    CHECK(rules.poison_period == 4 && rules.poison_damage == 100 &&
          rules.day_length == 60000 && rules.twilight_len == 30 && rules.twilight_steps == 6);

    {
        struct rvn_combat_rules poison_rules = rules;
        poison_rules.poison_damage = 200;
        struct rvn_combatant poisoned[2] = {
            {.hp = 3, .poison_ticks = 2 * rules.poison_period},
            {.hp = 4, .poison_ticks = 2 * rules.poison_period, .boss_flags = RVN_CF_NODIE},
        };
        for (int32_t i = 1; i < rules.poison_period; ++i)
            rvn_combat_step(poisoned, 2, &poison_rules, NULL, NULL, 0);
        CHECK(poisoned[0].hp == 3 && poisoned[1].hp == 4);
        rvn_combat_step(poisoned, 2, &poison_rules, NULL, NULL, 0);
        CHECK(poisoned[0].hp == 1 && poisoned[1].hp == 2);
        for (int32_t i = 0; i < rules.poison_period; ++i)
            rvn_combat_step(poisoned, 2, &poison_rules, NULL, NULL, 0);
        CHECK(poisoned[0].hp == 0 && poisoned[0].state == RVN_COMBAT_DEAD);
        CHECK(poisoned[1].hp == 1 && poisoned[1].state != RVN_COMBAT_DEAD);
    }

    struct rvn_char_catalog cat, copy;
    rvn_char_catalog_init(&cat);
    rvn_char_catalog_init(&copy);
    CHECK(rvn_char_catalog_load_buf(chars_text, sizeof chars_text - 1, &cat) == 0);
    CHECK(rvn_char_catalog_load_buf(chars_text, sizeof chars_text - 1, &copy) == 0);
    CHECK(cat.char_count == 2 && cat.attack_count == 3 && cat.impact_count == 1);
    CHECK(cat.attacks[0].flags == 0x10u && cat.attacks[0].weapon_mask == RVN_WM_HAND);
    uint64_t hash = rvn_char_catalog_hash(&cat);
    CHECK(hash != 0 && hash == rvn_char_catalog_hash(&copy));
    ++copy.chars[0].weapon_damage;
    CHECK(hash != rvn_char_catalog_hash(&copy));
    rvn_char_catalog_free(&copy);
    const struct rvn_char_def *hero = rvn_char_catalog_find(&cat, "Hero");
    const struct rvn_char_def *brute = rvn_char_catalog_find(&cat, "Brute");
    CHECK(hero && brute && rvn_char_is_hostile(hero, brute, 0) &&
          rvn_char_is_hostile(brute, hero, 0));
    CHECK(!rvn_char_is_hostile(hero, hero, 0) && rvn_char_is_hostile(hero, hero, 1));

    struct rvn_combatant actors[2];
    struct rvn_rng rng;
    rvn_combatant_init(&actors[0], &rules, &cat, "Hero", 1, 1);
    CHECK(actors[0].state == RVN_COMBAT_IDLE);
    const char *combo[] = {"jab", "cross", "hook"};
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(rvn_combat_start_attack(&actors[0], &cat, 1, 16) == 0);
        CHECK(actors[0].state == RVN_COMBAT_WINDUP && actors[0].combo_step == i + 1 &&
              strcmp(actors[0].anim_state, combo[i]) == 0);
        CHECK(actors[0].stamina == 80 - 12 * (int)(i + 1));
        if (i < 2) {
            rvn_combat_step(actors, 1, &rules, &cat, NULL, 0);
            rvn_combat_step(actors, 1, &rules, &cat, NULL, 0);
            CHECK(actors[0].state == RVN_COMBAT_RECOVERY);
        }
    }
    for (unsigned i = 0; i < 20; ++i)
        rvn_combat_step(actors, 1, &rules, &cat, NULL, 0);
    CHECK(actors[0].state == RVN_COMBAT_IDLE && actors[0].stamina == 80);

    uint64_t digests[3];
    const uint64_t seed = 0; /* The first block-duration draw differs for seeds 0 and 1. */
    for (unsigned i = 0; i < 3; ++i) {
        rvn_rng_seed(&rng, seed + (i == 2));
        rvn_combatant_init(&actors[1], &rules, &cat, "Brute", 1, 0);
        CHECK(rvn_combat_start_block(&actors[1], &cat, &rng) == 0);
        CHECK(actors[1].state == RVN_COMBAT_BLOCK &&
              actors[1].state_duration >= 6 && actors[1].state_duration <= 8);
        CHECK(rvn_combat_start_block(&actors[1], &cat, &rng) != 0);
        digests[i] = rvn_combat_digest(actors, 2);
    }
    CHECK(digests[0] == digests[1] && digests[0] != digests[2]);

    actors[1].y = 16;
    actors[1].facing = RVN_FACE_N;
    for (unsigned tick = 0; tick < 200 && actors[0].hp && actors[1].hp; ++tick) {
        for (unsigned i = 0; i < 2; ++i)
            if (actors[i].state == RVN_COMBAT_IDLE)
                CHECK(rvn_combat_start_attack(&actors[i], &cat, 1, 16) == 0);
        rvn_combat_step(actors, 2, &rules, &cat, &rng, 0);
    }
    CHECK((actors[0].state == RVN_COMBAT_DEAD && actors[0].hp == 0) ||
          (actors[1].state == RVN_COMBAT_DEAD && actors[1].hp == 0));

    const int32_t target_heights[] = {64, RVN_COMBAT_MAX_Z_REACH};
    for (unsigned i = 0; i < 2; ++i) {
        rvn_combatant_init(&actors[0], &rules, &cat, "Hero", 1, 1);
        rvn_combatant_init(&actors[1], &rules, &cat, "Brute", 1, 0);
        actors[1].z = target_heights[i];
        actors[1].armor_prot = 500;
        actors[0].strength_mod = -200;
        CHECK(rvn_combat_start_attack(&actors[0], &cat, 1, 16) == 0);
        rvn_combat_step(actors, 2, &rules, &cat, NULL, 0);
        rvn_combat_step(actors, 2, &rules, &cat, NULL, 0);
        CHECK(actors[0].hit_resolved && actors[0].hits_landed == i);
        if (i == 0)
            CHECK(actors[1].hp == actors[1].max_hp);
        else
            CHECK(actors[1].hp == actors[1].max_hp - 1);
    }

    int32_t fx, fy;
    rvn_nav_facing_unit(RVN_FACE_S, &fx, &fy);
    const struct {
        int32_t hit_angle, x, y;
        uint32_t hits;
    } strike_cases[] = {
        {32, fx * 16, fy * 16, 1},
        {32, fx * 4 - fy * 16, fy * 4 + fx * 16, 0},
        {255, -fx * 16, -fy * 16, 1},
    };
    for (size_t i = 0; i < sizeof strike_cases / sizeof strike_cases[0]; ++i) {
        rvn_combatant_init(&actors[0], &rules, &cat, "Hero", 1, 1);
        rvn_combatant_init(&actors[1], &rules, &cat, "Brute", 1, 0);
        actors[0].facing = RVN_FACE_S;
        actors[1].x = strike_cases[i].x;
        actors[1].y = strike_cases[i].y;
        CHECK(rvn_combat_start_attack(&actors[0], &cat, 1, 24) == 0);
        CHECK(actors[0].active_attack < cat.attack_count);
        cat.attacks[actors[0].active_attack].hit_angle = strike_cases[i].hit_angle;
        rvn_combat_step(actors, 2, &rules, &cat, NULL, 0);
        rvn_combat_step(actors, 2, &rules, &cat, NULL, 0);
        CHECK(actors[0].hit_resolved && actors[0].hits_landed == strike_cases[i].hits);
    }

    rules.health_regen_period = 100; /* Three ticks. */
    rules.mana_regen_period = 132;   /* Four ticks. */
    rvn_combatant_init(&actors[0], &rules, &cat, "Hero", 1, 1);
    actors[0].hp -= 2;
    actors[0].mana -= 2;
    for (unsigned tick = 1; tick <= 4; ++tick) {
        rvn_combat_step(actors, 1, &rules, &cat, NULL, 0);
        CHECK(actors[0].hp == actors[0].max_hp - (tick < 3 ? 2 : 1));
        CHECK(actors[0].mana == actors[0].max_mana - (tick < 4 ? 2 : 1));
    }

    rules.fatigue_regen = 0;
    rules.health_regen_pct = 0;
    rules.mana_regen_pct = 0;
    rvn_combatant_init(&actors[0], &rules, &cat, "Hero", 1, 1);
    actors[0].stamina -= 2;
    actors[0].hp -= 2;
    actors[0].mana -= 2;
    for (unsigned tick = 0; tick < 8; ++tick) {
        rvn_combat_step(actors, 1, &rules, &cat, NULL, 0);
        CHECK(actors[0].stamina == actors[0].max_stamina - 2);
        CHECK(actors[0].hp == actors[0].max_hp - 2);
        CHECK(actors[0].mana == actors[0].max_mana - 2);
    }

    {
        static const uint8_t retail_char[] =
            "CHARACTER \"Skeleton\"\nBEGIN\nGROUPS \"undead\"\nENEMIES \"player\"\n"
            "HEALTH 160\nFATIGUE 134\nMANA 55\nWEAPONDAMAGE 14\nEND\n";
        struct rvn_char_catalog cat2;
        struct rvn_combatant sk;
        rvn_char_catalog_init(&cat2);
        CHECK(rvn_char_catalog_load_buf(retail_char, sizeof retail_char - 1, &cat2) == 0);
        rvn_combatant_init(&sk, &rules, &cat2, "Skeleton", 1, 0);
        CHECK(sk.max_hp == 160 && sk.hp == 160);
        CHECK(sk.max_stamina == 134 && sk.stamina == 134);
        CHECK(sk.max_mana == 55 && sk.mana == 55);
        rvn_char_catalog_free(&cat2);
    }

    rvn_char_catalog_free(&cat);
    const char *owner = getenv("RVN_OWNER_DIR");
    if ((!owner || !*owner) && argc > 1)
        owner = argv[1];
    if (owner && *owner)
        owner_corpus(owner);
    return EXIT_SUCCESS;
}
