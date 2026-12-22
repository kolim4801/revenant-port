/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L

#include "sim/endless.h"
#include "fmt/def.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int ascii_eq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned char x = (unsigned char)*a++;
        unsigned char y = (unsigned char)*b++;
        if (x >= 'A' && x <= 'Z') x += 'a' - 'A';
        if (y >= 'A' && y <= 'Z') y += 'a' - 'A';
        if (x != y) return 0;
    }
    return *a == *b;
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (!cap) return;
    while (i < cap - 1 && src[i]) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

static const char *const kinds[] = {
    NULL, "combo_window", "finisher_aoe", "finisher_leech", "finisher_nova",
    "block_mana", "block_counter", "combo3_spell", "talisman_mastery",
    "spell_weave", "free_talisman", "flat_damage", "armor_prot", "all_resist",
    "magic_find", "all_skills", "max_hp", "max_mana", "life_on_hit"
};

static const char *const themes[] = {
    NULL, "locke", "navarro", "morganna", "bayne", "ahkuilon"
};

static const char *const symbols[] = {
    NULL, "Ember", "Frost", "Storm", "Ward", "Soul", "Blood", "Void", "Sun"
};

static const char *const bases[] = {
    NULL, "weapon", "armor", "shield", "jewelry", "talisman", "key", "waystone",
    "charm"
};

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define E(name) RVN_ENDLESS_ERR_##name

static uint8_t keyword(const char *text, const char *const *names, size_t count)
{
    for (size_t i = 1; i < count; ++i)
        if (ascii_eq_ci(text, names[i])) return (uint8_t)i;
    return 0;
}

static uint8_t parse_kind(const char *text)
{
    if (ascii_eq_ci(text, "perfect_block_mana")) return RVN_AFFIX_PERFECT_BLOCK_MANA;
    if (ascii_eq_ci(text, "perfect_block_counter")) return RVN_AFFIX_PERFECT_BLOCK_COUNTER;
    return keyword(text, kinds, COUNT(kinds));
}

#define AFFIX(id, name, kind, suffix, mask, lo, hi) \
    "AFFIX \"" name "\" BEGIN\nid " #id "\nkind " #kind "\nsuffix " #suffix \
    "\nmin_ilvl 1\nmax_ilvl 99\nweight 100\nslot_mask " #mask \
    "\nmin_val " #lo "\nmax_val " #hi "\nEND\n"

#define SET(id, name, theme, kind2, val2, kind3, val3) \
    "SET \"" name "\" BEGIN\nid " #id "\ntheme " #theme "\npieces 3\nbonus2 " \
    #kind2 " " #val2 "\nbonus3 " #kind3 " " #val3 "\nEND\n"

#define UNIQUE(id, name, base, type, sockets) \
    "UNIQUE \"" name "\" BEGIN\nid " #id "\nbase_class " #base "\nbase_type " \
    #type "\nmin_ilvl 1\nweight 10\nsockets " #sockets "\n"

static const char affix_chunk[] =
    AFFIX(1, "of Focus", combo_window, 1, 15, 4, 12)
    AFFIX(2, "Sweeping", finisher_aoe, 0, 1, 10, 25)
    AFFIX(3, "of Hunger", finisher_leech, 1, 1, 5, 15)
    AFFIX(4, "Flare", finisher_nova, 0, 1, 10, 40)
    AFFIX(5, "of Vigilance", block_mana, 1, 6, 3, 12)
    AFFIX(6, "Retaliating", block_counter, 0, 6, 10, 35)
    AFFIX(7, "Spellbound", combo3_spell, 0, 1, 5, 20)
    AFFIX(8, "of Mastery", talisman_mastery, 1, 8, 1, 3)
    AFFIX(9, "of Weaving", spell_weave, 1, 8, 3, 12);

static const char affix_set_chunk[] =
    AFFIX(10, "Attuned", free_talisman, 0, 8, 1, 3)
    AFFIX(11, "Honed", flat_damage, 0, 1, 3, 18)
    AFFIX(12, "Reinforced", armor_prot, 0, 6, 5, 30)
    AFFIX(13, "of Warding", all_resist, 1, 14, 5, 20)
    AFFIX(14, "of Fortune", magic_find, 1, 15, 5, 25)
    AFFIX(15, "of Insight", all_skills, 1, 15, 1, 2)
    AFFIX(16, "Stalwart", max_hp, 0, 14, 10, 50)
    AFFIX(17, "Lucid", max_mana, 0, 14, 10, 50)
    AFFIX(18, "of Renewal", life_on_hit, 1, 1, 2, 8)
    SET(1, "Locke's Resolve", locke, combo_window, 8, finisher_aoe, 25)
    SET(2, "Navarro's Guard", navarro, armor_prot, 20, block_counter, 30)
    SET(3, "Morganna's Circle", morganna, max_mana, 30, spell_weave, 12)
    SET(4, "Bayne's Oath", bayne, flat_damage, 15, life_on_hit, 8)
    SET(5, "Ahkuilon's Legacy", ahkuilon, all_resist, 20, all_skills, 2);

static const char unique_word_chunk[] =
    UNIQUE(1, "Soulstone Charm", charm, 9001, 0)
    "affix all_skills 2\naffix all_resist 25\naffix max_hp 50\nEND\n"
    UNIQUE(2, "Cinder Blade", weapon, 9002, 2)
    "affix flat_damage 24\naffix finisher_leech 12\nEND\n"
    UNIQUE(3, "Iron Mantle", armor, 9003, 3)
    "affix armor_prot 35\naffix max_hp 40\nEND\n"
    UNIQUE(4, "Dawn Guard", shield, 9004, 2)
    "affix all_resist 20\naffix block_mana 10\nEND\n"
    UNIQUE(5, "Starfall Ring", jewelry, 9005, 0)
    "affix max_mana 40\naffix talisman_mastery 3\nEND\n"
    "TALISMAN_WORD \"Emberstorm Edge\" BEGIN\n"
    "id 1\nbase_mask weapon\nsockets 2\nseq ember:1 storm:1\n"
    "affix flat_damage 18\naffix combo3_spell 20\naffix finisher_aoe 25\nEND\n"
    "TALISMAN_WORD \"Soulfire Brand\" BEGIN\n"
    "id 2\nbase_mask weapon\nsockets 3\nseq ember:2 soul:2 sun:2\n"
    "affix flat_damage 35\naffix finisher_nova 45\naffix life_on_hit 8\nEND\n"
    "TALISMAN_WORD \"Ahkuilon Bulwark\" BEGIN\n"
    "id 3\nbase_mask armor|shield\nsockets 3\nseq ward:1 frost:1 void:1\n"
    "affix armor_prot 30\naffix all_resist 20\naffix perfect_block_mana 12\nEND\n"
    "TALISMAN_WORD \"Aegis of Light\" BEGIN\n"
    "id 4\nbase_mask armor|shield\nsockets 4\nseq ward:2 soul:2 storm:2 sun:2\n"
    "affix armor_prot 50\naffix all_resist 35\naffix perfect_block_counter 35\n"
    "affix all_skills 1\nEND\n";

#undef AFFIX
#undef SET
#undef UNIQUE

_Static_assert(sizeof(affix_chunk) <= 2049, "default affix chunk too long");
_Static_assert(sizeof(affix_set_chunk) <= 2049, "default affix and set chunk too long");
_Static_assert(sizeof(unique_word_chunk) <= 2049, "default unique and word chunk too long");

/* Keep one of the three chunk terminators in the assembled definition. */
static char default_def_buf[sizeof(affix_chunk) + sizeof(affix_set_chunk) +
                            sizeof(unique_word_chunk) - 2];
static pthread_once_t default_def_once = PTHREAD_ONCE_INIT;

static void assemble_default_loot_def(void)
{
    const char *const chunks[] = {affix_chunk, affix_set_chunk, unique_word_chunk};
    char *dst = default_def_buf;

    for (size_t i = 0; i < COUNT(chunks); ++i) {
        size_t len = strlen(chunks[i]);
        memcpy(dst, chunks[i], len);
        dst += len;
    }
    *dst = '\0';
}

const char *rvn_endless_default_loot_def(void)
{
    pthread_once(&default_def_once, assemble_default_loot_def);
    return default_def_buf;
}

void rvn_endless_loot_db_init(struct rvn_endless_loot_db *db)
{
    if (db) *db = (struct rvn_endless_loot_db){0};
}

void rvn_endless_loot_db_free(struct rvn_endless_loot_db *db)
{
    if (!db) return;
    free(db->affixes);
    free(db->sets);
    free(db->uniques);
    free(db->talisman_words);
    rvn_endless_loot_db_init(db);
}

static const char *token(const struct rvn_def *def, const struct rvn_def_node *node,
                         uint32_t offset)
{
    return rvn_def_tok_text(def, node->first_tok + offset);
}

static int read_int(const char *text, long long lo, long long hi, long long *out)
{
    char *end;
    errno = 0;
    long long value = strtoll(text, &end, 10);
    if (errno || end == text || *end || value < lo || value > hi) return 0;
    *out = value;
    return 1;
}

static int read_effect(const struct rvn_def *def, const struct rvn_def_node *node,
                       uint8_t *kind, int32_t *value)
{
    long long number;
    if (node->tok_count != 3 ||
        !(*kind = parse_kind(token(def, node, 1))) ||
        !read_int(token(def, node, 2), INT32_MIN, INT32_MAX, &number)) return 0;
    *value = (int32_t)number;
    return 1;
}

static int parse_base_mask(const struct rvn_def *def, const struct rvn_def_node *node,
                           uint32_t *mask)
{
    if (node->tok_count < 2 || node->tok_count % 2 != 0) return 0;
    for (uint32_t i = 1; i < node->tok_count; i += 2) {
        if (i > 1 && strcmp(token(def, node, i - 1), "|") != 0) return 0;
        uint8_t base = keyword(token(def, node, i), bases, COUNT(bases));
        if (!base) return 0;
        *mask |= UINT32_C(1) << (base - 1);
    }
    return 1;
}

static int read_sequence(const struct rvn_def *def, const struct rvn_def_node *node,
                         struct rvn_endless_talisman_word_def *word, uint8_t *length)
{
    if (node->tok_count < 4 || (node->tok_count - 1) % 3 != 0 ||
        node->tok_count > 1 + 3 * RVN_ENDLESS_MAX_SOCKETS) return 0;
    for (uint32_t i = 1; i < node->tok_count; i += 3) {
        uint8_t symbol = keyword(token(def, node, i), symbols, COUNT(symbols));
        long long tier;
        if (!symbol || strcmp(token(def, node, i + 1), ":") != 0 ||
            !read_int(token(def, node, i + 2), RVN_TALISMAN_CRACKED,
                      RVN_TALISMAN_PRIMORDIAL, &tier)) return 0;
        word->seq_sym[*length] = symbol;
        word->seq_min_tier[(*length)++] = (uint8_t)tier;
    }
    return 1;
}

static int read_fixed_affix(const struct rvn_def *def, const struct rvn_def_node *node,
                            struct rvn_endless_affix_val *affixes, uint8_t *count)
{
    if (*count >= RVN_ENDLESS_MAX_FIXED_AFFIXES) return 0;
    struct rvn_endless_affix_val *affix = &affixes[*count];
    if (!read_effect(def, node, &affix->kind, &affix->value)) return 0;
    ++*count;
    return 1;
}

struct loot_block {
    const struct rvn_def *def;
    const struct rvn_def_node *node;
    uint32_t remaining;
};

static const struct rvn_def_node *property(struct loot_block *block, const char *key,
                                           const char *alias)
{
    const struct rvn_def *def = block->def;
    for (uint32_t i = block->node->first_child; i != UINT32_MAX;
         i = def->nodes[i].next_sibling) {
        const struct rvn_def_node *node = &def->nodes[i];
        const char *name = token(def, node, 0);
        if (ascii_eq_ci(name, key) || (alias && ascii_eq_ci(name, alias))) {
            --block->remaining;
            return node;
        }
    }
    return NULL;
}

static int read_fixed_affixes(struct loot_block *block,
                              struct rvn_endless_affix_val *affixes, uint8_t *count)
{
    const struct rvn_def *def = block->def;
    for (uint32_t i = block->node->first_child; i != UINT32_MAX;
         i = def->nodes[i].next_sibling) {
        const struct rvn_def_node *node = &def->nodes[i];
        if (!ascii_eq_ci(token(def, node, 0), "affix")) continue;
        if (!read_fixed_affix(def, node, affixes, count)) return 0;
        --block->remaining;
    }
    return 1;
}

#define NUMBER(field, key, alias, lo, hi, type) do { \
    const struct rvn_def_node *prop = property(block, key, alias); \
    long long value; \
    if (!prop || prop->tok_count != 2 || \
        !read_int(token(block->def, prop, 1), lo, hi, &value)) return 0; \
    entry->field = (type)value; \
} while (0)

static int read_affix(struct loot_block *block, struct rvn_endless_affix_def *entry)
{
    const struct rvn_def_node *kind = property(block, "kind", NULL);
    if (!kind || kind->tok_count != 2 ||
        !(entry->kind = parse_kind(token(block->def, kind, 1)))) return 0;
    NUMBER(is_suffix, "suffix", NULL, 0, 1, uint8_t);
    NUMBER(min_ilvl, "min_ilvl", "ilvl_min", 1, UINT8_MAX, uint8_t);
    NUMBER(max_ilvl, "max_ilvl", "ilvl_max", entry->min_ilvl, UINT8_MAX, uint8_t);
    NUMBER(weight, "weight", NULL, 1, UINT16_MAX, uint16_t);
    NUMBER(slot_mask, "slot_mask", NULL, 1, UINT32_MAX, uint32_t);
    NUMBER(min_val, "min_val", NULL, INT32_MIN, INT32_MAX, int32_t);
    NUMBER(max_val, "max_val", NULL, entry->min_val, INT32_MAX, int32_t);
    return 1;
}

static int read_set(struct loot_block *block, struct rvn_endless_set_def *entry)
{
    const struct rvn_def_node *theme = property(block, "theme", NULL);
    const struct rvn_def_node *bonus2 = property(block, "bonus2", NULL);
    const struct rvn_def_node *bonus3 = property(block, "bonus3", NULL);
    if (!theme || theme->tok_count != 2 || !bonus2 || !bonus3) return 0;
    entry->theme = keyword(token(block->def, theme, 1), themes, COUNT(themes));
    NUMBER(pieces, "pieces", NULL, 3, UINT8_MAX, uint8_t);
    return entry->theme &&
           read_effect(block->def, bonus2, &entry->bonus2_kind, &entry->bonus2_val) &&
           read_effect(block->def, bonus3, &entry->bonus3_kind, &entry->bonus3_val);
}

static int read_unique(struct loot_block *block, struct rvn_endless_unique_def *entry)
{
    const struct rvn_def_node *base = property(block, "base_class", NULL);
    if (!base || base->tok_count != 2) return 0;
    entry->base_class = keyword(token(block->def, base, 1), bases, COUNT(bases));
    NUMBER(base_type_id, "base_type", NULL, 1, UINT32_MAX, uint32_t);
    NUMBER(min_ilvl, "min_ilvl", "ilvl_min", 1, UINT8_MAX, uint8_t);
    NUMBER(weight, "weight", NULL, 1, UINT16_MAX, uint16_t);
    NUMBER(sockets, "sockets", NULL, 0, RVN_ENDLESS_MAX_SOCKETS, uint8_t);
    return entry->base_class && read_fixed_affixes(block, entry->affixes, &entry->affix_count);
}

static int read_word(struct loot_block *block, struct rvn_endless_talisman_word_def *entry)
{
    const struct rvn_def_node *mask = property(block, "base_mask", NULL);
    const struct rvn_def_node *seq = property(block, "seq", NULL);
    uint8_t length = 0;
    NUMBER(socket_count, "sockets", NULL, 1, RVN_ENDLESS_MAX_SOCKETS, uint8_t);
    return mask && seq && parse_base_mask(block->def, mask, &entry->base_mask) &&
           read_sequence(block->def, seq, entry, &length) && length == entry->socket_count &&
           read_fixed_affixes(block, entry->affixes, &entry->affix_count);
}

#undef NUMBER

enum loot_section { LOOT_AFFIX = 1, LOOT_SET, LOOT_UNIQUE, LOOT_WORD, LOOT_SECTION_COUNT };

static uint8_t section(const struct rvn_def *def, const struct rvn_def_node *node)
{
    static const char *const names[] = {NULL, "affix", "set", "unique", "talisman_word"};
    if (node->kind != RVN_DEF_NODE_BLOCK || node->tok_count != 2) return 0;
    return keyword(token(def, node, 0), names, COUNT(names));
}

static int read_entry(struct loot_block *block, uint8_t group, uint16_t id,
                      uint32_t index, struct rvn_endless_loot_db *db)
{
    const char *name = token(block->def, block->node, 1);
    if (!*name || strlen(name) >= RVN_ENDLESS_NAME_CAP) return 0;
    switch (group) {
    case LOOT_AFFIX: {
        struct rvn_endless_affix_def *entry = &db->affixes[index];
        entry->id = id;
        copy_str(entry->name, sizeof entry->name, name);
        return read_affix(block, entry);
    }
    case LOOT_SET: {
        struct rvn_endless_set_def *entry = &db->sets[index];
        entry->id = id;
        copy_str(entry->name, sizeof entry->name, name);
        return read_set(block, entry);
    }
    case LOOT_UNIQUE: {
        struct rvn_endless_unique_def *entry = &db->uniques[index];
        entry->id = id;
        copy_str(entry->name, sizeof entry->name, name);
        return read_unique(block, entry);
    }
    case LOOT_WORD: {
        struct rvn_endless_talisman_word_def *entry = &db->talisman_words[index];
        entry->id = id;
        copy_str(entry->name, sizeof entry->name, name);
        return read_word(block, entry);
    }
    default:
        return 0;
    }
}

static enum rvn_endless_err read_db(const struct rvn_def *def,
                                   struct rvn_endless_loot_db *db)
{
    uint32_t counts[LOOT_SECTION_COUNT] = {0};
    for (uint32_t i = def->nodes[0].first_child; i != UINT32_MAX;
         i = def->nodes[i].next_sibling) {
        uint8_t group = section(def, &def->nodes[i]);
        if (!group) return E(FORMAT);
        ++counts[group];
    }

#define ALLOC(array, count, group) do { \
    db->count = counts[group]; \
    if (db->count) { \
        db->array = calloc(db->count, sizeof *db->array); \
        if (!db->array) return E(OOM); \
    } \
} while (0)
    ALLOC(affixes, affix_count, LOOT_AFFIX);
    ALLOC(sets, set_count, LOOT_SET);
    ALLOC(uniques, unique_count, LOOT_UNIQUE);
    ALLOC(talisman_words, talisman_word_count, LOOT_WORD);
#undef ALLOC

    uint32_t indices[LOOT_SECTION_COUNT] = {0};
    uint8_t (*seen)[UINT16_MAX / 8u + 1u] = calloc(LOOT_SECTION_COUNT - 1, sizeof *seen);
    if (!seen) return E(OOM);
    for (uint32_t i = def->nodes[0].first_child; i != UINT32_MAX;
         i = def->nodes[i].next_sibling) {
        const struct rvn_def_node *node = &def->nodes[i];
        uint8_t group = section(def, node);
        struct loot_block block = {def, node, 0};
        for (uint32_t j = node->first_child; j != UINT32_MAX;
             j = def->nodes[j].next_sibling) {
            const struct rvn_def_node *child = &def->nodes[j];
            if (child->kind != RVN_DEF_NODE_STMT || !child->tok_count) goto invalid;
            ++block.remaining;
        }
        const struct rvn_def_node *id_prop = property(&block, "id", NULL);
        long long id;
        if (!id_prop || id_prop->tok_count != 2 ||
            !read_int(token(def, id_prop, 1), 1, UINT16_MAX, &id)) goto invalid;
        uint8_t *id_byte = &seen[group - 1][id / 8];
        uint8_t id_bit = (uint8_t)(1u << (id % 8));
        if (*id_byte & id_bit) goto invalid;
        *id_byte |= id_bit;
        if (!read_entry(&block, group, (uint16_t)id, indices[group]++, db) ||
            block.remaining) goto invalid;
    }
    free(seen);
    return RVN_ENDLESS_OK;

invalid:
    free(seen);
    return E(FORMAT);
}

enum rvn_endless_err rvn_endless_loot_db_load_buf(
    struct rvn_endless_loot_db *db, const uint8_t *buf, size_t len)
{
    if (!db || !buf) return E(ARG);
    struct rvn_def def;
    rvn_def_init(&def);
    switch (rvn_def_parse(buf, len, RVN_DEF_F_EOL_QUOTES | RVN_DEF_F_LINE_CONT, &def)) {
    case RVN_DEF_OK: break;
    case RVN_DEF_ERR_ARG: return E(ARG);
    case RVN_DEF_ERR_OOM: return E(OOM);
    case RVN_DEF_ERR_LIMIT: return E(LIMIT);
    default: return E(FORMAT);
    }

    struct rvn_endless_loot_db next_db = {0};
    enum rvn_endless_err err = read_db(&def, &next_db);
    rvn_def_free(&def);
    if (err == RVN_ENDLESS_OK) {
        rvn_endless_loot_db_free(db);
        *db = next_db;
    } else {
        rvn_endless_loot_db_free(&next_db);
    }
    return err;
}

enum rvn_endless_err rvn_endless_loot_db_load_vfs(
    struct rvn_endless_loot_db *db, const struct rvn_vfs *vfs, const char *path)
{
    if (!db || !vfs || !path || !*path) return E(ARG);
    uint8_t *buf;
    size_t len;
    switch (rvn_vfs_read(vfs, path, RVN_DEF_MAX_BYTES, &buf, &len)) {
    case RVN_VFS_OK: break;
    case RVN_VFS_ERR_ARG: return E(ARG);
    case RVN_VFS_ERR_OOM: return E(OOM);
    case RVN_VFS_ERR_LIMIT: return E(LIMIT);
    case RVN_VFS_ERR_FORMAT: return E(FORMAT);
    default: return E(IO);
    }
    enum rvn_endless_err err = rvn_endless_loot_db_load_buf(db, buf, len);
    free(buf);
    return err;
}

static void hash_u8(struct rvn_hash *h, uint8_t v)
{
    rvn_hash_bytes(h, &v, 1);
}

static void hash_affixes(struct rvn_hash *h, const struct rvn_endless_affix_val *affixes,
                         size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        rvn_hash_u16(h, affixes[i].affix_id);
        hash_u8(h, affixes[i].kind);
        hash_u8(h, affixes[i].reserved);
        rvn_hash_u32(h, (uint32_t)affixes[i].value);
    }
}

uint64_t rvn_endless_loot_db_hash(const struct rvn_endless_loot_db *db)
{
    if (!db) return 0;
    struct rvn_hash h;
    rvn_hash_init(&h);
    rvn_hash_u32(&h, db->affix_count);
    for (uint32_t i = 0; i < db->affix_count; ++i) {
        const struct rvn_endless_affix_def *a = &db->affixes[i];
        rvn_hash_u16(&h, a->id);
        hash_u8(&h, a->kind);
        hash_u8(&h, a->is_suffix);
        hash_u8(&h, a->min_ilvl);
        hash_u8(&h, a->max_ilvl);
        rvn_hash_u16(&h, a->weight);
        rvn_hash_u32(&h, a->slot_mask);
        rvn_hash_u32(&h, (uint32_t)a->min_val);
        rvn_hash_u32(&h, (uint32_t)a->max_val);
        rvn_hash_bytes(&h, a->name, sizeof a->name);
    }
    rvn_hash_u32(&h, db->set_count);
    for (uint32_t i = 0; i < db->set_count; ++i) {
        const struct rvn_endless_set_def *s = &db->sets[i];
        rvn_hash_u16(&h, s->id);
        hash_u8(&h, s->theme);
        hash_u8(&h, s->pieces);
        hash_u8(&h, s->bonus2_kind);
        hash_u8(&h, s->bonus3_kind);
        rvn_hash_u32(&h, (uint32_t)s->bonus2_val);
        rvn_hash_u32(&h, (uint32_t)s->bonus3_val);
        rvn_hash_bytes(&h, s->name, sizeof s->name);
    }
    rvn_hash_u32(&h, db->unique_count);
    for (uint32_t i = 0; i < db->unique_count; ++i) {
        const struct rvn_endless_unique_def *u = &db->uniques[i];
        rvn_hash_u16(&h, u->id);
        rvn_hash_u32(&h, u->base_type_id);
        hash_u8(&h, u->base_class);
        hash_u8(&h, u->min_ilvl);
        rvn_hash_u16(&h, u->weight);
        hash_u8(&h, u->sockets);
        hash_u8(&h, u->affix_count);
        hash_affixes(&h, u->affixes, COUNT(u->affixes));
        rvn_hash_bytes(&h, u->name, sizeof u->name);
    }
    rvn_hash_u32(&h, db->talisman_word_count);
    for (uint32_t i = 0; i < db->talisman_word_count; ++i) {
        const struct rvn_endless_talisman_word_def *w = &db->talisman_words[i];
        rvn_hash_u16(&h, w->id);
        rvn_hash_u32(&h, w->base_mask);
        hash_u8(&h, w->socket_count);
        rvn_hash_bytes(&h, w->seq_sym, sizeof w->seq_sym);
        rvn_hash_bytes(&h, w->seq_min_tier, sizeof w->seq_min_tier);
        hash_u8(&h, w->affix_count);
        hash_affixes(&h, w->affixes, COUNT(w->affixes));
        rvn_hash_bytes(&h, w->name, sizeof w->name);
    }
    return rvn_hash_digest(&h);
}

static int valid_talisman(uint8_t symbol, uint8_t tier)
{
    return symbol >= RVN_TSYM_EMBER && symbol <= RVN_TSYM_SUN &&
           tier >= RVN_TALISMAN_CRACKED && tier <= RVN_TALISMAN_PRIMORDIAL;
}

enum rvn_endless_err rvn_endless_make_talisman(
    uint8_t symbol, uint8_t tier, struct rvn_endless_item *out)
{
    static const char *const tiers[] = {NULL, "Cracked", "Pure", "Ancient", "Primordial"};
    if (!out || !valid_talisman(symbol, tier)) return E(ARG);
    memset(out, 0, sizeof *out);
    out->base_type_id = 8000u + symbol * 10u + tier;
    out->base_class = RVN_EBASE_TALISMAN;
    out->rarity = RVN_RARITY_NORMAL;
    out->ilvl = (uint8_t)(tier * 20u);
    out->talisman_sym = symbol;
    out->talisman_tier = tier;
    snprintf(out->name, sizeof out->name, "%s %s Talisman", tiers[tier], symbols[symbol]);
    return RVN_ENDLESS_OK;
}

void rvn_endless_item_hash(const struct rvn_endless_item *it, struct rvn_hash *h)
{
    if (!it || !h) return;
    rvn_hash_u32(h, it->base_type_id);
    hash_u8(h, it->base_class);
    hash_u8(h, it->rarity);
    hash_u8(h, it->ilvl);
    hash_u8(h, it->flags);
    rvn_hash_u16(h, it->set_id);
    rvn_hash_u16(h, it->unique_id);
    rvn_hash_u16(h, it->talisman_word_id);
    hash_u8(h, it->talisman_sym);
    hash_u8(h, it->talisman_tier);
    hash_u8(h, it->socket_count);
    hash_u8(h, it->socketed_count);
    for (size_t i = 0; i < COUNT(it->sockets); ++i) {
        hash_u8(h, it->sockets[i].symbol);
        hash_u8(h, it->sockets[i].tier);
        rvn_hash_u16(h, it->sockets[i].reserved);
    }
    hash_u8(h, it->affix_count);
    hash_affixes(h, it->affixes, COUNT(it->affixes));
    /* Match the persistence codec's zero-padded name field. */
    char name[RVN_ENDLESS_NAME_CAP] = {0};
    copy_str(name, sizeof name, it->name);
    rvn_hash_bytes(h, name, sizeof name);
}

void rvn_endless_rarity_color(enum rvn_endless_rarity r,
                             uint8_t out_rgb[3], uint8_t *out_additive)
{
    static const uint8_t colors[][3] = {
        {235, 235, 235}, {96, 160, 255}, {255, 224, 64}, {64, 220, 96}, {230, 176, 64}
    };
    if ((unsigned)r >= COUNT(colors)) r = RVN_RARITY_NORMAL;
    if (out_rgb) memcpy(out_rgb, colors[r], sizeof colors[r]);
    if (out_additive) *out_additive = r >= RVN_RARITY_SET;
}

void rvn_endless_apply_rarity_overlay(enum rvn_endless_rarity r,
                                     struct rvn_world_sprite *sprite)
{
    if (!sprite) return;
    uint8_t rgb[3], additive;
    rvn_endless_rarity_color(r, rgb, &additive);
    sprite->tint_r = rgb[0];
    sprite->tint_g = rgb[1];
    sprite->tint_b = rgb[2];
    sprite->flags |= RVN_SPRITE_FLAG_TINT;
    if (additive) sprite->flags |= RVN_SPRITE_FLAG_ADDITIVE;
    else sprite->flags &= (uint8_t)~RVN_SPRITE_FLAG_ADDITIVE;
}

static uint32_t base_bit(uint8_t base_class)
{
    return base_class >= RVN_EBASE_WEAPON && base_class <= RVN_EBASE_CHARM
           ? UINT32_C(1) << (base_class - 1) : 0;
}

static uint8_t roll_rarity(struct rvn_rng *rng, int32_t mf)
{
    static const uint16_t odds[] = {5, 10, 60, 200};
    uint32_t bonus = mf <= 0 ? 0 : (uint32_t)((int64_t)mf * 250 / ((int64_t)mf + 250));
    uint32_t roll = rvn_rng_below(rng, 1000);
    uint32_t threshold = 0;
    for (size_t i = 0; i < COUNT(odds); ++i) {
        threshold += odds[i] * (100u + bonus) / 100u;
        if (roll < threshold) return (uint8_t)(RVN_RARITY_UNIQUE - i);
    }
    return RVN_RARITY_NORMAL;
}

static int affix_eligible(const struct rvn_endless_affix_def *a,
                          const struct rvn_endless_item *it, uint32_t mask)
{
    return (a->slot_mask & mask) && it->ilvl >= a->min_ilvl &&
           it->ilvl <= a->max_ilvl && a->weight > 0 && a->max_val >= a->min_val;
}

static size_t count_eligible_affixes(const struct rvn_endless_loot_db *db,
                                     const struct rvn_endless_item *it)
{
    uint16_t ids[3];
    size_t count = 0;
    uint32_t mask = base_bit(it->base_class);
    for (uint32_t i = 0; i < db->affix_count && count < COUNT(ids); ++i) {
        const struct rvn_endless_affix_def *a = &db->affixes[i];
        if (!affix_eligible(a, it, mask)) continue;
        size_t j = 0;
        while (j < count && ids[j] != a->id) ++j;
        if (j == count) ids[count++] = a->id;
    }
    return count;
}

static int affix_priority(const struct rvn_endless_affix_def *a,
                          const struct rvn_endless_item *it, uint32_t mask, int suffix)
{
    for (size_t i = 0; i < it->affix_count; ++i)
        if (it->affixes[i].affix_id == a->id) return -1;
    if (!affix_eligible(a, it, mask)) return -1;
    return suffix < 0 || a->is_suffix == suffix ? 2 : 1;
}

static const struct rvn_endless_affix_def *pick_affix(
    const struct rvn_endless_loot_db *db, struct rvn_rng *rng,
    const struct rvn_endless_item *it, int suffix)
{
    uint32_t mask = base_bit(it->base_class);
    int best = 0;
    uint32_t total = 0;
    for (uint32_t i = 0; i < db->affix_count; ++i) {
        const struct rvn_endless_affix_def *a = &db->affixes[i];
        int priority = affix_priority(a, it, mask, suffix);
        if (priority > best) {
            best = priority;
            total = 0;
        }
        if (priority == best) total += a->weight;
    }
    if (!total) return NULL;

    uint32_t roll = rvn_rng_below(rng, total);
    for (uint32_t i = 0; i < db->affix_count; ++i) {
        const struct rvn_endless_affix_def *a = &db->affixes[i];
        if (affix_priority(a, it, mask, suffix) != best) continue;
        if (roll < a->weight) return a;
        roll -= a->weight;
    }
    return NULL;
}

static void roll_affixes(const struct rvn_endless_loot_db *db, struct rvn_rng *rng,
                         struct rvn_endless_item *it, uint32_t count)
{
    int suffix = -1;
    while (it->affix_count < count) {
        const struct rvn_endless_affix_def *a = pick_affix(db, rng, it, suffix);
        if (!a) break;
        uint64_t span = (int64_t)a->max_val - a->min_val + 1;
        uint32_t offset;
        if (span > UINT32_MAX) {
            uint32_t high = rvn_rng_below(rng, 65536);
            offset = (high << 16) | rvn_rng_below(rng, 65536);
        } else {
            offset = rvn_rng_below(rng, (uint32_t)span);
        }
        it->affixes[it->affix_count++] = (struct rvn_endless_affix_val){
            a->id, a->kind, 0, (int32_t)((int64_t)a->min_val + offset)
        };
        if (it->rarity == RVN_RARITY_SET) suffix = !a->is_suffix;
    }
}

static int unique_eligible(const struct rvn_endless_unique_def *u,
                           const struct rvn_endless_item *it)
{
    return u->base_class == it->base_class && it->ilvl >= u->min_ilvl &&
           u->weight > 0;
}

static const struct rvn_endless_unique_def *pick_unique(
    const struct rvn_endless_loot_db *db, struct rvn_rng *rng,
    const struct rvn_endless_item *it)
{
    uint32_t total = 0;
    for (uint32_t i = 0; i < db->unique_count; ++i) {
        const struct rvn_endless_unique_def *u = &db->uniques[i];
        if (unique_eligible(u, it)) total += u->weight;
    }
    if (!total) return NULL;
    uint32_t roll = rvn_rng_below(rng, total);
    for (uint32_t i = 0; i < db->unique_count; ++i) {
        const struct rvn_endless_unique_def *u = &db->uniques[i];
        if (!unique_eligible(u, it)) continue;
        if (roll < u->weight) return u;
        roll -= u->weight;
    }
    return NULL;
}

enum rvn_endless_err rvn_endless_roll_item(
    const struct rvn_endless_loot_db *db, struct rvn_rng *rng,
    uint32_t base_type_id, uint8_t base_class, uint8_t ilvl,
    int32_t magic_find_pct, int forced_rarity_or_neg1, struct rvn_endless_item *out)
{
    if (!db || !rng || !out || !base_bit(base_class) ||
        forced_rarity_or_neg1 > RVN_RARITY_UNIQUE) return E(ARG);

    struct rvn_endless_item item = {0};
    item.base_type_id = base_type_id;
    item.base_class = base_class;
    item.ilvl = ilvl;
    item.rarity = forced_rarity_or_neg1 < 0 ? roll_rarity(rng, magic_find_pct)
                                           : (uint8_t)forced_rarity_or_neg1;
    const struct rvn_endless_unique_def *u = NULL;
    if (item.rarity == RVN_RARITY_UNIQUE) {
        u = pick_unique(db, rng, &item);
        if (!u && forced_rarity_or_neg1 < 0) item.rarity = RVN_RARITY_RARE;
    }
    if (forced_rarity_or_neg1 < 0 && item.rarity >= RVN_RARITY_MAGIC &&
        item.rarity <= RVN_RARITY_SET) {
        size_t eligible = count_eligible_affixes(db, &item);
        if (item.rarity == RVN_RARITY_SET && (!db->set_count || eligible < 2))
            item.rarity = RVN_RARITY_RARE;
        if (item.rarity == RVN_RARITY_RARE && eligible < 3)
            item.rarity = RVN_RARITY_MAGIC;
        if (item.rarity == RVN_RARITY_MAGIC && eligible == 0)
            item.rarity = RVN_RARITY_NORMAL;
    }
    switch (item.rarity) {
    case RVN_RARITY_NORMAL:
        if (base_class <= RVN_EBASE_SHIELD)
            item.socket_count = (uint8_t)rvn_rng_below(rng, RVN_ENDLESS_MAX_SOCKETS + 1u);
        break;
    case RVN_RARITY_MAGIC:
        if (!db->affix_count) return E(RECIPE);
        roll_affixes(db, rng, &item, 1 + rvn_rng_below(rng, 2));
        if (!item.affix_count) return E(RECIPE);
        break;
    case RVN_RARITY_RARE:
        if (!db->affix_count) return E(RECIPE);
        roll_affixes(db, rng, &item, 3 + rvn_rng_below(rng, 4));
        if (item.affix_count < 3) return E(RECIPE);
        break;
    case RVN_RARITY_SET: {
        if (!db->set_count) return E(RECIPE);
        const struct rvn_endless_set_def *s = &db->sets[rvn_rng_below(rng, db->set_count)];
        item.set_id = s->id;
        roll_affixes(db, rng, &item, 2);
        if (item.affix_count != 2) return E(RECIPE);
        copy_str(item.name, sizeof item.name, s->name);
        break;
    }
    case RVN_RARITY_UNIQUE: {
        if (!u || u->sockets > RVN_ENDLESS_MAX_SOCKETS ||
            u->affix_count > COUNT(item.affixes)) return E(RECIPE);
        item.unique_id = u->id;
        if (u->base_type_id) item.base_type_id = u->base_type_id;
        item.base_class = u->base_class;
        item.socket_count = u->sockets;
        item.affix_count = u->affix_count;
        memcpy(item.affixes, u->affixes, item.affix_count * sizeof item.affixes[0]);
        copy_str(item.name, sizeof item.name, u->name);
        break;
    }
    }
    *out = item;
    return RVN_ENDLESS_OK;
}

enum rvn_endless_err rvn_endless_socket_insert(
    struct rvn_endless_item *base, const struct rvn_endless_item *talisman,
    const struct rvn_endless_loot_db *db)
{
    if (!base || !talisman) return E(ARG);
    if (talisman->base_class != RVN_EBASE_TALISMAN ||
        !valid_talisman(talisman->talisman_sym, talisman->talisman_tier) ||
        base->base_class == RVN_EBASE_TALISMAN ||
        base->socket_count > RVN_ENDLESS_MAX_SOCKETS) return E(RECIPE);
    if (base->socketed_count >= base->socket_count) return E(NO_SPACE);

    base->sockets[base->socketed_count++] = (struct rvn_endless_socket_talisman){
        talisman->talisman_sym, talisman->talisman_tier, 0
    };
    if (!db || base->rarity != RVN_RARITY_NORMAL ||
        base->socketed_count != base->socket_count) return RVN_ENDLESS_OK;

    uint32_t mask = base_bit(base->base_class);
    for (uint32_t i = 0; i < db->talisman_word_count; ++i) {
        const struct rvn_endless_talisman_word_def *w = &db->talisman_words[i];
        if (!(mask & w->base_mask) || w->socket_count != base->socket_count) continue;
        size_t j = 0;
        for (; j < w->socket_count; ++j) {
            if (base->sockets[j].symbol != w->seq_sym[j] ||
                base->sockets[j].tier < w->seq_min_tier[j]) break;
        }
        if (j == w->socket_count) {
            base->talisman_word_id = w->id;
            copy_str(base->name, sizeof base->name, w->name);
            break;
        }
    }
    return RVN_ENDLESS_OK;
}

static int32_t clamp_i32(int64_t value)
{
    if (value > INT32_MAX) return INT32_MAX;
    if (value < INT32_MIN) return INT32_MIN;
    return (int32_t)value;
}

static int32_t add_clamped_i32(int32_t a, int32_t b)
{
    return clamp_i32((int64_t)a + b);
}

static void add_affix(int64_t totals[RVN_AFFIX_COUNT], uint8_t kind,
                      int32_t value)
{
    if (kind > RVN_AFFIX_NONE && kind < RVN_AFFIX_COUNT)
        totals[kind] += value;
}

void rvn_endless_gear_summary(
    const struct rvn_endless_item *equipped, const uint8_t *equipped_valid,
    size_t eq_count, const struct rvn_endless_loot_db *db,
    struct rvn_endless_combat_mods *out)
{
    static const uint8_t socket_kinds[] = {
        [RVN_TSYM_EMBER] = RVN_AFFIX_FLAT_DAMAGE,
        [RVN_TSYM_FROST] = RVN_AFFIX_ALL_RESIST,
        [RVN_TSYM_STORM] = RVN_AFFIX_COMBO_WINDOW_TICKS,
        [RVN_TSYM_WARD] = RVN_AFFIX_ALL_RESIST,
        [RVN_TSYM_SOUL] = RVN_AFFIX_TALISMAN_MASTERY,
        [RVN_TSYM_BLOOD] = RVN_AFFIX_LIFE_ON_HIT,
        [RVN_TSYM_VOID] = RVN_AFFIX_SPELL_WEAVE_RECOVERY,
        [RVN_TSYM_SUN] = RVN_AFFIX_FLAT_DAMAGE
    };

    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!equipped || !equipped_valid || !eq_count) return;

    int64_t totals[RVN_AFFIX_COUNT] = {0};
    for (size_t i = 0; i < eq_count; ++i) {
        if (!equipped_valid[i]) continue;
        const struct rvn_endless_item *it = &equipped[i];
        for (size_t j = 0; j < it->affix_count && j < COUNT(it->affixes); ++j)
            add_affix(totals, it->affixes[j].kind, it->affixes[j].value);
        for (size_t j = 0; j < it->socketed_count && j < COUNT(it->sockets); ++j) {
            const struct rvn_endless_socket_talisman *socket = &it->sockets[j];
            if (socket->symbol >= COUNT(socket_kinds)) continue;
            uint8_t kind = socket_kinds[socket->symbol];
            int32_t value = socket->tier * (kind == RVN_AFFIX_TALISMAN_MASTERY ? 1 : 2);
            add_affix(totals, kind, value);
        }

        if (!db || !db->talisman_words || !it->talisman_word_id) continue;
        for (uint32_t j = 0; j < db->talisman_word_count; ++j) {
            const struct rvn_endless_talisman_word_def *w = &db->talisman_words[j];
            if (w->id != it->talisman_word_id) continue;
            for (size_t k = 0; k < w->affix_count && k < COUNT(w->affixes); ++k)
                add_affix(totals, w->affixes[k].kind, w->affixes[k].value);
            ++out->active_talisman_words;
            break;
        }
    }

    uint32_t set_count = db && db->sets ? db->set_count : 0;
    for (uint32_t i = 0; i < set_count; ++i) {
        const struct rvn_endless_set_def *s = &db->sets[i];
        size_t pieces = 0;
        for (size_t j = 0; j < eq_count; ++j) {
            if (equipped_valid[j] && equipped[j].rarity == RVN_RARITY_SET &&
                equipped[j].set_id == s->id) ++pieces;
        }
        if (pieces >= 2) {
            add_affix(totals, s->bonus2_kind, s->bonus2_val);
            ++out->active_set_bonuses;
        }
        if (pieces >= (s->pieces ? s->pieces : 3u)) {
            add_affix(totals, s->bonus3_kind, s->bonus3_val);
            ++out->active_set_bonuses;
        }
    }
    for (size_t i = 0; i < COUNT(totals); ++i)
        out->affix_totals[i] = clamp_i32(totals[i]);
}

static int32_t restore_resource(int32_t *value, int32_t maximum, int32_t amount)
{
    if (*value >= maximum) return 0;
    int64_t missing = (int64_t)maximum - *value;
    if (missing < amount) amount = (int32_t)missing;
    *value += amount;
    return amount;
}

static void apply_proc_damage(struct rvn_combatant *target, int32_t damage)
{
    if (target && target->hp > 0 && damage > 0)
        target->hp = target->hp > damage ? target->hp - damage : 0;
}

static int roll_proc(struct rvn_rng *rng, int64_t chance)
{
    if (chance <= 0 || !rng) return 0;
    if (chance > 100) chance = 100;
    return (int32_t)rvn_rng_below(rng, 100u) < chance;
}

void rvn_endless_combat_on_hit(
    int endless_active, const struct rvn_endless_combat_mods *mods,
    struct rvn_combatant *attacker, struct rvn_combatant *defender,
    uint8_t combo_step, int is_finisher, int32_t base_dmg, struct rvn_rng *rng,
    struct rvn_endless_proc_event *out)
{
    struct rvn_endless_proc_event event = {0};
    if (out) memset(out, 0, sizeof *out);
    if (!endless_active || !mods) return;

    const int32_t *affix = mods->affix_totals;
    event.bonus_dmg = affix[RVN_AFFIX_FLAT_DAMAGE];
    if (affix[RVN_AFFIX_LIFE_ON_HIT] > 0 && attacker && attacker->hp > 0)
        event.leech_hp = restore_resource(&attacker->hp, attacker->max_hp,
                                          affix[RVN_AFFIX_LIFE_ON_HIT]);
    if (is_finisher && base_dmg > 0) {
        int32_t aoe_pct = affix[RVN_AFFIX_FINISHER_AOE_PCT];
        int32_t leech_pct = affix[RVN_AFFIX_FINISHER_LEECH_PCT];
        int32_t nova = affix[RVN_AFFIX_FINISHER_NOVA_DMG];
        if (aoe_pct > 0) {
            event.aoe_dmg = clamp_i32((int64_t)base_dmg * aoe_pct / 100);
            event.flags |= RVN_EPROC_FINISHER_AOE;
        }
        if (leech_pct > 0) {
            int32_t amount = clamp_i32((int64_t)base_dmg * leech_pct / 100);
            if (attacker && attacker->hp > 0)
                event.leech_hp = add_clamped_i32(event.leech_hp,
                    restore_resource(&attacker->hp, attacker->max_hp, amount));
            event.flags |= RVN_EPROC_FINISHER_LEECH;
        }
        if (nova > 0) {
            event.aoe_dmg = add_clamped_i32(event.aoe_dmg, nova);
            event.flags |= RVN_EPROC_FINISHER_NOVA;
        }
    }

    int32_t combo_proc = affix[RVN_AFFIX_COMBO3_SPELL_PROC];
    if (combo_step == 3 && combo_proc > 0 &&
        roll_proc(rng, combo_proc + (int64_t)affix[RVN_AFFIX_TALISMAN_MASTERY] * 5)) {
        event.bonus_dmg = add_clamped_i32(event.bonus_dmg, combo_proc);
        event.flags |= RVN_EPROC_COMBO3_SPELL;
    }
    apply_proc_damage(defender, event.bonus_dmg);
    if (out) *out = event;
}

void rvn_endless_combat_on_block(
    int endless_active, const struct rvn_endless_combat_mods *mods,
    struct rvn_combatant *blocker, struct rvn_combatant *attacker,
    int is_perfect_block, struct rvn_rng *rng,
    struct rvn_endless_proc_event *out)
{
    (void)rng;
    struct rvn_endless_proc_event event = {0};
    if (out) memset(out, 0, sizeof *out);
    if (!endless_active || !mods || !is_perfect_block) return;

    int32_t mana = mods->affix_totals[RVN_AFFIX_PERFECT_BLOCK_MANA];
    if (mana > 0) {
        if (blocker)
            event.mana_restored = restore_resource(&blocker->mana, blocker->max_mana, mana);
        event.flags |= RVN_EPROC_BLOCK_MANA;
    }
    int32_t counter = mods->affix_totals[RVN_AFFIX_PERFECT_BLOCK_COUNTER];
    if (counter > 0) {
        apply_proc_damage(attacker, counter);
        event.counter_dmg = counter;
        event.flags |= RVN_EPROC_BLOCK_COUNTER;
    }
    if (out) *out = event;
}

void rvn_endless_combat_on_spell(
    int endless_active, const struct rvn_endless_combat_mods *mods,
    struct rvn_combatant *caster, struct rvn_char_sheet *sheet, int32_t base_dmg,
    struct rvn_rng *rng, int32_t *out_scaled_dmg,
    struct rvn_endless_proc_event *out)
{
    (void)caster;
    struct rvn_endless_proc_event event = {0};
    if (out) memset(out, 0, sizeof *out);
    if (out_scaled_dmg) *out_scaled_dmg = base_dmg;
    if (!endless_active || !mods) return;

    int32_t mastery = mods->affix_totals[RVN_AFFIX_TALISMAN_MASTERY];
    if (out_scaled_dmg && mastery > 0) {
        int64_t percent = 100 + (int64_t)mastery * 8;
        /* Split the multiplier so both products fit in int64_t. */
        *out_scaled_dmg = clamp_i32(base_dmg * (percent / 100) +
                                   base_dmg * (percent % 100) / 100);
    }
    int32_t recovery = mods->affix_totals[RVN_AFFIX_SPELL_WEAVE_RECOVERY];
    if (recovery > 0 && sheet && sheet->spell_cooldown > 0) {
        uint32_t saved = (uint32_t)recovery;
        if (saved > sheet->spell_cooldown) saved = sheet->spell_cooldown;
        sheet->spell_cooldown -= saved;
        event.cooldown_saved = (int32_t)saved;
        event.flags |= RVN_EPROC_SPELL_WEAVE;
    }
    int32_t free_charge = mods->affix_totals[RVN_AFFIX_FREE_TALISMAN_CHARGE];
    if (free_charge > 0 && roll_proc(rng, (int64_t)free_charge * 10)) {
        event.free_charge = 1;
        event.flags |= RVN_EPROC_FREE_TALISMAN;
    }
    if (out) *out = event;
}

enum rvn_endless_err rvn_endless_altar_transmute(
    struct rvn_endless_char *ch, const struct rvn_endless_loot_db *db,
    const struct rvn_endless_altar_req *req, int is_ranked, struct rvn_rng *rng,
    uint32_t *out_bag_idx)
{
    static const uint8_t signatures[RVN_ARCH_COUNT] = {
        [RVN_ARCH_LOCKE] = RVN_AFFIX_FINISHER_AOE_PCT,
        [RVN_ARCH_NAVARRO] = RVN_AFFIX_PERFECT_BLOCK_COUNTER,
        [RVN_ARCH_MORGANNA] = RVN_AFFIX_SPELL_WEAVE_RECOVERY,
        [RVN_ARCH_BAYNE] = RVN_AFFIX_COMBO3_SPELL_PROC
    };

    if (out_bag_idx) *out_bag_idx = UINT32_MAX;
    if (!ch || !db || !req || !rng) return E(ARG);
    if (req->use_shared_stash && is_ranked) return E(RANKED_FORBIDDEN);
    if (ch->hc_dead) return E(HC_DEAD);
    if (ch->bag_count > RVN_ENDLESS_CHAR_BAG_CAP ||
        req->idx_count > COUNT(req->bag_idx)) return E(ARG);

    const struct rvn_endless_item *inputs[3] = {0};
    for (uint32_t i = 0; i < req->idx_count; ++i) {
        if (req->bag_idx[i] >= ch->bag_count) return E(ARG);
        for (uint32_t j = 0; j < i; ++j)
            if (req->bag_idx[i] == req->bag_idx[j]) return E(ARG);
        inputs[i] = &ch->bag[req->bag_idx[i]];
    }

    const struct rvn_endless_item *base = inputs[0];
    const struct rvn_endless_item *material = inputs[1];
    uint32_t cost;
    int replace_base = 0;
    int roll_rare = 0;
    if (req->op == RVN_ALTAR_UPGRADE_TALISMAN) {
        if (req->idx_count != 3 ||
            !valid_talisman(base->talisman_sym, base->talisman_tier) ||
            base->talisman_tier >= RVN_TALISMAN_PRIMORDIAL) return E(RECIPE);
        for (size_t i = 0; i < COUNT(inputs); ++i) {
            if (inputs[i]->base_class != RVN_EBASE_TALISMAN ||
                inputs[i]->talisman_sym != base->talisman_sym ||
                inputs[i]->talisman_tier != base->talisman_tier) return E(RECIPE);
        }
        cost = 100u * base->talisman_tier;
    } else {
        if (req->idx_count != 2 || base->base_class < RVN_EBASE_WEAPON ||
            base->base_class > RVN_EBASE_JEWELRY ||
            material->base_class != RVN_EBASE_TALISMAN ||
            !valid_talisman(material->talisman_sym, material->talisman_tier))
            return E(RECIPE);

        switch (req->op) {
        case RVN_ALTAR_REROLL_RARE:
            if (base->rarity != RVN_RARITY_RARE ||
                material->talisman_tier < RVN_TALISMAN_PURE) return E(RECIPE);
            cost = 250u;
            replace_base = 1;
            roll_rare = 1;
            break;
        case RVN_ALTAR_PUNCH_SOCKET:
            if (base->base_class > RVN_EBASE_SHIELD ||
                base->socket_count >= RVN_ENDLESS_MAX_SOCKETS ||
                base->talisman_word_id ||
                material->talisman_tier < RVN_TALISMAN_ANCIENT) return E(RECIPE);
            cost = 500u;
            replace_base = 1;
            break;
        case RVN_ALTAR_TARGETED_CRAFT:
            if (req->target_archetype >= RVN_ARCH_COUNT) return E(RECIPE);
            cost = 350u;
            roll_rare = 1;
            break;
        default:
            return E(RECIPE);
        }
    }

    if (ch->gold < cost) return E(COST);

    struct rvn_endless_item result;
    struct rvn_rng next_rng = *rng;
    if (roll_rare) {
        if (!db->affixes) return E(RECIPE);
        enum rvn_endless_err err = rvn_endless_roll_item(
            db, &next_rng, base->base_type_id, base->base_class, base->ilvl,
            0, RVN_RARITY_RARE, &result);
        if (err != RVN_ENDLESS_OK) return err;

        if (replace_base) {
            result.socket_count = base->socket_count;
            result.socketed_count = base->socketed_count;
            memcpy(result.sockets, base->sockets, sizeof result.sockets);
        } else {
            uint8_t kind = signatures[req->target_archetype];
            uint32_t mask = base_bit(result.base_class);
            for (uint32_t i = 0; i < db->affix_count; ++i) {
                const struct rvn_endless_affix_def *a = &db->affixes[i];
                if (a->kind != kind || !affix_eligible(a, &result, mask)) continue;
                struct rvn_endless_affix_val signature = {a->id, kind, 0, a->min_val};
                for (size_t j = 0; j < result.affix_count; ++j) {
                    if (result.affixes[j].affix_id != a->id) continue;
                    signature = result.affixes[j];
                    result.affixes[j] = result.affixes[0];
                    break;
                }
                result.affixes[0] = signature;
                if (!result.affix_count) result.affix_count = 1;
                break;
            }
        }
    } else if (replace_base) {
        result = *base;
        ++result.socket_count;
    } else {
        enum rvn_endless_err err = rvn_endless_make_talisman(
            base->talisman_sym, (uint8_t)(base->talisman_tier + 1), &result);
        if (err != RVN_ENDLESS_OK) return err;
    }

    uint32_t write = 0;
    uint32_t result_idx = UINT32_MAX;
    for (uint32_t read = 0; read < ch->bag_count; ++read) {
        uint32_t input = 0;
        while (input < req->idx_count && req->bag_idx[input] != read) ++input;
        if (input == req->idx_count) {
            if (write != read) ch->bag[write] = ch->bag[read];
            ++write;
        } else if (input == 0 && replace_base) {
            result_idx = write;
            ch->bag[write++] = result;
        }
    }
    if (!replace_base) {
        result_idx = write;
        ch->bag[write++] = result;
    }
    memset(&ch->bag[write], 0, (ch->bag_count - write) * sizeof ch->bag[0]);
    ch->bag_count = write;
    ch->gold -= cost;
    if (roll_rare) *rng = next_rng;
    if (out_bag_idx) *out_bag_idx = result_idx;
    return RVN_ENDLESS_OK;
}
