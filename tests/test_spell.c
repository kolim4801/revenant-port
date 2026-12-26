/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/spell.h"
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

static const uint8_t spell_text[] =
    "#define DT_BURN 7\n#define DT_POISON 9\n#define TP_BASIC 3\n"
    "SPELL \"Bolt\"\nBEGIN\nDAMAGETYPE DT_BURN\n"
    "DESCRIPTION \"Hurls a bolt of flame\"\nSTATLINE \"Fire damage\"\n"
    "VARIANT \"Fire Flash\", TP_BASIC, \"LI\", \"\", 10, 5, 15, 20, 1, 0, 0, 0\n"
    "CONTROLDATA\nBEGIN\nPATTERN \"circle\"\nRADIUS 4\nHITTARGET\nFOLLOW\n"
    "IMAGERY \"magic\\fireflash.i3d\"\nDURATION 45\nPOS 10 -5 24\nONCASTER\nATTACH\nPLAY \"fire\"\n"
    "WAIT 12\nRANGEDAMAGE 7 9\nATTACHMULTIPLE \"lhand\" \"rhand\"\nEND\n"
    "VARIANT \"Surge\", TP_BASIC, \"LIJ\", \"\", 25, 8, 40, 50, 4, 0, 0, 0\n"
    "END\n"
    "SPELL \"Venom\"\nBEGIN\nDAMAGETYPE DT_POISON\nPOISONCHANCE 100\n"
    "VARIANT \"Venom\", TP_BASIC, \"J\", \"\", 10, 5, 5, 5, 1, 0, 0, 18\n"
    "END\n";

#define STAT_TABLE(name, value) "STATLEVEL \"" name "\"\nBEGIN\nENTRY 12 " value "\nEND\n"
static const uint8_t rules_text[] =
    "TOHITDAMAGE\nBEGIN\nENTRY 0 100\nEND\n"
    STAT_TABLE("Strength", "9") STAT_TABLE("Constitution", "20")
    STAT_TABLE("Agility", "6") STAT_TABLE("Reflexes", "8")
    STAT_TABLE("Luck", "2") STAT_TABLE("Mind", "40")
    "CLASS \"Revenant\"\nBEGIN\nWEAPONS 1 | 2\nEND\n"
    "CLASS \"Shaman\"\nBEGIN\nWEAPONS 4 | 8\nEND\n";
#undef STAT_TABLE

static int32_t duel(const struct rvn_spell_catalog *cat, uint32_t idx,
                    struct rvn_char_sheet sheet, uint64_t seed, int32_t hp)
{
    const struct rvn_spell_variant *v = &cat->variants[idx];
    struct rvn_combatant caster = {.hp = 100, .mana = v->mana_cost};
    struct rvn_combatant target = {.hp = hp};
    struct rvn_rng rng;
    int32_t damage = 0;
    uint64_t digest = rvn_char_sheet_digest(&sheet);
    rvn_rng_seed(&rng, seed);

    CHECK(rvn_spell_cast(&caster, &sheet, &target, NULL, cat, idx, NULL, &rng, &damage) == 0);
    CHECK(damage > 0 && target.hp == (damage >= hp ? 0 : hp - damage));
    CHECK(target.state == (target.hp ? RVN_COMBAT_IDLE : RVN_COMBAT_DEAD));
    CHECK(caster.mana == 0);
    CHECK(sheet.spell_cooldown == (v->wait_ticks > 0 ? (uint32_t)v->wait_ticks : 10u));
    CHECK(rvn_char_sheet_digest(&sheet) != digest);
    digest = rvn_char_sheet_digest(&sheet);
    caster.mana = v->mana_cost;
    target = (struct rvn_combatant){.hp = hp};
    CHECK(rvn_spell_cast(&caster, &sheet, &target, NULL, cat, idx, NULL, &rng, NULL) == -1);
    CHECK(caster.mana == v->mana_cost && target.hp == hp);
    CHECK(rvn_char_sheet_digest(&sheet) == digest);
    for (uint32_t remaining = sheet.spell_cooldown; remaining > 0; --remaining) {
        rvn_char_sheet_tick(&sheet, &caster);
        CHECK(sheet.spell_cooldown == remaining - 1);
    }
    CHECK(rvn_spell_cast(&caster, &sheet, &target, NULL, cat, idx, NULL, &rng, NULL) == 0);
    return damage;
}

static void synthetic(void)
{
    struct rvn_spell_catalog cat = {0}, copy = {0};
    static const uint8_t bad[] = "SPELL \"Incomplete\"\nBEGIN\n";
    CHECK(rvn_spell_catalog_load_buf(NULL, 0, &cat) == -1);
    CHECK(rvn_spell_catalog_load_buf(spell_text, sizeof spell_text - 1, NULL) == -1);
    CHECK(rvn_spell_catalog_load_buf(bad, sizeof bad - 1, &cat) == -1);
    CHECK(rvn_spell_catalog_load_buf(spell_text, sizeof spell_text - 1, &cat) == 0);
    CHECK(rvn_spell_catalog_load_buf(spell_text, sizeof spell_text - 1, &copy) == 0);
    CHECK(cat.spell_count == 2 && cat.variant_count == 3);
    CHECK(rvn_spell_catalog_hash(&cat) == rvn_spell_catalog_hash(&copy));
    CHECK(strcmp(cat.spells[0].description, "Hurls a bolt of flame") == 0 &&
          strcmp(cat.spells[0].statline, "Fire damage") == 0);
    copy.spells[0].description[0] = 'h';
    CHECK(rvn_spell_catalog_hash(&cat) != rvn_spell_catalog_hash(&copy));
    copy.spells[0].description[0] = cat.spells[0].description[0];
    copy.spells[0].statline[0] = 'f';
    CHECK(rvn_spell_catalog_hash(&cat) != rvn_spell_catalog_hash(&copy));
    copy.spells[0].statline[0] = cat.spells[0].statline[0];
    CHECK(cat.spells[0].damage_type == 7 && cat.variants[0].variant_type == 3);
    const struct rvn_spell_variant *fire_flash = &cat.variants[0];
    CHECK(strcmp(fire_flash->pattern, "circle") == 0 && fire_flash->radius == 4);
    CHECK(fire_flash->hit_target == 1 && fire_flash->follow == 1);
    CHECK(strcmp(fire_flash->imagery, "magic\\fireflash.i3d") == 0);
    CHECK(fire_flash->duration_ticks == 45u && fire_flash->pos_x == 10 && fire_flash->pos_y == -5 && fire_flash->pos_z == 24);
    CHECK(fire_flash->on_caster == 1u && fire_flash->attach == 1u && strcmp(fire_flash->play_sfx, "fire") == 0);
    CHECK(fire_flash->wait_delay == 12 && fire_flash->range_dmg_radius == 7 && fire_flash->range_dmg_ticks == 9);
    CHECK(fire_flash->attach_multiple == 1u && strcmp(fire_flash->attach_bone_a, "lhand") == 0 && strcmp(fire_flash->attach_bone_b, "rhand") == 0);
    CHECK(cat.variants[1].wait_delay == 0 && cat.variants[1].range_dmg_radius == 0 && cat.variants[1].range_dmg_ticks == 0 && !cat.variants[1].attach_bone_a[0] && !cat.variants[1].attach_bone_b[0]);
    copy.variants[0].wait_delay++;
    CHECK(rvn_spell_catalog_hash(&cat) != rvn_spell_catalog_hash(&copy));
    {
        char vfx_path[256];
        enum rvn_spell_vfx_mode mode = RVN_SPELL_VFX_NORMAL;
        CHECK(rvn_spell_resolve_vfx(&cat.spells[fire_flash->spell_idx], fire_flash, NULL, vfx_path, sizeof vfx_path, &mode) == 0);
        CHECK(strstr(vfx_path, "fireflash.i3d") != NULL && mode == RVN_SPELL_VFX_CASTER);
        CHECK(rvn_spell_resolve_vfx(NULL, NULL, "electric bolt", vfx_path, sizeof vfx_path, &mode) == 0 && mode == RVN_SPELL_VFX_BEAM && strcmp(vfx_path, "Imagery/Magic/newlightstrip.i3d") == 0);
        CHECK(rvn_spell_resolve_vfx(NULL, NULL, "napalm", vfx_path, sizeof vfx_path, &mode) == 0 && mode == RVN_SPELL_VFX_PROJECTILE && strcmp(vfx_path, "Imagery/Magic/fireball.i3d") == 0);
        CHECK(rvn_spell_resolve_vfx(NULL, NULL, "tornado", vfx_path, sizeof vfx_path, &mode) == 0 && strcmp(vfx_path, "Imagery/Magic/tornado.i3d") == 0);
        CHECK(rvn_spell_resolve_vfx(NULL, NULL, "funnel", vfx_path, sizeof vfx_path, &mode) == 0 && strcmp(vfx_path, "Imagery/Magic/funnel.i3d") == 0);
        CHECK(rvn_spell_resolve_vfx(NULL, NULL, "burn", vfx_path, sizeof vfx_path, &mode) == 0 && mode == RVN_SPELL_VFX_CASTER && strcmp(vfx_path, "Imagery/Magic/burnbabyburn.i3d") == 0);
        CHECK(rvn_spell_resolve_vfx(NULL, NULL, "gvortex", vfx_path, sizeof vfx_path, &mode) == 0 && mode == RVN_SPELL_VFX_NORMAL && strcmp(vfx_path, "Imagery/Magic/gvortex.I3D") == 0);
        CHECK(rvn_spell_resolve_vfx(NULL, NULL, "irisflare", vfx_path, sizeof vfx_path, &mode) == 0 && mode == RVN_SPELL_VFX_NORMAL && strcmp(vfx_path, "Imagery/Misc/irisflare.i3d") == 0);
        const struct rvn_spell_variant on_caster = {.on_caster = 1u};
        CHECK(rvn_spell_resolve_vfx(NULL, &on_caster, "napalm", vfx_path, sizeof vfx_path, &mode) == 0);
        CHECK(mode == RVN_SPELL_VFX_CASTER && strcmp(vfx_path, "Imagery/Magic/fireball.i3d") == 0);
        CHECK(rvn_spell_resolve_vfx(NULL, &on_caster, NULL, vfx_path, sizeof vfx_path, &mode) == 0);
        CHECK(mode == RVN_SPELL_VFX_CASTER && strcmp(vfx_path, "Imagery/Magic/fireflash.i3d") == 0);
        const struct {
            struct rvn_spell_variant variant;
            enum rvn_spell_vfx_mode mode;
            const char *path;
        } explicit_imagery[] = {
            {{.effect_name = "heal", .imagery = "magic\\heal.i3d"},
             RVN_SPELL_VFX_CASTER, "Imagery/magic/heal.i3d"},
            {{.effect_name = "StrikeEffect", .imagery = "magic\\heal.i3d"},
             RVN_SPELL_VFX_CASTER, "Imagery/magic/heal.i3d"},
            {{.effect_name = "StrikeEffect", .imagery = "magic\\fireball.i3d"},
             RVN_SPELL_VFX_PROJECTILE, "Imagery/magic/fireball.i3d"},
            {{.effect_name = "StrikeEffect", .imagery = "magic\\newlightstrip.i3d"},
             RVN_SPELL_VFX_BEAM, "Imagery/magic/newlightstrip.i3d"}
        };
        for (size_t i = 0; i < sizeof explicit_imagery / sizeof explicit_imagery[0]; ++i) {
            CHECK(rvn_spell_resolve_vfx(NULL, &explicit_imagery[i].variant, NULL,
                                        vfx_path, sizeof vfx_path, &mode) == 0);
            CHECK(mode == explicit_imagery[i].mode && strcmp(vfx_path, explicit_imagery[i].path) == 0);
        }
    }
    CHECK(rvn_spell_resolve_talismans(&cat, "LI", 1) == 0);
    CHECK(rvn_spell_resolve_talismans(&cat, "LIJ", 1) == -1);
    CHECK(rvn_spell_resolve_talismans(&cat, "LIJ", 4) == 1);
    CHECK(rvn_spell_resolve_talismans(&cat, "?", 4) == -1);

    struct rvn_prog_rules pr;
    struct rvn_char_sheet sheet;
    struct rvn_combatant actor = {0};
    CHECK(rvn_prog_rules_load_buf(rules_text, sizeof rules_text - 1, &pr) == 0);
    CHECK(pr.tohit_dmg_count == 1 && pr.tohit_dmg[0].dmg_pct == 100);
    CHECK(pr.class_count == 2);
    CHECK(rvn_prog_find_class(&pr, "Revenant") == &pr.classes[0]);
    CHECK(rvn_prog_find_class(&pr, "Shaman") == &pr.classes[1]);
    CHECK(pr.classes[0].allowed_weapons == 3 && pr.classes[1].allowed_weapons == 12);
    const int32_t mods[] = {9, 20, 6, 8, 2, 40};
    for (int i = 0; i < RVN_STAT_COUNT; ++i)
        CHECK(pr.has_stat_table[i] && rvn_prog_stat_mod(&pr, i, 12) == mods[i]);
    rvn_char_sheet_init(&sheet, &pr, "Revenant", 1);
    CHECK(sheet.xp == 0 && sheet.next_level_xp == 1000);
    rvn_char_sheet_apply_to_combatant(&sheet, &pr, NULL, &actor);
    CHECK(actor.max_hp == 30 && actor.max_mana == 35);
    CHECK(actor.attack_mod == 8 && actor.defense_mod == 10 && actor.strength_mod == 9);
    CHECK(rvn_char_sheet_add_xp(&sheet, 1000) == 1 && sheet.level == 2);
    struct rvn_char_sheet level_two;
    rvn_char_sheet_init(&level_two, &pr, "Revenant", 2);
    CHECK(level_two.xp == 1000 && level_two.next_level_xp == 3000);
    CHECK(level_two.xp == sheet.xp && level_two.next_level_xp == sheet.next_level_xp);
    CHECK(rvn_char_sheet_spend_stat(&sheet, 0, 1) == 0);
    CHECK(sheet.stats[0] == 13 && sheet.stat_points == 1);
    CHECK(rvn_char_sheet_spend_skill(&sheet, 2, 1) == 0);
    CHECK(sheet.skills[2] == 1 && sheet.skill_points == 4);

    const uint64_t seed = 2;
    int32_t damage = duel(&cat, 0, sheet, seed, 15);
    CHECK(damage == 19 && duel(&cat, 0, sheet, seed, 15) == damage);
    CHECK(duel(&cat, 0, sheet, seed + 1, 15) == 15);

    struct rvn_char_def resistant = {
        .name = "Resistant", .damage_mods = {[RVN_DT_BURN] = 100, [RVN_DT_POISON] = 100}
    };
    const struct rvn_char_catalog chars = {.chars = &resistant, .char_count = 1};
    struct rvn_combatant caster = {.hp = 100, .mana = fire_flash->mana_cost};
    struct rvn_combatant target = {.name = "Resistant", .hp = 100};
    CHECK(rvn_spell_cast(&caster, &sheet, &target, NULL, &cat, 0, &chars, NULL, &damage) == 0);
    CHECK(damage == 0 && target.hp == 100 && target.state == RVN_COMBAT_IDLE);

    struct rvn_char_sheet target_sheet = {0};
    int32_t venom = rvn_spell_resolve_talismans(&cat, "J", sheet.skills[2]);
    CHECK(venom == 2 && cat.spells[1].damage_type == RVN_DT_POISON);
    caster.mana = cat.variants[venom].mana_cost;
    sheet.spell_cooldown = 0;
    CHECK(rvn_spell_cast(&caster, &sheet, &target, &target_sheet, &cat,
                         (uint32_t)venom, &chars, NULL, &damage) == 0);
    CHECK(damage == 0 && target_sheet.poison_ticks == 0);

    target = (struct rvn_combatant){.hp = 100};
    caster.mana = cat.variants[venom].mana_cost;
    sheet.spell_cooldown = 0;
    CHECK(rvn_spell_cast(&caster, &sheet, &target, &target_sheet, &cat,
                         (uint32_t)venom, &chars, NULL, &damage) == 0);
    CHECK(damage == 5 && target_sheet.poison_ticks == 18);
    int32_t hp_after_cast = target.hp;
    for (int i = 0; i < 6; ++i)
        rvn_char_sheet_tick(&target_sheet, &target);
    CHECK(target.hp == hp_after_cast - 1);
    rvn_spell_catalog_free(&copy);
    rvn_spell_catalog_free(&cat);
}

static void beneficial_spells(void)
{
    struct rvn_spell_def spell = {.name = "Other", .damage_type = RVN_DT_BURN};
    struct rvn_spell_variant variant = {.spell_idx = 0, .min_dmg = 20, .max_dmg = 20};
    const struct rvn_spell_catalog cat = {.spells = &spell, .spell_count = 1,
                                          .variants = &variant, .variant_count = 1};
    struct rvn_combatant caster = {.hp = 40, .max_hp = 100, .mana = 10, .max_mana = 100};
    struct rvn_combatant target = {.name = "Resistant", .hp = 90, .max_hp = 100};
    struct rvn_char_sheet target_sheet = {.poison_ticks = 30};
    struct rvn_char_def resistant = {.name = "Resistant", .damage_mods = {[RVN_DT_BURN] = 100}};
    const struct rvn_char_catalog chars = {.chars = &resistant, .char_count = 1};
    int32_t damage = -1;

    strcpy(variant.name, "Heal");
    CHECK(rvn_spell_cast(&caster, NULL, &target, &target_sheet, &cat, 0, &chars, NULL, &damage) == 0);
    CHECK(target.hp == 100 && damage == 20);
    target.hp = 0;
    target.state = RVN_COMBAT_DEAD;
    variant.mana_cost = 3;
    int32_t mana_before_heal = caster.mana;
    CHECK(rvn_spell_cast(&caster, NULL, &target, NULL, &cat, 0, NULL, NULL, NULL) == -1);
    CHECK(target.hp == 0 && target.state == RVN_COMBAT_DEAD && caster.mana == mana_before_heal);
    target.state = RVN_COMBAT_IDLE;
    variant.mana_cost = 0;
    strcpy(variant.name, "CureP");
    target.hp = 50;
    CHECK(rvn_spell_cast(&caster, NULL, &target, &target_sheet, &cat, 0, &chars, NULL, &damage) == 0);
    CHECK(target.hp >= 50 && target_sheet.poison_ticks == 0 && damage == 0);
    strcpy(variant.name, "Blood Drain");
    CHECK(rvn_spell_cast(&caster, NULL, &target, NULL, &cat, 0, NULL, NULL, &damage) == 0);
    CHECK(damage == 20 && target.hp == 50 && caster.hp == 50);
    strcpy(variant.name, "Mana Drain");
    CHECK(rvn_spell_cast(&caster, NULL, &target, NULL, &cat, 0, NULL, NULL, &damage) == 0);
    CHECK(damage == 20 && target.hp == 30 && caster.mana == 20);
    variant.min_dmg = variant.max_dmg = 50;
    target.hp = 10;
    strcpy(variant.name, "Blood Drain");
    CHECK(rvn_spell_cast(&caster, NULL, &target, NULL, &cat, 0, NULL, NULL, &damage) == 0);
    CHECK(target.hp == 0 && caster.hp == 55);
    target.hp = 10;
    target.state = RVN_COMBAT_IDLE;
    strcpy(variant.name, "Mana Drain");
    CHECK(rvn_spell_cast(&caster, NULL, &target, NULL, &cat, 0, NULL, NULL, &damage) == 0);
    CHECK(target.hp == 0 && caster.mana == 25);
    variant.min_dmg = variant.max_dmg = 20;
    strcpy(variant.name, "Revive");
    target.hp = 0;
    target.state = RVN_COMBAT_DEAD;
    strcpy(target.anim_state, "death");
    CHECK(rvn_spell_cast(&caster, NULL, &target, NULL, &cat, 0, NULL, NULL, &damage) == 0);
    CHECK(target.hp == 20 && target.state == RVN_COMBAT_IDLE && strcmp(target.anim_state, "stand") == 0);
}

static void owner_gate(const char *root)
{
    struct rvn_vfs vfs;
    struct rvn_spell_catalog cat = {0};
    struct rvn_prog_rules pr;
    struct rvn_char_sheet sheet;
    rvn_vfs_init(&vfs);
    CHECK(rvn_vfs_mount_zip_under(&vfs, root, "resources.rvr") == RVN_VFS_OK);
    CHECK(rvn_spell_catalog_load_vfs(&vfs, "spell.def", &cat) == 0);
    CHECK(cat.spell_count >= 20 && cat.variant_count >= 30);
    uint64_t hash = rvn_spell_catalog_hash(&cat);
    CHECK(rvn_spell_catalog_load_vfs(&vfs, "spell.def", &cat) == 0);
    CHECK(rvn_spell_catalog_hash(&cat) == hash);
    CHECK(rvn_prog_rules_load_vfs(&vfs, "rules.def", &pr) == 0 && pr.class_count >= 4);
    for (int i = 0; i < RVN_STAT_COUNT; ++i)
        CHECK(pr.has_stat_table[i] == 1);

    uint32_t idx = 0;
    for (; idx < cat.variant_count; ++idx) {
        const struct rvn_spell_variant *v = &cat.variants[idx];
        if (v->mana_cost > 0 && v->max_dmg > 0 && v->req_skill >= 1 && v->talismans[0])
            break;
    }
    CHECK(idx < cat.variant_count);
    const struct rvn_spell_variant *v = &cat.variants[idx];
    CHECK(rvn_spell_resolve_talismans(&cat, v->talismans, v->req_skill - 1) == -1);
    CHECK(rvn_spell_resolve_talismans(&cat, v->talismans, v->req_skill) == (int32_t)idx);
    rvn_char_sheet_init(&sheet, &pr, pr.classes[0].name, 1);
    sheet.skills[2] = v->req_skill;
    int32_t damage = duel(&cat, idx, sheet, 2, INT32_MAX);
    CHECK(duel(&cat, idx, sheet, 2, INT32_MAX) == damage);

    struct rvn_vfs img_vfs;
    rvn_vfs_init(&img_vfs);
    CHECK(rvn_vfs_mount_zip_under(&img_vfs, root, "imagery.rvi") == RVN_VFS_OK);
    uint32_t imagery_count = 0;
    char path[256];
    enum rvn_spell_vfx_mode mode = RVN_SPELL_VFX_NORMAL;
    for (uint32_t vi = 0; vi < cat.variant_count; ++vi) {
        const struct rvn_spell_variant *vv = &cat.variants[vi];
        const struct rvn_spell_def *sd = &cat.spells[vv->spell_idx];
        if (vv->imagery[0]) ++imagery_count;
        CHECK(rvn_spell_resolve_vfx(sd, vv, NULL, path, sizeof path, &mode) == 0);
        struct rvn_vfs_entry_info info;
        CHECK(rvn_vfs_stat(&img_vfs, path, &info) == RVN_VFS_OK);
    }
    CHECK(imagery_count >= 15u);
    {
        const char *fallback_names[] = {
            "electric bolt", "napalm", "burn", "maelstrom", "poison",
            "comet", "appear", "gvortex", "irisflare"
        };
        for (size_t fn = 0; fn < sizeof fallback_names / sizeof fallback_names[0]; ++fn) {
            CHECK(rvn_spell_resolve_vfx(NULL, NULL, fallback_names[fn], path, sizeof path, &mode) == 0);
            struct rvn_vfs_entry_info info;
            CHECK(rvn_vfs_stat(&img_vfs, path, &info) == RVN_VFS_OK);
        }
    }
    rvn_vfs_destroy(&img_vfs);

    rvn_spell_catalog_free(&cat);
    rvn_vfs_destroy(&vfs);
}

int main(int argc, char **argv)
{
    synthetic();
    beneficial_spells();
    const char *owner = getenv("RVN_OWNER_DIR");
    if ((!owner || !*owner) && argc > 1)
        owner = argv[1];
    if (owner && *owner)
        owner_gate(owner);
    return EXIT_SUCCESS;
}
