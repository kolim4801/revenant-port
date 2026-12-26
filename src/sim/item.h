/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_ITEM_H
#define RVN_SIM_ITEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/core.h"
#include "vfs/vfs.h"
#include "sim/combat.h"
#include "sim/spell.h"

enum rvn_item_class {
    RVN_ITEM_UNKNOWN = 0,
    RVN_ITEM_WEAPON,
    RVN_ITEM_ARMOR,
    RVN_ITEM_TALISMAN,
    RVN_ITEM_FOOD,
    RVN_ITEM_POTION,
    RVN_ITEM_CONTAINER,
    RVN_ITEM_INVCONTAINER,
    RVN_ITEM_LIGHTSOURCE,
    RVN_ITEM_TOOL,
    RVN_ITEM_MONEY,
    RVN_ITEM_KEY,
    RVN_ITEM_SCROLL,
    RVN_ITEM_AMMO,
    RVN_ITEM_RANGEDWEAPON,
    RVN_ITEM_CLASS_COUNT
};

enum {
    RVN_EQ_SLOTS = 12,
    RVN_INV_CAP = 64
};

struct rvn_item_def {
    char name[64];
    char imagery[64];
    char desc_id[32];
    enum rvn_item_class item_class;
    uint32_t type_id;
    int32_t eq_slot;
    int32_t weapon_type;
    int32_t damage;
    int32_t protection;
    int32_t combining;
    int32_t poison;
    int32_t resist_poison;
    int32_t stealth;
    int32_t value;
    int32_t damage_type;
    int32_t damage_mod;
    int32_t min_strength;
    int32_t min_constitution;
    int32_t sale_type;
    int32_t swipe_full;
    int32_t heal_hp;
    int32_t heal_mana;
    int32_t heal_fatigue;
    int32_t cure_poison;
    int32_t fill;
    int32_t lum;
    int32_t color_r;
    int32_t color_g;
    int32_t color_b;
    int32_t duration;
    int32_t lockpick_skill;
    int32_t talisman_code;
    int32_t stack_limit;
    int32_t open_state;
    int32_t tflg;
    int32_t ammo_mtyp;
    bool has_basicmods;
};

struct rvn_item_catalog {
    struct rvn_item_def *items;
    size_t count;
    size_t cap;
};

struct rvn_item_stack {
    uint32_t type_id;
    uint32_t count;
};

struct rvn_inventory {
    struct rvn_item_stack bag[RVN_INV_CAP];
    size_t bag_count;
    bool equipped_valid[RVN_EQ_SLOTS];
    struct rvn_item_stack equipped[RVN_EQ_SLOTS];
    uint32_t gold;
    /* Gear deltas currently synced onto the combatant to preserve intrinsic base stats. */
    int32_t applied_armor_prot;
    int32_t applied_poison_resist;
    int32_t applied_weapon_damage;
    int32_t applied_weapon_damage_mod;
    int32_t applied_weapon_poison;
    int32_t applied_stealth;
};

struct rvn_container {
    bool locked;
    uint8_t lock_difficulty;
    uint32_t required_key_type;
    struct rvn_item_stack items[RVN_INV_CAP];
    size_t count;
    uint32_t gold;
};

struct rvn_shop {
    struct rvn_item_stack stock[RVN_INV_CAP];
    size_t count;
    uint32_t gold;
    uint16_t buy_pct;
    uint16_t sell_pct;
    uint32_t sale_mask;
};

/* Initialize an empty catalog before loading or lookup. */
void rvn_item_catalog_init(struct rvn_item_catalog *cat);
/* Release owned definitions and reset the catalog to empty. */
void rvn_item_catalog_free(struct rvn_item_catalog *cat);

/* Status functions return 0 on success or -1 on failure. */

/* Replace the catalog with base definitions from a length-delimited buffer. */
int rvn_item_catalog_load_class_buf(struct rvn_item_catalog *cat,
                                    const uint8_t *buf, size_t len);
/* Read and load base item definitions from the given VFS path. */
int rvn_item_catalog_load_class_vfs(struct rvn_item_catalog *cat,
                                    const struct rvn_vfs *vfs, const char *path);
/* Apply weapon attributes to catalog definitions from a buffer. */
int rvn_item_catalog_apply_weapon_buf(struct rvn_item_catalog *cat,
                                      const uint8_t *buf, size_t len);
/* Read and apply weapon attributes from the given VFS path. */
int rvn_item_catalog_apply_weapon_vfs(struct rvn_item_catalog *cat,
                                      const struct rvn_vfs *vfs, const char *path);
/* Apply armor attributes to catalog definitions from a buffer. */
int rvn_item_catalog_apply_armor_buf(struct rvn_item_catalog *cat,
                                     const uint8_t *buf, size_t len);
/* Read and apply armor attributes from the given VFS path. */
int rvn_item_catalog_apply_armor_vfs(struct rvn_item_catalog *cat,
                                     const struct rvn_vfs *vfs, const char *path);
/* Load the base definitions and weapon and armor attributes from the VFS. */
int rvn_item_catalog_load_vfs(struct rvn_item_catalog *cat, const struct rvn_vfs *vfs);
/* Return a borrowed definition by name, or NULL if absent. */
const struct rvn_item_def *rvn_item_catalog_find_name(const struct rvn_item_catalog *cat,
                                                     const char *name);
/* Return a borrowed definition by type ID, or NULL if absent. */
const struct rvn_item_def *rvn_item_catalog_find_type(const struct rvn_item_catalog *cat,
                                                     uint32_t type_id);
/* Append the catalog's deterministic representation to an initialized hash. */
void rvn_item_catalog_hash(const struct rvn_item_catalog *cat, struct rvn_hash *h);
/* Return the deterministic 64-bit FNV-1a catalog digest. */
uint64_t rvn_item_catalog_digest(const struct rvn_item_catalog *cat);

/* Clear the bag and equipment slots and set the starting gold. */
void rvn_inv_init(struct rvn_inventory *inv, uint32_t gold);
/* Add items to the bag subject to catalog stack limits and bag capacity. */
int rvn_inv_add(struct rvn_inventory *inv, const struct rvn_item_catalog *cat,
                uint32_t type_id, uint32_t count);
/* Remove the requested quantity of a type from the bag. */
int rvn_inv_remove(struct rvn_inventory *inv, uint32_t type_id, uint32_t count);
/* Equip one bag item subject to character and class requirements, then update combat stats. */
int rvn_inv_equip(struct rvn_inventory *inv, const struct rvn_item_catalog *cat,
                  uint32_t type_id, const struct rvn_char_sheet *sheet,
                  const struct rvn_class_rules *cls, struct rvn_combatant *comb);
void rvn_inv_sync_equipment(struct rvn_inventory *inv, const struct rvn_item_catalog *cat,
                            struct rvn_combatant *comb);
void rvn_inv_clear_applied(struct rvn_inventory *inv, struct rvn_combatant *comb);
/* Move equipped gear back into the bag and update combat stats. */
int rvn_inv_unequip(struct rvn_inventory *inv, const struct rvn_item_catalog *cat,
                    uint8_t eq_slot, struct rvn_combatant *comb);
/* Return the catalog-owned imagery for a slot, or NULL if unavailable. */
const char *rvn_inv_equipped_imagery(const struct rvn_inventory *inv,
                                     const struct rvn_item_catalog *cat, uint8_t eq_slot);
/* Consume one bag item and apply its effects to the character. */
int rvn_inv_use_consumable(struct rvn_inventory *inv, const struct rvn_item_catalog *cat,
                           uint32_t type_id, struct rvn_char_sheet *sheet,
                           struct rvn_combatant *comb);
/* Append the inventory's deterministic representation to an initialized hash. */
void rvn_inv_hash(const struct rvn_inventory *inv, struct rvn_hash *h);
/* Return the deterministic 64-bit FNV-1a inventory digest. */
uint64_t rvn_inv_digest(const struct rvn_inventory *inv);

/* Unlock the container if the inventory or character satisfies its lock requirements. */
int rvn_container_unlock(struct rvn_container *box, struct rvn_inventory *inv,
                          const struct rvn_item_catalog *cat,
                          const struct rvn_char_sheet *sheet);
/* Transfer the requested quantity from an unlocked container into the bag. */
int rvn_container_take(struct rvn_container *box, struct rvn_inventory *inv,
                        const struct rvn_item_catalog *cat, uint32_t type_id,
                        uint32_t count);
/* Transfer the requested quantity from the bag into an unlocked container. */
int rvn_container_put(struct rvn_container *box, struct rvn_inventory *inv,
                       const struct rvn_item_catalog *cat, uint32_t type_id,
                       uint32_t count);

/* Buy the requested quantity from shop stock and transfer the price in gold. */
int rvn_shop_buy(struct rvn_shop *shop, struct rvn_inventory *inv,
                 const struct rvn_item_catalog *cat, uint32_t type_id, uint32_t count);
/* Sell the requested quantity from the bag and transfer the proceeds in gold. */
int rvn_shop_sell(struct rvn_shop *shop, struct rvn_inventory *inv,
                  const struct rvn_item_catalog *cat, uint32_t type_id, uint32_t count);

#endif
