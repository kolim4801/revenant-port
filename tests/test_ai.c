/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ai/ai.h"
#include "core/core.h"
#include "sim/catalog.h"
#include "sim/world.h"
#include "sim/walkmap.h"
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

static const uint8_t char_def[] =
    "CHARACTER \"Cave Stalker\"\n"
    "BEGIN\n"
    "SIGHT 50, 100, 300, 64\n"
    "HEARING 50, 100, 200\n"
    "COMBATRANGE 180\n"
    "MAXATTACKRANGE 40\n"
    "ATTACKFREQ 4, 8\n"
    "MAGICFREQ 6, 10\n"
    "BLOCK 100, 2, 2\n"
    "RETREATAT 25\n"
    "RETREATFOR 20\n"
    "MAGICATTACK\n"
    "FLAGS INFRAVISION\n"
    "END\n"
    "CHARACTER \"Shade\"\n"
    "BEGIN\n"
    "SIGHT 50, 100, 300, 64\n"
    "FLAGS LIGHTBLIND\n"
    "END\n";

static void synthetic_perception_and_states(void)
{
    struct rvn_ai_profile stalker, shade, normal;
    struct rvn_ai_agent a, b;
    struct rvn_ai_decision decision, replay;
    struct rvn_ai_target target = {.x = 150, .light_level = 50, .is_alive = 1};
    struct rvn_rng rng, replay_rng;
    uint32_t count;
    uint64_t hash;
    const size_t len = sizeof(char_def) - 1;

    CHECK(rvn_ai_profile_parse_char_def(char_def, len, "Cave Stalker", &stalker) == 0);
    CHECK(rvn_ai_profile_parse_char_def(char_def, len, "Shade", &shade) == 0);
    CHECK(rvn_ai_count_char_def_profiles(char_def, len, &count, &hash) == 0);
    CHECK(count == 2 && hash != 0);

    rvn_rng_seed(&rng, 123);
    rvn_ai_agent_init(&a, &stalker, 0, 0, 0, 100);
    rvn_ai_step(&a, NULL, &rng, &decision);
    CHECK(a.state == RVN_AI_IDLE && decision.action == RVN_AI_ACT_NONE);
    a.patrol_count = 2;
    a.patrol[0] = (struct rvn_ai_waypoint){10, 0};
    a.patrol[1] = (struct rvn_ai_waypoint){100, 0};
    rvn_ai_step(&a, NULL, &rng, &decision);
    CHECK(a.state == RVN_AI_PATROL && a.patrol_index == 0);
    CHECK(decision.action == RVN_AI_ACT_MOVE && decision.move_dx > 0);
    a.x = 7;
    rvn_ai_step(&a, NULL, &rng, &decision);
    CHECK(a.state == RVN_AI_PATROL && a.patrol_index == 1);
    a.x = 11;
    rvn_ai_step(&a, NULL, &rng, &decision);
    CHECK(decision.action == RVN_AI_ACT_MOVE && decision.move_dx > 0 && decision.move_dy == 0);

    a.x = 0;
    CHECK(rvn_ai_can_detect(&a, &target) == 0);
    target.noise_level = 100;
    CHECK(rvn_ai_can_detect(&a, &target) == 1);
    target.stealth = 90;
    CHECK(rvn_ai_can_detect(&a, &target) == 0);

    normal = stalker;
    normal.flags &= ~RVN_AI_F_INFRAVISION;
    target = (struct rvn_ai_target){.x = 120, .has_los = 1, .is_alive = 1};
    rvn_ai_agent_init(&b, &normal, 0, 0, 0, 100);
    CHECK(rvn_ai_can_detect(&b, &target) == 0);
    CHECK(rvn_ai_can_detect(&a, &target) == 1);
    rvn_ai_agent_init(&b, &shade, 0, 0, 0, 100);
    target.x = 50;
    target.light_level = 95;
    CHECK(rvn_ai_can_detect(&b, &target) == 0);

    {
        struct rvn_ai_agent c;
        struct rvn_ai_target sensed = {
            .x = 150, .has_los = 0, .noise_level = 100, .is_alive = 1,
        };
        rvn_ai_agent_init(&c, &normal, 0, 0, 0, 100);
        c.profile.hear_range = 200;
        c.profile.hear_max = 50;
        CHECK(rvn_ai_can_detect(&c, &sensed) == 0);
        c.profile.hear_max = 100;
        CHECK(rvn_ai_can_detect(&c, &sensed) == 1);

        sensed.stealth = 100;
        sensed.x = 120;
        c.profile.hear_min = 0;
        CHECK(rvn_ai_can_detect(&c, &sensed) == 0);
        c.profile.hear_min = 80;
        CHECK(rvn_ai_can_detect(&c, &sensed) == 1);

        sensed = (struct rvn_ai_target){
            .x = 150, .y = 0, .has_los = 1, .light_level = 100, .is_alive = 1,
        };
        c.facing = 2;
        c.profile.sight_range = 300;
        c.profile.sight_max = 0;
        CHECK(rvn_ai_can_detect(&c, &sensed) == 0);
        c.profile.sight_max = 100;
        CHECK(rvn_ai_can_detect(&c, &sensed) == 1);

        sensed.stealth = 100;
        sensed.x = 120;
        c.profile.sight_min = 0;
        CHECK(rvn_ai_can_detect(&c, &sensed) == 0);
        c.profile.sight_min = 60;
        CHECK(rvn_ai_can_detect(&c, &sensed) == 1);
    }

    rvn_ai_agent_init(&b, &stalker, 0, 0, 0, 100);
    struct rvn_ai_target t = {
        .x = 20, .y = 0, .z = 0, .has_los = 0,
        .noise_level = 100, .is_alive = 1, .is_attacking = 1,
    };
    CHECK(rvn_ai_can_detect(&b, &t) == 1);
    rvn_ai_step(&b, &t, &rng, &decision);
    CHECK(b.state == RVN_AI_PURSUE && decision.action == RVN_AI_ACT_MOVE);

    rvn_ai_agent_init(&b, &stalker, 0, 0, 0, 100);
    t.has_los = 1;
    t.light_level = 50;
    t.z = 200;
    CHECK(rvn_ai_can_detect(&b, &t) == 0);
    t.z = 60;
    CHECK(rvn_ai_can_detect(&b, &t) == 1);
    rvn_ai_step(&b, &t, &rng, &decision);
    CHECK(b.state == RVN_AI_PURSUE && decision.action == RVN_AI_ACT_MOVE);

    rvn_ai_agent_init(&b, &normal, 0, 0, 0, 100);
    b.facing = 2;
    target = (struct rvn_ai_target){
        .x = -120, .y = 0, .has_los = 1, .light_level = 50, .is_alive = 1,
    };
    CHECK(rvn_ai_can_detect(&b, &target) == 0);
    target.x = 120;
    CHECK(rvn_ai_can_detect(&b, &target) == 1);

    struct rvn_ai_target angled_target = {
        .x = 50, .y = 100, .z = 0, .has_los = 1, .light_level = 50, .is_alive = 1,
    };
    b.profile.sight_angle = 32;
    CHECK(rvn_ai_can_detect(&b, &angled_target) == 0);
    b.profile.sight_angle = 48;
    CHECK(rvn_ai_can_detect(&b, &angled_target) == 1);
    angled_target.x = -50;
    angled_target.y = 50;
    CHECK(rvn_ai_can_detect(&b, &angled_target) == 0);
    b.profile.sight_angle = 96;
    CHECK(rvn_ai_can_detect(&b, &angled_target) == 1);

    rvn_ai_agent_init(&a, &stalker, 0, 0, 0, 100);
    rvn_rng_seed(&rng, 123);
    a.facing = 2;
    target.x = 220;
    target.light_level = 50;
    rvn_ai_step(&a, &target, &rng, &decision);
    CHECK(a.state == RVN_AI_PURSUE && decision.action == RVN_AI_ACT_MOVE &&
          decision.move_dx > 0 && a.magic_cd == 0);
    target.x = 100;
    rvn_ai_step(&a, &target, &rng, &decision);
    CHECK(a.state == RVN_AI_MAGIC && decision.action == RVN_AI_ACT_MAGIC);
    for (int tick = 0; tick < 2; ++tick) {
        rvn_ai_step(&a, &target, &rng, &decision);
        CHECK(a.state == RVN_AI_PURSUE && decision.action == RVN_AI_ACT_MOVE);
        CHECK(decision.move_dx > 0);
    }
    target.x = 20;
    rvn_ai_step(&a, &target, &rng, &decision);
    CHECK(a.state == RVN_AI_MELEE && decision.action == RVN_AI_ACT_MELEE);
    rvn_ai_step(&a, &target, &rng, &decision);
    CHECK(a.attack_cd > 0 && a.state == RVN_AI_PURSUE && decision.action == RVN_AI_ACT_NONE);
    target.is_attacking = 1;
    rvn_ai_step(&a, &target, &rng, &decision);
    CHECK(a.state == RVN_AI_BLOCK && decision.action == RVN_AI_ACT_BLOCK && a.block_ticks == 2);
    rvn_ai_step(&a, &target, &rng, &decision);
    CHECK(a.state == RVN_AI_BLOCK && decision.action == RVN_AI_ACT_BLOCK && a.block_ticks == 1);
    rvn_ai_step(&a, &target, &rng, &decision);
    CHECK(a.state == RVN_AI_BLOCK && a.block_ticks == 2);
    a.hp = a.max_hp / 5;
    rvn_ai_step(&a, &target, &rng, &decision);
    CHECK(a.state == RVN_AI_FLEE && decision.action == RVN_AI_ACT_FLEE &&
          decision.move_dx < 0 && a.block_ticks == 0);
    struct rvn_ai_target visible_target = target;
    target.x = -50;
    target.y = 0;
    target.has_los = 0;
    target.noise_level = 0;
    CHECK(rvn_ai_can_detect(&a, &target) == 0);
    rvn_ai_step(&a, &target, &rng, &decision);
    CHECK(decision.action == RVN_AI_ACT_FLEE && decision.move_dx < 0);
    a.has_last_seen = 1;
    a.alert_ticks = 1;
    a.flee_ticks = 0;
    for (int tick = 0; tick < 2; ++tick) {
        rvn_ai_step(&a, NULL, &rng, &decision);
    }
    CHECK(a.alert_ticks == 0 && a.has_last_seen == 0 && a.flee_ticks == 0);
    CHECK(a.state == RVN_AI_PATROL || a.state == RVN_AI_IDLE);
    target = visible_target;
    a.hp = 0;
    rvn_ai_step(&a, &target, &rng, &decision);
    CHECK(a.state == RVN_AI_DEAD && decision.action == RVN_AI_ACT_NONE);

    rvn_ai_agent_init(&a, &stalker, 0, 0, 0, 100);
    b = a;
    rvn_rng_seed(&rng, 123);
    rvn_rng_seed(&replay_rng, 123);
    for (int tick = 0; tick < 120; ++tick) {
        target.x = tick % 20 < 10 ? 100 : 20;
        target.is_attacking = tick % 7 == 0;
        rvn_ai_step(&a, &target, &rng, &decision);
        rvn_ai_step(&b, &target, &replay_rng, &replay);
        CHECK(decision.action == replay.action && decision.move_dx == replay.move_dx &&
              decision.move_dy == replay.move_dy && decision.desired_facing == replay.desired_facing);
    }
    CHECK(rvn_ai_digest(&a) == rvn_ai_digest(&b));
}

static void run_owner_walkmap(const struct rvn_ai_profile *prof,
                              const struct rvn_walkmap *wm,
                              int32_t sx, int32_t sy, int32_t sz,
                              uint64_t *out_digest, int32_t *out_x, int32_t *out_y)
{
    struct rvn_ai_agent ag;
    struct rvn_walker wk;
    struct rvn_rng rng;
    struct rvn_ai_decision dec;
    struct rvn_ai_target tgt = {
        .x = sx + 96, .y = sy + 32, .z = sz,
        .has_los = 1, .light_level = 60, .is_alive = 1,
    };
    int reached_melee = 0;

    rvn_rng_seed(&rng, 77);
    rvn_ai_agent_init(&ag, prof, sx, sy, sz, 100);
    ag.facing = 2;
    CHECK(rvn_walker_spawn_z(&wk, wm, sx, sy, sz,
                             RVN_WALK_DEFAULT_STEP_UP,
                             RVN_WALK_DEFAULT_STEP_DOWN) == RVN_WALK_OK);
    for (int tick = 0; tick < 120; ++tick) {
        rvn_ai_step(&ag, &tgt, &rng, &dec);
        reached_melee |= dec.action == RVN_AI_ACT_MELEE;
        if (dec.action == RVN_AI_ACT_MOVE) {
            CHECK(rvn_walker_step(&wk, wm, dec.move_dx * 4,
                                  dec.move_dy * 4) == RVN_WALK_OK);
            ag.x = wk.x;
            ag.y = wk.y;
            ag.z = wk.z;
        }
    }
    CHECK(wk.x != sx || wk.y != sy || reached_melee);
    *out_digest = rvn_ai_digest(&ag);
    *out_x = wk.x;
    *out_y = wk.y;
}

static void owner_gate(const char *root)
{
    struct rvn_vfs vfs = {0};
    uint8_t *buf = NULL;
    size_t len;
    uint32_t count1 = 0, count2 = 0;
    uint64_t hash1, hash2;
    struct rvn_ai_profile prof;
    struct rvn_catalog cat = {0};
    struct rvn_world world = {0};
    struct rvn_walkmap wm = {0};
    struct rvn_walker probe;
    int32_t sx = 0, sy = 0, sz = 0;
    int32_t fx1, fy1, fx2, fy2;
    uint64_t digest1, digest2;
    int found = 0;

    CHECK(rvn_vfs_mount_zip_under(&vfs, root, "imagery.rvi") == RVN_VFS_OK);
    CHECK(rvn_vfs_read(&vfs, "char.def", 4u * 1024u * 1024u, &buf, &len) == RVN_VFS_OK);
    CHECK(rvn_ai_count_char_def_profiles(buf, len, &count1, &hash1) == 0 && count1 >= 50);
    CHECK(rvn_ai_count_char_def_profiles(buf, len, &count2, &hash2) == 0);
    CHECK(count2 == count1 && hash2 == hash1);
    CHECK(rvn_ai_profile_parse_char_def(buf, len, NULL, &prof) == 0);
    free(buf);
    rvn_vfs_destroy(&vfs);

    CHECK(rvn_catalog_load_dir(root, &cat) == RVN_CATALOG_OK);
    CHECK(rvn_world_load_dir(root, 0, &world) == RVN_WORLD_OK);
    CHECK(rvn_walkmap_build_dir(root, &world, &cat, &wm) == RVN_WALK_OK);
    for (size_t i = 0; i < cat.location_count; ++i) {
        if (cat.locations[i].level != 0)
            continue;
        sx = cat.locations[i].x;
        sy = cat.locations[i].y;
        sz = cat.locations[i].z;
        if (rvn_walker_spawn_z(&probe, &wm, sx, sy, sz,
                               RVN_WALK_DEFAULT_STEP_UP,
                               RVN_WALK_DEFAULT_STEP_DOWN) == RVN_WALK_OK) {
            found = 1;
            break;
        }
    }
    CHECK(found);

    run_owner_walkmap(&prof, &wm, sx, sy, sz, &digest1, &fx1, &fy1);
    run_owner_walkmap(&prof, &wm, sx, sy, sz, &digest2, &fx2, &fy2);
    CHECK(digest1 == digest2 && fx1 == fx2 && fy1 == fy2);
    rvn_walkmap_free(&wm);
    rvn_world_free(&world);
    rvn_catalog_free(&cat);
}

int main(int argc, char **argv)
{
    synthetic_perception_and_states();
    const char *owner = argc > 1 ? argv[1] : getenv("RVN_OWNER_DIR");
    if (owner && *owner)
        owner_gate(owner);
    return EXIT_SUCCESS;
}
