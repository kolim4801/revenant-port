/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/item.h"
#include "fmt/def.h"

#include <ctype.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static int fold_ascii(int c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }
static bool eq_ci(const char *a, const char *b)
{
    while (*a && fold_ascii(*a) == fold_ascii(*b)) { ++a; ++b; }
    return fold_ascii(*a) == fold_ascii(*b);
}
static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}
static bool parse_i32(const char *s, int32_t *out)
{
    char *end;
    long long n = strtoll(s, &end, 0);
    if (end == s || *end || n < INT32_MIN || n > INT32_MAX) return false;
    *out = (int32_t)n;
    return true;
}
static bool parse_u32(const char *s, uint32_t *out)
{
    char *end;
    unsigned long long n = strtoull(s, &end, 0);
    if (end == s || *end || strchr(s, '-') || n > UINT32_MAX) return false;
    *out = (uint32_t)n;
    return true;
}
static enum rvn_item_class parse_item_class(const char *s)
{
    static const char *const names[] = {
        "", "WEAPON", "ARMOR", "TALISMAN", "FOOD", "POTION", "CONTAINER",
        "INVCONTAINER", "LIGHTSOURCE", "TOOL", "MONEY", "KEY", "SCROLL",
        "AMMO", "RANGEDWEAPON"
    };
    for (unsigned i = 1; i < RVN_ITEM_CLASS_COUNT; ++i)
        if (eq_ci(s, names[i])) return (enum rvn_item_class)i;
    return RVN_ITEM_UNKNOWN;
}
static void apply_stat_code(struct rvn_item_def *item, const char *code, int32_t value)
{
#define STAT(code, member) { #code, offsetof(struct rvn_item_def, member) }
    static const struct { const char *code; size_t offset; } stats[] = {
        STAT(EQSL, eq_slot), STAT(TYPE, weapon_type), STAT(DMG, damage),
        STAT(PROT, protection), STAT(COMB, combining), STAT(PSN, poison),
        STAT(RPSN, resist_poison), STAT(STLH, stealth), STAT(VAL, value),
        STAT(DTYP, damage_type), STAT(DMOD, damage_mod), STAT(MSTR, min_strength),
        STAT(MCON, min_constitution), STAT(STYP, sale_type), STAT(SWFL, swipe_full),
        STAT(HLTH, heal_hp), STAT(MANA, heal_mana), STAT(FATG, heal_fatigue),
        STAT(CURE, cure_poison), STAT(FILL, fill), STAT(LUM, lum), STAT(RED, color_r),
        STAT(GRN, color_g), STAT(BLU, color_b), STAT(DUR, duration), STAT(DURA, duration),
        STAT(PICK, lockpick_skill), STAT(CODE, talisman_code), STAT(STCK, stack_limit),
        STAT(OPEN, open_state), STAT(TFLG, tflg), STAT(MTYP, ammo_mtyp)
    };
#undef STAT
    for (size_t i = 0; i < sizeof stats / sizeof stats[0]; ++i) {
        if (!eq_ci(code, stats[i].code)) continue;
        memcpy((char *)item + stats[i].offset, &value, sizeof value);
        return;
    }
}
static bool catalog_push(struct rvn_item_catalog *cat, const struct rvn_item_def *item)
{
    for (size_t i = 0; i < cat->count; ++i) {
        if (cat->items[i].type_id == item->type_id)
            return false;
    }
    if (cat->count == cat->cap) {
        const size_t max_cap = SIZE_MAX / sizeof *cat->items;
        if (cat->cap >= max_cap) return false;
        size_t cap = cat->cap > max_cap / 2 ? max_cap : cat->cap * 2;
        if (!cap) cap = max_cap < 16 ? max_cap : 16;
        struct rvn_item_def *items = realloc(cat->items, cap * sizeof *items);
        if (!items) return false;
        cat->items = items;
        cat->cap = cap;
    }
    cat->items[cat->count++] = *item;
    return true;
}

void rvn_item_catalog_init(struct rvn_item_catalog *cat)
{
    if (!cat) return;
    *cat = (struct rvn_item_catalog){0};
}
void rvn_item_catalog_free(struct rvn_item_catalog *cat)
{
    if (!cat) return;
    free(cat->items);
    rvn_item_catalog_init(cat);
}
int rvn_item_catalog_load_class_buf(struct rvn_item_catalog *cat, const uint8_t *buf, size_t len)
{
    struct rvn_def d;
    struct rvn_item_catalog tmp = {0};
    if (!cat || !buf || len > RVN_DEF_MAX_BYTES) return -1;
    rvn_def_init(&d);
    if (rvn_def_parse(buf, len, RVN_DEF_F_EOL_QUOTES | RVN_DEF_F_LINE_CONT, &d) != RVN_DEF_OK)
        goto fail;
    if (!d.node_count) goto fail;
    for (uint32_t i = d.nodes[0].first_child; i && i < d.node_count; i = d.nodes[i].next_sibling) {
        const struct rvn_def_node *cls = &d.nodes[i];
        if (cls->kind != RVN_DEF_NODE_BLOCK || cls->tok_count < 2 ||
            !eq_ci(rvn_def_tok_text(&d, cls->first_tok), "CLASS")) continue;
        enum rvn_item_class item_class = parse_item_class(rvn_def_tok_text(&d, cls->first_tok + 1));
        if (item_class == RVN_ITEM_UNKNOWN) continue;
        struct rvn_item_def defaults = { .item_class = item_class, .eq_slot = -1, .stack_limit = 1 };
        const char *codes[64];
        size_t cols = 0;
        bool has_stck = false;
        uint32_t stats = rvn_def_find_block(&d, i, "STATS", NULL);
        uint32_t types = rvn_def_find_block(&d, i, "TYPES", NULL);
        if (stats && stats < d.node_count) {
            for (uint32_t j = d.nodes[stats].first_child; j && j < d.node_count;
                 j = d.nodes[j].next_sibling) {
                const struct rvn_def_node *row = &d.nodes[j];
                if (row->kind != RVN_DEF_NODE_STMT || row->tok_count < 3) continue;
                if (cols >= 64) goto fail;
                codes[cols] = rvn_def_tok_text(&d, row->first_tok + 1);
                if (eq_ci(codes[cols], "STCK")) has_stck = true;
                int32_t value;
                if (!parse_i32(rvn_def_tok_text(&d, row->first_tok + 2), &value)) goto fail;
                apply_stat_code(&defaults, codes[cols++], value);
            }
        }
        if (!types || types >= d.node_count) continue;
        for (uint32_t j = d.nodes[types].first_child; j && j < d.node_count;
             j = d.nodes[j].next_sibling) {
            const struct rvn_def_node *row = &d.nodes[j];
            if (row->kind != RVN_DEF_NODE_STMT || row->tok_count < 3) continue;
            uint32_t t = row->first_tok, k = 3;
            struct rvn_item_def item = defaults;
            copy_str(item.name, sizeof item.name, rvn_def_tok_text(&d, t));
            copy_str(item.imagery, sizeof item.imagery, rvn_def_tok_text(&d, t + 1));
            if (!parse_u32(rvn_def_tok_text(&d, t + 2), &item.type_id)) goto fail;
            while (k < row->tok_count && strcmp(rvn_def_tok_text(&d, t + k), "{")) ++k;
            if (k < row->tok_count) {
                size_t col = 0;
                for (++k; k < row->tok_count; ++k) {
                    const char *token = rvn_def_tok_text(&d, t + k);
                    if (!strcmp(token, "}")) break;
                    if (!strcmp(token, ",")) continue;
                    int32_t value;
                    if (!parse_i32(token, &value)) goto fail;
                    if (col >= cols) goto fail;
                    apply_stat_code(&item, codes[col++], value);
                }
                if (k == row->tok_count) goto fail;
            }
            if (!has_stck) {
                if (item_class == RVN_ITEM_MONEY) item.stack_limit = 1000000;
                if (item_class == RVN_ITEM_AMMO || item_class == RVN_ITEM_POTION ||
                    item_class == RVN_ITEM_FOOD || item_class == RVN_ITEM_TALISMAN)
                    item.stack_limit = 99;
            } else if (item.stack_limit < 1) {
                item.stack_limit = 1;
            }
            if (!catalog_push(&tmp, &item)) goto fail;
        }
    }
    rvn_def_free(&d);
    rvn_item_catalog_free(cat);
    *cat = tmp;
    return 0;
fail:
    rvn_def_free(&d);
    rvn_item_catalog_free(&tmp);
    return -1;
}

static int apply_basicmods(struct rvn_item_def *def, const struct rvn_def *d,
                           uint32_t blk, bool is_armor)
{
    int32_t values[8];
    const char *description = NULL;
    bool found = false;
    for (uint32_t i = d->nodes[blk].first_child; i && i < d->node_count;
         i = d->nodes[i].next_sibling) {
        const struct rvn_def_node *row = &d->nodes[i];
        if (row->kind != RVN_DEF_NODE_STMT || !row->tok_count) continue;
        const char *key = rvn_def_tok_text(d, row->first_tok);
        if (eq_ci(key, "DESCRIPTION") && row->tok_count >= 2)
            description = rvn_def_tok_text(d, row->first_tok + 1);
        if (!eq_ci(key, "BASICMODS")) continue;

        size_t count = 0;
        for (uint32_t j = 1; j < row->tok_count; ++j) {
            const char *token = rvn_def_tok_text(d, row->first_tok + j);
            if (!strcmp(token, ",")) continue;
            if (count == 8 || !parse_i32(token, &values[count])) return -1;
            ++count;
        }
        if (count != 8) return -1;
        found = true;
    }
    if (!found) return -1;

    def->eq_slot = values[0];
    def->value = values[5];
    if (is_armor) {
        def->protection = values[1];
        def->combining = values[2];
        def->resist_poison = values[3];
        def->stealth = values[4];
        def->min_strength = values[6];
        def->min_constitution = values[7];
    } else {
        def->weapon_type = values[1];
        def->damage = values[2];
        def->combining = values[3];
        def->poison = values[4];
        def->damage_mod = values[6];
        def->min_strength = values[7];
    }
    if (description) copy_str(def->desc_id, sizeof def->desc_id, description);
    def->has_basicmods = true;
    return 0;
}

static int apply_mods_buf(struct rvn_item_catalog *cat, const uint8_t *buf, size_t len,
                          bool is_armor)
{
    if (!cat || !buf || len > RVN_DEF_MAX_BYTES) return -1;

    struct rvn_item_def *tmp = NULL;
    struct rvn_def d;
    rvn_def_init(&d);
    if (rvn_def_parse(buf, len, RVN_DEF_F_EOL_QUOTES | RVN_DEF_F_LINE_CONT, &d) != RVN_DEF_OK)
        goto fail;
    if (!d.node_count) goto fail;

    if (cat->count > 0) {
        if (cat->count > SIZE_MAX / sizeof(*tmp)) goto fail;
        tmp = malloc(cat->count * sizeof(*tmp));
        if (!tmp) goto fail;
        memcpy(tmp, cat->items, cat->count * sizeof(*tmp));
    }

    const char *keyword = is_armor ? "ARMOR" : "WEAPON";
    enum rvn_item_class item_class = is_armor ? RVN_ITEM_ARMOR : RVN_ITEM_WEAPON;
    for (uint32_t i = d.nodes[0].first_child; i && i < d.node_count; i = d.nodes[i].next_sibling) {
        const struct rvn_def_node *blk = &d.nodes[i];
        if (blk->kind != RVN_DEF_NODE_BLOCK || blk->tok_count < 2 ||
            !eq_ci(rvn_def_tok_text(&d, blk->first_tok), keyword)) continue;

        const char *name = rvn_def_tok_text(&d, blk->first_tok + 1);
        for (size_t j = 0; j < cat->count; ++j) {
            struct rvn_item_def *def = &tmp[j];
            if (def->item_class != item_class || !eq_ci(def->name, name)) continue;
            if (apply_basicmods(def, &d, i, is_armor) != 0) goto fail;
            break;
        }
    }
    if (tmp) {
        memcpy(cat->items, tmp, cat->count * sizeof(*tmp));
        free(tmp);
    }
    rvn_def_free(&d);
    return 0;
fail:
    rvn_def_free(&d);
    free(tmp);
    return -1;
}

int rvn_item_catalog_apply_weapon_buf(struct rvn_item_catalog *cat, const uint8_t *buf, size_t len)
{
    return apply_mods_buf(cat, buf, len, false);
}

int rvn_item_catalog_apply_armor_buf(struct rvn_item_catalog *cat, const uint8_t *buf, size_t len)
{
    return apply_mods_buf(cat, buf, len, true);
}

static int catalog_load_vfs_step(struct rvn_item_catalog *cat,
                                 const struct rvn_vfs *vfs, const char *path,
                                 int (*fn)(struct rvn_item_catalog *,
                                           const uint8_t *, size_t))
{
    if (!cat || !vfs || !path)
        return -1;

    uint8_t *buf = NULL;
    size_t len = 0;
    if (rvn_vfs_read(vfs, path, RVN_DEF_MAX_BYTES, &buf, &len) != RVN_VFS_OK)
        return -1;

    int result = fn(cat, buf, len);
    free(buf);
    return result;
}

int rvn_item_catalog_load_class_vfs(struct rvn_item_catalog *cat,
                                    const struct rvn_vfs *vfs, const char *path)
{
    return catalog_load_vfs_step(cat, vfs, path, rvn_item_catalog_load_class_buf);
}

int rvn_item_catalog_apply_weapon_vfs(struct rvn_item_catalog *cat,
                                      const struct rvn_vfs *vfs, const char *path)
{
    return catalog_load_vfs_step(cat, vfs, path, rvn_item_catalog_apply_weapon_buf);
}

int rvn_item_catalog_apply_armor_vfs(struct rvn_item_catalog *cat,
                                     const struct rvn_vfs *vfs, const char *path)
{
    return catalog_load_vfs_step(cat, vfs, path, rvn_item_catalog_apply_armor_buf);
}

int rvn_item_catalog_load_vfs(struct rvn_item_catalog *cat, const struct rvn_vfs *vfs)
{
    if (!cat || !vfs)
        return -1;

    struct rvn_item_catalog tmp;
    rvn_item_catalog_init(&tmp);
    if (rvn_item_catalog_load_class_vfs(&tmp, vfs, "class.def") != 0 ||
        rvn_item_catalog_apply_weapon_vfs(&tmp, vfs, "weapon.def") != 0 ||
        rvn_item_catalog_apply_armor_vfs(&tmp, vfs, "armor.def") != 0) {
        rvn_item_catalog_free(&tmp);
        return -1;
    }

    rvn_item_catalog_free(cat);
    *cat = tmp;
    return 0;
}

const struct rvn_item_def *rvn_item_catalog_find_name(const struct rvn_item_catalog *cat,
                                                     const char *name)
{
    if (!cat || !name)
        return NULL;
    for (size_t i = 0; i < cat->count; ++i)
        if (eq_ci(cat->items[i].name, name))
            return &cat->items[i];
    return NULL;
}

const struct rvn_item_def *rvn_item_catalog_find_type(const struct rvn_item_catalog *cat,
                                                     uint32_t type_id)
{
    if (!cat)
        return NULL;
    for (size_t i = 0; i < cat->count; ++i)
        if (cat->items[i].type_id == type_id)
            return &cat->items[i];
    return NULL;
}

static void hash_str(struct rvn_hash *h, const char *s)
{
    size_t n = strlen(s);
    rvn_hash_u32(h, (uint32_t)n);
    rvn_hash_bytes(h, s, n);
}

void rvn_item_catalog_hash(const struct rvn_item_catalog *cat, struct rvn_hash *h)
{
    if (!h)
        return;
    rvn_hash_u64(h, cat ? (uint64_t)cat->count : 0u);
    if (!cat)
        return;

    for (size_t i = 0; i < cat->count; ++i) {
        const struct rvn_item_def *def = &cat->items[i];
        hash_str(h, def->name);
        hash_str(h, def->imagery);
        hash_str(h, def->desc_id);
        rvn_hash_u32(h, (uint32_t)def->item_class);
        rvn_hash_u32(h, def->type_id);
        rvn_hash_u32(h, (uint32_t)def->eq_slot);
        rvn_hash_u32(h, (uint32_t)def->weapon_type);
        rvn_hash_u32(h, (uint32_t)def->damage);
        rvn_hash_u32(h, (uint32_t)def->protection);
        rvn_hash_u32(h, (uint32_t)def->combining);
        rvn_hash_u32(h, (uint32_t)def->poison);
        rvn_hash_u32(h, (uint32_t)def->resist_poison);
        rvn_hash_u32(h, (uint32_t)def->stealth);
        rvn_hash_u32(h, (uint32_t)def->value);
        rvn_hash_u32(h, (uint32_t)def->damage_type);
        rvn_hash_u32(h, (uint32_t)def->damage_mod);
        rvn_hash_u32(h, (uint32_t)def->min_strength);
        rvn_hash_u32(h, (uint32_t)def->min_constitution);
        rvn_hash_u32(h, (uint32_t)def->sale_type);
        rvn_hash_u32(h, (uint32_t)def->swipe_full);
        rvn_hash_u32(h, (uint32_t)def->heal_hp);
        rvn_hash_u32(h, (uint32_t)def->heal_mana);
        rvn_hash_u32(h, (uint32_t)def->heal_fatigue);
        rvn_hash_u32(h, (uint32_t)def->cure_poison);
        rvn_hash_u32(h, (uint32_t)def->fill);
        rvn_hash_u32(h, (uint32_t)def->lum);
        rvn_hash_u32(h, (uint32_t)def->color_r);
        rvn_hash_u32(h, (uint32_t)def->color_g);
        rvn_hash_u32(h, (uint32_t)def->color_b);
        rvn_hash_u32(h, (uint32_t)def->duration);
        rvn_hash_u32(h, (uint32_t)def->lockpick_skill);
        rvn_hash_u32(h, (uint32_t)def->talisman_code);
        rvn_hash_u32(h, (uint32_t)def->stack_limit);
        rvn_hash_u32(h, (uint32_t)def->open_state);
        rvn_hash_u32(h, (uint32_t)def->tflg);
        rvn_hash_u32(h, (uint32_t)def->ammo_mtyp);
        rvn_hash_u32(h, (uint32_t)def->has_basicmods);
    }
}

uint64_t rvn_item_catalog_digest(const struct rvn_item_catalog *cat)
{
    struct rvn_hash h;
    rvn_hash_init(&h);
    rvn_item_catalog_hash(cat, &h);
    return rvn_hash_digest(&h);
}

static int stacks_add(struct rvn_item_stack *arr, size_t *cnt, size_t cap,
                      const struct rvn_item_def *def, uint32_t count)
{
    if (!count || *cnt > cap)
        return -1;

    const uint32_t limit = def->stack_limit > 0 ? (uint32_t)def->stack_limit : 1u;
    uint32_t remaining = count;
    for (size_t i = 0; i < *cnt && remaining; ++i) {
        if (arr[i].type_id != def->type_id || arr[i].count >= limit)
            continue;
        const uint32_t room = limit - arr[i].count;
        remaining -= remaining < room ? remaining : room;
    }
    const uint32_t slots = remaining / limit + (remaining % limit != 0u);
    if (slots > cap - *cnt)
        return -1;

    for (size_t i = 0; i < *cnt && count; ++i) {
        if (arr[i].type_id != def->type_id || arr[i].count >= limit)
            continue;
        const uint32_t room = limit - arr[i].count;
        const uint32_t added = count < room ? count : room;
        arr[i].count += added;
        count -= added;
    }
    while (count) {
        const uint32_t added = count < limit ? count : limit;
        arr[*cnt] = (struct rvn_item_stack){def->type_id, added};
        ++*cnt;
        count -= added;
    }
    return 0;
}

static uint32_t stacks_count(const struct rvn_item_stack *arr, size_t cnt,
                             uint32_t type_id)
{
    uint32_t total = 0;
    for (size_t i = 0; i < cnt; ++i) {
        if (arr[i].type_id != type_id)
            continue;
        if (arr[i].count > UINT32_MAX - total)
            return UINT32_MAX;
        total += arr[i].count;
    }
    return total;
}

static int stacks_remove(struct rvn_item_stack *arr, size_t *cnt,
                         uint32_t type_id, uint32_t count)
{
    if (!count || stacks_count(arr, *cnt, type_id) < count)
        return -1;

    size_t kept = 0;
    for (size_t i = 0; i < *cnt; ++i) {
        struct rvn_item_stack stack = arr[i];
        if (count && stack.type_id == type_id) {
            const uint32_t removed = count < stack.count ? count : stack.count;
            stack.count -= removed;
            count -= removed;
            if (!stack.count)
                continue;
        }
        arr[kept++] = stack;
    }
    *cnt = kept;
    return 0;
}

void rvn_inv_init(struct rvn_inventory *inv, uint32_t gold)
{
    if (!inv)
        return;
    memset(inv, 0, sizeof(*inv));
    inv->gold = gold;
}

int rvn_inv_add(struct rvn_inventory *inv, const struct rvn_item_catalog *cat,
                uint32_t type_id, uint32_t count)
{
    const struct rvn_item_def *def = rvn_item_catalog_find_type(cat, type_id);
    if (!inv || !def)
        return -1;
    return stacks_add(inv->bag, &inv->bag_count, RVN_INV_CAP, def, count);
}

int rvn_inv_remove(struct rvn_inventory *inv, uint32_t type_id, uint32_t count)
{
    if (!inv || inv->bag_count > RVN_INV_CAP)
        return -1;
    return stacks_remove(inv->bag, &inv->bag_count, type_id, count);
}

const char *rvn_inv_equipped_imagery(const struct rvn_inventory *inv,
                                     const struct rvn_item_catalog *cat,
                                     uint8_t eq_slot)
{
    if (!inv || eq_slot >= RVN_EQ_SLOTS || !inv->equipped_valid[eq_slot])
        return NULL;
    const struct rvn_item_def *def =
        rvn_item_catalog_find_type(cat, inv->equipped[eq_slot].type_id);
    return def && def->imagery[0] ? def->imagery : NULL;
}

void rvn_inv_hash(const struct rvn_inventory *inv, struct rvn_hash *h)
{
    if (!inv || !h)
        return;

    size_t bag_n = inv->bag_count < RVN_INV_CAP ? inv->bag_count : RVN_INV_CAP;
    rvn_hash_u32(h, inv->gold);
    rvn_hash_u64(h, (uint64_t)bag_n);
    for (size_t i = 0; i < bag_n; ++i) {
        rvn_hash_u32(h, inv->bag[i].type_id);
        rvn_hash_u32(h, inv->bag[i].count);
    }
    for (size_t i = 0; i < RVN_EQ_SLOTS; ++i) {
        rvn_hash_u32(h, (uint32_t)inv->equipped_valid[i]);
        rvn_hash_u32(h, inv->equipped[i].type_id);
        rvn_hash_u32(h, inv->equipped[i].count);
    }
    rvn_hash_u32(h, (uint32_t)inv->applied_armor_prot);
    rvn_hash_u32(h, (uint32_t)inv->applied_poison_resist);
    rvn_hash_u32(h, (uint32_t)inv->applied_weapon_damage);
    rvn_hash_u32(h, (uint32_t)inv->applied_weapon_damage_mod);
    rvn_hash_u32(h, (uint32_t)inv->applied_weapon_poison);
    rvn_hash_u32(h, (uint32_t)inv->applied_stealth);
}

uint64_t rvn_inv_digest(const struct rvn_inventory *inv)
{
    struct rvn_hash h;
    rvn_hash_init(&h);
    rvn_inv_hash(inv, &h);
    return rvn_hash_digest(&h);
}

static int64_t clamp_i64_i32(int64_t v, int32_t lo, int32_t hi)
{
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

static bool is_equippable_class(enum rvn_item_class c)
{
    return c == RVN_ITEM_WEAPON || c == RVN_ITEM_ARMOR ||
           c == RVN_ITEM_LIGHTSOURCE || c == RVN_ITEM_AMMO ||
           c == RVN_ITEM_RANGEDWEAPON;
}

static bool name_contains_ci(const char *s, const char *needle)
{
    for (; *s; ++s) {
        const char *name = s, *part = needle;
        while (*name && *part &&
               tolower((unsigned char)*name) == tolower((unsigned char)*part)) {
            ++name;
            ++part;
        }
        if (!*part)
            return true;
    }
    return !*needle;
}

static uint16_t item_weapon_mask(const struct rvn_item_def *def)
{
    if (def->item_class == RVN_ITEM_RANGEDWEAPON)
        return (name_contains_ci(def->name, "crossbow") || def->weapon_type == 7)
                   ? RVN_WM_CROSSBOW : RVN_WM_BOW;
    if (def->item_class == RVN_ITEM_WEAPON)
        return (def->weapon_type >= 0 && def->weapon_type < 8)
                   ? (uint16_t)(1u << def->weapon_type)
                   : (uint16_t)RVN_WM_HAND;
    return 0u;
}

static void sync_gear_stat(int32_t *comb_stat, int32_t *applied,
                           int64_t new_gear, int32_t lo, int32_t hi)
{
    int64_t clamped = clamp_i64_i32(new_gear, lo, hi);
    int64_t base = (int64_t)*comb_stat - *applied;
    if (lo == 0 && base < 0)
        base = 0;
    int64_t next = clamp_i64_i32(base + clamped, lo, hi);
    *comb_stat = (int32_t)next;
    *applied = (int32_t)clamp_i64_i32(next - base, INT32_MIN, INT32_MAX);
}

void rvn_inv_clear_applied(struct rvn_inventory *inv, struct rvn_combatant *comb)
{
    if (!inv || !comb) return;
    sync_gear_stat(&comb->armor_prot, &inv->applied_armor_prot, 0, 0, INT32_MAX);
    sync_gear_stat(&comb->stealth_bonus, &inv->applied_stealth, 0, INT32_MIN, INT32_MAX);
    sync_gear_stat(&comb->poison_resist, &inv->applied_poison_resist, 0, 0, INT32_MAX);
    sync_gear_stat(&comb->weapon_damage, &inv->applied_weapon_damage, 0, 0, INT32_MAX);
    sync_gear_stat(&comb->weapon_damage_mod, &inv->applied_weapon_damage_mod, 0, INT32_MIN, INT32_MAX);
    sync_gear_stat(&comb->weapon_poison, &inv->applied_weapon_poison, 0, 0, INT32_MAX);
}

void rvn_inv_sync_equipment(struct rvn_inventory *inv,
                                  const struct rvn_item_catalog *cat,
                                  struct rvn_combatant *comb)
{
    if (!comb || !inv || !cat)
        return;

    int64_t prot_sum = 0;
    int64_t stealth_sum = 0;
    int64_t resist_poison_sum = 0;
    int64_t weapon_dmg_sum = 0;
    int64_t weapon_dmod_sum = 0;
    int64_t weapon_psn_sum = 0;
    uint16_t wmask = 0;
    for (size_t i = 0; i < RVN_EQ_SLOTS; ++i) {
        if (!inv->equipped_valid[i])
            continue;
        const struct rvn_item_def *def =
            rvn_item_catalog_find_type(cat, inv->equipped[i].type_id);
        if (!def)
            continue;
        if (def->item_class == RVN_ITEM_ARMOR) {
            stealth_sum += def->stealth;
            if (def->protection > 0)
                prot_sum += def->protection;
            if (def->resist_poison > 0)
                resist_poison_sum += def->resist_poison;
        }
        const bool is_weapon = def->item_class == RVN_ITEM_WEAPON ||
                               def->item_class == RVN_ITEM_RANGEDWEAPON;
        if (is_weapon && def->damage > 0)
            weapon_dmg_sum += def->damage;
        if (is_weapon || def->item_class == RVN_ITEM_AMMO)
            weapon_dmod_sum += def->damage_mod;
        if (is_weapon && def->poison > 0)
            weapon_psn_sum += def->poison;
        wmask |= item_weapon_mask(def);
    }
    sync_gear_stat(&comb->armor_prot, &inv->applied_armor_prot,
                   prot_sum, 0, INT32_MAX);
    sync_gear_stat(&comb->stealth_bonus, &inv->applied_stealth,
                   stealth_sum, INT32_MIN, INT32_MAX);
    sync_gear_stat(&comb->poison_resist, &inv->applied_poison_resist,
                   resist_poison_sum, 0, INT32_MAX);
    sync_gear_stat(&comb->weapon_damage, &inv->applied_weapon_damage,
                   weapon_dmg_sum, 0, INT32_MAX);
    sync_gear_stat(&comb->weapon_damage_mod, &inv->applied_weapon_damage_mod,
                   weapon_dmod_sum, INT32_MIN, INT32_MAX);
    sync_gear_stat(&comb->weapon_poison, &inv->applied_weapon_poison,
                   weapon_psn_sum, 0, INT32_MAX);
    comb->weapon_mask = wmask ? wmask : (uint16_t)RVN_WM_HAND;
}

int rvn_inv_equip(struct rvn_inventory *inv, const struct rvn_item_catalog *cat,
                  uint32_t type_id, const struct rvn_char_sheet *sheet,
                  const struct rvn_class_rules *cls, struct rvn_combatant *comb)
{
    if (!inv || !cat || !sheet || !cls || !comb || inv->bag_count > RVN_INV_CAP)
        return -1;
    const struct rvn_item_def *def = rvn_item_catalog_find_type(cat, type_id);
    if (!def || !is_equippable_class(def->item_class) ||
        def->eq_slot < 0 || def->eq_slot >= RVN_EQ_SLOTS)
        return -1;
    if (sheet->stats[0] < def->min_strength ||
        sheet->stats[1] < def->min_constitution)
        return -1;
    if ((def->item_class == RVN_ITEM_WEAPON ||
         def->item_class == RVN_ITEM_RANGEDWEAPON) &&
        (cls->allowed_weapons & item_weapon_mask(def)) == 0)
        return -1;

    const size_t slot = (size_t)def->eq_slot;
    struct rvn_inventory tmp = *inv;
    if (stacks_remove(tmp.bag, &tmp.bag_count, type_id, 1) != 0)
        return -1;
    if (tmp.equipped_valid[slot]) {
        const struct rvn_item_def *prev_def =
            rvn_item_catalog_find_type(cat, tmp.equipped[slot].type_id);
        if (!prev_def ||
            stacks_add(tmp.bag, &tmp.bag_count, RVN_INV_CAP, prev_def, 1) != 0)
            return -1;
    }
    tmp.equipped_valid[slot] = true;
    tmp.equipped[slot] = (struct rvn_item_stack){type_id, 1};
    *inv = tmp;
    rvn_inv_sync_equipment(inv, cat, comb);
    return 0;
}

int rvn_inv_unequip(struct rvn_inventory *inv, const struct rvn_item_catalog *cat,
                    uint8_t eq_slot, struct rvn_combatant *comb)
{
    if (!inv || !cat || !comb || inv->bag_count > RVN_INV_CAP ||
        eq_slot >= RVN_EQ_SLOTS)
        return -1;
    struct rvn_inventory tmp = *inv;
    if (!tmp.equipped_valid[eq_slot])
        return -1;
    const struct rvn_item_def *def =
        rvn_item_catalog_find_type(cat, tmp.equipped[eq_slot].type_id);
    if (!def || stacks_add(tmp.bag, &tmp.bag_count, RVN_INV_CAP, def, 1) != 0)
        return -1;
    tmp.equipped_valid[eq_slot] = false;
    tmp.equipped[eq_slot] = (struct rvn_item_stack){0};
    *inv = tmp;
    rvn_inv_sync_equipment(inv, cat, comb);
    return 0;
}

int rvn_inv_use_consumable(struct rvn_inventory *inv, const struct rvn_item_catalog *cat,
                           uint32_t type_id, struct rvn_char_sheet *sheet,
                           struct rvn_combatant *comb)
{
    if (!inv || !cat || inv->bag_count > RVN_INV_CAP)
        return -1;
    const struct rvn_item_def *def = rvn_item_catalog_find_type(cat, type_id);
    if (!def || (def->item_class != RVN_ITEM_FOOD && def->item_class != RVN_ITEM_POTION))
        return -1;
    if (!comb && (!sheet || def->heal_hp != 0 || def->heal_mana != 0 ||
                  def->heal_fatigue != 0))
        return -1;
    if (comb && (comb->state == RVN_COMBAT_DEAD || comb->hp <= 0))
        return -1;
    if (stacks_remove(inv->bag, &inv->bag_count, type_id, 1) != 0)
        return -1;

    if (comb) {
        comb->hp = (int32_t)clamp_i64_i32((int64_t)comb->hp + def->heal_hp,
                                         0, comb->max_hp);
        if (comb->hp <= 0) {
            comb->hp = 0;
            comb->state = RVN_COMBAT_DEAD;
            comb->state_tick = 0;
            comb->state_duration = 0;
            comb->anim_frame = 0;
            comb->active_attack = UINT32_MAX;
            comb->combo_step = 0;
            comb->hit_resolved = 0;
            copy_str(comb->anim_state, sizeof comb->anim_state, "death");
        }
        comb->mana = (int32_t)clamp_i64_i32((int64_t)comb->mana + def->heal_mana,
                                           0, comb->max_mana);
        comb->stamina = (int32_t)clamp_i64_i32((int64_t)comb->stamina + def->heal_fatigue,
                                              0, comb->max_stamina);
    }
    if (def->cure_poison > 0) {
        if (comb)
            comb->poison_ticks = 0;
        if (sheet)
            sheet->poison_ticks = 0;
    } else if (def->poison > 0) {
        if (comb)
            comb->poison_ticks = (int32_t)clamp_i64_i32(
                (int64_t)comb->poison_ticks + def->poison, 0, INT32_MAX);
        if (sheet)
            sheet->poison_ticks = (int32_t)clamp_i64_i32(
                (int64_t)sheet->poison_ticks + def->poison, 0, INT32_MAX);
    }
    return 0;
}

static int transfer_stacks(struct rvn_item_stack *src, size_t *src_cnt, size_t src_cap,
                           struct rvn_item_stack *dst, size_t *dst_cnt, size_t dst_cap,
                           const struct rvn_item_def *def, uint32_t count)
{
    if (!src || !src_cnt || !dst || !dst_cnt || !def || !count ||
        src_cap > RVN_INV_CAP || dst_cap > RVN_INV_CAP ||
        *src_cnt > src_cap || *dst_cnt > dst_cap)
        return -1;

    struct rvn_item_stack s_tmp[RVN_INV_CAP], d_tmp[RVN_INV_CAP];
    size_t sc = *src_cnt;
    size_t dc = *dst_cnt;
    memcpy(s_tmp, src, sc * sizeof(*src));
    memcpy(d_tmp, dst, dc * sizeof(*dst));

    if (stacks_remove(s_tmp, &sc, def->type_id, count) != 0 ||
        stacks_add(d_tmp, &dc, dst_cap, def, count) != 0)
        return -1;

    memcpy(src, s_tmp, sc * sizeof(*src));
    memcpy(dst, d_tmp, dc * sizeof(*dst));
    *src_cnt = sc;
    *dst_cnt = dc;
    return 0;
}

int rvn_container_unlock(struct rvn_container *box, struct rvn_inventory *inv,
                         const struct rvn_item_catalog *cat,
                         const struct rvn_char_sheet *sheet)
{
    if (!box || !inv || !cat)
        return -1;
    if (!box->locked)
        return 0;
    if (inv->bag_count > RVN_INV_CAP)
        return -1;

    if (box->required_key_type != 0 &&
        stacks_count(inv->bag, inv->bag_count, box->required_key_type) > 0) {
        box->locked = false;
        return 0;
    }

    int32_t best_tool_pick = 0;
    for (size_t i = 0; i < inv->bag_count; ++i) {
        const struct rvn_item_def *def =
            rvn_item_catalog_find_type(cat, inv->bag[i].type_id);
        if (def && def->item_class == RVN_ITEM_TOOL &&
            def->lockpick_skill > best_tool_pick)
            best_tool_pick = def->lockpick_skill;
    }

    if (best_tool_pick > 0 && box->lock_difficulty < 255) {
        int64_t total_pick = (int64_t)best_tool_pick + (sheet ? sheet->skills[10] : 0);
        if (total_pick >= box->lock_difficulty) {
            box->locked = false;
            return 0;
        }
    }
    return -1;
}

int rvn_container_take(struct rvn_container *box, struct rvn_inventory *inv,
                       const struct rvn_item_catalog *cat, uint32_t type_id,
                       uint32_t count)
{
    if (!box || !inv || !cat || box->locked)
        return -1;

    const struct rvn_item_def *def = rvn_item_catalog_find_type(cat, type_id);
    return transfer_stacks(box->items, &box->count, RVN_INV_CAP,
                           inv->bag, &inv->bag_count, RVN_INV_CAP, def, count);
}

int rvn_container_put(struct rvn_container *box, struct rvn_inventory *inv,
                      const struct rvn_item_catalog *cat, uint32_t type_id,
                      uint32_t count)
{
    if (!box || !inv || !cat || box->locked)
        return -1;

    const struct rvn_item_def *def = rvn_item_catalog_find_type(cat, type_id);
    return transfer_stacks(inv->bag, &inv->bag_count, RVN_INV_CAP,
                           box->items, &box->count, RVN_INV_CAP, def, count);
}

static int shop_total_price(const struct rvn_item_def *def, uint16_t pct,
                            uint32_t count, uint32_t *out_total)
{
    if (!def || !count)
        return -1;
    if (def->value <= 0 || pct == 0) {
        *out_total = 0;
        return 0;
    }

    uint64_t unit = ((uint64_t)def->value * pct) / 100u;
    if (unit == 0)
        unit = 1;
    if (count > UINT32_MAX / unit)
        return -1;
    *out_total = (uint32_t)(unit * count);
    return 0;
}

int rvn_shop_buy(struct rvn_shop *shop, struct rvn_inventory *inv,
                 const struct rvn_item_catalog *cat, uint32_t type_id, uint32_t count)
{
    if (!shop || !inv || !cat)
        return -1;

    const struct rvn_item_def *def = rvn_item_catalog_find_type(cat, type_id);
    uint32_t total;
    if (shop_total_price(def, shop->buy_pct, count, &total) != 0 ||
        inv->gold < total || shop->gold > UINT32_MAX - total)
        return -1;

    if (transfer_stacks(shop->stock, &shop->count, RVN_INV_CAP,
                        inv->bag, &inv->bag_count, RVN_INV_CAP, def, count) != 0)
        return -1;

    inv->gold -= total;
    shop->gold += total;
    return 0;
}

int rvn_shop_sell(struct rvn_shop *shop, struct rvn_inventory *inv,
                  const struct rvn_item_catalog *cat, uint32_t type_id, uint32_t count)
{
    if (!shop || !inv || !cat)
        return -1;

    const struct rvn_item_def *def = rvn_item_catalog_find_type(cat, type_id);
    if (!def || (shop->sale_mask != 0 &&
                 (def->sale_type < 0 || def->sale_type >= 32 ||
                  (shop->sale_mask & (UINT32_C(1) << def->sale_type)) == 0)))
        return -1;

    uint32_t total;
    if (shop_total_price(def, shop->sell_pct, count, &total) != 0 ||
        shop->gold < total || inv->gold > UINT32_MAX - total)
        return -1;

    if (transfer_stacks(inv->bag, &inv->bag_count, RVN_INV_CAP,
                        shop->stock, &shop->count, RVN_INV_CAP, def, count) != 0)
        return -1;

    shop->gold -= total;
    inv->gold += total;
    return 0;
}
