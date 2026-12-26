/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/item.h"
#include "core/core.h"
#include "vfs/vfs.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(EXIT_FAILURE); \
} } while (0)

#define BLOCK(cls, stats, rows) "CLASS " cls "\nBEGIN\nSTATS\nBEGIN\n" stats \
    "\nEND\nTYPES\nBEGIN\n" rows "\nEND\nEND\n"
#define ITEM(cls, name, tid) BLOCK(cls, "Val VAL 0", "\"" name "\" \"fixture\" " tid " {1} {}")

static const char class_def[] =
    BLOCK("WEAPON", "EqSlot EQSL 3\nType TYPE 0\nDamage DMG 6\nMinStr MSTR 10",
          "\"Oak Blade\" \"oak.i3d\" 0x10010001 {3, 2, 10, 10} {}\n"
          "\"Ash Blade\" \"ash.i3d\" 0x10010002 {3, 2, 6, 10} {}")
    BLOCK("ARMOR", "EqSlot EQSL 4", "\"Wool Coat\" \"wool.i3d\" 0x10020001 {4} {}")
    BLOCK("TALISMAN", "Code CODE 0\nValue VAL 23", "\"Tin Token\" \"tin.i2d\" 0x10030001 {65} {}")
    BLOCK("FOOD", "Poison PSN 0\nVal VAL 0",
          "\"Oat Wafer\" \"fixture\" 0x10040001 {5, 0} {}")
    BLOCK("POTION", "Health HLTH 25\nMana MANA 15\nFatigue FATG 10\nCure CURE 1\nVal VAL 40\nSale STYP 2",
          "\"Mint Tonic\" \"mint.i2d\" 0x10050001 {25, 15, 10, 1, 40, 2} {}\n"
          "\"Bitter Vial\" \"vial_fixture\" 0x10050002 {-20, 0, 0, 0, 10, 2} {}")
    ITEM("CONTAINER", "Pine Crate", "0x10060001")
    ITEM("INVCONTAINER", "Felt Pouch", "0x10070001")
    BLOCK("LIGHTSOURCE", "EqSlot EQSL 6\nVal VAL 0",
          "\"Wax Stub\" \"wax_fixture\" 0x10080001 {6, 0} {}")
    BLOCK("TOOL", "Pick PICK 15\nVal VAL 50", "\"Copper Pick\" \"pick.i2d\" 0x10090001 {15, 50} {}")
    ITEM("MONEY", "Tin Penny", "0x100a0001")
    ITEM("KEY", "Pewter Key", "0x100b0001")
    ITEM("SCROLL", "Paper Strip", "0x100c0001")
    BLOCK("AMMO", "Stack STCK 1\nVal VAL 0",
          "\"Cork Bolt\" \"bolt.i2d\" 0x100d0001 {1, 0} {}")
    BLOCK("RANGEDWEAPON", "EqSlot EQSL 3\nType TYPE 0",
          "\"Reed Bow\" \"fixture\" 0x100e0001 {3, 0} {}\n"
          "\"Oak CrossBow\" \"fixture\" 0x100e0002 {3, 0} {}\n"
          "\"Bolt Launcher\" \"fixture\" 0x100e0003 {3, 7} {}");

static const char weapon_def[] =
    "WEAPON \"Oak Blade\"\nBEGIN\nBASICMODS 3, 2, 18, 0, 3, 120, 4, 14\n"
    "DESCRIPTION OKBLD\nEND\n";
static const char armor_def[] =
    "ARMOR \"WOOL COAT\"\nBEGIN\nBASICMODS 4, 7, 0, 1, 2, 80, 12, 11\n"
    "DESCRIPTION WLCT\nEND\n";

static int swing_once(const struct rvn_combatant *att_tmpl, struct rvn_combatant *target)
{
    struct rvn_combatant actors[2] = {*att_tmpl, *target};
    actors[0].attack_mod = 50;
    actors[0].x = 0;
    actors[0].y = 0;
    actors[0].facing = RVN_FACE_S;
    actors[0].state = RVN_COMBAT_IDLE;
    actors[1].x = 0;
    actors[1].y = 24;
    actors[1].is_player = 0;
    actors[1].hp = actors[1].max_hp = 200;

    struct rvn_rng rng;
    rvn_rng_seed(&rng, 42);
    rvn_combat_start_attack(&actors[0], NULL, 1, 24);
    for (int tick = 0; tick < 4; ++tick)
        rvn_combat_step(actors, 2, NULL, NULL, &rng, 0);

    target->poison_ticks = actors[1].poison_ticks;
    return 200 - actors[1].hp;
}

static void synthetic_catalog_and_equip(struct rvn_item_catalog *cat)
{
    CHECK(rvn_item_catalog_load_class_buf(cat, (const uint8_t *)class_def, sizeof class_def - 1) == 0);
    CHECK(rvn_item_catalog_apply_weapon_buf(cat, (const uint8_t *)weapon_def, sizeof weapon_def - 1) == 0);
    CHECK(rvn_item_catalog_apply_armor_buf(cat, (const uint8_t *)armor_def, sizeof armor_def - 1) == 0);
    CHECK(cat->count == 18);
    const struct rvn_item_def *token = rvn_item_catalog_find_name(cat, "Tin Token");
    CHECK(token && token->talisman_code == 65 && token->value == 23);
    CHECK(token && token->stack_limit == 99);
    const struct rvn_item_def *bolt = rvn_item_catalog_find_name(cat, "Cork Bolt");
    CHECK(bolt && bolt->stack_limit == 1);
    const uint64_t digest = rvn_item_catalog_digest(cat);
    CHECK(rvn_item_catalog_digest(cat) == digest);
    static const char malformed_weapon_def[] =
        "WEAPON \"Ash Blade\"\nBEGIN\nBASICMODS 3, 2, 99, 0, 0, 500, 10, 10\nEND\n"
        "WEAPON \"Oak Blade\"\nBEGIN\nBASICMODS 1, 2\nEND\n";
    CHECK(rvn_item_catalog_apply_weapon_buf(cat, (const uint8_t *)malformed_weapon_def,
                                           sizeof malformed_weapon_def - 1) == -1);
    CHECK(rvn_item_catalog_digest(cat) == digest);

    static const char duplicate_type_class_def[] =
        BLOCK("WEAPON", "EqSlot EQSL 3\nType TYPE 0\nMinStr MSTR 10",
              "\"Oak Blade\" \"oak.i3d\" 0x10010001 {3, 2, 10} {}\n"
              "\"Ash Blade\" \"ash.i3d\" 0x10010001 {3, 2, 10} {}");
    CHECK(rvn_item_catalog_load_class_buf(cat, (const uint8_t *)duplicate_type_class_def,
                                         sizeof duplicate_type_class_def - 1) == -1);
    CHECK(rvn_item_catalog_digest(cat) == digest);

    const struct rvn_item_def *oak = rvn_item_catalog_find_name(cat, "Oak Blade");
    const struct rvn_item_def *ash = rvn_item_catalog_find_name(cat, "Ash Blade");
    const struct rvn_item_def *coat = rvn_item_catalog_find_name(cat, "Wool Coat");
    const struct rvn_item_def *wax = rvn_item_catalog_find_name(cat, "Wax Stub");
    CHECK(oak && ash && coat);
    CHECK(wax && wax->eq_slot == 6);
    CHECK(ash->eq_slot == 3 && ash->weapon_type == 2 &&
          ash->damage == 6 && ash->min_strength == 10);
    struct rvn_inventory inv;
    struct rvn_char_sheet sheet = {0};
    struct rvn_class_rules cls = {.allowed_weapons = RVN_WM_SWORD};
    struct rvn_combatant comb;
    rvn_combatant_init(&comb, NULL, NULL, "Hero", 1, 1);
    comb.armor_prot = 5;
    comb.hp = comb.max_hp = 200;
    rvn_inv_init(&inv, 0);
    CHECK(rvn_inv_add(&inv, cat, oak->type_id, 1) == 0);
    CHECK(rvn_inv_add(&inv, cat, coat->type_id, 1) == 0);
    CHECK(rvn_inv_add(&inv, cat, wax->type_id, 1) == 0);
    CHECK(rvn_inv_equip(&inv, cat, oak->type_id, &sheet, &cls, &comb) == -1);
    CHECK(rvn_inv_equip(&inv, cat, coat->type_id, &sheet, &cls, &comb) == -1);
    sheet.stats[0] = 18;
    sheet.stats[1] = 18;
    cls.allowed_weapons = 1u << 7;
    CHECK(rvn_inv_equip(&inv, cat, oak->type_id, &sheet, &cls, &comb) == -1);
    cls.allowed_weapons = RVN_WM_SWORD;
    const uint64_t before_equip = rvn_inv_digest(&inv);
    CHECK(rvn_inv_equip(&inv, cat, oak->type_id, NULL, &cls, &comb) == -1);
    CHECK(rvn_inv_equip(&inv, cat, oak->type_id, &sheet, NULL, &comb) == -1);
    CHECK(rvn_inv_equip(&inv, cat, oak->type_id, &sheet, &cls, NULL) == -1);
    CHECK(rvn_inv_digest(&inv) == before_equip);
    CHECK(rvn_inv_equip(&inv, cat, oak->type_id, &sheet, &cls, &comb) == 0);
    CHECK(rvn_inv_equip(&inv, cat, coat->type_id, &sheet, &cls, &comb) == 0);
    CHECK(comb.weapon_mask == RVN_WM_SWORD && comb.armor_prot == 12 &&
          comb.weapon_damage == 18 && comb.weapon_damage_mod == 4 &&
          comb.weapon_poison == 3 && comb.poison_resist == 1);
    CHECK(rvn_inv_equip(&inv, cat, wax->type_id, &sheet, &cls, &comb) == 0);
    CHECK(comb.armor_prot == 12);
    CHECK(rvn_inv_equipped_imagery(&inv, cat, 3) != NULL);

    struct rvn_combatant target;
    rvn_combatant_init(&target, NULL, NULL, "Target", 1, 1);
    const int oak_damage = swing_once(&comb, &target);
    CHECK(target.poison_ticks > 0);

    CHECK(rvn_inv_add(&inv, cat, ash->type_id, 1) == 0);
    while (inv.bag_count < RVN_INV_CAP) {
        const size_t slot = inv.bag_count++;
        inv.bag[slot] = (struct rvn_item_stack){UINT32_MAX - (uint32_t)slot, 1};
    }
    const uint64_t full = rvn_inv_digest(&inv);
    CHECK(rvn_inv_unequip(&inv, cat, 3, &comb) == -1 && rvn_inv_digest(&inv) == full);
    CHECK(rvn_inv_equip(&inv, cat, ash->type_id, &sheet, &cls, &comb) == 0);
    CHECK(inv.equipped_valid[3] && inv.equipped[3].type_id == ash->type_id);
    CHECK(comb.weapon_damage == 6 && comb.weapon_damage_mod == 0 &&
          comb.weapon_poison == 0);
    target.poison_ticks = 0;
    CHECK(oak_damage > swing_once(&comb, &target));
    CHECK(inv.bag_count == RVN_INV_CAP && rvn_inv_remove(&inv, oak->type_id, 1) == 0);
    CHECK(rvn_inv_unequip(&inv, cat, 3, NULL) == -1);
    CHECK(rvn_inv_unequip(&inv, cat, 3, &comb) == 0);
    CHECK(rvn_inv_remove(&inv, ash->type_id, 1) == 0);
    CHECK(rvn_inv_unequip(&inv, cat, 4, &comb) == 0);
    CHECK(comb.weapon_damage == 0 && comb.weapon_damage_mod == 0 &&
          comb.weapon_poison == 0 && comb.armor_prot == 5 &&
          comb.poison_resist == 0 && comb.weapon_mask == RVN_WM_HAND);

    const uint16_t ranged_masks[] = {RVN_WM_BOW, RVN_WM_CROSSBOW, RVN_WM_CROSSBOW};
    rvn_inv_init(&inv, 0);
    for (uint32_t i = 0; i < sizeof ranged_masks / sizeof ranged_masks[0]; ++i) {
        const uint32_t type_id = 0x100e0001u + i;
        cls.allowed_weapons = ranged_masks[i];
        CHECK(rvn_inv_add(&inv, cat, type_id, 1) == 0);
        CHECK(rvn_inv_equip(&inv, cat, type_id, &sheet, &cls, &comb) == 0);
        CHECK(comb.weapon_mask == ranged_masks[i]);
    }
}

static void synthetic_interactions(const struct rvn_item_catalog *cat)
{
    const struct rvn_item_def *tonic = rvn_item_catalog_find_name(cat, "Mint Tonic");
    const struct rvn_item_def *oak = rvn_item_catalog_find_name(cat, "Oak Blade");
    const struct rvn_item_def *key = rvn_item_catalog_find_name(cat, "Pewter Key");
    const struct rvn_item_def *pick = rvn_item_catalog_find_name(cat, "Copper Pick");
    CHECK(tonic && oak && key && pick);

    struct rvn_inventory inv, inv2;
    struct rvn_inventory *runs[] = {&inv, &inv2};
    for (size_t i = 0; i < sizeof runs / sizeof runs[0]; ++i) {
        struct rvn_inventory *bag = runs[i];
        struct rvn_combatant comb = {
            .hp = 10, .max_hp = 30, .mana = 5, .max_mana = 15,
            .stamina = 2, .max_stamina = 10,
        };
        struct rvn_char_sheet sheet = {.poison_ticks = 12};
        rvn_inv_init(bag, 200);
        CHECK(rvn_inv_add(bag, cat, tonic->type_id, 1) == 0);
        CHECK(rvn_inv_add(bag, cat, oak->type_id, 1) == 0);
        const struct rvn_item_def *wafer = rvn_item_catalog_find_name(cat, "Oat Wafer");
        CHECK(wafer);
        CHECK(rvn_inv_add(bag, cat, wafer->type_id, 1) == 0);
        CHECK(rvn_inv_use_consumable(bag, cat, wafer->type_id, &sheet, &comb) == 0);
        CHECK(sheet.poison_ticks == 17 && comb.poison_ticks == 5);
        CHECK(rvn_inv_use_consumable(bag, cat, tonic->type_id, &sheet, &comb) == 0);
        CHECK(comb.hp == 30 && comb.mana == 15 && comb.stamina == 10);
        CHECK(sheet.poison_ticks == 0 && comb.poison_ticks == 0);
        CHECK(rvn_inv_use_consumable(bag, cat, oak->type_id, &sheet, &comb) == -1);

        struct rvn_container box1 = {.locked = true, .required_key_type = key->type_id};
        struct rvn_container box2 = {.locked = true, .lock_difficulty = 25};
        CHECK(rvn_container_put(&box1, bag, cat, oak->type_id, 1) == -1);
        CHECK(rvn_container_take(&box1, bag, cat, oak->type_id, 1) == -1);
        CHECK(rvn_container_unlock(&box1, bag, cat, &sheet) == -1);
        CHECK(rvn_inv_add(bag, cat, key->type_id, 1) == 0);
        CHECK(rvn_container_unlock(&box1, bag, cat, &sheet) == 0);
        CHECK(rvn_container_put(&box1, bag, cat, oak->type_id, 1) == 0);
        CHECK(rvn_container_take(&box1, bag, cat, oak->type_id, 1) == 0);
        CHECK(rvn_inv_add(bag, cat, pick->type_id, 1) == 0);
        CHECK(rvn_container_unlock(&box2, bag, cat, &sheet) == -1);
        sheet.skills[10] = 10;
        CHECK(rvn_container_unlock(&box2, bag, cat, &sheet) == 0);
        CHECK(rvn_container_put(&box2, bag, cat, oak->type_id, 1) == 0);
        CHECK(rvn_container_take(&box2, bag, cat, oak->type_id, 1) == 0);

        struct rvn_shop shop = {.gold = 200, .buy_pct = 100, .sell_pct = 50, .sale_mask = UINT32_MAX, .stock = {{tonic->type_id, 10}}, .count = 1};
        const uint64_t gold = (uint64_t)bag->gold + shop.gold;
        CHECK(rvn_shop_sell(&shop, bag, cat, tonic->type_id, 1) == -1);
        CHECK(rvn_shop_buy(&shop, bag, cat, tonic->type_id, 1) == 0);
        CHECK((uint64_t)bag->gold + shop.gold == gold);
        CHECK(rvn_shop_buy(&shop, bag, cat, tonic->type_id, 10) == -1);
        CHECK(rvn_shop_buy(&shop, bag, cat, tonic->type_id, UINT32_MAX) == -1);
        shop.sale_mask = 1u;
        CHECK(rvn_shop_sell(&shop, bag, cat, tonic->type_id, 1) == -1);
        shop.sale_mask = 1u << 2;
        CHECK(rvn_shop_sell(&shop, bag, cat, tonic->type_id, 1) == 0);
        CHECK((uint64_t)bag->gold + shop.gold == gold);
    }
    CHECK(rvn_inv_digest(&inv) == rvn_inv_digest(&inv2));

    const struct rvn_item_def *vial = rvn_item_catalog_find_name(cat, "Bitter Vial");
    CHECK(vial);
    struct rvn_combatant doomed = {.hp = 15, .max_hp = 30};
    struct rvn_inventory dead_inv;
    rvn_inv_init(&dead_inv, 0);
    CHECK(rvn_inv_add(&dead_inv, cat, vial->type_id, 1) == 0);
    CHECK(rvn_inv_add(&dead_inv, cat, tonic->type_id, 1) == 0);
    CHECK(rvn_inv_use_consumable(&dead_inv, cat, vial->type_id, NULL, &doomed) == 0);
    CHECK(doomed.hp == 0 && doomed.state == RVN_COMBAT_DEAD &&
          strcmp(doomed.anim_state, "death") == 0);
    CHECK(rvn_inv_use_consumable(&dead_inv, cat, tonic->type_id, NULL, &doomed) == -1);
    struct rvn_char_sheet dead_sheet = {0};
    CHECK(rvn_inv_use_consumable(&dead_inv, cat, tonic->type_id, NULL, NULL) == -1);
    CHECK(rvn_inv_use_consumable(&dead_inv, cat, tonic->type_id, &dead_sheet, NULL) == -1);
    CHECK(rvn_inv_remove(&dead_inv, tonic->type_id, 1) == 0);
}

static void owner_gate(const char *root)
{
    struct rvn_vfs vfs;
    struct rvn_item_catalog cat, cat2;
    const struct rvn_item_def *w = NULL, *arm = NULL, *affordable = NULL;
    size_t weapons = 0, armors = 0, talismans = 0;

    rvn_vfs_init(&vfs);
    rvn_item_catalog_init(&cat);
    rvn_item_catalog_init(&cat2);
    CHECK(rvn_vfs_mount_zip_under(&vfs, root, "imagery.rvi") == RVN_VFS_OK);
    CHECK(rvn_item_catalog_load_vfs(&cat, &vfs) == 0);
    CHECK(rvn_vfs_mount_zip_under(&vfs, root, "resources.rvr") == RVN_VFS_OK);
    struct rvn_prog_rules rules;
    struct rvn_spell_catalog spells = {0};
    CHECK(rvn_prog_rules_load_vfs(&vfs, "rules.def", &rules) == 0);
    CHECK(rvn_spell_catalog_load_vfs(&vfs, "spell.def", &spells) == 0);
    const struct rvn_class_rules *revenant = rvn_prog_find_class(&rules, "Revenant");
    struct rvn_char_sheet starter;
    rvn_char_sheet_init(&starter, &rules, "Revenant", 1);
    CHECK(revenant != NULL && starter.stats[0] >= 16 && starter.stats[1] >= 10);
    const struct { const char *name; int slot, min_str, min_con; } starter_items[] = {
        {"Short Sword", 4, 16, -1}, {"Red Cloth Shirt", 2, -1, -1},
        {"Brown Cloth Pants", 9, -1, -1}, {"Black Cloth Boots", 10, 14, 10}
    };
    struct rvn_inventory starter_inv;
    struct rvn_combatant starter_comb = {0};
    rvn_inv_init(&starter_inv, 0);
    for (size_t i = 0; i < sizeof starter_items / sizeof starter_items[0]; ++i) {
        const struct rvn_item_def *def = rvn_item_catalog_find_name(&cat, starter_items[i].name);
        CHECK(def != NULL && def->eq_slot == starter_items[i].slot);
        if (starter_items[i].min_str >= 0) CHECK(def->min_strength == starter_items[i].min_str);
        if (starter_items[i].min_con >= 0) CHECK(def->min_constitution == starter_items[i].min_con);
        CHECK(rvn_inv_add(&starter_inv, &cat, def->type_id, 1) == 0);
        CHECK(rvn_inv_equip(&starter_inv, &cat, def->type_id, &starter, revenant, &starter_comb) == 0);
        CHECK(starter_inv.equipped_valid[def->eq_slot]);
    }
    const struct { const char *code, *name; } named_spells[] = {
        {"L", "Poison"}, {"B", "Nourish"}, {"E", "Might"}, {"BE", "Fist Mastery"}
    };
    for (size_t i = 0; i < sizeof named_spells / sizeof named_spells[0]; ++i) {
        int32_t idx = rvn_spell_resolve_talismans(&spells, named_spells[i].code, INT32_MAX);
        CHECK(idx >= 0 && (uint32_t)idx < spells.variant_count);
        const struct rvn_spell_variant *variant = &spells.variants[idx];
        CHECK(variant->spell_idx >= 0 && (uint32_t)variant->spell_idx < spells.spell_count);
        CHECK(strcmp(spells.spells[variant->spell_idx].name, named_spells[i].name) == 0);
        CHECK(rvn_spell_resolve_talismans(&spells, named_spells[i].code, variant->req_skill) == idx);
    }
    for (char code = 'A'; code <= 'L'; ++code) {
        int found = 0;
        for (uint32_t i = 0; i < spells.variant_count; ++i) {
            const struct rvn_spell_variant *variant = &spells.variants[i];
            if (strchr(variant->talismans, code) != NULL &&
                rvn_spell_resolve_talismans(&spells, variant->talismans, variant->req_skill) >= 0) {
                found = 1;
                break;
            }
        }
        CHECK(found);
    }
    rvn_spell_catalog_free(&spells);
    for (size_t i = 0; i < cat.count; ++i) {
        const struct rvn_item_def *def = &cat.items[i];
        if (def->item_class == RVN_ITEM_WEAPON) {
            ++weapons;
            if (w == NULL && def->eq_slot >= 0 && def->eq_slot < RVN_EQ_SLOTS)
                w = def;
        } else if (def->item_class == RVN_ITEM_ARMOR) {
            ++armors;
        } else if (def->item_class == RVN_ITEM_TALISMAN) {
            ++talismans;
        }
        if (affordable == NULL && def->value > 0 && def->value < 10000)
            affordable = def;
    }
    CHECK(weapons >= 20 && armors >= 40 && talismans >= 10);
    CHECK(rvn_item_catalog_load_vfs(&cat2, &vfs) == 0);
    CHECK(rvn_item_catalog_digest(&cat) == rvn_item_catalog_digest(&cat2));
    CHECK(w != NULL);
    for (size_t i = 0; i < cat.count; ++i) {
        const struct rvn_item_def *def = &cat.items[i];
        if (def->item_class == RVN_ITEM_ARMOR && def->eq_slot >= 0 &&
            def->eq_slot < RVN_EQ_SLOTS && def->protection > 0 &&
            def->eq_slot != w->eq_slot) {
            arm = def;
            break;
        }
    }
    CHECK(arm != NULL);

    struct rvn_inventory inv;
    const struct rvn_char_sheet sheet = {.stats = {30, 30, 30, 30, 30, 30}};
    const struct rvn_class_rules cls = {.allowed_weapons = 0xFFFFu};
    struct rvn_combatant comb = {.hp = 100, .max_hp = 100};
    rvn_inv_init(&inv, 10000);
    CHECK(rvn_inv_add(&inv, &cat, w->type_id, 1) == 0);
    CHECK(rvn_inv_add(&inv, &cat, arm->type_id, 1) == 0);
    CHECK(rvn_inv_equip(&inv, &cat, w->type_id, &sheet, &cls, &comb) == 0);
    CHECK(rvn_inv_equip(&inv, &cat, arm->type_id, &sheet, &cls, &comb) == 0);
    CHECK(comb.armor_prot >= arm->protection);
    CHECK(rvn_inv_equipped_imagery(&inv, &cat, (uint8_t)w->eq_slot) != NULL);
    CHECK(rvn_inv_equipped_imagery(&inv, &cat, (uint8_t)arm->eq_slot) != NULL);

    struct rvn_container box = {0};
    struct rvn_shop shop = {.gold = 10000, .buy_pct = 100, .sell_pct = 50, .sale_mask = 0};
    const uint64_t gold = (uint64_t)inv.gold + shop.gold;
    CHECK(affordable != NULL);
    const uint32_t type_id = affordable->type_id;
    CHECK(rvn_inv_add(&inv, &cat, type_id, 1) == 0);
    CHECK(rvn_container_put(&box, &inv, &cat, type_id, 1) == 0);
    CHECK((uint64_t)inv.gold + shop.gold == gold);
    CHECK(rvn_container_take(&box, &inv, &cat, type_id, 1) == 0);
    CHECK((uint64_t)inv.gold + shop.gold == gold);
    CHECK(rvn_shop_sell(&shop, &inv, &cat, type_id, 1) == 0);
    CHECK((uint64_t)inv.gold + shop.gold == gold);
    CHECK(rvn_shop_buy(&shop, &inv, &cat, type_id, 1) == 0);
    CHECK((uint64_t)inv.gold + shop.gold == gold);

    rvn_item_catalog_free(&cat2);
    rvn_item_catalog_free(&cat);
    rvn_vfs_destroy(&vfs);
}

int main(int argc, char **argv)
{
    struct rvn_item_catalog cat;
    rvn_item_catalog_init(&cat);
    synthetic_catalog_and_equip(&cat);
    synthetic_interactions(&cat);
    rvn_item_catalog_free(&cat);
    const char *owner = getenv("RVN_OWNER_DIR");
    if ((owner == NULL || *owner == '\0') && argc > 1)
        owner = argv[1];
    if (owner != NULL && *owner != '\0')
        owner_gate(owner);
    return EXIT_SUCCESS;
}
